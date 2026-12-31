// DINPUT.dll (DirectInput 7, X_Inputmfc.dll): IDirectInputA with a system keyboard and mouse. Their state comes
// from input.h (touch controls / gamepad on Android); immediate (GetDeviceState) and buffered (GetDeviceData)
// reads are both served. No joysticks are enumerated: gamepads are mapped onto keyboard and mouse by the host.
#include <algorithm>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <vector>

#include "input.h"
#include "rt.h"

#define DI "DINPUT.dll"
using namespace rt;

namespace
{
const uint32_t DI_OK = 0, DI_BUFFEROVERFLOW = 1, DIERR_NOINTERFACE = 0x80004002, DIERR_INVALIDPARAM = 0x80070057, DIERR_DEVICENOTREG = 0x80040154,
	DIERR_UNSUPPORTED = 0x80004001, DIERR_NOTACQUIRED = 0x8007000c;
// GUID_SysMouse 6F1D2B60-D5A0-11CF-BFC7-444553540000, GUID_SysKeyboard 6F1D2B61-...
const uint8_t kMouseGuid[16] = {0x60, 0x2b, 0x1d, 0x6f, 0xa0, 0xd5, 0xcf, 0x11, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
const uint8_t kKbdGuid[16] = {0x61, 0x2b, 0x1d, 0x6f, 0xa0, 0xd5, 0xcf, 0x11, 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};

enum Kind { KDI, KDev, KCount };
struct Method { const char* name; int nargs; };
const std::vector<Method> kDIm = {{"QueryInterface", 2}, {"AddRef", 0}, {"Release", 0}, {"CreateDevice", 3}, {"EnumDevices", 4}, {"GetDeviceStatus", 1},
	{"RunControlPanel", 2}, {"Initialize", 2}, {"FindDevice", 3}, {"CreateDeviceEx", 4}};
const std::vector<Method> kDevm = {{"QueryInterface", 2}, {"AddRef", 0}, {"Release", 0}, {"GetCapabilities", 1}, {"EnumObjects", 3}, {"GetProperty", 2},
	{"SetProperty", 2}, {"Acquire", 0}, {"Unacquire", 0}, {"GetDeviceState", 2}, {"GetDeviceData", 4}, {"SetDataFormat", 1}, {"SetEventNotification", 1},
	{"SetCooperativeLevel", 2}, {"GetObjectInfo", 3}, {"GetDeviceInfo", 1}, {"RunControlPanel", 2}, {"Initialize", 3},
	{"CreateEffect", 4}, {"EnumEffects", 3}, {"GetEffectInfo", 2}, {"GetForceFeedbackState", 1}, {"SendForceFeedbackCommand", 1},
	{"EnumCreatedEffectObjects", 3}, {"Escape", 1}, {"Poll", 0}, {"SendDeviceData", 4}, {"EnumEffectsInFile", 4}, {"WriteEffectToFile", 4}};

struct Event { uint32_t ofs, data, time, seq; };
struct Dev
{
	bool mouse = false, acquired = false;
	uint32_t dataSize = 0, bufferSize = 0, event = 0;
	std::deque<Event> queue;
	bool overflow = false;
};
struct Obj { Kind kind; uint32_t addr = 0, ref = 1; Dev dev; };

std::mutex mu;   // objects, device state and queues
std::map<uint32_t, Obj*> objs;
uint32_t vtables[KCount] = {};
std::vector<std::string> methodNames;
uint8_t keys[256] = {};
int32_t mx = 0, my = 0, mz = 0;   // accumulated since the last immediate read
uint8_t buttons[8] = {};
uint32_t seq = 0;

uint32_t now() { return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// adds an event to every acquired device of that kind (mu held)
void post(bool mouse, uint32_t ofs, uint32_t data)
{
	Event e{ofs, data, now(), ++seq};
	for (auto& [a, o] : objs)
	{
		if (o->kind != KDev || o->dev.mouse != mouse || !o->dev.bufferSize) continue;
		auto& d = o->dev;
		if (d.queue.size() >= d.bufferSize) { d.queue.pop_front(); d.overflow = true; }
		d.queue.push_back(e);
		if (d.event) eventSet(d.event);
	}
}

void dispatch(CPU* c);
uint32_t vtableFor(Kind k)
{
	if (vtables[k]) return vtables[k];
	const auto& ms = k == KDI ? kDIm : kDevm;
	uint32_t vt = gmalloc(4 * (uint32_t)ms.size());
	for (size_t i = 0; i < ms.size(); i++)
	{
		methodNames.push_back(std::string(k == KDI ? "IDirectInput::" : "IDirectInputDevice::") + ms[i].name);
		uint32_t stub = imports::addDynamic("dinput.dll", methodNames.back(), dispatch, 4 * (ms[i].nargs + 1), (uint32_t)methodNames.size() - 1);
		guest::store<uint32_t>(vt + 4 * (uint32_t)i, stub);
	}
	return vtables[k] = vt;
}
Obj* make(Kind k)
{
	auto* o = new Obj;
	o->kind = k;
	o->addr = gmalloc(8);
	guest::store<uint32_t>(o->addr, vtableFor(k));
	std::lock_guard<std::mutex> l(mu);
	objs[o->addr] = o;
	return o;
}
Obj* find(uint32_t a) { std::lock_guard<std::mutex> l(mu); auto it = objs.find(a); return it == objs.end() ? nullptr : it->second; }

// DIDEVICEINSTANCEA (580 bytes): size, instance guid, product guid, type, instance name, product name, ff guid, usage page, usage
void fillInstance(uint32_t p, bool mouse)
{
	memset(guest::host(p), 0, 580);
	guest::store<uint32_t>(p, 580);
	memcpy(guest::host(p + 4), mouse ? kMouseGuid : kKbdGuid, 16);
	memcpy(guest::host(p + 20), mouse ? kMouseGuid : kKbdGuid, 16);
	guest::store<uint32_t>(p + 36, mouse ? 0x0102 : 0x0403);   // DIDEVTYPE_MOUSE / KEYBOARD (+ subtype)
	const char* n = mouse ? "Mouse" : "Keyboard";
	memcpy(guest::host(p + 40), n, strlen(n) + 1);
	memcpy(guest::host(p + 300), n, strlen(n) + 1);
}

void dispatch(CPU* c)
{
	const std::string& m = methodNames[imports::current->user];
	Obj* o = find(ARG(0));
	if (imports::current->calls == 1) log("dinput: first call %s", m.c_str());
	if (!o) { SET(DIERR_INVALIDPARAM); return; }
	std::string name = m.substr(m.find("::") + 2);
	if (name == "QueryInterface")
	{
		// any IDirectInput* / IDirectInputDevice* version: the same object (its vtable is the widest one)
		uint32_t d1 = guest::load<uint32_t>(ARG(1));
		static int n = 0;
		if (n++ < 10) log("dinput: QueryInterface %08x on %s", d1, o->kind == KDI ? "IDirectInput" : "device");
		o->ref++; guest::store<uint32_t>(ARG(2), o->addr); SET(DI_OK);
		return;
	}
	if (name == "AddRef") { SET(++o->ref); return; }
	if (name == "Release")
	{
		uint32_t r = --o->ref;
		if (!r) { { std::lock_guard<std::mutex> l(mu); objs.erase(o->addr); } gfree(o->addr); delete o; }
		SET(r);
		return;
	}
	if (o->kind == KDI)
	{
		if (name == "CreateDevice" || name == "CreateDeviceEx")
		{
			uint32_t g = ARG(1), out = name == "CreateDevice" ? ARG(2) : ARG(3);
			bool mouse = !memcmp(guest::host(g), kMouseGuid, 16), kbd = !memcmp(guest::host(g), kKbdGuid, 16);
			log("dinput: CreateDevice %s", mouse ? "mouse" : kbd ? "keyboard" : "(unknown device)");
			if (!mouse && !kbd) { if (out) guest::store<uint32_t>(out, 0); SET(DIERR_DEVICENOTREG); return; }
			Obj* d = make(KDev);
			d->dev.mouse = mouse;
			guest::store<uint32_t>(out, d->addr);
			SET(DI_OK);
			return;
		}
		if (name == "EnumDevices")
		{
			// EnumDevices(type, callback, ref, flags): DIDEVTYPE_MOUSE 2, KEYBOARD 3, JOYSTICK 4 (DI7 classes 0..4 too)
			uint32_t type = ARG(1) & 0xff, cb = ARG(2), ref = ARG(3);
			static uint32_t inst = gmalloc(580);
			log("dinput: EnumDevices type %u", type);
			for (int k = 0; k < 2 && cb; k++)
			{
				bool mouse = k == 1;
				if (type && type != (mouse ? 2u : 3u)) continue;
				fillInstance(inst, mouse);
				if (!callGuestRet(c, cb, {inst, ref}, 8)) break;   // DIENUM_STOP
			}
			SET(DI_OK);
			return;
		}
		if (name == "GetDeviceStatus") { bool ok = !memcmp(guest::host(ARG(1)), kMouseGuid, 16) || !memcmp(guest::host(ARG(1)), kKbdGuid, 16); SET(ok ? DI_OK : 1 /*DI_NOTATTACHED*/); return; }
		SET(name == "FindDevice" ? DIERR_DEVICENOTREG : DI_OK);
		return;
	}
	Dev& d = o->dev;
	if (name == "SetDataFormat")
	{
		// DIDATAFORMAT: size, objSize, flags, dataSize, numObjs, objects; the system formats are fixed layouts
		d.dataSize = guest::load<uint32_t>(ARG(1) + 12);
		log("dinput: %s data format, %u bytes", d.mouse ? "mouse" : "keyboard", d.dataSize);
		SET(DI_OK);
		return;
	}
	if (name == "SetProperty")
	{
		// DIPROP_BUFFERSIZE (1): DIPROPDWORD {header 16 bytes, value}
		uint32_t prop = ARG(1);
		if (prop == 1) { std::lock_guard<std::mutex> l(mu); d.bufferSize = guest::load<uint32_t>(ARG(2) + 16); log("dinput: %s buffer %u events", d.mouse ? "mouse" : "keyboard", d.bufferSize); }
		SET(DI_OK);
		return;
	}
	if (name == "GetProperty")
	{
		uint32_t prop = ARG(1);
		if (prop == 1) { guest::store<uint32_t>(ARG(2) + 16, d.bufferSize); SET(DI_OK); return; }
		if (prop == 2 /*AXISMODE*/) { guest::store<uint32_t>(ARG(2) + 16, 1 /*REL*/); SET(DI_OK); return; }
		// GRANULARITY: the wheel counts in steps of 120. The game divides by it: without an answer 0 / 0 became an endless
		// turn of the wheel, "next weapon" in every frame, so the weapon menu never closed and FIRE only confirmed a choice in it
		if (prop == 3) { guest::store<uint32_t>(ARG(2) + 16, d.mouse && guest::load<uint32_t>(ARG(2) + 8) == 8 ? 120 : 1); SET(DI_OK); return; }
		SET(DIERR_UNSUPPORTED);
		return;
	}
	if (name == "Acquire") { std::lock_guard<std::mutex> l(mu); d.acquired = true; SET(DI_OK); return; }
	if (name == "Unacquire") { std::lock_guard<std::mutex> l(mu); d.acquired = false; d.queue.clear(); SET(DI_OK); return; }
	if (name == "SetEventNotification") { d.event = ARG(1); SET(DI_OK); return; }
	if (name == "GetDeviceState")
	{
		uint32_t n = ARG(1), p = ARG(2);
		std::lock_guard<std::mutex> l(mu);
		if (!d.acquired) { SET(DIERR_NOTACQUIRED); return; }
		memset(guest::host(p), 0, n);
		if (!d.mouse) memcpy(guest::host(p), keys, std::min(n, 256u));
		else
		{
			// DIMOUSESTATE(2): lX, lY, lZ, rgbButtons[4 or 8]
			if (n >= 12) { guest::store<int32_t>(p, mx); guest::store<int32_t>(p + 4, my); guest::store<int32_t>(p + 8, mz); }
			for (uint32_t b = 0; b < 8 && 12 + b < n; b++) guest::store<uint8_t>(p + 12 + b, buttons[b]);
			mx = my = mz = 0;
		}
		SET(DI_OK);
		return;
	}
	if (name == "GetDeviceData")
	{
		// GetDeviceData(objSize, DIDEVICEOBJECTDATA[], inOut count, flags): DIGDD_PEEK 1
		uint32_t objSize = ARG(1), arr = ARG(2), pn = ARG(3), flags = ARG(4);
		std::lock_guard<std::mutex> l(mu);
		if (!d.acquired) { if (pn) guest::store<uint32_t>(pn, 0); SET(DIERR_NOTACQUIRED); return; }
		uint32_t want = pn ? guest::load<uint32_t>(pn) : 0, got = 0;
		if (!arr)
		{
			// count / flush: INFINITE with no array removes everything
			got = std::min<uint32_t>(want, (uint32_t)d.queue.size());
			if (!(flags & 1)) d.queue.erase(d.queue.begin(), d.queue.begin() + got);
		}
		else
			for (; got < want && got < d.queue.size(); got++)
			{
				const Event& e = d.queue[got];
				uint32_t q = arr + got * objSize;
				guest::store<uint32_t>(q, e.ofs); guest::store<uint32_t>(q + 4, e.data);
				guest::store<uint32_t>(q + 8, e.time); guest::store<uint32_t>(q + 12, e.seq);
				static int seen = 0;
				if (d.mouse && e.ofs >= 12 && e.ofs < 20 && seen < 12) { seen++; rt::log("dinput: the game read mouse button %u %s", e.ofs - 12, e.data ? "down" : "up"); }
				if (objSize > 16) memset(guest::host(q + 16), 0, objSize - 16);
			}
		if (arr && !(flags & 1)) d.queue.erase(d.queue.begin(), d.queue.begin() + got);
		if (pn) guest::store<uint32_t>(pn, got);
		bool of = d.overflow; d.overflow = false;
		SET(of ? DI_BUFFEROVERFLOW : DI_OK);
		return;
	}
	if (name == "GetCapabilities")
	{
		// DIDEVCAPS: size, flags, devType, axes, buttons, povs, ...
		uint32_t p = ARG(1), sz = guest::load<uint32_t>(p);
		memset(guest::host(p + 4), 0, std::min(sz, 44u) - 4);
		guest::store<uint32_t>(p + 4, 1 /*ATTACHED*/);
		guest::store<uint32_t>(p + 8, d.mouse ? 0x0102 : 0x0403);
		guest::store<uint32_t>(p + 12, d.mouse ? 3 : 0);
		guest::store<uint32_t>(p + 16, d.mouse ? 8 : 128);
		SET(DI_OK);
		return;
	}
	if (name == "GetDeviceInfo") { fillInstance(ARG(1), d.mouse); SET(DI_OK); return; }
	if (name == "EnumObjects" || name == "SetCooperativeLevel" || name == "Poll" || name == "Initialize" || name == "RunControlPanel") { SET(DI_OK); return; }
	SET(DIERR_UNSUPPORTED);
}
}

IMP_ID(DI, "DirectInputCreateA", DirectInputCreateA, 16)
{
	log("dinput: DirectInputCreateA version %x", ARG(1));
	if (!ARG(2)) { SET(DIERR_INVALIDPARAM); return; }
	Obj* o = make(KDI);
	guest::store<uint32_t>(ARG(2), o->addr);
	SET(DI_OK);
}
IMP_ID(DI, "DirectInputCreateEx", DirectInputCreateEx, 20)
{
	if (!ARG(3)) { SET(DIERR_INVALIDPARAM); return; }
	Obj* o = make(KDI);
	guest::store<uint32_t>(ARG(3), o->addr);
	SET(DI_OK);
}

namespace input
{
void key(int dik, bool down)
{
	if (dik <= 0 || dik > 255) return;
	std::lock_guard<std::mutex> l(mu);
	uint8_t v = down ? 0x80 : 0;
	if (keys[dik] == v) return;
	keys[dik] = v;
	post(false, (uint32_t)dik, v);
}
void mouseMove(int dx, int dy)
{
	std::lock_guard<std::mutex> l(mu);
	mx += dx; my += dy;
	if (dx) post(true, 0, (uint32_t)dx);
	if (dy) post(true, 4, (uint32_t)dy);
}
void mouseWheel(int dz)
{
	std::lock_guard<std::mutex> l(mu);
	mz += dz;
	if (dz) post(true, 8, (uint32_t)dz);
}
void mouseButton(int b, bool down)
{
	if (b < 0 || b > 7) return;
	std::lock_guard<std::mutex> l(mu);
	uint8_t v = down ? 0x80 : 0;
	if (buttons[b] == v) return;
	buttons[b] = v;
	post(true, 12 + (uint32_t)b, v);
}
}

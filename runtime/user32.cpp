// USER32: an emulated window system for MFC and the game. Windows are records with a window procedure in guest code;
// messages go through per-thread queues; nothing is drawn (the picture comes from the render driver). MFC creates
// its frame window through a CBT hook and subclasses it, so hooks, window longs and properties behave as on Windows.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <unistd.h>

#include "rt.h"
#include "user32.h"

#define U "USER32.dll"
using namespace rt;

namespace
{
struct WndClass { std::string name; uint32_t proc = 0, style = 0, clsExtra = 0, wndExtra = 0, inst = 0, icon = 0, cursor = 0, brush = 0, menu = 0, iconSm = 0; uint16_t atom = 0; };
struct Wnd
{
	uint32_t hwnd = 0, proc = 0, style = 0, exStyle = 0, parent = 0, owner = 0, id = 0, inst = 0, userData = 0, tid = 0, menu = 0;
	std::string cls, text;
	int x = 0, y = 0, w = 0, h = 0;
	bool visible = false, enabled = true, destroyed = false;
	std::vector<uint8_t> extra;
	std::map<std::string, uint32_t> props;
	// standard controls (dialogs): list items, selection, check state, trackbar
	std::vector<std::string> items;
	std::vector<uint32_t> itemData;
	int cur = -1, pos = 0, rmin = 0, rmax = 100;
	uint32_t check = 0;
	uint32_t dlgProc = 0, dlgResult = 0;   // dialog window
};
struct Msg { uint32_t hwnd, msg, w, l, time; };
struct Queue { std::deque<Msg> q; bool quit = false; uint32_t quitCode = 0; std::condition_variable cv; };
struct Timer { uint32_t hwnd, id, ms, proc; uint64_t next; uint32_t tid; };
struct Hook { int type; uint32_t proc, tid; };

std::recursive_mutex mu;   // recursive: window procedures run with it released, but helpers nest
std::map<std::string, WndClass> classes;   // lower-case name
std::map<uint32_t, Wnd> wnds;
std::map<uint32_t, Queue> queues;          // by thread id
std::vector<Timer> timers;
std::map<uint32_t, Hook> hooks;
uint32_t nextHwnd = 0x00010020, nextHook = 0x00070010;
uint16_t nextAtom = 0xc100;
uint32_t focus = 0, active = 0, capture = 0;
std::map<std::string, uint32_t> registeredMsgs;
uint32_t nextRegMsg = 0xc000;
int cursorX = 0, cursorY = 0;
uint32_t lastMsgTime = 0, lastMsgPos = 0;

constexpr uint32_t kDesktop = 0x00010010;
std::string lower(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }
uint32_t now() { return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
CPU* cpu() { return thisThread().cpu; }
Wnd* wnd(uint32_t h) { auto it = wnds.find(h); return it == wnds.end() || it->second.destroyed ? nullptr : &it->second; }
// a class name argument: an atom (< 0x10000) or a string
std::string className(uint32_t p)
{
	if (p >= 0x10000) return gstr(p);
	for (auto& [k, c] : classes) if (c.atom == p) return c.name;
	return "#" + std::to_string(p);
}
const WndClass* classOf(const std::string& n) { auto it = classes.find(lower(n)); return it == classes.end() ? nullptr : &it->second; }
}

namespace user32
{
int screenW = 1280, screenH = 720;   // set by the platform layer (the phone's screen)

uint32_t callProc(uint32_t proc, uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l)
{
	if (!proc) return 0;
	return callGuestRet(cpu(), proc, {hwnd, msg, w, l}, 16);
}
uint32_t send(uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l)
{
	uint32_t proc;
	{
		std::lock_guard<std::recursive_mutex> g(mu);
		Wnd* x = wnd(hwnd);
		if (!x) return 0;
		proc = x->proc;
	}
	return callProc(proc, hwnd, msg, w, l);
}
void post(uint32_t hwnd, uint32_t msg, uint32_t w, uint32_t l)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	uint32_t tid = 0;
	if (Wnd* x = wnd(hwnd)) tid = x->tid;
	else if (!hwnd && !queues.empty()) tid = queues.begin()->first;
	if (!tid) return;
	Queue& q = queues[tid];
	q.q.push_back({hwnd, msg, w, l, now()});
	q.cv.notify_all();
}
uint32_t mainWindow()
{
	std::lock_guard<std::recursive_mutex> g(mu);
	for (auto& [h, x] : wnds) if (!x.destroyed && !x.parent && x.visible) return h;
	return 0;
}
void setCursorPos(int x, int y) { cursorX = x; cursorY = y; }
}

using user32::send;

// ---- classes
static uint32_t registerClass(const WndClass& wc)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	std::string k = lower(wc.name);
	if (classes.count(k)) { setLastError(1410); return 0; }   // ERROR_CLASS_ALREADY_EXISTS
	WndClass c = wc;
	c.atom = nextAtom++;
	classes[k] = c;
	return c.atom;
}
// WNDCLASSA: style, proc, clsExtra, wndExtra, inst, icon, cursor, brush, menuName, className
IMP_STD(U, RegisterClassA, 1)
{
	uint32_t p = ARG(0);
	WndClass wc;
	wc.style = guest::load<uint32_t>(p); wc.proc = guest::load<uint32_t>(p + 4); wc.clsExtra = guest::load<uint32_t>(p + 8); wc.wndExtra = guest::load<uint32_t>(p + 12);
	wc.inst = guest::load<uint32_t>(p + 16); wc.icon = guest::load<uint32_t>(p + 20); wc.cursor = guest::load<uint32_t>(p + 24); wc.brush = guest::load<uint32_t>(p + 28);
	wc.menu = guest::load<uint32_t>(p + 32); wc.name = className(guest::load<uint32_t>(p + 36));
	SET(registerClass(wc));
}
IMP_STD(U, RegisterClassExA, 1)
{
	uint32_t p = ARG(0) + 4;   // after cbSize
	WndClass wc;
	wc.style = guest::load<uint32_t>(p); wc.proc = guest::load<uint32_t>(p + 4); wc.clsExtra = guest::load<uint32_t>(p + 8); wc.wndExtra = guest::load<uint32_t>(p + 12);
	wc.inst = guest::load<uint32_t>(p + 16); wc.icon = guest::load<uint32_t>(p + 20); wc.cursor = guest::load<uint32_t>(p + 24); wc.brush = guest::load<uint32_t>(p + 28);
	wc.menu = guest::load<uint32_t>(p + 32); wc.name = className(guest::load<uint32_t>(p + 36)); wc.iconSm = guest::load<uint32_t>(p + 40);
	SET(registerClass(wc));
}
IMP_STD(U, UnregisterClassA, 2) { std::lock_guard<std::recursive_mutex> g(mu); SET(classes.erase(lower(className(ARG(0)))) ? 1 : 0); }
static bool classInfo(const std::string& n, uint32_t p, bool ex)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	const WndClass* c = classOf(n);
	// MFC asks for the system classes it derives from (#32770 dialogs, buttons...): report them with DefWindowProc
	static const std::set<std::string> system = {"#32770", "button", "edit", "static", "listbox", "combobox", "scrollbar", "mdiclient", "afxwnd71", "afxwnd71s"};
	if (!c && !system.count(lower(n))) { setLastError(1411); return false; }   // ERROR_CLASS_DOES_NOT_EXIST
	uint32_t o = ex ? 4 : 0;
	memset(guest::host(p + o), 0, 40);
	if (c)
	{
		guest::store<uint32_t>(p + o, c->style); guest::store<uint32_t>(p + o + 4, c->proc); guest::store<uint32_t>(p + o + 8, c->clsExtra);
		guest::store<uint32_t>(p + o + 12, c->wndExtra); guest::store<uint32_t>(p + o + 16, c->inst); guest::store<uint32_t>(p + o + 20, c->icon);
		guest::store<uint32_t>(p + o + 24, c->cursor); guest::store<uint32_t>(p + o + 28, c->brush);
	}
	else guest::store<uint32_t>(p + o + 4, imports::bind(U, "DefWindowProcA"));
	return true;
}
IMP_STD(U, GetClassInfoA, 3) { SET(classInfo(className(ARG(1)), ARG(2), false)); }
IMP_STD(U, GetClassInfoExA, 3) { SET(classInfo(className(ARG(1)), ARG(2), true)); }
IMP_STD(U, GetClassNameA, 3)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	Wnd* x = wnd(ARG(0));
	if (!x || !ARG(2)) { SET(0); return; }
	SET(putStr(ARG(1), x->cls.substr(0, ARG(2) - 1)));
}
IMP_STD(U, GetClassLongA, 2)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	Wnd* x = wnd(ARG(0));
	const WndClass* cl = x ? classOf(x->cls) : nullptr;
	int32_t i = (int32_t)ARG(1);
	if (!cl) { SET(0); return; }
	switch (i)
	{
	case -24: SET(cl->proc); return;          // GCL_WNDPROC
	case -26: SET(cl->style); return;         // GCL_STYLE
	case -10: SET(cl->brush); return;         // GCL_HBRBACKGROUND
	case -12: SET(cl->cursor); return;        // GCL_HCURSOR
	case -14: SET(cl->icon); return;          // GCL_HICON
	case -34: SET(cl->iconSm); return;        // GCL_HICONSM
	case -32: SET(cl->atom); return;          // GCW_ATOM
	}
	SET(0);
}

// ---- hooks (MFC: WH_CBT while creating windows, WH_MSGFILTER; the game: keyboard hooks)
IMP_STD(U, SetWindowsHookExA, 4)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	uint32_t h = nextHook++;
	hooks[h] = {(int)ARG(0), ARG(1), ARG(3) ? ARG(3) : thisThread().tid};
	log("SetWindowsHookExA(type %d, proc %08x, thread %u) -> %08x", (int)ARG(0), ARG(1), ARG(3), h);
	SET(h);
}
IMP_STD(U, UnhookWindowsHookEx, 1) { std::lock_guard<std::recursive_mutex> g(mu); SET(hooks.erase(ARG(0)) ? 1 : 0); }
IMP_STD(U, CallNextHookEx, 4) { SET(0); }
static uint32_t callHook(int type, uint32_t code, uint32_t w, uint32_t l)
{
	std::vector<uint32_t> procs;
	{
		std::lock_guard<std::recursive_mutex> g(mu);
		for (auto& [h, k] : hooks) if (k.type == type && k.tid == thisThread().tid) procs.push_back(k.proc);
	}
	uint32_t r = 0;
	for (auto it = procs.rbegin(); it != procs.rend(); ++it) r = callGuestRet(cpu(), *it, {code, w, l}, 12);
	return r;
}

// ---- windows
static bool child(const Wnd& x) { return (x.style & 0x40000000u) != 0; }   // WS_CHILD
static void createWindow(CPU* c, uint32_t exStyle, const std::string& cls, const std::string& title, uint32_t style, int x, int y, int w, int h,
	uint32_t parent, uint32_t menu, uint32_t inst, uint32_t param)
{
	uint32_t hwnd;
	{
		std::lock_guard<std::recursive_mutex> g(mu);
		const WndClass* wc = classOf(cls);
		Wnd nw;
		hwnd = nextHwnd;
		nextHwnd += 4;
		nw.hwnd = hwnd; nw.cls = wc ? wc->name : cls; nw.text = title; nw.style = style; nw.exStyle = exStyle;
		nw.parent = (style & 0x40000000u) ? parent : 0; nw.owner = (style & 0x40000000u) ? 0 : parent;
		nw.id = (style & 0x40000000u) ? menu : 0; nw.menu = (style & 0x40000000u) ? 0 : menu; nw.inst = inst; nw.tid = thisThread().tid;
		nw.proc = wc ? wc->proc : imports::bind(U, "DefWindowProcA");
		nw.extra.assign(wc ? wc->wndExtra : 0, 0);
		if ((int32_t)x == (int32_t)0x80000000) { x = 0; y = 0; }   // CW_USEDEFAULT
		if ((int32_t)w == (int32_t)0x80000000) { w = user32::screenW; h = user32::screenH; }
		nw.x = x; nw.y = y; nw.w = w; nw.h = h;
		wnds[hwnd] = nw;
		queues[nw.tid];
		if (!wc) log("CreateWindowEx: class '%s' is not registered (window %08x uses DefWindowProc)", cls.c_str(), hwnd);
	}
	// CREATESTRUCTA on the guest stack: param, inst, menu, parent, cy, cx, y, x, style, name, class, exStyle
	uint32_t cs = c->r[ESP] - 0x200;
	uint32_t name = cs + 0x40, clsStr = cs + 0x140;
	putStr(name, title.substr(0, 250));
	putStr(clsStr, cls.substr(0, 120));
	uint32_t v[12] = {param, inst, menu, parent, (uint32_t)h, (uint32_t)w, (uint32_t)y, (uint32_t)x, style, name, clsStr, exStyle};
	for (int i = 0; i < 12; i++) guest::store<uint32_t>(cs + 4 * i, v[i]);
	uint32_t cbt = cs + 0x30;   // CBT_CREATEWND {lpcs, hwndInsertAfter}
	guest::store<uint32_t>(cbt, cs);
	guest::store<uint32_t>(cbt + 4, 0);
	uint32_t saveEsp = c->r[ESP];
	c->r[ESP] = cs - 16;   // the structures stay below the caller's frame while guest code runs
	bool ok = true;
	if (callHook(5, 3, hwnd, cbt)) ok = false;   // WH_CBT / HCBT_CREATEWND: nonzero vetoes
	if (ok && !send(hwnd, 0x0081, 0, cs)) ok = false;                // WM_NCCREATE
	if (ok && (int32_t)send(hwnd, 0x0001, 0, cs) == -1) ok = false;  // WM_CREATE
	c->r[ESP] = saveEsp;
	if (!ok)
	{
		log("CreateWindowEx '%s' (%s): refused by the window procedure", title.c_str(), cls.c_str());
		std::lock_guard<std::recursive_mutex> g(mu);
		wnds.erase(hwnd);
		SET(0);
		return;
	}
	Wnd snap;
	{ std::lock_guard<std::recursive_mutex> g(mu); if (Wnd* x2 = wnd(hwnd)) snap = *x2; }
	send(hwnd, 0x0005, 0, (uint32_t)(snap.w & 0xffff) | (uint32_t)snap.h << 16);   // WM_SIZE
	send(hwnd, 0x0003, 0, (uint32_t)(snap.x & 0xffff) | (uint32_t)(snap.y & 0xffff) << 16);   // WM_MOVE
	if (style & 0x10000000u)   // WS_VISIBLE
	{
		{ std::lock_guard<std::recursive_mutex> g(mu); if (Wnd* x2 = wnd(hwnd)) x2->visible = true; }
		send(hwnd, 0x0018, 1, 0);   // WM_SHOWWINDOW
	}
	log("CreateWindowEx '%s' (%s) style %08x %dx%d parent %08x -> %08x", title.c_str(), cls.c_str(), style, w, h, parent, hwnd);
	SET(hwnd);
}
IMP_STD(U, CreateWindowExA, 12)
{
	createWindow(c, ARG(0), className(ARG(1)), ARG(2) ? gstr(ARG(2)) : "", ARG(3), (int)ARG(4), (int)ARG(5), (int)ARG(6), (int)ARG(7), ARG(8), ARG(9), ARG(10), ARG(11));
}
static void destroy(uint32_t h)
{
	std::vector<uint32_t> kids;
	{
		std::lock_guard<std::recursive_mutex> g(mu);
		if (!wnd(h)) return;
		for (auto& [k, x] : wnds) if (!x.destroyed && (x.parent == h || x.owner == h)) kids.push_back(k);
	}
	send(h, 0x0002, 0, 0);   // WM_DESTROY
	for (uint32_t k : kids) destroy(k);
	send(h, 0x0082, 0, 0);   // WM_NCDESTROY
	std::lock_guard<std::recursive_mutex> g(mu);
	if (Wnd* x = wnd(h)) x->destroyed = true;
	if (focus == h) focus = 0;
	if (active == h) active = 0;
	if (capture == h) capture = 0;
}
IMP_STD(U, DestroyWindow, 1) { destroy(ARG(0)); SET(1); }
IMP_STD(U, IsWindow, 1) { std::lock_guard<std::recursive_mutex> g(mu); SET(wnd(ARG(0)) || ARG(0) == kDesktop ? 1 : 0); }
IMP_STD(U, IsWindowVisible, 1) { std::lock_guard<std::recursive_mutex> g(mu); Wnd* x = wnd(ARG(0)); SET(x && x->visible); }
IMP_STD(U, IsWindowEnabled, 1) { std::lock_guard<std::recursive_mutex> g(mu); Wnd* x = wnd(ARG(0)); SET(x && x->enabled); }
IMP_STD(U, EnableWindow, 2)
{
	bool was;
	{ std::lock_guard<std::recursive_mutex> g(mu); Wnd* x = wnd(ARG(0)); if (!x) { SET(0); return; } was = !x->enabled; x->enabled = ARG(1) != 0; }
	send(ARG(0), 0x000a, ARG(1), 0);   // WM_ENABLE
	SET(was);
}
// activation: the game runs its frame loop only while it is the active application (its WM_ACTIVATEAPP sets the
// flag that MaxPayne2.exe tests before each frame; inactive, it sleeps 5 ms and loops). The phone has one app:
// a top-level window that is shown becomes active and the application is active from then on.
static bool appActive = false;
void user32::activate(uint32_t h)
{
	uint32_t prev;
	{
		std::lock_guard<std::recursive_mutex> g(mu);
		Wnd* x = wnd(h);
		if (!x || child(*x)) return;
		prev = active;
		active = h;
	}
	static std::set<uint32_t> told;   // Windows tells every top-level window of the application
	if (told.insert(h).second)
	{
		if (!appActive) log("user32: activating the application (window %08x)", h);
		appActive = true;
		send(h, 0x001c, 1, 0);                 // WM_ACTIVATEAPP
	}
	if (prev == h) return;
	send(h, 0x0086, 1, 0);                     // WM_NCACTIVATE
	send(h, 0x0006, 1, prev);                  // WM_ACTIVATE (WA_ACTIVE)
	uint32_t old = focus;
	focus = h;
	if (old && old != h) send(old, 0x0008, h, 0);   // WM_KILLFOCUS
	if (old != h) send(h, 0x0007, old, 0);           // WM_SETFOCUS
}
IMP_STD(U, ShowWindow, 2)
{
	bool was, now;
	{
		std::lock_guard<std::recursive_mutex> g(mu);
		Wnd* x = wnd(ARG(0));
		if (!x) { SET(0); return; }
		was = x->visible;
		now = ARG(1) != 0;   // SW_HIDE = 0, everything else shows
		x->visible = now;
	}
	if (was != now) send(ARG(0), 0x0018, now, 0);   // WM_SHOWWINDOW
	if (now && ARG(1) != 7 && ARG(1) != 8 && ARG(1) != 4) user32::activate(ARG(0));   // not the SW_SHOWNA / SHOWNOACTIVATE / SHOWMINNOACTIVE forms
	SET(was);
}
IMP_STD(U, ShowOwnedPopups, 2) { SET(1); }
IMP_STD(U, UpdateWindow, 1) { SET(1); }
IMP_STD(U, RedrawWindow, 4) { SET(1); }
IMP_STD(U, InvalidateRect, 3) { SET(1); }
IMP_STD(U, InvalidateRgn, 3) { SET(1); }
IMP_STD(U, ValidateRect, 2) { SET(1); }
IMP_STD(U, LockWindowUpdate, 1) { SET(1); }
IMP_STD(U, SetWindowRgn, 3) { SET(1); }
static void moveWnd(uint32_t h, int x, int y, int w, int hh, bool move, bool size)
{
	Wnd snap;
	{
		std::lock_guard<std::recursive_mutex> g(mu);
		Wnd* p = wnd(h);
		if (!p) return;
		if (move) { p->x = x; p->y = y; }
		if (size) { p->w = w; p->h = hh; }
		snap = *p;
	}
	if (size) send(h, 0x0005, 0, (uint32_t)(snap.w & 0xffff) | (uint32_t)snap.h << 16);
	if (move) send(h, 0x0003, 0, (uint32_t)(snap.x & 0xffff) | (uint32_t)(snap.y & 0xffff) << 16);
}
// SetWindowPos(hwnd, after, x, y, cx, cy, flags): SWP_NOSIZE 1, NOMOVE 2, SHOWWINDOW 0x40, HIDEWINDOW 0x80
IMP_STD(U, SetWindowPos, 7)
{
	uint32_t f = ARG(6);
	moveWnd(ARG(0), (int)ARG(2), (int)ARG(3), (int)ARG(4), (int)ARG(5), !(f & 2), !(f & 1));
	std::lock_guard<std::recursive_mutex> g(mu);
	if (Wnd* x = wnd(ARG(0))) { if (f & 0x40) x->visible = true; if (f & 0x80) x->visible = false; }
	SET(1);
}
IMP_STD(U, MoveWindow, 6) { moveWnd(ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4), true, true); SET(1); }
IMP_STD(U, BeginDeferWindowPos, 1) { SET(0x00090001); }
IMP_STD(U, DeferWindowPos, 8) { moveWnd(ARG(1), (int)ARG(3), (int)ARG(4), (int)ARG(5), (int)ARG(6), !(ARG(7) & 2), !(ARG(7) & 1)); SET(ARG(0)); }
IMP_STD(U, EndDeferWindowPos, 1) { SET(1); }
IMP_STD(U, BringWindowToTop, 1) { SET(1); }
static void storeRect(uint32_t p, int l, int t, int r, int b) { guest::store<int32_t>(p, l); guest::store<int32_t>(p + 4, t); guest::store<int32_t>(p + 8, r); guest::store<int32_t>(p + 12, b); }
IMP_STD(U, GetWindowRect, 2)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	if (ARG(0) == kDesktop || !ARG(0)) { storeRect(ARG(1), 0, 0, user32::screenW, user32::screenH); SET(1); return; }
	Wnd* x = wnd(ARG(0));
	if (!x) { SET(0); return; }
	storeRect(ARG(1), x->x, x->y, x->x + x->w, x->y + x->h);
	SET(1);
}
IMP_STD(U, GetClientRect, 2)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	if (ARG(0) == kDesktop || !ARG(0)) { storeRect(ARG(1), 0, 0, user32::screenW, user32::screenH); SET(1); return; }
	Wnd* x = wnd(ARG(0));
	if (!x) { SET(0); return; }
	storeRect(ARG(1), 0, 0, x->w, x->h);   // no borders or caption: the client area is the window
	SET(1);
}
// client <-> screen: windows have no frame, children are offset by their parents' positions
static void origin(uint32_t h, int& ox, int& oy)
{
	ox = oy = 0;
	for (int d = 0; d < 32; d++)
	{
		Wnd* x = wnd(h);
		if (!x) return;
		ox += x->x; oy += x->y;
		if (!child(*x)) return;
		h = x->parent;
	}
}
IMP_STD(U, ClientToScreen, 2) { std::lock_guard<std::recursive_mutex> g(mu); int ox, oy; origin(ARG(0), ox, oy); guest::store<int32_t>(ARG(1), guest::load<int32_t>(ARG(1)) + ox); guest::store<int32_t>(ARG(1) + 4, guest::load<int32_t>(ARG(1) + 4) + oy); SET(1); }
IMP_STD(U, ScreenToClient, 2) { std::lock_guard<std::recursive_mutex> g(mu); int ox, oy; origin(ARG(0), ox, oy); guest::store<int32_t>(ARG(1), guest::load<int32_t>(ARG(1)) - ox); guest::store<int32_t>(ARG(1) + 4, guest::load<int32_t>(ARG(1) + 4) - oy); SET(1); }
IMP_STD(U, MapWindowPoints, 4)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	int fx, fy, tx, ty;
	origin(ARG(0), fx, fy); origin(ARG(1), tx, ty);
	int dx = fx - tx, dy = fy - ty;
	for (uint32_t i = 0; i < ARG(3); i++) { guest::store<int32_t>(ARG(2) + 8 * i, guest::load<int32_t>(ARG(2) + 8 * i) + dx); guest::store<int32_t>(ARG(2) + 8 * i + 4, guest::load<int32_t>(ARG(2) + 8 * i + 4) + dy); }
	SET((uint32_t)(dx & 0xffff) | (uint32_t)(dy & 0xffff) << 16);
}
IMP_STD(U, AdjustWindowRectEx, 4) { SET(1); }
IMP_STD(U, GetWindowPlacement, 2)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	Wnd* x = wnd(ARG(0));
	uint32_t p = ARG(1);
	memset(guest::host(p + 4), 0, 40);
	guest::store<uint32_t>(p + 8, x && x->visible ? 1 : 0);
	if (x) storeRect(p + 28, x->x, x->y, x->x + x->w, x->y + x->h);
	SET(x ? 1 : 0);
}
IMP_STD(U, SetWindowPlacement, 2) { SET(1); }
IMP_STD(U, IsIconic, 1) { SET(0); }
IMP_STD(U, IsZoomed, 1) { SET(0); }
IMP_STD(U, GetParent, 1) { std::lock_guard<std::recursive_mutex> g(mu); Wnd* x = wnd(ARG(0)); SET(x ? (child(*x) ? x->parent : x->owner) : 0); }
IMP_STD(U, SetParent, 2) { std::lock_guard<std::recursive_mutex> g(mu); Wnd* x = wnd(ARG(0)); if (!x) { SET(0); return; } uint32_t old = x->parent; x->parent = ARG(1); SET(old); }
IMP_STD(U, IsChild, 2)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	uint32_t h = ARG(1);
	for (int d = 0; d < 32; d++) { Wnd* x = wnd(h); if (!x || !child(*x)) break; if (x->parent == ARG(0)) { SET(1); return; } h = x->parent; }
	SET(0);
}
// GetWindow(hwnd, cmd): GW_HWNDFIRST 0, LAST 1, NEXT 2, PREV 3, OWNER 4, CHILD 5
IMP_STD(U, GetWindow, 2)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	Wnd* x = wnd(ARG(0));
	uint32_t cmd = ARG(1);
	if (cmd == 4) { SET(x ? x->owner : 0); return; }
	uint32_t parent = cmd == 5 ? ARG(0) : (x ? (child(*x) ? x->parent : 0) : 0);
	std::vector<uint32_t> sib;
	for (auto& [h, w] : wnds) if (!w.destroyed && (cmd == 5 ? (child(w) && w.parent == parent) : (child(w) ? w.parent == parent : (!parent && !child(w))))) sib.push_back(h);
	if (sib.empty()) { SET(0); return; }
	if (cmd == 5 || cmd == 0) { SET(sib.front()); return; }
	if (cmd == 1) { SET(sib.back()); return; }
	auto it = std::find(sib.begin(), sib.end(), ARG(0));
	if (it == sib.end()) { SET(0); return; }
	if (cmd == 2) { SET(++it == sib.end() ? 0 : *it); return; }
	SET(it == sib.begin() ? 0 : *--it);
}
IMP_STD(U, GetTopWindow, 1) { std::lock_guard<std::recursive_mutex> g(mu); for (auto& [h, w] : wnds) if (!w.destroyed && child(w) && w.parent == ARG(0)) { SET(h); return; } SET(0); }
IMP_STD(U, GetLastActivePopup, 1) { SET(ARG(0)); }
IMP_STD(U, GetDesktopWindow, 0) { SET(kDesktop); }
IMP_STD(U, GetDlgCtrlID, 1) { std::lock_guard<std::recursive_mutex> g(mu); Wnd* x = wnd(ARG(0)); SET(x ? x->id : 0); }
IMP_STD(U, GetDlgItem, 2) { std::lock_guard<std::recursive_mutex> g(mu); for (auto& [h, w] : wnds) if (!w.destroyed && child(w) && w.parent == ARG(0) && w.id == ARG(1)) { SET(h); return; } SET(0); }
IMP_STD(U, FindWindowA, 2)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	std::string cls = ARG(0) ? lower(className(ARG(0))) : "", title = ARG(1) ? gstr(ARG(1)) : "";
	for (auto& [h, w] : wnds)
		if (!w.destroyed && !child(w) && (!ARG(0) || lower(w.cls) == cls) && (!ARG(1) || w.text == title)) { SET(h); return; }
	SET(0);
}
IMP_STD(U, EnumChildWindows, 3)
{
	std::vector<uint32_t> kids;
	{ std::lock_guard<std::recursive_mutex> g(mu); for (auto& [h, w] : wnds) if (!w.destroyed && child(w) && w.parent == ARG(0)) kids.push_back(h); }
	for (uint32_t k : kids) if (!callGuestRet(c, ARG(1), {k, ARG(2)}, 8)) break;
	SET(1);
}
IMP_STD(U, WindowFromPoint, 2) { SET(user32::mainWindow()); }
IMP_STD(U, WindowFromDC, 1) { SET(user32::mainWindow()); }
IMP_STD(U, GetWindowThreadProcessId, 2)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	Wnd* x = wnd(ARG(0));
	if (ARG(1)) guest::store<uint32_t>(ARG(1), (uint32_t)getpid());
	SET(x ? x->tid : 0);
}
// text
IMP_STD(U, SetWindowTextA, 2) { { std::lock_guard<std::recursive_mutex> g(mu); if (Wnd* x = wnd(ARG(0))) x->text = ARG(1) ? gstr(ARG(1)) : ""; } SET(1); }
IMP_STD(U, GetWindowTextA, 3)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	Wnd* x = wnd(ARG(0));
	if (!x || !ARG(2)) { SET(0); return; }
	SET(putStr(ARG(1), x->text.substr(0, ARG(2) - 1)));
}
IMP_STD(U, GetWindowTextLengthA, 1) { std::lock_guard<std::recursive_mutex> g(mu); Wnd* x = wnd(ARG(0)); SET(x ? x->text.size() : 0); }
// window longs: GWL_WNDPROC -4, HINSTANCE -6, HWNDPARENT -8, ID -12, STYLE -16, EXSTYLE -20, USERDATA -21
static uint32_t* longOf(Wnd* x, int32_t i)
{
	switch (i)
	{
	case -4: return &x->proc;
	case -6: return &x->inst;
	case -8: return &x->parent;
	case -12: return &x->id;
	case -16: return &x->style;
	case -20: return &x->exStyle;
	case -21: return &x->userData;
	}
	return nullptr;
}
IMP_STD(U, GetWindowLongA, 2)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	Wnd* x = wnd(ARG(0));
	int32_t i = (int32_t)ARG(1);
	if (!x) { SET(0); return; }
	if (uint32_t* p = longOf(x, i)) { SET(*p); return; }
	if (i >= 0 && (size_t)i + 4 <= x->extra.size()) { uint32_t v; memcpy(&v, &x->extra[i], 4); SET(v); return; }
	SET(0);
}
IMP_STD(U, SetWindowLongA, 3)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	Wnd* x = wnd(ARG(0));
	int32_t i = (int32_t)ARG(1);
	if (!x) { SET(0); return; }
	if (uint32_t* p = longOf(x, i)) { uint32_t old = *p; *p = ARG(2); SET(old); return; }
	if (i >= 0 && (size_t)i + 4 <= x->extra.size()) { uint32_t old; memcpy(&old, &x->extra[i], 4); uint32_t v = ARG(2); memcpy(&x->extra[i], &v, 4); SET(old); return; }
	SET(0);
}
IMP_STD(U, SetPropA, 3) { std::lock_guard<std::recursive_mutex> g(mu); Wnd* x = wnd(ARG(0)); if (!x) { SET(0); return; } x->props[ARG(1) < 0x10000 ? "#" + std::to_string(ARG(1)) : lower(gstr(ARG(1)))] = ARG(2); SET(1); }
IMP_STD(U, GetPropA, 2)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	Wnd* x = wnd(ARG(0));
	if (!x) { SET(0); return; }
	auto it = x->props.find(ARG(1) < 0x10000 ? "#" + std::to_string(ARG(1)) : lower(gstr(ARG(1))));
	SET(it == x->props.end() ? 0 : it->second);
}
IMP_STD(U, RemovePropA, 2)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	Wnd* x = wnd(ARG(0));
	if (!x) { SET(0); return; }
	std::string k = ARG(1) < 0x10000 ? "#" + std::to_string(ARG(1)) : lower(gstr(ARG(1)));
	auto it = x->props.find(k);
	if (it == x->props.end()) { SET(0); return; }
	uint32_t v = it->second;
	x->props.erase(it);
	SET(v);
}
IMP_STD(U, SetWindowContextHelpId, 2) { SET(1); }

// focus, activation, capture
IMP_STD(U, SetFocus, 1)
{
	uint32_t old = focus;
	focus = ARG(0);
	if (old && old != focus) send(old, 0x0008, focus, 0);   // WM_KILLFOCUS
	if (focus && old != focus) send(focus, 0x0007, old, 0); // WM_SETFOCUS
	SET(old);
}
IMP_STD(U, GetFocus, 0) { SET(focus); }
IMP_STD(U, SetActiveWindow, 1) { uint32_t old = active; user32::activate(ARG(0)); SET(old); }
IMP_STD(U, GetActiveWindow, 0) { SET(active ? active : user32::mainWindow()); }
IMP_STD(U, SetForegroundWindow, 1) { user32::activate(ARG(0)); SET(1); }
IMP_STD(U, GetForegroundWindow, 0) { SET(active ? active : user32::mainWindow()); }
IMP_STD(U, SetCapture, 1) { uint32_t old = capture; capture = ARG(0); SET(old); }
IMP_STD(U, GetCapture, 0) { SET(capture); }
IMP_STD(U, ReleaseCapture, 0) { capture = 0; SET(1); }

// ---- messages
IMP_STD(U, SendMessageA, 4) { SET(send(ARG(0), ARG(1), ARG(2), ARG(3))); }
IMP_STD(U, SendNotifyMessageA, 4) { send(ARG(0), ARG(1), ARG(2), ARG(3)); SET(1); }
IMP_STD(U, SendDlgItemMessageA, 5)
{
	uint32_t h = 0;
	{ std::lock_guard<std::recursive_mutex> g(mu); for (auto& [k, w] : wnds) if (!w.destroyed && child(w) && w.parent == ARG(0) && w.id == ARG(1)) h = k; }
	SET(h ? send(h, ARG(2), ARG(3), ARG(4)) : 0);
}
IMP_STD(U, CallWindowProcA, 5) { SET(user32::callProc(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4))); }
IMP_STD(U, InSendMessage, 0) { SET(0); }
IMP_STD(U, PostMessageA, 4) { user32::post(ARG(0), ARG(1), ARG(2), ARG(3)); SET(1); }
IMP_STD(U, PostThreadMessageA, 4)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	Queue& q = queues[ARG(0)];
	q.q.push_back({0, ARG(1), ARG(2), ARG(3), now()});
	q.cv.notify_all();
	SET(1);
}
IMP_STD(U, PostQuitMessage, 1)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	Queue& q = queues[thisThread().tid];
	q.quit = true; q.quitCode = ARG(0);
	q.cv.notify_all();
	log("PostQuitMessage(%u)", ARG(0));
}
// next message of the calling thread (filters: hwnd, min, max); timers become WM_TIMER; returns false when none
static bool takeMessage(Msg& out, uint32_t hwnd, uint32_t mn, uint32_t mx, bool remove)
{
	Queue& q = queues[thisThread().tid];
	for (auto it = q.q.begin(); it != q.q.end(); ++it)
	{
		if (hwnd && it->hwnd != hwnd) continue;
		if ((mn || mx) && (it->msg < mn || it->msg > mx)) continue;
		out = *it;
		if (remove) q.q.erase(it);
		return true;
	}
	uint64_t t = now();
	for (auto& tm : timers)
		if (tm.tid == thisThread().tid && t >= tm.next && (!hwnd || tm.hwnd == hwnd) && (!(mn || mx) || (0x113 >= mn && 0x113 <= mx)))
		{
			out = {tm.hwnd, 0x0113, tm.id, tm.proc, (uint32_t)t};
			if (remove) tm.next = t + std::max<uint32_t>(tm.ms, 10);
			return true;
		}
	if (q.quit && (!(mn || mx) || (0x12 >= mn && 0x12 <= mx)))
	{
		out = {0, 0x0012, q.quitCode, 0, (uint32_t)t};   // WM_QUIT
		if (remove) q.quit = false;
		return true;
	}
	return false;
}
static void storeMsg(uint32_t p, const Msg& m)
{
	uint32_t v[7] = {m.hwnd, m.msg, m.w, m.l, m.time, (uint32_t)cursorX, (uint32_t)cursorY};
	for (int i = 0; i < 7; i++) guest::store<uint32_t>(p + 4 * i, v[i]);
	lastMsgTime = m.time;
	lastMsgPos = (uint32_t)(cursorX & 0xffff) | (uint32_t)(cursorY & 0xffff) << 16;
}
// WH_KEYBOARD hooks see every key message taken from the queue: the game's own keyboard buffer (Esc in the game, menus) is
// filled by one
static void keyboardHook(const Msg& m)
{
	if (m.msg == 0x0100 || m.msg == 0x0101 || m.msg == 0x0104 || m.msg == 0x0105) callHook(2, 0, m.w, m.l);
}
IMP_STD(U, PeekMessageA, 5)
{
	Msg m;
	bool got;
	{ std::unique_lock<std::recursive_mutex> g(mu); got = takeMessage(m, ARG(1), ARG(2), ARG(3), (ARG(4) & 1) != 0); }
	if (!got) { std::this_thread::yield(); SET(0); return; }
	storeMsg(ARG(0), m);
	if (ARG(4) & 1) keyboardHook(m);
	SET(1);
}
IMP_STD(U, GetMessageA, 4)
{
	Msg m;
	for (;;)
	{
		{
			std::unique_lock<std::recursive_mutex> g(mu);
			if (takeMessage(m, ARG(1), ARG(2), ARG(3), true)) break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	storeMsg(ARG(0), m);
	keyboardHook(m);
	SET(m.msg == 0x0012 ? 0 : 1);
}
IMP_STD(U, WaitMessage, 0) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); SET(1); }
IMP_STD(U, MsgWaitForMultipleObjects, 5)
{
	// the game's handles are not watched here: a short nap, then "a message may be there"
	std::this_thread::sleep_for(std::chrono::milliseconds(std::min<uint32_t>(ARG(3), 2)));
	SET(ARG(0));   // WAIT_OBJECT_0 + nCount: input available
}
IMP_STD(U, TranslateMessage, 1) { SET(0); }
IMP_STD(U, DispatchMessageA, 1)
{
	uint32_t p = ARG(0);
	uint32_t h = guest::load<uint32_t>(p), msg = guest::load<uint32_t>(p + 4), w = guest::load<uint32_t>(p + 8), l = guest::load<uint32_t>(p + 12);
	if (msg == 0x0113 && l) { SET(callGuestRet(c, l, {h, msg, w, now()}, 16)); return; }   // WM_TIMER with a TIMERPROC
	SET(send(h, msg, w, l));
}
IMP_STD(U, IsDialogMessageA, 2) { SET(0); }
IMP_STD(U, GetMessagePos, 0) { SET(lastMsgPos); }
IMP_STD(U, GetMessageTime, 0) { SET(lastMsgTime); }
IMP_STD(U, RegisterWindowMessageA, 1)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	std::string n = lower(gstr(ARG(0)));
	auto it = registeredMsgs.find(n);
	if (it == registeredMsgs.end()) it = registeredMsgs.emplace(n, nextRegMsg++).first;
	SET(it->second);
}
IMP_STD(U, SetTimer, 4)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	uint32_t id = ARG(0) ? ARG(1) : 0x7000 + (uint32_t)timers.size();
	timers.erase(std::remove_if(timers.begin(), timers.end(), [&](const Timer& t) { return t.hwnd == ARG(0) && t.id == id; }), timers.end());
	timers.push_back({ARG(0), id, ARG(2), ARG(3), now() + ARG(2), thisThread().tid});
	SET(id);
}
IMP_STD(U, KillTimer, 2)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	size_t n = timers.size();
	timers.erase(std::remove_if(timers.begin(), timers.end(), [&](const Timer& t) { return t.hwnd == ARG(0) && t.id == ARG(1); }), timers.end());
	SET(timers.size() != n);
}
// DefWindowProcA: what the game and MFC rely on
IMP_STD(U, DefWindowProcA, 4)
{
	uint32_t h = ARG(0), msg = ARG(1), w = ARG(2), l = ARG(3);
	switch (msg)
	{
	case 0x0081: SET(1); return;                         // WM_NCCREATE
	case 0x0010: destroy(h); SET(0); return;             // WM_CLOSE
	case 0x000c:                                          // WM_SETTEXT
	{ std::lock_guard<std::recursive_mutex> g(mu); if (Wnd* x = wnd(h)) x->text = l ? gstr(l) : ""; SET(1); return; }
	case 0x000d:                                          // WM_GETTEXT
	{
		std::lock_guard<std::recursive_mutex> g(mu);
		Wnd* x = wnd(h);
		if (!x || !w) { SET(0); return; }
		SET(putStr(l, x->text.substr(0, w - 1)));
		return;
	}
	case 0x000e: { std::lock_guard<std::recursive_mutex> g(mu); Wnd* x = wnd(h); SET(x ? x->text.size() : 0); return; }   // WM_GETTEXTLENGTH
	case 0x0020: SET(0); return;                          // WM_SETCURSOR
	case 0x0084: SET(1); return;                          // WM_NCHITTEST: HTCLIENT
	case 0x0021: SET(1); return;                          // WM_MOUSEACTIVATE: MA_ACTIVATE
	case 0x0112: SET(0); return;                          // WM_SYSCOMMAND
	case 0x007f: SET(0); return;                          // WM_GETICON
	}
	SET(0);
}
IMP_STD(U, DefFrameProcA, 5) { SET(0); }
IMP_STD(U, DefMDIChildProcA, 4) { SET(0); }
IMP_STD(U, TranslateMDISysAccel, 2) { SET(0); }
IMP_STD(U, LoadAcceleratorsA, 2) { SET(0x000a0001); }
IMP_STD(U, CopyAcceleratorTableA, 3) { SET(0); }
IMP_STD(U, TranslateAcceleratorA, 3) { SET(0); }
IMP_STD(U, ReuseDDElParam, 5) { SET(ARG(4)); }
IMP_STD(U, UnpackDDElParam, 4) { SET(0); }
IMP_STD(U, WinHelpA, 4) { SET(1); }

// ---- dialogs: not shown (the game uses none on its normal path); logged so a surprise shows up
// A dialog template's caption and control texts, for the log (DLGTEMPLATE or DLGTEMPLATEEX, UTF-16 strings)
static std::string dialogTexts(uint32_t t)
{
	auto wstr = [&](uint32_t& p) {
		std::string s;
		uint16_t first = guest::load<uint16_t>(p);
		if (first == 0xffff) { p += 4; return std::string("#") + std::to_string(guest::load<uint16_t>(p - 2)); }
		for (int n = 0; n < 200; n++) { uint16_t ch = guest::load<uint16_t>(p); p += 2; if (!ch) break; s += ch < 0x80 ? (char)ch : '?'; }
		return s;
	};
	bool ex = guest::load<uint16_t>(t) == 1 && guest::load<uint16_t>(t + 2) == 0xffff;
	uint32_t style = guest::load<uint32_t>(ex ? t + 12 : t);
	uint16_t n = guest::load<uint16_t>(ex ? t + 16 : t + 8);
	uint32_t p = ex ? t + 26 : t + 18;
	wstr(p); wstr(p);   // menu, class
	std::string out = "caption '" + wstr(p) + "'";
	if (style & 0x40) { p += 2; if (ex) p += 4; wstr(p); }   // DS_SETFONT: point size (+ weight, italic, charset), face name
	for (uint16_t i = 0; i < n && i < 24; i++)
	{
		p = (p + 3) & ~3u;
		p += ex ? 24 : 18;   // item header up to the class
		std::string cls = wstr(p), text = wstr(p);
		uint16_t extra = guest::load<uint16_t>(p);
		p += 2 + extra;
		if (!text.empty()) out += ", [" + cls + "] '" + text + "'";
	}
	return out;
}
// ---- dialogs: real windows with their controls (from the template), but not shown. Dialogs the game opens on its
// way to the 3D view (the start-up dialog with Play / Advanced / Quit) are answered with their default button: the
// dialog code runs as on Windows (OnInitDialog fills its controls, OnOK reads them back and stores the settings).
static uint32_t controlProcAddr();
static uint32_t dialogProcAddr();
static void registerDialogClasses()
{
	static bool done = false;
	if (done) return;
	done = true;
	auto reg = [](const char* name, uint32_t proc, uint32_t extra) {
		WndClass c;
		c.name = name; c.proc = proc; c.wndExtra = extra;
		registerClass(c);
	};
	reg("#32770", dialogProcAddr(), 32);
	for (const char* n : {"button", "edit", "static", "listbox", "scrollbar", "combobox", "msctls_trackbar32", "msctls_updown32", "msctls_progress32", "systabcontrol32", "syslistview32", "richedit20a"})
		reg(n, controlProcAddr(), 8);
}
static std::string atomClass(uint16_t a)
{
	switch (a) { case 0x80: return "button"; case 0x81: return "edit"; case 0x82: return "static"; case 0x83: return "listbox"; case 0x84: return "scrollbar"; case 0x85: return "combobox"; }
	return "static";
}
// parses the template, creates the dialog window and its controls, sends WM_INITDIALOG; returns the dialog window
static uint32_t createDialog(CPU* c, uint32_t inst, uint32_t t, uint32_t parent, uint32_t dlgProc, uint32_t param, uint32_t& defId)
{
	registerDialogClasses();
	auto wstr = [&](uint32_t& p, uint16_t* ord) {
		std::string s;
		if (guest::load<uint16_t>(p) == 0xffff) { if (ord) *ord = guest::load<uint16_t>(p + 2); p += 4; return s; }
		for (int n = 0; n < 512; n++) { uint16_t ch = guest::load<uint16_t>(p); p += 2; if (!ch) break; s += ch < 0x80 ? (char)ch : '?'; }
		return s;
	};
	bool ex = guest::load<uint16_t>(t) == 1 && guest::load<uint16_t>(t + 2) == 0xffff;
	uint32_t style = guest::load<uint32_t>(ex ? t + 12 : t);
	uint16_t n = guest::load<uint16_t>(ex ? t + 16 : t + 8);
	uint32_t p = ex ? t + 26 : t + 18;
	wstr(p, nullptr); wstr(p, nullptr);
	std::string caption = wstr(p, nullptr);
	if (style & 0x40) { p += 2; if (ex) p += 4; wstr(p, nullptr); }
	struct Item { std::string cls, text; uint32_t style, id; int x, y, w, h; };
	std::vector<Item> items;
	for (uint16_t i = 0; i < n; i++)
	{
		p = (p + 3) & ~3u;
		Item it;
		if (ex)
		{
			it.style = guest::load<uint32_t>(p + 8);
			it.x = guest::load<int16_t>(p + 12); it.y = guest::load<int16_t>(p + 14); it.w = guest::load<int16_t>(p + 16); it.h = guest::load<int16_t>(p + 18);
			it.id = guest::load<uint32_t>(p + 20);
			p += 24;
		}
		else
		{
			it.style = guest::load<uint32_t>(p);
			it.x = guest::load<int16_t>(p + 8); it.y = guest::load<int16_t>(p + 10); it.w = guest::load<int16_t>(p + 12); it.h = guest::load<int16_t>(p + 14);
			it.id = guest::load<uint16_t>(p + 16);
			p += 18;
		}
		uint16_t ord = 0;
		it.cls = wstr(p, &ord);
		if (it.cls.empty()) it.cls = atomClass(ord);
		uint16_t tord = 0;
		it.text = wstr(p, &tord);
		uint16_t extra = guest::load<uint16_t>(p);
		p += 2 + extra;
		items.push_back(it);
		uint32_t bs = it.style & 0xf;
		if (lower(it.cls) == "button" && bs == 1 /*BS_DEFPUSHBUTTON*/) defId = it.id;
	}
	// the dialog window (not visible), then its controls
	uint32_t saveEax = c->r[EAX];
	createWindow(c, 0, "#32770", caption, style & ~0x10000000u, 0, 0, 640, 480, parent, 0, inst, param);
	uint32_t dlg = c->r[EAX];
	c->r[EAX] = saveEax;
	if (!dlg) return 0;
	{
		std::lock_guard<std::recursive_mutex> g(mu);
		if (Wnd* d = wnd(dlg)) { d->dlgProc = dlgProc; if (d->extra.size() >= 8) memcpy(&d->extra[4], &dlgProc, 4); }
	}
	uint32_t first = 0;
	for (auto& it : items)
	{
		createWindow(c, 0, it.cls, it.text, (it.style | 0x40000000u) & ~0x10000000u, it.x * 2, it.y * 2, it.w * 2, it.h * 2, dlg, it.id, inst, 0);
		if (!first) first = c->r[EAX];
		c->r[EAX] = saveEax;
	}
	send(dlg, 0x0110, first, param);   // WM_INITDIALOG
	log("dialog '%s' (%zu controls) created: default button %u", caption.c_str(), items.size(), defId);
	return dlg;
}
IMP_STD(U, CreateDialogIndirectParamA, 5)
{
	uint32_t defId = 1;
	uint32_t dlg = createDialog(c, ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), defId);
	if (dlg)
	{
		// an error window: its text goes into the log (it is the game's error report); the start-up dialog that the
		// game shows again after it is then answered with Quit, so a failing start does not loop forever
		static bool sawError = false;
		{
			std::lock_guard<std::recursive_mutex> g(mu);
			Wnd* d = wnd(dlg);
			bool isError = d && lower(d->text).find("error") != std::string::npos;
			if (isError)
			{
				sawError = true;
				for (auto& [h, w] : wnds)
					if (!w.destroyed && w.parent == dlg && lower(w.cls) == "edit" && !w.text.empty())
					{
						std::string t = ansiToUtf8(w.text);
						for (auto& ch : t) if (ch == '\r') ch = ' ';
						size_t a = 0;
						while (a < t.size() && a < 4000) { size_t b = t.find('\n', a); if (b == std::string::npos) b = t.size(); if (b > a) log("error window: %s", t.substr(a, b - a).c_str()); a = b + 1; }
					}
			}
			else if (sawError)
				for (auto& [h, w] : wnds)
					if (!w.destroyed && w.parent == dlg && lower(w.cls) == "button" && lower(w.text).find("quit") != std::string::npos) { defId = w.id; log("dialog: the game failed before, answering Quit"); }
		}
		// answer it: the default button (IDOK when the template names none)
		uint32_t btn = 0;
		{ std::lock_guard<std::recursive_mutex> g(mu); for (auto& [h, w] : wnds) if (!w.destroyed && w.parent == dlg && w.id == defId) btn = h; }
		user32::post(dlg, 0x0111, defId & 0xffff, btn);   // WM_COMMAND, BN_CLICKED
		log("dialog: pressing button %u", defId);
	}
	SET(dlg);
}
// window procedure of dialogs: the dialog procedure first (DWL_DLGPROC), then the defaults
static void dialogProc(CPU* c)
{
	uint32_t h = ARG(0), msg = ARG(1), w = ARG(2), l = ARG(3);
	uint32_t dp = 0;
	{ std::lock_guard<std::recursive_mutex> g(mu); if (Wnd* x = wnd(h)) dp = x->dlgProc; }
	uint32_t r = dp ? callGuestRet(c, dp, {h, msg, w, l}, 16) : 0;
	if (msg == 0x0110) { SET(r); return; }   // WM_INITDIALOG: its own result
	if (r)
	{
		std::lock_guard<std::recursive_mutex> g(mu);
		Wnd* x = wnd(h);
		uint32_t res = 0;
		if (x && x->extra.size() >= 4) memcpy(&res, &x->extra[0], 4);   // DWL_MSGRESULT
		SET(res);
		return;
	}
	switch (msg)
	{
	case 0x0010: SET(0); return;                          // WM_CLOSE: the dialog procedure decides (IDCANCEL)
	case 0x0081: SET(1); return;                          // WM_NCCREATE
	case 0x000c: { std::lock_guard<std::recursive_mutex> g(mu); if (Wnd* x = wnd(h)) x->text = l ? gstr(l) : ""; SET(1); return; }
	}
	SET(0);
}
// window procedure of the standard controls: text, check state, list / combo items, trackbar position
static void controlProc(CPU* c)
{
	uint32_t h = ARG(0), msg = ARG(1), w = ARG(2), l = ARG(3);
	std::lock_guard<std::recursive_mutex> g(mu);
	Wnd* x = wnd(h);
	if (!x) { SET(0); return; }
	auto addItem = [&](int at) -> uint32_t {
		std::string str = l ? gstr(l) : "";
		if (at < 0 || at > (int)x->items.size()) at = (int)x->items.size();
		x->items.insert(x->items.begin() + at, str);
		x->itemData.insert(x->itemData.begin() + at, 0);
		return (uint32_t)at;
	};
	auto find = [&](int start, bool exact) -> uint32_t {
		std::string want = l ? gstr(l) : "";
		for (size_t k = 0; k < x->items.size(); k++)
		{
			size_t i = ((size_t)(start + 1) + k) % x->items.size();
			const std::string& it = x->items[i];
			if (exact ? strcasecmp(it.c_str(), want.c_str()) == 0 : strncasecmp(it.c_str(), want.c_str(), want.size()) == 0) return (uint32_t)i;
		}
		return 0xffffffffu;   // CB_ERR / LB_ERR
	};
	auto text = [&](int i, uint32_t out) -> uint32_t {
		if (i < 0 || i >= (int)x->items.size()) return 0xffffffffu;
		if (out) putStr(out, x->items[i]);
		return (uint32_t)x->items[i].size();
	};
	switch (msg)
	{
	case 0x0081: SET(1); return;                                          // WM_NCCREATE
	case 0x000c: x->text = l ? gstr(l) : ""; SET(1); return;              // WM_SETTEXT
	case 0x000d: if (!w) { SET(0); return; } SET(putStr(l, x->text.substr(0, w - 1))); return;   // WM_GETTEXT
	case 0x000e: SET(x->text.size()); return;
	// buttons
	case 0x00f0: SET(x->check); return;                                   // BM_GETCHECK
	case 0x00f1: x->check = w; SET(0); return;                            // BM_SETCHECK
	case 0x00f2: SET(x->check); return;                                   // BM_GETSTATE
	// combo boxes
	case 0x0143: SET(addItem(-1)); return;                                // CB_ADDSTRING
	case 0x0144: if (w < x->items.size()) { x->items.erase(x->items.begin() + w); x->itemData.erase(x->itemData.begin() + w); } SET(x->items.size()); return;
	case 0x0146: SET(x->items.size()); return;                            // CB_GETCOUNT
	case 0x0147: SET((uint32_t)x->cur); return;                           // CB_GETCURSEL
	case 0x0148: SET(text((int)w, l)); return;                            // CB_GETLBTEXT
	case 0x0149: SET(text((int)w, 0)); return;                            // CB_GETLBTEXTLEN
	case 0x014a: SET(addItem((int)w)); return;                            // CB_INSERTSTRING
	case 0x014b: x->items.clear(); x->itemData.clear(); x->cur = -1; SET(0); return;   // CB_RESETCONTENT
	case 0x014c: SET(find((int)w, false)); return;                        // CB_FINDSTRING
	case 0x014d: { uint32_t i = find((int)w, false); if (i != 0xffffffffu) x->cur = (int)i; SET(i); return; }   // CB_SELECTSTRING
	case 0x014e: x->cur = w < x->items.size() ? (int)w : -1; SET(x->cur < 0 ? 0xffffffffu : (uint32_t)x->cur); return;   // CB_SETCURSEL
	case 0x0150: SET(w < x->itemData.size() ? x->itemData[w] : 0xffffffffu); return;   // CB_GETITEMDATA
	case 0x0151: if (w < x->itemData.size()) x->itemData[w] = l; SET(0); return;       // CB_SETITEMDATA
	case 0x0157: SET(0); return;                                          // CB_GETDROPPEDSTATE
	case 0x0158: SET(find((int)w, true)); return;                         // CB_FINDSTRINGEXACT
	// list boxes
	case 0x0180: SET(addItem(-1)); return;                                // LB_ADDSTRING
	case 0x0181: SET(addItem((int)w)); return;                            // LB_INSERTSTRING
	case 0x0182: if (w < x->items.size()) { x->items.erase(x->items.begin() + w); x->itemData.erase(x->itemData.begin() + w); } SET(x->items.size()); return;
	case 0x0184: x->items.clear(); x->itemData.clear(); x->cur = -1; SET(0); return;   // LB_RESETCONTENT
	case 0x0186: x->cur = w < x->items.size() ? (int)w : -1; SET(0); return;           // LB_SETCURSEL
	case 0x0188: SET((uint32_t)x->cur); return;                           // LB_GETCURSEL
	case 0x0189: SET(text((int)w, l)); return;                            // LB_GETTEXT
	case 0x018a: SET(text((int)w, 0)); return;                            // LB_GETTEXTLEN
	case 0x018b: SET(x->items.size()); return;                            // LB_GETCOUNT
	case 0x0199: SET(w < x->itemData.size() ? x->itemData[w] : 0xffffffffu); return;   // LB_GETITEMDATA
	case 0x019a: if (w < x->itemData.size()) x->itemData[w] = l; SET(0); return;       // LB_SETITEMDATA
	case 0x01a2: SET(find((int)w, true)); return;                         // LB_FINDSTRINGEXACT
	// trackbars (WM_USER based)
	case 0x0400: SET((uint32_t)x->pos); return;                           // TBM_GETPOS
	case 0x0401: SET((uint32_t)x->rmin); return;
	case 0x0402: SET((uint32_t)x->rmax); return;
	case 0x0405: x->pos = (int)l; SET(0); return;                         // TBM_SETPOS
	case 0x0406: x->rmin = (int16_t)(l & 0xffff); x->rmax = (int16_t)(l >> 16); SET(0); return;   // TBM_SETRANGE
	case 0x0407: x->rmin = (int)l; SET(0); return;
	case 0x0408: x->rmax = (int)l; SET(0); return;
	}
	SET(0);
}
static uint32_t controlProcAddr() { static uint32_t a = imports::addDynamic(U, "(control window procedure)", controlProc, 16, 0); return a; }
static uint32_t dialogProcAddr() { static uint32_t a = imports::addDynamic(U, "DefDlgProcA", dialogProc, 16, 0); return a; }
IMP_STD(U, DefDlgProcA, 4) { dialogProc(c); }
IMP_STD(U, EndDialog, 2)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	if (Wnd* x = wnd(ARG(0))) x->dlgResult = ARG(1);
	log("EndDialog(%u)", ARG(1));
	SET(1);
}
static uint32_t dlgItem(uint32_t dlg, uint32_t id)
{
	std::lock_guard<std::recursive_mutex> g(mu);
	for (auto& [h, w] : wnds) if (!w.destroyed && w.parent == dlg && w.id == id) return h;
	return 0;
}
IMP_STD(U, CheckDlgButton, 3) { if (uint32_t h = dlgItem(ARG(0), ARG(1))) send(h, 0x00f1, ARG(2), 0); SET(1); }
IMP_STD(U, IsDlgButtonChecked, 2) { uint32_t h = dlgItem(ARG(0), ARG(1)); SET(h ? send(h, 0x00f0, 0, 0) : 0); }
IMP_STD(U, CheckRadioButton, 4) { for (uint32_t id = ARG(1); id <= ARG(2); id++) if (uint32_t h = dlgItem(ARG(0), id)) send(h, 0x00f1, id == ARG(3), 0); SET(1); }
IMP_STD(U, GetDlgItemTextA, 4)
{
	uint32_t h = dlgItem(ARG(0), ARG(1));
	if (!h || !ARG(3)) { if (ARG(3)) guest::store<uint8_t>(ARG(2), 0); SET(0); return; }
	std::lock_guard<std::recursive_mutex> g(mu);
	SET(putStr(ARG(2), wnd(h)->text.substr(0, ARG(3) - 1)));
}
IMP_STD(U, SetDlgItemTextA, 3) { uint32_t h = dlgItem(ARG(0), ARG(1)); std::lock_guard<std::recursive_mutex> g(mu); if (Wnd* x = wnd(h)) x->text = ARG(2) ? gstr(ARG(2)) : ""; SET(h != 0); }
IMP_STD(U, GetDlgItemInt, 4)
{
	uint32_t h = dlgItem(ARG(0), ARG(1));
	std::string t;
	{ std::lock_guard<std::recursive_mutex> g(mu); if (Wnd* x = wnd(h)) t = x->text; }
	if (ARG(2)) guest::store<uint32_t>(ARG(2), h && !t.empty());
	SET((uint32_t)atoi(t.c_str()));
}
IMP_STD(U, SetDlgItemInt, 4)
{
	uint32_t h = dlgItem(ARG(0), ARG(1));
	std::lock_guard<std::recursive_mutex> g(mu);
	if (Wnd* x = wnd(h)) x->text = ARG(3) ? std::to_string((int32_t)ARG(2)) : std::to_string(ARG(2));
	SET(h != 0);
}
IMP_STD(U, GetDialogBaseUnits, 0) { SET(8 | 16 << 16); }
IMP_STD(U, MapDialogRect, 2) { SET(1); }
IMP_STD(U, GetNextDlgTabItem, 3) { SET(0); }
IMP_STD(U, GetNextDlgGroupItem, 3) { SET(0); }
IMP_STD(U, MessageBoxA, 4)
{
	log("MessageBox [%s]: %s", ARG(2) ? gstr(ARG(2)).c_str() : "", ARG(1) ? gstr(ARG(1)).c_str() : "");
	uint32_t type = ARG(3) & 0xf;
	SET(type == 4 || type == 3 ? 6 : 1);   // MB_YESNO(CANCEL): IDYES, else IDOK
}
IMP_STD(U, MessageBeep, 1) { SET(1); }

// ---- menus: none (the game is full screen); handles are fake, queries say "empty"
IMP_STD(U, CreateMenu, 0) { SET(0x000b0001); }
IMP_STD(U, CreatePopupMenu, 0) { SET(0x000b0002); }
IMP_STD(U, LoadMenuA, 2) { SET(0); }
IMP_STD(U, DestroyMenu, 1) { SET(1); }
IMP_STD(U, GetMenu, 1) { SET(0); }
IMP_STD(U, SetMenu, 2) { SET(1); }
IMP_STD(U, GetSystemMenu, 2) { SET(0); }
IMP_STD(U, GetSubMenu, 2) { SET(0); }
IMP_STD(U, GetMenuItemCount, 1) { SET(0xffffffffu); }
IMP_STD(U, GetMenuItemID, 2) { SET(0xffffffffu); }
IMP_STD(U, GetMenuState, 3) { SET(0xffffffffu); }
IMP_STD(U, GetMenuStringA, 5) { SET(0); }
IMP_STD(U, GetMenuItemInfoA, 4) { SET(0); }
IMP_STD(U, AppendMenuA, 4) { SET(1); }
IMP_STD(U, InsertMenuA, 5) { SET(1); }
IMP_STD(U, InsertMenuItemA, 4) { SET(1); }
IMP_STD(U, ModifyMenuA, 5) { SET(1); }
IMP_STD(U, DeleteMenu, 3) { SET(1); }
IMP_STD(U, RemoveMenu, 3) { SET(1); }
IMP_STD(U, EnableMenuItem, 3) { SET(0); }
IMP_STD(U, CheckMenuItem, 3) { SET(0); }
IMP_STD(U, SetMenuItemBitmaps, 5) { SET(1); }
IMP_STD(U, GetMenuCheckMarkDimensions, 0) { SET(13 | 13 << 16); }
IMP_STD(U, DrawMenuBar, 1) { SET(1); }
IMP_STD(U, TrackPopupMenu, 7) { SET(0); }
IMP_STD(U, TrackPopupMenuEx, 6) { SET(0); }

// ---- scroll bars: none
IMP_STD(U, GetScrollInfo, 3) { SET(0); }
IMP_STD(U, SetScrollInfo, 4) { SET(0); }
IMP_STD(U, GetScrollPos, 2) { SET(0); }
IMP_STD(U, SetScrollPos, 4) { SET(0); }
IMP_STD(U, GetScrollRange, 4) { if (ARG(2)) guest::store<uint32_t>(ARG(2), 0); if (ARG(3)) guest::store<uint32_t>(ARG(3), 0); SET(1); }
IMP_STD(U, SetScrollRange, 5) { SET(1); }
IMP_STD(U, ShowScrollBar, 3) { SET(1); }
IMP_STD(U, ScrollWindow, 5) { SET(1); }
IMP_STD(U, ScrollWindowEx, 8) { SET(1); }

// ---- system
// GetSystemMetrics: SM_CXSCREEN 0, CYSCREEN 1, CXVSCROLL 2, CYHSCROLL 3, CYCAPTION 4, CXBORDER 5, CYBORDER 6, CXICON 11,
// CYICON 12, CXCURSOR 13, CYCURSOR 14, CYMENU 15, CXFULLSCREEN 16, CYFULLSCREEN 17, MOUSEPRESENT 19, CMOUSEBUTTONS 43
IMP_STD(U, GetSystemMetrics, 1)
{
	switch (ARG(0))
	{
	case 0: case 16: case 78: SET(user32::screenW); return;
	case 1: case 17: case 79: SET(user32::screenH); return;
	case 2: case 3: SET(16); return;
	case 4: SET(18); return;
	case 5: case 6: SET(1); return;
	case 7: case 8: SET(3); return;
	case 11: case 12: SET(32); return;
	case 13: case 14: SET(32); return;
	case 15: SET(19); return;
	case 19: SET(1); return;
	case 43: SET(3); return;
	case 49: case 50: SET(16); return;   // small icons
	case 80: SET(1); return;             // SM_CMONITORS
	}
	SET(0);
}
// SystemParametersInfoA: SPI_GETWORKAREA 0x30 (rect), SPI_GETSCREENSAVEACTIVE 0x10, others: zero the output
IMP_STD(U, SystemParametersInfoA, 4)
{
	uint32_t a = ARG(0), p = ARG(2);
	if (a == 0x30 && p) { storeRect(p, 0, 0, user32::screenW, user32::screenH); SET(1); return; }
	if (p && a < 0x2000 && (a & 1) == 0 && a != 0x2f) guest::store<uint32_t>(p, 0);   // GET* codes are even
	SET(1);
}
IMP_STD(U, GetSysColor, 1) { SET(0x00c0c0c0); }
IMP_STD(U, GetSysColorBrush, 1) { SET(0x000c0000 + ARG(0)); }
IMP_STD(U, LoadCursorA, 2) { SET(0x000d0000 + (ARG(1) & 0xffff)); }
IMP_STD(U, LoadIconA, 2) { SET(0x000e0000 + (ARG(1) & 0xffff)); }
IMP_STD(U, LoadBitmapA, 2) { SET(0x000f0000 + (ARG(1) & 0xffff)); }
IMP_STD(U, DestroyCursor, 1) { SET(1); }
IMP_STD(U, DestroyIcon, 1) { SET(1); }
IMP_STD(U, DrawIcon, 4) { SET(1); }
IMP_STD(U, SetCursor, 1) { static uint32_t cur = 0; uint32_t old = cur; cur = ARG(0); SET(old); }
IMP_STD(U, ShowCursor, 1) { static int n = 0; n += ARG(0) ? 1 : -1; SET((uint32_t)n); }
IMP_STD(U, GetCursorPos, 1) { guest::store<int32_t>(ARG(0), cursorX); guest::store<int32_t>(ARG(0) + 4, cursorY); SET(1); }
IMP_STD(U, SetCursorPos, 2) { cursorX = (int)ARG(0); cursorY = (int)ARG(1); SET(1); }
IMP_STD(U, ClipCursor, 1) { SET(1); }
IMP_STD(U, RegisterClipboardFormatA, 1) { static uint32_t n = 0xc100; SET(n++); }
IMP_STD(U, CountClipboardFormats, 0) { SET(0); }
IMP_STD(U, IsClipboardFormatAvailable, 1) { SET(0); }

// ---- keyboard (input arrives through user32::post from the platform layer; key state kept here)
namespace user32
{
uint8_t keyState[256];
void setKey(int vk, bool down) { if (vk > 0 && vk < 256) keyState[vk] = down ? 0x80 : 0; }
}
IMP_STD(U, GetKeyState, 1) { SET((uint32_t)(int32_t)(int8_t)user32::keyState[ARG(0) & 0xff] & 0xffff8000u); }
IMP_STD(U, GetAsyncKeyState, 1) { SET(user32::keyState[ARG(0) & 0xff] ? 0x8000u : 0); }
IMP_STD(U, GetKeyboardState, 1) { memcpy(guest::host(ARG(0)), user32::keyState, 256); SET(1); }
IMP_STD(U, MapVirtualKeyA, 2) { SET(ARG(0)); }
IMP_STD(U, ToAscii, 5)
{
	uint32_t vk = ARG(0);
	char ch = 0;
	if (vk >= 'A' && vk <= 'Z') ch = (char)(user32::keyState[0x10] ? vk : vk + 32);
	else if ((vk >= '0' && vk <= '9') || vk == ' ' || vk == 0x1b || vk == 0x0d || vk == 0x08 || vk == 0x09) ch = (char)vk;
	if (!ch) { SET(0); return; }
	guest::store<uint16_t>(ARG(3), (uint8_t)ch);
	SET(1);
}
IMP_STD(U, GetKeyNameTextA, 3)
{
	uint32_t sc = (ARG(0) >> 16) & 0xff;
	std::string n = "Key " + std::to_string(sc);
	if (!ARG(2)) { SET(0); return; }
	SET(putStr(ARG(1), n.substr(0, ARG(2) - 1)));
}

// ---- strings (cp1251)
static unsigned char lower1251(unsigned char ch) { return (ch >= 'A' && ch <= 'Z') || (ch >= 0xc0 && ch <= 0xdf) ? ch + 32 : ch == 0xa8 ? 0xb8 : ch; }
static unsigned char upper1251(unsigned char ch) { return (ch >= 'a' && ch <= 'z') || ch >= 0xe0 ? ch - 32 : ch == 0xb8 ? 0xa8 : ch; }
IMP_STD(U, CharLowerA, 1)
{
	if (ARG(0) < 0x10000) { SET(lower1251((unsigned char)ARG(0))); return; }
	for (uint32_t p = ARG(0); guest::load<uint8_t>(p); p++) guest::store<uint8_t>(p, lower1251(guest::load<uint8_t>(p)));
	SET(ARG(0));
}
IMP_STD(U, CharUpperA, 1)
{
	if (ARG(0) < 0x10000) { SET(upper1251((unsigned char)ARG(0))); return; }
	for (uint32_t p = ARG(0); guest::load<uint8_t>(p); p++) guest::store<uint8_t>(p, upper1251(guest::load<uint8_t>(p)));
	SET(ARG(0));
}
IMP_STD(U, CharLowerW, 1)
{
	auto lw = [](char16_t ch) -> char16_t { return (ch >= 'A' && ch <= 'Z') || (ch >= 0x410 && ch <= 0x42f) ? ch + 32 : ch; };
	if (ARG(0) < 0x10000) { SET(lw((char16_t)ARG(0))); return; }
	for (uint32_t p = ARG(0); guest::load<uint16_t>(p); p += 2) guest::store<uint16_t>(p, lw(guest::load<uint16_t>(p)));
	SET(ARG(0));
}
IMP_STD(U, CharUpperW, 1)
{
	auto up = [](char16_t ch) -> char16_t { return (ch >= 'a' && ch <= 'z') || (ch >= 0x430 && ch <= 0x44f) ? ch - 32 : ch; };
	if (ARG(0) < 0x10000) { SET(up((char16_t)ARG(0))); return; }
	for (uint32_t p = ARG(0); guest::load<uint16_t>(p); p += 2) guest::store<uint16_t>(p, up(guest::load<uint16_t>(p)));
	SET(ARG(0));
}
IMP_STD(U, CharNextA, 1) { SET(guest::load<uint8_t>(ARG(0)) ? ARG(0) + 1 : ARG(0)); }
IMP_STD(U, CharToOemA, 2) { putStr(ARG(1), gstr(ARG(0))); SET(1); }
IMP_STD(U, OemToCharA, 2) { putStr(ARG(1), gstr(ARG(0))); SET(1); }
// wsprintfA(buf, fmt, ...): cdecl
IMP_C(U, wsprintfA)
{
	ArgReader ap{c->r[ESP] + 12};
	std::string s = formatA(gstr(ARG(1)), ap);
	if (s.size() > 1023) s.resize(1023);
	SET(putStr(ARG(0), s));
}
// LoadStringA(inst, id, buf, size): string tables are RT_STRING (6) blocks of 16 counted UTF-16 strings
IMP_STD(U, LoadStringA, 4)
{
	uint32_t id = ARG(1), size = 0;
	uint32_t d = resourceData(ARG(0), 6, id / 16 + 1, &size);
	if (!d || !ARG(3)) { if (ARG(3)) guest::store<uint8_t>(ARG(2), 0); SET(0); return; }
	uint32_t p = d;
	for (uint32_t i = 0; i < id % 16; i++) p += 2 + 2 * guest::load<uint16_t>(p);
	uint16_t n = guest::load<uint16_t>(p);
	std::string s;
	for (uint16_t k = 0; k < n; k++)
	{
		char16_t ch = guest::load<uint16_t>(p + 2 + 2 * k);
		s += ch < 0x80 ? (char)ch : ch >= 0x410 && ch <= 0x44f ? (char)(0xc0 + ch - 0x410) : ch == 0x401 ? (char)0xa8 : ch == 0x451 ? (char)0xb8 : '?';
	}
	if (s.size() > ARG(3) - 1) s.resize(ARG(3) - 1);
	SET(putStr(ARG(2), s));
}

// ---- rectangles
static int32_t R(uint32_t p, int i) { return guest::load<int32_t>(p + 4 * i); }
IMP_STD(U, SetRect, 5) { storeRect(ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4)); SET(1); }
IMP_STD(U, SetRectEmpty, 1) { storeRect(ARG(0), 0, 0, 0, 0); SET(1); }
IMP_STD(U, CopyRect, 2) { storeRect(ARG(0), R(ARG(1), 0), R(ARG(1), 1), R(ARG(1), 2), R(ARG(1), 3)); SET(1); }
IMP_STD(U, IsRectEmpty, 1) { SET(R(ARG(0), 2) <= R(ARG(0), 0) || R(ARG(0), 3) <= R(ARG(0), 1)); }
IMP_STD(U, EqualRect, 2) { SET(memcmp(guest::host(ARG(0)), guest::host(ARG(1)), 16) == 0); }
IMP_STD(U, PtInRect, 3) { int x = (int)ARG(1), y = (int)ARG(2); SET(x >= R(ARG(0), 0) && x < R(ARG(0), 2) && y >= R(ARG(0), 1) && y < R(ARG(0), 3)); }
IMP_STD(U, OffsetRect, 3) { uint32_t p = ARG(0); int dx = (int)ARG(1), dy = (int)ARG(2); storeRect(p, R(p, 0) + dx, R(p, 1) + dy, R(p, 2) + dx, R(p, 3) + dy); SET(1); }
IMP_STD(U, InflateRect, 3) { uint32_t p = ARG(0); int dx = (int)ARG(1), dy = (int)ARG(2); storeRect(p, R(p, 0) - dx, R(p, 1) - dy, R(p, 2) + dx, R(p, 3) + dy); SET(1); }
IMP_STD(U, IntersectRect, 3)
{
	int l = std::max(R(ARG(1), 0), R(ARG(2), 0)), t = std::max(R(ARG(1), 1), R(ARG(2), 1)), r = std::min(R(ARG(1), 2), R(ARG(2), 2)), b = std::min(R(ARG(1), 3), R(ARG(2), 3));
	if (r <= l || b <= t) { storeRect(ARG(0), 0, 0, 0, 0); SET(0); return; }
	storeRect(ARG(0), l, t, r, b);
	SET(1);
}
IMP_STD(U, UnionRect, 3)
{
	storeRect(ARG(0), std::min(R(ARG(1), 0), R(ARG(2), 0)), std::min(R(ARG(1), 1), R(ARG(2), 1)), std::max(R(ARG(1), 2), R(ARG(2), 2)), std::max(R(ARG(1), 3), R(ARG(2), 3)));
	SET(1);
}

// ---- painting through USER32 (nothing visible: GDI is a stand-in)
IMP_STD(U, GetDC, 1) { SET(0x00dc0001); }
IMP_STD(U, GetDCEx, 3) { SET(0x00dc0001); }
IMP_STD(U, GetWindowDC, 1) { SET(0x00dc0001); }
IMP_STD(U, ReleaseDC, 2) { SET(1); }
IMP_STD(U, BeginPaint, 2) { memset(guest::host(ARG(1)), 0, 64); guest::store<uint32_t>(ARG(1), 0x00dc0001); SET(0x00dc0001); }
IMP_STD(U, EndPaint, 2) { SET(1); }
IMP_STD(U, FillRect, 3) { SET(1); }
IMP_STD(U, DrawTextA, 5) { SET(16); }
IMP_STD(U, DrawTextExA, 6) { SET(16); }
IMP_STD(U, DrawEdge, 4) { SET(1); }
IMP_STD(U, DrawFocusRect, 2) { SET(1); }
IMP_STD(U, GrayStringA, 9) { SET(1); }
IMP_STD(U, TabbedTextOutA, 8) { SET(0); }
IMP_STD(U, GetTabbedTextExtentA, 5) { SET(8 * ARG(2) | 16 << 16); }

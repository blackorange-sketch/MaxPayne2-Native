// DSOUND.dll / EAX.DLL: a software DirectSound (from RA3 Native, extended for Max Payne 2's sndmfc.dll).
// sndmfc enumerates with DSOUND #2 (DirectSoundEnumerateA) and creates the device through EAX.DLL #5
// (EAXDirectSoundCreate). The game's buffers live in guest memory; a mixer feeds an AAudio stream (on PC a thread
// mixes into nothing at real time, so positions and notifications advance the same way).
// Implemented: IDirectSound(8), IDirectSoundBuffer(8), IDirectSound3DBuffer (distance attenuation + pan),
// IDirectSound3DListener, IDirectSoundNotify (events at play offsets, for streamed music and dialogue).
// IKsPropertySet (EAX reverb) is refused: the game then runs without EAX.
#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "dsound_host.h"
#include "rt.h"

#define D "DSOUND.dll"
#define E "EAX.DLL"
using namespace rt;

namespace
{
const uint32_t DS_OK = 0, DSERR_NOINTERFACE = 0x80004002, DSERR_INVALIDPARAM = 0x80070057, DSERR_UNSUPPORTED = 0x80004001;
enum Kind { KDirectSound, KBuffer, K3DBuffer, KListener, KNotify, KCount };
struct Method { const char* name; int nargs; };
const std::vector<Method> kUnk = {{"QueryInterface", 2}, {"AddRef", 0}, {"Release", 0}};
std::vector<Method> cat(std::vector<Method> a, const std::vector<Method>& b) { a.insert(a.end(), b.begin(), b.end()); return a; }
const std::vector<Method> kDS = cat(kUnk, {{"CreateSoundBuffer", 3}, {"GetCaps", 1}, {"DuplicateSoundBuffer", 2}, {"SetCooperativeLevel", 2}, {"Compact", 0}, {"GetSpeakerConfig", 1}, {"SetSpeakerConfig", 1}, {"Initialize", 1}, {"VerifyCertification", 1}});
const std::vector<Method> kBuf = cat(kUnk, {{"GetCaps", 1}, {"GetCurrentPosition", 2}, {"GetFormat", 3}, {"GetVolume", 1}, {"GetPan", 1}, {"GetFrequency", 1}, {"GetStatus", 1}, {"Initialize", 2},
	{"Lock", 7}, {"Play", 3}, {"SetCurrentPosition", 1}, {"SetFormat", 1}, {"SetVolume", 1}, {"SetPan", 1}, {"SetFrequency", 1}, {"Stop", 0}, {"Unlock", 4}, {"Restore", 0},
	{"SetFX", 3}, {"AcquireResources", 3}, {"GetObjectInPath", 4}});
const std::vector<Method> k3D = cat(kUnk, {{"GetAllParameters", 1}, {"GetConeAngles", 2}, {"GetConeOrientation", 1}, {"GetConeOutsideVolume", 1}, {"GetMaxDistance", 1}, {"GetMinDistance", 1},
	{"GetMode", 1}, {"GetPosition", 1}, {"GetVelocity", 1}, {"SetAllParameters", 2}, {"SetConeAngles", 3}, {"SetConeOrientation", 4}, {"SetConeOutsideVolume", 2},
	{"SetMaxDistance", 2}, {"SetMinDistance", 2}, {"SetMode", 2}, {"SetPosition", 4}, {"SetVelocity", 4}});
const std::vector<Method> kLis = cat(kUnk, {{"GetAllParameters", 1}, {"GetDistanceFactor", 1}, {"GetDopplerFactor", 1}, {"GetOrientation", 2}, {"GetPosition", 1}, {"GetRolloffFactor", 1},
	{"GetVelocity", 1}, {"SetAllParameters", 2}, {"SetDistanceFactor", 2}, {"SetDopplerFactor", 2}, {"SetOrientation", 7}, {"SetPosition", 4}, {"SetRolloffFactor", 2},
	{"SetVelocity", 4}, {"CommitDeferredSettings", 0}});
const std::vector<Method> kNot = cat(kUnk, {{"SetNotificationPositions", 2}});
const std::vector<Method>* kMethods[KCount] = {&kDS, &kBuf, &k3D, &kLis, &kNot};
const char* kIface[KCount] = {"IDirectSound::", "IDirectSoundBuffer::", "IDirectSound3DBuffer::", "IDirectSound3DListener::", "IDirectSoundNotify::"};

struct Vec { float x = 0, y = 0, z = 0; };
struct Obj
{
	Kind kind;
	uint32_t addr = 0, ref = 1;
	Obj* owner = nullptr;   // 3D / notify interfaces: their buffer
	Obj* face3d = nullptr;  // buffer: its 3D interface (or the listener on the primary buffer)
	Obj* faceNotify = nullptr;
	// buffer
	uint32_t flags = 0, size = 0, data = 0;
	uint8_t fmt[18] = {};   // WAVEFORMATEX
	int channels = 2, bits = 16, rate = 44100;
	bool primary = false;
	// playback (guarded by mixMu)
	bool playing = false, looping = false;
	double pos = 0;   // in frames
	int volume = 0, pan = 0;   // millibels
	uint32_t freq = 0;   // 0 = native
	std::vector<std::pair<uint32_t, uint32_t>> notes;   // (byte offset or 0xffffffff = stop, event)
	// 3D
	Vec p; float minD = 1.f, maxD = 1e9f; uint32_t mode = 0;
};
struct Listener { Vec p, front{0, 0, 1}, top{0, 1, 0}; float rolloff = 1.f; } lis;

std::mutex mu, mixMu;
std::map<uint32_t, Obj*> objs;
std::vector<Obj*> playingList;

// host streams (movie sound): interleaved 16-bit PCM queued by the runtime, mixed like a playing buffer
struct HostStream { int rate = 44100, channels = 2; std::vector<int16_t> q; size_t head = 0; double frac = 0; float volume = 1.f; };
std::vector<HostStream*> hostStreams;
uint32_t vtables[KCount] = {};
std::vector<std::pair<Kind, std::string>> methodNames;
int outRate = 48000;

Obj* find(uint32_t a) { std::lock_guard<std::mutex> l(mu); auto it = objs.find(a); return it == objs.end() ? nullptr : it->second; }
float gainOf(int mb) { return mb <= -10000 ? 0.f : powf(10.f, mb / 2000.f); }
float fl(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
uint32_t ul(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }

// 3D: inverse-distance attenuation (DirectSound's model) and a pan from the listener's right axis
void spatial(const Obj* b, float& gl, float& gr)
{
	gl = gr = 1.f;
	const Obj* s = b->face3d;
	if (!s || s->mode == 2 /*DISABLE*/) return;
	Vec d = s->p;
	if (s->mode != 1 /*HEADRELATIVE*/) { d.x -= lis.p.x; d.y -= lis.p.y; d.z -= lis.p.z; }
	float dist = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
	float dc = std::min(std::max(dist, s->minD), s->maxD);
	float g = s->minD / (s->minD + lis.rolloff * (dc - s->minD));
	float side = 0;
	if (dist > 1e-4f)
	{
		Vec f = lis.front, t = lis.top;
		Vec r{t.y * f.z - t.z * f.y, t.z * f.x - t.x * f.z, t.x * f.y - t.y * f.x};   // top x front = right (left-handed)
		float rl = sqrtf(r.x * r.x + r.y * r.y + r.z * r.z);
		if (s->mode == 1) side = d.x / dist;
		else if (rl > 1e-6f) side = (d.x * r.x + d.y * r.y + d.z * r.z) / (rl * dist);
	}
	gl = g * std::min(1.f, 1.f - side * 0.7f);
	gr = g * std::min(1.f, 1.f + side * 0.7f);
}

// mixes every playing buffer into acc (stereo float); fires notifications as the play cursor passes them
void mix(float* acc, int frames)
{
	std::fill(acc, acc + (size_t)frames * 2, 0.f);
	std::vector<uint32_t> fire;
	{
		std::lock_guard<std::mutex> l(mixMu);
		for (size_t bi = 0; bi < playingList.size();)
		{
			Obj* b = playingList[bi];
			if (!b->playing || !b->data || b->size == 0) { playingList.erase(playingList.begin() + bi); continue; }
			const uint8_t* src = (const uint8_t*)guest::host(b->data);
			int bytesPer = b->bits / 8 * b->channels;
			uint32_t totalFrames = b->size / bytesPer;
			double step = (double)(b->freq ? b->freq : b->rate) / outRate;
			float g = gainOf(b->volume), pl = 1.f, pr = 1.f, sl, sr;
			if (b->pan > 0) pl = gainOf(-b->pan); else if (b->pan < 0) pr = gainOf(b->pan);
			spatial(b, sl, sr);
			pl *= g * sl; pr *= g * sr;
			uint32_t startByte = (uint32_t)b->pos * bytesPer;
			bool wrapped = false, stopped = false;
			for (int i = 0; i < frames; i++)
			{
				if (b->pos >= totalFrames)
				{
					if (b->looping) { b->pos -= totalFrames; wrapped = true; }
					else { b->playing = false; b->pos = 0; stopped = true; break; }
				}
				uint32_t f = (uint32_t)b->pos;
				float lv, rv;
				if (b->bits == 16)
				{
					const int16_t* s = (const int16_t*)(src + (size_t)f * bytesPer);
					lv = s[0] / 32768.f; rv = b->channels >= 2 ? s[1] / 32768.f : lv;
				}
				else
				{
					const uint8_t* s = src + (size_t)f * bytesPer;
					lv = (s[0] - 128) / 128.f; rv = b->channels >= 2 ? (s[1] - 128) / 128.f : lv;
				}
				acc[2 * i] += lv * pl;
				acc[2 * i + 1] += rv * pr;
				b->pos += step;
			}
			if (!b->notes.empty())
			{
				uint32_t endByte = (uint32_t)b->pos * bytesPer;
				for (auto& [off, ev] : b->notes)
				{
					if (off == 0xffffffffu) { if (stopped) fire.push_back(ev); continue; }
					bool passed = wrapped ? (off >= startByte || off < endByte) : (off >= startByte && off < endByte);
					if (stopped) passed = off >= startByte;
					if (passed) fire.push_back(ev);
				}
			}
			bi++;
		}
	}
	{
		std::lock_guard<std::mutex> l(mixMu);
		for (HostStream* h : hostStreams)
		{
			double step = (double)h->rate / outRate;
			int ch = h->channels;
			for (int i = 0; i < frames; i++)
			{
				size_t f = h->head + (size_t)h->frac * ch;
				if (f + ch > h->q.size()) break;   // starved: silence
				float lv = h->q[f] / 32768.f, rv = ch >= 2 ? h->q[f + 1] / 32768.f : lv;
				acc[2 * i] += lv * h->volume;
				acc[2 * i + 1] += rv * h->volume;
				h->frac += step;
			}
			size_t used = (size_t)h->frac;
			h->head += used * ch;
			h->frac -= (double)used;
			if (h->head > (1u << 16)) { h->q.erase(h->q.begin(), h->q.begin() + (long)h->head); h->head = 0; }
		}
	}
	for (uint32_t ev : fire) eventSet(ev);
}

#ifdef __ANDROID__
AAudioStream* stream = nullptr;
aaudio_data_callback_result_t audioCb(AAudioStream*, void*, void* audio, int32_t frames)
{
	static std::vector<float> acc;
	acc.resize((size_t)frames * 2);
	mix(acc.data(), frames);
	int16_t* out = (int16_t*)audio;
	for (int i = 0; i < frames * 2; i++) out[i] = (int16_t)std::max(-32768.f, std::min(32767.f, acc[i] * 32767.f));
	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
void startAudio()
{
	static bool tried = false;
	if (tried) return;
	tried = true;
	AAudioStreamBuilder* b = nullptr;
	if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) { log("dsound: AAudio builder failed"); return; }
	AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
	AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
	AAudioStreamBuilder_setChannelCount(b, 2);
	AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_NONE);
	AAudioStreamBuilder_setDataCallback(b, audioCb, nullptr);
	aaudio_result_t r = AAudioStreamBuilder_openStream(b, &stream);
	AAudioStreamBuilder_delete(b);
	if (r != AAUDIO_OK) { log("dsound: AAudio open failed: %s", AAudio_convertResultToText(r)); stream = nullptr; return; }
	outRate = AAudioStream_getSampleRate(stream);
	r = AAudioStream_requestStart(stream);
	log("dsound: AAudio stream %d Hz, start %s", outRate, r == AAUDIO_OK ? "ok" : AAudio_convertResultToText(r));
}
#else
void startAudio()
{
	static bool started = false;
	if (started) return;
	started = true;
	std::thread([] {
		std::vector<float> acc(480 * 2);
		auto next = std::chrono::steady_clock::now();
		for (;;) { next += std::chrono::milliseconds(10); mix(acc.data(), 480); std::this_thread::sleep_until(next); }
	}).detach();
	log("dsound: silent mixer at %d Hz (no audio device on this host)", outRate);
}
#endif

void dispatch(CPU* c);

uint32_t vtableFor(Kind k)
{
	if (vtables[k]) return vtables[k];
	const std::vector<Method>& ms = *kMethods[k];
	uint32_t vt = gmalloc(4 * (uint32_t)ms.size());
	for (size_t i = 0; i < ms.size(); i++)
	{
		methodNames.push_back({k, ms[i].name});
		uint32_t stub = imports::addDynamic("dsound.dll", std::string(kIface[k]) + ms[i].name, dispatch, 4 * (ms[i].nargs + 1), (uint32_t)methodNames.size() - 1);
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
void destroy(Obj* o)
{
	{ std::lock_guard<std::mutex> l(mu); objs.erase(o->addr); }
	gfree(o->addr);
	delete o;
}

void parseFormat(Obj* b, uint32_t pwfx)
{
	if (!pwfx) return;
	memcpy(b->fmt, guest::host(pwfx), 16);
	b->channels = guest::load<uint16_t>(pwfx + 2);
	b->rate = guest::load<uint32_t>(pwfx + 4);
	b->bits = guest::load<uint16_t>(pwfx + 14);
	if (b->channels < 1) b->channels = 1;
	if (b->bits != 8) b->bits = 16;
}

// IIDs (first dword): IUnknown 0, IDirectSound 279afa83, IDirectSound8 c50a7e93, IDirectSoundBuffer 279afa85,
// IDirectSoundBuffer8 6825a449, IDirectSound3DBuffer 279afa86, IDirectSound3DListener 279afa84, IDirectSoundNotify b0210783
void queryInterface(CPU* c, Obj* o)
{
	uint32_t iid = ARG(1), d1 = guest::load<uint32_t>(iid);
	Obj* buf = o->owner ? o->owner : o;
	Obj* r = nullptr;
	if (d1 == 0) r = o;
	else if (o->kind == KDirectSound && (d1 == 0x279afa83 || d1 == 0xc50a7e93)) r = o;
	else if (buf->kind == KBuffer && (d1 == 0x279afa85 || d1 == 0x6825a449)) r = buf;
	else if (buf->kind == KBuffer && !buf->primary && d1 == 0x279afa86 && (buf->flags & 0x10 /*CTRL3D*/))
	{
		if (!buf->face3d) { buf->face3d = make(K3DBuffer); buf->face3d->owner = buf; buf->face3d->ref = 0; }
		r = buf->face3d;
	}
	else if (buf->kind == KBuffer && buf->primary && d1 == 0x279afa84)
	{
		if (!buf->face3d) { buf->face3d = make(KListener); buf->face3d->owner = buf; buf->face3d->ref = 0; }
		r = buf->face3d;
	}
	else if (buf->kind == KBuffer && !buf->primary && d1 == 0xb0210783)
	{
		if (!buf->faceNotify) { buf->faceNotify = make(KNotify); buf->faceNotify->owner = buf; buf->faceNotify->ref = 0; }
		r = buf->faceNotify;
	}
	static int logged = 0;
	if (logged++ < 30 || !r) { static int miss = 0; if (r || miss++ < 20) log("dsound: QueryInterface %08x on %s -> %s", d1, kIface[o->kind], r ? kIface[r->kind] : "E_NOINTERFACE"); }
	if (r) { r->ref++; if (r != o && r->owner) r->owner->ref++; guest::store<uint32_t>(ARG(2), r->addr); SET(DS_OK); }
	else { guest::store<uint32_t>(ARG(2), 0); SET(DSERR_NOINTERFACE); }
}

void releaseBuffer(Obj* o)
{
	{ std::lock_guard<std::mutex> l(mixMu); o->playing = false; playingList.erase(std::remove(playingList.begin(), playingList.end(), o), playingList.end()); }
	if (o->face3d) destroy(o->face3d);
	if (o->faceNotify) destroy(o->faceNotify);
	if (o->data) gfree(o->data);
	destroy(o);
}

void dispatch(CPU* c)
{
	auto& mn = methodNames[imports::current->user];
	const std::string& m = mn.second;
	Obj* o = find(ARG(0));
	if (imports::current->calls == 1) log("dsound: first call %s", imports::current->name.c_str());
	if (!o) { SET(DSERR_INVALIDPARAM); return; }
	if (m == "QueryInterface") { queryInterface(c, o); return; }
	if (m == "AddRef") { if (o->owner) o->owner->ref++; SET(++o->ref); return; }
	if (m == "Release")
	{
		if (o->owner)   // an interface of a buffer: the buffer's count decides
		{
			Obj* b = o->owner;
			if (o->ref) o->ref--;
			uint32_t r = o->ref;
			if (--b->ref == 0) releaseBuffer(b);
			SET(r);
			return;
		}
		uint32_t r = --o->ref;
		if (r == 0 && o->kind == KBuffer) releaseBuffer(o);
		SET(r);
		return;
	}
	if (o->kind == KDirectSound)
	{
		if (m == "CreateSoundBuffer")
		{
			uint32_t desc = ARG(1), out = ARG(2);
			if (!desc || !out) { SET(DSERR_INVALIDPARAM); return; }
			Obj* b = make(KBuffer);
			b->flags = guest::load<uint32_t>(desc + 4);
			b->size = guest::load<uint32_t>(desc + 8);
			b->primary = (b->flags & 1) != 0;
			parseFormat(b, guest::load<uint32_t>(desc + 16));
			if (!b->primary)
			{
				if (!b->size || b->size > (64u << 20)) { destroy(b); SET(DSERR_INVALIDPARAM); return; }
				b->data = gmalloc(b->size);
				memset(guest::host(b->data), b->bits == 8 ? 0x80 : 0, b->size);
			}
			static int n = 0;
			if (n++ < 40) log("dsound: CreateSoundBuffer flags %x size %u %d ch %d bit %d Hz%s", b->flags, b->size, b->channels, b->bits, b->rate, b->primary ? " (primary)" : "");
			guest::store<uint32_t>(out, b->addr);
			startAudio();
			SET(DS_OK);
			return;
		}
		if (m == "DuplicateSoundBuffer")
		{
			Obj* s = find(ARG(1));
			if (!s || !ARG(2)) { SET(DSERR_INVALIDPARAM); return; }
			Obj* b = make(KBuffer);
			b->flags = s->flags; b->size = s->size; b->primary = s->primary; memcpy(b->fmt, s->fmt, 18); b->channels = s->channels; b->bits = s->bits; b->rate = s->rate;
			if (s->data) { b->data = gmalloc(b->size); memcpy(guest::host(b->data), guest::host(s->data), b->size); }
			guest::store<uint32_t>(ARG(2), b->addr);
			SET(DS_OK);
			return;
		}
		if (m == "GetCaps")
		{
			uint32_t p = ARG(1);
			if (!p) { SET(DSERR_INVALIDPARAM); return; }
			uint32_t sz = guest::load<uint32_t>(p);
			memset(guest::host(p), 0, std::min(sz, 96u));
			guest::store<uint32_t>(p, sz);
			guest::store<uint32_t>(p + 4, 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x200 | 0x400 | 0x800);
			guest::store<uint32_t>(p + 8, 8000); guest::store<uint32_t>(p + 12, 192000);
			// hardware mixing slots (the game sizes its voice pools from them): plenty, all "free"
			guest::store<uint32_t>(p + 20, 64); guest::store<uint32_t>(p + 24, 64); guest::store<uint32_t>(p + 28, 64);
			guest::store<uint32_t>(p + 32, 64); guest::store<uint32_t>(p + 36, 64); guest::store<uint32_t>(p + 40, 64);
			SET(DS_OK);
			return;
		}
		if (m == "GetSpeakerConfig") { if (ARG(1)) guest::store<uint32_t>(ARG(1), 4 /*STEREO*/); SET(DS_OK); return; }
		SET(DS_OK);   // SetCooperativeLevel, Compact, SetSpeakerConfig, Initialize, VerifyCertification
		return;
	}
	if (o->kind == KNotify)
	{
		// SetNotificationPositions(count, DSBPOSITIONNOTIFY[] {offset, event})
		std::lock_guard<std::mutex> l(mixMu);
		o->owner->notes.clear();
		for (uint32_t i = 0; i < ARG(1); i++) o->owner->notes.push_back({guest::load<uint32_t>(ARG(2) + 8 * i), guest::load<uint32_t>(ARG(2) + 8 * i + 4)});
		static int n = 0;
		if (n++ < 10) log("dsound: %u notification positions on a %u-byte buffer", ARG(1), o->owner->size);
		SET(DS_OK);
		return;
	}
	if (o->kind == K3DBuffer)
	{
		std::lock_guard<std::mutex> l(mixMu);
		auto putVec = [](uint32_t a, const Vec& v) { if (a) { guest::store<uint32_t>(a, ul(v.x)); guest::store<uint32_t>(a + 4, ul(v.y)); guest::store<uint32_t>(a + 8, ul(v.z)); } };
		if (m == "SetPosition") o->p = {fl(ARG(1)), fl(ARG(2)), fl(ARG(3))};
		else if (m == "SetMinDistance") o->minD = std::max(1e-3f, fl(ARG(1)));
		else if (m == "SetMaxDistance") o->maxD = fl(ARG(1));
		else if (m == "SetMode") o->mode = ARG(1);
		else if (m == "SetAllParameters")
		{
			uint32_t p = ARG(1);   // DS3DBUFFER: size, position, velocity, cone angles x2, orientation, outside volume, min, max, mode
			o->p = {fl(guest::load<uint32_t>(p + 4)), fl(guest::load<uint32_t>(p + 8)), fl(guest::load<uint32_t>(p + 12))};
			o->minD = std::max(1e-3f, fl(guest::load<uint32_t>(p + 48))); o->maxD = fl(guest::load<uint32_t>(p + 52)); o->mode = guest::load<uint32_t>(p + 56);
		}
		else if (m == "GetPosition") putVec(ARG(1), o->p);
		else if (m == "GetVelocity") putVec(ARG(1), {});
		else if (m == "GetConeOrientation") putVec(ARG(1), {0, 0, 1});
		else if (m == "GetMinDistance") { if (ARG(1)) guest::store<uint32_t>(ARG(1), ul(o->minD)); }
		else if (m == "GetMaxDistance") { if (ARG(1)) guest::store<uint32_t>(ARG(1), ul(o->maxD)); }
		else if (m == "GetMode") { if (ARG(1)) guest::store<uint32_t>(ARG(1), o->mode); }
		else if (m == "GetConeAngles") { if (ARG(1)) guest::store<uint32_t>(ARG(1), 360); if (ARG(2)) guest::store<uint32_t>(ARG(2), 360); }
		else if (m == "GetConeOutsideVolume") { if (ARG(1)) guest::store<int32_t>(ARG(1), 0); }
		else if (m == "GetAllParameters")
		{
			uint32_t p = ARG(1);
			if (p) { memset(guest::host(p + 4), 0, 60); putVec(p + 4, o->p); guest::store<uint32_t>(p + 28, 360); guest::store<uint32_t>(p + 32, 360); guest::store<uint32_t>(p + 44, ul(1.f));
				guest::store<uint32_t>(p + 48, ul(o->minD)); guest::store<uint32_t>(p + 52, ul(o->maxD)); guest::store<uint32_t>(p + 56, o->mode); }
		}
		SET(DS_OK);   // velocity and cones: accepted, not modelled
		return;
	}
	if (o->kind == KListener)
	{
		std::lock_guard<std::mutex> l(mixMu);
		auto putVec = [](uint32_t a, const Vec& v) { if (a) { guest::store<uint32_t>(a, ul(v.x)); guest::store<uint32_t>(a + 4, ul(v.y)); guest::store<uint32_t>(a + 8, ul(v.z)); } };
		if (m == "SetPosition") lis.p = {fl(ARG(1)), fl(ARG(2)), fl(ARG(3))};
		else if (m == "SetOrientation") { lis.front = {fl(ARG(1)), fl(ARG(2)), fl(ARG(3))}; lis.top = {fl(ARG(4)), fl(ARG(5)), fl(ARG(6))}; }
		else if (m == "SetRolloffFactor") lis.rolloff = fl(ARG(1));
		else if (m == "SetAllParameters")
		{
			uint32_t p = ARG(1);   // DS3DLISTENER: size, position, velocity, front, top, distance, rolloff, doppler
			auto v = [&](uint32_t a) { return Vec{fl(guest::load<uint32_t>(a)), fl(guest::load<uint32_t>(a + 4)), fl(guest::load<uint32_t>(a + 8))}; };
			lis.p = v(p + 4); lis.front = v(p + 28); lis.top = v(p + 40); lis.rolloff = fl(guest::load<uint32_t>(p + 56));
		}
		else if (m == "GetPosition") putVec(ARG(1), lis.p);
		else if (m == "GetVelocity") putVec(ARG(1), {});
		else if (m == "GetOrientation") { putVec(ARG(1), lis.front); putVec(ARG(2), lis.top); }
		else if (m == "GetRolloffFactor") { if (ARG(1)) guest::store<uint32_t>(ARG(1), ul(lis.rolloff)); }
		else if (m == "GetDistanceFactor" || m == "GetDopplerFactor") { if (ARG(1)) guest::store<uint32_t>(ARG(1), ul(1.f)); }
		else if (m == "GetAllParameters")
		{
			uint32_t p = ARG(1);
			if (p) { memset(guest::host(p + 4), 0, 60); putVec(p + 4, lis.p); putVec(p + 28, lis.front); putVec(p + 40, lis.top);
				guest::store<uint32_t>(p + 52, ul(1.f)); guest::store<uint32_t>(p + 56, ul(lis.rolloff)); guest::store<uint32_t>(p + 60, ul(1.f)); }
		}
		SET(DS_OK);
		return;
	}
	// buffer
	std::lock_guard<std::mutex> l(mixMu);
	uint32_t bpf = std::max(1, o->bits / 8 * o->channels);
	if (m == "GetCurrentPosition")
	{
		uint32_t play = o->primary ? 0 : (uint32_t)(o->pos * bpf) % std::max(1u, o->size);
		play -= play % bpf;
		uint32_t lead = std::min(o->size ? o->size : 0u, (uint32_t)(o->rate / 25) * bpf);   // 40 ms
		if (ARG(1)) guest::store<uint32_t>(ARG(1), play);
		if (ARG(2)) guest::store<uint32_t>(ARG(2), o->size ? (play + lead) % o->size : 0);
		SET(DS_OK);
	}
	else if (m == "GetStatus") { if (ARG(1)) guest::store<uint32_t>(ARG(1), (o->playing ? 1u : 0u) | (o->playing && o->looping ? 4u : 0u)); SET(DS_OK); }
	else if (m == "GetVolume") { if (ARG(1)) guest::store<int32_t>(ARG(1), o->volume); SET(DS_OK); }
	else if (m == "GetPan") { if (ARG(1)) guest::store<int32_t>(ARG(1), o->pan); SET(DS_OK); }
	else if (m == "GetFrequency") { if (ARG(1)) guest::store<uint32_t>(ARG(1), o->freq ? o->freq : o->rate); SET(DS_OK); }
	else if (m == "GetFormat")
	{
		uint32_t cap = ARG(2);
		if (ARG(1) && cap >= 18) { memcpy(guest::host(ARG(1)), o->fmt, 18); guest::store<uint16_t>(ARG(1) + 16, 0); }
		else if (ARG(1) && cap >= 16) memcpy(guest::host(ARG(1)), o->fmt, 16);
		if (ARG(3)) guest::store<uint32_t>(ARG(3), 18);
		SET(DS_OK);
	}
	else if (m == "GetCaps")
	{
		uint32_t p = ARG(1);
		if (p) { memset(guest::host(p), 0, 20); guest::store<uint32_t>(p, 20); guest::store<uint32_t>(p + 4, o->flags); guest::store<uint32_t>(p + 8, o->size); }
		SET(DS_OK);
	}
	else if (m == "Lock")
	{
		uint32_t off = ARG(1), bytes = ARG(2), p1 = ARG(3), l1 = ARG(4), p2 = ARG(5), l2 = ARG(6), flg = ARG(7);
		if (o->primary || !o->data) { SET(DSERR_INVALIDPARAM); return; }
		if (flg & 1) off = (uint32_t)(o->pos * bpf) % o->size;   // DSBLOCK_FROMWRITECURSOR
		if (flg & 2) { off = 0; bytes = o->size; }               // DSBLOCK_ENTIREBUFFER
		if (off >= o->size || bytes > o->size) { SET(DSERR_INVALIDPARAM); return; }
		uint32_t first = std::min(bytes, o->size - off);
		if (p1) guest::store<uint32_t>(p1, o->data + off);
		if (l1) guest::store<uint32_t>(l1, first);
		if (p2) guest::store<uint32_t>(p2, bytes > first ? o->data : 0);
		if (l2) guest::store<uint32_t>(l2, bytes - first);
		SET(DS_OK);
	}
	else if (m == "Unlock") SET(DS_OK);
	else if (m == "Play")
	{
		if (!o->primary)
		{
			o->looping = (ARG(3) & 1) != 0;
			if (!o->playing) { o->playing = true; playingList.push_back(o); }
		}
		SET(DS_OK);
	}
	else if (m == "Stop")
	{
		bool was = o->playing;
		o->playing = false;
		if (was) for (auto& [off, ev] : o->notes) if (off == 0xffffffffu) eventSet(ev);
		SET(DS_OK);
	}
	else if (m == "SetCurrentPosition") { o->pos = (double)(ARG(1) / bpf); SET(DS_OK); }
	else if (m == "SetVolume") { o->volume = (int32_t)ARG(1); SET(DS_OK); }
	else if (m == "SetPan") { o->pan = (int32_t)ARG(1); SET(DS_OK); }
	else if (m == "SetFrequency") { o->freq = ARG(1); if (o->freq == (uint32_t)o->rate) o->freq = 0; SET(DS_OK); }
	else if (m == "SetFormat") { parseFormat(o, ARG(1)); SET(DS_OK); }
	else if (m == "Restore" || m == "Initialize") SET(DS_OK);
	else SET(DSERR_UNSUPPORTED);   // SetFX, AcquireResources, GetObjectInPath
}

const uint8_t kDevGuid[16] = {0x41, 0x6e, 0x64, 0x72, 0x6f, 0x69, 0x64, 0x41, 0x75, 0x64, 0x69, 0x6f, 0x30, 0x30, 0x30, 0x31};

void create(CPU* c, const char* via)
{
	static int n = 0;
	if (n++ < 10) log("dsound: %s from %x", via, guest::load<uint32_t>(c->r[ESP]));
	if (!ARG(1)) { SET(DSERR_INVALIDPARAM); return; }
	Obj* o = make(KDirectSound);
	guest::store<uint32_t>(ARG(1), o->addr);
	SET(DS_OK);
}

// DirectSoundEnumerate(callback, context): the primary device (NULL guid), then one real device
void enumerate(CPU* c, bool wide)
{
	uint32_t cb = ARG(0), ctx = ARG(1);
	static uint32_t guidMem = 0, strs[2][3] = {};
	if (!guidMem)
	{
		guidMem = gmalloc(16); memcpy(guest::host(guidMem), kDevGuid, 16);
		auto str = [](const char* s, bool w) {
			uint32_t n = (uint32_t)strlen(s) + 1, p = gmalloc(w ? 2 * n : n);
			for (uint32_t i = 0; i < n; i++) { if (w) guest::store<uint16_t>(p + 2 * i, (uint16_t)s[i]); else guest::store<uint8_t>(p + i, (uint8_t)s[i]); }
			return p;
		};
		for (int w = 0; w < 2; w++) { strs[w][0] = str("Primary Sound Driver", w); strs[w][1] = str("Android Audio", w); strs[w][2] = str("", w); }
	}
	const uint32_t* s = strs[wide ? 1 : 0];
	log("dsound: DirectSoundEnumerate%s from %x callback %x", wide ? "W" : "A", guest::load<uint32_t>(c->r[ESP]), cb);
	if (cb)
	{
		uint32_t r = callGuestRet(c, cb, {0, s[0], s[2], ctx}, 16);
		if (r) callGuestRet(c, cb, {guidMem, s[1], s[2], ctx}, 16);
	}
	SET(DS_OK);
}
}

IMP_ID(D, "#1", DirectSoundCreate, 12) { create(c, "DirectSoundCreate"); }
IMP_ID(D, "#11", DirectSoundCreate8, 12) { create(c, "DirectSoundCreate8"); }
IMP_ID(D, "#2", DirectSoundEnumerateA, 8) { enumerate(c, false); }
IMP_ID(D, "#3", DirectSoundEnumerateW, 8) { enumerate(c, true); }
IMP_ID(D, "#6", DirectSoundCaptureCreate, 12) { if (ARG(1)) guest::store<uint32_t>(ARG(1), 0); SET(0x88780078); }
IMP_ID(D, "#7", DirectSoundCaptureEnumerateA, 8) { SET(0); }
IMP_ID(D, "#8", DirectSoundCaptureEnumerateW, 8) { SET(0); }
IMP_ID(D, "#9", GetDeviceID, 8) { if (ARG(1)) memcpy(guest::host(ARG(1)), kDevGuid, 16); SET(0); }
// EAX.DLL (Creative's EAX 2 wrapper around DirectSound): the same device; its property sets are refused per buffer
IMP_ID(E, "#5", EAXDirectSoundCreate, 12) { create(c, "EAXDirectSoundCreate"); }
IMP_ID(E, "#6", EAXDirectSoundCreate8, 12) { create(c, "EAXDirectSoundCreate8"); }
IMP_ID(E, "#7", GetCurrentVersion, 8) { SET(0); }

#ifdef __ANDROID__
namespace rt { void audioPause(bool p) { if (stream) { aaudio_result_t r = p ? AAudioStream_requestPause(stream) : AAudioStream_requestStart(stream); log("dsound: stream %s: %s", p ? "paused" : "resumed", AAudio_convertResultToText(r)); } } }
#else
namespace rt { void audioPause(bool) {} }
#endif

namespace dsound
{
void* streamOpen(int rate, int channels)
{
	auto* h = new HostStream;
	h->rate = rate; h->channels = std::max(1, std::min(channels, 2));
	startAudio();
	std::lock_guard<std::mutex> l(mixMu);
	hostStreams.push_back(h);
	return h;
}
void streamWrite(void* s, const int16_t* pcm, int frames)
{
	auto* h = (HostStream*)s;
	std::lock_guard<std::mutex> l(mixMu);
	h->q.insert(h->q.end(), pcm, pcm + (size_t)frames * h->channels);
}
int streamQueued(void* s)
{
	auto* h = (HostStream*)s;
	std::lock_guard<std::mutex> l(mixMu);
	return (int)((h->q.size() - h->head) / h->channels);
}
void streamClose(void* s)
{
	auto* h = (HostStream*)s;
	{
		std::lock_guard<std::mutex> l(mixMu);
		hostStreams.erase(std::remove(hostStreams.begin(), hostStreams.end(), h), hostStreams.end());
	}
	delete h;
}
}

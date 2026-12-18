// Direct3D 8 -> render thread. The game thread records what the GL backend needs into a command buffer: state
// sections that changed since the last draw, the contents of textures and static buffers when their version
// changes, and for each draw a copy of the guest data it reads (dynamic vertices, indices, drawn-from-memory
// geometry). A render thread replays the buffer on glb:: (d3d8_gl.cpp) while the game prepares the next frame:
// the GL driver, copies and the backend's own work leave the game thread. Objects and shaders released by the
// game are deleted by the render thread after the commands that use them.
//
// MP2_RENDER_THREAD=0 runs the commands right away on the calling thread (the PC tests do).

#include "d3d8.h"
#include "gles_ctx.h"
#include "rt.h"
#include "guest.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace rt { void startCpuSampler(uint32_t tid); }   // rt.cpp: SIGPROF sampling of the calling thread
namespace d3d8
{
namespace glb
{
State rst;
}

namespace
{
using namespace rt;

enum Op : uint32_t { OP_INIT = 1, OP_RESIZE, OP_CLEAR, OP_STATE, OP_LIGHTS, OP_SHADERS, OP_UPLOAD, OP_DRAW, OP_PRESENT, OP_DESTROY, OP_DESTROY_SHADER, OP_SYNC, OP_CALL };

struct Buf
{
	std::vector<uint8_t> b;
	void put(const void* p, size_t n) { size_t o = b.size(); b.resize(o + n); memcpy(b.data() + o, p, n); }
	template <class T> void put(const T& v) { put(&v, sizeof v); }
	void clear() { b.clear(); }
};
struct Reader
{
	const uint8_t* p; const uint8_t* end;
	void get(void* d, size_t n) { memcpy(d, p, n); p += n; }
	template <class T> T get() { T v; get(&v, sizeof v); return v; }
	const uint8_t* skip(size_t n) { const uint8_t* r = p; p += n; return r; }
};

// ---- render side
std::unordered_map<Obj*, std::pair<uint32_t, std::vector<uint8_t>>> shadows;   // contents sent: version, bytes
struct Seg { uint32_t addr, size; const uint8_t* p; };
std::vector<Seg> segs;   // the current draw's guest data
std::atomic<bool> glReady{false};

void execute(const std::vector<uint8_t>& bytes)
{
	Reader r{bytes.data(), bytes.data() + bytes.size()};
	State& s = glb::rst;
	while (r.p < r.end)
	{
		Op op = r.get<Op>();
		switch (op)
		{
		case OP_INIT: glb::init(); glReady = glb::paced(); break;
		case OP_RESIZE: { uint32_t w = r.get<uint32_t>(), h = r.get<uint32_t>(); s.backW = w; s.backH = h; glb::resize(w, h); break; }
		case OP_CLEAR:
		{
			uint32_t count = r.get<uint32_t>(), flags = r.get<uint32_t>(), color = r.get<uint32_t>(), stencil = r.get<uint32_t>();
			float z = r.get<float>();
			const uint32_t* rects = (const uint32_t*)r.skip(count * 16);
			glb::clear(count, count ? rects : nullptr, flags, color, z, stencil);
			break;
		}
		case OP_STATE:
		{
			uint32_t mask = r.get<uint32_t>();
			if (mask & 1) r.get(s.rs, sizeof s.rs);
			if (mask & 2) r.get(s.tss, sizeof s.tss);
			if (mask & 4) r.get(s.tex, sizeof s.tex);
			if (mask & 8) r.get(s.streams, sizeof s.streams);
			if (mask & 16) { s.indices = r.get<Obj*>(); s.baseVertex = r.get<uint32_t>(); s.vs = r.get<uint32_t>(); s.ps = r.get<uint32_t>(); }
			if (mask & 32) r.get(s.vsConst, sizeof s.vsConst);
			if (mask & 64) r.get(s.psConst, sizeof s.psConst);
			if (mask & 128) r.get(s.transform, sizeof s.transform);
			if (mask & 256) r.get(s.material, sizeof s.material);
			if (mask & 512) r.get(s.clipPlane, sizeof s.clipPlane);
			if (mask & 1024) r.get(s.viewport, sizeof s.viewport);
			if (mask & 2048) { s.renderTarget = r.get<Obj*>(); s.depth = r.get<Obj*>(); s.backW = r.get<uint32_t>(); s.backH = r.get<uint32_t>(); }
			break;
		}
		case OP_LIGHTS:
		{
			uint32_t n = r.get<uint32_t>();
			s.lights.clear();
			for (uint32_t i = 0; i < n; i++) { uint32_t k = r.get<uint32_t>(); s.lights[k] = r.get<Light>(); }
			break;
		}
		case OP_SHADERS:
		{
			uint32_t n = r.get<uint32_t>();
			for (uint32_t i = 0; i < n; i++) { uint32_t k = r.get<uint32_t>(); s.shaders[k] = r.get<Shader*>(); }
			break;
		}
		case OP_UPLOAD:
		{
			Obj* o = r.get<Obj*>();
			uint32_t v = r.get<uint32_t>(), n = r.get<uint32_t>();
			auto& sh = shadows[o];
			sh.first = v;
			sh.second.assign(r.p, r.p + n);
			r.skip(n);
			break;
		}
		case OP_DRAW:
		{
			DrawCall d = r.get<DrawCall>();
			uint32_t n = r.get<uint32_t>();
			segs.clear();
			for (uint32_t i = 0; i < n; i++)
			{
				uint32_t a = r.get<uint32_t>(), sz = r.get<uint32_t>();
				segs.push_back({a, sz, r.skip(sz)});
			}
			glb::draw(d);
			segs.clear();
			break;
		}
		case OP_PRESENT: glb::present(); break;
		case OP_DESTROY:
		{
			Obj* o = r.get<Obj*>();
			glb::destroy(o);
			shadows.erase(o);
			for (int i = 0; i < 8; i++) if (s.tex[i] == o) s.tex[i] = nullptr;
			for (auto& st : s.streams) if (st.vb == o) st.vb = nullptr;
			if (s.indices == o) s.indices = nullptr;
			if (s.renderTarget == o) s.renderTarget = nullptr;
			if (s.depth == o) s.depth = nullptr;
			delete o;
			break;
		}
		case OP_DESTROY_SHADER:
		{
			Shader* sh = r.get<Shader*>();
			glb::destroyShader(sh);
			for (auto it = s.shaders.begin(); it != s.shaders.end();) if (it->second == sh) it = s.shaders.erase(it); else ++it;
			delete sh;
			break;
		}
		case OP_SYNC: break;
		case OP_CALL: { auto fn = r.get<void (*)(void*)>(); void* a = r.get<void*>(); fn(a); break; }
		}
	}
}

// ---- the thread and the buffers
bool threaded()
{
	static const bool t = [] {
		const char* e = getenv("MP2_RENDER_THREAD");
#ifdef __ANDROID__
		return !e || atoi(e) != 0;
#else
		return e && atoi(e) != 0;
#endif
	}();
	return t;
}
Buf rec;                       // being recorded (game thread)
std::vector<uint8_t> work;     // handed to the render thread
std::mutex mu;
std::condition_variable cv;
bool pending = false;          // work holds a buffer to run
bool started = false;

void renderLoop()
{
	glctx::boostThisThread(false);
	rt::startCpuSampler(9999);   // the render thread in the CPU profile as "thread 9999"
	for (;;)
	{
		std::unique_lock<std::mutex> l(mu);
		cv.wait(l, [] { return pending; });
		l.unlock();
		execute(work);
		l.lock();
		pending = false;
		cv.notify_all();
	}
}
// hand the recorded commands over; wait: until they ran (sync), else only until the previous batch is done
void submit(bool wait)
{
	if (!threaded()) { execute(rec.b); rec.clear(); return; }
	if (!started) { started = true; std::thread(renderLoop).detach(); }
	std::unique_lock<std::mutex> l(mu);
	cv.wait(l, [] { return !pending; });
	work.swap(rec.b);
	rec.clear();
	pending = true;
	cv.notify_all();
	if (wait) cv.wait(l, [] { return !pending; });
}

// ---- game side: what was sent last
State sent;
bool sentAny = false;
uint32_t sentStateV = 0, sentTransformV = 0, sentConstV = 0, sentLightV = 0;
std::unordered_map<uint32_t, Shader*> toldShaders;   // shader handle -> object the render thread knows
uint64_t sentLights = 0;
std::vector<std::pair<uint32_t, Light>> lightsCopy;

void syncState()
{
	uint32_t mask = 0;
	auto diff = [&](const void* a, const void* b, size_t n, uint32_t bit) { if (!sentAny || memcmp(a, b, n)) mask |= bit; };
	// the big blocks are compared only when a setter touched them since the last draw (most draws change little)
	bool sv = !sentAny || st.stateVersion != sentStateV, tv = !sentAny || st.transformVersion != sentTransformV, cv_ = !sentAny || st.constVersion != sentConstV;
	sentStateV = st.stateVersion; sentTransformV = st.transformVersion; sentConstV = st.constVersion;
	if (sv)
	{
		diff(st.rs, sent.rs, sizeof st.rs, 1);
		diff(st.tss, sent.tss, sizeof st.tss, 2);
		diff(st.tex, sent.tex, sizeof st.tex, 4);
	}
	diff(st.streams, sent.streams, sizeof st.streams, 8);
	if (!sentAny || st.indices != sent.indices || st.baseVertex != sent.baseVertex || st.vs != sent.vs || st.ps != sent.ps) mask |= 16;
	if (cv_)
	{
		diff(st.vsConst, sent.vsConst, sizeof st.vsConst, 32);
		diff(st.psConst, sent.psConst, sizeof st.psConst, 64);
	}
	if (tv) diff(st.transform, sent.transform, sizeof st.transform, 128);
	diff(st.material, sent.material, sizeof st.material, 256);
	diff(st.clipPlane, sent.clipPlane, sizeof st.clipPlane, 512);
	diff(st.viewport, sent.viewport, sizeof st.viewport, 1024);
	if (!sentAny || st.renderTarget != sent.renderTarget || st.depth != sent.depth || st.backW != sent.backW || st.backH != sent.backH) mask |= 2048;
	if (mask)
	{
		rec.put(OP_STATE);
		rec.put(mask);
		if (mask & 1) { rec.put(st.rs, sizeof st.rs); memcpy(sent.rs, st.rs, sizeof st.rs); }
		if (mask & 2) { rec.put(st.tss, sizeof st.tss); memcpy(sent.tss, st.tss, sizeof st.tss); }
		if (mask & 4) { rec.put(st.tex, sizeof st.tex); memcpy(sent.tex, st.tex, sizeof st.tex); }
		if (mask & 8) { rec.put(st.streams, sizeof st.streams); memcpy(sent.streams, st.streams, sizeof st.streams); }
		if (mask & 16) { rec.put(st.indices); rec.put(st.baseVertex); rec.put(st.vs); rec.put(st.ps); sent.indices = st.indices; sent.baseVertex = st.baseVertex; sent.vs = st.vs; sent.ps = st.ps; }
		if (mask & 32) { rec.put(st.vsConst, sizeof st.vsConst); memcpy(sent.vsConst, st.vsConst, sizeof st.vsConst); }
		if (mask & 64) { rec.put(st.psConst, sizeof st.psConst); memcpy(sent.psConst, st.psConst, sizeof st.psConst); }
		if (mask & 128) { rec.put(st.transform, sizeof st.transform); memcpy(sent.transform, st.transform, sizeof st.transform); }
		if (mask & 256) { rec.put(st.material, sizeof st.material); memcpy(sent.material, st.material, sizeof st.material); }
		if (mask & 512) { rec.put(st.clipPlane, sizeof st.clipPlane); memcpy(sent.clipPlane, st.clipPlane, sizeof st.clipPlane); }
		if (mask & 1024) { rec.put(st.viewport, sizeof st.viewport); memcpy(sent.viewport, st.viewport, sizeof st.viewport); }
		if (mask & 2048) { rec.put(st.renderTarget); rec.put(st.depth); rec.put(st.backW); rec.put(st.backH); sent.renderTarget = st.renderTarget; sent.depth = st.depth; sent.backW = st.backW; sent.backH = st.backH; }
	}
	// lights: only when something about them changed
	bool lightsChanged = !sentAny || lightsCopy.size() != st.lights.size();
	bool lv = !sentAny || st.lightVersion != sentLightV;
	sentLightV = st.lightVersion;
	if (!lightsChanged && lv)
	{
		size_t i = 0;
		for (auto& [k, l] : st.lights)
		{
			auto& c = lightsCopy[i++];
			if (c.first != k || c.second.enabled != l.enabled || memcmp(c.second.d, l.d, sizeof l.d)) { lightsChanged = true; break; }
		}
	}
	if (lightsChanged)
	{
		lightsCopy.assign(st.lights.begin(), st.lights.end());
		rec.put(OP_LIGHTS);
		rec.put((uint32_t)lightsCopy.size());
		for (auto& [k, l] : lightsCopy) { rec.put(k); rec.put(l); }
	}
	// the shaders this draw uses
	uint32_t ids[2] = {st.vs & 1 ? st.vs : 0, st.ps};
	for (uint32_t id : ids)
	{
		if (!id) continue;
		auto it = st.shaders.find(id);
		if (it == st.shaders.end()) continue;
		auto& t = toldShaders[id];
		if (t == it->second) continue;
		t = it->second;
		rec.put(OP_SHADERS); rec.put((uint32_t)1); rec.put(id); rec.put(it->second);
	}
	sentAny = true;
}

// whole contents of a texture or a static buffer, when they changed since they were last sent
void syncContents(Obj* o)
{
	if (!o) return;
	if (o->kind == Surface && o->container) o = o->container;
	if (o->sentVersion == o->version || !o->data || !o->size) return;
	if ((o->kind == VB || o->kind == IB) && ((o->usage & 0x200) || o->pool == 2)) return;   // dynamic: per draw
	if (o->usage & 1) { o->sentVersion = o->version; return; }   // render target: drawn, not uploaded
	rec.put(OP_UPLOAD); rec.put(o); rec.put(o->version); rec.put(o->size);
	rec.put(guest::host(o->data), o->size);
	o->sentVersion = o->version;
}
}

namespace backend
{
void init()
{
	glctx::boostThisThread(true);   // the game thread: the fastest cores
	rec.put(OP_INIT);
	submit(true);
}
void resize(uint32_t w, uint32_t h) { rec.put(OP_RESIZE); rec.put(w); rec.put(h); submit(true); }
void clear(uint32_t count, uint32_t rects, uint32_t flags, uint32_t color, float z, uint32_t stencil)
{
	syncState();
	if (!rects) count = 0;
	rec.put(OP_CLEAR); rec.put(count); rec.put(flags); rec.put(color); rec.put(stencil); rec.put(z);
	if (count) rec.put(guest::host(rects), (size_t)count * 16);
}
void clearBlack(uint32_t count, const int32_t* rects)
{
	if (!count || !st.renderTarget || !st.renderTarget->isBackBuffer || !st.backW || !st.backH) return;
	uint32_t vp[6];
	memcpy(vp, st.viewport, sizeof vp);
	float z1 = 1.0f;
	st.viewport[0] = st.viewport[1] = 0; st.viewport[2] = st.backW; st.viewport[3] = st.backH;
	st.viewport[4] = 0; memcpy(&st.viewport[5], &z1, 4);
	syncState();
	rec.put(OP_CLEAR); rec.put(count); rec.put((uint32_t)1); rec.put(0xff000000u); rec.put((uint32_t)0); rec.put(0.0f);
	rec.put(rects, (size_t)count * 16);
	memcpy(st.viewport, vp, sizeof vp);
}
void draw(const DrawCall& d)
{
	if (!d.count) return;
	syncState();
	for (int i = 0; i < 8; i++) syncContents(st.tex[i]);
	for (auto& s : st.streams) syncContents(s.vb);
	syncContents(st.indices);
	// the guest data this draw reads: the same ranges glb::draw computes (or wider)
	struct S { uint32_t a, n; };
	S segsOut[20];
	int ns = 0;
	uint32_t nv = primVertices(d.prim, d.count);
	bool up = d.upVerts != 0;
	uint32_t first = d.indexed ? (up ? 0 : st.baseVertex) : d.start, vcount = d.indexed ? d.minIndex + d.numVertices : nv;
	if (up) segsOut[ns++] = {d.upVerts + first * d.upStride, vcount * d.upStride};
	else
		for (auto& s : st.streams)
		{
			Obj* vb = s.vb;
			if (!vb || !s.stride || !((vb->usage & 0x200) || vb->pool == 2)) continue;
			uint64_t off = (uint64_t)first * s.stride, n = (uint64_t)vcount * s.stride;
			if (off >= vb->size) continue;
			n = std::min<uint64_t>(n, vb->size - off);
			segsOut[ns++] = {vb->data + (uint32_t)off, (uint32_t)n};
		}
	if (d.indexed)
	{
		bool i32 = up ? d.upIdxFmt == FMT_INDEX32 : (st.indices && st.indices->fmt == FMT_INDEX32);
		uint32_t isz = i32 ? 4 : 2;
		if (up && d.upIdx) segsOut[ns++] = {d.upIdx, nv * isz};
		else if (Obj* ib = st.indices)
			if ((ib->usage & 0x200) || ib->pool == 2)
			{
				uint64_t off = (uint64_t)d.start * isz, n = (uint64_t)nv * isz;
				if (off + n <= ib->size) segsOut[ns++] = {ib->data + (uint32_t)off, (uint32_t)n};
			}
	}
	rec.put(OP_DRAW); rec.put(d); rec.put((uint32_t)ns);
	for (int i = 0; i < ns; i++) { rec.put(segsOut[i].a); rec.put(segsOut[i].n); rec.put(guest::host(segsOut[i].a), segsOut[i].n); }
	if (!threaded()) submit(false);
}
void present()
{
	glctx::gameFrame();   // performance hints: the game thread's frame time
	rec.put(OP_PRESENT);
	submit(false);
}
bool paced() { return glReady.load(); }
void runOnRenderThread(void (*fn)(void*), void* arg)
{
	rec.put(OP_CALL); rec.put(fn); rec.put(arg);
	submit(true);
}
void destroy(Obj* o)
{
	rec.put(OP_DESTROY); rec.put(o);
	// the render thread drops it from its state: send the whole state again (a new object may get its address)
	sentAny = false;
	if (!threaded()) submit(false);
}
void destroyShader(Shader* s)
{
	rec.put(OP_DESTROY_SHADER); rec.put(s);
	for (auto it = toldShaders.begin(); it != toldShaders.end();) if (it->second == s) it = toldShaders.erase(it); else ++it;
	if (!threaded()) submit(false);
}
}

namespace glb
{
const uint8_t* gptr(uint32_t a)
{
	for (auto& s : segs) if (a >= s.addr && a < s.addr + s.size) return s.p + (a - s.addr);
	return (const uint8_t*)guest::host(a);   // not copied (should not happen): the guest memory itself
}
void shadowUsed(Obj* o)
{
	// uploaded to GL: the bytes are not needed any more (the version stays, to compare with the next one)
	auto it = shadows.find(o);
	if (it != shadows.end()) { it->second.second.clear(); it->second.second.shrink_to_fit(); }
}
const std::vector<uint8_t>* shadowOf(Obj* o, uint32_t* version)
{
	auto it = shadows.find(o);
	if (it == shadows.end() || it->second.second.empty()) return nullptr;
	*version = it->second.first;
	return &it->second.second;
}
}
}

// Native skinning. The driver's function e2_d3d8_driver+14AC0 locks the vertex buffer, picks one of three loops and
// fills the buffer on the CPU. The hooks (tools/hooks.txt 51, 52) stand before the loops: the work is done here and the
// guest's own vertex count (its argument on the stack) is set to 0, so the original loops end at once and the
// function goes on to unlock the buffer. Anything unexpected leaves the count alone: the original code then runs.
#include <chrono>

#include "cpu.h"
#include "guest.h"
#include "rt.h"
#include "skin_kernel.h"
#include "skinning.h"

namespace
{
inline uint32_t g32(uint32_t a) { return guest::load<uint32_t>(a); }
inline uint16_t g16(uint32_t a) { return guest::load<uint16_t>(a); }

skin::Bone palette[256];

// the pointers in the vector<const M_Matrix4x3*> at vec, copied into aligned rows
bool loadPalette(uint32_t vec)
{
	uint32_t b = g32(vec + 4), e = g32(vec + 8);
	if (!b || e <= b) return false;
	uint32_t n = (e - b) / 4;
	if (n > 256) n = 256;
	for (uint32_t i = 0; i < n; i++)
	{
		uint32_t m = g32(b + i * 4);
		if (!m) return false;
		const uint8_t* s = guest::host(m);
		for (int r = 0; r < 4; r++) palette[i].r[r] = skin::V4{skin::rf(s + r * 12), skin::rf(s + r * 12 + 4), skin::rf(s + r * 12 + 8), 0};
	}
	return true;
}

struct Stats { uint64_t simple = 0, general = 0, original = 0, vertices = 0, ns = 0; } stats;
void report(std::chrono::steady_clock::time_point t0, uint32_t vertices)
{
	auto now = std::chrono::steady_clock::now();
	stats.ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(now - t0).count();
	stats.vertices += vertices;
	static auto last = now;
	double s = std::chrono::duration<double>(now - last).count();
	if (s < 10) return;
	last = now;
	rt::log("skinning: native, %.0f k vertices/s, %.1f ms of each second (meshes: %llu simple, %llu general, %llu left to the original code)", stats.vertices / s / 1000,
		stats.ns / s / 1e6, (unsigned long long)stats.simple, (unsigned long long)stats.general, (unsigned long long)stats.original);
	stats = Stats();
}

bool general(CPU* c, uint32_t va, const skin::Mesh& mesh0, uint32_t data, uint32_t count, uint32_t format, uint8_t* out)
{
	// the function's own calls through the import table: call [slot] at fixed distances from the hook
	auto ask = [&](int32_t at, bool& ok, bool hasArg = false, uint32_t arg = 0) -> uint32_t {
		uint32_t a = va + (uint32_t)at;
		if (g16(a) != 0x15ff) { ok = false; return 0; }
		c->r[ECX] = format;
		uint32_t fn = g32(g32(a + 2));
		return hasArg ? rt::callGuestRet(c, fn, {arg}, 4) : rt::callGuestRet(c, fn, {});
	};
	bool ok = true;
	uint32_t bones = ask(0xe55325 - 0xe55322, ok);
	bool hasNormal = (ask(0xe54bd9 - 0xe55322, ok) & 0xff) != 0;
	bool diffuse = (ask(0xe54bea - 0xe55322, ok) & 0xff) != 0;
	bool specular = (ask(0xe54bfb - 0xe55322, ok) & 0xff) != 0;
	uint32_t nuv = ask(0xe54c0c - 0xe55322, ok);
	uint32_t nvec = ask(0xe5569a - 0xe55322, ok);
	uint32_t vecType = nvec ? ask(0xe556b5 - 0xe55322, ok) : 0;
	if (!ok || bones < 1 || bones > 4 || nuv > 8) return false;

	skin::Extra ex[12];
	int nex = 0;
	auto add = [&](uint32_t field, uint32_t size) {
		uint32_t p = g32(data + field);
		if (!p) ok = false;
		ex[nex++] = {guest::host(p), size};
	};
	if (diffuse) add(0x34, 4);
	if (specular) add(0x38, 4);
	for (uint32_t i = 0; i < nuv; i++)
	{
		uint32_t size = (ask(0xe54c1f - 0xe55322, ok, true, i) & 0xff) ? 8 : (ask(0xe5562a - 0xe55322, ok, true, i) & 0xff) ? 12
			: (ask(0xe55655 - 0xe55322, ok, true, i) & 0xff) ? 16 : 0;
		if (size) add(0x3c + i * 4, size);
	}
	if (nvec && vecType >= 1 && vecType <= 4) add(0x6c + (vecType - 1) * 4, nvec * vecType * 4);
	if (!ok) return false;
	uint32_t stride = 24;
	for (int i = 0; i < nex; i++) stride += ex[i].size;

	skin::Mesh mesh = mesh0;
	if (!hasNormal) mesh.nrm = nullptr;
	else if (!g32(data + 0x30)) return false;
	for (uint32_t i = 0; i < bones; i++) if (!g32(data + 0x5c + i * 4)) return false;
	skin::skinGeneral(palette, mesh, (int)bones, ex, nex, count, stride, out);
	return true;
}
}

// esp, ebp, esi as in the original function: [esp+30h] bone matrices, [esp+34h] this, [esp+44h] skin quality,
// esi the locked buffer; [ebp+0Ch] streams, [ebp+10h] vertex count, [ebp+18h] vertex format
void skinningHook(CPU* c, bool simple, uint32_t va)
{
	uint32_t esp = c->r[ESP], ebp = c->r[EBP], out = c->r[ESI];
	uint32_t data = g32(ebp + 0x0c), count = g32(ebp + 0x10), format = g32(ebp + 0x18);
	if ((int32_t)count <= 0 || !data || !out) return;
	auto t0 = std::chrono::steady_clock::now();
	bool done = false;
	if (g32(data + 0x2c) && g32(data + 0x5c) && loadPalette(g32(esp + 0x30)))
	{
		skin::Mesh m;
		m.pos = guest::host(g32(data + 0x2c));
		m.nrm = guest::host(g32(data + 0x30));
		for (int i = 0; i < 4; i++) m.weight[i] = guest::host(g32(data + 0x5c + (uint32_t)i * 4));
		if (simple)
		{
			bool oneBone = g32(esp + 0x44) == 0;
			uint32_t inf = g32(g32(esp + 0x34) + 0x14), uv = g32(data + 0x3c);
			if (g32(data + 0x30) && uv && (oneBone || inf))
			{
				m.influences = guest::host(inf);
				skin::skinSimple(palette, m, guest::host(uv), count, oneBone, guest::host(out));
				done = true;
			}
		}
		else if (va)
		{
			uint32_t keep[8];
			for (int i = 0; i < 8; i++) keep[i] = c->r[i];
			done = general(c, va, m, data, count, format, guest::host(out));
			for (int i = 0; i < 8; i++) c->r[i] = keep[i];
		}
	}
	if (done)
	{
		guest::store<uint32_t>(ebp + 0x10, 0);
		if (simple) c->r[EDI] = 0;   // count / 4 of the four-at-a-time loop
		(simple ? stats.simple : stats.general)++;
	}
	else stats.original++;
	report(t0, done ? count : 0);
}

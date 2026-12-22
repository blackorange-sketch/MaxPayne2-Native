// Two hot spots of the game thread done natively (tools/hooks.txt 53-56); tests/hotpaths_test.py compares both with
// the original code.
//
// Materials: the driver replays a material's state stream through two virtual calls per state, which first look at a
// cache of what the device has. Here the cache is looked at directly and only changed states go to the original
// setters. Shadow receivers: triangles that cannot receive a character's shadow are skipped (shadow_kernel.h).
#include <chrono>
#include <cstring>

#include "cpu.h"
#include "guest.h"
#include "hotpaths.h"
#include "material_kernel.h"
#include "rt.h"
#include "shadow_kernel.h"

namespace
{
inline uint32_t g32(uint32_t a) { return guest::load<uint32_t>(a); }
inline uint16_t g16(uint32_t a) { return guest::load<uint16_t>(a); }
inline uint8_t g8(uint32_t a) { return guest::load<uint8_t>(a); }

struct Stats { uint64_t materials = 0, sets = 0, changed = 0, original = 0, triangles = 0, skipped = 0; } stats;
void report()
{
	static auto last = std::chrono::steady_clock::now();
	auto now = std::chrono::steady_clock::now();
	double s = std::chrono::duration<double>(now - last).count();
	if (s < 10) return;
	last = now;
	rt::log("hot paths: %.0f materials/s (%.1f states each, %.0f%% changed, %llu left to the original code); shadow receivers: %.0f triangles/s, %.0f%% skipped",
		stats.materials / s, stats.materials ? (double)stats.sets / stats.materials : 0.0, stats.sets ? 100.0 * stats.changed / stats.sets : 0.0,
		(unsigned long long)stats.original, stats.triangles / s, stats.triangles ? 100.0 * stats.skipped / stats.triangles : 0.0);
	stats = Stats();
}

// the static bool behind a getter called as call [slot] at the instruction (the getter is mov al, [address]; ret)
uint32_t flagAddress(uint32_t callAt)
{
	if (g16(callAt) != 0x15ff) return 0;
	uint32_t fn = g32(g32(callAt + 2));
	return fn && g8(fn) == 0xa0 && g8(fn + 5) == 0xc3 ? g32(fn + 1) : 0;
}

void callMethod(CPU* c, uint32_t fn, uint32_t self, const uint32_t* args, int n)
{
	uint32_t saved = c->r[ESP], esp = saved;
	while (n-- > 0) { esp -= 4; guest::store<uint32_t>(esp, args[n]); }
	esp -= 4;
	guest::store<uint32_t>(esp, 0xfffffff4);
	c->r[ESP] = esp; c->r[ECX] = self;
	call_target(c, fn);
	c->r[ESP] = saved;
}
}

// ecx: P_DeviceMaterialInfo (+8 device, +0Ch uint16 stream offsets, +1Ch streams); arguments: stream number, two flags
void materialApplyHook(CPU* c, LiftedFn real, uint32_t fn, uint32_t setRS, uint32_t setTS)
{
	static uint32_t overdraw = 0, shadowMaterial = 0, fog = 0, rsCache = 0, tsCache = 0;
	static bool usable = false, looked = false;
	if (!looked)
	{
		looked = true;
		if (fn && setRS && setTS)
		{
			fog = flagAddress(fn + 0x40); overdraw = flagAddress(fn + 0x34f); shadowMaterial = flagAddress(fn + 0x263);
			// cmp [index + value], ...: the entries are {value, valid, -}
			if (g16(setRS + 0x28) == 0x9e39) rsCache = g32(setRS + 0x2a);
			if (g16(setTS + 0x34) == 0xae39) tsCache = g32(setTS + 0x36);
		}
		usable = fog && overdraw && shadowMaterial && rsCache && tsCache;
		if (!usable) rt::log("hot paths: the material code is not as expected (%x %x %x %x %x), using the original", fog, overdraw, shadowMaterial, rsCache, tsCache);
	}
	uint32_t self = c->r[ECX], esp = c->r[ESP], dev = g32(self + 8), vt = dev ? g32(dev) : 0;
	if (!usable || !vt || g32(vt + 4) != setRS || g32(vt + 8) != setTS || g8(overdraw) || g8(shadowMaterial))
	{
		stats.original++;
		real(c);
		return;
	}
	uint32_t p = g32(self + 0x1c) + g16(self + 0x0c + g32(esp + 4) * 2);
	uint64_t sets = 0, changed = 0;
	material::apply(guest::host(p), g8(fog) != 0, g8(esp + 8) != 0, g8(esp + 12) != 0,
		[&](uint32_t state, uint32_t value) {
			sets++;
			uint32_t e = rsCache + state * 12;
			if (g32(e + 4) && g32(e) == value) return;
			changed++;
			uint32_t a[2] = {state, value};
			callMethod(c, setRS, dev, a, 2);
		},
		[&](uint32_t stage, uint32_t type, uint32_t value) {
			sets++;
			uint32_t e = tsCache + (stage * 32 + type) * 12;
			if (g32(e + 4) && g32(e) == value) return;
			changed++;
			uint32_t a[3] = {stage, type, value};
			callMethod(c, setTS, dev, a, 3);
		});
	stats.materials++; stats.sets += sets; stats.changed += changed;
	c->r[ESP] = esp + 16;   // ret 0Ch
	report();
}

// before the body of the triangle loop: ebp and [esp+28h] the position, [esp+2Ch] the count, [esp+30h] vector<int>* or 0,
// ebx the X_HavokGeometry (+8 material numbers, +18h vertices, +1Ch indices), [esp+40h] the surface materials,
// [esp+94h] planes, [esp+98h] their count, [esp+9Ch] the direction of the light
void shadowTrianglesHook(CPU* c, uint32_t va)
{
	uint32_t esp = c->r[ESP], geo = c->r[EBX], i = c->r[EBP], count = g32(esp + 0x2c);
	if (!va || g8(va + 0x27f) != 0xbf || i + 1 >= count || (int32_t)count <= 0) return;   // 0xbf: mov edi, offsets
	uint32_t list = g32(esp + 0x30), materials = g32(g32(esp + 0x40) + 8), planes = g32(esp + 0x94);
	int np = (int)g32(esp + 0x98);
	if (np <= 0 || np > 32 || !materials || !planes || !g32(geo + 8) || !g32(geo + 0x18) || !g32(geo + 0x1c)) return;

	shadow::Search s;
	s.vertices = guest::host(g32(geo + 0x18));
	s.indices = guest::host(g32(geo + 0x1c));
	s.material = guest::host(g32(geo + 8));
	s.list = list ? (const int32_t*)guest::host(g32(list + 4)) : nullptr;
	memcpy(s.dir, guest::host(g32(esp + 0x9c)), 12);
	s.planes = guest::host(planes);
	s.offsets = guest::host(g32(va + 0x280));
	s.planeCount = np;
	uint32_t n = shadow::next(s, i, count, [&](uint8_t m) {
		uint32_t o = g32(materials + m * 4u);
		return !o || g8(o + 0x3a) != 0;   // X_SharedDBSurfaceMaterial::canReceiveShadows
	});
	stats.triangles += n - i + 1;
	stats.skipped += n - i;
	c->r[EBP] = n;
	guest::store<uint32_t>(esp + 0x28, n);
}

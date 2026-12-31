#include <atomic>
#include <cstdarg>
// d3d8.dll for the game's render driver (e2_d3d8_driver_mfc.dll): Direct3D 8 as COM objects in guest memory.
//
// Stage 1 (this file): the complete interface surface with real resources (textures, surfaces and buffers live in
// guest memory, locks hand out pointers into them) and all device state recorded (render and texture stage states,
// transforms, lights, material, shaders, streams). Draw calls and Present only count for now: the OpenGL ES backend
// (fixed-function emulation in GLSL, SM1.x shaders) plugs in at draw() / present() below.
#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "d3d8.h"
#include "rt.h"
#include "user32.h"

using namespace rt;

namespace d3d8
{
State st;
std::recursive_mutex mu;
static std::map<uint32_t, Obj*> objects;   // guest address -> object
static uint32_t vtables[KindCount];
static Obj* theDevice = nullptr;
static Obj* backBuffer = nullptr;
static Obj* depthBuffer = nullptr;
static uint64_t frames = 0, draws = 0, drawsFrame = 0;

static const char* kindName(Kind k)
{
	static const char* n[] = {"IDirect3D8", "IDirect3DDevice8", "IDirect3DTexture8", "IDirect3DCubeTexture8", "IDirect3DVolumeTexture8", "IDirect3DSurface8", "IDirect3DVertexBuffer8", "IDirect3DIndexBuffer8"};
	return n[k];
}

// ---- formats
bool isDxt(uint32_t f) { return f == FMT_DXT1 || f == FMT_DXT2 || f == FMT_DXT3 || f == FMT_DXT4 || f == FMT_DXT5; }
uint32_t bitsPerPixel(uint32_t f)
{
	switch (f)
	{
	case 20: return 24;                                     // R8G8B8
	case 21: case 22: case 71: case 75: case 77: case 63: return 32;   // A8R8G8B8 X8R8G8B8 D32 D24S8 D24X8 Q8W8V8U8
	case 23: case 24: case 25: case 26: case 51: case 60: case 80: case 73: return 16;   // R5G6B5 X1R5G5B5 A1R5G5B5 A4R4G4B4 A8L8 V8U8 D16 D15S1
	case 28: case 50: case 41: return 8;                     // A8 L8 P8
	}
	return 32;
}
uint32_t pitchOf(uint32_t f, uint32_t w)
{
	if (isDxt(f)) return std::max(1u, (w + 3) / 4) * (f == FMT_DXT1 ? 8 : 16);
	return (w * bitsPerPixel(f) / 8 + 3) & ~3u;
}
uint32_t rowsOf(uint32_t f, uint32_t h) { return isDxt(f) ? std::max(1u, (h + 3) / 4) : h; }
uint32_t levelSize(uint32_t f, uint32_t w, uint32_t h) { return pitchOf(f, w) * rowsOf(f, h); }

// ---- objects
static void method(CPU* c);
Obj* newObj(Kind k)
{
	std::lock_guard<std::recursive_mutex> l(mu);
	Obj* o = new Obj;
	o->kind = k;
	o->addr = gmalloc(16);
	guest::store<uint32_t>(o->addr, vtables[k]);
	guest::store<uint32_t>(o->addr + 4, 0x38443344);   // 'D3D8': marks a live object (cleared on release)
	memcpy(guest::host(o->addr + 8), &o, sizeof o);   // the host object, so objectAt needs no map lookup
	objects[o->addr] = o;
	return o;
}
Obj* objectAt(uint32_t a)
{
	// every COM method call and SetTexture/SetStreamSource looks its object up: the guest block holds the pointer
	if (a && (a & 3) == 0 && heapReadable(a, 16) && guest::load<uint32_t>(a + 4) == 0x38443344)
	{
		Obj* o;
		memcpy(&o, guest::host(a + 8), sizeof o);
		if (o && o->addr == a) return o;
	}
	std::lock_guard<std::recursive_mutex> l(mu);
	auto it = objects.find(a);
	return it == objects.end() ? nullptr : it->second;
}
static void release(Obj* o)
{
	if (--o->ref > 0) return;
	if (o == backBuffer || o == depthBuffer || o == theDevice) { o->ref = 1; return; }   // owned by the device
	std::lock_guard<std::recursive_mutex> l(mu);
	for (Obj* s : o->surfaces) if (s) { s->container = nullptr; s->ownsData = false; release(s); }
	if (o->container) return;   // a texture's surface: freed with the texture
	if (o->ownsData && o->data) gfree(o->data);
	objects.erase(o->addr);
	guest::store<uint32_t>(o->addr + 4, 0);
	gfree(o->addr);
	backend::destroy(o);   // deletes it once the render thread no longer uses it
}

// textures: all levels (and faces) in one guest block
static void allocLevels(Obj* o)
{
	uint32_t off = 0;
	o->levelOff.clear();
	for (uint32_t f = 0; f < o->faces; f++)
		for (uint32_t i = 0; i < o->levels; i++)
		{
			o->levelOff.push_back(off);
			off += levelSize(o->fmt, std::max(1u, o->w >> i), std::max(1u, o->h >> i)) * std::max(1u, o->d >> i);
		}
	o->size = off;
	o->data = gmalloc(off ? off : 16);
	memset(guest::host(o->data), 0, off);
}
static uint32_t levelCount(uint32_t w, uint32_t h, uint32_t req)
{
	uint32_t n = 1;
	while ((w > 1 || h > 1) && (!req || n < req)) { w = std::max(1u, w / 2); h = std::max(1u, h / 2); n++; }
	return req ? std::min(req, n) : n;
}
// a texture level as a surface object (made on first request, kept)
static Obj* levelSurface(Obj* t, uint32_t face, uint32_t level)
{
	uint32_t idx = face * t->levels + level;
	if (t->surfaces.size() < (size_t)t->faces * t->levels) t->surfaces.resize((size_t)t->faces * t->levels, nullptr);
	if (!t->surfaces[idx])
	{
		Obj* s = newObj(Surface);
		s->w = std::max(1u, t->w >> level); s->h = std::max(1u, t->h >> level);
		s->fmt = t->fmt; s->usage = t->usage; s->pool = t->pool;
		s->data = t->data + t->levelOff[idx];
		s->size = levelSize(s->fmt, s->w, s->h);
		s->ownsData = false;
		s->container = t; s->level = level; s->face = face;
		t->surfaces[idx] = s;
	}
	return t->surfaces[idx];
}
static Obj* makeSurface(uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage, uint32_t pool)
{
	Obj* s = newObj(Surface);
	s->w = w; s->h = h; s->fmt = fmt; s->usage = usage; s->pool = pool;
	s->size = levelSize(fmt, w, h);
	s->data = gmalloc(s->size ? s->size : 16);
	memset(guest::host(s->data), 0, s->size);
	return s;
}
static void out(uint32_t pp, Obj* o) { if (pp) guest::store<uint32_t>(pp, o ? o->addr : 0); }
static void addRef(Obj* o) { if (o) o->ref++; }

// D3DSURFACE_DESC (D3D8): Format, Type, Usage, Pool, Size, MultiSampleType, Width, Height
static void surfaceDesc(uint32_t p, uint32_t fmt, uint32_t type, uint32_t usage, uint32_t pool, uint32_t w, uint32_t h)
{
	uint32_t v[8] = {fmt, type, usage, pool, levelSize(fmt, w, h), 0, w, h};
	for (int i = 0; i < 8; i++) guest::store<uint32_t>(p + 4 * i, v[i]);
}
// LockRect into a level: D3DLOCKED_RECT {Pitch, pBits}
static void lockRect(Obj* s, uint32_t lockedOut, uint32_t rect, uint32_t flags)
{
	uint32_t pitch = pitchOf(s->fmt, s->w), off = 0;
	if (rect)
	{
		uint32_t x = guest::load<uint32_t>(rect), y = guest::load<uint32_t>(rect + 4);
		off = isDxt(s->fmt) ? (y / 4) * pitch + (x / 4) * (s->fmt == FMT_DXT1 ? 8 : 16) : y * pitch + x * bitsPerPixel(s->fmt) / 8;
	}
	guest::store<uint32_t>(lockedOut, pitch);
	guest::store<uint32_t>(lockedOut + 4, s->data + off);
	s->locked = true;
	(void)flags;
}
static uint32_t copies = 0, updates = 0, texLocks = 0;
// trace of what happens to DXT3 textures (the menu font) and every copy between surfaces
static int traceLeft = 30;
static bool traced(const Obj* o) { const Obj* t = o && o->container ? o->container : o; return t && t->fmt == FMT_DXT3 && t->w >= 64; }
#define TRACE(...) do { if (traceLeft > 0) { traceLeft--; log(__VA_ARGS__); } } while (0)
static void dirty(Obj* o) { o->version++; if (o->container) o->container->version++; }


// ---- CopyRects between different formats (the e2 driver copies A8R8G8B8 / X8R8G8B8 image surfaces into DXT
// textures and relies on the runtime to convert): read the source to RGBA8, write it in the destination format
struct RGBA8 { uint8_t r, g, b, a; };
static bool readPixel(uint32_t fmt, const uint8_t* p, RGBA8& o)
{
	auto x5 = [](uint32_t v) { return (uint8_t)((v << 3) | (v >> 2)); };
	auto x6 = [](uint32_t v) { return (uint8_t)((v << 2) | (v >> 4)); };
	auto x4 = [](uint32_t v) { return (uint8_t)(v * 17); };
	switch (fmt)
	{
	case FMT_A8R8G8B8: o = {p[2], p[1], p[0], p[3]}; return true;
	case FMT_X8R8G8B8: o = {p[2], p[1], p[0], 255}; return true;
	case FMT_R8G8B8: o = {p[2], p[1], p[0], 255}; return true;
	case FMT_R5G6B5: { uint32_t v = p[0] | p[1] << 8; o = {x5(v >> 11), x6((v >> 5) & 63), x5(v & 31), 255}; return true; }
	case FMT_X1R5G5B5: case FMT_A1R5G5B5: { uint32_t v = p[0] | p[1] << 8; o = {x5((v >> 10) & 31), x5((v >> 5) & 31), x5(v & 31), (uint8_t)(fmt == FMT_X1R5G5B5 || (v >> 15) ? 255 : 0)}; return true; }
	case FMT_A4R4G4B4: { uint32_t v = p[0] | p[1] << 8; o = {x4((v >> 8) & 15), x4((v >> 4) & 15), x4(v & 15), x4(v >> 12)}; return true; }
	case FMT_A8: o = {255, 255, 255, p[0]}; return true;
	case FMT_L8: o = {p[0], p[0], p[0], 255}; return true;
	case FMT_A8L8: o = {p[0], p[0], p[0], p[1]}; return true;
	}
	return false;
}
static bool writePixel(uint32_t fmt, uint8_t* p, const RGBA8& c)
{
	switch (fmt)
	{
	case FMT_A8R8G8B8: case FMT_X8R8G8B8: p[0] = c.b; p[1] = c.g; p[2] = c.r; p[3] = fmt == FMT_A8R8G8B8 ? c.a : 255; return true;
	case FMT_R8G8B8: p[0] = c.b; p[1] = c.g; p[2] = c.r; return true;
	case FMT_R5G6B5: { uint32_t v = (c.r >> 3) << 11 | (c.g >> 2) << 5 | c.b >> 3; p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); return true; }
	case FMT_X1R5G5B5: case FMT_A1R5G5B5: { uint32_t v = (c.a >= 128 || fmt == FMT_X1R5G5B5 ? 0x8000u : 0) | (c.r >> 3) << 10 | (c.g >> 3) << 5 | c.b >> 3; p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); return true; }
	case FMT_A4R4G4B4: { uint32_t v = (c.a >> 4) << 12 | (c.r >> 4) << 8 | (c.g >> 4) << 4 | c.b >> 4; p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); return true; }
	case FMT_A8: p[0] = c.a; return true;
	case FMT_L8: p[0] = (uint8_t)((c.r * 77 + c.g * 150 + c.b * 29) >> 8); return true;
	case FMT_A8L8: p[0] = (uint8_t)((c.r * 77 + c.g * 150 + c.b * 29) >> 8); p[1] = c.a; return true;
	}
	return false;
}
// DXT colour block: endpoints from the extent along the main axis (bounding-box diagonal), nearest of four
static void dxtColour(const RGBA8* px, uint8_t* out, bool dxt1)
{
	int mn[3] = {255, 255, 255}, mx[3] = {0, 0, 0};
	bool transparent = false;
	for (int i = 0; i < 16; i++)
	{
		if (dxt1 && px[i].a < 128) { transparent = true; continue; }
		const uint8_t c[3] = {px[i].r, px[i].g, px[i].b};
		for (int k = 0; k < 3; k++) { mn[k] = std::min(mn[k], (int)c[k]); mx[k] = std::max(mx[k], (int)c[k]); }
	}
	if (mn[0] > mx[0]) { mn[0] = mn[1] = mn[2] = mx[0] = mx[1] = mx[2] = 0; }
	// pick the box diagonal along the colours: a channel that falls while the widest one rises swaps its ends
	{
		int wide = 0;
		for (int k = 1; k < 3; k++) if (mx[k] - mn[k] > mx[wide] - mn[wide]) wide = k;
		long cov[3] = {0, 0, 0}, mean[3] = {0, 0, 0}, n = 0;
		for (int i = 0; i < 16; i++)
		{
			if (dxt1 && px[i].a < 128) continue;
			mean[0] += px[i].r; mean[1] += px[i].g; mean[2] += px[i].b; n++;
		}
		if (n)
		{
			for (int k = 0; k < 3; k++) mean[k] /= n;
			for (int i = 0; i < 16; i++)
			{
				if (dxt1 && px[i].a < 128) continue;
				const int c[3] = {px[i].r, px[i].g, px[i].b};
				for (int k = 0; k < 3; k++) cov[k] += (long)(c[k] - mean[k]) * (c[wide] - mean[wide]);
			}
			for (int k = 0; k < 3; k++) if (cov[k] < 0) std::swap(mn[k], mx[k]);
		}
	}
	// inset the box a little (as most fast encoders do)
	for (int k = 0; k < 3; k++) { int in = (mx[k] - mn[k]) / 16; mn[k] += in; mx[k] -= in; }
	auto pack = [](const int* c) { return (uint16_t)((c[0] >> 3) << 11 | (c[1] >> 2) << 5 | c[2] >> 3); };
	auto unpack = [](uint16_t v, int* c) { c[0] = ((v >> 11) << 3) | (v >> 13); c[1] = (((v >> 5) & 63) << 2) | ((v >> 9) & 3); c[2] = ((v & 31) << 3) | ((v >> 2) & 7); };
	uint16_t c0 = pack(mx), c1 = pack(mn);
	bool three = dxt1 && transparent;
	if (three ? c0 > c1 : c0 < c1) std::swap(c0, c1);
	if (!three && c0 == c1) { if (c1 > 0) c1--; else c0++; }   // keep 4-colour mode (c0 > c1)
	int pal[4][3];
	unpack(c0, pal[0]); unpack(c1, pal[1]);
	for (int k = 0; k < 3; k++)
	{
		if (three) { pal[2][k] = (pal[0][k] + pal[1][k]) / 2; pal[3][k] = 0; }
		else { pal[2][k] = (2 * pal[0][k] + pal[1][k]) / 3; pal[3][k] = (pal[0][k] + 2 * pal[1][k]) / 3; }
	}
	uint32_t idx = 0;
	for (int i = 0; i < 16; i++)
	{
		uint32_t best = 0;
		if (three && px[i].a < 128) best = 3;
		else
		{
			int bd = 1 << 30;
			for (int j = 0; j < (three ? 3 : 4); j++)
			{
				int dr = px[i].r - pal[j][0], dg = px[i].g - pal[j][1], db = px[i].b - pal[j][2], d = dr * dr * 3 + dg * dg * 4 + db * db * 2;
				if (d < bd) { bd = d; best = j; }
			}
		}
		idx |= best << (2 * i);
	}
	out[0] = (uint8_t)c0; out[1] = (uint8_t)(c0 >> 8); out[2] = (uint8_t)c1; out[3] = (uint8_t)(c1 >> 8);
	for (int k = 0; k < 4; k++) out[4 + k] = (uint8_t)(idx >> (8 * k));
}
static void dxt5Alpha(const RGBA8* px, uint8_t* out)
{
	int mn = 255, mx = 0;
	for (int i = 0; i < 16; i++) { mn = std::min(mn, (int)px[i].a); mx = std::max(mx, (int)px[i].a); }
	out[0] = (uint8_t)mx; out[1] = (uint8_t)mn;
	int pal[8] = {mx, mn};
	if (mx > mn) for (int j = 1; j < 7; j++) pal[j + 1] = ((7 - j) * mx + j * mn) / 7;
	else for (int j = 2; j < 8; j++) pal[j] = mx;
	uint64_t bits = 0;
	for (int i = 0; i < 16; i++)
	{
		int best = 0, bd = 1 << 30;
		for (int j = 0; j < 8; j++) { int d = std::abs(px[i].a - pal[j]); if (d < bd) { bd = d; best = j; } }
		bits |= (uint64_t)best << (3 * i);
	}
	for (int k = 0; k < 6; k++) out[2 + k] = (uint8_t)(bits >> (8 * k));
}
// convert a rectangle; false if a format is not handled
static bool convertRect(Obj* s, uint32_t x, uint32_t y, uint32_t w, uint32_t h, Obj* d, uint32_t dx, uint32_t dy)
{
	if (isDxt(s->fmt)) return false;
	uint32_t sbpp = bitsPerPixel(s->fmt) / 8, sp = pitchOf(s->fmt, s->w), dp = pitchOf(d->fmt, d->w);
	RGBA8 probe;
	if (!sbpp || !readPixel(s->fmt, (const uint8_t*)guest::host(s->data), probe)) return false;
	w = std::min(w, std::min(s->w - std::min(x, s->w), d->w - std::min(dx, d->w)));
	h = std::min(h, std::min(s->h - std::min(y, s->h), d->h - std::min(dy, d->h)));
	if (!w || !h) return true;
	std::vector<RGBA8> px((size_t)w * h);
	const uint8_t* sb = (const uint8_t*)guest::host(s->data);
	for (uint32_t r = 0; r < h; r++)
		for (uint32_t i = 0; i < w; i++) readPixel(s->fmt, sb + (y + r) * sp + (x + i) * sbpp, px[(size_t)r * w + i]);
	uint8_t* db = (uint8_t*)guest::host(d->data);
	if (isDxt(d->fmt))
	{
		bool dxt1 = d->fmt == FMT_DXT1, dxt3 = d->fmt == FMT_DXT2 || d->fmt == FMT_DXT3;
		uint32_t bsz = dxt1 ? 8 : 16;
		for (uint32_t by = 0; by < (h + 3) / 4; by++)
			for (uint32_t bx = 0; bx < (w + 3) / 4; bx++)
			{
				RGBA8 blk[16];
				for (int j = 0; j < 16; j++)
				{
					uint32_t px_ = std::min(bx * 4 + (j & 3), w - 1), py_ = std::min(by * 4 + (j >> 2), h - 1);
					blk[j] = px[(size_t)py_ * w + px_];
				}
				uint32_t tbx = dx / 4 + bx, tby = dy / 4 + by;
				if (tbx >= (d->w + 3) / 4 || tby >= (d->h + 3) / 4) continue;
				uint8_t* o = db + tby * dp + tbx * bsz;
				if (dxt1) { dxtColour(blk, o, true); continue; }
				if (dxt3)
					for (int j = 0; j < 8; j++) o[j] = (uint8_t)((blk[2 * j].a >> 4) | (blk[2 * j + 1].a >> 4) << 4);
				else dxt5Alpha(blk, o);
				dxtColour(blk, o + 8, false);
			}
		return true;
	}
	uint32_t dbpp = bitsPerPixel(d->fmt) / 8;
	if (!dbpp || !writePixel(d->fmt, db, probe)) return false;
	for (uint32_t r = 0; r < h; r++)
		for (uint32_t i = 0; i < w; i++) writePixel(d->fmt, db + (dy + r) * dp + (dx + i) * dbpp, px[(size_t)r * w + i]);
	return true;
}

// ---- device creation and state defaults
State::State()
{
	memset(rs, 0, sizeof rs);
	memset(tss, 0, sizeof tss);
	// render state defaults (D3D8)
	rs[RS_ZENABLE] = 1; rs[RS_FILLMODE] = 3; rs[RS_SHADEMODE] = 2; rs[RS_ZWRITEENABLE] = 1; rs[RS_ALPHATESTENABLE] = 0;
	rs[RS_LASTPIXEL] = 1; rs[RS_SRCBLEND] = 2; rs[RS_DESTBLEND] = 1; rs[RS_CULLMODE] = 3; rs[RS_ZFUNC] = 4;
	rs[RS_ALPHAREF] = 0; rs[RS_ALPHAFUNC] = 8; rs[RS_DITHERENABLE] = 0; rs[RS_ALPHABLENDENABLE] = 0; rs[RS_FOGENABLE] = 0;
	rs[RS_SPECULARENABLE] = 0; rs[RS_FOGCOLOR] = 0; rs[RS_FOGTABLEMODE] = 0; rs[RS_STENCILENABLE] = 0;
	float one = 1.f;
	memcpy(&rs[RS_FOGEND], &one, 4); memcpy(&rs[RS_FOGDENSITY], &one, 4);
	rs[RS_STENCILFUNC] = 8; rs[RS_STENCILMASK] = 0xffffffff; rs[RS_STENCILWRITEMASK] = 0xffffffff;
	rs[RS_TEXTUREFACTOR] = 0xffffffff; rs[RS_LIGHTING] = 1; rs[RS_AMBIENT] = 0; rs[RS_COLORVERTEX] = 1;
	rs[RS_LOCALVIEWER] = 1; rs[RS_NORMALIZENORMALS] = 0; rs[RS_DIFFUSEMATERIALSOURCE] = 1; rs[RS_SPECULARMATERIALSOURCE] = 2;
	rs[RS_AMBIENTMATERIALSOURCE] = 0; rs[RS_EMISSIVEMATERIALSOURCE] = 0; rs[RS_CLIPPING] = 1; rs[RS_COLORWRITEENABLE] = 0xf;
	rs[RS_BLENDOP] = 1;
	for (int i = 0; i < 8; i++)
	{
		uint32_t* t = tss[i];
		t[TSS_COLOROP] = i == 0 ? 4 : 1;   // MODULATE / DISABLE
		t[TSS_COLORARG1] = 2; t[TSS_COLORARG2] = 1;   // TEXTURE / CURRENT
		t[TSS_ALPHAOP] = i == 0 ? 2 : 1;   // SELECTARG1 / DISABLE
		t[TSS_ALPHAARG1] = 2; t[TSS_ALPHAARG2] = 1;
		t[TSS_TEXCOORDINDEX] = i;
		t[TSS_ADDRESSU] = t[TSS_ADDRESSV] = t[TSS_ADDRESSW] = 1;   // WRAP
		t[TSS_MAGFILTER] = t[TSS_MINFILTER] = 1;   // POINT
		t[TSS_MIPFILTER] = 0;
		t[TSS_MAXANISOTROPY] = 1;
	}
	for (auto& m : transform) { memset(m, 0, sizeof m); m[0] = m[5] = m[10] = m[15] = 1.f; }
}
uint32_t* State::transformOf(uint32_t ts)
{
	// D3DTS_VIEW 2, PROJECTION 3, TEXTURE0..7 16..23, WORLD 256 (WORLDMATRIX(n) = 256 + n)
	int i = ts == 2 ? 0 : ts == 3 ? 1 : (ts >= 16 && ts < 24) ? 2 + (int)(ts - 16) : (ts >= 256 && ts < 256 + 4) ? 10 + (int)(ts - 256) : -1;
	return i < 0 ? nullptr : (uint32_t*)transform[i];
}

// D3DCAPS8 (212 bytes): what a DX8-class card with vs 1.1 / ps 1.4 reports
static void fillCaps(uint32_t p)
{
	memset(guest::host(p), 0, 212);
	auto u = [&](int i, uint32_t v) { guest::store<uint32_t>(p + 4 * i, v); };
	auto f = [&](int i, float v) { uint32_t b; memcpy(&b, &v, 4); guest::store<uint32_t>(p + 4 * i, b); };
	u(0, 1);                     // DeviceType HAL
	u(2, 0x00020000);            // Caps: READ_SCANLINE
	u(3, 0x60020000);            // Caps2: FULLSCREENGAMMA | CANRENDERWINDOWED | DYNAMICTEXTURES
	u(4, 0x20);                  // Caps3: ALPHA_FULLSCREEN_FLIP_OR_DISCARD
	u(5, 0x8000000f);            // PresentationIntervals
	u(6, 0x3);                   // CursorCaps
	u(7, 0x001bbef0);            // DevCaps: HWTRANSFORMANDLIGHT, PUREDEVICE, DRAWPRIMTLVERTEX, HWRASTERIZATION, texture memory flags
	u(8, 0x00000ef2);            // PrimitiveMiscCaps
	u(9, 0x0007f1b1);            // RasterCaps: DITHER, ZTEST, FOGVERTEX, FOGTABLE, MIPMAPLODBIAS, ANISOTROPY, WFOG, ZFOG, COLORPERSPECTIVE
	u(10, 0xff); u(11, 0x1fff); u(12, 0x1fff); u(13, 0xff);   // Z / blend / alpha compare caps
	u(14, 0x0001c1a8);           // ShadeCaps
	// TextureCaps: PERSPECTIVE, ALPHA, PROJECTED, CUBEMAP, MIPMAP, MIPCUBEMAP, VOLUME... Not 0x20 (SQUAREONLY): with it D3DX
	// made every texture square, a 512x2048 page of the HUD lost all but its first quarter
	u(15, 0x0000ecc5);
	u(16, 0x03030700); u(17, 0x03030700); u(18, 0x03030700);   // filter caps
	u(19, 0x3f); u(20, 0x3f);    // address caps
	u(21, 0x1f);                 // LineCaps
	u(22, 4096); u(23, 4096); u(24, 512); u(25, 8192); u(26, 4096); u(27, 8);
	f(28, 1e10f); f(29, -1e8f); f(30, -1e8f); f(31, 1e8f); f(32, 1e8f); f(33, 0.f);
	u(34, 0x1ff);                // StencilCaps
	u(35, 0x00080008);           // FVFCaps: 8 texture coordinate sets, PSIZE
	u(36, 0x03feffff);           // TextureOpCaps
	u(37, 8); u(38, 4);          // MaxTextureBlendStages, MaxSimultaneousTextures
	u(39, 0x3b);                 // VertexProcessingCaps
	u(40, 8); u(41, 6); u(42, 4); u(43, 0);
	f(44, 64.f);
	u(45, 0xffffff); u(46, 0xffffff); u(47, 16); u(48, 255);
	u(49, 0xfffe0101);           // vs_1_1
	u(50, 96);
	u(51, 0xffff0104);           // ps_1_4: shader lighting (X_DetailLevel::sm_bPixelShaderSkinning) needs 1.4
	f(52, 8.f);
}

static const uint32_t kModes[][2] = {{640, 480}, {800, 600}, {1024, 768}, {1152, 864}, {1280, 720}, {1280, 768}, {1280, 800}, {1280, 960}, {1280, 1024}, {1366, 768}, {1440, 900}, {1600, 900}, {1600, 1200}, {1680, 1050}, {1920, 1080}, {1920, 1200}};
// the list plus the launcher's resolution (the phone's own aspect), each in X8R8G8B8 and R5G6B5
static uint32_t modeList(uint32_t i, uint32_t* w, uint32_t* h)
{
	uint32_t n = sizeof kModes / sizeof kModes[0];
	bool extra = rt::config.renderW && rt::config.renderH;
	uint32_t all = n + (extra ? 1 : 0);
	if (w) { uint32_t k = i % all; if (k < n) { *w = kModes[k][0]; *h = kModes[k][1]; } else { *w = rt::config.renderW; *h = rt::config.renderH; } }
	return all;
}
static uint32_t modeCount() { return modeList(0, nullptr, nullptr) * 2; }
static void modeAt(uint32_t i, uint32_t p)
{
	uint32_t w = 0, h = 0, all = modeList(i, &w, &h);
	guest::store<uint32_t>(p, w); guest::store<uint32_t>(p + 4, h);
	guest::store<uint32_t>(p + 8, 60); guest::store<uint32_t>(p + 12, i < all ? FMT_X8R8G8B8 : FMT_R5G6B5);
}
static bool textureFormatOk(uint32_t f)
{
	switch (f) { case 21: case 22: case 23: case 24: case 25: case 26: case 28: case 50: case 51: return true; }
	return isDxt(f);
}

// D3DPRESENT_PARAMETERS (D3D8): BackBufferWidth, Height, Format, Count, MultiSampleType, SwapEffect, hDeviceWindow,
// Windowed, EnableAutoDepthStencil, AutoDepthStencilFormat, Flags, RefreshRate, PresentationInterval
static void applyPresent(uint32_t pp)
{
	uint32_t w = guest::load<uint32_t>(pp), h = guest::load<uint32_t>(pp + 4), fmt = guest::load<uint32_t>(pp + 8);
	if (!w || !h) { w = (uint32_t)user32::screenW; h = (uint32_t)user32::screenH; guest::store<uint32_t>(pp, w); guest::store<uint32_t>(pp + 4, h); }
	if (!fmt) { fmt = FMT_X8R8G8B8; guest::store<uint32_t>(pp + 8, fmt); }
	if (backBuffer) { backBuffer->ref = 0; Obj* b = backBuffer; backBuffer = nullptr; b->ref = 1; release(b); }
	backBuffer = makeSurface(w, h, fmt, 1 /*RENDERTARGET*/, 0);
	backBuffer->isBackBuffer = true;
	if (depthBuffer) { Obj* d = depthBuffer; depthBuffer = nullptr; release(d); }
	if (guest::load<uint32_t>(pp + 32)) depthBuffer = makeSurface(w, h, guest::load<uint32_t>(pp + 36), 2 /*DEPTHSTENCIL*/, 0);
	st.renderTarget = backBuffer;
	st.depth = depthBuffer;
	st.viewport[0] = st.viewport[1] = 0; st.viewport[2] = w; st.viewport[3] = h;
	float z0 = 0.f, z1 = 1.f;
	memcpy(&st.viewport[4], &z0, 4); memcpy(&st.viewport[5], &z1, 4);
	st.backW = w; st.backH = h;
	log("d3d8: back buffer %ux%u format %u, depth %u (windowed %u)", w, h, fmt, guest::load<uint32_t>(pp + 36), guest::load<uint32_t>(pp + 28));
	backend::resize(w, h);
}

// ---- method tables: name and argument count (without this) per interface, in vtable order
struct M { const char* name; int nargs; };
static const M kD3D[] = {{"QueryInterface", 2}, {"AddRef", 0}, {"Release", 0}, {"RegisterSoftwareDevice", 1}, {"GetAdapterCount", 0},
	{"GetAdapterIdentifier", 3}, {"GetAdapterModeCount", 1}, {"EnumAdapterModes", 3}, {"GetAdapterDisplayMode", 2}, {"CheckDeviceType", 5},
	{"CheckDeviceFormat", 6}, {"CheckDeviceMultiSampleType", 5}, {"CheckDepthStencilMatch", 5}, {"GetDeviceCaps", 3}, {"GetAdapterMonitor", 1},
	{"CreateDevice", 6}};
static const M kDevice[] = {{"QueryInterface", 2}, {"AddRef", 0}, {"Release", 0}, {"TestCooperativeLevel", 0}, {"GetAvailableTextureMem", 0},
	{"ResourceManagerDiscardBytes", 1}, {"GetDirect3D", 1}, {"GetDeviceCaps", 1}, {"GetDisplayMode", 1}, {"GetCreationParameters", 1},
	{"SetCursorProperties", 3}, {"SetCursorPosition", 3}, {"ShowCursor", 1}, {"CreateAdditionalSwapChain", 2}, {"Reset", 1}, {"Present", 4},
	{"GetBackBuffer", 3}, {"GetRasterStatus", 1}, {"SetGammaRamp", 2}, {"GetGammaRamp", 1}, {"CreateTexture", 7}, {"CreateVolumeTexture", 8},
	{"CreateCubeTexture", 6}, {"CreateVertexBuffer", 5}, {"CreateIndexBuffer", 5}, {"CreateRenderTarget", 6}, {"CreateDepthStencilSurface", 5},
	{"CreateImageSurface", 4}, {"CopyRects", 5}, {"UpdateTexture", 2}, {"GetFrontBuffer", 1}, {"SetRenderTarget", 2}, {"GetRenderTarget", 1},
	{"GetDepthStencilSurface", 1}, {"BeginScene", 0}, {"EndScene", 0}, {"Clear", 6}, {"SetTransform", 2}, {"GetTransform", 2},
	{"MultiplyTransform", 2}, {"SetViewport", 1}, {"GetViewport", 1}, {"SetMaterial", 1}, {"GetMaterial", 1}, {"SetLight", 2}, {"GetLight", 2},
	{"LightEnable", 2}, {"GetLightEnable", 2}, {"SetClipPlane", 2}, {"GetClipPlane", 2}, {"SetRenderState", 2}, {"GetRenderState", 2},
	{"BeginStateBlock", 0}, {"EndStateBlock", 1}, {"ApplyStateBlock", 1}, {"CaptureStateBlock", 1}, {"DeleteStateBlock", 1},
	{"CreateStateBlock", 2}, {"SetClipStatus", 1}, {"GetClipStatus", 1}, {"GetTexture", 2}, {"SetTexture", 2}, {"GetTextureStageState", 3},
	{"SetTextureStageState", 3}, {"ValidateDevice", 1}, {"GetInfo", 3}, {"SetPaletteEntries", 2}, {"GetPaletteEntries", 2},
	{"SetCurrentTexturePalette", 1}, {"GetCurrentTexturePalette", 1}, {"DrawPrimitive", 3}, {"DrawIndexedPrimitive", 5},
	{"DrawPrimitiveUP", 4}, {"DrawIndexedPrimitiveUP", 8}, {"ProcessVertices", 5}, {"CreateVertexShader", 4}, {"SetVertexShader", 1},
	{"GetVertexShader", 1}, {"DeleteVertexShader", 1}, {"SetVertexShaderConstant", 3}, {"GetVertexShaderConstant", 3},
	{"GetVertexShaderDeclaration", 3}, {"GetVertexShaderFunction", 3}, {"SetStreamSource", 3}, {"GetStreamSource", 3}, {"SetIndices", 2},
	{"GetIndices", 2}, {"CreatePixelShader", 2}, {"SetPixelShader", 1}, {"GetPixelShader", 1}, {"DeletePixelShader", 1},
	{"SetPixelShaderConstant", 3}, {"GetPixelShaderConstant", 3}, {"GetPixelShaderFunction", 3}, {"DrawRectPatch", 3}, {"DrawTriPatch", 3},
	{"DeletePatch", 1}};
// resources: IUnknown, GetDevice, Set/Get/FreePrivateData, Set/GetPriority, PreLoad, GetType
#define RESOURCE {"QueryInterface", 2}, {"AddRef", 0}, {"Release", 0}, {"GetDevice", 1}, {"SetPrivateData", 4}, {"GetPrivateData", 3}, \
	{"FreePrivateData", 1}, {"SetPriority", 1}, {"GetPriority", 0}, {"PreLoad", 0}, {"GetType", 0}
static const M kTexture[] = {RESOURCE, {"SetLOD", 1}, {"GetLOD", 0}, {"GetLevelCount", 0}, {"GetLevelDesc", 2}, {"GetSurfaceLevel", 2},
	{"LockRect", 4}, {"UnlockRect", 1}, {"AddDirtyRect", 1}};
static const M kCube[] = {RESOURCE, {"SetLOD", 1}, {"GetLOD", 0}, {"GetLevelCount", 0}, {"GetLevelDesc", 2}, {"GetCubeMapSurface", 3},
	{"LockRect", 5}, {"UnlockRect", 2}, {"AddDirtyRect", 2}};
static const M kVolume[] = {RESOURCE, {"SetLOD", 1}, {"GetLOD", 0}, {"GetLevelCount", 0}, {"GetLevelDesc", 2}, {"GetVolumeLevel", 2},
	{"LockBox", 4}, {"UnlockBox", 1}, {"AddDirtyBox", 1}};
static const M kSurface[] = {{"QueryInterface", 2}, {"AddRef", 0}, {"Release", 0}, {"GetDevice", 1}, {"SetPrivateData", 4}, {"GetPrivateData", 3},
	{"FreePrivateData", 1}, {"GetContainer", 2}, {"GetDesc", 1}, {"LockRect", 3}, {"UnlockRect", 0}};
static const M kBuffer[] = {RESOURCE, {"Lock", 4}, {"Unlock", 0}, {"GetDesc", 1}};
#undef RESOURCE
static const M* tableOf(Kind k, int& n)
{
	switch (k)
	{
	case D3D: n = sizeof kD3D / sizeof kD3D[0]; return kD3D;
	case Device: n = sizeof kDevice / sizeof kDevice[0]; return kDevice;
	case Texture: n = sizeof kTexture / sizeof kTexture[0]; return kTexture;
	case CubeTexture: n = sizeof kCube / sizeof kCube[0]; return kCube;
	case VolumeTexture: n = sizeof kVolume / sizeof kVolume[0]; return kVolume;
	case Surface: n = sizeof kSurface / sizeof kSurface[0]; return kSurface;
	default: n = sizeof kBuffer / sizeof kBuffer[0]; return kBuffer;
	}
}
static void makeVtables()
{
	for (int k = 0; k < KindCount; k++)
	{
		int n;
		const M* t = tableOf((Kind)k, n);
		uint32_t vt = gmalloc(4 * n);
		for (int i = 0; i < n; i++)
			guest::store<uint32_t>(vt + 4 * i, imports::addDynamic("d3d8.dll", std::string(kindName((Kind)k)) + "::" + t[i].name, method, 4 * (t[i].nargs + 1), (uint32_t)(k << 8 | i)));
		vtables[k] = vt;
	}
}

// ---- the methods
static constexpr uint32_t OK = 0, NOTAVAILABLE = 0x8876086au, INVALIDCALL = 0x8876086cu, E_NOINTERFACE_ = 0x80004002u;
static uint32_t nextShader = 1;

static void unknownCommon(CPU* c, Obj* o, int m)
{
	switch (m)
	{
	case 0: if (ARG(2)) guest::store<uint32_t>(ARG(2), 0); SET(E_NOINTERFACE_); return;
	case 1: SET(++o->ref); return;
	case 2: { int r = o->ref - 1; release(o); SET(r < 0 ? 0 : r); return; }
	}
}

static void d3dMethod(CPU* c, Obj* o, int m)
{
	switch (m)
	{
	case 3: SET(OK); return;                                       // RegisterSoftwareDevice
	case 4: SET(1); return;                                        // GetAdapterCount
	case 5:                                                        // GetAdapterIdentifier(adapter, flags, D3DADAPTER_IDENTIFIER8*)
	{
		uint32_t p = ARG(3);
		memset(guest::host(p), 0, 1100);
		putStr(p, "mp2native.dll"); putStr(p + 512, "Android OpenGL ES (MP2 Native)");
		guest::store<uint32_t>(p + 1024, 0x00060006); guest::store<uint32_t>(p + 1028, 0x00010000);
		guest::store<uint32_t>(p + 1032, 0x10de);   // VendorId: NVIDIA-like (drivers pick paths by vendor)
		guest::store<uint32_t>(p + 1036, 0x0322);
		SET(OK);
		return;
	}
	case 6: SET(modeCount()); return;                              // GetAdapterModeCount
	case 7: if (ARG(2) >= modeCount()) { SET(INVALIDCALL); return; } modeAt(ARG(2), ARG(3)); SET(OK); return;   // EnumAdapterModes
	case 8:                                                        // GetAdapterDisplayMode
		guest::store<uint32_t>(ARG(2), (uint32_t)user32::screenW); guest::store<uint32_t>(ARG(2) + 4, (uint32_t)user32::screenH);
		guest::store<uint32_t>(ARG(2) + 8, 60); guest::store<uint32_t>(ARG(2) + 12, FMT_X8R8G8B8);
		SET(OK);
		return;
	case 9: SET(OK); return;                                       // CheckDeviceType
	case 10:                                                       // CheckDeviceFormat(adapter, type, adapterFmt, usage, rtype, fmt)
	{
		uint32_t usage = ARG(4), fmt = ARG(6);
		bool ok = (usage & 2) ? (fmt == 80 || fmt == 75 || fmt == 77 || fmt == 71) : textureFormatOk(fmt);
		SET(ok ? OK : NOTAVAILABLE);
		return;
	}
	case 11: SET(ARG(5) == 0 ? OK : NOTAVAILABLE); return;         // CheckDeviceMultiSampleType: none
	case 12: SET(OK); return;                                      // CheckDepthStencilMatch
	case 13: fillCaps(ARG(3)); SET(OK); return;                    // GetDeviceCaps
	case 14: SET(0x00010001); return;                              // GetAdapterMonitor
	case 15:                                                       // CreateDevice(adapter, type, hwnd, flags, D3DPRESENT_PARAMETERS*, IDirect3DDevice8**)
	{
		if (!theDevice) { theDevice = newObj(Device); theDevice->parent = o; }
		applyPresent(ARG(5));
		backend::init();
		log("d3d8: CreateDevice (behaviour flags %x)", ARG(4));
		if (ARG(3)) user32::activate(ARG(3));   // the focus window: the game draws only while it is active
		out(ARG(6), theDevice);
		SET(OK);
		return;
	}
	}
	SET(NOTAVAILABLE);
}

static void deviceMethod(CPU* c, Obj* dv, int m)
{
	switch (m)
	{
	case 3: SET(OK); return;                                       // TestCooperativeLevel
	case 4: SET(256u << 20); return;                               // GetAvailableTextureMem
	case 5: SET(OK); return;
	case 6: addRef(dv->parent); out(ARG(1), dv->parent); SET(OK); return;   // GetDirect3D
	case 7: fillCaps(ARG(1)); SET(OK); return;
	case 8:
		guest::store<uint32_t>(ARG(1), st.backW); guest::store<uint32_t>(ARG(1) + 4, st.backH);
		guest::store<uint32_t>(ARG(1) + 8, 60); guest::store<uint32_t>(ARG(1) + 12, FMT_X8R8G8B8);
		SET(OK);
		return;
	case 9: memset(guest::host(ARG(1)), 0, 16); guest::store<uint32_t>(ARG(1) + 4, 1); SET(OK); return;   // GetCreationParameters
	case 10: case 11: SET(OK); return;                             // cursor
	case 12: SET(0); return;
	case 13: SET(NOTAVAILABLE); return;
	case 14: applyPresent(ARG(1)); log("d3d8: Reset"); SET(OK); return;
	case 15: present(); SET(OK); return;                          // Present
	case 16: addRef(backBuffer); out(ARG(3), backBuffer); SET(OK); return;   // GetBackBuffer
	case 17: guest::store<uint32_t>(ARG(1), 0); guest::store<uint32_t>(ARG(1) + 4, 0); SET(OK); return;
	case 18: return;                                               // SetGammaRamp (void)
	case 19: for (int i = 0; i < 256; i++) for (int k = 0; k < 3; k++) guest::store<uint16_t>(ARG(1) + 512 * k + 2 * i, (uint16_t)(i * 257)); return;
	case 20:                                                       // CreateTexture(w, h, levels, usage, fmt, pool, pp)
	{
		Obj* t = newObj(Texture);
		t->w = ARG(1); t->h = ARG(2); t->levels = levelCount(t->w, t->h, ARG(3)); t->usage = ARG(4); t->fmt = ARG(5); t->pool = ARG(6);
		allocLevels(t);
		{
			static std::map<uint64_t, int> seen;   // the first textures of each format / usage / pool
			if (seen[(uint64_t)t->fmt << 32 | t->usage << 8 | t->pool]++ < 3) log("d3d8: CreateTexture %ux%u, %u levels, format %u, usage %x, pool %u", t->w, t->h, t->levels, t->fmt, t->usage, t->pool);
		}
		out(ARG(7), t);
		if (traced(t)) TRACE("d3d8 trace: CreateTexture %ux%u DXT3 levels %u pool %u -> %08x (caller %08x)", t->w, t->h, t->levels, t->pool, t->addr, guest::load<uint32_t>(c->r[ESP]));
		SET(OK);
		return;
	}
	case 21:                                                       // CreateVolumeTexture(w, h, d, levels, usage, fmt, pool, pp)
	{
		Obj* t = newObj(VolumeTexture);
		t->w = ARG(1); t->h = ARG(2); t->d = ARG(3); t->levels = levelCount(t->w, t->h, ARG(4)); t->usage = ARG(5); t->fmt = ARG(6); t->pool = ARG(7);
		allocLevels(t);
		out(ARG(8), t);
		SET(OK);
		return;
	}
	case 22:                                                       // CreateCubeTexture(edge, levels, usage, fmt, pool, pp)
	{
		Obj* t = newObj(CubeTexture);
		t->w = t->h = ARG(1); t->levels = levelCount(t->w, t->h, ARG(2)); t->usage = ARG(3); t->fmt = ARG(4); t->pool = ARG(5); t->faces = 6;
		allocLevels(t);
		out(ARG(6), t);
		SET(OK);
		return;
	}
	case 23: case 24:                                              // CreateVertexBuffer / CreateIndexBuffer(len, usage, fvf|fmt, pool, pp)
	{
		Obj* b = newObj(m == 23 ? VB : IB);
		b->size = ARG(1); b->usage = ARG(2); b->fvf = m == 23 ? ARG(3) : 0; b->fmt = m == 24 ? ARG(3) : 0; b->pool = ARG(4);
		b->data = gmalloc(b->size ? b->size : 16);
		memset(guest::host(b->data), 0, b->size);
		out(ARG(5), b);
		SET(OK);
		return;
	}
	case 25: out(ARG(6), makeSurface(ARG(1), ARG(2), ARG(3), 1, 0)); SET(OK); return;   // CreateRenderTarget
	case 26: out(ARG(5), makeSurface(ARG(1), ARG(2), ARG(3), 2, 0)); SET(OK); return;   // CreateDepthStencilSurface
	case 27: out(ARG(4), makeSurface(ARG(1), ARG(2), ARG(3), 0, 2)); SET(OK); return;   // CreateImageSurface (system memory)
	case 28:                                                       // CopyRects(src, rects, n, dst, points)
	{
		Obj* s = objectAt(ARG(1)); Obj* d = objectAt(ARG(4));
		TRACE("d3d8 trace: CopyRects %08x (%ux%u f%u pool %u) -> %08x (%ux%u f%u pool %u%s) rects %u (caller %08x)", ARG(1), s ? s->w : 0, s ? s->h : 0, s ? s->fmt : 0, s ? s->pool : 0,
			ARG(4), d ? d->w : 0, d ? d->h : 0, d ? d->fmt : 0, d ? d->pool : 0, d && d->container ? " level" : "", ARG(3), guest::load<uint32_t>(c->r[ESP]));
		if (!s || !d) { SET(INVALIDCALL); return; }
		if (s->fmt != d->fmt)
		{
			// different formats: convert (DXT compression included)
			bool ok = true;
			if (!ARG(2) || !ARG(3)) ok = convertRect(s, 0, 0, s->w, s->h, d, 0, 0);
			else
				for (uint32_t i = 0; i < ARG(3) && ok; i++)
				{
					uint32_t r = ARG(2) + 16 * i;
					uint32_t l = guest::load<uint32_t>(r), t = guest::load<uint32_t>(r + 4), rr = guest::load<uint32_t>(r + 8), b = guest::load<uint32_t>(r + 12);
					uint32_t dx = ARG(5) ? guest::load<uint32_t>(ARG(5) + 8 * i) : l, dy = ARG(5) ? guest::load<uint32_t>(ARG(5) + 8 * i + 4) : t;
					ok = convertRect(s, l, t, rr - l, b - t, d, dx, dy);
				}
			if (!ok) { static int n = 0; if (n++ < 10) log("d3d8: CopyRects from format %u to %u is not converted", s->fmt, d->fmt); }
			copies++;
			dirty(d);
			SET(OK);
			return;
		}
		uint32_t sp = pitchOf(s->fmt, s->w), dp = pitchOf(d->fmt, d->w);
		// DXT: copy 4x4 blocks (a block row is one "row" of the pitch)
		bool dxt = isDxt(s->fmt);
		uint32_t bpx = dxt ? (s->fmt == FMT_DXT1 ? 8 : 16) : bitsPerPixel(s->fmt) / 8, g = dxt ? 4 : 1;
		uint32_t sw = (s->w + g - 1) / g, sh = (s->h + g - 1) / g, dw = (d->w + g - 1) / g, dh = (d->h + g - 1) / g;
		auto copy = [&](uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t dx, uint32_t dy) {
			x /= g; y /= g; dx /= g; dy /= g; w = (w + g - 1) / g; h = (h + g - 1) / g;
			if (x >= sw || dx >= dw) return;
			uint32_t n = std::min(w, std::min(sw - x, dw - dx));
			for (uint32_t r = 0; r < h && y + r < sh && dy + r < dh; r++)
				memcpy(guest::host(d->data + (dy + r) * dp + dx * bpx), guest::host(s->data + (y + r) * sp + x * bpx), n * bpx);
		};
		copies++;
		if (!ARG(2) || !ARG(3)) copy(0, 0, s->w, s->h, 0, 0);
		else
			for (uint32_t i = 0; i < ARG(3); i++)
			{
				uint32_t r = ARG(2) + 16 * i;
				uint32_t l = guest::load<uint32_t>(r), t = guest::load<uint32_t>(r + 4), rr = guest::load<uint32_t>(r + 8), b = guest::load<uint32_t>(r + 12);
				uint32_t dx = ARG(5) ? guest::load<uint32_t>(ARG(5) + 8 * i) : l, dy = ARG(5) ? guest::load<uint32_t>(ARG(5) + 8 * i + 4) : t;
				copy(l, t, rr - l, b - t, dx, dy);
			}
		dirty(d);
		SET(OK);
		return;
	}
	case 29:                                                       // UpdateTexture(src, dst)
	{
		Obj* s = objectAt(ARG(1)); Obj* d = objectAt(ARG(2));
		TRACE("d3d8 trace: UpdateTexture %08x (%ux%u f%u levels %u) -> %08x (%ux%u f%u levels %u)", ARG(1), s ? s->w : 0, s ? s->h : 0, s ? s->fmt : 0, s ? s->levels : 0,
			ARG(2), d ? d->w : 0, d ? d->h : 0, d ? d->fmt : 0, d ? d->levels : 0);
		updates++;
		if (s && d && s->size == d->size) { memcpy(guest::host(d->data), guest::host(s->data), s->size); dirty(d); }
		else if (s && d && s->fmt == d->fmt && s->faces == d->faces && !s->levelOff.empty() && !d->levelOff.empty())
		{
			// level counts differ: match levels by size
			for (uint32_t ls = 0; ls < s->levels; ls++)
				for (uint32_t ld = 0; ld < d->levels; ld++)
					if (std::max(1u, s->w >> ls) == std::max(1u, d->w >> ld) && std::max(1u, s->h >> ls) == std::max(1u, d->h >> ld))
					{
						uint32_t n = levelSize(s->fmt, std::max(1u, s->w >> ls), std::max(1u, s->h >> ls));
						memcpy(guest::host(d->data + d->levelOff[ld]), guest::host(s->data + s->levelOff[ls]), n);
					}
			dirty(d);
		}
		SET(OK);
		return;
	}
	case 30: SET(OK); return;                                      // GetFrontBuffer
	case 31:                                                       // SetRenderTarget(rt, ds)
	{
		if (Obj* r = objectAt(ARG(1))) st.renderTarget = r;
		st.depth = objectAt(ARG(2));
		SET(OK);
		return;
	}
	case 32: addRef(st.renderTarget); out(ARG(1), st.renderTarget); SET(OK); return;
	case 33: addRef(st.depth); out(ARG(1), st.depth); SET(st.depth ? OK : NOTAVAILABLE); return;
	case 34: case 35: SET(OK); return;                             // Begin/EndScene
	case 36: backend::clear(ARG(1), ARG(2), ARG(3), ARG(4), guest::load<float>(c->r[ESP] + 24), ARG(6)); SET(OK); return;
	case 37: case 39:                                              // SetTransform / MultiplyTransform
	{
		uint32_t* t = st.transformOf(ARG(1));
		if (t)
		{
			float in[16];
			memcpy(in, guest::host(ARG(2)), 64);
			if (m == 37) memcpy(t, in, 64);
			else
			{
				float a[16], r[16];
				memcpy(a, t, 64);
				for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) { r[i * 4 + j] = 0; for (int k = 0; k < 4; k++) r[i * 4 + j] += in[i * 4 + k] * a[k * 4 + j]; }
				memcpy(t, r, 64);
			}
			st.transformVersion++;
		}
		SET(OK);
		return;
	}
	case 38: { uint32_t* t = st.transformOf(ARG(1)); if (t) memcpy(guest::host(ARG(2)), t, 64); SET(t ? OK : INVALIDCALL); return; }
	case 40: memcpy(st.viewport, guest::host(ARG(1)), 24); SET(OK); return;   // D3DVIEWPORT8 {X, Y, W, H, MinZ, MaxZ}
	case 41: memcpy(guest::host(ARG(1)), st.viewport, 24); SET(OK); return;
	case 42: memcpy(st.material, guest::host(ARG(1)), 68); st.lightVersion++; SET(OK); return;   // D3DMATERIAL8: 4 colours + power
	case 43: memcpy(guest::host(ARG(1)), st.material, 68); SET(OK); return;
	case 44: { Light& L = st.lights[ARG(1)]; memcpy(L.d, guest::host(ARG(2)), 104); st.lightVersion++; SET(OK); return; }   // D3DLIGHT8
	case 45: { auto it = st.lights.find(ARG(1)); if (it == st.lights.end()) { SET(INVALIDCALL); return; } memcpy(guest::host(ARG(2)), it->second.d, 104); SET(OK); return; }
	case 46: st.lights[ARG(1)].enabled = ARG(2) != 0; st.lightVersion++; SET(OK); return;
	case 47: { auto it = st.lights.find(ARG(1)); guest::store<uint32_t>(ARG(2), it != st.lights.end() && it->second.enabled); SET(OK); return; }
	case 48: if (ARG(1) < 6) memcpy(st.clipPlane[ARG(1)], guest::host(ARG(2)), 16); SET(OK); return;
	case 49: if (ARG(1) < 6) memcpy(guest::host(ARG(2)), st.clipPlane[ARG(1)], 16); SET(OK); return;
	case 50: if (ARG(1) < 256) { st.rs[ARG(1)] = ARG(2); st.stateVersion++; } SET(OK); return;   // SetRenderState
	case 51: guest::store<uint32_t>(ARG(2), ARG(1) < 256 ? st.rs[ARG(1)] : 0); SET(OK); return;
	case 52: SET(OK); return;                                      // BeginStateBlock (recording not modelled yet)
	case 53: guest::store<uint32_t>(ARG(1), nextShader++); SET(OK); return;
	case 54: case 55: case 56: SET(OK); return;                    // Apply / Capture / DeleteStateBlock
	case 57: guest::store<uint32_t>(ARG(2), nextShader++); SET(OK); return;   // CreateStateBlock
	case 58: case 59: SET(OK); return;
	case 60: { Obj* t = ARG(1) < 8 ? st.tex[ARG(1)] : nullptr; addRef(t); out(ARG(2), t); SET(OK); return; }
	case 61: if (ARG(1) < 8) { st.tex[ARG(1)] = objectAt(ARG(2)); st.stateVersion++; } SET(OK); return;   // SetTexture
	case 62: guest::store<uint32_t>(ARG(3), ARG(1) < 8 && ARG(2) < 32 ? st.tss[ARG(1)][ARG(2)] : 0); SET(OK); return;
	case 63: if (ARG(1) < 8 && ARG(2) < 32) { st.tss[ARG(1)][ARG(2)] = ARG(3); st.stateVersion++; } SET(OK); return;   // SetTextureStageState
	case 64: guest::store<uint32_t>(ARG(1), 1); SET(OK); return;   // ValidateDevice: one pass
	case 65: SET(0x00000001); return;                              // GetInfo: S_FALSE
	case 66: case 67: case 68: SET(OK); return;
	case 69: guest::store<uint32_t>(ARG(1), 0); SET(OK); return;
	case 70:                                                       // DrawPrimitive(type, start, count)
	{
		DrawCall d; d.prim = ARG(1); d.start = ARG(2); d.count = ARG(3);
		draw(d);
		SET(OK);
		return;
	}
	case 71:                                                       // DrawIndexedPrimitive(type, minIndex, numVertices, startIndex, count)
	{
		DrawCall d; d.prim = ARG(1); d.indexed = true; d.minIndex = ARG(2); d.numVertices = ARG(3); d.start = ARG(4); d.count = ARG(5);
		draw(d);
		SET(OK);
		return;
	}
	case 72:                                                       // DrawPrimitiveUP(type, count, data, stride)
	{
		DrawCall d; d.prim = ARG(1); d.count = ARG(2); d.upVerts = ARG(3); d.upStride = ARG(4);
		draw(d);
		st.streams[0] = {};   // D3D8: the UP call leaves stream 0 unset
		SET(OK);
		return;
	}
	case 73:                                                       // DrawIndexedPrimitiveUP(type, minIndex, numVertices, count, idx, idxFmt, data, stride)
	{
		DrawCall d; d.prim = ARG(1); d.indexed = true; d.minIndex = ARG(2); d.numVertices = ARG(3); d.count = ARG(4);
		d.upIdx = ARG(5); d.upIdxFmt = ARG(6); d.upVerts = ARG(7); d.upStride = ARG(8);
		draw(d);
		st.streams[0] = {};
		st.indices = nullptr;
		SET(OK);
		return;
	}
	case 74: SET(OK); return;                                      // ProcessVertices
	case 75:                                                       // CreateVertexShader(decl, function, pHandle, usage)
	{
		Shader* s = new Shader;
		s->vertex = true;
		for (uint32_t p = ARG(1); p; p += 4) { uint32_t t = guest::load<uint32_t>(p); s->decl.push_back(t); if (t == 0xffffffffu || s->decl.size() > 4096) break; }
		if (ARG(2)) for (uint32_t p = ARG(2);; p += 4) { uint32_t t = guest::load<uint32_t>(p); s->code.push_back(t); if (t == 0x0000ffffu || s->code.size() > 65536) break; }
		uint32_t h = 0x80000001u + 2 * (uint32_t)st.shaders.size();   // odd: never an FVF code
		st.shaders[h] = s;
		guest::store<uint32_t>(ARG(3), h);
		log("d3d8: vertex shader %08x: %zu declaration tokens, %zu code tokens%s", h, s->decl.size(), s->code.size(), ARG(2) ? "" : " (fixed-function with a declaration)");
		SET(OK);
		return;
	}
	case 76: st.vs = ARG(1); st.stateVersion++; SET(OK); return;   // SetVertexShader: FVF or handle
	case 77: guest::store<uint32_t>(ARG(1), st.vs); SET(OK); return;
	case 78: { auto it = st.shaders.find(ARG(1)); if (it != st.shaders.end()) { Shader* sh_ = it->second; st.shaders.erase(it); backend::destroyShader(sh_); } SET(OK); return; }
	case 79: case 91:                                              // Set{Vertex,Pixel}ShaderConstant(reg, data, count)
	{
		float* dst = m == 79 ? st.vsConst : st.psConst;
		uint32_t lim = m == 79 ? 96 : 8;
		for (uint32_t i = 0; i < ARG(3) && ARG(1) + i < lim; i++) memcpy(dst + 4 * (ARG(1) + i), guest::host(ARG(2) + 16 * i), 16);
		st.constVersion++;
		SET(OK);
		return;
	}
	case 80: case 92:
	{
		float* src = m == 80 ? st.vsConst : st.psConst;
		uint32_t lim = m == 80 ? 96 : 8;
		for (uint32_t i = 0; i < ARG(3) && ARG(1) + i < lim; i++) memcpy(guest::host(ARG(2) + 16 * i), src + 4 * (ARG(1) + i), 16);
		SET(OK);
		return;
	}
	case 81: case 82: case 93: guest::store<uint32_t>(ARG(3), 0); SET(OK); return;
	case 83: if (ARG(1) < 16) { st.streams[ARG(1)] = {objectAt(ARG(2)), ARG(3)}; } SET(OK); return;   // SetStreamSource(n, vb, stride)
	case 84: { Stream s = ARG(1) < 16 ? st.streams[ARG(1)] : Stream{}; addRef(s.vb); out(ARG(2), s.vb); guest::store<uint32_t>(ARG(3), s.stride); SET(OK); return; }
	case 85: st.indices = objectAt(ARG(1)); st.baseVertex = ARG(2); SET(OK); return;   // SetIndices(ib, baseVertexIndex)
	case 86: addRef(st.indices); out(ARG(1), st.indices); guest::store<uint32_t>(ARG(2), st.baseVertex); SET(OK); return;
	case 87:                                                       // CreatePixelShader(function, pHandle)
	{
		Shader* s = new Shader;
		for (uint32_t p = ARG(1);; p += 4) { uint32_t t = guest::load<uint32_t>(p); s->code.push_back(t); if (t == 0x0000ffffu || s->code.size() > 65536) break; }
		uint32_t h = 0x90000001u + 2 * (uint32_t)st.shaders.size();
		st.shaders[h] = s;
		guest::store<uint32_t>(ARG(2), h);
		log("d3d8: pixel shader %08x: %zu code tokens (version %08x)", h, s->code.size(), s->code.empty() ? 0 : s->code[0]);
		{
			std::string hexs;
			char b[12];
			for (uint32_t t : s->code) { snprintf(b, sizeof b, "%08x ", t); hexs += b; }
			log("d3d8: pixel shader %08x tokens: %s", h, hexs.c_str());
		}
		SET(OK);
		return;
	}
	case 88: st.ps = ARG(1); st.stateVersion++; SET(OK); return;
	case 89: guest::store<uint32_t>(ARG(1), st.ps); SET(OK); return;
	case 90: { auto it = st.shaders.find(ARG(1)); if (it != st.shaders.end()) { Shader* sh_ = it->second; st.shaders.erase(it); backend::destroyShader(sh_); } SET(OK); return; }
	case 94: case 95: case 96: SET(NOTAVAILABLE); return;          // patches
	}
	SET(NOTAVAILABLE);
}

static void resourceMethod(CPU* c, Obj* o, int m)
{
	// common resource part (indexes 3..10)
	switch (m)
	{
	case 3: addRef(theDevice); out(ARG(1), theDevice); SET(OK); return;   // GetDevice
	case 4: case 6: SET(OK); return;                               // Set/FreePrivateData
	case 5: SET(0x88760866u); return;                              // GetPrivateData: D3DERR_NOTFOUND
	case 7: { uint32_t p = o->priority; o->priority = ARG(1); SET(p); return; }
	case 8: SET(o->priority); return;
	case 9: return;                                                // PreLoad (void)
	case 10: SET(o->kind == Texture ? 3 : o->kind == VolumeTexture ? 4 : o->kind == CubeTexture ? 5 : o->kind == VB ? 6 : o->kind == IB ? 7 : 1); return;
	}
	if (o->kind == VB || o->kind == IB)
	{
		switch (m)
		{
		case 11:                                                   // Lock(offset, size, ppData, flags)
			guest::store<uint32_t>(ARG(3), o->data + std::min(ARG(1), o->size));
			o->locked = true;
			SET(OK);
			return;
		case 12: o->locked = false; o->version++; SET(OK); return;  // Unlock
		case 13:                                                   // GetDesc: D3DVERTEXBUFFER_DESC {Format, Type, Usage, Pool, Size, FVF} / D3DINDEXBUFFER_DESC (no FVF)
		{
			uint32_t p = ARG(1);
			guest::store<uint32_t>(p, o->kind == VB ? 100 : o->fmt); guest::store<uint32_t>(p + 4, o->kind == VB ? 6 : 7);
			guest::store<uint32_t>(p + 8, o->usage); guest::store<uint32_t>(p + 12, o->pool); guest::store<uint32_t>(p + 16, o->size);
			if (o->kind == VB) guest::store<uint32_t>(p + 20, o->fvf);
			SET(OK);
			return;
		}
		}
		SET(NOTAVAILABLE);
		return;
	}
	// textures: SetLOD 11, GetLOD 12, GetLevelCount 13, GetLevelDesc 14, Get*Level 15, Lock 16, Unlock 17, AddDirty 18
	bool cube = o->kind == CubeTexture;
	switch (m)
	{
	case 11: SET(0); return;
	case 12: SET(0); return;
	case 13: SET(o->levels); return;
	case 14:
		if (ARG(1) >= o->levels) { SET(INVALIDCALL); return; }
		surfaceDesc(ARG(2), o->fmt, 1, o->usage, o->pool, std::max(1u, o->w >> ARG(1)), std::max(1u, o->h >> ARG(1)));
		SET(OK);
		return;
	case 15:
	{
		uint32_t face = cube ? ARG(1) : 0, level = cube ? ARG(2) : ARG(1), pp = cube ? ARG(3) : ARG(2);
		if (level >= o->levels || face >= o->faces) { SET(INVALIDCALL); return; }
		Obj* s = levelSurface(o, face, level);
		if (traced(o)) TRACE("d3d8 trace: GetSurfaceLevel %08x level %u -> %08x (caller %08x)", o->addr, level, s->addr, guest::load<uint32_t>(c->r[ESP]));
		addRef(s);
		out(pp, s);
		SET(OK);
		return;
	}
	case 16:
	{
		uint32_t face = cube ? ARG(1) : 0, level = cube ? ARG(2) : ARG(1);
		uint32_t a = cube ? 3 : 2;
		if (level >= o->levels) { SET(INVALIDCALL); return; }
		Obj* s = levelSurface(o, face, level);
		lockRect(s, ARG(a), ARG(a + 1), ARG(a + 2));
		texLocks++;
		if (traced(o)) TRACE("d3d8 trace: texture %08x LockRect level %u rect %08x flags %x (caller %08x)", o->addr, level, ARG(a + 1), ARG(a + 2), guest::load<uint32_t>(c->r[ESP]));
		SET(OK);
		return;
	}
	case 17: if (traced(o)) TRACE("d3d8 trace: texture %08x UnlockRect, first bytes %08x %08x", o->addr, guest::load<uint32_t>(o->data), guest::load<uint32_t>(o->data + 4)); dirty(o); SET(OK); return;
	case 18: dirty(o); SET(OK); return;
	}
	SET(NOTAVAILABLE);
}

static void surfaceMethod(CPU* c, Obj* s, int m)
{
	switch (m)
	{
	case 3: addRef(theDevice); out(ARG(1), theDevice); SET(OK); return;
	case 4: case 6: SET(OK); return;
	case 5: SET(0x88760866u); return;
	case 7: if (s->container) { addRef(s->container); out(ARG(2), s->container); SET(OK); } else { addRef(theDevice); out(ARG(2), theDevice); SET(OK); } return;   // GetContainer
	case 8: surfaceDesc(ARG(1), s->fmt, 1, s->usage, s->pool, s->w, s->h); SET(OK); return;
	case 9: lockRect(s, ARG(1), ARG(2), ARG(3)); if (traced(s)) TRACE("d3d8 trace: surface %08x LockRect rect %08x flags %x (caller %08x)", s->addr, ARG(2), ARG(3), guest::load<uint32_t>(c->r[ESP])); SET(OK); return;
	case 10: s->locked = false; if (traced(s)) TRACE("d3d8 trace: surface %08x UnlockRect, first bytes %08x %08x", s->addr, guest::load<uint32_t>(s->data), guest::load<uint32_t>(s->data + 4)); dirty(s); SET(OK); return;
	}
	SET(NOTAVAILABLE);
}

static void method(CPU* c)
{
	uint32_t user = imports::current->user;
	Kind k = (Kind)(user >> 8);
	int m = (int)(user & 0xff);
	std::lock_guard<std::recursive_mutex> l(mu);
	Obj* o = objectAt(ARG(0));
	if (!o) { log("d3d8: %s::%d on unknown object %08x", kindName(k), m, ARG(0)); SET(INVALIDCALL); return; }
	if (verbose())
	{
		static int n = 0;
		if (n++ < 3000) log("d3d8: %s", imports::current->name.c_str());
	}
	if (m <= 2) { unknownCommon(c, o, m); return; }
	switch (o->kind)
	{
	case D3D: d3dMethod(c, o, m); return;
	case Device: deviceMethod(c, o, m); return;
	case Surface: surfaceMethod(c, o, m); return;
	default: resourceMethod(c, o, m); return;
	}
}

// ---- draw / present: counted here, drawn by the backend
// a frame described draw by draw in the log, once in the menu (frames 600 and 3000): what the game draws and how
static bool dumpThis = false;
static std::string fmt(const char* f, ...)
{
	char b[256];
	va_list ap;
	va_start(ap, f);
	vsnprintf(b, sizeof b, f, ap);
	va_end(ap);
	return b;
}
static void dumpDraw(const DrawCall& d)
{
	Obj* t = st.tex[0];
	const uint32_t* s0 = st.tss[0];
	std::string tex = t ? fmt("%ux%u f%u%s", t->w, t->h, t->fmt, t->usage & 1 ? " rt" : "") : std::string("none");
	Obj* t1 = st.tex[1];
	log("  draw %llu: prim %u x%u %s%s vs %x ps %x | t0 %s t1 %s | c0 op%u %x %x a0 op%u %x %x c1 op%u | blend %u %u/%u at %u/%u z %u/%u cull %u tf %08x | rt %s%s",
		(unsigned long long)drawsFrame, d.prim, d.count, d.indexed ? "idx" : "", d.upVerts ? " UP" : "", st.vs, st.ps,
		tex.c_str(), t1 ? fmt("%ux%u f%u", t1->w, t1->h, t1->fmt).c_str() : "none",
		s0[TSS_COLOROP], s0[TSS_COLORARG1], s0[TSS_COLORARG2], s0[TSS_ALPHAOP], s0[TSS_ALPHAARG1], s0[TSS_ALPHAARG2], st.tss[1][TSS_COLOROP],
		st.rs[RS_ALPHABLENDENABLE], st.rs[RS_SRCBLEND], st.rs[RS_DESTBLEND], st.rs[RS_ALPHATESTENABLE], st.rs[RS_ALPHAREF],
		st.rs[RS_ZENABLE], st.rs[RS_ZFUNC], st.rs[RS_CULLMODE], st.rs[RS_TEXTUREFACTOR],
		st.renderTarget && !st.renderTarget->isBackBuffer ? fmt("%ux%u", st.renderTarget->w, st.renderTarget->h).c_str() : "back", st.rs[RS_LIGHTING] ? " lit" : "");
	if (st.rs[RS_LIGHTING])
	{
		static std::string before;
		std::string now = fmt("    ambient %08x", st.rs[139]);
		for (auto& [n, L] : st.lights)
		{
			if (!L.enabled) continue;
			const float* f = (const float*)L.d;
			now += fmt(" | light %u type %u diffuse %.3g %.3g %.3g ambient %.3g %.3g %.3g at %.4g %.4g %.4g dir %.2g %.2g %.2g range %.3g att %.3g %.3g %.3g", n, L.d[0], f[1], f[2], f[3], f[9], f[10], f[11],
				f[13], f[14], f[15], f[16], f[17], f[18], f[19], f[21], f[22], f[23]);
		}
		if (now != before) log("%s", now.c_str());
		before = now;
	}
	if (t && !t->locked && t->data && t->size)
	{
		// what the font / texture holds: share of non-zero bytes, and for DXT3 the share of non-zero alpha
		const uint8_t* b = (const uint8_t*)guest::host(t->data);
		uint32_t n = t->levelOff.size() > 1 ? t->levelOff[1] : t->size, nz = 0, az = 0, blocks = 0;
		for (uint32_t i = 0; i < n; i++) nz += b[i] != 0;
		if (t->fmt == FMT_DXT3)
			for (uint32_t i = 0; i + 16 <= n; i += 16, blocks++)
			{
				bool any = false;
				for (int k = 0; k < 8; k++) any |= b[i + k] != 0;
				az += any;
			}
		log("    t0: pool %u usage %x levels %u size %u version %u | non-zero bytes %u of %u, DXT3 blocks with alpha %u of %u | locks %u copies %u updates %u",
			t->pool, t->usage, t->levels, t->size, t->version, nz, n, az, blocks, texLocks, copies, updates);
	}
	// indexed geometry from buffers (FVF): the first three vertices, their colour and where they land on screen
	if (d.indexed && !d.upVerts && !(st.vs & 1) && st.indices && st.streams[0].vb)
	{
		Obj* vb = st.streams[0].vb;
		uint32_t stride = st.streams[0].stride, fvf = st.vs;
		uint32_t colOff = 12 + ((fvf & 0x10) ? 12 : 0) + ((fvf & 0x20) ? 4 : 0);
		const float* W = st.transform[10]; const float* V = st.transform[0]; const float* P = st.transform[1];
		log("    world %.3g %.3g %.3g %.3g | %.3g %.3g %.3g | view diag %.3g %.3g %.3g t %.3g %.3g %.3g | proj %.3g %.3g %.3g %.3g %.3g | fog %u clip %u vp %u %u %u %u",
			W[0], W[5], W[10], W[15], W[12], W[13], W[14], V[0], V[5], V[10], V[12], V[13], V[14], P[0], P[5], P[10], P[11], P[14],
			st.rs[RS_FOGENABLE], st.rs[136], st.viewport[0], st.viewport[1], st.viewport[2], st.viewport[3]);
		if (st.ps)
			log("    ps constants c0 %.3g %.3g %.3g %.3g | c1 %.3g %.3g %.3g %.3g | c2 %.3g %.3g %.3g %.3g | c4 %.3g %.3g %.3g %.3g | tss0 ttf %u tci %u",
				st.psConst[0], st.psConst[1], st.psConst[2], st.psConst[3], st.psConst[4], st.psConst[5], st.psConst[6], st.psConst[7],
				st.psConst[8], st.psConst[9], st.psConst[10], st.psConst[11], st.psConst[16], st.psConst[17], st.psConst[18], st.psConst[19],
				st.tss[0][TSS_TEXTURETRANSFORMFLAGS], st.tss[0][TSS_TEXCOORDINDEX]);
		for (uint32_t k = 0; k < 3; k++)
		{
			uint32_t isz = st.indices->fmt == FMT_INDEX32 ? 4 : 2;
			uint32_t ia = st.indices->data + (d.start + k) * isz;
			uint32_t idx = isz == 4 ? guest::load<uint32_t>(ia) : guest::load<uint16_t>(ia);
			uint32_t va = vb->data + (st.baseVertex + idx) * stride;
			if ((st.baseVertex + idx + 1) * stride > vb->size) break;
			const float* p = (const float*)guest::host(va);
			float in[4] = {p[0], p[1], p[2], 1}, w[4], v[4], c[4];
			auto xf = [](const float* a, const float* m, float* o) { for (int j = 0; j < 4; j++) o[j] = a[0] * m[j] + a[1] * m[4 + j] + a[2] * m[8 + j] + a[3] * m[12 + j]; };
			xf(in, W, w); xf(w, V, v); xf(v, P, c);
			uint32_t col = (fvf & 0x40) ? guest::load<uint32_t>(va + colOff) : 0xffffffff;
			const float* uv = (const float*)guest::host(va + colOff + ((fvf & 0x40) ? 4 : 0) + ((fvf & 0x80) ? 4 : 0));
			log("    v%u (index %u): %.2f %.2f %.2f -> clip %.3f %.3f %.3f w %.3f | diffuse %08x | uv %.3f %.3f", k, idx, p[0], p[1], p[2], c[0], c[1], c[2], c[3], col, uv[0], uv[1]);
		}
	}
	// the first vertices of drawn-from-memory geometry: positions, colour
	if (d.upVerts && d.upStride >= 16)
		for (int i = 0; i < 2; i++)
		{
			const float* v = (const float*)guest::host(d.upVerts + i * d.upStride);
			uint32_t c = d.upStride >= 20 ? guest::load<uint32_t>(d.upVerts + i * d.upStride + 16) : 0;
			log("    v%d: %.1f %.1f %.3f %.3f | %08x", i, v[0], v[1], v[2], v[3], c);
		}
}
void draw(const DrawCall& d)
{
	draws++;
	drawsFrame++;
	if (dumpThis) dumpDraw(d);
	backend::draw(d);
}
std::atomic<int> sheetRequest{0};         // taken by glb::present
void requestTextureSheet(int number) { sheetRequest = number; }
static std::atomic<int> dumpRequests{0};
std::atomic<bool> gameplay{false};
std::atomic<int> watchFlashes{0};
void requestFrameDump() { dumpRequests++; }
uint32_t frameNumber() { return (uint32_t)frames; }
std::atomic<int> screenshotRequest{0};   // taken by glctx::present
void requestScreenshot(int number) { screenshotRequest = number; }
void present()
{
	frames++;
	if (dumpThis) log("d3d8: end of the dumped frame %llu", (unsigned long long)frames - 1);
	dumpThis = frames == 600 || frames == 3000;
	if (!dumpThis && dumpRequests.load() > 0) { dumpRequests--; dumpThis = true; }
	if (dumpThis) log("d3d8: frame %llu, draw by draw:", (unsigned long long)frames);
	backend::present();
	static auto last = std::chrono::steady_clock::now();
	static auto logT = last;
	auto now = std::chrono::steady_clock::now();
	if (frames <= 3 || now - logT > std::chrono::seconds(10))
	{
		logT = now;
		log("d3d8: frame %llu, %llu draws in it, %llu draws so far", (unsigned long long)frames, (unsigned long long)drawsFrame, (unsigned long long)draws);
	}
	drawsFrame = 0;
	// without a GPU behind it yet: pace like a 60 Hz display, so the game loop does not spin
	if (!backend::paced())
	{
		auto next = last + std::chrono::microseconds(16667);
		if (next > now) std::this_thread::sleep_until(next);
		last = std::chrono::steady_clock::now();
	}
}
}

// ---- d3d8.dll
IMP_ID("d3d8.dll", "Direct3DCreate8", Direct3DCreate8, 4)
{
	using namespace d3d8;
	std::lock_guard<std::recursive_mutex> l(mu);
	static bool tables = false;
	if (!tables) { makeVtables(); tables = true; }
	Obj* o = newObj(D3D);
	log("Direct3DCreate8(%u)", ARG(0));
	SET(o->addr);
}

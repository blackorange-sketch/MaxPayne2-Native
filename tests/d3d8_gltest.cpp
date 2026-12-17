#include <unistd.h>
// d3d8test: draws a few Direct3D 8 scenes through the GLES backend (d3d8_gl.cpp) on the PC (Mesa, surfaceless)
// and writes them as .ppm files, to check the fixed-function generator, the SM1 translator, textures and states
// without the game. Usage: d3d8test <out dir>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <GLES3/gl3.h>

#include "d3d8.h"
#include "rt.h"

extern const unsigned lifted_count = 0;
extern const LiftedEntry lifted_table[1] = {};

using namespace d3d8;

static std::string outDir;

static Obj* mk(Kind k)
{
	Obj* o = new Obj;
	o->kind = k;
	return o;
}
static Obj* texture(uint32_t w, uint32_t h, uint32_t fmt, const void* pixels, uint32_t size)
{
	Obj* t = mk(Texture);
	t->w = w; t->h = h; t->fmt = fmt; t->levels = 1; t->faces = 1;
	t->levelOff = {0};
	t->size = size;
	t->data = rt::gmalloc(size);
	memcpy(guest::host(t->data), pixels, size);
	return t;
}
static uint32_t guestCopy(const void* p, uint32_t n) { uint32_t a = rt::gmalloc(n); memcpy(guest::host(a), p, n); return a; }

static void save(const char* name)
{
	int w = (int)st.backW, h = (int)st.backH;
	std::vector<uint8_t> px((size_t)w * h * 4);
	extern void readBack(std::vector<uint8_t>&, int, int);
	// on the thread that owns the context (the render thread with MP2_RENDER_THREAD=1)
	struct A { std::vector<uint8_t>* px; int w, h; } a{&px, w, h};
	backend::runOnRenderThread([](void* p) { A* a = (A*)p; readBack(*a->px, a->w, a->h); }, &a);
	std::string path = outDir + "/" + name + ".ppm";
	FILE* f = fopen(path.c_str(), "wb");
	fprintf(f, "P6\n%d %d\n255\n", w, h);
	for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) fwrite(&px[((size_t)y * w + x) * 4], 1, 3, f);
	fclose(f);
	printf("wrote %s\n", path.c_str());
}
// the back buffer, row 0 = D3D's top
void readBack(std::vector<uint8_t>& px, int w, int h)
{
	GLint fb = 0;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
	glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
}

static void identity(float* m) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1; }
static void setDefaults()
{
	st = State();
	st.backW = 320; st.backH = 240;
	st.viewport[2] = 320; st.viewport[3] = 240;
	float one = 1.f; memcpy(&st.viewport[5], &one, 4);
	static Obj* bb = nullptr;
	static Obj* ds = nullptr;
	if (!bb) { bb = mk(Surface); bb->w = 320; bb->h = 240; bb->isBackBuffer = true; bb->usage = 1; ds = mk(Surface); ds->w = 320; ds->h = 240; ds->usage = 2; }
	st.renderTarget = bb; st.depth = ds;
}

int main(int argc, char** argv)
{
	outDir = argc > 1 ? argv[1] : "/tmp/gltest";
	guest::init();
	rt::heapInit();
	setDefaults();
	backend::init();
	backend::resize(320, 240);

	// 1. pretransformed quad, a texture with a red top-left corner, alpha blended over a blue clear
	{
		backend::clear(0, 0, 3, 0xff2040c0, 1.f, 0);
		std::vector<uint32_t> px(64 * 64);
		for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++)
			px[y * 64 + x] = (x < 16 && y < 16) ? 0xffff0000 : (((x / 8) ^ (y / 8)) & 1) ? 0xffffffff : 0x80000000;   // ARGB
		Obj* t = texture(64, 64, FMT_A8R8G8B8, px.data(), 64 * 64 * 4);
		struct V { float x, y, z, rhw; uint32_t c; float u, v; };
		V q[4] = {{40, 30, 0.5f, 1, 0xffffffff, 0, 0}, {280, 30, 0.5f, 1, 0xffffffff, 1, 0}, {40, 210, 0.5f, 1, 0xffffffff, 0, 1}, {280, 210, 0.5f, 1, 0xffffffff, 1, 1}};
		st.vs = 0x4 | 0x40 | 0x100;   // XYZRHW | DIFFUSE | TEX1
		st.tex[0] = t;
		st.tss[0][TSS_MAGFILTER] = st.tss[0][TSS_MINFILTER] = 2;
		st.rs[RS_ALPHABLENDENABLE] = 1; st.rs[RS_SRCBLEND] = 5; st.rs[RS_DESTBLEND] = 6;
		st.rs[RS_ZENABLE] = 0; st.rs[RS_LIGHTING] = 0;
		DrawCall d; d.prim = 5; d.count = 2; d.upVerts = guestCopy(q, sizeof q); d.upStride = sizeof(V);
		st.stateVersion++; st.transformVersion++; st.constVersion++; st.lightVersion++; backend::draw(d);   // the test sets st directly
		save("1_rhw_texture");
	}
	// 2. a lit triangle in 3D: world/view/projection, directional light, material, depth test
	{
		setDefaults();
		backend::clear(0, 0, 3, 0xff101010, 1.f, 0);
		struct V { float x, y, z, nx, ny, nz; };
		V tri[3] = {{-1, -1, 0, 0, 0, -1}, {0, 1, 0, 0, 0, -1}, {1, -1, 0, 0, 0, -1}};
		st.vs = 0x2 | 0x10;   // XYZ | NORMAL
		identity(st.transform[10]);
		float* V_ = st.transform[0]; identity(V_); V_[14] = 3;   // camera 3 units back (D3D: +z into the screen)
		float* P = st.transform[1]; memset(P, 0, 64);
		float fov = 1.0f, zn = 0.1f, zf = 100.f, ys = 1.f / std::tan(fov / 2), xs = ys * 240.f / 320.f;
		P[0] = xs; P[5] = ys; P[10] = zf / (zf - zn); P[11] = 1; P[14] = -zn * zf / (zf - zn);
		float mat[17] = {1, 0.8f, 0.2f, 1, 0.1f, 0.1f, 0.1f, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
		memcpy(st.material, mat, sizeof mat);
		Light L; L.enabled = true;
		float ld[26] = {3, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0};
		memcpy(L.d, ld, sizeof ld);
		L.d[0] = 3;
		st.lights[0] = L;
		st.rs[RS_LIGHTING] = 1; st.rs[RS_AMBIENT] = 0xff202020; st.rs[RS_CULLMODE] = 1;
		st.tss[0][TSS_COLOROP] = 2; st.tss[0][TSS_COLORARG1] = 0;   // SELECTARG1 DIFFUSE
		st.tss[0][TSS_ALPHAOP] = 2; st.tss[0][TSS_ALPHAARG1] = 0;
		DrawCall d; d.prim = 4; d.count = 1; d.upVerts = guestCopy(tri, sizeof tri); d.upStride = sizeof(V);
		st.stateVersion++; st.transformVersion++; st.constVersion++; st.lightVersion++; backend::draw(d);   // the test sets st directly
		save("2_lit_triangle");
	}
	// 3. DXT1 texture (4x4 blocks: red, green / blue, white) on an XYZRHW quad
	{
		setDefaults();
		backend::clear(0, 0, 1, 0xff000000, 1.f, 0);
		auto block = [](uint16_t c) { uint8_t b[8] = {(uint8_t)c, (uint8_t)(c >> 8), (uint8_t)c, (uint8_t)(c >> 8), 0, 0, 0, 0}; return std::vector<uint8_t>(b, b + 8); };
		std::vector<uint8_t> dxt;
		for (uint16_t c : {0xf800, 0x07e0, 0x001f, 0xffff}) { auto b = block(c); dxt.insert(dxt.end(), b.begin(), b.end()); }
		Obj* t = texture(8, 8, FMT_DXT1, dxt.data(), (uint32_t)dxt.size());
		struct V { float x, y, z, rhw; float u, v; };
		V q[4] = {{60, 20, 0, 1, 0, 0}, {260, 20, 0, 1, 1, 0}, {60, 220, 0, 1, 0, 1}, {260, 220, 0, 1, 1, 1}};
		st.vs = 0x4 | 0x100;
		st.tex[0] = t;
		st.rs[RS_ZENABLE] = 0; st.rs[RS_LIGHTING] = 0;
		DrawCall d; d.prim = 5; d.count = 2; d.upVerts = guestCopy(q, sizeof q); d.upStride = sizeof(V);
		st.stateVersion++; st.transformVersion++; st.constVersion++; st.lightVersion++; backend::draw(d);   // the test sets st directly
		save("3_dxt1");
	}
	// 4. vs.1.1 + ps.1.1: m4x4 oPos, v0, c0 / mov oD0, v5 / mov oT0, v7; tex t0 / mul r0, t0, v0
	{
		setDefaults();
		backend::clear(0, 0, 1, 0xff303030, 1.f, 0);
		auto dst = [](int type, int n, int mask = 0xf) { return 0x80000000u | (uint32_t)(type & 7) << 28 | (uint32_t)mask << 16 | (uint32_t)n; };
		auto src = [](int type, int n) { return 0x80000000u | (uint32_t)(type & 7) << 28 | 0xe4u << 16 | (uint32_t)n; };
		std::vector<uint32_t> vsCode = {0xfffe0101, 20, dst(4, 0), src(1, 0), src(2, 0), 1, dst(5, 0), src(1, 5), 1, dst(6, 0), src(1, 7), 0x0000ffff};
		std::vector<uint32_t> psCode = {0xffff0101, 66, dst(3, 0), 5, dst(0, 0), src(3, 0), src(1, 0), 0x0000ffff};
		std::vector<uint32_t> decl = {0x20000000u, 0x40020000u | 0, 0x40040000u | 5, 0x40010000u | 7, 0xffffffffu};   // stream 0: v0 float3, v5 color, v7 float2
		Shader* vs = new Shader; vs->vertex = true; vs->code = vsCode; vs->decl = decl;
		Shader* ps = new Shader; ps->code = psCode;
		st.shaders[0x80000001u] = vs; st.shaders[0x90000003u] = ps;
		st.vs = 0x80000001u; st.ps = 0x90000003u;
		for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) st.vsConst[i * 4 + j] = i == j ? 1.f : 0.f;   // c0..c3 = identity rows
		std::vector<uint32_t> px(16 * 16);
		for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) px[y * 16 + x] = ((x ^ y) & 1) ? 0xffffffff : 0xff00ff00;
		st.tex[0] = texture(16, 16, FMT_X8R8G8B8, px.data(), 16 * 16 * 4);
		struct V { float x, y, z; uint32_t c; float u, v; };
		V tri[3] = {{-0.8f, -0.8f, 0.5f, 0xffff0000, 0, 1}, {0, 0.8f, 0.5f, 0xffffffff, 0.5f, 0}, {0.8f, -0.8f, 0.5f, 0xff0000ff, 1, 1}};
		st.rs[RS_ZENABLE] = 0; st.rs[RS_CULLMODE] = 1;
		DrawCall d; d.prim = 4; d.count = 1; d.upVerts = guestCopy(tri, sizeof tri); d.upStride = sizeof(V);
		st.stateVersion++; st.transformVersion++; st.constVersion++; st.lightVersion++; backend::draw(d);   // the test sets st directly
		save("4_sm11_shaders");
	}
	// 5. like the menu text: FVF XYZ|NORMAL|DIFFUSE|TEX1 from a vertex / index buffer, DXT3 texture modulated by the
	// diffuse colour, alpha blended, depth test ALWAYS, no culling
	{
		setDefaults();
		backend::clear(0, 0, 3, 0xff202020, 1.f, 0);
		// DXT3 8x4: left block opaque white, right block alpha 0x8 grey-ish red
		uint8_t dxt[32] = {};
		for (int i = 0; i < 8; i++) dxt[i] = 0xff;
		dxt[8] = 0xff; dxt[9] = 0xff; dxt[10] = 0xff; dxt[11] = 0xff;
		for (int i = 0; i < 8; i++) dxt[16 + i] = 0x88;
		dxt[24] = 0x00; dxt[25] = 0xf8; dxt[26] = 0x00; dxt[27] = 0xf8;
		st.tex[0] = texture(8, 4, FMT_DXT3, dxt, sizeof dxt);
		struct V { float x, y, z, nx, ny, nz; uint32_t c; float u, v; };
		V q[4] = {{-0.9f, 0.5f, 0.5f, 0, 0, -1, 0xff40ff40, 0, 0}, {0.9f, 0.5f, 0.5f, 0, 0, -1, 0xff40ff40, 1, 0}, {-0.9f, -0.5f, 0.5f, 0, 0, -1, 0xffffffff, 0, 1}, {0.9f, -0.5f, 0.5f, 0, 0, -1, 0xffffffff, 1, 1}};
		Obj* vb = mk(VB); vb->size = sizeof q; vb->data = guestCopy(q, sizeof q); vb->usage = 0x208; vb->version = 1;
		uint16_t idx[6] = {0, 1, 2, 2, 1, 3};
		Obj* ib = mk(IB); ib->size = sizeof idx; ib->data = guestCopy(idx, sizeof idx); ib->fmt = FMT_INDEX16; ib->version = 1;
		st.streams[0].vb = vb; st.streams[0].stride = sizeof(V); st.indices = ib; st.baseVertex = 0;
		st.vs = 0x152;
		st.tss[0][TSS_COLOROP] = 4; st.tss[0][TSS_COLORARG1] = 2; st.tss[0][TSS_COLORARG2] = 0;
		st.tss[0][TSS_ALPHAOP] = 4; st.tss[0][TSS_ALPHAARG1] = 2; st.tss[0][TSS_ALPHAARG2] = 0;
		st.rs[RS_ALPHABLENDENABLE] = 1; st.rs[RS_SRCBLEND] = 5; st.rs[RS_DESTBLEND] = 6;
		st.rs[RS_ZENABLE] = 1; st.rs[RS_ZFUNC] = 8; st.rs[RS_CULLMODE] = 1; st.rs[RS_LIGHTING] = 0;
		DrawCall d; d.prim = 4; d.count = 2; d.indexed = true; d.minIndex = 0; d.numVertices = 4; d.start = 0;
		st.stateVersion++; st.transformVersion++; st.constVersion++; st.lightVersion++; backend::draw(d);   // the test sets st directly
		save("5_menu_text_like");
		// the same quad from vertices 4..7 of a bigger dynamic buffer (minIndex 4): only those are streamed
		backend::clear(0, 0, 3, 0xff202020, 1.f, 0);
		V q2[8]; for (int k = 0; k < 4; k++) { q2[k] = q[k]; q2[k].x += 5; q2[4 + k] = q[k]; }
		Obj* vb2 = mk(VB); vb2->size = sizeof q2; vb2->data = guestCopy(q2, sizeof q2); vb2->usage = 0x208; vb2->version = 1;
		uint16_t idx2[6] = {4, 5, 6, 6, 5, 7};
		Obj* ib2 = mk(IB); ib2->size = sizeof idx2; ib2->data = guestCopy(idx2, sizeof idx2); ib2->fmt = FMT_INDEX16; ib2->usage = 0x208; ib2->version = 1;
		st.streams[0].vb = vb2; st.indices = ib2;
		DrawCall d2; d2.prim = 4; d2.count = 2; d2.indexed = true; d2.minIndex = 4; d2.numVertices = 4; d2.start = 0;
		st.stateVersion++; st.transformVersion++; st.constVersion++; st.lightVersion++; backend::draw(d2);   // the test sets st directly
		save("6_min_index");
	}
	backend::runOnRenderThread([](void*) { printf("GL error at the end: 0x%x\n", glGetError()); }, nullptr);
	fflush(stdout);
	_exit(0);   // the render thread (MP2_RENDER_THREAD=1) still waits for work
	return 0;
}

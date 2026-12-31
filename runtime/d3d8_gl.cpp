// The OpenGL ES 3 backend of d3d8.cpp: draws the recorded Direct3D 8 state.
//
// - Everything is drawn into an off-screen framebuffer the size of the game's back buffer, upside down (D3D's top
//   row is row 0, so render-target textures sample like Direct3D's); Present letterboxes it into the window.
// - Fixed-function vertex and pixel processing are generated as GLSL per state combination (transforms, vertex
//   blending, lighting with material sources, texture coordinate generation and transforms, the texture stage
//   combiners, fog, alpha test); shader model 1 shaders go through d3d8_sm1.cpp. Both share one set of varyings,
//   so any vertex side pairs with any pixel side.
// - Vertex attributes sit at the locations of the vertex shader input registers (v0..v15; FVF elements use the
//   registers of D3D's fixed mapping: position 0, blend weights 1, indices 2, normal 3, point size 4, diffuse 5,
//   specular 6, texture coordinates 7..14).
// - Textures upload from their guest memory when their version changed (locks); DXT goes to the GPU when it has
//   S3TC, else it is decoded here. Static buffers live in GL buffers; dynamic ones are streamed per draw.
#include <GLES3/gl3.h>
#include <EGL/egl.h>
#include <GLES2/gl2ext.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <atomic>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "d3d8.h"
#include "d3d8_sm1.h"
#include "gles_ctx.h"
#include "rt.h"

#ifndef GL_CLAMP_TO_BORDER
#define GL_CLAMP_TO_BORDER 0x812D
#endif
#ifndef GL_TEXTURE_BORDER_COLOR
#define GL_TEXTURE_BORDER_COLOR 0x1004
#endif
#ifndef GL_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#endif

using namespace rt;

namespace d3d8
{
namespace glb
{
// this file sees the render thread's copy of the device state
#define st rst
namespace
{
bool ready = false, s3tc = false, gles32 = false, aniso = false;
void glShadowReset();
void glShadowTexTouched();
GLuint mainFbo = 0, mainColor = 0, mainDepth = 0;
int mainW = 0, mainH = 0;
GLuint vao = 0, streamVbo[16] = {}, streamIbo = 0;
uint64_t drawErrors = 0;

struct GTex { GLuint id = 0; GLenum target = GL_TEXTURE_2D; uint32_t version = ~0u; bool rt = false; uint32_t w = 0, h = 0, levels = 1; };
struct GBuf { GLuint id = 0; uint32_t version = ~0u; };
struct GDepth { GLuint rb = 0; uint32_t w = 0, h = 0; };
std::map<std::tuple<GLuint, int, int, GLuint>, GLuint> fbos;
std::map<uint64_t, GLuint> samplers;

float f32(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

// ---- textures
void dxtColors(const uint8_t* b, uint8_t c[4][4], bool dxt1)
{
	uint16_t c0 = (uint16_t)(b[0] | b[1] << 8), c1 = (uint16_t)(b[2] | b[3] << 8);
	auto ex = [](uint16_t v, uint8_t* o) { o[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31); o[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63); o[2] = (uint8_t)((v & 31) * 255 / 31); o[3] = 255; };
	ex(c0, c[0]); ex(c1, c[1]);
	for (int k = 0; k < 3; k++)
	{
		if (!dxt1 || c0 > c1) { c[2][k] = (uint8_t)((2 * c[0][k] + c[1][k]) / 3); c[3][k] = (uint8_t)((c[0][k] + 2 * c[1][k]) / 3); }
		else { c[2][k] = (uint8_t)((c[0][k] + c[1][k]) / 2); c[3][k] = 0; }
	}
	c[2][3] = 255; c[3][3] = (dxt1 && c0 <= c1) ? 0 : 255;
}
void decodeDxt(const uint8_t* src, uint32_t fmt, uint32_t w, uint32_t h, std::vector<uint8_t>& out)
{
	bool dxt1 = fmt == FMT_DXT1, dxt3 = fmt == FMT_DXT2 || fmt == FMT_DXT3;
	uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bs = dxt1 ? 8 : 16;
	out.assign((size_t)w * h * 4, 0);
	for (uint32_t by = 0; by < bh; by++)
		for (uint32_t bx = 0; bx < bw; bx++)
		{
			const uint8_t* b = src + (by * bw + bx) * bs;
			uint8_t a[16];
			for (int i = 0; i < 16; i++) a[i] = 255;
			if (dxt3) for (int i = 0; i < 16; i++) a[i] = (uint8_t)(((b[i / 2] >> ((i & 1) * 4)) & 15) * 17);
			else if (!dxt1)
			{
				uint8_t a0 = b[0], a1 = b[1], t[8] = {a0, a1};
				if (a0 > a1) for (int i = 1; i < 7; i++) t[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1) / 7);
				else { for (int i = 1; i < 5; i++) t[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1) / 5); t[6] = 0; t[7] = 255; }
				uint64_t bits = 0;
				for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
				for (int i = 0; i < 16; i++) a[i] = t[(bits >> (3 * i)) & 7];
			}
			const uint8_t* cb = dxt1 ? b : b + 8;
			uint8_t c[4][4];
			dxtColors(cb, c, dxt1);
			uint32_t idx = (uint32_t)(cb[4] | cb[5] << 8 | cb[6] << 16 | (uint32_t)cb[7] << 24);
			for (int i = 0; i < 16; i++)
			{
				uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
				if (x >= w || y >= h) continue;
				uint8_t* o = &out[((size_t)y * w + x) * 4];
				const uint8_t* cc = c[(idx >> (2 * i)) & 3];
				o[0] = cc[0]; o[1] = cc[1]; o[2] = cc[2]; o[3] = dxt1 ? cc[3] : a[i];
			}
		}
}
// one level of guest memory -> RGBA8 (row 0 first)
void toRgba(const uint8_t* src, uint32_t fmt, uint32_t w, uint32_t h, std::vector<uint8_t>& out)
{
	if (isDxt(fmt)) { decodeDxt(src, fmt, w, h, out); return; }
	uint32_t pitch = pitchOf(fmt, w);
	out.resize((size_t)w * h * 4);
	for (uint32_t y = 0; y < h; y++)
	{
		const uint8_t* s = src + (size_t)y * pitch;
		uint8_t* o = &out[(size_t)y * w * 4];
		for (uint32_t x = 0; x < w; x++, o += 4)
		{
			switch (fmt)
			{
			case FMT_A8R8G8B8: o[0] = s[x * 4 + 2]; o[1] = s[x * 4 + 1]; o[2] = s[x * 4]; o[3] = s[x * 4 + 3]; break;
			case FMT_X8R8G8B8: o[0] = s[x * 4 + 2]; o[1] = s[x * 4 + 1]; o[2] = s[x * 4]; o[3] = 255; break;
			case FMT_R8G8B8: o[0] = s[x * 3 + 2]; o[1] = s[x * 3 + 1]; o[2] = s[x * 3]; o[3] = 255; break;
			case FMT_R5G6B5: { uint16_t v = (uint16_t)(s[x * 2] | s[x * 2 + 1] << 8); o[0] = (uint8_t)((v >> 11) * 255 / 31); o[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63); o[2] = (uint8_t)((v & 31) * 255 / 31); o[3] = 255; break; }
			case FMT_X1R5G5B5: case FMT_A1R5G5B5:
			{
				uint16_t v = (uint16_t)(s[x * 2] | s[x * 2 + 1] << 8);
				o[0] = (uint8_t)(((v >> 10) & 31) * 255 / 31); o[1] = (uint8_t)(((v >> 5) & 31) * 255 / 31); o[2] = (uint8_t)((v & 31) * 255 / 31);
				o[3] = fmt == FMT_A1R5G5B5 ? ((v >> 15) ? 255 : 0) : 255;
				break;
			}
			case FMT_A4R4G4B4: { uint16_t v = (uint16_t)(s[x * 2] | s[x * 2 + 1] << 8); o[0] = (uint8_t)(((v >> 8) & 15) * 17); o[1] = (uint8_t)(((v >> 4) & 15) * 17); o[2] = (uint8_t)((v & 15) * 17); o[3] = (uint8_t)((v >> 12) * 17); break; }
			case FMT_A8: o[0] = o[1] = o[2] = 0; o[3] = s[x]; break;
			case FMT_L8: o[0] = o[1] = o[2] = s[x]; o[3] = 255; break;
			case FMT_A8L8: o[0] = o[1] = o[2] = s[x * 2]; o[3] = s[x * 2 + 1]; break;
			default: o[0] = o[1] = o[2] = o[3] = 255; break;
			}
		}
	}
}

GLenum s3tcFormat(uint32_t fmt)
{
	switch (fmt)
	{
	case FMT_DXT1: return GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
	case FMT_DXT2: case FMT_DXT3: return GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
	default: return GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
	}
}

GTex* texOf(Obj* t)
{
	if (!t) return nullptr;
	if (t->kind == Surface && t->container) t = t->container;
	if (t->kind == VolumeTexture) return nullptr;   // not drawn yet
	GTex* g = (GTex*)t->backend;
	if (!g)
	{
		g = new GTex;
		t->backend = g;
		g->target = t->kind == CubeTexture ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
		g->rt = (t->usage & 1) != 0;
		g->w = t->w; g->h = t->h; g->levels = t->kind == Surface ? 1 : t->levels;
		glGenTextures(1, &g->id);
		glBindTexture(g->target, g->id);
		glShadowTexTouched();
		glTexParameteri(g->target, GL_TEXTURE_MAX_LEVEL, (GLint)g->levels - 1);
		if (g->rt)
		{
			// render target: storage only, its contents come from drawing
			for (uint32_t f = 0; f < (g->target == GL_TEXTURE_CUBE_MAP ? 6u : 1u); f++)
				for (uint32_t l = 0; l < g->levels; l++)
					glTexImage2D(g->target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + f : GL_TEXTURE_2D, (GLint)l, GL_RGBA8,
						(GLsizei)std::max(1u, g->w >> l), (GLsizei)std::max(1u, g->h >> l), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
			g->version = t->version;
		}
	}
	uint32_t sv = 0;
	const std::vector<uint8_t>* shadow = g->rt || t->kind == Surface ? nullptr : shadowOf(t, &sv);
	if (shadow && g->version != sv && shadow->size() >= t->size)
	{
		glBindTexture(g->target, g->id);
		glShadowTexTouched();
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		std::vector<uint8_t> rgba;
		for (uint32_t f = 0; f < t->faces; f++)
			for (uint32_t l = 0; l < t->levels; l++)
			{
				uint32_t w = std::max(1u, t->w >> l), h = std::max(1u, t->h >> l);
				const uint8_t* src = shadow->data() + t->levelOff[f * t->levels + l];
				GLenum tgt = g->target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + f : GL_TEXTURE_2D;
				if (isDxt(t->fmt) && s3tc)
					glCompressedTexImage2D(tgt, (GLint)l, s3tcFormat(t->fmt), (GLsizei)w, (GLsizei)h, 0, (GLsizei)levelSize(t->fmt, w, h), src);
				else
				{
					toRgba(src, t->fmt, w, h, rgba);
					glTexImage2D(tgt, (GLint)l, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
				}
			}
		g->version = sv;
		shadowUsed(t);
	}
	return g;
}

// a render-target surface that is not a texture level (CreateRenderTarget): a texture of its own
GTex* rtSurface(Obj* s)
{
	GTex* g = (GTex*)s->backend;
	if (!g)
	{
		g = new GTex;
		s->backend = g;
		g->rt = true; g->w = s->w; g->h = s->h;
		glGenTextures(1, &g->id);
		glBindTexture(GL_TEXTURE_2D, g->id);
		glShadowTexTouched();
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)s->w, (GLsizei)s->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	}
	return g;
}
GLuint depthOf(Obj* d)
{
	if (!d) return 0;
	if (d->isBackBuffer || d == st.depth && d->w == (uint32_t)mainW && d->h == (uint32_t)mainH && !d->backend) return mainDepth;
	GDepth* g = (GDepth*)d->backend;
	if (!g)
	{
		g = new GDepth;
		d->backend = g;
		g->w = d->w; g->h = d->h;
		glGenRenderbuffers(1, &g->rb);
		glBindRenderbuffer(GL_RENDERBUFFER, g->rb);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, (GLsizei)d->w, (GLsizei)d->h);
	}
	return g->rb;
}

// binds the framebuffer of the current render target and depth surface; returns its size
void bindTarget(int& w, int& h)
{
	Obj* rtObj = st.renderTarget;
	if (!rtObj || rtObj->isBackBuffer)
	{
		GLuint depth = depthOf(st.depth);
		if (depth == mainDepth || !depth) { glBindFramebuffer(GL_FRAMEBUFFER, mainFbo); w = mainW; h = mainH; return; }
	}
	GLuint color = 0; int level = 0, face = -1;
	if (!rtObj || rtObj->isBackBuffer) color = mainColor;
	else if (rtObj->container) { GTex* g = texOf(rtObj->container); color = g ? g->id : 0; level = (int)rtObj->level; face = rtObj->container->kind == CubeTexture ? (int)rtObj->face : -1; }
	else color = rtSurface(rtObj)->id;
	GLuint depth = depthOf(st.depth);
	auto key = std::make_tuple(color, level, face, depth);
	auto it = fbos.find(key);
	GLuint fb;
	if (it == fbos.end())
	{
		glGenFramebuffers(1, &fb);
		glBindFramebuffer(GL_FRAMEBUFFER, fb);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, face >= 0 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D, color, level);
		if (depth) glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
		GLenum stt = glCheckFramebufferStatus(GL_FRAMEBUFFER);
		if (stt != GL_FRAMEBUFFER_COMPLETE) log("gles: framebuffer incomplete (0x%x) for a %ux%u target", stt, rtObj ? rtObj->w : 0, rtObj ? rtObj->h : 0);
		fbos[key] = fb;
	}
	else fb = it->second;
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	w = rtObj && !rtObj->isBackBuffer ? (int)rtObj->w : mainW;
	h = rtObj && !rtObj->isBackBuffer ? (int)rtObj->h : mainH;
}

GLuint samplerFor(int stage, GTex* g)
{
	const uint32_t* t = st.tss[stage];
	uint32_t au = t[TSS_ADDRESSU], av = t[TSS_ADDRESSV], aw = t[TSS_ADDRESSW], mag = t[TSS_MAGFILTER], mn = t[TSS_MINFILTER], mip = t[TSS_MIPFILTER];
	if (g && g->levels <= 1) mip = 0;
	uint64_t key = (uint64_t)au | (uint64_t)av << 3 | (uint64_t)aw << 6 | (uint64_t)mag << 9 | (uint64_t)mn << 12 | (uint64_t)mip << 15 |
		(uint64_t)std::min<uint32_t>(t[TSS_MAXANISOTROPY], 16) << 18 | (uint64_t)t[TSS_BORDERCOLOR] << 32;
	auto it = samplers.find(key);
	if (it != samplers.end()) return it->second;
	GLuint s;
	glGenSamplers(1, &s);
	auto addr = [](uint32_t a) -> GLint {
		switch (a) { case 2: case 5: return GL_MIRRORED_REPEAT; case 3: return GL_CLAMP_TO_EDGE; case 4: return gles32 ? GL_CLAMP_TO_BORDER : GL_CLAMP_TO_EDGE; }
		return GL_REPEAT;
	};
	glSamplerParameteri(s, GL_TEXTURE_WRAP_S, addr(au));
	glSamplerParameteri(s, GL_TEXTURE_WRAP_T, addr(av));
	glSamplerParameteri(s, GL_TEXTURE_WRAP_R, addr(aw));
	bool magLin = mag >= 2, minLin = mn >= 2;
	glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, magLin ? GL_LINEAR : GL_NEAREST);
	GLint minf = minLin ? GL_LINEAR : GL_NEAREST;
	if (mip == 1) minf = minLin ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
	else if (mip >= 2) minf = minLin ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
	glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, minf);
	if (aniso && (mn == 3 || mag == 3)) glSamplerParameterf(s, GL_TEXTURE_MAX_ANISOTROPY_EXT, (float)std::max<uint32_t>(1, std::min<uint32_t>(t[TSS_MAXANISOTROPY], 16)));
	if (gles32)
	{
		uint32_t b = t[TSS_BORDERCOLOR];
		float c[4] = {((b >> 16) & 255) / 255.f, ((b >> 8) & 255) / 255.f, (b & 255) / 255.f, (b >> 24) / 255.f};
		glSamplerParameterfv(s, GL_TEXTURE_BORDER_COLOR, c);
	}
	samplers[key] = s;
	return s;
}

// ---- vertex layout
enum ElemType { F1, F2, F3, F4, COLOR, UBYTE4, SHORT2, SHORT4 };
struct Elem { int stream, offset, type, reg; };
int elemSize(int t) { static const int s[] = {4, 8, 12, 16, 4, 4, 4, 8}; return s[t]; }

struct Layout
{
	std::vector<Elem> elems;
	bool rhw = false;
	int blendWeights = 0;       // FVF XYZBn (weights besides the implied last one)
	bool blendIndices = false;
	int texDims[8] = {};        // FVF: components of each texture coordinate set (0: none)
	uint32_t regs = 0;          // registers present
	uint32_t bgra = 0;          // registers holding D3DCOLOR
};
Layout fvfLayout(uint32_t fvf)
{
	Layout L;
	int off = 0;
	auto add = [&](int type, int reg) { L.elems.push_back({0, off, type, reg}); L.regs |= 1u << reg; if (type == COLOR) L.bgra |= 1u << reg; off += elemSize(type); };
	uint32_t pos = fvf & 0xe;
	if (pos == 0x4) { add(F4, 0); L.rhw = true; }
	else if (pos)
	{
		add(F3, 0);
		int beta = pos >= 0x6 ? (int)(pos - 0x4) / 2 : 0;   // XYZB1..XYZB5
		if (beta)
		{
			bool lastUbyte = (fvf & 0x1000) != 0;
			int weights = lastUbyte ? beta - 1 : beta;
			if (weights > 0) add(weights == 1 ? F1 : weights == 2 ? F2 : weights == 3 ? F3 : F4, 1);
			if (lastUbyte) { add(UBYTE4, 2); L.blendIndices = true; }
			L.blendWeights = std::min(weights, 3);
		}
	}
	if (fvf & 0x10) add(F3, 3);
	if (fvf & 0x20) add(F1, 4);
	if (fvf & 0x40) add(COLOR, 5);
	if (fvf & 0x80) add(COLOR, 6);
	int ntex = (int)((fvf >> 8) & 0xf);
	for (int i = 0; i < ntex && i < 8; i++)
	{
		uint32_t f = (fvf >> (16 + 2 * i)) & 3;
		int dims = f == 0 ? 2 : f == 1 ? 3 : f == 2 ? 4 : 1;
		L.texDims[i] = dims;
		add(dims == 1 ? F1 : dims == 2 ? F2 : dims == 3 ? F3 : F4, 7 + i);
	}
	return L;
}
Layout declLayout(const std::vector<uint32_t>& decl)
{
	Layout L;
	int stream = 0, off = 0;
	for (size_t i = 0; i < decl.size(); i++)
	{
		uint32_t t = decl[i];
		if (t == 0xffffffffu) break;
		uint32_t type = (t >> 29) & 7;
		if (type == 1) { stream = (int)(t & 0xf); off = 0; }
		else if (type == 2)
		{
			if (t & (1u << 28)) { off += 4 * (int)((t >> 16) & 0xf); continue; }   // skip
			int dt = (int)((t >> 16) & 0xf), reg = (int)(t & 0x1f);
			if (dt > 7) dt = F4;
			L.elems.push_back({stream, off, dt, reg});
			L.regs |= 1u << reg;
			if (dt == COLOR) L.bgra |= 1u << reg;
			if (reg >= 7 && reg < 15) L.texDims[reg - 7] = dt <= F4 ? dt + 1 : 4;
			if (reg == 1) L.blendWeights = dt <= F4 ? std::min(dt + 1, 3) : 0;
			off += elemSize(dt);
		}
		else if (type == 4) i += 4 * ((t >> 25) & 0xf);   // constants: applied in applyDeclConstants
	}
	return L;
}
void applyDeclConstants(const std::vector<uint32_t>& decl)
{
	for (size_t i = 0; i < decl.size(); i++)
	{
		uint32_t t = decl[i];
		if (t == 0xffffffffu) break;
		if (((t >> 29) & 7) == 4)
		{
			uint32_t n = (t >> 25) & 0xf, addr = t & 0x7f;
			for (uint32_t k = 0; k < 4 * n && i + 1 + k < decl.size() && addr * 4 + k < 96 * 4; k++) memcpy(&st.vsConst[addr * 4 + k], &decl[i + 1 + k], 4);
			i += 4 * n;
		}
	}
}

// ---- programs
struct Prog
{
	GLuint id = 0;
	// uniform locations by the name's address (only string literals / static tables): no string hashing per draw
	std::vector<std::pair<const char*, GLint>> locs;
	GLint loc(const char* n)
	{
		for (auto& e : locs) if (e.first == n) return e.second;
		GLint l = glGetUniformLocation(id, n);
		locs.push_back({n, l});
		return l;
	}
	// last values sent, by location: a uniform that did not change is not sent again
	std::vector<std::vector<float>> uc;
	bool same(GLint l, const void* v, size_t bytes)
	{
		if (l < 0) return true;
		if ((size_t)l >= uc.size()) uc.resize((size_t)l + 1);
		auto& c = uc[(size_t)l];
		size_t n = (bytes + 3) / 4;
		if (c.size() == n && memcmp(c.data(), v, bytes) == 0) return true;
		c.assign((const float*)v, (const float*)v + n);
		return false;
	}
	void u4f(GLint l, float a, float b, float c_, float d) { float v[4] = {a, b, c_, d}; if (!same(l, v, 16)) glUniform4f(l, a, b, c_, d); }
	void u1f(GLint l, float a) { if (!same(l, &a, 4)) glUniform1f(l, a); }
	void u1i(GLint l, int a) { if (!same(l, &a, 4)) glUniform1i(l, a); }
	void u4fv(GLint l, int n, const float* v) { if (!same(l, v, (size_t)n * 16)) glUniform4fv(l, n, v); }
	void um4(GLint l, int n, const float* v) { if (!same(l, v, (size_t)n * 64)) glUniformMatrix4fv(l, n, GL_FALSE, v); }
};

// ---- GL state shadow: the calls a draw makes are skipped when the value is already set. Anything that
// changes GL state outside draw() (clears, presenting, uploads) calls glShadowReset().
namespace sh
{
int caps[8];   // DEPTH_TEST BLEND CULL_FACE STENCIL_TEST POLYGON_OFFSET_FILL: -1 unknown
GLenum depthFunc, bs, bd, beq, cullFace; int depthMask, colorMask;
GLint vp[4]; float dr[2], po[2];
GLenum sFunc, sFail, sZFail, sPass; GLint sRef; GLuint sMask, sWMask;
GLuint program, vaoB, arrayBuf, elemBuf, activeTex, tex[8], texTarget[8], samp[8];
uint32_t attrOn;   // enabled attribute arrays
struct Ptr { GLuint buf; uintptr_t off; GLsizei stride; int type; } ptr[16];
float defCol[2][4];
void reset()
{
	for (int& c : caps) c = -1;
	depthFunc = bs = bd = beq = cullFace = 0xffffffffu; depthMask = colorMask = -1;
	vp[0] = vp[1] = vp[2] = vp[3] = -1; dr[0] = dr[1] = po[0] = po[1] = -1e30f;
	sFunc = sFail = sZFail = sPass = 0xffffffffu; sRef = -1; sMask = sWMask = 0xffffffffu;
	program = vaoB = arrayBuf = elemBuf = activeTex = 0xffffffffu;
	for (int i = 0; i < 8; i++) tex[i] = texTarget[i] = samp[i] = 0xffffffffu;
	attrOn = 0xffffffffu;
	for (auto& p : ptr) p = {0xffffffffu, 0, -1, -1};
	defCol[0][0] = defCol[1][0] = -1;
}
void cap(int i, GLenum c, bool on) { if (caps[i] != (int)on) { caps[i] = on; if (on) glEnable(c); else glDisable(c); } }
void bindArray(GLuint b) { if (arrayBuf != b) { arrayBuf = b; glBindBuffer(GL_ARRAY_BUFFER, b); } }
void bindElem(GLuint b) { if (elemBuf != b) { elemBuf = b; glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b); } }
void useProgram(GLuint p) { if (program != p) { program = p; glUseProgram(p); } }
void bindTex(int unit, GLenum target, GLuint id)
{
	if (tex[unit] == id && texTarget[unit] == target) return;
	if (activeTex != (GLuint)unit) { activeTex = (GLuint)unit; glActiveTexture(GL_TEXTURE0 + unit); }
	glBindTexture(target, id);
	tex[unit] = id; texTarget[unit] = target;
}
void sampler(int unit, GLuint s) { if (samp[unit] != s) { samp[unit] = s; glBindSampler((GLuint)unit, s); } }
}
void glShadowReset() { sh::reset(); }
// a texture bound for an upload changes the binding of the active unit
void glShadowTexTouched() { if (sh::activeTex < 8) sh::tex[sh::activeTex] = 0xffffffffu; else for (auto& t : sh::tex) t = 0xffffffffu; }
std::unordered_map<std::string, Prog*> progs;
std::unordered_map<std::string, GLuint> vsCache, fsCache;

GLuint compileShader(GLenum type, const std::string& src, const std::string& what)
{
	GLuint s = glCreateShader(type);
	const char* p = src.c_str();
	glShaderSource(s, 1, &p, nullptr);
	glCompileShader(s);
	GLint ok = 0;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok)
	{
		char b[2048];
		glGetShaderInfoLog(s, sizeof b, nullptr, b);
		static int n = 0;
		if (n++ < 10) log("gles: %s shader does not compile: %s\n%s", what.c_str(), b, src.c_str());
		glDeleteShader(s);
		return 0;
	}
	return s;
}

const char* kVaryOut = "out vec4 v_c0;\nout vec4 v_c1;\nout vec4 v_t[8];\nout float v_fog;\nout float v_ez;\n";
const char* kVaryIn = "in vec4 v_c0;\nin vec4 v_c1;\nin vec4 v_t[8];\nin float v_fog;\nin float v_ez;\n";

uint32_t rs(uint32_t i) { return st.rs[i]; }

// fog and alpha test after the pixel colour (fixed function and pixel shaders alike)
std::string fsCommon()
{
	std::string g = "uniform vec4 u_fogcolor;\nuniform vec4 u_fogp;   // start, end, density, 1/(end-start)\nuniform float u_alpharef;\n";
	g += "vec4 finish(vec4 c) {\n";
	uint32_t fun = rs(RS_ALPHATESTENABLE) ? rs(RS_ALPHAFUNC) : 8;
	static const char* cmp[] = {"", "false", "a < r", "a == r", "a <= r", "a > r", "a != r", "a >= r", "true"};
	if (fun >= 1 && fun <= 7)
	{
		g += "  float a = floor(clamp(c.a, 0.0, 1.0) * 255.0 + 0.5), r = u_alpharef;\n";
		g += std::string("  if (!(") + cmp[fun] + ")) discard;\n";
	}
	if (rs(RS_FOGENABLE))
	{
		uint32_t table = rs(RS_FOGTABLEMODE);
		if (table == 3) g += "  float f = clamp((u_fogp.y - v_ez) * u_fogp.w, 0.0, 1.0);\n";
		else if (table == 1) g += "  float f = exp(-v_ez * u_fogp.z);\n";
		else if (table == 2) g += "  float f = exp(-(v_ez * u_fogp.z) * (v_ez * u_fogp.z));\n";
		else g += "  float f = v_fog;\n";
		g += "  c.rgb = mix(u_fogcolor.rgb, c.rgb, f);\n";
	}
	g += "  return c;\n}\n";
	return g;
}

int texKindOf(int stage)
{
	Obj* t = st.tex[stage];
	if (!t) return 0;
	if (t->kind == CubeTexture) return 2;
	if (t->kind == VolumeTexture) return 0;
	return 1;
}

// fixed-function vertex processing
std::string ffVertex(const Layout& L, std::string& key)
{
	bool lighting = rs(RS_LIGHTING) && !L.rhw && (L.regs & (1u << 3));
	bool hasDiffuse = L.regs & (1u << 5), hasSpec = L.regs & (1u << 6);
	int blend = L.rhw ? 0 : std::min<int>(rs(RS_VERTEXBLEND) == 0xff ? 0 : rs(RS_VERTEXBLEND), 3);
	if (blend > L.blendWeights && !(L.regs & 2)) blend = 0;
	bool fogVertex = rs(RS_FOGENABLE) && rs(RS_FOGTABLEMODE) == 0 && rs(RS_FOGVERTEXMODE) != 0 && !L.rhw;
	key += "ff" + std::to_string(L.regs) + ":" + std::to_string(L.bgra) + (L.rhw ? "r" : "") + "b" + std::to_string(blend) + (L.blendIndices ? "i" : "");
	std::string lightKey;
	struct LInfo { int idx; uint32_t type; };
	std::vector<LInfo> lights;
	if (lighting)
	{
		int n = 0;
		for (auto& [idx, l] : st.lights)
			if (l.enabled && n < 8) { lights.push_back({n++, l.d[0]}); lightKey += (char)('0' + l.d[0]); }
		key += "L" + lightKey + "m" + std::to_string(rs(RS_COLORVERTEX)) + std::to_string(rs(RS_DIFFUSEMATERIALSOURCE)) + std::to_string(rs(RS_AMBIENTMATERIALSOURCE)) +
			std::to_string(rs(RS_SPECULARMATERIALSOURCE)) + std::to_string(rs(RS_EMISSIVEMATERIALSOURCE)) + (rs(RS_SPECULARENABLE) ? "s" : "");
	}
	if (fogVertex) key += "fv" + std::to_string(rs(RS_FOGVERTEXMODE));
	for (int i = 0; i < 8; i++)
	{
		if (st.tss[i][TSS_COLOROP] <= 1 && i > 0) break;
		uint32_t tci = st.tss[i][TSS_TEXCOORDINDEX], ttf = st.tss[i][TSS_TEXTURETRANSFORMFLAGS];
		key += "t" + std::to_string(tci) + "_" + std::to_string(ttf) + "_" + std::to_string(L.texDims[tci & 7]);
	}

	std::string g = "#version 300 es\nprecision highp float;\n";
	for (int r = 0; r < 15; r++) if (L.regs & (1u << r)) g += "layout(location = " + std::to_string(r) + ") in vec4 in" + std::to_string(r) + ";\n";
	g += "uniform mat4 u_world[4];\nuniform mat4 u_view;\nuniform mat4 u_proj;\nuniform mat4 u_texm[8];\n";
	g += "uniform vec4 u_ws;   // widescreen: x scale of pre-transformed (HUD) vertices\nuniform vec4 u_vp;   // rhw: x0, y0, 2/w, 2/h\nuniform vec4 u_zr;   // rhw: minZ, 1/(maxZ-minZ)\nuniform vec4 u_pix;\nuniform vec4 u_fogv;   // start, end, density, 1/(end-start)\n";
	if (lighting)
	{
		g += "uniform vec4 u_mat[4];   // diffuse, ambient, specular, emissive\nuniform float u_power;\nuniform vec4 u_ambient;\n";
		g += "uniform vec4 u_ld[8];\nuniform vec4 u_ls[8];\nuniform vec4 u_la[8];\nuniform vec4 u_lp[8];   // position (view), range\nuniform vec4 u_ldir[8];   // direction (view, towards the light), falloff\nuniform vec4 u_latt[8];   // att0..2, unused\nuniform vec4 u_lspot[8];   // cos(theta/2), cos(phi/2)\n";
	}
	g += kVaryOut;
	g += "void main() {\n";
	auto attr = [&](int r) { std::string v = "in" + std::to_string(r); if (L.bgra & (1u << r)) v += ".zyxw"; return v; };
	std::string diffuse = hasDiffuse ? attr(5) : "vec4(1.0)", specular = hasSpec ? attr(6) : "vec4(0.0)";
	g += "  vec4 dif = " + diffuse + ";\n  vec4 spc = " + specular + ";\n";
	if (L.rhw)
	{
		g += "  vec4 sp = in0; float w = sp.w == 0.0 ? 1.0 : 1.0 / sp.w;\n";
		g += "  vec2 ndc = vec2((sp.x - u_vp.x) * u_vp.z - 1.0, 1.0 - (sp.y - u_vp.y) * u_vp.w);\n";
		g += "  float z = (sp.z - u_zr.x) * u_zr.y;\n";
		g += "  gl_Position = vec4(ndc.x * u_ws.x + u_pix.x, -ndc.y + u_pix.y, z * 2.0 - 1.0, 1.0) * w;\n";
		g += "  vec4 vp = vec4(0.0, 0.0, w, 1.0);\n  vec3 vn = vec3(0.0, 0.0, -1.0);\n  v_ez = w;\n";
	}
	else
	{
		g += "  vec4 P = vec4(in0.xyz, 1.0);\n";
		std::string nrm = (L.regs & (1u << 3)) ? "in3.xyz" : "vec3(0.0)";
		if (blend > 0)
		{
			g += "  vec4 bw = in1; float last = 1.0;\n  vec4 wp = vec4(0.0); vec3 wn = vec3(0.0);\n";
			for (int k = 0; k <= blend; k++)
			{
				std::string wgt = k < blend ? "bw[" + std::to_string(k) + "]" : "last";
				std::string m = "u_world[" + std::to_string(k) + "]";
				g += "  wp += " + m + " * P * " + wgt + "; wn += mat3(" + m + ") * " + nrm + " * " + wgt + ";";
				if (k < blend) g += " last -= " + wgt + ";";
				g += "\n";
			}
		}
		else g += "  vec4 wp = u_world[0] * P; vec3 wn = mat3(u_world[0]) * " + nrm + ";\n";
		g += "  vec4 vp = u_view * wp; vec3 vn = mat3(u_view) * wn;\n";
		g += "  if (dot(vn, vn) > 0.0) vn = normalize(vn);\n";
		g += "  vec4 cp = u_proj * vp;\n";
		g += "  gl_Position = vec4(cp.x + u_pix.x * cp.w, -cp.y + u_pix.y * cp.w, cp.z * 2.0 - cp.w, cp.w);\n";
		g += "  v_ez = abs(vp.z);\n";
	}
	if (lighting)
	{
		auto src = [&](uint32_t s, const char* mat) -> std::string {
			if (rs(RS_COLORVERTEX)) { if (s == 1 && hasDiffuse) return "dif"; if (s == 2 && hasSpec) return "spc"; }
			return mat;
		};
		g += "  vec4 mD = " + src(rs(RS_DIFFUSEMATERIALSOURCE), "u_mat[0]") + ", mA = " + src(rs(RS_AMBIENTMATERIALSOURCE), "u_mat[1]") +
			", mS = " + src(rs(RS_SPECULARMATERIALSOURCE), "u_mat[2]") + ", mE = " + src(rs(RS_EMISSIVEMATERIALSOURCE), "u_mat[3]") + ";\n";
		g += "  vec3 accA = u_ambient.rgb, accD = vec3(0.0), accS = vec3(0.0);\n  vec3 V = -normalize(vp.xyz);\n";
		for (auto& li : lights)
		{
			std::string i = std::to_string(li.idx);
			g += "  {\n";
			if (li.type == 3) g += "    vec3 Ld = u_ldir[" + i + "].xyz; float att = 1.0;\n";
			else
			{
				g += "    vec3 d = u_lp[" + i + "].xyz - vp.xyz; float dist = length(d); vec3 Ld = d / max(dist, 1e-6);\n";
				g += "    float att = dist > u_lp[" + i + "].w ? 0.0 : 1.0 / max(u_latt[" + i + "].x + u_latt[" + i + "].y * dist + u_latt[" + i + "].z * dist * dist, 1e-6);\n";
				if (li.type == 2)
				{
					g += "    float rho = dot(-Ld, -u_ldir[" + i + "].xyz);\n";
					g += "    float spot = rho > u_lspot[" + i + "].x ? 1.0 : rho <= u_lspot[" + i + "].y ? 0.0 : pow(clamp((rho - u_lspot[" + i + "].y) / max(u_lspot[" + i + "].x - u_lspot[" + i + "].y, 1e-6), 0.0, 1.0), u_ldir[" + i + "].w);\n";
					g += "    att *= spot;\n";
				}
			}
			g += "    float nl = max(dot(vn, Ld), 0.0);\n";
			g += "    accA += u_la[" + i + "].rgb * att;\n    accD += u_ld[" + i + "].rgb * nl * att;\n";
			if (rs(RS_SPECULARENABLE)) g += "    if (nl > 0.0) accS += u_ls[" + i + "].rgb * pow(max(dot(vn, normalize(Ld + V)), 0.0), u_power) * att;\n";
			g += "  }\n";
		}
		g += "  v_c0 = clamp(vec4(mE.rgb + mA.rgb * accA + mD.rgb * accD, mD.a), 0.0, 1.0);\n";
		g += "  v_c1 = clamp(vec4(mS.rgb * accS, spc.a), 0.0, 1.0);\n";
	}
	else g += "  v_c0 = dif;\n  v_c1 = spc;\n";
	if (fogVertex)
	{
		uint32_t m = rs(RS_FOGVERTEXMODE);
		if (m == 3) g += "  v_fog = clamp((u_fogv.y - v_ez) * u_fogv.w, 0.0, 1.0);\n";
		else if (m == 1) g += "  v_fog = exp(-v_ez * u_fogv.z);\n";
		else g += "  v_fog = exp(-(v_ez * u_fogv.z) * (v_ez * u_fogv.z));\n";
	}
	else g += "  v_fog = spc.a;\n";
	for (int i = 0; i < 8; i++)
	{
		std::string si = std::to_string(i);
		uint32_t tci = st.tss[i][TSS_TEXCOORDINDEX], ttf = st.tss[i][TSS_TEXTURETRANSFORMFLAGS];
		uint32_t idx = tci & 7, gen = tci >> 16, count = ttf & 0xff;
		std::string tc;
		if (gen == 1) tc = "vec4(vn, 1.0)";
		else if (gen == 2) tc = "vec4(vp.xyz, 1.0)";
		else if (gen == 3) tc = "vec4(reflect(normalize(vp.xyz), vn), 1.0)";
		else
		{
			int dims = L.texDims[idx];
			std::string a = "in" + std::to_string(7 + idx);
			if (!(L.regs & (1u << (7 + idx)))) tc = "vec4(0.0, 0.0, 0.0, 1.0)";
			else if (count && dims == 1) tc = "vec4(" + a + ".x, 1.0, 0.0, 0.0)";
			else if (count && dims == 2) tc = "vec4(" + a + ".xy, 1.0, 0.0)";
			else if (count && dims == 3) tc = "vec4(" + a + ".xyz, 1.0)";
			else tc = a;
		}
		if (count >= 1 && count <= 4) tc = "(u_texm[" + si + "] * " + tc + ")";
		g += "  v_t[" + si + "] = " + tc + ";\n";
	}
	g += "}\n";
	return g;
}

// fixed-function pixel processing: the texture stages
std::string ffPixel(std::string& key)
{
	key += "ffp";
	std::string g = "#version 300 es\nprecision highp float;\n";
	g += kVaryIn;
	g += "uniform vec4 u_tf;\n";
	int stages = 0;
	for (int i = 0; i < 8; i++)
	{
		const uint32_t* t = st.tss[i];
		if (t[TSS_COLOROP] <= 1) break;
		stages++;
		int k = texKindOf(i);
		key += "|" + std::to_string(t[TSS_COLOROP]) + "," + std::to_string(t[TSS_COLORARG0]) + "," + std::to_string(t[TSS_COLORARG1]) + "," + std::to_string(t[TSS_COLORARG2]) +
			"," + std::to_string(t[TSS_ALPHAOP]) + "," + std::to_string(t[TSS_ALPHAARG0]) + "," + std::to_string(t[TSS_ALPHAARG1]) + "," + std::to_string(t[TSS_ALPHAARG2]) +
			"," + std::to_string(t[TSS_RESULTARG]) + "k" + std::to_string(k) + "p" + std::to_string((t[TSS_TEXTURETRANSFORMFLAGS] & 256) ? (t[TSS_TEXTURETRANSFORMFLAGS] & 0xff) : 0);
		if (k == 1) g += "uniform sampler2D s" + std::to_string(i) + ";\n";
		else if (k == 2) g += "uniform samplerCube s" + std::to_string(i) + ";\n";
	}
	key += rs(RS_SPECULARENABLE) ? "S" : "";
	g += fsCommon();
	g += "out vec4 o_color;\nvoid main() {\n  vec4 cur = v_c0, tmp = vec4(0.0), tex;\n";
	for (int i = 0; i < stages; i++)
	{
		const uint32_t* t = st.tss[i];
		std::string si = std::to_string(i);
		int k = texKindOf(i);
		uint32_t ttf = t[TSS_TEXTURETRANSFORMFLAGS];
		std::string coord = "v_t[" + si + "]";
		if (k == 1)
		{
			uint32_t cnt = ttf & 0xff;
			if ((ttf & 256) && cnt >= 2) g += "  tex = textureProj(s" + si + ", vec3(" + coord + ".xy, " + coord + "[" + std::to_string(cnt - 1) + "]));\n";
			else g += "  tex = texture(s" + si + ", " + coord + ".xy);\n";
		}
		else if (k == 2) g += "  tex = texture(s" + si + ", " + coord + ".xyz);\n";
		else g += "  tex = vec4(1.0);\n";
		auto arg = [&](uint32_t a) {
			std::string v;
			switch (a & 0xf) { case 0: v = "v_c0"; break; case 1: v = "cur"; break; case 2: v = "tex"; break; case 3: v = "u_tf"; break; case 4: v = "v_c1"; break; default: v = "tmp"; break; }
			if (a & 0x20) v = v + ".aaaa";
			if (a & 0x10) v = "(1.0 - " + v + ")";
			return v;
		};
		auto op = [&](uint32_t o, uint32_t a0, uint32_t a1, uint32_t a2) -> std::string {
			std::string x = arg(a1), y = arg(a2), z = arg(a0);
			switch (o)
			{
			case 2: return x;
			case 3: return y;
			case 4: return x + " * " + y;
			case 5: return x + " * " + y + " * 2.0";
			case 6: return x + " * " + y + " * 4.0";
			case 7: return x + " + " + y;
			case 8: return x + " + " + y + " - 0.5";
			case 9: return "(" + x + " + " + y + " - 0.5) * 2.0";
			case 10: return x + " - " + y;
			case 11: return x + " + " + y + " - " + x + " * " + y;
			case 12: return "mix(" + y + ", " + x + ", v_c0.a)";
			case 13: return "mix(" + y + ", " + x + ", tex.a)";
			case 14: return "mix(" + y + ", " + x + ", u_tf.a)";
			case 15: return x + " + " + y + " * (1.0 - tex.a)";
			case 16: return "mix(" + y + ", " + x + ", cur.a)";
			case 17: return x;
			case 18: return "vec4(" + x + ".rgb + " + x + ".a * " + y + ".rgb, " + x + ".a)";
			case 19: return "vec4(" + x + ".rgb * " + y + ".rgb + " + x + ".a, " + x + ".a)";
			case 20: return "vec4((1.0 - " + x + ".a) * " + y + ".rgb + " + x + ".rgb, " + x + ".a)";
			case 21: return "vec4((1.0 - " + x + ".rgb) * " + y + ".rgb + " + x + ".a, " + x + ".a)";
			case 24: return "vec4(clamp(dot(" + x + ".rgb * 2.0 - 1.0, " + y + ".rgb * 2.0 - 1.0), 0.0, 1.0))";
			case 25: return z + " + " + x + " * " + y;
			case 26: return "mix(" + y + ", " + x + ", " + z + ")";
			}
			return "cur";   // bump mapping stages: pass through
		};
		std::string c = op(t[TSS_COLOROP], t[TSS_COLORARG0], t[TSS_COLORARG1], t[TSS_COLORARG2]);
		std::string a = t[TSS_ALPHAOP] <= 1 ? "cur" : op(t[TSS_ALPHAOP], t[TSS_ALPHAARG0], t[TSS_ALPHAARG1], t[TSS_ALPHAARG2]);
		std::string dst = t[TSS_RESULTARG] == 5 ? "tmp" : "cur";
		g += "  { vec4 rc = clamp(" + c + ", 0.0, 1.0); vec4 ra = clamp(" + a + ", 0.0, 1.0);";
		if (t[TSS_COLOROP] == 24) g += " " + dst + " = rc; }\n";   // DOTPRODUCT3 replicates into alpha too
		else g += " " + dst + " = vec4(rc.rgb, ra.a); }\n";
	}
	if (rs(RS_SPECULARENABLE)) g += "  cur.rgb = clamp(cur.rgb + v_c1.rgb, 0.0, 1.0);\n";
	g += "  o_color = finish(cur);\n}\n";
	return g;
}

// what the shader generators read, hashed (FNV-1a over the state words): finding the program for a draw
// should not rebuild GLSL text. Render states that only feed uniforms or the fixed pipeline are masked out.
static uint64_t stateHash(const Layout& L, Shader* vsh, Shader* psh)
{
	uint64_t h = 1469598103934665603ull;
	auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ull; };
	for (auto& e : L.elems) mix((uint64_t)e.stream << 48 ^ (uint64_t)e.offset << 32 ^ (uint64_t)e.type << 16 ^ (uint64_t)e.reg);
	mix(L.rhw); mix((uint64_t)L.blendWeights); mix(L.blendIndices); mix(L.regs); mix(L.bgra);
	for (int i = 0; i < 8; i++) mix((uint64_t)L.texDims[i] << 8 ^ (uint64_t)texKindOf(i));
	mix((uintptr_t)vsh); mix((uintptr_t)psh);
	for (int i = 0; i < 8; i++) for (int k = 0; k < 32; k++) mix(st.tss[i][k]);
	static bool uniformOnly[256] = {};
	static bool init = false;
	if (!init)
	{
		init = true;
		// z / stencil / blend / cull / fill: pipeline state; fog parameters, alpha ref, texture factor, ambient: uniforms
		for (int r : {7, 8, 14, 19, 20, 22, 23, 24, 27, 34, 36, 37, 38, 52, 53, 54, 55, 56, 57, 58, 59, 60, 139, 168, 47, 154})
			uniformOnly[r] = true;
	}
	for (int r = 0; r < 256; r++) if (!uniformOnly[r]) mix(st.rs[r]);
	for (auto& [idx, li] : st.lights) if (li.enabled) mix((uint64_t)idx << 32 ^ li.d[0]);
	return h;
}

Prog* programForSlow(const Layout& L, Shader* vsh, Shader* psh);
std::unordered_map<uint64_t, Prog*> progMemo;
Prog* programFor(const Layout& L, Shader* vsh, Shader* psh)
{
	auto& memo = progMemo;
	uint64_t h = stateHash(L, vsh, psh);
	auto it = memo.find(h);
	if (it != memo.end()) return it->second;
	Prog* p = programForSlow(L, vsh, psh);
	if (memo.size() > 8192) memo.clear();
	memo[h] = p;
	return p;
}

Prog* programForSlow(const Layout& L, Shader* vsh, Shader* psh)
{
	std::string vkey, fkey, vsrc, fsrc;
	sm1::Context cx;
	for (int i = 0; i < 8; i++)
	{
		cx.texKind[i] = texKindOf(i);
		cx.projected[i] = (st.tss[i][TSS_TEXTURETRANSFORMFLAGS] & 256) != 0;
	}
	cx.bgraInputs = L.bgra;
	if (vsh && !vsh->code.empty())
	{
		vkey = "vs" + std::to_string((uintptr_t)vsh) + ":" + std::to_string(L.bgra);
		if (!vsCache.count(vkey))
		{
			std::string err;
			vsrc = sm1::translate(vsh->code, true, cx, err);
			if (vsrc.empty()) { static int n = 0; if (n++ < 10) log("gles: vertex shader not translated: %s", err.c_str()); }
		}
	}
	else
	{
		std::string k;
		std::string src = ffVertex(L, k);
		vkey = k;
		if (!vsCache.count(vkey)) vsrc = src;
	}
	cx.fsCommon = fsCommon();
	uint32_t fogKey = rs(RS_FOGENABLE) ? 1 + rs(RS_FOGTABLEMODE) : 0, atKey = rs(RS_ALPHATESTENABLE) ? rs(RS_ALPHAFUNC) : 0;
	if (psh)
	{
		fkey = "ps" + std::to_string((uintptr_t)psh) + "k";
		for (int i = 0; i < 4; i++) fkey += std::to_string(cx.texKind[i]) + (cx.projected[i] ? "p" : "");
		fkey += "f" + std::to_string(fogKey) + "a" + std::to_string(atKey);
		if (!fsCache.count(fkey))
		{
			std::string err;
			fsrc = sm1::translate(psh->code, false, cx, err);
			if (fsrc.empty()) { static int n = 0; if (n++ < 10) log("gles: pixel shader not translated: %s", err.c_str()); }
		}
	}
	else
	{
		std::string k;
		std::string src = ffPixel(k);
		fkey = k + "f" + std::to_string(fogKey) + "a" + std::to_string(atKey);
		if (!fsCache.count(fkey)) fsrc = src;
	}
	std::string key = vkey + "#" + fkey;
	auto it = progs.find(key);
	if (it != progs.end()) return it->second;
	GLuint vs = vsCache.count(vkey) ? vsCache[vkey] : (vsrc.empty() ? 0 : compileShader(GL_VERTEX_SHADER, vsrc, "vertex"));
	GLuint fs = fsCache.count(fkey) ? fsCache[fkey] : (fsrc.empty() ? 0 : compileShader(GL_FRAGMENT_SHADER, fsrc, "fragment"));
	if (vs) vsCache[vkey] = vs;
	if (fs) fsCache[fkey] = fs;
	Prog* p = new Prog;
	progs[key] = p;
	if (!vs || !fs) return p;
	p->id = glCreateProgram();
	glAttachShader(p->id, vs);
	glAttachShader(p->id, fs);
	glLinkProgram(p->id);
	GLint ok = 0;
	glGetProgramiv(p->id, GL_LINK_STATUS, &ok);
	if (!ok)
	{
		char b[1024];
		glGetProgramInfoLog(p->id, sizeof b, nullptr, b);
		log("gles: program does not link: %s", b);
		glDeleteProgram(p->id);
		p->id = 0;
	}
	static int made = 0;
	if (made++ < 40) log("gles: program %d (%s%s)", made, vsh && !vsh->code.empty() ? "vs.1.x" : "fixed-function vertices", psh ? " + ps.1.x" : " + texture stages");
	return p;
}

void colorOf(uint32_t c, float* o) { o[0] = ((c >> 16) & 255) / 255.f; o[1] = ((c >> 8) & 255) / 255.f; o[2] = (c & 255) / 255.f; o[3] = (c >> 24) / 255.f; }

void mul(const float* a, const float* b, float* r)   // r = a * b (D3D row vectors)
{
	for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) { float s = 0; for (int k = 0; k < 4; k++) s += a[i * 4 + k] * b[k * 4 + j]; r[i * 4 + j] = s; }
}

void setUniforms(Prog* p, const Layout& L, int tw, int th)
{
	GLint l;
	const uint32_t* vp = st.viewport;
	float vpw = (float)std::max<uint32_t>(1, vp[2]), vph = (float)std::max<uint32_t>(1, vp[3]);
	float minZ = f32(vp[4]), maxZ = f32(vp[5]);
	(void)tw; (void)th;
	p->u4f(p->loc("u_pix"), 1.f / vpw, 1.f / vph, 0, 0);
	p->u4f(p->loc("u_vp"), (float)vp[0], (float)vp[1], 2.f / vpw, 2.f / vph);
	p->u4f(p->loc("u_zr"), minZ, maxZ > minZ ? 1.f / (maxZ - minZ) : 1.f, 0, 0);
	p->um4(p->loc("u_world"), 4, &st.transform[10][0]);
	p->um4(p->loc("u_view"), 1, st.transform[0]);
	p->um4(p->loc("u_proj"), 1, st.transform[1]);
	p->u4f(p->loc("u_ws"), 1.f, 0, 0, 0);
	p->um4(p->loc("u_texm"), 8, &st.transform[2][0]);
	p->u4fv(p->loc("c"), 96, st.vsConst);
	p->u4fv(p->loc("pc"), 8, st.psConst);
	float fs = f32(rs(RS_FOGSTART)), fe = f32(rs(RS_FOGEND)), fd = f32(rs(RS_FOGDENSITY));
	float inv = fe != fs ? 1.f / (fe - fs) : 0.f;
	p->u4f(p->loc("u_fogv"), fs, fe, fd, inv);
	p->u4f(p->loc("u_fogp"), fs, fe, fd, inv);
	float c[4];
	colorOf(rs(RS_FOGCOLOR), c);
	p->u4fv(p->loc("u_fogcolor"), 1, c);
	colorOf(rs(RS_TEXTUREFACTOR), c);
	p->u4fv(p->loc("u_tf"), 1, c);
	p->u1f(p->loc("u_alpharef"), (float)(rs(RS_ALPHAREF) & 255));
	if ((l = p->loc("u_mat")) >= 0)
	{
		float m[16];
		memcpy(m, st.material, 64);
		p->u4fv(l, 4, m);
		p->u1f(p->loc("u_power"), f32(st.material[16]));
		colorOf(rs(RS_AMBIENT), c);
		p->u4fv(p->loc("u_ambient"), 1, c);
		float ld[8][4] = {}, ls[8][4] = {}, la[8][4] = {}, lp[8][4] = {}, ldir[8][4] = {}, latt[8][4] = {}, lspot[8][4] = {};
		const float* V = st.transform[0];
		int n = 0;
		for (auto& [idx, li] : st.lights)
		{
			if (!li.enabled || n >= 8) continue;
			const float* d = (const float*)li.d;
			memcpy(ld[n], d + 1, 16); memcpy(ls[n], d + 5, 16); memcpy(la[n], d + 9, 16);
			float P[3] = {d[13], d[14], d[15]}, D[3] = {d[16], d[17], d[18]};
			for (int k = 0; k < 3; k++) lp[n][k] = P[0] * V[k] + P[1] * V[4 + k] + P[2] * V[8 + k] + V[12 + k];
			lp[n][3] = d[19];   // range
			float dv[3];
			for (int k = 0; k < 3; k++) dv[k] = D[0] * V[k] + D[1] * V[4 + k] + D[2] * V[8 + k];
			float len = std::sqrt(dv[0] * dv[0] + dv[1] * dv[1] + dv[2] * dv[2]);
			if (len > 0) for (int k = 0; k < 3; k++) dv[k] /= len;
			for (int k = 0; k < 3; k++) ldir[n][k] = -dv[k];   // towards the light
			ldir[n][3] = d[20];   // falloff
			latt[n][0] = d[21]; latt[n][1] = d[22]; latt[n][2] = d[23];
			lspot[n][0] = std::cos(d[24] * 0.5f); lspot[n][1] = std::cos(d[25] * 0.5f);
			n++;
		}
		p->u4fv(p->loc("u_ld"), 8, &ld[0][0]); p->u4fv(p->loc("u_ls"), 8, &ls[0][0]); p->u4fv(p->loc("u_la"), 8, &la[0][0]);
		p->u4fv(p->loc("u_lp"), 8, &lp[0][0]); p->u4fv(p->loc("u_ldir"), 8, &ldir[0][0]); p->u4fv(p->loc("u_latt"), 8, &latt[0][0]);
		p->u4fv(p->loc("u_lspot"), 8, &lspot[0][0]);
	}
	// bump environment matrices (texbem)
	for (int i = 0; i < 4; i++)
	{
		static const char* const bem[4] = {"bem0", "bem1", "bem2", "bem3"}, *const beml[4] = {"beml0", "beml1", "beml2", "beml3"};
		if ((l = p->loc(bem[i])) >= 0) p->u4f(l, f32(st.tss[i][TSS_BUMPENVMAT00]), f32(st.tss[i][TSS_BUMPENVMAT00 + 2]), f32(st.tss[i][TSS_BUMPENVMAT00 + 1]), f32(st.tss[i][TSS_BUMPENVMAT00 + 3]));
		if ((l = p->loc(beml[i])) >= 0) p->u4f(l, f32(st.tss[i][TSS_BUMPENVLSCALE]), f32(st.tss[i][TSS_BUMPENVLOFFSET]), 0, 0);
	}
	(void)L;
}

GLenum blendFactor(uint32_t b)
{
	switch (b)
	{
	case 1: return GL_ZERO; case 2: return GL_ONE; case 3: return GL_SRC_COLOR; case 4: return GL_ONE_MINUS_SRC_COLOR; case 5: return GL_SRC_ALPHA;
	case 6: return GL_ONE_MINUS_SRC_ALPHA; case 7: return GL_DST_ALPHA; case 8: return GL_ONE_MINUS_DST_ALPHA; case 9: return GL_DST_COLOR;
	case 10: return GL_ONE_MINUS_DST_COLOR; case 11: return GL_SRC_ALPHA_SATURATE;
	}
	return GL_ONE;
}
GLenum cmpFunc(uint32_t f)
{
	static const GLenum m[] = {GL_ALWAYS, GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
	return f <= 8 ? m[f] : GL_ALWAYS;
}
GLenum stencilOp(uint32_t o)
{
	static const GLenum m[] = {GL_KEEP, GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP};
	return o <= 8 ? m[o] : GL_KEEP;
}

void applyRenderState(int tw, int th)
{
	const uint32_t* vp = st.viewport;
	GLint v[4] = {(GLint)vp[0], (GLint)vp[1], (GLint)std::max<uint32_t>(1, vp[2]), (GLint)std::max<uint32_t>(1, vp[3])};
	if (memcmp(v, sh::vp, sizeof v)) { memcpy(sh::vp, v, sizeof v); glViewport(v[0], v[1], v[2], v[3]); }
	float dn = std::min(1.f, std::max(0.f, f32(vp[4]))), df = std::min(1.f, std::max(0.f, f32(vp[5])));
	if (dn != sh::dr[0] || df != sh::dr[1]) { sh::dr[0] = dn; sh::dr[1] = df; glDepthRangef(dn, df); }
	(void)tw; (void)th;
	bool depthOn = rs(RS_ZENABLE) != 0 && st.depth;
	sh::cap(0, GL_DEPTH_TEST, depthOn);
	if (depthOn) { GLenum f = cmpFunc(rs(RS_ZFUNC)); if (f != sh::depthFunc) { sh::depthFunc = f; glDepthFunc(f); } }
	int dm = depthOn && rs(RS_ZWRITEENABLE) ? 1 : 0;
	if (dm != sh::depthMask) { sh::depthMask = dm; glDepthMask(dm ? GL_TRUE : GL_FALSE); }
	bool blend = rs(RS_ALPHABLENDENABLE) != 0;
	sh::cap(1, GL_BLEND, blend);
	if (blend)
	{
		uint32_t sb = rs(RS_SRCBLEND), db = rs(RS_DESTBLEND);
		GLenum s = blendFactor(sb), d = blendFactor(db);
		if (sb == 12) { s = GL_SRC_ALPHA; d = GL_ONE_MINUS_SRC_ALPHA; }        // BOTHSRCALPHA
		else if (sb == 13) { s = GL_ONE_MINUS_SRC_ALPHA; d = GL_SRC_ALPHA; }   // BOTHINVSRCALPHA
		if (s != sh::bs || d != sh::bd) { sh::bs = s; sh::bd = d; glBlendFunc(s, d); }
		static const GLenum ops[] = {GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX};
		uint32_t o = rs(RS_BLENDOP);
		GLenum eq = o <= 5 ? ops[o] : GL_FUNC_ADD;
		if (eq != sh::beq) { sh::beq = eq; glBlendEquation(eq); }
	}
	uint32_t cull = rs(RS_CULLMODE);
	// drawn upside down, the GL window mirrors D3D's screen: D3D's counter-clockwise triangles are GL's clockwise
	// (back faces with the default front face, GL_CCW, which is never changed)
	sh::cap(2, GL_CULL_FACE, cull != 1);
	if (cull != 1) { GLenum cf = cull == 3 ? GL_BACK : GL_FRONT; if (cf != sh::cullFace) { sh::cullFace = cf; glCullFace(cf); } }
	bool sten = rs(RS_STENCILENABLE) && st.depth;
	sh::cap(3, GL_STENCIL_TEST, sten);
	if (sten)
	{
		GLenum f = cmpFunc(rs(RS_STENCILFUNC));
		GLint ref = (GLint)rs(RS_STENCILREF);
		GLuint m = rs(RS_STENCILMASK), wm = rs(RS_STENCILWRITEMASK);
		GLenum a = stencilOp(rs(RS_STENCILFAIL)), b = stencilOp(rs(RS_STENCILZFAIL)), c = stencilOp(rs(RS_STENCILPASS));
		if (f != sh::sFunc || ref != sh::sRef || m != sh::sMask) { sh::sFunc = f; sh::sRef = ref; sh::sMask = m; glStencilFunc(f, ref, m); }
		if (a != sh::sFail || b != sh::sZFail || c != sh::sPass) { sh::sFail = a; sh::sZFail = b; sh::sPass = c; glStencilOp(a, b, c); }
		if (wm != sh::sWMask) { sh::sWMask = wm; glStencilMask(wm); }
	}
	int cw = (int)(rs(RS_COLORWRITEENABLE) & 15);
	if (cw != sh::colorMask) { sh::colorMask = cw; glColorMask(cw & 1, (cw >> 1) & 1, (cw >> 2) & 1, (cw >> 3) & 1); }
	int zb = (int)rs(RS_ZBIAS);
	sh::cap(4, GL_POLYGON_OFFSET_FILL, zb != 0);
	if (zb && (sh::po[0] != -0.5f * zb || sh::po[1] != -2.0f * zb)) { sh::po[0] = -0.5f * zb; sh::po[1] = -2.0f * zb; glPolygonOffset(sh::po[0], sh::po[1]); }
}

GLenum glPrim(uint32_t p)
{
	switch (p) { case 1: return GL_POINTS; case 2: return GL_LINES; case 3: return GL_LINE_STRIP; case 5: return GL_TRIANGLE_STRIP; case 6: return GL_TRIANGLE_FAN; }
	return GL_TRIANGLES;
}

// a vertex attribute pointer for one element
// streaming data (dynamic buffers, draws from memory): one big buffer each for vertices and indices, written at a
// moving offset through unsynchronised mappings; orphaned when full. Cheaper than glBufferData per draw.
struct Ring
{
	GLuint id = 0; GLenum target = 0; size_t size = 0, pos = 0;
	size_t put(const void* src, size_t n, GLuint buf = 0)
	{
		if (buf) { sh::bindArray(buf); glBufferData(target, (GLsizeiptr)n, src, GL_STREAM_DRAW); return 0; }
		// one fresh allocation per upload (as before the ring): writing through a mapping went into uncached
		// memory on Adreno, and the copies in libc became the largest cost of a frame
		if (target == GL_ARRAY_BUFFER) sh::bindArray(id); else sh::bindElem(id);
		glBufferData(target, (GLsizeiptr)n, src, GL_STREAM_DRAW);
		return 0;
	}
};
Ring vring, iring;
typedef void (*PFN_DrawElementsBaseVertex)(GLenum, GLsizei, GLenum, const void*, GLint);
PFN_DrawElementsBaseVertex pDrawElementsBaseVertex = nullptr;   // GLES 3.2 (looked up: not in every gl3.h)
uint64_t upDyn = 0, upStatic = 0, upStaticCount = 0, upIdx = 0;

uint32_t attrWanted = 0;   // attribute arrays this draw uses
void attrib(const Elem& e, GLsizei stride, uintptr_t base)
{
	GLuint loc = (GLuint)e.reg;
	attrWanted |= 1u << loc;
	const void* p = (const void*)(base + (uintptr_t)e.offset);
	sh::Ptr want{sh::arrayBuf, (uintptr_t)p, stride, (int)e.type};
	sh::Ptr& have = sh::ptr[loc];
	if (have.buf == want.buf && have.off == want.off && have.stride == want.stride && have.type == want.type) return;
	have = want;
	switch (e.type)
	{
	case F1: glVertexAttribPointer(loc, 1, GL_FLOAT, GL_FALSE, stride, p); break;
	case F2: glVertexAttribPointer(loc, 2, GL_FLOAT, GL_FALSE, stride, p); break;
	case F3: glVertexAttribPointer(loc, 3, GL_FLOAT, GL_FALSE, stride, p); break;
	case F4: glVertexAttribPointer(loc, 4, GL_FLOAT, GL_FALSE, stride, p); break;
	case COLOR: glVertexAttribPointer(loc, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, p); break;
	case UBYTE4: glVertexAttribPointer(loc, 4, GL_UNSIGNED_BYTE, GL_FALSE, stride, p); break;
	case SHORT2: glVertexAttribPointer(loc, 2, GL_SHORT, GL_FALSE, stride, p); break;
	case SHORT4: glVertexAttribPointer(loc, 4, GL_SHORT, GL_FALSE, stride, p); break;
	}
}
}

// ---- interface
void init()
{
	if (ready) return;
	if (!glctx::init()) return;
	const char* ver = (const char*)glGetString(GL_VERSION);
	gles32 = ver && strstr(ver, "OpenGL ES 3.") && ver[12] >= '2';
	s3tc = glctx::hasExt("GL_EXT_texture_compression_s3tc") || glctx::hasExt("GL_EXT_texture_compression_dxt1");
	aniso = glctx::hasExt("GL_EXT_texture_filter_anisotropic");
	glGenVertexArrays(1, &vao);
	glGenBuffers(16, streamVbo);
	glGenBuffers(1, &streamIbo);
	glGenBuffers(1, &vring.id); vring.target = GL_ARRAY_BUFFER;
	if (gles32) pDrawElementsBaseVertex = (PFN_DrawElementsBaseVertex)eglGetProcAddress("glDrawElementsBaseVertex");
	if (!pDrawElementsBaseVertex) pDrawElementsBaseVertex = (PFN_DrawElementsBaseVertex)eglGetProcAddress("glDrawElementsBaseVertexEXT");
	glGenBuffers(1, &iring.id); iring.target = GL_ELEMENT_ARRAY_BUFFER;
	ready = true;
	log("gles: renderer ready (S3TC %s [s3tc %d, dxt1 %d], GLES 3.2 %s)", s3tc ? "on the GPU" : "decoded on the CPU",
		glctx::hasExt("GL_EXT_texture_compression_s3tc"), glctx::hasExt("GL_EXT_texture_compression_dxt1"), gles32 ? "yes" : "no");
	if (st.backW) resize(st.backW, st.backH);
	glShadowReset();
}

void resize(uint32_t w, uint32_t h)
{
	if (!ready) return;
	if ((int)w == mainW && (int)h == mainH && mainFbo) return;
	if (mainFbo) { glDeleteFramebuffers(1, &mainFbo); glDeleteTextures(1, &mainColor); glDeleteRenderbuffers(1, &mainDepth); }
	for (auto& [k, fb] : fbos) glDeleteFramebuffers(1, &fb);
	fbos.clear();
	mainW = (int)w; mainH = (int)h;
	glGenTextures(1, &mainColor);
	glBindTexture(GL_TEXTURE_2D, mainColor);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, mainW, mainH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	glGenRenderbuffers(1, &mainDepth);
	glBindRenderbuffer(GL_RENDERBUFFER, mainDepth);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, mainW, mainH);
	glGenFramebuffers(1, &mainFbo);
	glBindFramebuffer(GL_FRAMEBUFFER, mainFbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mainColor, 0);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, mainDepth);
	GLenum s = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	log("gles: back buffer %dx%d%s", mainW, mainH, s == GL_FRAMEBUFFER_COMPLETE ? "" : " (incomplete!)");
	glShadowReset();
}

void clear(uint32_t count, const uint32_t* rects, uint32_t flags, uint32_t color, float z, uint32_t stencil)
{
	if (!ready) return;
	int tw, th;
	bindTarget(tw, th);
	GLbitfield mask = 0;
	if (flags & 1) { float c[4]; colorOf(color, c); glClearColor(c[0], c[1], c[2], c[3]); glColorMask(1, 1, 1, 1); mask |= GL_COLOR_BUFFER_BIT; }
	if ((flags & 2) && st.depth) { glClearDepthf(z); glDepthMask(GL_TRUE); mask |= GL_DEPTH_BUFFER_BIT; }
	if ((flags & 4) && st.depth) { glClearStencil((GLint)stencil); glStencilMask(0xff); mask |= GL_STENCIL_BUFFER_BIT; }
	if (!mask) return;
	// D3D clears the viewport (and the given rectangles inside it)
	const uint32_t* vp = st.viewport;
	glEnable(GL_SCISSOR_TEST);
	if (!count || !rects) { glScissor((GLint)vp[0], (GLint)vp[1], (GLsizei)vp[2], (GLsizei)vp[3]); glClear(mask); }
	else
		for (uint32_t i = 0; i < count; i++)
		{
			int32_t x1 = (int32_t)rects[4 * i], y1 = (int32_t)rects[4 * i + 1];
			int32_t x2 = (int32_t)rects[4 * i + 2], y2 = (int32_t)rects[4 * i + 3];
			x1 = std::max<int32_t>(x1, (int32_t)vp[0]); y1 = std::max<int32_t>(y1, (int32_t)vp[1]);
			x2 = std::min<int32_t>(x2, (int32_t)(vp[0] + vp[2])); y2 = std::min<int32_t>(y2, (int32_t)(vp[1] + vp[3]));
			if (x2 <= x1 || y2 <= y1) continue;
			glScissor(x1, y1, x2 - x1, y2 - y1);
			glClear(mask);
		}
	glDisable(GL_SCISSOR_TEST);
	sh::reset();
}

// is the game's mouse cursor on screen? (its menus: a 32x32 DXT5 quad, FVF XYZ|DIFFUSE|TEX1, blended, drawn at
// the end of the frame). The touch controls switch to cursor mode while it is.
std::atomic<bool> cursorShown{false};
bool cursorThisFrame = false;
// ---- a picture of the textures drawn on the screen itself during one frame (diagnostics of the HUD)
struct SheetTex { GLuint id; uint32_t w, h, fmt; };
static std::vector<SheetTex> sheet;
static int sheetNumber = 0;
static void textureSheet()
{
	constexpr int T = 384, COLS = 2, MAX = 6;   // a pair of tiles each: colour, alpha
	static GLuint prog = 0;
	if (!prog)
	{
		auto sh = [](GLenum type, const char* src) { GLuint s = glCreateShader(type); glShaderSource(s, 1, &src, nullptr); glCompileShader(s); return s; };
		prog = glCreateProgram();
		glAttachShader(prog, sh(GL_VERTEX_SHADER, "#version 300 es\nout vec2 u; void main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1); u = vec2(p.x * 2.0, p.y); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }"));
		glAttachShader(prog, sh(GL_FRAGMENT_SHADER, "#version 300 es\nprecision mediump float; uniform sampler2D t; in vec2 u; out vec4 o; void main() { vec4 c = texture(t, vec2(fract(u.x), u.y)); o = vec4(u.x < 1.0 ? c.rgb : c.aaa, 1.0); }"));
		glLinkProgram(prog);
	}
	int n = std::min((int)sheet.size(), MAX), w = T * 2 * COLS, h = T * ((n + COLS - 1) / COLS);
	if (!n) return;
	GLuint tex = 0, fb = 0, va = 0;
	glActiveTexture(GL_TEXTURE0);
	glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
	glGenFramebuffers(1, &fb); glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	glGenVertexArrays(1, &va); glBindVertexArray(va);
	glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glUseProgram(prog);
	glBindSampler(0, 0);
	for (int i = 0; i < n; i++)
	{
		glViewport(i % COLS * T * 2, i / COLS * T, T * 2, T);
		glBindTexture(GL_TEXTURE_2D, sheet[i].id);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		log("textures%d.png, %d: %ux%u f%u", sheetNumber, i + 1, sheet[i].w, sheet[i].h, sheet[i].fmt);
	}
	std::vector<uint8_t> px((size_t)w * h * 4), rgb((size_t)w * h * 3);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
	for (size_t i = 0; i < (size_t)w * h; i++) memcpy(&rgb[i * 3], &px[i * 4], 3);
	glctx::savePng(("textures" + std::to_string(sheetNumber) + ".png").c_str(), rgb.data(), w, h);
	glDeleteFramebuffers(1, &fb); glDeleteTextures(1, &tex); glDeleteVertexArrays(1, &va);
}

void draw(const DrawCall& d)
{
	if (d.prim == 4 && d.count == 2 && st.vs == 0x142 && rs(RS_ALPHABLENDENABLE))
		if (Obj* t = st.tex[0]) if (t->w == 32 && t->h == 32 && t->fmt == FMT_DXT5) cursorThisFrame = true;
	if (!ready || !d.count) return;
	int tw, th;
	bindTarget(tw, th);
	applyRenderState(tw, th);

	// vertex layout: FVF or the vertex shader's declaration
	Shader* vsh = nullptr;
	Layout L;
	if (st.vs & 1)
	{
		auto it = st.shaders.find(st.vs);
		if (it == st.shaders.end()) return;
		vsh = it->second;
		L = declLayout(vsh->decl);
		applyDeclConstants(vsh->decl);
	}
	else L = fvfLayout(st.vs);
	Shader* psh = nullptr;
	if (st.ps) { auto it = st.shaders.find(st.ps); if (it != st.shaders.end()) psh = it->second; }

	Prog* p = programFor(L, vsh, psh);
	if (!p->id) { drawErrors++; return; }
	sh::useProgram(p->id);
	setUniforms(p, L, tw, th);

	// textures
	for (int i = 0; i < 8; i++)
	{
		int k = texKindOf(i);
		if (!k) continue;
		GTex* g = texOf(st.tex[i]);
		if (!g) continue;
		sh::bindTex(i, g->target, g->id);
		sh::sampler(i, samplerFor(i, g));
		if (sheetNumber && i == 0 && g->target == GL_TEXTURE_2D && st.tex[0]->w >= 256 && (!st.renderTarget || st.renderTarget->isBackBuffer))
		{
			bool have = false;
			for (auto& t : sheet) have = have || t.id == g->id;
			if (!have) sheet.push_back({g->id, st.tex[0]->w, st.tex[0]->h, st.tex[0]->fmt});
		}
		static const char* const sn[8] = {"s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7"};   // loc() keys by address
		p->u1i(p->loc(sn[i]), i);
	}

	// vertices
	if (sh::vaoB != vao) { sh::vaoB = vao; glBindVertexArray(vao); }
	if (sh::defCol[0][0] != 1) { glVertexAttrib4f(5, 1, 1, 1, 1); glVertexAttrib4f(6, 0, 0, 0, 0); sh::defCol[0][0] = 1; }   // D3D defaults: white diffuse, black specular
	attrWanted = 0;
	uint32_t nv = primVertices(d.prim, d.count);
	bool up = d.upVerts != 0;
	uint32_t first = 0, vcount = 0;   // vertex range the draw reads
	if (d.indexed) { first = up ? 0 : st.baseVertex; vcount = d.minIndex + d.numVertices; }
	else { first = d.start; vcount = nv; }
	int drawFirst = d.indexed ? 0 : (int)d.start;
	// indexed draws from streaming data only: upload just the vertices the indices reach
	// (minIndex .. minIndex + numVertices) and shift the indices with a negative base vertex
	bool allStream = true;
	for (auto& e : L.elems)
	{
		if (up) break;
		Obj* vb = st.streams[e.stream].vb;
		if (vb && !((vb->usage & 0x200) || vb->pool == 2)) { allStream = false; break; }
	}
	bool trim = d.indexed && pDrawElementsBaseVertex && allStream && d.minIndex > 0;
	uint32_t upFirst = trim ? first + d.minIndex : first, upCount = trim ? d.numVertices : vcount;
	for (int s = 0; s < 16; s++)
	{
		bool any = false;
		for (auto& e : L.elems) if (e.stream == s) { any = true; break; }
		if (!any) continue;
		uint32_t stride = up ? d.upStride : st.streams[s].stride;
		if (up && s == 0)
		{
			size_t at = vring.put(gptr(d.upVerts + upFirst * stride), (size_t)upCount * stride, streamVbo[s]);
			upDyn += (uint64_t)upCount * stride;
			for (auto& e : L.elems) if (e.stream == s) attrib(e, (GLsizei)stride, at);
			if (!d.indexed) drawFirst = 0;
			continue;
		}
		Obj* vb = st.streams[s].vb;
		if (!vb || !stride) continue;
		bool dynamic = (vb->usage & 0x200) || vb->pool == 2;
		if (dynamic)
		{
			uint64_t bytes = (uint64_t)upCount * stride, off = (uint64_t)upFirst * stride;
			if (off >= vb->size) continue;
			bytes = std::min<uint64_t>(bytes, vb->size - off);
			size_t at = vring.put(gptr(vb->data + (uint32_t)off), (size_t)bytes, streamVbo[s]);
			upDyn += bytes;
			for (auto& e : L.elems) if (e.stream == s) attrib(e, (GLsizei)stride, at);
			if (!d.indexed) drawFirst = 0;
		}
		else
		{
			GBuf* g = (GBuf*)vb->backend;
			if (!g) { g = new GBuf; vb->backend = g; glGenBuffers(1, &g->id); }
			sh::bindArray(g->id);
			uint32_t sv = 0;
			const std::vector<uint8_t>* shadow = shadowOf(vb, &sv);
			if (shadow && g->version != sv)
			{
				glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)shadow->size(), shadow->data(), GL_STATIC_DRAW);
				g->version = sv;
				shadowUsed(vb);
				upStatic += vb->size; upStaticCount++;
			}
			uintptr_t base = d.indexed ? (uintptr_t)st.baseVertex * stride : 0;
			for (auto& e : L.elems) if (e.stream == s) attrib(e, (GLsizei)stride, base);
		}
	}
	if (attrWanted != sh::attrOn)
	{
		uint32_t was = sh::attrOn == 0xffffffffu ? 0xffffu : sh::attrOn;
		for (GLuint a = 0; a < 16; a++)
		{
			bool w = (attrWanted >> a) & 1, h = (was >> a) & 1;
			if (sh::attrOn == 0xffffffffu || w != h) { if (w) glEnableVertexAttribArray(a); else glDisableVertexAttribArray(a); }
		}
		sh::attrOn = attrWanted;
	}
	GLenum prim = glPrim(d.prim);
	if (!d.indexed) { glDrawArrays(prim, drawFirst, (GLsizei)nv); return; }
	// indices
	bool i32 = up ? d.upIdxFmt == FMT_INDEX32 : (st.indices && st.indices->fmt == FMT_INDEX32);
	uint32_t isz = i32 ? 4 : 2;
	GLenum itype = i32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
	auto drawIdx = [&](uintptr_t off) {
		if (trim) pDrawElementsBaseVertex(prim, (GLsizei)nv, itype, (const void*)off, -(GLint)d.minIndex);
		else glDrawElements(prim, (GLsizei)nv, itype, (const void*)off);
	};
	if (up)
	{
		size_t at = iring.put(gptr(d.upIdx), (size_t)nv * isz);
		upIdx += (uint64_t)nv * isz;
		drawIdx(at);
		return;
	}
	Obj* ib = st.indices;
	if (!ib) return;
	bool dynamic = (ib->usage & 0x200) || ib->pool == 2;
	if (dynamic)
	{
		uint64_t off = (uint64_t)d.start * isz, bytes = (uint64_t)nv * isz;
		if (off + bytes > ib->size) return;
		size_t at = iring.put(gptr(ib->data + (uint32_t)off), (size_t)bytes);
		upIdx += bytes;
		drawIdx(at);
	}
	else
	{
		GBuf* g = (GBuf*)ib->backend;
		if (!g) { g = new GBuf; ib->backend = g; glGenBuffers(1, &g->id); }
		sh::bindElem(g->id);
		uint32_t sv = 0;
		const std::vector<uint8_t>* shadow = shadowOf(ib, &sv);
		if (shadow && g->version != sv)
		{
			glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)shadow->size(), shadow->data(), GL_STATIC_DRAW);
			g->version = sv;
			shadowUsed(ib);
			upStatic += ib->size; upStaticCount++;
		}
		drawIdx((uintptr_t)d.start * isz);
	}
}

static double swapMs = 0;   // time in glctx::present (blit + eglSwapBuffers) since the last fps line
// how bright the picture is, a few frames late: a sudden jump (lightning, or something drawn wrong) is dumped, at most
// four times
static void flashWatch()
{
	constexpr int W = 32, H = 16, RING = 4;
	static GLuint tex = 0, fb = 0, pbo[RING] = {};
	static uint32_t n = 0;
	static float usual = -1;
	static int events = 0;
	static auto quiet = std::chrono::steady_clock::now();
	if (events >= 4 || !mainFbo) return;
	if (watchFlashes <= 0) { usual = -1; return; }   // only while the player plays: cuts and fades of scenes are none
	watchFlashes--;
	if (!tex)
	{
		quiet = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
		glGenFramebuffers(1, &fb); glBindFramebuffer(GL_FRAMEBUFFER, fb);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
		glGenBuffers(RING, pbo);
		for (GLuint b : pbo) { glBindBuffer(GL_PIXEL_PACK_BUFFER, b); glBufferData(GL_PIXEL_PACK_BUFFER, W * H * 4, nullptr, GL_STREAM_READ); }
	}
	glDisable(GL_SCISSOR_TEST);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, mainFbo);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb);
	glBlitFramebuffer(0, 0, mainW, mainH, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_LINEAR);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[n % RING]);
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
	n++;
	if (n >= RING)
	{
		glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[n % RING]);   // the oldest
		if (auto* p = (const uint8_t*)glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, W * H * 4, GL_MAP_READ_BIT))
		{
			float sum = 0;
			for (int i = 0; i < W * H; i++) sum += p[i * 4] * 0.3f + p[i * 4 + 1] * 0.59f + p[i * 4 + 2] * 0.11f;
			glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
			sum /= W * H;
			auto now = std::chrono::steady_clock::now();
			if (usual >= 0 && sum > usual * 1.2f + 4 && now > quiet)
			{
				events++;
				quiet = now + std::chrono::seconds(4);
				log("flash %d: brightness %.1f after %.1f", events, sum, usual);
				requestFrameDump();
				requestScreenshot(40 + events);
			}
			if (usual < 0) quiet = std::max(quiet, now + std::chrono::milliseconds(1500));
			usual = usual < 0 ? sum : usual + (sum - usual) * 0.05f;
		}
	}
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void present()
{
	cursorShown = cursorThisFrame && !gameplay;
	cursorThisFrame = false;
	if (!ready) return;
	{
		static uint32_t frames = 0;
		static auto t0 = std::chrono::steady_clock::now();
		frames++;
		auto now = std::chrono::steady_clock::now();
		double sec = std::chrono::duration<double>(now - t0).count();
		if (sec >= 10)
		{
			// what limits the frame rate: render thread CPU, time waiting in the swap (GPU), GPU load and clock, heat
			struct timespec ts;
			clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
			static double cpu0 = 0;
			double cpu = ts.tv_sec + ts.tv_nsec * 1e-9, cpuUsed = cpu - cpu0;
			cpu0 = cpu;
			auto readInt = [](const char* path) -> long { FILE* f = fopen(path, "r"); if (!f) return -1; long v = -1; if (fscanf(f, "%ld", &v) != 1) v = -1; fclose(f); return v; };
			long busy = readInt("/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage");
			long clk = readInt("/sys/class/kgsl/kgsl-3d0/gpuclk");
			log("gles: %.1f fps; per frame: streamed vertices %llu KiB, indices %llu KiB, static buffers re-uploaded %.1f (%llu KiB); "
				"render thread busy %.0f%%, in swap %.1f ms/frame; GPU busy %ld%% at %ld MHz; thermal status %d",
				frames / sec, (unsigned long long)(upDyn / frames / 1024), (unsigned long long)(upIdx / frames / 1024),
				(double)upStaticCount / frames, (unsigned long long)(upStatic / frames / 1024),
				100.0 * cpuUsed / sec, swapMs / frames, busy, clk > 0 ? clk / 1000000 : clk, glctx::thermalStatus());
			frames = 0; t0 = now; upDyn = upIdx = upStatic = upStaticCount = 0; swapMs = 0;
		}
	}
	static auto last = std::chrono::steady_clock::now();
	glBindFramebuffer(GL_READ_FRAMEBUFFER, mainFbo);
	auto sw0 = std::chrono::steady_clock::now();
	if (sheetNumber) { textureSheet(); sheet.clear(); sheetNumber = 0; }
	else if (int k = sheetRequest.exchange(0)) sheetNumber = k;   // the next frame is collected
	flashWatch();
	bool shown = glctx::present(mainColor, mainW, mainH);
	swapMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sw0).count();
	sh::reset();   // the blit used its own program, buffers and state
	GLenum e = glGetError();
	static int errs = 0;
	if (e != GL_NO_ERROR && errs++ < 20) log("gles: GL error 0x%x in the frame", e);
	if (!shown)
	{
		// no window (backgrounded, or the PC test): pace like a 60 Hz display
		auto next = last + std::chrono::microseconds(16667);
		auto now = std::chrono::steady_clock::now();
		if (next > now) std::this_thread::sleep_until(next);
	}
	last = std::chrono::steady_clock::now();
}

bool paced() { return ready; }

void destroy(Obj* o)
{
	if (!o->backend) return;
	sh::reset();
	if (o->kind == VB || o->kind == IB) { GBuf* g = (GBuf*)o->backend; glDeleteBuffers(1, &g->id); delete g; }
	else if (o->kind == Surface && (o->usage & 2)) { GDepth* g = (GDepth*)o->backend; glDeleteRenderbuffers(1, &g->rb); delete g; }
	else
	{
		GTex* g = (GTex*)o->backend;
		for (auto it = fbos.begin(); it != fbos.end();)
			if (std::get<0>(it->first) == g->id) { glDeleteFramebuffers(1, &it->second); it = fbos.erase(it); } else ++it;
		glDeleteTextures(1, &g->id);
		delete g;
	}
	o->backend = nullptr;
}
void destroyShader(Shader* s)
{
	progMemo.clear();   // it may point at the programs deleted here
	sh::reset();
	for (auto it = progs.begin(); it != progs.end();)
	{
		if (it->first.find(std::to_string((uintptr_t)s)) != std::string::npos) { if (it->second->id) glDeleteProgram(it->second->id); delete it->second; it = progs.erase(it); }
		else ++it;
	}
}
}
}

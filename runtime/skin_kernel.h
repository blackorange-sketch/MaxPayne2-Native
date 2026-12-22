// Character skinning: the inner loops of the game's software skinning (e2_d3d8_driver, "Skinning"), written natively.
// GCC/Clang vector types: NEON on arm64, SSE on x86 (tests/skin_test.cpp compares it with the original x86 code).
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>

namespace skin
{
typedef float V4 __attribute__((vector_size(16)));
struct Bone { V4 r[4]; };            // M_Matrix4x3: three axes and the translation, one per row (w = 0)

struct Mesh                          // host pointers to the mesh's separate streams
{
	const uint8_t* pos = nullptr;    // 3 floats
	const uint8_t* nrm = nullptr;    // 3 floats
	const uint8_t* weight[4] = {};   // a float per vertex and influence; its low byte is the bone index
	const uint8_t* influences = nullptr;   // int per vertex, may be null
};

inline float rf(const uint8_t* p) { float v; memcpy(&v, p, 4); return v; }
inline uint32_t ru(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
inline void st4(uint8_t* p, V4 v) { memcpy(p, &v, 16); }
inline void st3(uint8_t* p, V4 v) { memcpy(p, &v, 12); }

inline void normalize(V4& n)
{
	V4 q = n * n;
	float l = q[0] + q[1] + q[2];
	n = n * (l > 0 ? 1.0f / sqrtf(l) : 0.0f);
}

inline void transform(const V4* m, const uint8_t* pos, const uint8_t* nrm, V4& p, V4& n)
{
	p = m[0] * rf(pos) + m[1] * rf(pos + 4) + m[2] * rf(pos + 8) + m[3];
	if (nrm) n = m[0] * rf(nrm) + m[1] * rf(nrm + 4) + m[2] * rf(nrm + 8);
}

// the weighted sum of k bone matrices of vertex i
inline void blend(const Bone* bones, const Mesh& m, uint32_t i, int k, V4* o)
{
	uint32_t b = ru(m.weight[0] + i * 4);
	const Bone* s = &bones[b & 0xff];
	float w = rf(m.weight[0] + i * 4);
	for (int j = 0; j < 4; j++) o[j] = s->r[j] * w;
	for (int t = 1; t < k; t++)
	{
		s = &bones[ru(m.weight[t] + i * 4) & 0xff];
		w = rf(m.weight[t] + i * 4);
		for (int j = 0; j < 4; j++) o[j] = o[j] + s->r[j] * w;
	}
}

// position, normal, one 2D texture coordinate: 32 bytes a vertex
inline void skinSimple(const Bone* bones, const Mesh& m, const uint8_t* uv, uint32_t count, bool oneBone, uint8_t* out)
{
	V4 p, n, b[4];
	for (uint32_t i = 0; i < count; i++, out += 32)
	{
		const uint8_t *ps = m.pos + i * 12, *ns = m.nrm + i * 12;
		if (oneBone) transform(bones[ru(m.weight[0] + i * 4) & 0xff].r, ps, ns, p, n);   // low skin quality: the first bone, unweighted
		else
		{
			uint32_t k = ru(m.influences + i * 4);
			blend(bones, m, i, k >= 1 && k <= 3 ? (int)k : 4, b);
			transform(b, ps, ns, p, n);
			normalize(n);
		}
		st4(out, p);
		st4(out + 12, n);
		memcpy(out + 24, uv + i * 8, 8);
	}
}

struct Extra { const uint8_t* src; uint32_t size; };   // a stream copied as it is after position and normal

inline void skinGeneral(const Bone* bones, const Mesh& m, int influences, const Extra* ex, int nex, uint32_t count, uint32_t stride, uint8_t* out)
{
	V4 p, n = {0, 0, 0, 0}, b[4];
	for (uint32_t i = 0; i < count; i++, out += stride)
	{
		blend(bones, m, i, influences, b);
		transform(b, m.pos + i * 12, m.nrm ? m.nrm + i * 12 : nullptr, p, n);
		if (m.nrm) normalize(n);
		st3(out, p);
		st3(out + 12, n);
		uint8_t* o = out + 24;
		for (int e = 0; e < nex; e++) { memcpy(o, ex[e].src + (size_t)i * ex[e].size, ex[e].size); o += ex[e].size; }
	}
}
}

// The receiver search of dynamic character shadows (X_GameObjects+73E70) walks the triangles of the level geometry
// near a character, clips each against the planes of the shadow volume and keeps what is left. Most triangles are
// dropped; this finds the next one that may survive, so that the original code runs only for those.
#pragma once
#include <cstdint>
#include <cstring>

namespace shadow
{
struct Search
{
	const uint8_t *vertices, *indices;     // 3 floats a vertex; 3 uint16 a triangle
	const int32_t* list;                   // triangle numbers, or null: 0 .. count - 1
	const uint8_t* material;               // surface material number of each triangle
	float dir[3];
	const uint8_t* planes;                 // 28 bytes each, the normal at +4
	const uint8_t* offsets;                // a float per plane
	int planeCount;
};
inline void f3(const uint8_t* p, float* o) { memcpy(o, p, 12); }

// the first triangle from i on that is not certainly dropped; count - 1 if there is none.
// receives(material number): may the surface receive shadows
template <class R> inline uint32_t next(const Search& s, uint32_t i, uint32_t count, R&& receives)
{
	for (; i + 1 < count; i++)
	{
		uint32_t t = s.list ? (uint32_t)s.list[i] : i;
		if (!receives(s.material[t])) continue;
		uint16_t ix[3];
		memcpy(ix, s.indices + (size_t)t * 6, 6);
		float a[3], b[3], c[3];
		f3(s.vertices + ix[0] * 12, a); f3(s.vertices + ix[1] * 12, b); f3(s.vertices + ix[2] * 12, c);
		// wholly outside one plane?
		bool out = false;
		for (int k = 0; k < s.planeCount && !out; k++)
		{
			float n[3], d;
			f3(s.planes + k * 28 + 4, n);
			memcpy(&d, s.offsets + k * 4, 4);
			d += 1e-4f;   // leave the borderline cases to the original
			out = n[0] * a[0] + n[1] * a[1] + n[2] * a[2] > d && n[0] * b[0] + n[1] * b[1] + n[2] * b[2] > d
				&& n[0] * c[0] + n[1] * c[1] + n[2] * c[2] > d;
		}
		if (out) continue;
		// facing away from the light?
		double e[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, f[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
		double nx = e[1] * f[2] - e[2] * f[1], ny = e[2] * f[0] - e[0] * f[2], nz = e[0] * f[1] - e[1] * f[0];
		double dot = nx * s.dir[0] + ny * s.dir[1] + nz * s.dir[2];
		if (dot < 0 && dot * dot > 1e-12 * (nx * nx + ny * ny + nz * nz)) continue;
		return i;
	}
	return i < count ? i : count - 1;
}
}

// The driver's compiled material (P_DeviceMaterialInfo, e2_d3d8_driver+1990): a byte stream of render states and
// texture stage states. rs(state, value) and ts(stage, type, value) receive them in the original order.
#pragma once
#include <cstdint>
#include <cstring>

namespace material
{
inline uint32_t u16(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
inline uint32_t u32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

// fog: P_Material::getRuntimeFogEnable; withTransforms, plainCoords: the function's 2nd and 3rd arguments
template <class RS, class TS> inline void apply(const uint8_t* p, bool fog, bool withTransforms, bool plainCoords, RS&& rs, TS&& ts)
{
	uint32_t f = p[0], stages = p[3], coords = u16(p + 4);
	rs(29, f & 1);                       // SPECULARENABLE
	rs(28, (f & 2) && fog ? 1 : 0);      // FOGENABLE
	rs(27, f & 0x10 ? 1 : 0);            // ALPHABLENDENABLE
	rs(15, f & 0x20 ? 1 : 0);            // ALPHATESTENABLE
	rs(19, p[1] >> 4);                   // SRCBLEND
	rs(20, p[1] & 15);                   // DESTBLEND
	rs(171, p[2]);                       // BLENDOP
	rs(60, u32(p + 10));                 // TEXTUREFACTOR
	p += 14;
	bool textured = false;
	for (uint32_t s = 0; s < stages; s++)
	{
		uint32_t kind = s < 16 ? (coords >> (2 * s)) & 3 : 0;
		ts(s, 26, p[1]); ts(s, 2, p[2]); ts(s, 3, p[3]); ts(s, 1, p[4]);   // COLORARG0, 1, 2, COLOROP
		ts(s, 27, p[5]); ts(s, 5, p[6]); ts(s, 6, p[7]); ts(s, 4, p[8]);   // ALPHAARG0, 1, 2, ALPHAOP
		ts(s, 28, p[0]);                                                   // RESULTARG
		if (!kind)
		{
			p += 9;
			if (textured) ts(s, 11, s);
			continue;
		}
		textured = true;
		uint32_t t = u16(p + 9), index = p[13], transform = 0;
		ts(s, 16, t >> 12); ts(s, 17, (t >> 8) & 15); ts(s, 18, (t >> 4) & 15);          // MAG, MIN, MIPFILTER
		ts(s, 13, t & 15); ts(s, 14, t & 15); ts(s, 25, t & 15);                         // ADDRESSU, V, W
		if (withTransforms) { index |= (uint32_t)p[14] << 16; transform = u16(p + 11); }
		if (plainCoords) { index = s; transform = 0; }
		ts(s, 11, index); ts(s, 24, transform);
		if (kind & 2)
		{
			static const uint8_t bump[6] = {7, 8, 9, 10, 22, 23};
			for (int i = 0; i < 6; i++) ts(s, bump[i], u32(p + 16 + i * 4));
			p += 40;
		}
		else p += 15;
	}
	for (uint32_t s = stages; s < 8; s++) { ts(s, 11, s); ts(s, 1, 1); ts(s, 4, 1); }   // DISABLE
}
}

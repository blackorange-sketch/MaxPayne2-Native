// Shader model 1 -> GLSL ES 3.00 (d3d8_sm1.cpp)
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace sm1
{
struct Context
{
	int texKind[8] = {};          // per texture stage: 0 none, 1 2D, 2 cube, 3 3D (sampler types of a pixel shader)
	bool projected[8] = {};       // D3DTTFF_PROJECTED on the stage
	uint32_t bgraInputs = 0;      // vertex inputs that are D3DCOLOR (stored B, G, R, A)
	std::string fsCommon;         // fragment helpers: vec4 finish(vec4) applies fog and the alpha test
};
// GLSL source, or "" with err set
std::string translate(const std::vector<uint32_t>& code, bool vertex, const Context& cx, std::string& err);
}

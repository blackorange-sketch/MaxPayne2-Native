// Direct3D 8 shader model 1 (vs.1.0/1.1, ps.1.0-1.3) -> GLSL ES 3.00, for the GLES renderer (d3d8_gl.cpp).
//
// Vertex shaders: inputs v0..v15 are the vertex attributes at the same locations (d3d8_gl.cpp binds the
// declaration's registers there); constants c[96] with a0.x relative addressing; outputs oPos, oD0/1, oT0-7, oFog.
// Pixel shaders (1.0-1.3): t0-t3 texture registers, v0/v1 colours, c0-c7 (and def), result r0; instruction and
// source modifiers (_x2 _x4 _d2 _sat, -, _bias, _bx2, 1-x, .a/.b replicate), co-issue.
// Both sides use the shared varyings (v_c0, v_c1, v_t[8], v_fog, v_ez) the fixed-function generator uses too.
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "d3d8_sm1.h"
#include "rt.h"

namespace sm1
{
namespace
{
enum RegType { TEMP = 0, INPUT = 1, CONST = 2, ADDR = 3 /* ps: TEXTURE */, RASTOUT = 4, ATTROUT = 5, TEXCRDOUT = 6 };

struct Param
{
	uint32_t tok = 0;
	int type() const { return (int)(((tok >> 28) & 7) | ((tok >> 8) & 0x18)); }
	int num() const { return (int)(tok & 0x7ff); }
	uint32_t mask() const { return (tok >> 16) & 0xf; }
	uint32_t swz() const { return (tok >> 16) & 0xff; }
	uint32_t srcMod() const { return (tok >> 24) & 0xf; }
	bool sat() const { return (tok >> 20) & 1; }
	int shift() const { int s = (int)((tok >> 24) & 0xf); return s >= 8 ? s - 16 : s; }
	bool relative() const { return (tok >> 13) & 1; }
};

int argCount(uint32_t op, bool vertex, uint32_t ver)
{
	switch (op)
	{
	case 0: return 0;                                      // nop
	case 1: case 6: case 7: case 14: case 15: case 16: case 19: case 78: case 79: return 2;   // mov rcp rsq exp log lit frc expp logp
	case 2: case 3: case 5: case 8: case 9: case 10: case 11: case 12: case 13: case 17: return 3;
	case 20: case 21: case 22: case 23: case 24: return 3;  // mNxM
	case 4: case 18: case 80: return 4;                    // mad lrp cnd
	case 64: return ver >= 0x0104 ? 2 : 1;                 // texcoord (1.x) / texcrd dst, src (1.4)
	case 65: return 1;                                     // texkill
	case 66: return ver >= 0x0104 ? 2 : 1;                 // tex
	case 67: case 68: case 69: case 70: case 71: case 72: case 73: case 74: case 77: return 2;
	case 76: return 3;                                     // texm3x3spec dst, src, eye constant
	case 75: return 2;
	case 81: return 5;                                     // def
	case 88: return 4;                                     // cmp (ps 1.2+)
	case 89: return 3;                                     // bem (ps 1.4)
	}
	(void)vertex;
	return -1;
}

const char* comp = "xyzw";
std::string swizzle(uint32_t s)
{
	std::string r;
	for (int i = 0; i < 4; i++) r += comp[(s >> (2 * i)) & 3];
	return r;
}

struct Translator
{
	bool vertex;
	uint32_t ver = 0;
	const Context& cx;
	std::string body, err;
	std::set<int> inputs, temps, texRegs, defs;
	bool usesA0 = false;
	std::vector<std::pair<int, std::vector<float>>> defConsts;

	Translator(bool v, const Context& c) : vertex(v), cx(c) {}

	std::string reg(const Param& p, bool isDst)
	{
		int t = p.type(), n = p.num();
		if (vertex)
		{
			switch (t)
			{
			case TEMP: temps.insert(n); return "r" + std::to_string(n);
			case INPUT: inputs.insert(n); return "v" + std::to_string(n);
			case CONST:
				if (p.relative()) { usesA0 = true; return "c[clamp(a0 + " + std::to_string(n) + ", 0, 95)]"; }
				return "c[" + std::to_string(n) + "]";
			case ADDR: usesA0 = true; return "a0f";
			case RASTOUT: return n == 0 ? "oPos" : n == 1 ? "oFog" : "oPts";
			case ATTROUT: return n == 0 ? "oD0" : "oD1";
			case TEXCRDOUT: return "oT" + std::to_string(n & 7);
			}
		}
		else
		{
			switch (t)
			{
			case TEMP: temps.insert(n); return "r" + std::to_string(n);
			case INPUT: return n == 0 ? "vc0" : "vc1";
			case CONST: return defs.count(n) ? "d" + std::to_string(n) : "pc[" + std::to_string(n & 7) + "]";
			case ADDR: texRegs.insert(n); return "t" + std::to_string(n);
			}
		}
		(void)isDst;
		err = "register type " + std::to_string(t);
		return "r0";
	}

	// source with swizzle and modifier, as a vec4 expression
	std::string src(const Param& p)
	{
		std::string r = reg(p, false);
		if (r == "a0f") r = "vec4(a0f)";
		std::string s = swizzle(p.swz());
		std::string e = s == "xyzw" ? r : r + "." + s;
		switch (p.srcMod())
		{
		case 0: return e;
		case 1: return "(-" + e + ")";
		case 2: return "(" + e + " - 0.5)";              // bias
		case 3: return "(0.5 - " + e + ")";              // -bias
		case 4: return "(" + e + " * 2.0 - 1.0)";        // bx2
		case 5: return "(1.0 - " + e + " * 2.0)";        // -bx2
		case 6: return "(1.0 - " + e + ")";              // complement
		case 7: return "(" + e + " * 2.0)";              // x2
		case 8: return "(-" + e + " * 2.0)";
		case 9: return "(" + e + " / " + e + ".z)";       // dz
		case 10: return "(" + e + " / " + e + ".w)";      // dw
		}
		return e;
	}

	void assign(const Param& d, const std::string& valueVec4, bool coissue = false)
	{
		(void)coissue;
		std::string dst = reg(d, true);
		uint32_t m = d.mask();
		if (!m) m = 0xf;
		std::string v = valueVec4;
		int sh = d.shift();
		// the value is an expression ("r1 + c1"): without its own brackets _x2 scaled only the last term
		if (sh > 0) v = "((" + v + ") * " + std::to_string(1 << sh) + ".0)";
		else if (sh < 0) v = "((" + v + ") / " + std::to_string(1 << -sh) + ".0)";
		if (d.sat()) v = "clamp(" + v + ", 0.0, 1.0)";
		else if (!vertex) v = "clamp(" + v + ", -8.0, 8.0)";   // ps 1.x registers are fixed point
		if (dst == "a0f")
		{
			body += "  a0 = int(floor((" + v + ").x + 0.5)); a0f = float(a0);\n";   // mov a0.x (vs 1.1 rounds)
			return;
		}
		std::string mk;
		for (int i = 0; i < 4; i++) if (m & (1u << i)) mk += comp[i];
		if (mk == "xyzw") body += "  " + dst + " = " + v + ";\n";
		else body += "  " + dst + "." + mk + " = (" + v + ")." + mk + ";\n";
	}

	bool run(const std::vector<uint32_t>& code)
	{
		if (code.empty()) { err = "empty"; return false; }
		ver = code[0] & 0xffff;
		size_t i = 1;
		while (i < code.size())
		{
			uint32_t tok = code[i];
			uint32_t op = tok & 0xffff;
			if (op == 0xffff) break;
			if (op == 0xfffe) { i += 1 + ((tok >> 16) & 0x7fff); continue; }   // comment
			if (op == 0xfffd) { i++; continue; }                               // phase (ps 1.4)
			bool coissue = (tok >> 30) & 1;
			int n = argCount(op, vertex, ver);
			if (n < 0) { char b[64]; snprintf(b, sizeof b, "opcode %u", op); err = b; return false; }
			if (i + n >= code.size()) { err = "truncated"; return false; }
			std::vector<Param> a(n);
			for (int k = 0; k < n; k++) a[k].tok = code[i + 1 + k];
			i += 1 + n;
			emit(op, a, code, i - n, coissue);
			if (!err.empty()) return false;
		}
		return true;
	}

	void emit(uint32_t op, std::vector<Param>& a, const std::vector<uint32_t>& code, size_t argPos, bool coissue)
	{
		auto S = [&](int k) { return src(a[k]); };
		switch (op)
		{
		case 0: return;
		case 1: assign(a[0], S(1), coissue); return;
		case 2: assign(a[0], S(1) + " + " + S(2), coissue); return;
		case 3: assign(a[0], S(1) + " - " + S(2), coissue); return;
		case 4: assign(a[0], S(1) + " * " + S(2) + " + " + S(3), coissue); return;
		case 5: assign(a[0], S(1) + " * " + S(2), coissue); return;
		case 6: assign(a[0], "vec4(rcp1((" + S(1) + ").w))"); return;
		case 7: assign(a[0], "vec4(inversesqrt(abs((" + S(1) + ").w)))"); return;
		case 8: assign(a[0], "vec4(dot((" + S(1) + ").xyz, (" + S(2) + ").xyz))", coissue); return;
		case 9: assign(a[0], "vec4(dot(" + S(1) + ", " + S(2) + "))", coissue); return;
		case 10: assign(a[0], "min(" + S(1) + ", " + S(2) + ")"); return;
		case 11: assign(a[0], "max(" + S(1) + ", " + S(2) + ")"); return;
		case 12: assign(a[0], "vec4(lessThan(" + S(1) + ", " + S(2) + "))"); return;
		case 13: assign(a[0], "vec4(greaterThanEqual(" + S(1) + ", " + S(2) + "))"); return;
		case 14: case 78: assign(a[0], "vec4(exp2((" + S(1) + ").w))"); return;
		case 15: case 79: assign(a[0], "vec4(log2(max(abs((" + S(1) + ").w), 1e-30)))"); return;
		case 16: assign(a[0], "lit1(" + S(1) + ")"); return;
		case 17: assign(a[0], "vec4(1.0, (" + S(1) + ").y * (" + S(2) + ").y, (" + S(1) + ").z, (" + S(2) + ").w)"); return;
		case 18: assign(a[0], "mix(" + S(3) + ", " + S(2) + ", " + S(1) + ")", coissue); return;
		case 19: assign(a[0], "fract(" + S(1) + ")"); return;
		case 20: case 21: case 22: case 23: case 24:
		{
			// mNxM dst, src, c[n]: rows are consecutive constants
			int rows = op == 20 ? 4 : op == 21 ? 3 : op == 22 ? 4 : op == 23 ? 3 : 2;
			bool four = op == 20 || op == 21;
			std::string v = S(1), out = "vec4(";
			for (int r = 0; r < 4; r++)
			{
				if (r) out += ", ";
				if (r >= rows) { out += "0.0"; continue; }
				Param row = a[2];
				row.tok = (row.tok & ~0x7ffu) | (uint32_t)(row.num() + r);
				std::string rr = src(row);
				out += four ? "dot(" + v + ", " + rr + ")" : "dot((" + v + ").xyz, (" + rr + ").xyz)";
			}
			assign(a[0], out + ")");
			return;
		}
		case 64:
			if (ver >= 0x0104)                             // texcrd rN, tM: the coordinates themselves
			{
				assign(a[0], coord14(a[1]));
				return;
			}
		{                                                  // texcoord tN
			int n = a[0].num();
			texRegs.insert(n);
			body += "  t" + std::to_string(n) + " = vec4(clamp(v_t[" + std::to_string(n) + "].xyz, 0.0, 1.0), 1.0);\n";
			return;
		}
		case 65:                                           // texkill tN (1.4: rN or the coordinates tN)
			if (ver >= 0x0104 && a[0].type() == ADDR) { body += "  if (any(lessThan(v_t[" + std::to_string(a[0].num()) + "].xyz, vec3(0.0)))) discard;\n"; return; }
			body += "  if (any(lessThan(" + reg(a[0], false) + ".xyz, vec3(0.0)))) discard;\n";
			return;
		case 66:
			if (ver >= 0x0104)                             // texld rN, tM / rM: sampler N at the given coordinates
			{
				int n = a[0].num();
				std::string c = a[1].type() == ADDR ? coord14(a[1]) : src(a[1]);
				assign(a[0], sample(n, c));
				return;
			}
		{                                                  // tex tN
			int n = a[0].num();
			texRegs.insert(n);
			body += "  t" + std::to_string(n) + " = " + sample(n, "v_t[" + std::to_string(n) + "]") + ";\n";
			return;
		}
		case 67: case 68:                                  // texbem / texbeml tN, tM: bump the coordinates by tM.xy
		{
			int n = a[0].num(), m = a[1].num();
			texRegs.insert(n);
			std::string tn = std::to_string(n), tm = std::to_string(m);
			body += "  { vec2 bc = v_t[" + tn + "].xy + vec2(dot(bem" + tn + ".xy, t" + tm + ".xy), dot(bem" + tn + ".zw, t" + tm + ".xy));\n";
			body += "    t" + tn + " = " + sample(n, "vec4(bc, 0.0, 1.0)") + ";";
			if (op == 68) body += " t" + tn + ".rgb *= t" + tm + ".z * beml" + tn + ".x + beml" + tn + ".y;";
			body += " }\n";
			return;
		}
		case 71: case 73:                                  // texm3x2pad / texm3x3pad: a dot product kept for the next instruction
		{
			int n = a[0].num(), m = a[1].num();
			texRegs.insert(n);
			body += "  t" + std::to_string(n) + " = vec4(dot(v_t[" + std::to_string(n) + "].xyz, t" + std::to_string(m) + ".xyz));\n";
			return;
		}
		case 72:                                           // texm3x2tex
		{
			int n = a[0].num(), m = a[1].num();
			texRegs.insert(n);
			std::string tn = std::to_string(n);
			body += "  t" + tn + " = " + sample(n, "vec4(t" + std::to_string(n - 1) + ".x, dot(v_t[" + tn + "].xyz, t" + std::to_string(m) + ".xyz), 0.0, 1.0)") + ";\n";
			return;
		}
		case 74: case 76: case 77:                         // texm3x3tex / spec / vspec
		{
			int n = a[0].num(), m = a[1].num();
			texRegs.insert(n);
			std::string tn = std::to_string(n), tm = std::to_string(m);
			std::string nrm = "vec3(t" + std::to_string(n - 2) + ".x, t" + std::to_string(n - 1) + ".x, dot(v_t[" + tn + "].xyz, t" + tm + ".xyz))";
			if (op == 74) body += "  t" + tn + " = " + sample(n, "vec4(" + nrm + ", 1.0)") + ";\n";
			else
			{
				std::string eye = op == 76 ? "(" + src(a[2]) + ").xyz" : "vec3(v_t[" + std::to_string(n - 2) + "].w, v_t[" + std::to_string(n - 1) + "].w, v_t[" + tn + "].w)";
				body += "  { vec3 N = " + nrm + "; vec3 E = " + eye + "; vec3 R = 2.0 * dot(N, E) / dot(N, N) * N - E;\n";
				body += "    t" + tn + " = " + sample(n, "vec4(R, 1.0)") + "; }\n";
			}
			return;
		}
		case 69: case 70:                                  // texreg2ar / texreg2gb
		{
			int n = a[0].num(), m = a[1].num();
			texRegs.insert(n);
			std::string tm = "t" + std::to_string(m);
			std::string uv = op == 69 ? "vec4(" + tm + ".w, " + tm + ".x, 0.0, 1.0)" : "vec4(" + tm + ".y, " + tm + ".z, 0.0, 1.0)";
			body += "  t" + std::to_string(n) + " = " + sample(n, uv) + ";\n";
			return;
		}
		case 75:                                           // texm3x3diff (unused in practice)
			err = "texm3x3diff";
			return;
		case 80:                                           // cnd dst, r0.a, a, b: a if r0.a > 0.5
			if (ver >= 0x0104) assign(a[0], "mix(" + S(3) + ", " + S(2) + ", vec4(greaterThan(" + S(1) + ", vec4(0.5))))", coissue);   // per component
			else assign(a[0], "mix(" + S(3) + ", " + S(2) + ", vec4(greaterThan((" + S(1) + ").wwww, vec4(0.5))))", coissue);
			return;
		case 89:                                           // bem rN.xy, src0, src1 (ps 1.4): src0 + bump matrix N * src1
		{
			std::string b = "bem" + std::to_string(a[0].num() & 3), s0 = S(1), s1 = S(2);
			assign(a[0], "vec4((" + s0 + ").x + dot(" + b + ".xy, (" + s1 + ").xy), (" + s0 + ").y + dot(" + b + ".zw, (" + s1 + ").xy), 0.0, 0.0)");
			return;
		}
		case 88:                                           // cmp dst, c, a, b: a if c >= 0
			assign(a[0], "mix(" + S(3) + ", " + S(2) + ", vec4(greaterThanEqual(" + S(1) + ", vec4(0.0))))", coissue);
			return;
		case 81:                                           // def cN, x, y, z, w
		{
			int n = a[0].num();
			float f[4];
			memcpy(f, &code[argPos + 1], 16);
			defs.insert(n);
			char b[200];
			snprintf(b, sizeof b, "const vec4 d%d = vec4(%.9g, %.9g, %.9g, %.9g);\n", n, f[0], f[1], f[2], f[3]);
			defConsts.push_back({n, {f[0], f[1], f[2], f[3]}});
			header += b;
			return;
		}
		}
		char b[64];
		snprintf(b, sizeof b, "unsupported opcode %u", op);
		err = b;
	}

	std::string header;   // def constants

	// ps 1.4: a texture coordinate register as a source of texld/texcrd (only _dz / _dw modifiers, .xyz / .xyw)
	std::string coord14(const Param& p)
	{
		std::string v = "v_t[" + std::to_string(p.num() & 7) + "]";
		int sw = (p.tok >> 16) & 0xff;
		if (sw == 0xf4) v = "(" + v + ").xyww";          // .xyw: projective coordinates in w
		int m = (p.tok >> 24) & 0xf;
		if (m == 9) v = "vec4((" + v + ").xy / (" + v + ").z, 1.0, 1.0)";
		else if (m == 10) v = "vec4((" + v + ").xy / (" + v + ").w, 1.0, 1.0)";
		return v;
	}

	std::string sample(int n, const std::string& coord)
	{
		int kind = n < 8 ? cx.texKind[n] : 0;   // 0 none, 1 2D, 2 cube, 3 3D
		bool proj = n < 8 && cx.projected[n];
		std::string s = "s" + std::to_string(n);
		if (kind == 2) return "texture(" + s + ", (" + coord + ").xyz)";
		if (kind == 3) return "texture(" + s + ", (" + coord + ").xyz)";
		if (kind == 1) return proj ? "textureProj(" + s + ", (" + coord + ").xyw)" : "texture(" + s + ", (" + coord + ").xy)";
		return "vec4(1.0)";
	}
};
}

std::string translate(const std::vector<uint32_t>& code, bool vertex, const Context& cx, std::string& err)
{
	Translator t(vertex, cx);
	if (!t.run(code)) { err = t.err; return ""; }
	std::string g = "#version 300 es\nprecision highp float;\nprecision highp int;\n";
	if (vertex)
	{
		for (int n : t.inputs) g += "layout(location = " + std::to_string(n) + ") in vec4 in" + std::to_string(n) + ";\n";
		g += "uniform vec4 c[96];\nuniform vec4 u_pix;   // xy: half-pixel offset in clip units\n";
		g += "out vec4 v_c0;\nout vec4 v_c1;\nout vec4 v_t[8];\nout float v_fog;\nout float v_ez;\n";
		g += "float rcp1(float x) { return x == 0.0 ? 3.0e38 : 1.0 / x; }\n";
		g += "vec4 lit1(vec4 s) { float d = max(s.x, 0.0); float sp = s.x > 0.0 ? pow(max(s.y, 0.0), clamp(s.w, -128.0, 128.0)) : 0.0; return vec4(1.0, d, sp, 1.0); }\n";
		g += t.header;
		g += "void main() {\n";
		for (int n : t.inputs)
		{
			std::string v = "in" + std::to_string(n);
			if (cx.bgraInputs & (1u << n)) v += ".zyxw";
			g += "  vec4 v" + std::to_string(n) + " = " + v + ";\n";
		}
		for (int n : t.temps) g += "  vec4 r" + std::to_string(n) + " = vec4(0.0);\n";
		g += "  int a0 = 0; float a0f = 0.0;\n";
		g += "  vec4 oPos = vec4(0.0, 0.0, 0.0, 1.0), oD0 = vec4(0.0), oD1 = vec4(0.0), oFog = vec4(1.0), oPts = vec4(1.0);\n";
		for (int i = 0; i < 8; i++) g += "  vec4 oT" + std::to_string(i) + " = vec4(0.0, 0.0, 0.0, 1.0);\n";
		g += t.body;
		g += "  v_c0 = clamp(oD0, 0.0, 1.0); v_c1 = clamp(oD1, 0.0, 1.0);\n";
		for (int i = 0; i < 8; i++) g += "  v_t[" + std::to_string(i) + "] = oT" + std::to_string(i) + ";\n";
		g += "  v_fog = clamp(oFog.x, 0.0, 1.0); v_ez = oPos.w;\n";
		// D3D clip space -> GL: depth 0..1 -> -w..w, picture upside down (row 0 = D3D's top), pixel centres
		g += "  gl_Position = vec4(oPos.x + u_pix.x * oPos.w, -oPos.y + u_pix.y * oPos.w, oPos.z * 2.0 - oPos.w, oPos.w);\n";
		g += "}\n";
	}
	else
	{
		g += "in vec4 v_c0;\nin vec4 v_c1;\nin vec4 v_t[8];\nin float v_fog;\nin float v_ez;\n";
		g += "uniform vec4 pc[8];\nuniform vec4 bem0, bem1, bem2, bem3, beml0, beml1, beml2, beml3;\n";
		for (int n = 0; n < (t.ver >= 0x0104 ? 6 : 4); n++)
		{
			int k = cx.texKind[n];
			if (k == 1) g += "uniform sampler2D s" + std::to_string(n) + ";\n";
			else if (k == 2) g += "uniform samplerCube s" + std::to_string(n) + ";\n";
			else if (k == 3) g += "uniform highp sampler3D s" + std::to_string(n) + ";\n";
		}
		g += cx.fsCommon;   // fog / alpha test uniforms and helpers (d3d8_gl.cpp)
		g += t.header;
		g += "out vec4 o_color;\nvoid main() {\n";
		g += "  vec4 vc0 = v_c0, vc1 = v_c1;\n";
		g += "  vec4 r0 = vec4(0.0), r1 = vec4(0.0);\n";
		for (int n : t.temps) if (n > 1) g += "  vec4 r" + std::to_string(n) + " = vec4(0.0);\n";
		for (int n = 0; n < 4; n++) g += "  vec4 t" + std::to_string(n) + " = vec4(0.0);\n";
		g += t.body;
		g += "  o_color = finish(r0);\n}\n";
	}
	return g;
}
}

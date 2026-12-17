// Lifts every function of all modules of the layout (rebased by prelink.py, function lists from analyze) and
// reports coverage. With --emit-dir writes the C sources: one table for the whole address space, since calls between
// modules go through IAT slots that the runtime fills with the callee's guest address.
//
// usage: lift_pe <functions.txt> [--emit-dir <dir> <files>] [--hooks <hooks.txt>] <module.pe>...
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <strings.h>

#include "lift.h"

struct PE
{
	struct S { uint32_t va, size, raw, flags; };
	std::vector<uint8_t> f;
	std::vector<S> s;
	uint32_t base = 0, size = 0;
	std::string name;
	const S* find(uint32_t va) const
	{
		for (auto& x : s) if (va >= base + x.va && va < base + x.va + x.size) return &x;
		return nullptr;
	}
	template <class T> T rd(size_t o) const { T v; memcpy(&v, &f[o], sizeof v); return v; }
	bool load(const char* p)
	{
		FILE* fp = fopen(p, "rb");
		if (!fp) return false;
		fseek(fp, 0, SEEK_END); f.resize(ftell(fp)); fseek(fp, 0, SEEK_SET);
		if (fread(f.data(), 1, f.size(), fp) != f.size()) return false;
		fclose(fp);
		const char* sl = strrchr(p, '/');
		name = sl ? sl + 1 : p;
		uint32_t pe = rd<uint32_t>(0x3c);
		uint16_t n = rd<uint16_t>(pe + 6), os = rd<uint16_t>(pe + 20);
		base = rd<uint32_t>(pe + 24 + 28);
		size = rd<uint32_t>(pe + 24 + 56);
		for (int i = 0; i < n; i++)
		{
			size_t o = pe + 24 + os + i * 40;
			uint32_t vs = rd<uint32_t>(o + 8), rs = rd<uint32_t>(o + 16);
			s.push_back({rd<uint32_t>(o + 12), std::min(std::max(vs, rs), rs), rd<uint32_t>(o + 20), rd<uint32_t>(o + 36)});
		}
		return true;
	}
};

// All modules as one address space for the lifter.
struct Space : lift::Reader
{
	std::vector<std::unique_ptr<PE>> mods;
	const PE* of(uint32_t va) const
	{
		for (auto& m : mods) if (va >= m->base && va < m->base + m->size) return m.get();
		return nullptr;
	}
	bool read(uint32_t va, uint8_t* o, size_t n) override
	{
		auto m = of(va);
		if (!m) return false;
		auto x = m->find(va);
		if (!x || va + n > m->base + x->va + x->size) return false;
		memcpy(o, &m->f[x->raw + (va - m->base - x->va)], n);
		return true;
	}
	bool isCode(uint32_t va) override
	{
		auto m = of(va);
		if (!m) return false;
		auto x = m->find(va);
		return x && (x->flags & 0x20000000);
	}
	// VA of the IAT slot for an import by name in a module, 0 when absent
	uint32_t findImport(PE& pe, const char* name)
	{
		uint32_t pehdr = pe.rd<uint32_t>(0x3c);
		uint32_t impRva = pe.rd<uint32_t>(pehdr + 24 + 96 + 8);
		if (!impRva) return 0;
		auto rd32 = [&](uint32_t va) { uint32_t v = 0; read(va, (uint8_t*)&v, 4); return v; };
		for (uint32_t d = pe.base + impRva;; d += 20)
		{
			uint32_t oft = rd32(d), nameRva = rd32(d + 12), ft = rd32(d + 16);
			if (!nameRva && !ft) break;
			uint32_t t = oft ? oft : ft;
			for (uint32_t k = 0;; k++)
			{
				uint32_t e = rd32(pe.base + t + 4 * k);
				if (!e) break;
				if (e & 0x80000000u) continue;
				char nm[64] = {};
				read(pe.base + e + 2, (uint8_t*)nm, 63);
				if (!strcmp(nm, name)) return pe.base + ft + 4 * k;
			}
		}
		return 0;
	}
	// VA of an export by name, 0 when absent (or forwarded)
	uint32_t exportByName(PE& tm, const std::string& want)
	{
		auto rd32 = [&](uint32_t va) { uint32_t v = 0; read(va, (uint8_t*)&v, 4); return v; };
		auto str = [&](uint32_t va) { char nm[256] = {}; read(va, (uint8_t*)nm, 255); return std::string(nm); };
		uint32_t th = tm.rd<uint32_t>(0x3c);
		uint32_t expRva = tm.rd<uint32_t>(th + 24 + 96), expSize = tm.rd<uint32_t>(th + 24 + 100);
		if (!expRva) return 0;
		uint32_t ed = tm.base + expRva;
		uint32_t nFn = rd32(ed + 20), nNames = rd32(ed + 24);
		uint32_t aFn = tm.base + rd32(ed + 28), aNames = tm.base + rd32(ed + 32), aOrd = tm.base + rd32(ed + 36);
		for (uint32_t k = 0; k < nNames; k++)
			if (str(tm.base + rd32(aNames + 4 * k)) == want)
			{
				uint16_t oi = 0; read(aOrd + 2 * k, (uint8_t*)&oi, 2);
				if (oi >= nFn) return 0;
				uint32_t r = rd32(aFn + 4 * oi);
				return r && !(r >= expRva && r < expRva + expSize) ? tm.base + r : 0;
			}
		return 0;
	}
	// every VA in the module's code where the byte pattern ("8B 4E ? 0F", ? = any byte) matches
	std::vector<uint32_t> findPattern(PE& m, const std::string& pat)
	{
		std::vector<int> want;
		for (size_t i = 0; i < pat.size();)
		{
			if (pat[i] == ' ') { i++; continue; }
			if (pat[i] == '?') { want.push_back(-1); while (i < pat.size() && pat[i] == '?') i++; continue; }
			want.push_back((int)strtoul(pat.substr(i, 2).c_str(), nullptr, 16)); i += 2;
		}
		std::vector<uint32_t> out;
		for (auto& x : m.s)
		{
			if (!(x.flags & 0x20000000) || want.empty()) continue;
			const uint8_t* b = &m.f[x.raw];
			for (uint32_t o = 0; o + want.size() <= x.size; o++)
			{
				size_t k = 0;
				while (k < want.size() && (want[k] < 0 || b[o + k] == want[k])) k++;
				if (k == want.size()) out.push_back(m.base + x.va + o);
			}
		}
		return out;
	}

	// Every IAT slot whose import is exported by another module of the layout: slot -> the export's VA (the loader
	// stores exactly that value, unless the runtime overrides the import; the lifted code checks before using it).
	std::map<uint32_t, uint32_t> resolveImports()
	{
		std::map<uint32_t, uint32_t> out;
		auto rd32 = [&](uint32_t va) { uint32_t v = 0; read(va, (uint8_t*)&v, 4); return v; };
		auto str = [&](uint32_t va) { char nm[256] = {}; read(va, (uint8_t*)nm, 255); return std::string(nm); };
		auto lower = [](std::string x) { for (auto& ch : x) ch = (char)tolower((unsigned char)ch); return x; };
		for (auto& mp : mods)
		{
			PE& pe = *mp;
			uint32_t pehdr = pe.rd<uint32_t>(0x3c);
			uint32_t impRva = pe.rd<uint32_t>(pehdr + 24 + 96 + 8);
			if (!impRva) continue;
			for (uint32_t d = pe.base + impRva;; d += 20)
			{
				uint32_t oft = rd32(d), nameRva = rd32(d + 12), ft = rd32(d + 16);
				if (!nameRva && !ft) break;
				std::string dll = lower(str(pe.base + nameRva));
				PE* tm = nullptr;
				for (auto& o : mods) if (lower(o->name) == dll) tm = o.get();
				if (!tm || tm == &pe) continue;
				uint32_t th = tm->rd<uint32_t>(0x3c);
				uint32_t expRva = tm->rd<uint32_t>(th + 24 + 96), expSize = tm->rd<uint32_t>(th + 24 + 100);
				if (!expRva) continue;
				uint32_t ed = tm->base + expRva;
				uint32_t ordBase = rd32(ed + 16), nFn = rd32(ed + 20), nNames = rd32(ed + 24);
				uint32_t aFn = tm->base + rd32(ed + 28), aNames = tm->base + rd32(ed + 32), aOrd = tm->base + rd32(ed + 36);
				auto byIndex = [&](uint32_t i) -> uint32_t {
					if (i >= nFn) return 0;
					uint32_t r = rd32(aFn + 4 * i);
					if (r >= expRva && r < expRva + expSize) return 0;   // forwarder
					return r ? tm->base + r : 0;
				};
				std::map<std::string, uint32_t> names;
				for (uint32_t k = 0; k < nNames; k++)
				{
					uint16_t oi = 0; read(aOrd + 2 * k, (uint8_t*)&oi, 2);
					names[str(tm->base + rd32(aNames + 4 * k))] = byIndex(oi);
				}
				uint32_t t = oft ? oft : ft;
				for (uint32_t k = 0;; k++)
				{
					uint32_t e = rd32(pe.base + t + 4 * k);
					if (!e) break;
					uint32_t v = (e & 0x80000000u) ? byIndex((e & 0xffff) - ordBase) : 0;
					if (!(e & 0x80000000u)) { auto it = names.find(str(pe.base + e + 2)); if (it != names.end()) v = it->second; }
					if (v) out[pe.base + ft + 4 * k] = v;
				}
			}
		}
		return out;
	}
};

int main(int argc, char** argv)
{
	if (argc < 3) { fprintf(stderr, "usage: lift_pe <functions.txt> [--emit-dir <dir> <files>] [--hooks <hooks.txt>] <module.pe>...\n"); return 1; }
	int a = 2;
	const char* dir = nullptr;
	int nfiles = 0;
	if (a + 2 < argc && !strcmp(argv[a], "--emit-dir")) { dir = argv[a + 1]; nfiles = atoi(argv[a + 2]); a += 3; }
	const char* hooksFile = nullptr;
	if (a + 1 < argc && !strcmp(argv[a], "--hooks")) { hooksFile = argv[a + 1]; a += 2; }
	Space sp;
	for (; a < argc; a++)
	{
		auto m = std::make_unique<PE>();
		if (!m->load(argv[a])) { fprintf(stderr, "cannot read %s\n", argv[a]); return 1; }
		for (auto& o : sp.mods)
			if (m->base < o->base + o->size && o->base < m->base + m->size) { fprintf(stderr, "%s overlaps %s: run prelink.py first\n", m->name.c_str(), o->name.c_str()); return 1; }
		sp.mods.push_back(std::move(m));
	}
	std::set<uint32_t> funcs;
	FILE* fl = fopen(argv[1], "r");
	if (!fl) { perror(argv[1]); return 1; }
	unsigned v;
	while (fscanf(fl, "%x", &v) == 1) funcs.insert(v);
	fclose(fl);

	lift::init();
	lift::Options opt;
	opt.funcEntries = &funcs;
	// setjmp: the game modules import _setjmp3 from msvcr71; one landing-pad rule needs one slot, so the lifter is
	// told the slot of the module that uses it most (the others are handled once the runtime shows they matter)
	for (auto& m : sp.mods)
		if (uint32_t s = sp.findImport(*m, "_setjmp3")) { opt.setjmpSlot = s; fprintf(stderr, "_setjmp3 slot %08x in %s\n", s, m->name.c_str()); break; }
	if (opt.setjmpSlot)
		for (uint32_t e : funcs)
		{
			uint8_t b[6];
			if (sp.read(e, b, 6) && b[0] == 0xff && b[1] == 0x25 && memcmp(b + 2, &opt.setjmpSlot, 4) == 0) opt.setjmpThunks.insert(e);
		}
	// runtime hooks (tools/hooks.txt): "<id> <wrap|mid|addr> <module> <export name | "pattern" | 0xVA> [+offset]"
	std::map<uint32_t, int> wraps, mids;
	std::vector<std::pair<int, uint32_t>> hookAddrs;
	if (hooksFile)
	{
		FILE* hf = fopen(hooksFile, "r");
		if (!hf) { perror(hooksFile); return 1; }
		char line[1024];
		int bad = 0;
		while (fgets(line, sizeof line, hf))
		{
			std::string l = line;
			while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
			size_t p = l.find_first_not_of(" \t");
			if (p == std::string::npos || l[p] == '#') continue;
			std::vector<std::string> tok;
			while (p < l.size())
			{
				if (l[p] == ' ' || l[p] == '\t') { p++; continue; }
				if (l[p] == '"') { size_t q = l.find('"', p + 1); tok.push_back(l.substr(p, q - p + 1)); p = q + 1; continue; }
				if (l[p] == '#') break;
				size_t q = l.find_first_of(" \t", p);
				if (q == std::string::npos) q = l.size();
				tok.push_back(l.substr(p, q - p)); p = q;
			}
			if (tok.size() < 4) { fprintf(stderr, "hooks: bad line: %s\n", l.c_str()); bad++; continue; }
			int id = atoi(tok[0].c_str());
			const std::string& kind = tok[1];
			PE* m = nullptr;
			for (auto& o : sp.mods) if (!strcasecmp(o->name.c_str(), tok[2].c_str())) m = o.get();
			if (!m) { fprintf(stderr, "hooks %d: no module %s\n", id, tok[2].c_str()); bad++; continue; }
			uint32_t va = 0;
			const std::string& loc = tok[3];
			if (loc[0] == '"')
			{
				auto v = sp.findPattern(*m, loc.substr(1, loc.size() - 2));
				if (v.size() != 1) { fprintf(stderr, "hooks %d: pattern matches %zu times in %s\n", id, v.size(), m->name.c_str()); bad++; continue; }
				va = v[0];
			}
			else if (loc.compare(0, 2, "0x") == 0) va = (uint32_t)strtoul(loc.c_str(), nullptr, 16);
			else va = sp.exportByName(*m, loc);
			if (!va) { fprintf(stderr, "hooks %d: %s not found in %s\n", id, loc.c_str(), m->name.c_str()); bad++; continue; }
			if (tok.size() > 4) va += (uint32_t)strtol(tok[4].c_str(), nullptr, 0);
			if (kind == "wrap")
			{
				if (!funcs.count(va)) { fprintf(stderr, "hooks %d: %08x is no function entry\n", id, va); bad++; continue; }
				wraps[va] = id;
			}
			else if (kind == "mid") mids[va] = id;
			else if (kind != "addr") { fprintf(stderr, "hooks %d: kind %s?\n", id, kind.c_str()); bad++; continue; }
			hookAddrs.push_back({id, va});
		}
		fclose(hf);
		fprintf(stderr, "hooks: %zu wraps, %zu mids, %zu resolved, %d failed\n", wraps.size(), mids.size(), hookAddrs.size(), bad);
		opt.wraps = &wraps;
		opt.mids = &mids;
	}
	std::map<uint32_t, uint32_t> iat;
	if (!getenv("MP2_NO_DIRECT_IMPORTS"))
	{
		for (auto& [slot, va] : sp.resolveImports()) if (funcs.count(va)) iat[slot] = va;
		opt.importTargets = &iat;
		fprintf(stderr, "imports bound at lift time: %zu\n", iat.size());
	}
	lift::RegSums sums;
	if (!getenv("MP2_NO_REGSUM"))
	{
		sums = lift::analyzeRegs(sp, opt);
		opt.regSums = &sums;
	}

	struct Stat { size_t total = 0, full = 0, ins = 0, bad = 0; };
	std::map<std::string, Stat> perMod;
	size_t full = 0, total = 0, ins = 0, bad = 0;
	std::map<std::string, size_t> byMn, funcsByMn;
	std::vector<std::string> chunks;
	std::vector<uint32_t> order;
	for (uint32_t e : funcs)
	{
		auto r = lift::liftFunction(sp, e, opt);
		auto m = sp.of(e);
		Stat& st = perMod[m ? m->name : "?"];
		st.total++; st.ins += r.instructions; st.bad += r.unsupported.size();
		total++; ins += r.instructions; bad += r.unsupported.size();
		if (r.unsupported.empty()) { full++; st.full++; }
		std::set<std::string> seen;
		for (auto& u : r.unsupported)
		{
			std::string mn = u.substr(9, u.find(' ', 9) - 9);
			byMn[mn]++;
			if (seen.insert(mn).second) funcsByMn[mn]++;
		}
		if (dir) { chunks.push_back(std::move(r.code)); order.push_back(e); }
	}
	if (dir)
	{
		std::string d = dir;
		FILE* h = fopen((d + "/lifted_decl.h").c_str(), "w");
		fprintf(h, "#pragma once\n#include \"lifted_prelude.h\"\n");
		for (uint32_t e : order) fprintf(h, "void f_%08x(CPU*);\n", e);
		fclose(h);
		for (int i = 0; i < nfiles; i++)
		{
			FILE* f = fopen((d + "/lifted_" + std::to_string(i) + ".cpp").c_str(), "w");
			fprintf(f, "#include \"lifted_decl.h\"\n#include <cmath>\n");
			for (size_t k = i; k < chunks.size(); k += nfiles) fputs(chunks[k].c_str(), f);
			fclose(f);
		}
		FILE* hi = fopen((d + "/hooks.inc").c_str(), "w");   // the runtime's id -> guest address table
		for (auto& [id, va] : hookAddrs) fprintf(hi, "{%d, 0x%08xu},\n", id, va);
		fclose(hi);
		FILE* t = fopen((d + "/lifted_table.cpp").c_str(), "w");
		fprintf(t, "#include \"lifted_decl.h\"\nextern const LiftedEntry lifted_table[] = {\n");
		for (uint32_t e : order) fprintf(t, "\t{0x%08xu, f_%08x},\n", e, e);   // std::set order: sorted, as the runtime's binary search needs
		fprintf(t, "};\nextern const unsigned lifted_count = %zu;\n", order.size());
		fclose(t);
	}
	printf("%-28s %8s %8s %7s %10s %8s\n", "module", "funcs", "full", "%", "instr", "unsupp");
	for (auto& m : sp.mods)
	{
		Stat& s = perMod[m->name];
		printf("%-28s %8zu %8zu %6.1f%% %10zu %8zu\n", m->name.c_str(), s.total, s.full, s.total ? 100.0 * s.full / s.total : 0.0, s.ins, s.bad);
	}
	printf("all: functions %zu, fully lifted %zu (%.1f%%), instructions %zu, unsupported %zu (%.3f%%)\n", total, full, 100.0 * full / total, ins, bad, 100.0 * bad / ins);
	std::vector<std::pair<size_t, std::string>> v2;
	for (auto& [k, n] : byMn) v2.push_back({n, k});
	std::sort(v2.rbegin(), v2.rend());
	printf("unsupported by mnemonic (instances / functions affected):\n");
	for (size_t i = 0; i < v2.size() && i < 60; i++) printf("  %-12s %8zu %8zu\n", v2[i].second.c_str(), v2[i].first, funcsByMn[v2[i].second]);
	return 0;
}

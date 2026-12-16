// analyze: static survey of a 32-bit PE (one Max Payne 2 module, rebased by prelink.py) for recompilation planning.
// Finds functions by recursive descent, counts hard cases (jump tables, indirect calls, privileged
// or exotic instructions) and writes a function list. Reads the user's own binary; writes no game data.
#include <capstone/capstone.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

struct Section { std::string name; uint32_t va, vsize, raw, rsize, flags; };

static std::vector<uint8_t> file;
static std::vector<Section> secs;
static uint32_t imageBase, entryRva;
static std::map<uint32_t, std::string> iat;  // VA of IAT slot -> "dll!name"

template <class T> static T rd(size_t off) { T v; memcpy(&v, &file[off], sizeof v); return v; }

static const Section* secOfRva(uint32_t rva)
{
	for (auto& s : secs)
		if (rva >= s.va && rva < s.va + std::max(s.vsize, s.rsize))
			return &s;
	return nullptr;
}

static bool readVA(uint32_t va, uint8_t* out, size_t n)
{
	uint32_t rva = va - imageBase;
	auto s = secOfRva(rva);
	if (!s) return false;
	uint32_t off = rva - s->va;
	if (off + n > s->rsize) return false;
	memcpy(out, &file[s->raw + off], n);
	return true;
}

static bool isCode(uint32_t va)
{
	auto s = secOfRva(va - imageBase);
	return s && (s->flags & 0x20000000);
}

std::vector<uint32_t> relocSlots;   // RVAs of the absolute addresses (from .reloc)
static void loadPE(const char* path)
{
	FILE* f = fopen(path, "rb");
	if (!f) { perror(path); exit(1); }
	fseek(f, 0, SEEK_END);
	file.resize(ftell(f));
	fseek(f, 0, SEEK_SET);
	if (fread(file.data(), 1, file.size(), f) != file.size()) exit(1);
	fclose(f);

	uint32_t pe = rd<uint32_t>(0x3c);
	uint16_t n = rd<uint16_t>(pe + 6), optSize = rd<uint16_t>(pe + 20);
	size_t opt = pe + 24;
	entryRva = rd<uint32_t>(opt + 16);
	imageBase = rd<uint32_t>(opt + 28);
	size_t sec = opt + optSize;
	for (int i = 0; i < n; i++)
	{
		size_t o = sec + i * 40;
		Section s;
		s.name.assign((char*)&file[o], strnlen((char*)&file[o], 8));
		s.vsize = rd<uint32_t>(o + 8); s.va = rd<uint32_t>(o + 12);
		s.rsize = rd<uint32_t>(o + 16); s.raw = rd<uint32_t>(o + 20);
		s.flags = rd<uint32_t>(o + 36);
		secs.push_back(s);
	}

	// Base relocations: every absolute address in the image (HIGHLOW entries)
	{
		uint32_t relRva = rd<uint32_t>(opt + 96 + 5 * 8), relSize = rd<uint32_t>(opt + 96 + 5 * 8 + 4);
		auto rs = secOfRva(relRva);
		if (relRva && rs)
		{
			size_t p = rs->raw + (relRva - rs->va), end = p + relSize;
			while (p + 8 <= end)
			{
				uint32_t page = rd<uint32_t>(p), bs = rd<uint32_t>(p + 4);
				if (bs < 8) break;
				for (uint32_t k = 8; k + 2 <= bs; k += 2)
				{
					uint16_t e = rd<uint16_t>(p + k);
					if ((e >> 12) == 3) relocSlots.push_back(page + (e & 0xfff));
				}
				p += bs;
			}
		}
	}
	// Import directory
	uint32_t impRva = rd<uint32_t>(opt + 96 + 8);
	auto rvaOff = [&](uint32_t rva) -> size_t {
		auto s = secOfRva(rva);
		return s ? s->raw + (rva - s->va) : (size_t)-1;
	};
	for (size_t d = rvaOff(impRva);; d += 20)
	{
		uint32_t nameRva = rd<uint32_t>(d + 12), first = rd<uint32_t>(d + 16), oft = rd<uint32_t>(d);
		if (!nameRva) break;
		std::string dll = (char*)&file[rvaOff(nameRva)];
		uint32_t thunk = oft ? oft : first;
		for (int i = 0;; i++)
		{
			uint32_t t = rd<uint32_t>(rvaOff(thunk) + i * 4);
			if (!t) break;
			std::string nm = (t & 0x80000000) ? "#" + std::to_string(t & 0xffff) : (char*)&file[rvaOff(t) + 2];
			iat[imageBase + first + i * 4] = dll + "!" + nm;
		}
	}
}

int main(int argc, char** argv)
{
	if (argc < 3) { fprintf(stderr, "usage: analyze <pe> <out-prefix> [seeds.txt]\n"); return 1; }
	loadPE(argv[1]);
	std::string prefix = argv[2];

	csh h;
	cs_open(CS_ARCH_X86, CS_MODE_32, &h);
	cs_option(h, CS_OPT_DETAIL, CS_OPT_ON);
	cs_insn* insn = cs_malloc(h);

	std::set<uint32_t> funcs, seenInsn;
	std::map<uint32_t, uint8_t> insnSize;   // decoded instruction starts -> length (coverage test below)
	std::vector<uint32_t> work;
	auto addFunc = [&](uint32_t va) {
		if (isCode(va) && funcs.insert(va).second) work.push_back(va);
	};

	if (entryRva) addFunc(imageBase + entryRva);
	// Extra function starts (a DLL's exports, from prelink.py): its code is mostly reached from other modules.
	size_t extSeeds = 0;
	if (argc > 3)
		if (FILE* sf = fopen(argv[3], "r"))
		{
			unsigned v;
			while (fscanf(sf, "%x", &v) == 1) { addFunc(v); extSeeds++; }
			fclose(sf);
		}

	// Seeds: aligned pointers into code in data sections (vtables, callback tables).
	size_t dataPtrs = 0;
	for (auto& s : secs)
	{
		if (s.flags & 0x20000000) continue;
		for (uint32_t o = 0; o + 4 <= s.rsize; o += 4)
		{
			uint32_t v = rd<uint32_t>(s.raw + o);
			if (v >= imageBase && isCode(v)) { addFunc(v); dataPtrs++; }
		}
	}

	std::map<std::string, uint64_t> st;
	std::map<std::string, uint64_t> imports;
	std::set<uint32_t> tableTargets;
	std::map<std::string, uint64_t> exotic;

	std::set<uint32_t> immCand;
	std::set<uint32_t> immPushMov;   // the immediates of push / mov (not branch targets)
	auto drain = [&]()
	{
	while (!work.empty())
	{
		uint32_t pc = work.back();
		work.pop_back();
		std::vector<uint32_t> local{pc};
		while (!local.empty())
		{
			pc = local.back();
			local.pop_back();
			while (isCode(pc) && seenInsn.insert(pc).second)
			{
				uint8_t buf[16];
				size_t avail = 0;
				for (; avail < 15 && readVA(pc + avail, buf + avail, 1); avail++) {}
				const uint8_t* p = buf;
				size_t sz = avail;
				uint64_t a = pc;
				if (!cs_disasm_iter(h, &p, &sz, &a, insn)) { st["undecodable"]++; break; }
				st["instructions"]++;
				insnSize[pc] = (uint8_t)insn->size;
				cs_x86& x = insn->detail->x86;
				auto id = insn->id;
				bool term = false;

				for (int g = 0; g < insn->detail->groups_count; g++)
				{
					switch (insn->detail->groups[g])
					{
					case X86_GRP_MMX: st["grp_mmx"]++; break;
					case X86_GRP_SSE1: st["grp_sse1"]++; break;
					case X86_GRP_SSE2: st["grp_sse2"]++; break;
					case X86_GRP_SSE3: case X86_GRP_SSSE3: case X86_GRP_SSE41: case X86_GRP_SSE42: st["grp_sse3+"]++; break;
					case X86_GRP_FPU: st["grp_x87"]++; break;
					case X86_GRP_PRIVILEGE: case X86_GRP_INT: st["grp_priv_int"]++; exotic[insn->mnemonic]++; break;
					}
				}
				if (id == X86_INS_CPUID || id == X86_INS_RDTSC || id == X86_INS_IN || id == X86_INS_OUT ||
					id == X86_INS_SYSENTER || id == X86_INS_XGETBV)
					exotic[insn->mnemonic]++;
				for (int i = 0; i < x.op_count; i++)
					if (x.operands[i].type == X86_OP_MEM && x.operands[i].mem.segment == X86_REG_FS)
					{ st["fs_access"]++; break; }

				// Code addresses materialized as immediates (callbacks, `mov eax, fn; call eax`).
				if (id != X86_INS_CALL && id != X86_INS_JMP)
					for (int i = 0; i < x.op_count; i++)
						if (x.operands[i].type == X86_OP_IMM)
						{
							uint32_t v = (uint32_t)x.operands[i].imm;
							uint8_t prev = 0;
							auto sc = v >= imageBase ? secOfRva(v - imageBase) : nullptr;
							bool sectionStart = sc && (sc->flags & 0x20000000) && v - imageBase == sc->va;
							if (v >= imageBase && isCode(v) && (sectionStart || (readVA(v - 1, &prev, 1) && (prev == 0xcc || prev == 0xc3 || prev == 0x90 || prev == 0xc2))) && !funcs.count(v))
							{ addFunc(v); st["imm_code_seed"]++; }
							else if (v >= imageBase && isCode(v)) { immCand.insert(v); if (id == X86_INS_PUSH || id == X86_INS_MOV) immPushMov.insert(v); }
						}
				if (id == X86_INS_CALL || id == X86_INS_JMP || (insn->detail->groups_count && false)) {}
				bool isJcc = false, isCall = id == X86_INS_CALL, isJmp = id == X86_INS_JMP;
				for (int g = 0; g < insn->detail->groups_count; g++)
					if (insn->detail->groups[g] == X86_GRP_JUMP && !isJmp) isJcc = true;

				if (isCall || isJmp || isJcc)
				{
					auto& o = x.operands[0];
					if (o.type == X86_OP_IMM)
					{
						uint32_t t = (uint32_t)o.imm;
						if (isCall) { st["call_direct"]++; addFunc(t); }
						else if (isJmp && isCode(t)) { // tail call or in-function jump: follow as code
							local.push_back(t);
						}
						else if (isJcc) local.push_back(t);
					}
					else if (o.type == X86_OP_MEM)
					{
						bool abs = o.mem.base == X86_REG_INVALID && o.mem.index == X86_REG_INVALID;
						if (abs && iat.count((uint32_t)o.mem.disp))
						{
							imports[iat[(uint32_t)o.mem.disp]]++;
							st[isCall ? "call_import" : "jmp_import"]++;
						}
						else if (isJmp && o.mem.index != X86_REG_INVALID && o.mem.disp)
						{
							st["jump_table"]++;
							uint32_t tb = (uint32_t)o.mem.disp;
							for (uint32_t k = 0, valid = 0; k < 4096; k++)
							{
								uint32_t v;
								if (!readVA(tb + k * 4, (uint8_t*)&v, 4)) break;
								if (!isCode(v)) { if (valid || k >= 3) break; continue; }   // leading unused slots (biased index)
								valid++;
								tableTargets.insert(v);
								local.push_back(v);
							}
							for (uint32_t k = 1; k <= 8; k++)   // negative indexes (memmove's tables)
							{
								uint32_t v;
								if (!readVA(tb - k * 4, (uint8_t*)&v, 4) || !isCode(v)) break;
								tableTargets.insert(v);
								local.push_back(v);
							}
						}
						else st[isCall ? "call_indirect_mem" : "jmp_indirect_mem"]++;
					}
					else st[isCall ? "call_indirect_reg" : "jmp_indirect_reg"]++;
					if (isJmp) term = true;
				}
				if (id == X86_INS_RET || id == X86_INS_INT3 || id == X86_INS_UD2 || id == X86_INS_HLT) term = true;
				if (term) break;
				pc += insn->size;
			}
		}
	}

	};
	drain();
	// Immediates that point right after an unconditional jump/ret that has been decoded, at an address no decoded
	// instruction covers, are function pointers too (e.g. `mov [eax], offset fn` where fn follows a short jmp).
	for (bool again = true; again;)
	{
		again = false;
		auto at = [&](uint32_t va, uint8_t b) { uint8_t x = 0; return seenInsn.count(va) && readVA(va, &x, 1) && x == b; };
		for (uint32_t v : immCand)
			if (!funcs.count(v) && !seenInsn.count(v) && (at(v - 2, 0xeb) || at(v - 5, 0xe9) || at(v - 1, 0xc3) || at(v - 3, 0xc2)))
			{ addFunc(v); st["imm_code_seed2"]++; again = true; }
		// ... and immediates pointing at a decoded instruction right after a call: the call does not return (e.g.
		// msvcr71's _endthreadex calls ExitThread and _threadstartex follows; _beginthreadex passes it to CreateThread),
		// so the decoder ran on into the next function
		for (uint32_t v : immPushMov)
		{
			// the call may be followed by dead one-byte pops (`call [ExitThread]; pop esi`)
			uint8_t b[2] = {};
			uint32_t e = v;
			for (int k = 0; k < 3 && seenInsn.count(e - 1) && readVA(e - 1, b, 1) && ((b[0] >= 0x58 && b[0] <= 0x5f) || b[0] == 0xc9); k++) e--;
			bool afterCall = (seenInsn.count(e - 5) && readVA(e - 5, b, 1) && b[0] == 0xe8) ||
				(seenInsn.count(e - 6) && readVA(e - 6, b, 2) && b[0] == 0xff && b[1] == 0x15);
			if (!funcs.count(v) && seenInsn.count(v) && afterCall) { addFunc(v); st["imm_code_seed_after_call"]++; again = true; }
		}
		if (again) drain();
	}
	// Immediates that point into code right after bytes no decoded instruction covers (data inside the code section,
	// e.g. MFC's `push offset fn` where fn follows an inline table) are function pointers too.
	auto covered = [&](uint32_t va) {
		auto it = insnSize.upper_bound(va);
		if (it == insnSize.begin()) return false;
		--it;
		return va < it->first + it->second;
	};
	// right after a decoded unconditional jump or ret (jmp rel, jmp [mem] / reg, ret): e.g. `push offset fn; call atexit`
	// where fn follows an import thunk `jmp [iat]`
	auto afterJump = [&](uint32_t v) {
		for (uint32_t k = 1; k <= 15; k++)
		{
			auto it = insnSize.find(v - k);
			if (it == insnSize.end() || it->second != k) continue;
			uint8_t b[2] = {};
			readVA(v - k, b, 2);
			return b[0] == 0xe9 || b[0] == 0xeb || b[0] == 0xc3 || b[0] == 0xc2 || (b[0] == 0xff && ((b[1] >> 3) & 7) == 4);
		}
		return false;
	};
	for (bool again = true; again;)
	{
		again = false;
		for (uint32_t v : immCand)
			if (!funcs.count(v) && !seenInsn.count(v) && !covered(v) && (!covered(v - 1) || afterJump(v)))
			{ addFunc(v); st["imm_code_seed3"]++; again = true; }
		if (again) drain();
	}
	// Data inside code sections (MFC71 keeps its message maps and runtime-class records in .text): aligned values in
	// bytes no decoded instruction covers that point at code nothing covers either are function pointers.
	for (bool again = true; again;)
	{
		again = false;
		for (auto& sec : secs)
		{
			if (!(sec.flags & 0x20000000)) continue;
			for (uint32_t o = 0; o + 4 <= sec.rsize; o += 4)
			{
				uint32_t a = imageBase + sec.va + o;
				if (covered(a) || covered(a + 3)) continue;
				uint32_t v = rd<uint32_t>(sec.raw + o);
				if (v < imageBase || !isCode(v) || funcs.count(v)) continue;
				// the target: code nothing covers yet, or the start of an instruction already decoded (a function
				// that other code also jumps into, e.g. MFC's CWinThread::Delete at 6f1117, reached from a vtable)
				if (covered(v) && !seenInsn.count(v)) continue;
				if (seenInsn.count(v)) st["code_data_ptr_seed_insn"]++;
				addFunc(v);
				st["code_data_ptr_seed"]++;
				again = true;
			}
		}
		if (again) drain();
	}
	// Relocated absolute addresses that point at a decoded instruction right after a ret / jmp / int3 padding: a
	// function start that other code also reaches by a jump (so the decoder never made it a function), referenced
	// from a table the decoder could not tell from code (MFC71 keeps its vtables in .text: CWinThread::Delete
	// at 6f1117 follows a ret and is only called through its vtable)
	for (bool again = true; again;)
	{
		again = false;
		uint8_t b[3];
		for (uint32_t rva : relocSlots)
		{
			auto rs = secOfRva(rva);
			if (!rs || rva - rs->va + 4 > rs->rsize) continue;
			uint32_t v = rd<uint32_t>(rs->raw + (rva - rs->va));
			if (v < imageBase || !isCode(v) || funcs.count(v) || (!seenInsn.count(v) && covered(v))) continue;
			bool boundary = (readVA(v - 1, b, 1) && (b[0] == 0xc3 || b[0] == 0xcc) && seenInsn.count(v - 1)) ||
				(readVA(v - 1, b, 1) && b[0] == 0xcc) ||
				(seenInsn.count(v - 3) && readVA(v - 3, b, 1) && b[0] == 0xc2) ||
				(seenInsn.count(v - 5) && readVA(v - 5, b, 1) && b[0] == 0xe9) ||
				(seenInsn.count(v - 2) && readVA(v - 2, b, 1) && b[0] == 0xeb);
			if (!boundary) continue;
			addFunc(v);
			st["reloc_boundary_seed"]++;
			again = true;
		}
		if (again) drain();
	}
	// Prologue sweep: right after a decoded jmp/ret, at any alignment, bytes no instruction covers that start like an
	// MSVC function (push ebp; mov ebp, esp / push -1; push handler / mov eax, FuncInfo; call __EH_prolog). MFC keeps
	// runs of small stubs that are only reached through pointers computed at run time.
	for (bool again = true; again;)
	{
		again = false;
		std::vector<uint32_t> ends;
		for (auto& [a, n] : insnSize) ends.push_back(a + n);
		for (uint32_t v : ends)
		{
			if (funcs.count(v) || seenInsn.count(v) || covered(v) || !isCode(v) || !afterJump(v)) continue;
			uint8_t b[6] = {};
			if (!readVA(v, b, 6)) continue;
			bool prologue = (b[0] == 0x55 && b[1] == 0x8b && b[2] == 0xec) || (b[0] == 0x6a && b[1] == 0xff && b[2] == 0x68) || (b[0] == 0xb8 && b[5] == 0xe8);
			if (prologue) { addFunc(v); st["prologue_seed"]++; again = true; }
		}
		if (again) drain();
	}
	// Gap fill: a 16-byte aligned address that no decoded instruction covers and that follows padding, a ret or an
	// indirect `jmp reg` is the start of a function that is only reached through a pointer (e.g. a virtual method).
	for (bool again = true; again;)
	{
		again = false;
		for (auto& sc : secs)
		{
			if (!(sc.flags & 0x20000000)) continue;
			for (uint32_t v = (imageBase + sc.va + 15) & ~15u; v < imageBase + sc.va + sc.rsize; v += 16)
			{
				uint8_t b1 = 0, b2 = 0;
				if (funcs.count(v) || seenInsn.count(v) || !readVA(v - 1, &b1, 1) || !readVA(v - 2, &b2, 1)) continue;
				uint8_t b3 = 0;
				readVA(v - 3, &b3, 1);
				bool afterPad = b1 == 0xcc || b1 == 0xc3 || b1 == 0x90 || (b2 == 0xff && (b1 & 0xf8) == 0xe0) || (b2 == 0xc2) ||
					(b3 == 0xc2 && seenInsn.count(v - 3));   // right after a decoded `ret n`
				if (afterPad && (b1 == 0xc3 || !seenInsn.count(v - 1))) { addFunc(v); st["gap_seed"]++; again = true; }
			}
		}
		if (again) drain();
	}
	printf("image base 0x%x entry 0x%x\n", imageBase, imageBase + entryRva);
	printf("functions: %zu (seeds from data pointers: %zu, exports: %zu)\n", funcs.size(), dataPtrs, extSeeds);
	printf("distinct jump-table targets: %zu\n", tableTargets.size());
	for (auto& [k, v] : st) printf("%-20s %llu\n", k.c_str(), (unsigned long long)v);
	printf("exotic instructions:\n");
	for (auto& [k, v] : exotic) printf("  %-10s %llu\n", k.c_str(), (unsigned long long)v);

	FILE* o = fopen((prefix + ".functions.txt").c_str(), "w");
	for (auto v : funcs) fprintf(o, "%08x\n", v);
	fclose(o);
	o = fopen((prefix + ".imports_used.txt").c_str(), "w");
	std::vector<std::pair<uint64_t, std::string>> iv;
	for (auto& [k, v] : imports) iv.push_back({v, k});
	std::sort(iv.rbegin(), iv.rend());
	for (auto& [v, k] : iv) fprintf(o, "%8llu %s\n", (unsigned long long)v, k.c_str());
	fclose(o);

	// Code coverage of .text
	for (auto& s : secs)
		if (s.flags & 0x20000000)
		{
			uint64_t covered = 0;
			for (uint32_t va = imageBase + s.va; va < imageBase + s.va + s.rsize; va++)
				if (seenInsn.count(va)) covered++;
			printf("%s: %u bytes, instruction starts found %llu\n", s.name.c_str(), s.rsize, (unsigned long long)covered);
		}
	return 0;
}

// Module loader: maps all modules of the layout (rebased by tools/prelink.py) into the guest window, binds every
// IAT slot - to the exporting module's code for the game's own DLLs, to a host stub for Windows DLLs - and runs the
// DLL entry points in dependency order. Also the KERNEL32 functions that deal with modules.
#include "loader.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <set>

#include "rt.h"

namespace rt
{
uint32_t imageBase, imageEntry;
std::vector<std::pair<uint32_t, uint32_t>> imageSections;
}

namespace loader
{
namespace
{
std::vector<Module> mods;

std::string lower(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }
uint32_t align(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

// Exports of the game's DLLs that the runtime implements itself. C++ exceptions: the throw walks lifted frames and
// must be handled on the host side (see docs/PLAN.md); MSVCR71's own versions would jump into the middle of functions.
const std::set<std::string>& overrides()
{
	static const std::set<std::string> s = {
		"msvcr71.dll!_CxxThrowException",
	};
	return s;
}

// Windows DLLs the game loads with LoadLibrary / GetModuleHandle: a fake module handle per name; GetProcAddress on it
// binds a host stub like an import.
std::map<std::string, uint32_t> fakeMods;   // lower-case name -> handle
std::map<uint32_t, std::string> fakeNames;
uint32_t fakeHandle(const std::string& name)
{
	std::string l = lower(name);
	if (l.find('.') == std::string::npos) l += ".dll";
	auto it = fakeMods.find(l);
	if (it != fakeMods.end()) return it->second;
	uint32_t h = 0x7fe00000u + 0x10000u * (uint32_t)fakeMods.size();
	fakeMods[l] = h;
	fakeNames[h] = l;
	return h;
}

std::string baseName(std::string p)
{
	size_t k = p.find_last_of("\\/");
	return k == std::string::npos ? p : p.substr(k + 1);
}

bool mapModule(const std::string& path, Module& m, std::string& err)
{
	FILE* f = fopen(path.c_str(), "rb");
	if (!f) { err = "cannot open " + path; return false; }
	std::vector<uint8_t> file;
	fseek(f, 0, SEEK_END); file.resize(ftell(f)); fseek(f, 0, SEEK_SET);
	bool ok = fread(file.data(), 1, file.size(), f) == file.size();
	fclose(f);
	if (!ok) { err = "short read " + path; return false; }
	auto rd32 = [&](size_t o) { uint32_t v = 0; if (o + 4 <= file.size()) memcpy(&v, &file[o], 4); return v; };
	auto rd16 = [&](size_t o) { uint16_t v = 0; if (o + 2 <= file.size()) memcpy(&v, &file[o], 2); return v; };
	if (rd16(0) != 0x5a4d) { err = path + ": not MZ"; return false; }
	uint32_t pe = rd32(0x3c);
	if (rd32(pe) != 0x4550 || rd16(pe + 4) != 0x14c) { err = path + ": not x86 PE"; return false; }
	uint16_t nsec = rd16(pe + 6), optSize = rd16(pe + 20);
	size_t opt = pe + 24;
	uint32_t fileBase = rd32(opt + 28);
	if (m.stamp && rd32(pe + 8) != m.stamp)
	{
		err = path + ": a different build of this file than the port was made from (" + m.name + ")";
		return false;
	}
	uint32_t hdr = rd32(opt + 60);
	if (!guest::commit(m.base, align(m.size, 0x1000))) { err = "commit " + m.name; return false; }
	memcpy(guest::host(m.base), file.data(), std::min<size_t>(hdr, file.size()));
	for (int i = 0; i < nsec; i++)
	{
		size_t o = opt + optSize + i * 40;
		uint32_t vsize = rd32(o + 8), va = rd32(o + 12), rsize = rd32(o + 16), raw = rd32(o + 20), fl = rd32(o + 36);
		if (raw + std::min(rsize, vsize ? vsize : rsize) > file.size()) { err = m.name + ": section outside the file"; return false; }
		memcpy(guest::host(m.base + va), &file[raw], std::min(rsize, vsize ? vsize : rsize));
		if (fl & 0x20000000) rt::imageSections.push_back({m.base + va, std::max(vsize, rsize)});
	}
	// relocate to the layout's address (the original DLLs all ask for 0x10000000)
	if (fileBase != m.base)
	{
		uint32_t relRva = rd32(opt + 96 + 5 * 8), relSize = rd32(opt + 96 + 5 * 8 + 4);
		if (!relRva) { err = m.name + ": cannot be moved (no relocations)"; return false; }
		uint32_t delta = m.base - fileBase;
		for (uint32_t b = m.base + relRva; b < m.base + relRva + relSize;)
		{
			uint32_t page = guest::load<uint32_t>(b), size = guest::load<uint32_t>(b + 4);
			if (size < 8) break;
			for (uint32_t k = 8; k < size; k += 2)
			{
				uint16_t e = guest::load<uint16_t>(b + k);
				if ((e >> 12) == 3) { uint32_t a = m.base + page + (e & 0xfff); guest::store<uint32_t>(a, guest::load<uint32_t>(a) + delta); }
				else if ((e >> 12) != 0) { err = m.name + ": unexpected relocation type"; return false; }
			}
			b += size;
		}
		guest::store<uint32_t>(m.base + pe + 24 + 28, m.base);   // ImageBase in the mapped header
	}
	m.impRva = rd32(opt + 96 + 8);
	// exports
	uint32_t expRva = rd32(opt + 96);
	if (expRva)
	{
		uint32_t e = m.base + expRva;
		uint32_t ordBase = guest::load<uint32_t>(e + 16), nFn = guest::load<uint32_t>(e + 20), nNames = guest::load<uint32_t>(e + 24);
		uint32_t fns = m.base + guest::load<uint32_t>(e + 28), names = m.base + guest::load<uint32_t>(e + 32), ords = m.base + guest::load<uint32_t>(e + 36);
		for (uint32_t i = 0; i < nFn; i++)
			if (uint32_t rva = guest::load<uint32_t>(fns + 4 * i)) m.byOrdinal[ordBase + i] = m.base + rva;
		for (uint32_t i = 0; i < nNames; i++)
		{
			std::string nm = rt::gstr(m.base + guest::load<uint32_t>(names + 4 * i));
			uint16_t idx = guest::load<uint16_t>(ords + 2 * i);
			if (uint32_t rva = guest::load<uint32_t>(fns + 4 * idx)) m.byName[nm] = m.base + rva;
		}
	}
	if (rd32(opt + 96 + 9 * 8)) { err = m.name + ": has a TLS directory (not expected)"; return false; }
	return true;
}

// Binds the IAT of one module; collects its dependencies among the layout's modules.
void bindImports(Module& m, size_t& host, size_t& inner)
{
	if (!m.impRva) return;
	for (uint32_t d = m.base + m.impRva;; d += 20)
	{
		uint32_t oft = guest::load<uint32_t>(d), nameRva = guest::load<uint32_t>(d + 12), first = guest::load<uint32_t>(d + 16);
		if (!nameRva) break;
		std::string dll = rt::gstr(m.base + nameRva);
		Module* target = find(dll);
		if (target && target != &m) m.deps.push_back(target);
		uint32_t lookup = oft ? oft : first;
		for (uint32_t i = 0;; i++)
		{
			uint32_t t = guest::load<uint32_t>(m.base + lookup + i * 4);
			if (!t) break;
			bool byOrd = t & 0x80000000u;
			std::string name = byOrd ? "#" + std::to_string(t & 0xffff) : rt::gstr(m.base + t + 2);
			uint32_t v = 0;
			if (target && !overrides().count(lower(dll) + "!" + name))
			{
				v = byOrd ? target->exportOrdinal(t & 0xffff) : target->exportName(name);
				if (!v) rt::fatal("%s imports %s!%s, which it does not export", m.name.c_str(), dll.c_str(), name.c_str());
				inner++;
			}
			else
			{
				v = imports::bind(dll, name);
				if (name == "tolower") mp2_stub_tolower = v;
				host++;
			}
			guest::store<uint32_t>(m.base + first + i * 4, v);
		}
	}
}
}

uint32_t Module::exportName(const std::string& n) const { auto it = byName.find(n); return it == byName.end() ? 0 : it->second; }
uint32_t Module::exportOrdinal(uint32_t o) const { auto it = byOrdinal.find(o); return it == byOrdinal.end() ? 0 : it->second; }

Module* find(const std::string& name)
{
	std::string l = lower(baseName(name));
	if (l.find('.') == std::string::npos) l += ".dll";
	for (auto& m : mods) if (lower(m.name) == l) return &m;
	return nullptr;
}
Module* byHandle(uint32_t h)
{
	for (auto& m : mods) if (m.base == h) return &m;
	return nullptr;
}
Module* byAddress(uint32_t a)
{
	for (auto& m : mods) if (a >= m.base && a < m.base + m.size) return &m;
	return nullptr;
}
std::vector<Module>& all() { return mods; }

// the layout the code was generated for (tools/prelink.py -> layout.inc next to the generated code)
struct LayoutEntry { const char* name; uint32_t base, size, entry, stamp; };
static const LayoutEntry kLayout[] = {
#include "layout.inc"
};

// a module's file in the game folder: the root, or e2driver\ where some releases keep the render driver
static std::string moduleFile(const std::string& name)
{
	for (const char* sub : {"", "e2driver\\"})
	{
		std::string p = rt::hostPath("C:\\Max Payne 2\\" + std::string(sub) + name);
		if (FILE* f = fopen(p.c_str(), "rb")) { fclose(f); return p; }
	}
	return "";
}

bool load(std::string& err)
{
	for (const auto& e : kLayout)
	{
		Module m;
		m.name = e.name; m.base = e.base; m.size = e.size; m.entry = e.entry; m.stamp = e.stamp;
		mods.push_back(m);
	}
	mods.reserve(mods.size());   // Module* in deps stay valid: no more push_back after this
	for (auto& m : mods)
	{
		std::string p = moduleFile(m.name);
		if (p.empty()) { err = m.name + " is not in the game folder " + rt::config.gameRoot; return false; }
		if (!mapModule(p, m, err)) return false;
	}
	size_t host = 0, inner = 0;
	for (auto& m : mods) bindImports(m, host, inner);
	Module* exe = find("MaxPayne2.exe");
	if (!exe) { err = "MaxPayne2.exe is not in layout.txt"; return false; }
	rt::imageBase = exe->base;
	rt::imageEntry = exe->entry;
	rt::log("loader: %zu modules, imports: %zu between modules, %zu to the runtime", mods.size(), inner, host);
	return true;
}

// DllMain(hinst, DLL_PROCESS_ATTACH, 0) of a DLL, after the DLLs it imports from. Only the DLLs MaxPayne2.exe needs
// start with the process; the others (the render driver, found by e2mfc with FindFirstFile) start at LoadLibrary.
static std::set<Module*> started;
bool initModule(CPU* c, Module* m)
{
	if (started.count(m)) return m->initOk;
	started.insert(m);
	for (Module* d : m->deps) if (!initModule(c, d)) return false;
	if (m->name.size() > 4 && lower(m->name.substr(m->name.size() - 4)) == ".exe") return m->initOk = true;
	rt::log("DllMain %s (%08x)", m->name.c_str(), m->entry);
	m->initOk = rt::callGuestRet(c, m->entry, {m->base, 1u, 0u}, 12) != 0;
	if (!m->initOk) rt::log("DllMain of %s failed", m->name.c_str());
	return m->initOk;
}
bool initDlls(CPU* c)
{
	Module* exe = find("MaxPayne2.exe");
	return exe && initModule(c, exe);
}
}

// ================= KERNEL32: modules
using namespace rt;
#define K "KERNEL32.dll"

static uint32_t moduleHandle(const std::string& n)
{
	if (auto* m = loader::find(n)) return m->base;
	return loader::fakeHandle(n);
}
static std::string moduleFile(uint32_t h)
{
	auto* m = h ? loader::byHandle(h) : loader::find("MaxPayne2.exe");
	if (m) return "C:\\Max Payne 2\\" + m->name;
	auto it = loader::fakeNames.find(h);
	return it != loader::fakeNames.end() ? "C:\\Windows\\System32\\" + it->second : "";
}
IMP_STD(K, GetModuleHandleA, 1) { SET(ARG(0) ? moduleHandle(gstr(ARG(0))) : imageBase); }
IMP_STD(K, GetModuleHandleW, 1) { SET(ARG(0) ? moduleHandle(utf16to8(gwstr(ARG(0)))) : imageBase); }
IMP_STD(K, GetModuleFileNameA, 3)
{
	std::string s = moduleFile(ARG(0));
	uint32_t n = std::min<uint32_t>((uint32_t)s.size(), ARG(2) ? ARG(2) - 1 : 0);
	memcpy(guest::host(ARG(1)), s.data(), n);
	guest::store<uint8_t>(ARG(1) + n, 0);
	SET(n);
}
IMP_STD(K, GetModuleFileNameW, 3)
{
	auto s = utf8to16(moduleFile(ARG(0)));
	uint32_t n = std::min<uint32_t>((uint32_t)s.size(), ARG(2) ? ARG(2) - 1 : 0);
	memcpy(guest::host(ARG(1)), s.data(), 2 * n);
	guest::store<char16_t>(ARG(1) + 2 * n, 0);
	SET(n);
}
static void loadLibrary(CPU* c, const std::string& n)
{
	if (auto* m = loader::find(n))
	{
		bool ok = loader::initModule(c, m);
		log("LoadLibrary(%s) -> %08x%s", n.c_str(), m->base, ok ? "" : " (DllMain failed: not loaded)");
		if (!ok) { setLastError(1114); SET(0); return; }   // ERROR_DLL_INIT_FAILED
		SET(m->base);
		return;
	}
	std::string l = loader::lower(loader::baseName(n));
	// the debug Direct3D and Bink (videos come later) are not available
	static const std::set<std::string> missing = {"d3d8d.dll", "binkw32.dll"};
	if (missing.count(l) || l.find("_driver_mfc") != std::string::npos || l.find("_cpu_mfc") != std::string::npos)
	{
		{ static std::map<std::string, int> seen; if (seen[n]++ < 2) log("LoadLibrary(%s): not available", n.c_str()); }
		setLastError(126); SET(0); return;
	}
	// Windows' own DLLs get a stand-in handle (GetProcAddress binds runtime functions); anything else - MFC's
	// language DLLs (MFC71LOC, MFC71RUS...), optional tools - is not there
	static const std::set<std::string> system = {"kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "shell32.dll", "ole32.dll",
		"oleaut32.dll", "shlwapi.dll", "winmm.dll", "comctl32.dll", "comdlg32.dll", "imm32.dll", "version.dll", "dinput.dll", "dinput8.dll",
		"dsound.dll", "ddraw.dll", "uxtheme.dll", "d3d9.dll", "d3d8.dll", "ntdll.dll", "wsock32.dll", "ws2_32.dll"};
	std::string key = l.find('.') == std::string::npos ? l + ".dll" : l;
	if (!system.count(key)) { log("LoadLibrary(%s): not available", n.c_str()); setLastError(126); SET(0); return; }
	uint32_t h = loader::fakeHandle(n);
	{ static std::map<std::string, int> seen; if (seen[n]++ < 2) log("LoadLibrary(%s) -> system DLL %08x", n.c_str(), h); }
	SET(h);
}
IMP_STD(K, LoadLibraryA, 1) { loadLibrary(c, gstr(ARG(0))); }
IMP_STD(K, LoadLibraryW, 1) { loadLibrary(c, utf16to8(gwstr(ARG(0)))); }
IMP_STD(K, LoadLibraryExA, 3) { loadLibrary(c, gstr(ARG(0))); }
IMP_STD(K, LoadLibraryExW, 3) { loadLibrary(c, utf16to8(gwstr(ARG(0)))); }
IMP_STD(K, FreeLibrary, 1) { SET(1); }
IMP_STD(K, GetProcAddress, 2)
{
	std::string name = ARG(1) < 0x10000 ? "#" + std::to_string(ARG(1)) : gstr(ARG(1));
	if (auto* m = loader::byHandle(ARG(0)))
	{
		uint32_t v = ARG(1) < 0x10000 ? m->exportOrdinal(ARG(1)) : m->exportName(name);
		if (!v) { log("GetProcAddress(%s, %s): not exported", m->name.c_str(), name.c_str()); setLastError(127); }
		SET(v);
		return;
	}
	auto it = loader::fakeNames.find(ARG(0));
	if (it == loader::fakeNames.end()) { setLastError(126); SET(0); return; }
	uint32_t stub = imports::bind(it->second, name);
	auto* e = imports::lookup(stub);
	if (e && !e->fn) { static std::map<std::string, int> seen; if (seen[it->second + "!" + name]++ < 1) log("GetProcAddress(%s, %s): not implemented, returns 0", it->second.c_str(), name.c_str()); setLastError(127); SET(0); return; }
	SET(stub);
}
IMP_STD(K, DisableThreadLibraryCalls, 1) { SET(1); }

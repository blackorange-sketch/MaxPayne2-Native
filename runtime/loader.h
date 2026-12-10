// Loads the game's modules (MaxPayne2.exe and its DLLs, rebased by tools/prelink.py) into the guest window.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

struct CPU;

namespace loader
{
struct Module
{
	std::string name;
	uint32_t base = 0, size = 0, entry = 0, impRva = 0;
	std::map<std::string, uint32_t> byName;    // exports -> guest address
	std::map<uint32_t, uint32_t> byOrdinal;
	std::vector<Module*> deps;                  // modules of the layout it imports from
	bool initOk = false;                        // DllMain has run and succeeded
	uint32_t exportName(const std::string& n) const;
	uint32_t exportOrdinal(uint32_t o) const;
};

// Maps every module listed in <dir>/layout.txt and binds all imports.
bool load(const std::string& dir, std::string& err);
// Runs DllMain(PROCESS_ATTACH) of the DLLs MaxPayne2.exe imports (dependencies first) on the calling guest thread.
bool initDlls(CPU* c);
// Starts one module (and what it imports) if it has not started yet; false when a DllMain failed.
bool initModule(CPU* c, Module* m);

Module* find(const std::string& name);   // by file name (case-insensitive, path and ".dll" optional)
Module* byHandle(uint32_t base);
Module* byAddress(uint32_t guestAddr);
std::vector<Module>& all();
}

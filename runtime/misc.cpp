#include <sys/stat.h>
// Small DLLs: SHLWAPI, SHELL32, OLE32, OLEAUT32, WINMM (timeGetTime is in kernel32.cpp).
#include "rt.h"

using namespace rt;

#define SHL "SHLWAPI.dll"
#define SHE "SHELL32.dll"
#define OLE "ole32.dll"
#define OAU "OLEAUT32.dll"

// ---- SHLWAPI: path helpers (MFC)
IMP_ID(SHL, "PathFindFileNameA", PathFindFileNameA, 4)
{
	uint32_t p = ARG(0), r = p;
	for (uint32_t q = p; guest::load<uint8_t>(q); q++) { uint8_t ch = guest::load<uint8_t>(q); if ((ch == '\\' || ch == '/' || ch == ':') && guest::load<uint8_t>(q + 1)) r = q + 1; }
	SET(r);
}
IMP_ID(SHL, "PathFindExtensionA", PathFindExtensionA, 4)
{
	uint32_t p = ARG(0), dot = 0, q = p;
	for (; guest::load<uint8_t>(q); q++) { uint8_t ch = guest::load<uint8_t>(q); if (ch == '.') dot = q; else if (ch == '\\' || ch == '/' || ch == ' ') dot = 0; }
	SET(dot ? dot : q);
}
IMP_ID(SHL, "PathRemoveExtensionA", PathRemoveExtensionA, 4)
{
	uint32_t p = ARG(0), dot = 0;
	for (uint32_t q = p; guest::load<uint8_t>(q); q++) { uint8_t ch = guest::load<uint8_t>(q); if (ch == '.') dot = q; else if (ch == '\\' || ch == '/') dot = 0; }
	if (dot) guest::store<uint8_t>(dot, 0);
}
IMP_ID(SHL, "PathIsUNCA", PathIsUNCA, 4) { SET(guest::load<uint8_t>(ARG(0)) == '\\' && guest::load<uint8_t>(ARG(0) + 1) == '\\'); }
IMP_ID(SHL, "PathStripToRootA", PathStripToRootA, 4)
{
	std::string s = gstr(ARG(0));
	if (s.size() >= 2 && s[1] == ':') { putStr(ARG(0), s.substr(0, 3)); SET(1); return; }
	SET(0);
}
IMP_ID(SHL, "UrlUnescapeA", UrlUnescapeA, 16) { SET(0); }

// ---- SHELL32
IMP_ID(SHE, "ShellExecuteExA", ShellExecuteExA, 4) { log("ShellExecuteExA: ignored"); SET(0); }
// SHGetSpecialFolderPathA(hwnd, path, csidl, create): user folders live in the app's private data folder
static std::string specialFolder(uint32_t csidl)
{
	switch (csidl & 0xff)
	{
	case 0x05: return "C:\\Documents and Settings\\Player\\My Documents";          // CSIDL_PERSONAL (saves)
	case 0x1a: return "C:\\Documents and Settings\\Player\\Application Data";      // CSIDL_APPDATA
	case 0x1c: return "C:\\Documents and Settings\\Player\\Local Settings\\Application Data";
	case 0x23: return "C:\\Documents and Settings\\All Users\\Application Data";   // CSIDL_COMMON_APPDATA
	case 0x10: return "C:\\Documents and Settings\\Player\\Desktop";
	default: return "";
	}
}
static void makeDirs(const std::string& host)
{
	for (size_t i = 1; i <= host.size(); i++) if (i == host.size() || host[i] == '/') mkdir(host.substr(0, i).c_str(), 0777);
}
IMP_ID(SHE, "SHGetSpecialFolderPathA", SHGetSpecialFolderPathA, 16)
{
	std::string f = specialFolder(ARG(2));
	log("SHGetSpecialFolderPathA(csidl %x) -> %s", ARG(2), f.empty() ? "(none)" : f.c_str());
	if (f.empty()) { SET(0); return; }
	makeDirs(hostPath(f));   // always: the game expects its folders to exist
	putStr(ARG(1), f);
	SET(1);
}
IMP_ID(SHE, "SHGetFolderPathA", SHGetFolderPathA, 20)
{
	std::string f = specialFolder(ARG(1));
	log("SHGetFolderPathA(csidl %x) -> %s", ARG(1), f.empty() ? "(none)" : f.c_str());
	if (f.empty()) { SET(0x80004005); return; }
	makeDirs(hostPath(f));
	putStr(ARG(4), f);
	SET(0);
}

// ---- OLE32 / OLEAUT32
IMP_ID(OLE, "CoInitialize", CoInitialize, 4) { SET(0); }
IMP_ID(OLE, "CoUninitialize", CoUninitialize, 0) {}
IMP_ID(OLE, "CoCreateInstance", CoCreateInstance, 20)
{
	// CLSID / IID for the log: the game asks for DirectShow / DirectMusic-style objects on some paths
	uint32_t cl = ARG(0);
	log("CoCreateInstance(clsid %08x-%04x...): not available", guest::load<uint32_t>(cl), guest::load<uint16_t>(cl + 4));
	if (ARG(4)) guest::store<uint32_t>(ARG(4), 0);
	SET(0x80040154u);   // REGDB_E_CLASSNOTREG
}
IMP_ID(OAU, "#8", VariantInit, 4) { memset(guest::host(ARG(0)), 0, 16); SET(0); }
IMP_ID(OAU, "#9", VariantClear, 4) { memset(guest::host(ARG(0)), 0, 16); SET(0); }

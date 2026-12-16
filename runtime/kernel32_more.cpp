// KERNEL32: the functions MSVCR71, MFC71 and the game need on top of kernel32.cpp (taken from RA3 Native):
// strings and locale (code page 1251, Russian release), time conversion, atoms, module resources, INI files.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

#include "loader.h"
#include "rt.h"

#define K "KERNEL32.dll"
using namespace rt;

namespace
{
std::string lowerA(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }
// cp1251 letters: upper/lower and classification (the game is the Russian release)
bool isUpper1251(unsigned char ch) { return (ch >= 'A' && ch <= 'Z') || (ch >= 0xc0 && ch <= 0xdf) || ch == 0xa8; }
bool isLower1251(unsigned char ch) { return (ch >= 'a' && ch <= 'z') || ch >= 0xe0 || ch == 0xb8; }
unsigned char toLower1251(unsigned char ch) { return ch == 0xa8 ? 0xb8 : isUpper1251(ch) ? (unsigned char)(ch + 32) : ch; }
unsigned char toUpper1251(unsigned char ch) { return ch == 0xb8 ? 0xa8 : isLower1251(ch) ? (unsigned char)(ch - 32) : ch; }
char16_t toLowerW(char16_t ch) { if (ch >= 'A' && ch <= 'Z') return ch + 32; if (ch >= 0x410 && ch <= 0x42f) return ch + 32; if (ch >= 0x400 && ch <= 0x40f) return ch + 80; return ch; }
char16_t toUpperW(char16_t ch) { if (ch >= 'a' && ch <= 'z') return ch - 32; if (ch >= 0x430 && ch <= 0x44f) return ch - 32; if (ch >= 0x450 && ch <= 0x45f) return ch - 80; return ch; }

// GetStringType CT_CTYPE1 bits: C1_UPPER 1, LOWER 2, DIGIT 4, SPACE 8, PUNCT 0x10, CNTRL 0x20, BLANK 0x40, XDIGIT 0x80, ALPHA 0x100
uint16_t ctype1(uint32_t ch, bool letterAbove7f)
{
	uint16_t t = 0;
	if (ch < 0x80)
	{
		if (isupper((int)ch)) t |= 1 | 0x100;
		if (islower((int)ch)) t |= 2 | 0x100;
		if (isdigit((int)ch)) t |= 4;
		if (isspace((int)ch)) t |= 8;
		if (ispunct((int)ch)) t |= 0x10;
		if (iscntrl((int)ch)) t |= 0x20;
		if (ch == ' ' || ch == '\t') t |= 0x40;
		if (isxdigit((int)ch)) t |= 0x80;
		return t;
	}
	if (letterAbove7f) return 0x100;
	return 0x10;
}

uint64_t fileTimeOf(const tm& t, bool local)
{
	tm c = t;
	time_t s = local ? mktime(&c) : timegm(&c);
	return (uint64_t)s * 10000000ull + 116444736000000000ull;
}
void storeSystemTime(uint32_t p, const tm& t, uint32_t ms)
{
	uint16_t v[8] = {(uint16_t)(t.tm_year + 1900), (uint16_t)(t.tm_mon + 1), (uint16_t)t.tm_wday, (uint16_t)t.tm_mday, (uint16_t)t.tm_hour, (uint16_t)t.tm_min, (uint16_t)t.tm_sec, (uint16_t)ms};
	for (int i = 0; i < 8; i++) guest::store<uint16_t>(p + 2 * i, v[i]);
}
tm loadSystemTime(uint32_t p)
{
	tm t{};
	t.tm_year = guest::load<uint16_t>(p) - 1900; t.tm_mon = guest::load<uint16_t>(p + 2) - 1; t.tm_mday = guest::load<uint16_t>(p + 6);
	t.tm_hour = guest::load<uint16_t>(p + 8); t.tm_min = guest::load<uint16_t>(p + 10); t.tm_sec = guest::load<uint16_t>(p + 12);
	return t;
}
}

// ---- environment, version, CPU
IMP_STD(K, GetEnvironmentStrings, 0) { static uint32_t a = [] { uint32_t p = gmalloc(16); memset(guest::host(p), 0, 16); return p; }(); SET(a); }
IMP_STD(K, GetEnvironmentStringsW, 0) { static uint32_t a = [] { uint32_t p = gmalloc(16); memset(guest::host(p), 0, 16); return p; }(); SET(a); }
IMP_STD(K, FreeEnvironmentStringsA, 1) { SET(1); }
IMP_STD(K, FreeEnvironmentStringsW, 1) { SET(1); }
IMP_STD(K, GetEnvironmentVariableW, 3) { setLastError(203); SET(0); }
IMP_STD(K, SetEnvironmentVariableW, 2) { SET(1); }
IMP_STD(K, SetHandleCount, 1) { SET(ARG(0)); }
IMP_STD(K, GetVersion, 0) { SET(0x0a280105u); }   // Windows XP 5.1, build 2600
// SSE2 / 3DNow! are not offered: the CRT and the render driver then take their SSE1 / x87 paths
IMP_STD(K, IsProcessorFeaturePresent, 1) { uint32_t f = ARG(0); SET(f == 6 /*XMMI*/ || f == 3 /*MMX*/ ? 1 : 0); }
IMP_STD(K, DebugBreak, 0) { log("DebugBreak from guest %08x", guest::load<uint32_t>(c->r[ESP])); }
IMP_STD(K, Beep, 2) { SET(1); }
// ExitThread: unwinds the host stack of this guest thread back to threadMain (kernel32.cpp), which ends it
IMP_STD(K, ExitThread, 1) { throw rt::GuestThreadExit{ARG(0)}; }
IMP_STD(K, GetExitCodeProcess, 2) { if (ARG(1)) guest::store<uint32_t>(ARG(1), 259); SET(1); }
IMP_STD(K, MulDiv, 3)
{
	int32_t a = (int32_t)ARG(0), b = (int32_t)ARG(1), d = (int32_t)ARG(2);
	if (!d) { SET(0xffffffffu); return; }
	int64_t r = (int64_t)a * b;
	r = r >= 0 ? (r + std::abs(d) / 2) / d : (r - std::abs(d) / 2) / d;
	SET((uint32_t)(int32_t)r);
}

// ---- code pages, locale (Russian: 1251, LCID 0x419)
IMP_STD(K, GetCPInfo, 2)
{
	uint32_t p = ARG(1);
	memset(guest::host(p), 0, 20);
	guest::store<uint32_t>(p, 1);          // MaxCharSize
	guest::store<uint8_t>(p + 4, '?');     // DefaultChar
	SET(1);
}
IMP_STD(K, IsValidCodePage, 1) { uint32_t cp = ARG(0); SET(cp == 1251 || cp == 1252 || cp == 866 || cp == 437 || cp == 65001 || cp == 20127); }
IMP_STD(K, IsValidLocale, 2) { SET(1); }
IMP_STD(K, GetThreadLocale, 0) { SET(0x419); }
IMP_STD(K, ConvertDefaultLocale, 1) { SET(ARG(0) == 0x400 || ARG(0) == 0x800 || ARG(0) == 0 ? 0x419 : ARG(0)); }
IMP_STD(K, EnumSystemLocalesA, 2) { SET(1); }
IMP_STD(K, IsDBCSLeadByte, 1) { SET(0); }
IMP_STD(K, IsDBCSLeadByteEx, 2) { SET(0); }
IMP_STD(K, GetConsoleCP, 0) { SET(866); }
IMP_STD(K, GetConsoleOutputCP, 0) { SET(866); }
IMP_STD(K, GetConsoleMode, 2) { SET(0); }
IMP_STD(K, GetDateFormatA, 6) { SET(putStr(ARG(4), "01.01.2004") + 1); }

// GetStringTypeA(lcid, type, src, len, out) / GetStringTypeExA(lcid, type, src, len, out) / W variants (no lcid in W)
static void stringTypeA(CPU* c, uint32_t type, uint32_t src, int32_t len, uint32_t out)
{
	if (len < 0) len = (int32_t)strlen((const char*)guest::host(src)) + 1;
	for (int32_t i = 0; i < len; i++)
	{
		unsigned char ch = guest::load<uint8_t>(src + i);
		uint16_t t = 0;
		if (type == 1) { t = ctype1(ch, ch >= 0xc0 || ch == 0xa8 || ch == 0xb8); if (ch >= 0x80) { if (isUpper1251(ch)) t |= 1; if (isLower1251(ch)) t |= 2; } }
		guest::store<uint16_t>(out + 2 * i, t);
	}
	SET(1);
}
static void stringTypeW(CPU* c, uint32_t type, uint32_t src, int32_t len, uint32_t out)
{
	if (len < 0) { len = 0; while (guest::load<uint16_t>(src + 2 * len)) len++; len++; }
	for (int32_t i = 0; i < len; i++)
	{
		char16_t ch = guest::load<uint16_t>(src + 2 * i);
		uint16_t t = 0;
		if (type == 1)
		{
			t = ctype1(ch, ch >= 0x400 && ch <= 0x45f);
			if (ch >= 0x400 && ch <= 0x45f) t |= (toLowerW(ch) == ch) ? 2 : 1;
		}
		guest::store<uint16_t>(out + 2 * i, t);
	}
	SET(1);
}
IMP_STD(K, GetStringTypeA, 5) { stringTypeA(c, ARG(1), ARG(2), (int32_t)ARG(3), ARG(4)); }
IMP_STD(K, GetStringTypeExA, 5) { stringTypeA(c, ARG(1), ARG(2), (int32_t)ARG(3), ARG(4)); }
IMP_STD(K, GetStringTypeW, 4) { stringTypeW(c, ARG(0), ARG(1), (int32_t)ARG(2), ARG(3)); }
IMP_STD(K, GetStringTypeExW, 5) { stringTypeW(c, ARG(1), ARG(2), (int32_t)ARG(3), ARG(4)); }

// LCMapString(lcid, flags, src, srclen, dst, dstlen): LCMAP_LOWERCASE 0x100, LCMAP_UPPERCASE 0x200; others: copy
IMP_STD(K, LCMapStringA, 6)
{
	int32_t n = (int32_t)ARG(3);
	std::string s = n < 0 ? gstr(ARG(2)) + std::string(1, '\0') : gstrn(ARG(2), (uint32_t)n);
	if (n >= 0) s.resize((size_t)n, '\0');
	for (auto& ch : s) ch = (char)((ARG(1) & 0x100) ? toLower1251((unsigned char)ch) : (ARG(1) & 0x200) ? toUpper1251((unsigned char)ch) : (unsigned char)ch);
	if (!ARG(5)) { SET(s.size()); return; }
	if (s.size() > ARG(5)) { setLastError(122); SET(0); return; }
	memcpy(guest::host(ARG(4)), s.data(), s.size());
	SET(s.size());
}
IMP_STD(K, LCMapStringW, 6)
{
	int32_t n = (int32_t)ARG(3);
	std::u16string s = n < 0 ? gwstr(ARG(2)) + std::u16string(1, u'\0') : std::u16string((const char16_t*)guest::host(ARG(2)), (size_t)n);
	for (auto& ch : s) ch = (ARG(1) & 0x100) ? toLowerW(ch) : (ARG(1) & 0x200) ? toUpperW(ch) : ch;
	if (!ARG(5)) { SET(s.size()); return; }
	if (s.size() > ARG(5)) { setLastError(122); SET(0); return; }
	memcpy(guest::host(ARG(4)), s.data(), 2 * s.size());
	SET(s.size());
}
// CompareString(lcid, flags, s1, n1, s2, n2): NORM_IGNORECASE 1 -> CSTR_LESS_THAN 1 / EQUAL 2 / GREATER 3
IMP_STD(K, CompareStringA, 6)
{
	auto get = [&](uint32_t p, int32_t n) { std::string s = n < 0 ? gstr(p) : gstrn(p, (uint32_t)n); if (ARG(1) & 1) for (auto& ch : s) ch = (char)toLower1251((unsigned char)ch); return s; };
	std::string a = get(ARG(2), (int32_t)ARG(3)), b = get(ARG(4), (int32_t)ARG(5));
	int r = a.compare(b);
	SET(r < 0 ? 1 : r > 0 ? 3 : 2);
}
IMP_STD(K, CompareStringW, 6)
{
	auto get = [&](uint32_t p, int32_t n) { std::u16string s = n < 0 ? gwstr(p) : std::u16string((const char16_t*)guest::host(p), (size_t)n); if (ARG(1) & 1) for (auto& ch : s) ch = toLowerW(ch); return s; };
	std::u16string a = get(ARG(2), (int32_t)ARG(3)), b = get(ARG(4), (int32_t)ARG(5));
	int r = a.compare(b);
	SET(r < 0 ? 1 : r > 0 ? 3 : 2);
}

// ---- lstr*
IMP_STD(K, lstrlenA, 1) { SET(ARG(0) ? strlen((const char*)guest::host(ARG(0))) : 0); }
IMP_STD(K, lstrlenW, 1) { SET(ARG(0) ? gwstr(ARG(0)).size() : 0); }
IMP_STD(K, lstrcpyA, 2) { putStr(ARG(0), gstr(ARG(1))); SET(ARG(0)); }
IMP_STD(K, lstrcpynA, 3)
{
	uint32_t n = ARG(2);
	if (!n) { SET(ARG(0)); return; }
	std::string s = gstrn(ARG(1), n - 1);
	putStr(ARG(0), s);
	SET(ARG(0));
}
IMP_STD(K, lstrcpynW, 3)
{
	uint32_t n = ARG(2);
	if (!n) { SET(ARG(0)); return; }
	std::u16string s = gwstr(ARG(1));
	if (s.size() > n - 1) s.resize(n - 1);
	putWStr(ARG(0), s);
	SET(ARG(0));
}
IMP_STD(K, lstrcatA, 2) { putStr(ARG(0), gstr(ARG(0)) + gstr(ARG(1))); SET(ARG(0)); }
IMP_STD(K, lstrcmpA, 2) { int r = strcmp(gstr(ARG(0)).c_str(), gstr(ARG(1)).c_str()); SET((uint32_t)(r < 0 ? -1 : r > 0)); }
IMP_STD(K, lstrcmpiA, 2)
{
	std::string a = gstr(ARG(0)), b = gstr(ARG(1));
	for (auto& ch : a) ch = (char)toLower1251((unsigned char)ch);
	for (auto& ch : b) ch = (char)toLower1251((unsigned char)ch);
	int r = a.compare(b);
	SET((uint32_t)(r < 0 ? -1 : r > 0));
}
IMP_STD(K, lstrcmpW, 2) { int r = gwstr(ARG(0)).compare(gwstr(ARG(1))); SET((uint32_t)(r < 0 ? -1 : r > 0)); }
IMP_STD(K, lstrcmpiW, 2)
{
	std::u16string a = gwstr(ARG(0)), b = gwstr(ARG(1));
	for (auto& ch : a) ch = toLowerW(ch);
	for (auto& ch : b) ch = toLowerW(ch);
	int r = a.compare(b);
	SET((uint32_t)(r < 0 ? -1 : r > 0));
}

// ---- time
IMP_STD(K, GetSystemTime, 1)
{
	timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
	tm t; gmtime_r(&ts.tv_sec, &t);
	storeSystemTime(ARG(0), t, (uint32_t)(ts.tv_nsec / 1000000));
}
IMP_STD(K, SetLocalTime, 1) { SET(1); }
IMP_STD(K, SystemTimeToFileTime, 2) { tm t = loadSystemTime(ARG(0)); guest::store<uint64_t>(ARG(1), fileTimeOf(t, false) + guest::load<uint16_t>(ARG(0) + 14) * 10000ull); SET(1); }
IMP_STD(K, FileTimeToSystemTime, 2)
{
	uint64_t ft = guest::load<uint64_t>(ARG(0));
	time_t s = (time_t)((ft - 116444736000000000ull) / 10000000ull);
	tm t; gmtime_r(&s, &t);
	storeSystemTime(ARG(1), t, (uint32_t)((ft / 10000) % 1000));
	SET(1);
}
IMP_STD(K, FileTimeToLocalFileTime, 2)
{
	uint64_t ft = guest::load<uint64_t>(ARG(0));
	time_t s = (time_t)((ft - 116444736000000000ull) / 10000000ull);
	tm lt; localtime_r(&s, &lt);
	guest::store<uint64_t>(ARG(1), ft + (int64_t)lt.tm_gmtoff * 10000000ll);
	SET(1);
}
IMP_STD(K, LocalFileTimeToFileTime, 2)
{
	uint64_t ft = guest::load<uint64_t>(ARG(0));
	time_t s = (time_t)((ft - 116444736000000000ull) / 10000000ull);
	tm lt; localtime_r(&s, &lt);
	guest::store<uint64_t>(ARG(1), ft - (int64_t)lt.tm_gmtoff * 10000000ll);
	SET(1);
}

// ---- files and folders
IMP_STD(K, GetFileAttributesA, 1)
{
	struct stat st;
	std::string w = gstr(ARG(0)), hp = hostPath(w);
	bool isDir = false;
	int ex = fsc::exists(hp, isDir);
	if (ex == 1) { SET(isDir ? 0x10 : 0x80); return; }
	if (ex == 0 || stat(hp.c_str(), &st))
	{
		// a missing directory (no extension) is rarer and matters more (R_FileException_DirectoryNotFound)
		static int misses = 0, dirMisses = 0;
		size_t sl = w.find_last_of("\\/");
		bool dirLike = w.find('.', sl == std::string::npos ? 0 : sl) == std::string::npos;
		if (dirLike ? dirMisses++ < 200 : misses++ < 30) log("GetFileAttributesA: no %s'%s' -> '%s'", dirLike ? "directory " : "", ansiToUtf8(w).c_str(), hp.c_str());
		setLastError(2); SET(0xffffffffu); return;
	}
	SET(S_ISDIR(st.st_mode) ? 0x10 : 0x80);
}
IMP_STD(K, GetFileAttributesW, 1)
{
	struct stat st;
	std::string hp = hostPath(utf16to8(gwstr(ARG(0))));
	bool isDir = false;
	int ex = fsc::exists(hp, isDir);
	if (ex == 1) { SET(isDir ? 0x10 : 0x80); return; }
	if (ex == 0 || stat(hp.c_str(), &st)) { setLastError(2); SET(0xffffffffu); return; }
	SET(S_ISDIR(st.st_mode) ? 0x10 : 0x80);
}
IMP_STD(K, SetFileAttributesA, 2) { SET(1); }
IMP_STD(K, SetFileAttributesW, 2) { SET(1); }
IMP_STD(K, CreateDirectoryA, 2) { std::string h = hostPath(gstr(ARG(0))); fsc::changed(h); SET(mkdir(h.c_str(), 0777) == 0); }
IMP_STD(K, MoveFileA, 2) { std::string a = hostPath(gstr(ARG(0))), b = hostPath(gstr(ARG(1))); fsc::changed(a); fsc::changed(b); SET(rename(a.c_str(), b.c_str()) == 0); }
IMP_STD(K, SetCurrentDirectoryA, 1)
{
	bool ok = setCurrentDir(gstr(ARG(0)));
	log("SetCurrentDirectoryA(%s)%s -> %s", gstr(ARG(0)).c_str(), ok ? "" : " failed", currentDir().c_str());
	if (!ok) setLastError(3);   // ERROR_PATH_NOT_FOUND
	SET(ok);
}
IMP_STD(K, GetCurrentDirectoryW, 2) { auto d = utf8to16(currentDir()); if (d.size() + 1 > ARG(0)) { SET(d.size() + 1); return; } SET(putWStr(ARG(1), d)); }
IMP_STD(K, GetDriveTypeA, 1) { SET(3); }   // DRIVE_FIXED
IMP_STD(K, GetDriveTypeW, 1) { SET(3); }
IMP_STD(K, GetVolumeInformationA, 8)
{
	if (ARG(1)) putStr(ARG(1), "MAXPAYNE2");
	if (ARG(3)) guest::store<uint32_t>(ARG(3), 0x4d503230);
	if (ARG(4)) guest::store<uint32_t>(ARG(4), 255);
	if (ARG(5)) guest::store<uint32_t>(ARG(5), 0x3);
	if (ARG(6)) putStr(ARG(6), "NTFS");
	SET(1);
}
// full path: relative names are under the working directory C:\Max Payne 2
static std::string fullPath(const std::string& p) { return fullWinPath(p); }
IMP_STD(K, GetFullPathNameA, 4)
{
	std::string f = fullPath(gstr(ARG(0)));
	std::replace(f.begin(), f.end(), '/', '\\');
	if (f.size() + 1 > ARG(1)) { SET(f.size() + 1); return; }
	putStr(ARG(2), f);
	if (ARG(3)) { size_t k = f.find_last_of('\\'); guest::store<uint32_t>(ARG(3), ARG(2) + (uint32_t)(k == std::string::npos ? 0 : k + 1)); }
	SET(f.size());
}
IMP_STD(K, GetFullPathNameW, 4)
{
	std::string f = fullPath(utf16to8(gwstr(ARG(0))));
	std::replace(f.begin(), f.end(), '/', '\\');
	auto w = utf8to16(f);
	if (w.size() + 1 > ARG(1)) { SET(w.size() + 1); return; }
	putWStr(ARG(2), w);
	if (ARG(3)) { size_t k = w.find_last_of(u'\\'); guest::store<uint32_t>(ARG(3), ARG(2) + 2 * (uint32_t)(k == std::u16string::npos ? 0 : k + 1)); }
	SET(w.size());
}
IMP_STD(K, GetShortPathNameA, 3) { std::string s = gstr(ARG(0)); if (s.size() + 1 > ARG(2)) { SET(s.size() + 1); return; } putStr(ARG(1), s); SET(s.size()); }
IMP_STD(K, SearchPathA, 6)
{
	std::string name = gstr(ARG(1)) + (ARG(2) && gstr(ARG(1)).find('.') == std::string::npos ? gstr(ARG(2)) : "");
	std::string win = ARG(0) ? gstr(ARG(0)) + "\\" + name : fullPath(name);
	struct stat st;
	if (stat(hostPath(win).c_str(), &st)) { setLastError(2); SET(0); return; }
	if (win.size() + 1 > ARG(3)) { SET(win.size() + 1); return; }
	putStr(ARG(4), win);
	if (ARG(5)) guest::store<uint32_t>(ARG(5), ARG(4) + (uint32_t)win.find_last_of('\\') + 1);
	SET(win.size());
}
IMP_STD(K, LockFile, 5) { SET(1); }
IMP_STD(K, UnlockFile, 5) { SET(1); }

// ---- memory
IMP_STD(K, HeapValidate, 3) { SET(1); }
IMP_STD(K, HeapCompact, 2) { SET(1u << 20); }
IMP_STD(K, HeapWalk, 2) { setLastError(259); SET(0); }
IMP_STD(K, GlobalFlags, 1) { SET(0); }
IMP_STD(K, GlobalHandle, 1) { SET(ARG(0)); }
IMP_STD(K, LocalLock, 1) { SET(ARG(0)); }
IMP_STD(K, LocalUnlock, 1) { SET(0); }
IMP_STD(K, LocalReAlloc, 3) { SET(grealloc(ARG(0), ARG(1))); }

// ---- atoms (MFC registers window classes and properties with them)
namespace
{
std::mutex atomMu;
std::map<std::string, uint16_t> atomByName;   // lower-case name
std::map<uint16_t, std::string> atomName;
uint16_t nextAtom = 0xc000;
}
IMP_STD(K, GlobalAddAtomA, 1)
{
	if (ARG(0) < 0x10000) { SET(ARG(0)); return; }
	std::lock_guard<std::mutex> l(atomMu);
	std::string n = gstr(ARG(0)), k = lowerA(n);
	auto it = atomByName.find(k);
	if (it != atomByName.end()) { SET(it->second); return; }
	uint16_t a = nextAtom++;
	atomByName[k] = a; atomName[a] = n;
	SET(a);
}
IMP_STD(K, GlobalFindAtomA, 1)
{
	if (ARG(0) < 0x10000) { SET(ARG(0)); return; }
	std::lock_guard<std::mutex> l(atomMu);
	auto it = atomByName.find(lowerA(gstr(ARG(0))));
	SET(it == atomByName.end() ? 0 : it->second);
}
IMP_STD(K, GlobalDeleteAtom, 1) { SET(0); }
IMP_STD(K, GlobalGetAtomNameA, 3)
{
	std::lock_guard<std::mutex> l(atomMu);
	auto it = atomName.find((uint16_t)ARG(0));
	if (it == atomName.end() || !ARG(2)) { SET(0); return; }
	std::string s = it->second.substr(0, ARG(2) - 1);
	SET(putStr(ARG(1), s));
}

// ---- resources of the loaded modules (MFC: strings, dialogs, menus, accelerators)
// A resource handle is the guest address of its IMAGE_RESOURCE_DATA_ENTRY.
namespace
{
// one level of the resource directory: id (< 0x10000) or name; returns the entry's offset field or 0
uint32_t resLookup(uint32_t rsrc, uint32_t dir, uint32_t key)
{
	uint16_t nNamed = guest::load<uint16_t>(dir + 12), nId = guest::load<uint16_t>(dir + 14);
	uint32_t ent = dir + 16;
	std::u16string want;
	if (key >= 0x10000)
	{
		std::string k = gstr(key);
		if (!k.empty() && k[0] == '#') { key = (uint32_t)atoi(k.c_str() + 1); }
		else { for (char ch : k) want += (char16_t)toupper((unsigned char)ch); }
	}
	for (uint32_t i = 0; i < (uint32_t)nNamed + nId; i++, ent += 8)
	{
		uint32_t name = guest::load<uint32_t>(ent), off = guest::load<uint32_t>(ent + 4);
		if (key < 0x10000) { if (!(name & 0x80000000u) && (name & 0xffff) == key) return off; continue; }
		if (!(name & 0x80000000u)) continue;
		uint32_t s = rsrc + (name & 0x7fffffffu);
		uint16_t len = guest::load<uint16_t>(s);
		std::u16string nm;
		for (uint16_t k = 0; k < len; k++) nm += toUpperW(guest::load<uint16_t>(s + 2 + 2 * k));
		if (nm == want) return off;
	}
	return 0;
}
uint32_t findResource(uint32_t module, uint32_t type, uint32_t name, int lang)
{
	loader::Module* m = module ? loader::byHandle(module) : loader::find("MaxPayne2.exe");
	if (!m) return 0;
	uint32_t pe = m->base + guest::load<uint32_t>(m->base + 0x3c);
	uint32_t rva = guest::load<uint32_t>(pe + 24 + 96 + 2 * 8);
	if (!rva) return 0;
	uint32_t rsrc = m->base + rva;
	uint32_t o = resLookup(rsrc, rsrc, type);
	if (!o || !(o & 0x80000000u)) return 0;
	o = resLookup(rsrc, rsrc + (o & 0x7fffffffu), name);
	if (!o || !(o & 0x80000000u)) return 0;
	uint32_t langDir = rsrc + (o & 0x7fffffffu);
	uint32_t e = lang >= 0 ? resLookup(rsrc, langDir, (uint32_t)lang) : 0;
	if (!e) e = guest::load<uint32_t>(langDir + 16 + 4);   // first language
	if (e & 0x80000000u) return 0;
	return rsrc + e;
}
}
namespace rt
{
// for USER32 (LoadString, dialogs): the data of a resource, 0 when absent
uint32_t resourceData(uint32_t module, uint32_t type, uint32_t name, uint32_t* size)
{
	uint32_t de = findResource(module, type, name, -1);
	if (!de) return 0;
	loader::Module* m = module ? loader::byHandle(module) : loader::find("MaxPayne2.exe");
	if (size) *size = guest::load<uint32_t>(de + 4);
	return m->base + guest::load<uint32_t>(de);
}
}
IMP_STD(K, FindResourceA, 3) { SET(findResource(ARG(0), ARG(2), ARG(1), -1)); }
IMP_STD(K, FindResourceExA, 4) { SET(findResource(ARG(0), ARG(1), ARG(2), (int)ARG(3))); }
IMP_STD(K, LoadResource, 2)
{
	if (!ARG(1)) { SET(0); return; }
	loader::Module* m = ARG(0) ? loader::byHandle(ARG(0)) : loader::find("MaxPayne2.exe");
	if (!m) m = loader::byAddress(ARG(1));
	SET(m ? m->base + guest::load<uint32_t>(ARG(1)) : 0);
}
IMP_STD(K, LockResource, 1) { SET(ARG(0)); }
IMP_STD(K, SizeofResource, 2) { SET(ARG(1) ? guest::load<uint32_t>(ARG(1) + 4) : 0); }
IMP_STD(K, FreeResource, 1) { SET(0); }
IMP_STD(K, EnumResourceLanguagesA, 5) { SET(1); }

// ---- INI files (GetPrivateProfile*): small parser, files under the game or data folder
namespace
{
std::string iniPath(uint32_t file) { std::string f = file ? gstr(file) : "win.ini"; if (f.find('\\') == std::string::npos && f.find(':') == std::string::npos) f = "C:\\Windows\\" + f; return hostPath(f); }
bool iniGet(const std::string& path, const std::string& sec, const std::string& key, std::string& out)
{
	FILE* f = fopen(path.c_str(), "r");
	if (!f) return false;
	char line[1024];
	bool in = false;
	std::string ls = lowerA(sec), lk = lowerA(key);
	while (fgets(line, sizeof line, f))
	{
		std::string s = line;
		while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
		size_t b = s.find_first_not_of(" \t");
		if (b == std::string::npos) continue;
		s = s.substr(b);
		if (s[0] == '[') { size_t e = s.find(']'); in = lowerA(s.substr(1, e == std::string::npos ? std::string::npos : e - 1)) == ls; continue; }
		if (!in) continue;
		size_t eq = s.find('=');
		if (eq == std::string::npos) continue;
		std::string k = s.substr(0, eq);
		while (!k.empty() && k.back() == ' ') k.pop_back();
		if (lowerA(k) != lk) continue;
		out = s.substr(eq + 1);
		size_t vb = out.find_first_not_of(' ');
		out = vb == std::string::npos ? "" : out.substr(vb);
		fclose(f);
		return true;
	}
	fclose(f);
	return false;
}
}
IMP_STD(K, GetPrivateProfileStringA, 6)
{
	std::string v;
	if (!ARG(0) || !ARG(1) || !iniGet(iniPath(ARG(5)), gstr(ARG(0)), gstr(ARG(1)), v)) v = ARG(2) ? gstr(ARG(2)) : "";
	if (!ARG(4)) { SET(0); return; }
	if (v.size() > ARG(4) - 1) v.resize(ARG(4) - 1);
	SET(putStr(ARG(3), v));
}
IMP_STD(K, GetPrivateProfileIntA, 4)
{
	std::string v;
	SET(iniGet(iniPath(ARG(3)), gstr(ARG(0)), gstr(ARG(1)), v) ? (uint32_t)atoi(v.c_str()) : ARG(2));
}
IMP_STD(K, GetProfileIntA, 3) { SET(ARG(2)); }
IMP_STD(K, WritePrivateProfileStringA, 4) { log("WritePrivateProfileString [%s] %s (ignored)", ARG(0) ? gstr(ARG(0)).c_str() : "", ARG(1) ? gstr(ARG(1)).c_str() : ""); SET(1); }

// ---- messages
IMP_STD(K, FormatMessageA, 7)
{
	// FORMAT_MESSAGE_ALLOCATE_BUFFER 0x100: *lpBuffer = new string
	std::string s = "Error " + std::to_string(ARG(2));
	if (ARG(0) & 0x100) { uint32_t p = newStr(s); guest::store<uint32_t>(ARG(4), p); SET(s.size()); return; }
	if (!ARG(5)) { SET(0); return; }
	if (s.size() > ARG(5) - 1) s.resize(ARG(5) - 1);
	SET(putStr(ARG(4), s));
}

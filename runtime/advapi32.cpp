// ADVAPI32: the registry. Max Payne 2 keeps its settings under HKCU\Software\Remedy Entertainment\Max Payne 2.
// The registry lives in <data>/registry.reg (REGEDIT4-style text); on the first start it is seeded from the
// Settings.reg in the game folder (exported from the PC install), when there is one.
#include <map>
#include <mutex>
#include <sys/stat.h>
#include <vector>

#include "rt.h"

#define ADV "ADVAPI32.dll"
using namespace rt;

namespace
{
struct Value { uint32_t type = 1; std::vector<uint8_t> data; std::string name; };
struct Key { std::string path; std::map<std::string, Value> values; };   // values by lower-case name ("" = default)

std::mutex mu;
std::map<std::string, Key> keys;          // by lower-case full path ("hkey_current_user\software\...")
std::map<uint32_t, std::string> open;     // handle -> lower-case path
uint32_t nextH = 0x5e000010;
bool loaded = false;

std::string lower(std::string s) { for (auto& ch : s) ch = (char)tolower((unsigned char)ch); return s; }
std::string rootName(uint32_t h)
{
	switch (h)
	{
	case 0x80000000: return "HKEY_CLASSES_ROOT";
	case 0x80000001: return "HKEY_CURRENT_USER";
	case 0x80000002: return "HKEY_LOCAL_MACHINE";
	case 0x80000003: return "HKEY_USERS";
	}
	auto it = open.find(h);
	return it == open.end() ? "" : keys.count(it->second) ? keys[it->second].path : it->second;
}
std::string join(uint32_t h, const std::string& sub)
{
	std::string base = rootName(h);
	if (base.empty()) return "";
	std::string s = sub;
	for (auto& ch : s) if (ch == '/') ch = '\\';
	while (!s.empty() && s.back() == '\\') s.pop_back();
	while (!s.empty() && s[0] == '\\') s.erase(0, 1);
	return s.empty() ? base : base + "\\" + s;
}
Key& ensure(const std::string& path)
{
	// parents too, so that enumerations see them
	size_t k = 0;
	while ((k = path.find('\\', k + 1)) != std::string::npos)
	{
		std::string p = path.substr(0, k);
		if (!keys.count(lower(p))) keys[lower(p)].path = p;
	}
	Key& key = keys[lower(path)];
	if (key.path.empty()) key.path = path;
	return key;
}

std::string regFile() { return config.dataRoot + "/registry.reg"; }

// .reg text: [key], "name"=dword:0000000a, "name"="string", @=..., "name"=hex:01,02
void parse(const std::string& text)
{
	Key* cur = nullptr;
	size_t pos = 0;
	while (pos < text.size())
	{
		size_t e = text.find('\n', pos);
		std::string line = text.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
		pos = e == std::string::npos ? text.size() : e + 1;
		while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
		if (line.empty() || line[0] == ';') continue;
		if (line[0] == '[') { cur = &ensure(line.substr(1, line.size() - 2)); continue; }
		if (!cur) continue;
		std::string name;
		size_t i = 0;
		if (line[0] == '@') i = 1;
		else if (line[0] == '"')
		{
			for (i = 1; i < line.size() && line[i] != '"'; i++) { if (line[i] == '\\' && i + 1 < line.size()) i++; name += line[i]; }
			i++;
		}
		else continue;
		if (i >= line.size() || line[i] != '=') continue;
		std::string v = line.substr(i + 1);
		Value val;
		val.name = name;
		if (v.rfind("dword:", 0) == 0)
		{
			uint32_t d = (uint32_t)strtoul(v.c_str() + 6, nullptr, 16);
			val.type = 4;
			val.data.assign((uint8_t*)&d, (uint8_t*)&d + 4);
		}
		else if (v.size() >= 2 && v[0] == '"')
		{
			std::string s;
			for (size_t k = 1; k + 1 < v.size(); k++) { if (v[k] == '\\' && k + 2 < v.size()) k++; s += v[k]; }
			val.type = 1;
			val.data.assign(s.begin(), s.end());
			val.data.push_back(0);
		}
		else if (v.rfind("hex", 0) == 0)
		{
			size_t c = v.find(':');
			val.type = 3;
			if (v.size() > 4 && v[3] == '(') val.type = (uint32_t)strtoul(v.c_str() + 4, nullptr, 16);
			for (size_t k = c + 1; k < v.size();)
			{
				while (k < v.size() && !isxdigit((unsigned char)v[k])) k++;
				if (k + 1 >= v.size() + 1 || k >= v.size()) break;
				val.data.push_back((uint8_t)strtoul(v.substr(k, 2).c_str(), nullptr, 16));
				k += 2;
			}
		}
		else continue;
		cur->values[lower(name)] = val;
	}
}
// Windows 1251 text of a string value as UTF-8 for the .reg file is not needed: values stay bytes (cp1251)
void save()
{
	std::string o = "REGEDIT4\n\n";
	for (auto& [k, key] : keys)
	{
		o += "[" + key.path + "]\n";
		for (auto& [n, v] : key.values)
		{
			std::string nm = v.name.empty() ? "@" : "\"" + v.name + "\"";
			char b[16];
			if (v.type == 4 && v.data.size() >= 4) { uint32_t d; memcpy(&d, v.data.data(), 4); snprintf(b, sizeof b, "%08x", d); o += nm + "=dword:" + b + "\n"; }
			else if (v.type == 1) { std::string s(v.data.begin(), v.data.end()); while (!s.empty() && !s.back()) s.pop_back(); std::string esc; for (char ch : s) { if (ch == '"' || ch == '\\') esc += '\\'; esc += ch; } o += nm + "=\"" + esc + "\"\n"; }
			else
			{
				snprintf(b, sizeof b, "hex(%x):", v.type);
				o += nm + "=" + b;
				for (size_t i = 0; i < v.data.size(); i++) { snprintf(b, sizeof b, "%s%02x", i ? "," : "", v.data[i]); o += b; }
				o += "\n";
			}
		}
		o += "\n";
	}
	mkdir(config.dataRoot.c_str(), 0777);
	if (FILE* f = fopen(regFile().c_str(), "wb")) { fwrite(o.data(), 1, o.size(), f); fclose(f); }
}
std::string readText(const std::string& path)
{
	FILE* f = fopen(path.c_str(), "rb");
	if (!f) return "";
	std::string s;
	char buf[65536];
	size_t n;
	while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
	fclose(f);
	// UTF-16 LE (regedit 5 export): keep the low bytes (ASCII and the cp1251 text the game stores are not UTF-16 here)
	if (s.size() >= 2 && (uint8_t)s[0] == 0xff && (uint8_t)s[1] == 0xfe)
	{
		std::u16string w((const char16_t*)(s.data() + 2), (s.size() - 2) / 2);
		std::string o;
		for (char16_t ch : w) o += ch < 0x80 ? (char)ch : ch >= 0x410 && ch <= 0x44f ? (char)(0xc0 + ch - 0x410) : ch == 0x401 ? (char)0xa8 : ch == 0x451 ? (char)0xb8 : '?';
		return o;
	}
	return s;
}
void loadOnce()
{
	if (loaded) return;
	loaded = true;
	std::string t = readText(regFile());
	if (t.empty())
	{
		t = readText(hostPath("C:\\Max Payne 2\\Settings.reg"));
		if (!t.empty()) log("registry: seeded from the game folder's Settings.reg");
	}
	parse(t);
	// the launcher's resolution: the game has no setting for it on the phone (its start-up dialog is skipped)
	if (config.renderW && config.renderH)
	{
		Key& k = ensure("HKEY_CURRENT_USER\\Software\\Remedy Entertainment\\Max Payne 2\\Video Settings");
		auto dw = [&](const char* name, uint32_t d) { Value& v = k.values[lower(name)]; v.name = name; v.type = 4; v.data.assign((uint8_t*)&d, (uint8_t*)&d + 4); };
		dw("Display Width", config.renderW);
		dw("Display Height", config.renderH);
		log("registry: resolution %ux%u (from the launcher)", config.renderW, config.renderH);
	}
	log("registry: %zu keys", keys.size());
}

uint32_t openKey(uint32_t root, const std::string& sub, bool create, uint32_t out)
{
	std::lock_guard<std::mutex> l(mu);
	loadOnce();
	std::string p = join(root, sub);
	if (p.empty()) return 6;   // ERROR_INVALID_HANDLE
	if (!keys.count(lower(p)))
	{
		if (!create) return 2;   // ERROR_FILE_NOT_FOUND
		ensure(p);
		save();
	}
	uint32_t h = nextH;
	nextH += 4;
	open[h] = lower(p);
	if (out) guest::store<uint32_t>(out, h);
	return 0;
}
Key* keyOf(uint32_t h)
{
	auto it = open.find(h);
	if (it == open.end()) return nullptr;
	auto k = keys.find(it->second);
	return k == keys.end() ? nullptr : &k->second;
}
// value query shared by the A functions: (key, name, type*, data*, size*)
uint32_t query(Key* k, const std::string& name, uint32_t typeOut, uint32_t dataOut, uint32_t sizeOut)
{
	auto it = k->values.find(lower(name));
	if (it == k->values.end()) return 2;
	const Value& v = it->second;
	if (typeOut) guest::store<uint32_t>(typeOut, v.type);
	uint32_t cap = sizeOut ? guest::load<uint32_t>(sizeOut) : 0;
	if (sizeOut) guest::store<uint32_t>(sizeOut, (uint32_t)v.data.size());
	if (!dataOut) return 0;
	if (cap < v.data.size()) return 234;   // ERROR_MORE_DATA
	memcpy(guest::host(dataOut), v.data.data(), v.data.size());
	return 0;
}
void setValue(Key* k, const std::string& name, uint32_t type, uint32_t data, uint32_t size)
{
	Value& v = k->values[lower(name)];
	v.name = name;
	v.type = type;
	v.data.assign(guest::host(data), guest::host(data) + size);
	save();
}
}

IMP_ID(ADV, "RegOpenKeyA", RegOpenKeyA, 12) { SET(openKey(ARG(0), ARG(1) ? gstr(ARG(1)) : "", false, ARG(2))); }
IMP_ID(ADV, "RegOpenKeyExA", RegOpenKeyExA, 20) { SET(openKey(ARG(0), ARG(1) ? gstr(ARG(1)) : "", false, ARG(4))); }
IMP_ID(ADV, "RegCreateKeyA", RegCreateKeyA, 12) { SET(openKey(ARG(0), ARG(1) ? gstr(ARG(1)) : "", true, ARG(2))); }
IMP_ID(ADV, "RegCreateKeyExA", RegCreateKeyExA, 36)
{
	uint32_t r = openKey(ARG(0), ARG(1) ? gstr(ARG(1)) : "", true, ARG(7));
	if (ARG(8)) guest::store<uint32_t>(ARG(8), 2);   // REG_OPENED_EXISTING_KEY (close enough)
	SET(r);
}
IMP_ID(ADV, "RegCloseKey", RegCloseKey, 4) { std::lock_guard<std::mutex> l(mu); open.erase(ARG(0)); SET(0); }
IMP_ID(ADV, "RegQueryValueExA", RegQueryValueExA, 24)
{
	std::lock_guard<std::mutex> l(mu);
	Key* k = keyOf(ARG(0));
	if (!k) { SET(6); return; }
	SET(query(k, ARG(1) ? gstr(ARG(1)) : "", ARG(3), ARG(4), ARG(5)));
}
IMP_ID(ADV, "RegSetValueExA", RegSetValueExA, 24)
{
	std::lock_guard<std::mutex> l(mu);
	Key* k = keyOf(ARG(0));
	if (!k) { SET(6); return; }
	setValue(k, ARG(1) ? gstr(ARG(1)) : "", ARG(3), ARG(4), ARG(5));
	SET(0);
}
// RegSetValueA(key, subkey, REG_SZ, data, size): the default value of key\subkey
IMP_ID(ADV, "RegSetValueA", RegSetValueA, 20)
{
	uint32_t sub = 0;
	{
		std::lock_guard<std::mutex> l(mu);
		loadOnce();
		std::string p = join(ARG(0), ARG(1) ? gstr(ARG(1)) : "");
		if (p.empty()) { SET(6); return; }
		Key& k = ensure(p);
		std::string s = gstr(ARG(3));
		Value& v = k.values[""];
		v.type = 1;
		v.data.assign(s.begin(), s.end());
		v.data.push_back(0);
		save();
	}
	(void)sub;
	SET(0);
}
IMP_ID(ADV, "RegQueryValueA", RegQueryValueA, 16)
{
	std::lock_guard<std::mutex> l(mu);
	loadOnce();
	std::string p = join(ARG(0), ARG(1) ? gstr(ARG(1)) : "");
	auto it = keys.find(lower(p));
	if (it == keys.end()) { SET(2); return; }
	SET(query(&it->second, "", 0, ARG(2), ARG(3)));
}
IMP_ID(ADV, "RegDeleteValueA", RegDeleteValueA, 8)
{
	std::lock_guard<std::mutex> l(mu);
	Key* k = keyOf(ARG(0));
	if (!k) { SET(6); return; }
	SET(k->values.erase(lower(ARG(1) ? gstr(ARG(1)) : "")) ? (save(), 0u) : 2u);
}
IMP_ID(ADV, "RegDeleteKeyA", RegDeleteKeyA, 8)
{
	std::lock_guard<std::mutex> l(mu);
	loadOnce();
	std::string p = lower(join(ARG(0), ARG(1) ? gstr(ARG(1)) : ""));
	SET(keys.erase(p) ? (save(), 0u) : 2u);
}
// RegEnumKeyExA(key, index, name, nameLen*, reserved, class, classLen*, time*) / RegEnumKeyA(key, index, name, len)
static uint32_t enumKey(uint32_t h, uint32_t index, std::string& out)
{
	std::lock_guard<std::mutex> l(mu);
	auto it = open.find(h);
	std::string base = it != open.end() ? it->second : lower(rootName(h));
	if (base.empty()) return 6;
	uint32_t n = 0;
	for (auto& [k, key] : keys)
		if (k.size() > base.size() + 1 && k.compare(0, base.size(), base) == 0 && k[base.size()] == '\\' && k.find('\\', base.size() + 1) == std::string::npos)
			if (n++ == index) { out = key.path.substr(base.size() + 1); return 0; }
	return 259;   // ERROR_NO_MORE_ITEMS
}
IMP_ID(ADV, "RegEnumKeyA", RegEnumKeyA, 16)
{
	std::string n;
	uint32_t r = enumKey(ARG(0), ARG(1), n);
	if (!r) { if (n.size() + 1 > ARG(3)) { SET(234); return; } putStr(ARG(2), n); }
	SET(r);
}
IMP_ID(ADV, "RegEnumKeyExA", RegEnumKeyExA, 32)
{
	std::string n;
	uint32_t r = enumKey(ARG(0), ARG(1), n);
	if (!r) { if (n.size() + 1 > guest::load<uint32_t>(ARG(3))) { SET(234); return; } putStr(ARG(2), n); guest::store<uint32_t>(ARG(3), (uint32_t)n.size()); }
	SET(r);
}

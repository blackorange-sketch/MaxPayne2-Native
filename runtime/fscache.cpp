// Fast loading from the phone's shared storage. The game folder lives on /storage/emulated (FUSE), where every
// stat, open and directory read is a round trip to the media provider; the game makes tens of thousands of them
// while loading (a path resolution used to stat each component and read the whole directory when the case
// differed, e.g. "Weapons" vs "weapons"). Here, for paths inside the game folder:
//  - each directory is read once and kept (name, directory or not); lookups, existence checks and FindFirst use it;
//  - read-only files up to 64 MiB are read whole once and kept in an LRU cache (512 MiB), shared by every open.
// Writes made through the runtime (CreateFile for writing, delete, move, mkdir) invalidate what they touch.
#include <dirent.h>
#include <fcntl.h>
#include <list>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

#include "rt.h"

namespace fsc
{
namespace
{
struct Dir { bool ok = false; std::vector<Entry> entries; std::unordered_map<std::string, size_t> exact, lower; };
std::mutex mu;
std::unordered_map<std::string, std::shared_ptr<Dir>> dirs;

struct Content { std::shared_ptr<const std::vector<uint8_t>> data; struct stat st; std::list<std::string>::iterator lru; };
std::unordered_map<std::string, Content> files;
std::list<std::string> lru;   // most recent first
size_t cachedBytes = 0;
const size_t kBudget = 512u << 20, kMaxFile = 64u << 20;
std::atomic<uint64_t> hits{0}, loads{0}, dirReads{0};

bool inGame(const std::string& hp)
{
	const std::string& g = rt::config.gameRoot;
	return !g.empty() && (hp == g || (hp.size() > g.size() && hp.compare(0, g.size(), g) == 0 && hp[g.size()] == '/'));
}

std::shared_ptr<Dir> load(const std::string& path)
{
	auto d = std::make_shared<Dir>();
	if (DIR* h = opendir(path.c_str()))
	{
		d->ok = true;
		while (auto* e = readdir(h))
		{
			std::string n = e->d_name;
			if (n == "." || n == "..") continue;
			bool isDir = e->d_type == DT_DIR;
			if (e->d_type == DT_UNKNOWN || e->d_type == DT_LNK) { struct stat st; isDir = stat((path + "/" + n).c_str(), &st) == 0 && S_ISDIR(st.st_mode); }
			d->exact[n] = d->entries.size();
			d->lower.emplace(rt::foldName(n), d->entries.size());
			d->entries.push_back({n, isDir});
		}
		closedir(h);
	}
	dirReads++;
	return d;
}

std::shared_ptr<Dir> dirOf(const std::string& path)
{
	{
		std::lock_guard<std::mutex> l(mu);
		auto it = dirs.find(path);
		if (it != dirs.end()) return it->second;
	}
	auto d = load(path);   // outside the lock: FUSE can be slow
	std::lock_guard<std::mutex> l(mu);
	return dirs.emplace(path, d).first->second;
}

std::string parentOf(const std::string& p) { size_t k = p.rfind('/'); return k == std::string::npos || k == 0 ? "/" : p.substr(0, k); }
std::string nameOf(const std::string& p) { size_t k = p.rfind('/'); return k == std::string::npos ? p : p.substr(k + 1); }
}

bool list(const std::string& hostDir, std::vector<Entry>& out)
{
	if (!inGame(hostDir)) return false;
	auto d = dirOf(hostDir);
	if (d->ok) out = d->entries;
	return true;   // answered from the cache (empty when the directory does not exist)
}

bool child(const std::string& hostDir, const std::string& part, std::string& actual, bool& isDir)
{
	auto d = dirOf(hostDir);
	if (!d->ok) return false;
	size_t idx;
	auto it = d->exact.find(part);
	if (it != d->exact.end()) idx = it->second;
	else
	{
		auto l = d->lower.find(rt::foldName(part));
		if (l == d->lower.end()) return false;
		idx = l->second;
	}
	actual = d->entries[idx].name;
	isDir = d->entries[idx].dir;
	return true;
}

// Empty directories of the original archives did not survive the unpacked release: the game enters a folder
// named after each definition (database\projectiles\bloodpool_1 next to bloodpool_1.txt) and quits with
// R_FileException_DirectoryNotFound when it is missing. A missing name with such a definition file next to it
// counts as an empty directory.
static bool virtualDir(const std::shared_ptr<Dir>& parent, const std::string& name)
{
	if (name.empty() || name.find('.') != std::string::npos) return false;
	return parent->lower.count(rt::foldName(name + ".txt")) != 0;
}

int exists(const std::string& hp, bool& isDir)
{
	if (!inGame(hp)) return -1;
	if (hp == rt::config.gameRoot) { isDir = true; return 1; }
	auto d = dirOf(parentOf(hp));
	if (!d->ok) return 0;
	auto it = d->exact.find(nameOf(hp));
	if (it == d->exact.end())
	{
		if (!virtualDir(d, nameOf(hp))) return 0;
		static int n = 0;
		if (n++ < 20) rt::log("fscache: '%s' is missing, treated as an empty directory (its .txt is there)", hp.c_str());
		isDir = true;
		return 1;
	}
	isDir = d->entries[it->second].dir;
	return 1;
}

void changed(const std::string& hp)
{
	if (!inGame(hp)) return;
	std::lock_guard<std::mutex> l(mu);
	dirs.erase(parentOf(hp));
	dirs.erase(hp);
	auto it = files.find(hp);
	if (it != files.end()) { cachedBytes -= it->second.data->size(); lru.erase(it->second.lru); files.erase(it); }
}

std::shared_ptr<const std::vector<uint8_t>> content(const std::string& hp, struct stat& stOut)
{
	if (!inGame(hp)) return nullptr;
	{
		std::lock_guard<std::mutex> l(mu);
		auto it = files.find(hp);
		if (it != files.end())
		{
			lru.splice(lru.begin(), lru, it->second.lru);
			stOut = it->second.st;
			hits++;
			return it->second.data;
		}
	}
	int fd = open(hp.c_str(), O_RDONLY);
	if (fd < 0) return nullptr;
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (size_t)st.st_size > kMaxFile) { close(fd); return nullptr; }
	auto buf = std::make_shared<std::vector<uint8_t>>((size_t)st.st_size);
	size_t got = 0;
	while (got < buf->size()) { ssize_t n = read(fd, buf->data() + got, buf->size() - got); if (n <= 0) break; got += (size_t)n; }
	close(fd);
	if (got != buf->size()) return nullptr;
	loads++;
	stOut = st;
	std::lock_guard<std::mutex> l(mu);
	auto it = files.find(hp);
	if (it != files.end()) return it->second.data;
	lru.push_front(hp);
	files[hp] = {buf, st, lru.begin()};
	cachedBytes += buf->size();
	while (cachedBytes > kBudget && lru.size() > 1)
	{
		auto& victim = files[lru.back()];
		cachedBytes -= victim.data->size();   // open handles keep their copy alive through the shared pointer
		files.erase(lru.back());
		lru.pop_back();
	}
	return buf;
}

void stats(uint64_t& h, uint64_t& l, uint64_t& d, uint64_t& bytes) { h = hits; l = loads; d = dirReads; std::lock_guard<std::mutex> g(mu); bytes = cachedBytes; }
}

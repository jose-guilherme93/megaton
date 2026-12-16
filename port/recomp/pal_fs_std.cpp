// pal_fs backend over stdio and std::filesystem (native test host, node). See pal_fs.h.
#include "pal_fs.h"
#ifdef __SWITCH__
#include "pal.h"
#endif

#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>

#include <stdlib.h>

#include <string.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <cctype>
#include <new>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#define fseeko _fseeki64
#define ftello _ftelli64
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
static std::atomic<uint64_t> g_changes;   // writes, removes, renames, new folders (pal_fs_change_count)

namespace {
#ifndef _WIN32
// Windows file names are case-insensitive and the game spells them freely ("Data\\Textures", "DEADMONEY.NAM").
// A path that does not exist as spelled is resolved one component at a time against the directory's entries, ignoring
// case; directory listings are cached until something changes through this layer. A missing last component keeps its
// spelling (a file about to be created).
std::mutex g_ci_mx;
std::unordered_map<std::string, std::unordered_map<std::string, std::string>> g_ci_dirs;   // dir -> lower -> real
uint64_t g_ci_changes = ~0ull;
std::string lower(std::string s)
{
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
// True when the cached directory listings already show that `s` (slashes, any case) does not exist: some component
// is not in its parent's listing. The game probes for loose files under Data\ that live in the BSA archives (hundreds
// per session); on the Switch's SD card each probe cost a stat per path component, 20-60 ms in all. False = unknown.
bool ci_known_missing(const std::string& s)
{
    if (s.empty()) return false;
    std::lock_guard<std::mutex> lk(g_ci_mx);
    uint64_t now = g_changes.load();
    if (now != g_ci_changes) { g_ci_dirs.clear(); g_ci_changes = now; }
    std::string out = s[0] == '/' ? "/" : "";
    size_t i = s[0] == '/' ? 1 : 0;
    size_t dev = s.find(":/");
    if (dev != std::string::npos && s.find('/') == dev + 1) { out = s.substr(0, dev + 2); i = dev + 2; }
    while (i <= s.size())
    {
        size_t j = s.find('/', i);
        if (j == std::string::npos) j = s.size();
        std::string part = s.substr(i, j - i);
        i = j + 1;
        if (part.empty() || part == ".") continue;
        if (part == "..") return false;
        std::string dir = out.empty() ? "." : out;
        auto it = g_ci_dirs.find(dir);
        if (it == g_ci_dirs.end())
        {
            std::error_code ec;
            fs::directory_iterator di(fs::path(dir), ec);
            if (ec) return false;                   // not a readable directory: let stat decide
            auto& m = g_ci_dirs[dir];
            for (auto& e : di) m[lower(e.path().filename().string())] = e.path().filename().string();
            it = g_ci_dirs.find(dir);
        }
        auto hit = it->second.find(lower(part));
        if (hit == it->second.end()) return true;
        out = (out.empty() || out.back() == '/' ? out : out + "/") + hit->second;
    }
    return false;
}

// The resolved path per requested path (see the cache in ci_resolve below).
std::unordered_map<std::string, std::string> g_ci_resolved;

std::string ci_resolve_uncached(const std::string& s)
{
    struct stat st;
    if (s.empty() || !stat(s.c_str(), &st)) return s;
    std::lock_guard<std::mutex> lk(g_ci_mx);
    uint64_t now = g_changes.load();
    if (now != g_ci_changes) { g_ci_dirs.clear(); g_ci_changes = now; }
    std::string out = s[0] == '/' ? "/" : "";
    size_t i = s[0] == '/' ? 1 : 0;
    // a device prefix ("sdmc:/" on the Switch) is the root
    size_t dev = s.find(":/");
    if (dev != std::string::npos && s.find('/') == dev + 1) { out = s.substr(0, dev + 2); i = dev + 2; }
    while (i <= s.size())
    {
        size_t j = s.find('/', i);
        if (j == std::string::npos) j = s.size();
        std::string part = s.substr(i, j - i);
        i = j + 1;
        if (part.empty() || part == ".") continue;
        std::string dir = out.empty() ? "." : out;
        std::string cand = (out.empty() || out.back() == '/' ? out : out + "/") + part;
        if (part != ".." && stat(cand.c_str(), &st))
        {
            auto it = g_ci_dirs.find(dir);
            if (it == g_ci_dirs.end())
            {
                auto& m = g_ci_dirs[dir];
                std::error_code ec;
                for (auto& e : fs::directory_iterator(fs::path(dir), ec)) m[lower(e.path().filename().string())] = e.path().filename().string();
                it = g_ci_dirs.find(dir);
            }
            auto hit = it->second.find(lower(part));
            if (hit != it->second.end()) cand = (out.empty() || out.back() == '/' ? out : out + "/") + hit->second;
        }
        out = cand;
    }
    return out;
}

// Resolved-path cache: the game asks for the same paths over and over (archive lookups, shader and texture probes,
// save files) and a miss costs a stat per path component on the SD card (20-60 ms in all, measured). A write, remove,
// rename or new folder through this layer bumps g_changes, which drops the cache, so a stale answer cannot outlive the
// change. Bounded: cleared when it grows past 20k entries.
std::string ci_resolve(const std::string& s)
{
    if (s.empty()) return s;
    {
        std::lock_guard<std::mutex> lk(g_ci_mx);
        const uint64_t now = g_changes.load();
        if (now != g_ci_changes) { g_ci_dirs.clear(); g_ci_resolved.clear(); g_ci_changes = now; }
        auto it = g_ci_resolved.find(s);
        if (it != g_ci_resolved.end()) return it->second;
    }
    const std::string out = ci_resolve_uncached(s);
    std::lock_guard<std::mutex> lk(g_ci_mx);
    if (g_changes.load() == g_ci_changes)          // nothing changed while resolving: the answer is still valid
    {
        if (g_ci_resolved.size() >= 20000) g_ci_resolved.clear();
        g_ci_resolved.emplace(s, out);
    }
    return out;
}
#endif
std::string norm(const char* p)
{
    std::string s(p ? p : "");
#ifndef _WIN32
    for (char& c : s)
        if (c == '\\') c = '/';
    s = ci_resolve(s);
#endif
    return s;
}
} // namespace

uint64_t pal_fs_change_count() { return g_changes.load(); }
#ifdef __SWITCH__
// the console build's file trace (the first few hundred lines): failed opens and lookups, and every archive and
// settings file opened, with the path as the game gave it and as it was resolved on the card
void fs_trace(const char* what, const char* path, const std::string& real)
{
    static std::atomic<int> n{0};
    if (n.fetch_add(1) >= 400) return;
    char m[1200];
    snprintf(m, sizeof m, "[fs] %s \"%s\" -> \"%s\"\n", what, path ? path : "(null)", real.c_str());
    fnv_host_log(m);
}
bool fs_interesting(const std::string& p)
{
    std::string l = p;
    for (char& c : l) c = (char)tolower((unsigned char)c);
    auto ends = [&](const char* e) { size_t n = strlen(e); return l.size() >= n && !l.compare(l.size() - n, n, e); };
    return ends(".bsa") || ends(".ini") || ends(".esm") || ends(".xml");
}
#endif
// A .bsa is read by the game's archive streams in small sequential chunks (64 KB at a time), each one a synchronous
// ReadFile on the game's thread; on the Switch's SD card a single read occasionally takes 40-200 ms and shows up as a
// dropped frame. Keep a read-ahead window per open archive handle so one SD read serves several of those chunks.
// Other files (INI, saves, music) go straight to stdio as before.
struct PalFile
{
    FILE* f = nullptr;
    bool cacheable = false;
    std::mutex mx;
    int64_t pos = 0, size = 0;
    std::vector<unsigned char> cache;
    int64_t cache_off = -1;
    size_t cache_len = 0;
};

namespace {
bool bsa_name(const std::string& s)
{
    if (s.size() < 4) return false;
    const char* e = s.c_str() + s.size() - 4;
    return e[0] == '.' && (e[1] | 0x20) == 'b' && (e[2] | 0x20) == 's' && (e[3] | 0x20) == 'a';
}
size_t readahead_bytes()
{
    static const size_t v = [] {
        const char* e = getenv("FNV_BSA_READAHEAD_KB");
        int kb = e && *e ? atoi(e) : 512;
        if (kb < 0) kb = 0;
        if (kb > 4096) kb = 4096;
        return (size_t)kb * 1024;
    }();
    return v;
}
} // namespace

PalFile* pal_fs_open(const char* path, const char* mode)
{
    if (strpbrk(mode, "wa+")) ++g_changes;
    std::string real = norm(path);
    FILE* f = fopen(real.c_str(), mode);
#ifdef __SWITCH__
    if (!f)
    {
        const int e = errno;
        fs_trace(mode, path, real + " (failed: " + strerror(e) + ")");
    }
    else if (fs_interesting(real))
    {
        std::string extra = real;
        if (real.size() > 4)
        {
            std::string e = real.substr(real.size() - 4);
            for (char& c : e) c = (char)tolower((unsigned char)c);
            if (e == ".bsa")
            {
                struct stat st;
                if (!stat(real.c_str(), &st)) extra += " (" + std::to_string((long long)st.st_size) + " bytes)";
            }
        }
        fs_trace(mode, path, extra);
    }
#endif
    if (!f) return nullptr;
    PalFile* pf = new (std::nothrow) PalFile;
    if (!pf) { fclose(f); return nullptr; }
    pf->f = f;
    if (!strcmp(mode, "rb") && bsa_name(real) && readahead_bytes() >= 4096)
    {
        if (fseeko(f, 0, SEEK_END) == 0)
        {
            const int64_t sz = (int64_t)ftello(f);
            fseeko(f, 0, SEEK_SET);
            if (sz >= 0) { pf->size = sz; pf->pos = 0; pf->cacheable = true; }
        }
    }
    return pf;
}
size_t pal_fs_read(void* buf, size_t n, PalFile* p)
{
    std::lock_guard<std::mutex> lk(p->mx);
    if (!p->cacheable) return fread(buf, 1, n, p->f);
    if (n == 0 || p->pos < 0 || p->pos >= p->size) return 0;
    unsigned char* out = (unsigned char*)buf;
    const size_t chunk_cap = readahead_bytes();
    size_t done = 0;
    while (done < n && p->pos < p->size)
    {
        if (p->cache_off >= 0 && p->pos >= p->cache_off && p->pos < p->cache_off + (int64_t)p->cache_len)
        {
            const size_t at = (size_t)(p->pos - p->cache_off);
            size_t take = n - done;
            const size_t avail = p->cache_len - at;
            if (take > avail) take = avail;
            memcpy(out + done, p->cache.data() + at, take);
            p->pos += (int64_t)take;
            done += take;
            continue;
        }
        const size_t want = n - done;
        if (want >= chunk_cap)
        {
            if (fseeko(p->f, (off_t)p->pos, SEEK_SET) != 0) break;
            const size_t got = fread(out + done, 1, want, p->f);
            if (!got) break;
            p->pos += (int64_t)got;
            done += got;
            p->cache_off = -1;
            p->cache_len = 0;
            continue;
        }
        if (p->cache.size() < chunk_cap) p->cache.resize(chunk_cap);
        if (fseeko(p->f, (off_t)p->pos, SEEK_SET) != 0) break;
        const size_t got = fread(p->cache.data(), 1, p->cache.size(), p->f);
        if (!got) { p->cache_off = -1; p->cache_len = 0; break; }
        p->cache_off = p->pos;
        p->cache_len = got;
    }
    return done;
}
size_t pal_fs_write(const void* buf, size_t n, PalFile* p)
{
    std::lock_guard<std::mutex> lk(p->mx);
    ++g_changes;
    if (!p->cacheable) return fwrite(buf, 1, n, p->f);
    if (fseeko(p->f, (off_t)p->pos, SEEK_SET) != 0) return 0;
    const size_t got = fwrite(buf, 1, n, p->f);
    p->pos += (int64_t)got;
    if (p->pos > p->size) p->size = p->pos;
    p->cache_off = -1;
    p->cache_len = 0;
    return got;
}
int pal_fs_seek(PalFile* p, int64_t off, int whence)
{
    std::lock_guard<std::mutex> lk(p->mx);
    if (!p->cacheable) return fseeko(p->f, off, whence);
    const int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? p->pos : p->size;
    const int64_t np = base + off;
    if (np < 0) return -1;
    p->pos = np;
    return 0;
}
int64_t pal_fs_tell(PalFile* p)
{
    std::lock_guard<std::mutex> lk(p->mx);
    return p->cacheable ? p->pos : (int64_t)ftello(p->f);
}
void pal_fs_flush(PalFile* p)
{
    std::lock_guard<std::mutex> lk(p->mx);
    fflush(p->f);
}
void pal_fs_close(PalFile* p)
{
    fclose(p->f);
    delete p;
}
bool pal_fs_stat(const char* path, PalStat* st)
{
#ifdef _WIN32
    struct _stat64 s;
    if (_stat64(norm(path).c_str(), &s)) return false;
#else
    struct stat s;
    {
        std::string sl(path ? path : "");
        for (char& c : sl)
            if (c == '\\') c = '/';
        if (ci_known_missing(sl)) return false;
    }
    std::string real = norm(path);
    if (stat(real.c_str(), &s))
    {
#ifdef __SWITCH__
        fs_trace("missing", path, real);
#endif
        return false;
    }
#endif
    st->dir = (s.st_mode & S_IFMT) == S_IFDIR;
    st->size = (uint64_t)s.st_size;
    st->mtime = (int64_t)s.st_mtime;
    return true;
}
bool pal_fs_list(const char* dir, std::vector<std::string>& names)
{
    static const bool log = getenv("FNV_FS_LOG") != nullptr;   // timing of directory scans (native vs wasm)
    static const auto t0 = std::chrono::steady_clock::now();
    if (log)
        fprintf(stderr, "[fs] %.2f list %s%c", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), dir, 10);
    std::error_code ec;
    for (auto& e : fs::directory_iterator(fs::path(norm(dir)), ec)) names.push_back(e.path().filename().string());
#ifdef __SWITCH__
    fs_trace(ec ? "list failed" : "list", dir, norm(dir) + " (" + std::to_string(names.size()) + " entries)");
#endif
    return !ec;
}
bool pal_fs_mkdir(const char* path)
{
#ifdef _WIN32
    const bool ok = _mkdir(norm(path).c_str()) == 0;
#else
    const bool ok = mkdir(norm(path).c_str(), 0777) == 0;
#endif
    if (ok) ++g_changes;    // a new directory must drop the case-insensitive listing cache (ci_known_missing would
                            // otherwise keep reporting the new folder's contents as missing until some other write)
    return ok;
}
bool pal_fs_remove(const char* path) { ++g_changes; return remove(norm(path).c_str()) == 0; }
bool pal_fs_rename(const char* from, const char* to) { ++g_changes; return rename(norm(from).c_str(), norm(to).c_str()) == 0; }
bool pal_fs_copy(const char* from, const char* to, bool fail_if_exists)
{
    // plain stdio: std::filesystem::copy_file on the Switch creates the target without copying the contents
    const std::string src = norm(from), dst = norm(to);
    struct stat st;
    if (fail_if_exists && !stat(dst.c_str(), &st)) return false;
    FILE* in = fopen(src.c_str(), "rb");
    if (!in) return false;
    FILE* out = fopen(dst.c_str(), "wb");
    if (!out) { fclose(in); return false; }
    static char buf[1 << 16];
    static std::mutex mx;
    std::lock_guard<std::mutex> lk(mx);
    bool ok = true;
    for (size_t n; (n = fread(buf, 1, sizeof buf, in)) > 0;)
        if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
    if (ferror(in)) ok = false;
    fclose(in);
    if (fclose(out)) ok = false;
    ++g_changes;
#ifdef __SWITCH__
    fs_trace(ok ? "copied" : "copy failed", from, dst);
#endif
    if (!ok) remove(dst.c_str());
    return ok;
}
std::string pal_fs_resolve(const char* path) { return norm(path); }
void pal_fs_chdir(const char* path)
{
    std::error_code ec;
    fs::current_path(fs::path(norm(path)), ec);
#ifdef __SWITCH__
    char m[600];
    snprintf(m, sizeof m, "[fs] working folder %s (%s); now %s\n", path, ec ? ec.message().c_str() : "ok",
             fs::current_path(ec).string().c_str());
    fnv_host_log(m);
#endif
}
std::string pal_fs_cwd()
{
    std::error_code ec;
    return fs::current_path(ec).string();
}

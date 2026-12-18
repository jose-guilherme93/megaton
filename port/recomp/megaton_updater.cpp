// Megaton self-update for the Switch 1 NSP (see megaton_updater.h).
#include "megaton_updater.h"

#include <switch.h>
#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "pal.h"

#ifndef MEGATON_VERSION_TAG
#define MEGATON_VERSION_TAG "v0.2-alpha"
#endif

#define MEGATON_RELEASE_API "https://api.github.com/repos/jose-guilherme93/megaton/releases/latest"
#define MEGATON_ASSET_NAME "fo3.nsp"

extern void host_flush_log();                    // host_posix.cpp
bool host_window_request_exit(int code);         // host_window_switch.cpp

namespace {

std::mutex g_mx;
MegatonUpdateInfo g_info;
std::string g_dir;
std::string g_url;
uint64_t g_size = 0;            // the release asset's size (check, resume and final check)
uint64_t g_resume_from = 0;     // bytes already on the card, for the download progress
std::atomic<bool> g_busy{false};
bool g_net_init = false;

void ulog(const char* fmt, ...)
{
    char body[220];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    char line[240];
    snprintf(line, sizeof line, "[update] %s\n", body);
    fnv_host_log(line);
}

// Never does file I/O while g_mx is held: the renderer copies the snapshot every frame, and a log write to the SD card
// under the lock showed up as a stalled frame.
void set_info(int state, int progress, const char* latest, const char* message)
{
    char logmsg[200] = {};
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_info.state = state;
        g_info.progress = progress;
        if (latest) snprintf(g_info.latest, sizeof g_info.latest, "%s", latest);
        if (message)
        {
            snprintf(g_info.message, sizeof g_info.message, "%s", message);
            snprintf(logmsg, sizeof logmsg, "%s", message);
        }
    }
    if (logmsg[0]) ulog("%s", logmsg);
}

void set_progress(int state, int progress)
{
    std::lock_guard<std::mutex> lk(g_mx);
    if (g_info.state != state || g_info.progress != progress)
    {
        g_info.state = state;
        g_info.progress = progress;
    }
}

// ---- version comparison ----------------------------------------------------------------------------------------------
struct Version
{
    int num[4] = {0, 0, 0, 0};
    std::string suffix;
};

Version parse_version(const std::string& tag)
{
    Version v;
    size_t i = 0;
    while (i < tag.size() && (tag[i] == 'v' || tag[i] == 'V')) ++i;
    int part = 0;
    while (i < tag.size() && part < 4)
    {
        if (!isdigit((unsigned char)tag[i])) break;
        int n = 0;
        while (i < tag.size() && isdigit((unsigned char)tag[i])) n = n * 10 + (tag[i++] - '0');
        v.num[part++] = n;
        if (i < tag.size() && tag[i] == '.') ++i;
        else break;
    }
    while (i < tag.size() && (tag[i] == '-' || tag[i] == '_' || tag[i] == '+' || tag[i] == '.')) ++i;
    for (; i < tag.size(); ++i) v.suffix += (char)tolower((unsigned char)tag[i]);
    return v;
}

// >0 when a is newer than b
int compare_versions(const std::string& a, const std::string& b)
{
    const Version va = parse_version(a), vb = parse_version(b);
    for (int i = 0; i < 4; ++i)
        if (va.num[i] != vb.num[i]) return va.num[i] > vb.num[i] ? 1 : -1;
    if (va.suffix == vb.suffix) return 0;
    if (va.suffix.empty()) return 1;             // final release is newer than a pre-release
    if (vb.suffix.empty()) return -1;
    return va.suffix > vb.suffix ? 1 : -1;
}

// ---- tiny JSON field readers (GitHub's release object is well-formed and flat enough) --------------------------------
bool json_string(const std::string& json, size_t from, const char* key, std::string& out, size_t* end = nullptr)
{
    const std::string pat = std::string("\"") + key + "\"";
    size_t p = json.find(pat, from);
    if (p == std::string::npos) return false;
    p = json.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    p = json.find('"', p + 1);
    if (p == std::string::npos) return false;
    ++p;
    std::string s;
    while (p < json.size())
    {
        char c = json[p++];
        if (c == '"') break;
        if (c == '\\' && p < json.size())
        {
            char e = json[p++];
            if (e == 'n') c = '\n';
            else if (e == 'r') c = '\r';
            else if (e == 't') c = '\t';
            else if (e == 'u' && p + 4 <= json.size()) p += 4;   // tags/paths here are ASCII
            else c = e;
        }
        s += c;
    }
    out = s;
    if (end) *end = p;
    return true;
}

bool json_u64(const std::string& json, size_t from, const char* key, uint64_t& out)
{
    const std::string pat = std::string("\"") + key + "\"";
    size_t p = json.find(pat, from);
    if (p == std::string::npos) return false;
    p = json.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    ++p;
    while (p < json.size() && isspace((unsigned char)json[p])) ++p;
    if (p >= json.size() || !isdigit((unsigned char)json[p])) return false;
    out = strtoull(json.c_str() + p, nullptr, 10);
    return true;
}

bool parse_release(const std::string& json, std::string& tag, std::string& url, uint64_t& size)
{
    if (!json_string(json, 0, "tag_name", tag) || tag.empty()) return false;
    // The asset list has one browser_download_url per asset: take the one whose file name is fo3.nsp.
    size_t pos = 0;
    while (pos < json.size())
    {
        size_t val_end = 0;
        std::string u;
        if (!json_string(json, pos, "browser_download_url", u, &val_end)) break;
        pos = val_end;
        std::string path = u;
        const size_t q = path.find_first_of("?#");
        if (q != std::string::npos) path.resize(q);
        const size_t slash = path.find_last_of('/');
        const std::string file = slash == std::string::npos ? path : path.substr(slash + 1);
        if (file.size() == strlen(MEGATON_ASSET_NAME) &&
            strncasecmp(file.c_str(), MEGATON_ASSET_NAME, file.size()) == 0)
        {
            url = u;
            // size is usually after name and before browser_download_url; look in a window around the url
            const size_t start = val_end > 1200 ? val_end - 1200 : 0;
            const size_t finish = std::min(json.size(), val_end + 1200);
            const std::string window = json.substr(start, finish - start);
            uint64_t sz = 0;
            size = json_u64(window, 0, "size", sz) ? sz : 0;
            return true;
        }
    }
    return false;
}

size_t write_to_string(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    std::string* s = (std::string*)userdata;
    const size_t n = size * nmemb;
    if (s->size() + n > (1u << 20)) return 0;
    s->append(ptr, n);
    return n;
}

void ensure_network()
{
    if (g_net_init) return;
    const Result r = socketInitializeDefault();
    if (R_SUCCEEDED(r))
    {
        g_net_init = true;
        ulog("sockets ready");
    }
    else
    {
        ulog("socketInitializeDefault failed: %#x", r);
    }
}

// Is the console actually online? Wi-Fi can still be associating when the game boots; wait a little on the boot check,
// and report a clear message instead of a confusing DNS failure when the console is offline.
bool wait_online(int wait_ms)
{
    if (R_FAILED(nifmInitialize(NifmServiceType_User)))
    {
        ulog("nifmInitialize failed");
        return false;
    }
    bool online = false;
    const int steps = wait_ms > 0 ? wait_ms / 250 + 1 : 1;
    Result last = 0;
    NifmInternetConnectionStatus st = NifmInternetConnectionStatus_ConnectingUnknown1;
    NifmInternetConnectionType type = NifmInternetConnectionType_WiFi;
    u32 strength = 0;
    for (int i = 0; i < steps; ++i)
    {
        last = nifmGetInternetConnectionStatus(&type, &strength, &st);
        if (R_SUCCEEDED(last) && st == NifmInternetConnectionStatus_Connected)
        {
            online = true;
            break;
        }
        if (i + 1 < steps) usleep(250000);
    }
    nifmExit();
    if (online)
    {
        ulog("internet connected (%s, signal %u)", type == NifmInternetConnectionType_Ethernet ? "ethernet" : "wi-fi",
             (unsigned)strength);
    }
    else
    {
        ulog("console is offline: nifm status %#x (%d)", last, (int)st);
    }
    return online;
}

// ---- check for a new release -----------------------------------------------------------------------------------------
// update_check=0 in megaton.ini, or a development build (a -dev tag), never replaces itself with an official release.
bool update_check_enabled()
{
    if (strstr(MEGATON_VERSION_TAG, "-dev")) return false;
    std::string ini;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        ini = g_dir + "/megaton.ini";
    }
    FILE* f = fopen(ini.c_str(), "r");
    if (!f) return true;
    char line[160];
    uint32_t v = 1;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, " update_check = %u", &v) == 1) break;
    fclose(f);
    return v != 0;
}

void do_check(int wait_ms)
{
    struct BusyGuard
    {
        ~BusyGuard() { g_busy.store(false); }
    } busy_guard;
    if (!update_check_enabled())
    {
        set_info(MEGATON_UPDATE_IDLE, 0, nullptr, "update check off (development build or update_check=0)");
        return;
    }
    ulog("checking latest release");
    ensure_network();
    if (!wait_online(wait_ms))
    {
        set_info(MEGATON_UPDATE_ERROR, 0, nullptr, "no internet connection (connect wi-fi and retry)");
        return;
    }
    std::string body, tag, url;
    uint64_t size = 0;
    CURL* c = curl_easy_init();
    if (!c)
    {
        set_info(MEGATON_UPDATE_ERROR, 0, nullptr, "update check failed: curl init");
        return;
    }
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/vnd.github+json");
    headers = curl_slist_append(headers, "User-Agent: Megaton-Switch-Updater");
    curl_easy_setopt(c, CURLOPT_URL, MEGATON_RELEASE_API);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "Megaton-Switch-Updater");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_to_string);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
    const CURLcode res = curl_easy_perform(c);
    long http = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
    curl_slist_free_all(headers);
    curl_easy_cleanup(c);
    if (res != CURLE_OK || !parse_release(body, tag, url, size))
    {
        char m[160];
        snprintf(m, sizeof m, "update check failed: %s (http %ld)", curl_easy_strerror(res), http);
        set_info(MEGATON_UPDATE_ERROR, 0, nullptr, m);
        return;
    }
    const std::string current = MEGATON_VERSION_TAG;
    const bool newer = compare_versions(tag, current) > 0;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        snprintf(g_info.latest, sizeof g_info.latest, "%s", tag.c_str());
        g_url = url;
        g_size = size;
    }
    char m[160];
    if (newer)
    {
        snprintf(m, sizeof m, "new release %s (running %s, %llu bytes)", tag.c_str(), current.c_str(),
                 (unsigned long long)size);
        set_info(MEGATON_UPDATE_AVAILABLE, 0, tag.c_str(), m);
    }
    else
    {
        snprintf(m, sizeof m, "up to date: %s (latest %s)", current.c_str(), tag.c_str());
        set_info(MEGATON_UPDATE_UP_TO_DATE, 100, tag.c_str(), m);
    }
}

void check_thread(void* p)
{
    do_check((int)(intptr_t)p);
}

// ---- NSP parsing and NCM install -------------------------------------------------------------------------------------
struct PfsEntry
{
    std::string name;
    uint64_t offset = 0;                        // absolute offset in the NSP file
    uint64_t size = 0;
};

struct PfsFile
{
    uint32_t num_files = 0;
    std::vector<PfsEntry> entries;
};

bool parse_pfs0(FILE* f, uint64_t base, uint64_t limit, PfsFile& out)
{
    uint32_t hdr[4];
    if (fseeko(f, (off_t)base, SEEK_SET) != 0 || fread(hdr, 1, 16, f) != 16) return false;
    if (memcmp(hdr, "PFS0", 4) != 0) return false;
    const uint32_t n = hdr[1], st = hdr[2];
    if (n == 0 || n > 4096 || st > (1u << 20)) return false;
    std::vector<uint8_t> table((size_t)n * 24 + st);
    if (fread(table.data(), 1, table.size(), f) != table.size()) return false;
    const uint64_t data_base = base + 16 + table.size();
    out.num_files = n;
    out.entries.clear();
    for (uint32_t i = 0; i < n; ++i)
    {
        uint64_t off, sz;
        uint32_t name_off;
        memcpy(&off, table.data() + i * 24, 8);
        memcpy(&sz, table.data() + i * 24 + 8, 8);
        memcpy(&name_off, table.data() + i * 24 + 16, 4);
        if (name_off >= st) return false;
        const char* names = (const char*)table.data() + (size_t)n * 24;
        const char* nm = names + name_off;
        const size_t maxlen = st - name_off;
        const size_t len = strnlen(nm, maxlen);
        if (len == maxlen) return false;
        PfsEntry e;
        e.name.assign(nm, len);
        e.offset = data_base + off;
        e.size = sz;
        if (e.offset + e.size > limit || e.offset < base) return false;
        out.entries.push_back(e);
    }
    return true;
}

void parse_hex_id(const std::string& s, uint8_t* out16)
{
    for (int i = 0; i < 16; ++i)
    {
        char b[3] = {s[i * 2], s[i * 2 + 1], 0};
        out16[i] = (uint8_t)strtoul(b, nullptr, 16);
    }
}

std::string id_hex(const uint8_t* id16)
{
    char b[33];
    for (int i = 0; i < 16; ++i) snprintf(b + i * 2, 3, "%02x", id16[i]);
    b[32] = 0;
    return b;
}

const uint8_t kHeaderKekSrc[0x10] = {0x1F, 0x12, 0x91, 0x3A, 0x4A, 0xCB, 0xF0, 0x0D,
                                     0x4C, 0xDE, 0x3A, 0xF6, 0xD5, 0x23, 0x88, 0x2A};
const uint8_t kHeaderKeySrc[0x20] = {0x5A, 0x3E, 0xD8, 0x4F, 0xDE, 0xC0, 0xD8, 0x26, 0x31, 0xF7, 0xE2, 0x5D,
                                     0x19, 0x7B, 0xF5, 0xD0, 0x1C, 0x9B, 0x7B, 0xFA, 0xF6, 0x28, 0x18, 0x3D,
                                     0x71, 0xF6, 0x4D, 0x73, 0xF1, 0x50, 0xB9, 0xD2};
const uint8_t kKeyAreaAppSrc[0x10] = {0x7F, 0x59, 0x97, 0x1E, 0x62, 0x9F, 0x36, 0xA1,
                                      0x30, 0x98, 0x06, 0x6F, 0x21, 0x44, 0xC3, 0x0D};
const uint8_t kKeyAreaOceanSrc[0x10] = {0x32, 0x7D, 0x36, 0x08, 0x5A, 0xD1, 0x75, 0x8D,
                                        0xAB, 0x4E, 0x6F, 0xBA, 0xA5, 0x55, 0xD8, 0x82};
const uint8_t kKeyAreaSystemSrc[0x10] = {0x87, 0x45, 0xF1, 0xBB, 0xA6, 0xBE, 0x79, 0x64,
                                         0x7D, 0x04, 0x8B, 0xA6, 0x7B, 0x5F, 0xDA, 0x4A};

uint64_t rd_u64(const uint8_t* p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}
uint32_t rd_u32(const uint8_t* p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

// Reads the .cnmt file out of the CNMT NCA in the NSP (standard crypto, no ticket: the homebrew NSP layout).
bool read_cnmt(FILE* f, const PfsEntry& cnmt_nca, std::vector<uint8_t>& cnmt_out)
{
    if (cnmt_nca.size < 0xc00) return false;
    uint8_t hdr[0xc00];
    if (fseeko(f, (off_t)cnmt_nca.offset, SEEK_SET) != 0 || fread(hdr, 1, sizeof hdr, f) != sizeof hdr) return false;

    bool spl_ok = R_SUCCEEDED(splCryptoInitialize());
    if (!spl_ok) return false;
    struct SplGuard
    {
        ~SplGuard() { splCryptoExit(); }
    } spl_guard;

    uint8_t kek[0x20] = {}, header_key[0x20] = {};
    if (R_FAILED(splCryptoGenerateAesKek(kHeaderKekSrc, 0, 0, kek)) ||
        R_FAILED(splCryptoGenerateAesKey(kek, kHeaderKeySrc, header_key)) ||
        R_FAILED(splCryptoGenerateAesKey(kek, kHeaderKeySrc + 0x10, header_key + 0x10)))
        return false;

    Aes128XtsContext xts;
    aes128XtsContextCreate(&xts, header_key, header_key + 0x10, false);
    for (uint32_t s = 0; s < 6; ++s)
    {
        uint8_t* p = hdr + (size_t)s * 0x200;
        aes128XtsContextResetSector(&xts, s, true);
        aes128XtsDecrypt(&xts, p, p, 0x200);
    }
    if (memcmp(hdr + 0x200, "NCA3", 4) != 0) return false;

    const uint8_t kaek_index = hdr[0x207];
    const uint8_t key_gen = std::max(hdr[0x206], hdr[0x220]);
    const uint32_t start_sector = rd_u32(hdr + 0x240);
    const uint32_t end_sector = rd_u32(hdr + 0x244);
    if (end_sector <= start_sector) return false;

    const uint8_t* ka_src = kKeyAreaAppSrc;
    if (kaek_index == 1) ka_src = kKeyAreaOceanSrc;
    else if (kaek_index == 2) ka_src = kKeyAreaSystemSrc;
    uint8_t keak[0x10] = {}, section_key[0x10] = {};
    if (R_FAILED(splCryptoGenerateAesKek(ka_src, key_gen, 0, keak)) ||
        R_FAILED(splCryptoGenerateAesKey(keak, hdr + 0x320, section_key)))
        return false;

    const uint64_t section_start = (uint64_t)start_sector * 0x200;
    const uint64_t section_size = (uint64_t)(end_sector - start_sector) * 0x200;
    if (section_size == 0 || section_size > (4u << 20)) return false;
    const uint64_t pfs0_offset = rd_u64(hdr + 0x400 + 0x40);
    if (pfs0_offset >= section_size) return false;

    std::vector<uint8_t> section((size_t)section_size);
    if (fseeko(f, (off_t)(cnmt_nca.offset + section_start), SEEK_SET) != 0 ||
        fread(section.data(), 1, section.size(), f) != section.size())
        return false;

    const uint8_t crypt_type = hdr[0x400 + 4];
    if (crypt_type == 3)
    {
        const uint64_t ctr_num = rd_u64(hdr + 0x400 + 0x140);
        uint8_t ctr[16] = {};
        for (int i = 0; i < 8; ++i)
        {
            ctr[7 - i] = (uint8_t)(ctr_num >> (i * 8));
            ctr[15 - i] = (uint8_t)((section_start >> 4) >> (i * 8));
        }
        Aes128CtrContext ctr_ctx;
        aes128CtrContextCreate(&ctr_ctx, section_key, ctr);
        aes128CtrCrypt(&ctr_ctx, section.data(), section.data(), section.size());
    }
    else if (crypt_type != 1)
    {
        return false;                            // only plaintext and standard AES-CTR in homebrew NSPs
    }

    // The section holds a PFS0 (possibly preceded by its hash table): parse it from memory.
    const uint8_t* p = section.data() + pfs0_offset;
    const size_t avail = section.size() - (size_t)pfs0_offset;
    if (avail < 16 || memcmp(p, "PFS0", 4) != 0) return false;
    uint32_t h[4];
    memcpy(h, p, 16);
    const uint32_t n = h[1], st = h[2];
    if (n == 0 || n > 64 || st > (1u << 16)) return false;
    const size_t data_off = 16 + (size_t)n * 24 + st;
    if (data_off > avail) return false;
    for (uint32_t i = 0; i < n; ++i)
    {
        const uint8_t* e = p + 16 + (size_t)i * 24;
        const uint64_t off = rd_u64(e), sz = rd_u64(e + 8);
        const uint32_t no = rd_u32(e + 16);
        if (no >= st || data_off + off + sz > avail) return false;
        const char* nm = (const char*)p + 16 + (size_t)n * 24 + no;
        const size_t len = strnlen(nm, st - no);
        if (len > 4 && strcasecmp(nm + len - 5, ".cnmt") == 0)
        {
            cnmt_out.assign(p + data_off + off, p + data_off + off + sz);
            return !cnmt_out.empty();
        }
    }
    return false;
}

struct UpdateNca
{
    PfsEntry entry;
    NcmContentId id{};
    NcmPlaceHolderId ph{};
    bool placeholder_created = false;
    bool registered = false;
};

void set_content_size(NcmContentInfo& info, uint64_t size)
{
    info.size_low = (uint32_t)(size & 0xffffffffu);
    info.size_high = (uint8_t)((size >> 32) & 0xff);
}

void append_bytes(std::vector<uint8_t>& v, const void* p, size_t n)
{
    const size_t at = v.size();
    v.resize(at + n);
    memcpy(v.data() + at, p, n);
}

// Copies every NCA into NCM placeholders, registers them, writes the content meta and pushes the application record.
bool install_nsp(const std::string& path, std::string& err)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f)
    {
        err = "cannot open downloaded nsp";
        return false;
    }
    fseeko(f, 0, SEEK_END);
    const uint64_t file_size = (uint64_t)ftello(f);
    fseeko(f, 0, SEEK_SET);

    PfsFile pfs;
    if (!parse_pfs0(f, 0, file_size, pfs))
    {
        fclose(f);
        err = "invalid nsp header";
        return false;
    }
    const PfsEntry* cnmt_entry = nullptr;
    for (const PfsEntry& e : pfs.entries)
        if (e.name.size() > 9 && strcasecmp(e.name.c_str() + e.name.size() - 9, ".cnmt.nca") == 0)
        {
            cnmt_entry = &e;
            break;
        }
    if (!cnmt_entry)
    {
        fclose(f);
        err = "nsp has no cnmt nca";
        return false;
    }
    if (cnmt_entry->name.size() < 36)
    {
        fclose(f);
        err = "bad cnmt nca name";
        return false;
    }

    std::vector<uint8_t> cnmt;
    if (!read_cnmt(f, *cnmt_entry, cnmt))
    {
        fclose(f);
        err = "cannot read cnmt from nsp";
        return false;
    }

    // PackagedContentMetaHeader (0x20) + extended header + content_count * (hash[0x20] + NcmContentInfo[0x18])
    if (cnmt.size() < 0x20)
    {
        fclose(f);
        err = "truncated cnmt";
        return false;
    }
    const uint64_t title_id = rd_u64(cnmt.data());
    const uint32_t title_version = rd_u32(cnmt.data() + 8);
    const uint8_t meta_type = cnmt[0x0c];
    NcmContentMetaHeader meta_header{};
    memcpy(&meta_header, cnmt.data() + 0x0e, sizeof meta_header);
    const uint16_t ext_size = meta_header.extended_header_size;
    const uint16_t content_count = meta_header.content_count;
    if (ext_size > 0x400 || content_count > 64 ||
        0x20 + (size_t)ext_size + (size_t)content_count * sizeof(NcmPackagedContentInfo) > cnmt.size())
    {
        fclose(f);
        err = "bad cnmt layout";
        return false;
    }

    std::vector<uint8_t> extended(cnmt.begin() + 0x20, cnmt.begin() + 0x20 + ext_size);
    std::vector<NcmContentInfo> infos;
    std::vector<UpdateNca> ncas;
    {
        UpdateNca cn;
        cn.entry = *cnmt_entry;
        parse_hex_id(cn.entry.name.substr(0, 32), cn.id.c);
        ncas.push_back(cn);
    }
    for (uint16_t i = 0; i < content_count; ++i)
    {
        const uint8_t* p = cnmt.data() + 0x20 + ext_size + (size_t)i * sizeof(NcmPackagedContentInfo);
        NcmContentInfo info{};
        memcpy(&info, p + 0x20, sizeof info);
        if (info.content_type == NcmContentType_DeltaFragment) continue;
        const std::string want = id_hex(info.content_id.c);
        const PfsEntry* found = nullptr;
        for (const PfsEntry& e : pfs.entries)
        {
            if (e.name.size() >= 32 && strncasecmp(e.name.c_str(), want.c_str(), 32) == 0)
            {
                found = &e;
                break;
            }
        }
        if (!found)
        {
            fclose(f);
            err = "nsp is missing nca " + want;
            return false;
        }
        infos.push_back(info);
        UpdateNca un;
        un.entry = *found;
        un.id = info.content_id;
        ncas.push_back(un);
    }

    // NCM / NS setup
    if (R_FAILED(ncmInitialize()))
    {
        fclose(f);
        err = "ncmInitialize failed";
        return false;
    }
    NcmContentStorage cs{};
    NcmContentMetaDatabase db{};
    Service ns_app{};
    bool ns_ok = false, cs_ok = false, db_ok = false;
    bool ok = false;
    auto close_all = [&]() {
        for (UpdateNca& n : ncas)
        {
            if (n.placeholder_created && !n.registered) ncmContentStorageDeletePlaceHolder(&cs, &n.ph);
        }
        if (db_ok) ncmContentMetaDatabaseClose(&db);
        if (cs_ok) ncmContentStorageClose(&cs);
        if (ns_ok) serviceClose(&ns_app);
        if (ns_ok) nsExit();
        ncmExit();
        fclose(f);
    };
    if (R_FAILED(ncmOpenContentStorage(&cs, NcmStorageId_SdCard)))
    {
        err = "cannot open SD content storage";
        close_all();
        return false;
    }
    cs_ok = true;
    if (R_FAILED(ncmOpenContentMetaDatabase(&db, NcmStorageId_SdCard)))
    {
        err = "cannot open SD content meta database";
        close_all();
        return false;
    }
    db_ok = true;
    if (R_SUCCEEDED(nsInitialize()))
    {
        if (R_SUCCEEDED(nsGetApplicationManagerInterface(&ns_app)))
            ns_ok = true;
        else
            nsExit();
    }
    if (!ns_ok) err = "ns service unavailable";

    // 1. copy all NCAs into placeholders
    uint64_t total_bytes = 0;
    for (const UpdateNca& n : ncas) total_bytes += n.entry.size;
    uint64_t copied = 0;
    const size_t kChunk = 1u << 20;
    std::vector<uint8_t> buf(kChunk);
    for (UpdateNca& n : ncas)
    {
        // Already on the card (a past attempt registered it, or the same NCA is installed): keep it. Registering a
        // content id that exists fails, which is what stopped the update after a partial install.
        bool has = false;
        if (R_SUCCEEDED(ncmContentStorageHas(&cs, &has, &n.id)) && has)
        {
            n.registered = true;
            copied += n.entry.size;
            set_progress(MEGATON_UPDATE_INSTALLING, std::min(92, 75 + (int)(copied * 17 / (total_bytes ? total_bytes : 1))));
            continue;
        }
        Result rc = ncmContentStorageGeneratePlaceHolderId(&cs, &n.ph);
        if (R_FAILED(rc)) { err = "generate placeholder failed"; close_all(); return false; }
        rc = ncmContentStorageCreatePlaceHolder(&cs, &n.id, &n.ph, (s64)n.entry.size);
        if (R_FAILED(rc)) { err = "create placeholder failed"; close_all(); return false; }
        n.placeholder_created = true;
        if (fseeko(f, (off_t)n.entry.offset, SEEK_SET) != 0) { err = "seek nsp failed"; close_all(); return false; }
        uint64_t left = n.entry.size, off = 0;
        while (left)
        {
            const size_t want = (size_t)std::min<uint64_t>(left, kChunk);
            if (fread(buf.data(), 1, want, f) != want) { err = "read nsp failed"; close_all(); return false; }
            rc = ncmContentStorageWritePlaceHolder(&cs, &n.ph, off, buf.data(), want);
            if (R_FAILED(rc)) { err = "write placeholder failed"; close_all(); return false; }
            off += want;
            left -= want;
            copied += want;
            const int pct = 75 + (int)(copied * 17 / (total_bytes ? total_bytes : 1));
            set_progress(MEGATON_UPDATE_INSTALLING, std::min(pct, 92));
        }
        rc = ncmContentStorageFlushPlaceHolder(&cs);
        if (R_FAILED(rc)) { err = "flush placeholder failed"; close_all(); return false; }
    }

    // 2. register every NCA
    for (size_t i = 0; i < ncas.size(); ++i)
    {
        UpdateNca& n = ncas[i];
        if (n.registered) continue;
        const Result rc = ncmContentStorageRegister(&cs, &n.id, &n.ph);
        if (R_FAILED(rc))
        {
            bool has = false;               // a concurrent/earlier install may have put it there
            if (R_SUCCEEDED(ncmContentStorageHas(&cs, &has, &n.id)) && has) { n.registered = true; continue; }
            char b[96];
            snprintf(b, sizeof b, "register nca failed: %#x (nca %u)", rc, (unsigned)i);
            err = b;
            close_all();
            return false;
        }
        n.registered = true;
    }
    set_progress(MEGATON_UPDATE_INSTALLING, 93);
    {
        char m[160];
        snprintf(m, sizeof m, "installed %u ncas (%llu bytes), title %016llx type %#x version %u", (unsigned)ncas.size(),
                 (unsigned long long)total_bytes, (unsigned long long)title_id, (unsigned)meta_type, title_version);
        fnv_host_log("[update] ");
        fnv_host_log(m);
        fnv_host_log("\n");
    }

    // 3. collect and remove old meta entries for this title (same title id / meta type)
    std::vector<NcmContentId> old_ids;
    {
        s32 total = 0, written = 0;
        NcmContentMetaKey tmp[1];
        ncmContentMetaDatabaseList(&db, &total, &written, tmp, 1, (NcmContentMetaType)meta_type, title_id, title_id,
                                   title_id, NcmContentInstallType_Full);
        if (total > 0 && total < 64)
        {
            std::vector<NcmContentMetaKey> keys((size_t)total);
            ncmContentMetaDatabaseList(&db, &total, &written, keys.data(), (s32)keys.size(),
                                       (NcmContentMetaType)meta_type, title_id, title_id, title_id,
                                       NcmContentInstallType_Full);
            keys.resize((size_t)written);
            for (const NcmContentMetaKey& k : keys)
            {
                std::vector<uint8_t> stored(0x400);
                u64 out_size = 0;
                Result grc = ncmContentMetaDatabaseGet(&db, &k, &out_size, stored.data(), stored.size());
                if (R_SUCCEEDED(grc) && out_size >= sizeof(NcmContentMetaHeader))
                {
                    NcmContentMetaHeader h{};
                    memcpy(&h, stored.data(), sizeof h);
                    if (h.content_count <= 64)
                    {
                        std::vector<NcmContentInfo> old((size_t)h.content_count);
                        s32 got = 0;
                        if (R_SUCCEEDED(
                                ncmContentMetaDatabaseListContentInfo(&db, &got, old.data(), (s32)old.size(), &k, 0)))
                            for (s32 i = 0; i < got; ++i) old_ids.push_back(old[(size_t)i].content_id);
                    }
                }
                ncmContentMetaDatabaseRemove(&db, &k);
            }
            ncmContentMetaDatabaseCommit(&db);
        }
    }

    // 4. write the content meta record
    NcmContentMetaKey key{};
    key.id = title_id;
    key.version = title_version;
    key.type = meta_type;
    key.install_type = NcmContentInstallType_Full;
    NcmContentMetaHeader mh = meta_header;
    mh.content_count = (uint16_t)(infos.size() + 1);
    mh.storage_id = 0;
    NcmContentInfo cnmt_info{};
    cnmt_info.content_id = ncas[0].id;
    cnmt_info.attr = 0;
    cnmt_info.content_type = NcmContentType_Meta;
    cnmt_info.id_offset = 0;
    set_content_size(cnmt_info, ncas[0].entry.size);

    std::vector<uint8_t> meta;
    append_bytes(meta, &mh, sizeof mh);
    append_bytes(meta, extended.data(), extended.size());
    append_bytes(meta, &cnmt_info, sizeof cnmt_info);
    for (const NcmContentInfo& info : infos) append_bytes(meta, &info, sizeof info);
    Result rc = ncmContentMetaDatabaseSet(&db, &key, meta.data(), meta.size());
    if (R_FAILED(rc))
    {
        char m[64];
        snprintf(m, sizeof m, "meta set failed: %#x", rc);
        err = m;
        close_all();
        return false;
    }
    rc = ncmContentMetaDatabaseCommit(&db);
    if (R_FAILED(rc))
    {
        char m[64];
        snprintf(m, sizeof m, "meta commit failed: %#x", rc);
        err = m;
        close_all();
        return false;
    }
    set_progress(MEGATON_UPDATE_INSTALLING, 97);

    // 5. tell NS the application is installed (and its launch version)
    if (ns_ok)
    {
        struct ContentStorageRecord
        {
            NcmContentMetaKey key;
            u8 storage_id;
            u8 padding[7];
        } rec{};
        static_assert(sizeof(ContentStorageRecord) == 0x18, "record size");
        rec.key = key;
        rec.storage_id = NcmStorageId_SdCard;
        struct
        {
            u8 last_modified_event;
            u8 padding[7];
            u64 tid;
        } in = {3 /* Installed */, {0}, title_id};
        rc = serviceDispatchIn(&ns_app, 16, in,
                               .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                               .buffers = {{&rec, sizeof rec}});
        if (R_FAILED(rc))
        {
            char m[64];
            snprintf(m, sizeof m, "application record failed: %#x", rc);
            err = m;
            close_all();
            return false;
        }
        if (R_SUCCEEDED(avmInitialize()))
        {
            avmPushLaunchVersion(title_id, title_version);
            avmExit();
        }
    }
    else
    {
        err = "ns service unavailable";
        close_all();
        return false;
    }

    // 6. remove the old NCAs that this build no longer uses (ignore errors: the old app may still have them open)
    for (const NcmContentId& old : old_ids)
    {
        bool keep = false;
        for (const UpdateNca& n : ncas)
            if (memcmp(&old, &n.id, sizeof old) == 0) { keep = true; break; }
        if (!keep) ncmContentStorageDelete(&cs, &old);
    }
    set_progress(MEGATON_UPDATE_INSTALLING, 100);
    ok = true;
    close_all();
    return ok;
}

// ---- download + install thread ----------------------------------------------------------------------------------------
size_t write_to_file(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    FILE* f = (FILE*)userdata;
    return fwrite(ptr, size, nmemb, f);
}

int download_progress_cb(void* userdata, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t)
{
    (void)userdata;
    if (dltotal > 0)
    {
        // a resumed transfer reports only what is left: add what is already on the card. The download has its own
        // 0-100 bar; the install starts a second one (the banner restarts the bar when the phase changes).
        const uint64_t total = g_resume_from + (uint64_t)dltotal, done = g_resume_from + (uint64_t)dlnow;
        int pct = total ? (int)(done * 100 / total) : 0;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        set_progress(MEGATON_UPDATE_DOWNLOADING, pct);
    }
    return 0;
}

bool mkdir_p(const std::string& dir)
{
    mkdir(dir.c_str(), 0777);
    return true;
}

void install_thread(void*)
{
    struct BusyGuard
    {
        ~BusyGuard() { g_busy.store(false); }
    } busy_guard;
    // keep the console awake while downloading/installing (same trick the homebrew installers use)
    struct PlaybackGuard
    {
        PlaybackGuard() { appletSetMediaPlaybackState(true); }
        ~PlaybackGuard() { appletSetMediaPlaybackState(false); }
    } playback_guard;
    std::string url, tag;
    uint64_t expected = 0;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        url = g_url;
        tag = g_info.latest;
        expected = g_size;
    }
    const std::string updir = g_dir + "/update";
    const std::string final_path = updir + "/fo3.nsp";
    const std::string part_path = final_path + ".part";
    mkdir_p(updir);

    auto file_size = [](const std::string& path) -> uint64_t {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return 0;
        fseeko(f, 0, SEEK_END);
        const uint64_t n = (uint64_t)ftello(f);
        fclose(f);
        return n;
    };
    auto valid_nsp = [](const std::string& path, uint64_t* size) -> bool {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return false;
        fseeko(f, 0, SEEK_END);
        *size = (uint64_t)ftello(f);
        fseeko(f, 0, SEEK_SET);
        char magic[4] = {};
        const bool ok = fread(magic, 1, 4, f) == 4 && !memcmp(magic, "PFS0", 4);
        fclose(f);
        return ok && *size >= (1u << 20);
    };

    // A finished download from a past attempt is installed directly; a complete .part is promoted to it.
    uint64_t nsp_size = 0;
    bool have_nsp = valid_nsp(final_path, &nsp_size) && (!expected || nsp_size == expected);
    if (!have_nsp && valid_nsp(part_path, &nsp_size) && expected && nsp_size == expected)
    {
        remove(final_path.c_str());
        have_nsp = rename(part_path.c_str(), final_path.c_str()) == 0;
    }
    if (!have_nsp && file_size(final_path)) remove(final_path.c_str());

    if (!have_nsp)
    {
        uint64_t have = file_size(part_path);
        if (expected && have >= expected) { remove(part_path.c_str()); have = 0; }
        g_resume_from = have;
        if (have) ulog("resuming the update download at %llu bytes", (unsigned long long)have);
        set_info(MEGATON_UPDATE_DOWNLOADING, expected ? (int)(have * 100 / expected) : 0, nullptr,
                 have ? "resuming update download" : "downloading update nsp");
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            CURL* c = curl_easy_init();
            if (!c) { set_info(MEGATON_UPDATE_ERROR, 0, nullptr, "download failed: curl init"); g_busy = false; return; }
            FILE* out = fopen(part_path.c_str(), have ? "ab" : "wb");
            if (!out)
            {
                curl_easy_cleanup(c);
                set_info(MEGATON_UPDATE_ERROR, 0, nullptr, "download failed: cannot write to SD card");
                g_busy = false;
                return;
            }
            curl_easy_setopt(c, CURLOPT_URL, url.c_str());
            curl_easy_setopt(c, CURLOPT_USERAGENT, "Megaton-Switch-Updater");
            curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
            curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
            curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
            curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_to_file);
            curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
            curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, download_progress_cb);
            if (have) curl_easy_setopt(c, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)have);
            const CURLcode res = curl_easy_perform(c);
            long http = 0;
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
            curl_easy_cleanup(c);
            fflush(out);
            fclose(out);
            if (res == CURLE_OK && (!expected || file_size(part_path) == expected)) break;
            // a server that ignores the range answers 200 with the whole file: the partial data is then wrong
            if (have && http == 200) { remove(part_path.c_str()); have = 0; }
            else have = file_size(part_path);
            g_resume_from = have;
            char m[160];
            snprintf(m, sizeof m, "download attempt %d failed: %s (http %ld, %llu bytes kept)", attempt + 1,
                     curl_easy_strerror(res), http, (unsigned long long)have);
            ulog("%s", m);
            set_info(MEGATON_UPDATE_DOWNLOADING, expected ? (int)(have * 100 / expected) : 0, nullptr, m);
            if (attempt == 2)
            {
                set_info(MEGATON_UPDATE_ERROR, 0, nullptr, "download failed; A retries from where it stopped");
                g_busy = false;
                return;
            }
        }
        // sanity: must be a PFS0 NSP of the expected size
        uint64_t sz = 0;
        if (!valid_nsp(part_path, &sz) || (expected && sz != expected))
        {
            set_info(MEGATON_UPDATE_ERROR, 0, nullptr, "download is not a valid Megaton nsp; A retries");
            g_busy = false;
            return;
        }
        remove(final_path.c_str());
        if (rename(part_path.c_str(), final_path.c_str()) != 0)
        {
            set_info(MEGATON_UPDATE_ERROR, 0, nullptr, "cannot save update nsp on SD card");
            g_busy = false;
            return;
        }
    }
    g_resume_from = 0;
    set_progress(MEGATON_UPDATE_INSTALLING, 0);      // a second bar: the download one is done
    ulog("download complete; installing nsp");

    std::string err;
    if (!install_nsp(final_path, err))
    {
        char m[160];
        snprintf(m, sizeof m, "install failed: %s", err.c_str());
        set_info(MEGATON_UPDATE_ERROR, 0, nullptr, m);
        return;
    }
    remove(final_path.c_str());
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_info.progress = 100;
        g_info.state = MEGATON_UPDATE_DONE;
        snprintf(g_info.latest, sizeof g_info.latest, "%s", tag.c_str());
        snprintf(g_info.message, sizeof g_info.message, "update %s installed; relaunch to apply", tag.c_str());
    }
    ulog("update %s installed; waiting for restart", tag.c_str());
}

void start_check(int wait_ms)
{
    if (g_busy.exchange(true)) return;
    set_info(MEGATON_UPDATE_CHECKING, 0, nullptr, nullptr);
    if (!fnv_host_spawn_stack(check_thread, (void*)(intptr_t)wait_ms, 1u << 20))
    {
        set_info(MEGATON_UPDATE_ERROR, 0, nullptr, "cannot start update check thread");
        g_busy.store(false);
    }
}

void start_install()
{
    if (g_busy.exchange(true)) return;
    set_info(MEGATON_UPDATE_DOWNLOADING, 0, nullptr, "starting update download");
    if (!fnv_host_spawn_stack(install_thread, nullptr, 2u << 20))
    {
        set_info(MEGATON_UPDATE_ERROR, 0, nullptr, "cannot start update thread");
        g_busy.store(false);
    }
}

void restart_system()
{
    // Relaunch only Megaton, never the console: application id 0 is this application. The applet manager starts
    // the new instance once this one has exited (the installed NSP is what it launches).
    fnv_host_log("[update] relaunching Megaton to apply the update (no console reboot)\n");
    host_flush_log();
    const Result r = appletRequestLaunchApplication(0, nullptr);
    if (R_FAILED(r))
        fnv_host_log("[update] relaunch request failed; closing to the home menu instead\n");
    host_window_request_exit(0);
}

} // namespace

const char* megaton_update_version()
{
    return MEGATON_VERSION_TAG;
}

void megaton_update_init(const char* game_dir)
{
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_dir = game_dir ? game_dir : "";
    }
    ensure_network();
    curl_global_init(CURL_GLOBAL_DEFAULT);
    start_check(6000);
}

void megaton_update_action()
{
    int st;
    std::string dir;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        st = g_info.state;
        dir = g_dir;
    }
    if (st == MEGATON_UPDATE_DONE) restart_system();
    else if (st == MEGATON_UPDATE_AVAILABLE) start_install();
    else if (st == MEGATON_UPDATE_ERROR)
    {
        // a finished download from the failed attempt is still on the card: retry the install, not the download
        FILE* f = fopen((dir + "/update/fo3.nsp").c_str(), "rb");
        bool have = false;
        if (f)
        {
            fseeko(f, 0, SEEK_END);
            have = ftello(f) >= (1 << 20);
            fclose(f);
        }
        if (have) start_install();
        else start_check(0);
    }
    else
        start_check(0);
}

void megaton_update_get(MegatonUpdateInfo* out)
{
    if (!out) return;
    std::lock_guard<std::mutex> lk(g_mx);
    *out = g_info;
}

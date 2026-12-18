// FO3 port: MemoryManager::Allocate / Deallocate / Size (0x0086b930 / 0x0086ba60 / 0x0086b8c0, singleton
// g_memoryManager 0x01090a78) -> the host heap, with a use-after-free detector. Ported from fnv-native's
// hook/hook_memmgr.cpp (FNV 0x00aa3e40 / 0x00aa4060 / 0x00aa44c0), which ended FNV's random corrupt-object crashes on
// the Switch: the game's own lifted allocator misbehaves on this platform layer (exact reason not known), and with it
// replaced FNV ran 13.5 minutes and 3 saves with no crash where every earlier run crashed within 1-2 minutes.
//
// Linked through tools/recomp.py NATIVE_FUNCS: the lifted bodies stay as fo_XXXXXXXX (fallback for pointers that are
// not ours, and for FNV_MEMMGR_OFF=1), these f_XXXXXXXX take every direct call and the dispatch table.
// Reallocate (0x0086bae0: Size, Allocate, memmove, Deallocate; realloc() when Size is 0) and the debug-argument
// variants (0x0086ba50 -> Allocate, 0x0086bb50) are built on these three, so they follow.
// Conventions (checked in the exe): all three are thiscall, ret 4; when the manager is not set up yet (byte [this] = 0)
// the originals use the CRT (malloc 0x00c063f5, free 0x00c064b8, _msize 0x00c067da).
//
// Block layout: [size][tag][alloc site 1][alloc site 2][free site 1][free site 2][0][0] then the user bytes.
// A freed block (<= 16 KB) is filled with the address of a trap page (whose words all point at itself) and held in a
// 32 MB quarantine; on leaving it the fill is checked, so a write after free is caught. A stale object's vtable then
// reads as the trap page, and the call through it lands in the bad-dispatch autopsy (host_posix.cpp, which asks
// fnv_memmgr_explain() about the registers) instead of faulting.
#include "fnv_recomp.h"
#include "fnv_recomp_host.h"
#include "guest_heap.h"
#include "pal.h"

#include <atomic>
#include <deque>
#include <malloc.h>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void fo_0086b930(FnvCpu& s);   // MemoryManager::Allocate(size)   thiscall, ret 4 (the lifted original)
void fo_0086ba60(FnvCpu& s);   // MemoryManager::Deallocate(ptr)  thiscall, ret 4
void fo_0086b8c0(FnvCpu& s);   // MemoryManager::Size(ptr)        thiscall, ret 4

namespace {
// mem_trace: a sampled histogram of the guest return address of every allocation. A save load once created 8 million
// small blocks in twenty seconds and filled the heap; the site that does it is what has to be understood, and this
// names it (one sample in 64, dumped with the periodic stats and mappable with f3_decomp).
std::atomic<bool> g_trace_on{false};
struct TraceSite { uint32_t ret = 0; uint64_t n = 0; };
TraceSite g_sites[8192];
std::mutex g_sites_mx;
void site_add(uint32_t ret)
{
    size_t i = (size_t)((ret * 2654435761u) >> 13) & (sizeof g_sites / sizeof g_sites[0] - 1);
    std::lock_guard<std::mutex> lk(g_sites_mx);
    for (size_t k = 0; k < 64; ++k, i = (i + 1) & (sizeof g_sites / sizeof g_sites[0] - 1))
        if (!g_sites[i].ret || g_sites[i].ret == ret) { g_sites[i].ret = ret; ++g_sites[i].n; return; }
}

constexpr uint32_t kLive = 0x564c4d4du;         // 'MMLV'
constexpr uint32_t kDead = 0x44414544u;         // 'DEAD'
constexpr uint32_t kHdr = 32;
constexpr uint32_t kMinUser = 8;
constexpr uint32_t kQuarMaxBlock = 16384;
constexpr uint64_t kQuarBytes = 32ull << 20;
constexpr uint32_t kTrapBytes = 4096;
constexpr uint32_t kMinPtr = 0x00100000u;       // below this nothing is a heap block (null guard, image start)
constexpr uint32_t kTextLo = 0x00401005u, kTextHi = 0x00d9a5feu;   // FO3 .text: return addresses for the site records

std::mutex g_q;
std::deque<uint32_t> g_quar;                    // block (header) addresses, oldest first
uint64_t g_quar_bytes;
std::atomic<int> g_log_write{0}, g_log_double{0}, g_log_size{0}, g_log_oom{0};
std::atomic<uint64_t> g_n_alloc{0}, g_live{0}, g_n_fallback{0};
// live blocks by size class: the guest heap is where the game's own allocator lives, and this says which sizes take it
std::atomic<uint64_t> g_sc_cnt[8], g_sc_bytes[8];
int sc_of(uint32_t n) { return n < 64 ? 0 : n < 256 ? 1 : n < 1024 ? 2 : n < 16384 ? 3 : n < 65536 ? 4 : n < 262144 ? 5 : n < 1048576 ? 6 : 7; }

// The use-after-free detector (quarantine + allocation site scan) is a debugging aid and it costs real CPU: every
// allocation scans 32 stack words for return addresses, every small free fills the block with the trap value and
// pushes it through a mutex. FNV_MEM_GUARD=1 (megaton.ini mem_guard=1) turns it back on; off it is a plain malloc.
bool guard_on()
{
    static const bool v = [] {
        const char* e = getenv("FNV_MEM_GUARD");
        return e && *e && *e != '0';
    }();
    return v;
}

// ---- small-block slabs ----------------------------------------------------------------------------------------------
// The game allocates millions of blocks of a few dozen bytes (6.5M live while a death/menu load runs), and a 32-byte
// header plus first-fit fragmentation on each of them is what exhausted the guest heap. Blocks up to 1 KB now come from
// 64 KB slabs carved into one size class, with a 16-byte header and a per-class free list: the header cost halves and a
// freed block is immediately reusable, whatever the rest of the heap looks like.
constexpr uint32_t kSlabMax = 1024, kSlabBytes = 64u << 10, kSmallHdr = 16;
const uint32_t kSizes[] = {16, 32, 48, 64, 80, 96, 128, 160, 192, 256, 384, 512, 768, 1024};
constexpr int kNumSizes = 14;
std::atomic<uint32_t> g_free_list[kNumSizes];
std::mutex g_slab_mx;

int size_class(uint32_t n)
{
    for (int i = 0; i < kNumSizes; ++i)
        if (n <= kSizes[i]) return i;
    return -1;
}
uint32_t slab_pop(int c)
{
    uint32_t head = g_free_list[c].load(std::memory_order_relaxed);
    while (head)
    {
        const uint32_t next = M32(head + 8);
        if (g_free_list[c].compare_exchange_weak(head, next, std::memory_order_acq_rel)) return head;
    }
    return 0;
}
void slab_push(int c, uint32_t a)
{
    uint32_t head = g_free_list[c].load(std::memory_order_relaxed);
    for (;;)
    {
        M32(a + 8) = head;
        if (g_free_list[c].compare_exchange_weak(head, a, std::memory_order_acq_rel)) return;
    }
}
uint32_t slab_get(int c)
{
    if (uint32_t a = slab_pop(c)) return a;
    std::lock_guard<std::mutex> lk(g_slab_mx);
    if (uint32_t a = slab_pop(c)) return a;          // another thread refilled it meanwhile
    const uint32_t base = fnv_galloc(kSlabBytes, false);
    if (!base) return 0;
    const uint32_t bs = kSmallHdr + kSizes[c];
    for (uint32_t i = kSlabBytes / bs; i-- > 0;) slab_push(c, base + i * bs);
    return slab_pop(c);
}
// A small block identifies itself with four consistent words: a full 32-bit magic before the payload, a matching tag,
// a size within the slab limit and that size's class. A foreign block passing all four is not a realistic accident
// (the earlier 16-bit magic plus tag == 1 was, with millions of frees: it corrupted the heap).
constexpr uint32_t kSmallLive = 0x5a5a0001u, kSmallDead = 0x5a5a0002u;
inline bool is_small(uint32_t p, uint32_t* size = nullptr, int* cls = nullptr)
{
    if (p < kMinPtr + kSmallHdr) return false;
    const uint32_t m = M32(p - 4);
    if ((m & 0xffff0000u) != 0x5a5a0000u) return false;
    const uint32_t a = p - kSmallHdr, tw = M32(a + 4);
    if (tw != kSmallLive && tw != kSmallDead) return false;
    const uint32_t sz = M32(a);
    if (!sz || sz > kSlabMax) return false;
    const int c = size_class(sz);
    if (c < 0 || (uint32_t)c != (m & 0xffu) || (m & 0xffu) >= kNumSizes) return false;
    if (size) *size = sz;
    if (cls) *cls = c;
    return true;
}

bool on()                                       // FNV_MEMMGR_OFF=1: the game's own allocator (A/B runs)
{
    static const bool v = [] {
        const char* e = getenv("FNV_MEMMGR_OFF");
        const bool off = e && *e && *e != '0';
        fnv_host_log(off ? "[memmgr] FNV_MEMMGR_OFF: the game's own MemoryManager is used\n"
                         : "[memmgr] MemoryManager (0x0086b930/0x0086ba60/0x0086b8c0) replaced by the host heap\n");
        return !off;
    }();
    return v;
}

void log_stats(const char* why)
{
    const GheapStats g = gheap_stats();
    uint64_t q;
    { std::lock_guard<std::mutex> lk(g_q); q = g_quar_bytes; }
    char ln[256];
    snprintf(ln, sizeof ln, "[memmgr] %s: guest heap %llu MB in pages, %llu MB free (largest run %llu MB), %llu blocks; "
             "game blocks live %llu, quarantine %llu MB, fallbacks to the game's allocator %llu\n", why,
             (unsigned long long)(g.pages_used >> 20), (unsigned long long)(g.pages_free >> 20),
             (unsigned long long)(g.largest_free >> 20), (unsigned long long)g.blocks_used,
             (unsigned long long)g_live.load(), (unsigned long long)(q >> 20), (unsigned long long)g_n_fallback.load());
    fnv_host_log(ln);
    snprintf(ln, sizeof ln, "[memmgr] live by size: <64B %lluk/%lluM, <256B %lluk/%lluM, <1K %lluk/%lluM, <16K %lluk/%lluM, "
             "<64K %lluk/%lluM, <256K %lluk/%lluM, <1M %lluk/%lluM, big %lluk/%lluM\n",
             (unsigned long long)(g_sc_cnt[0] / 1000), (unsigned long long)(g_sc_bytes[0] >> 20),
             (unsigned long long)(g_sc_cnt[1] / 1000), (unsigned long long)(g_sc_bytes[1] >> 20),
             (unsigned long long)(g_sc_cnt[2] / 1000), (unsigned long long)(g_sc_bytes[2] >> 20),
             (unsigned long long)(g_sc_cnt[3] / 1000), (unsigned long long)(g_sc_bytes[3] >> 20),
             (unsigned long long)(g_sc_cnt[4] / 1000), (unsigned long long)(g_sc_bytes[4] >> 20),
             (unsigned long long)(g_sc_cnt[5] / 1000), (unsigned long long)(g_sc_bytes[5] >> 20),
             (unsigned long long)(g_sc_cnt[6] / 1000), (unsigned long long)(g_sc_bytes[6] >> 20),
             (unsigned long long)(g_sc_cnt[7] / 1000), (unsigned long long)(g_sc_bytes[7] >> 20));
    fnv_host_log(ln);
    snprintf(ln, sizeof ln, "[memmgr] pal: heap %llu MB, textures %llu MB, buffers %llu MB, sound %llu MB, vorbis %llu MB\n",
             (unsigned long long)(g_pal_mem[PAL_MEM_HEAP] >> 20), (unsigned long long)(g_pal_mem[PAL_MEM_TEX] >> 20),
             (unsigned long long)(g_pal_mem[PAL_MEM_BUF] >> 20), (unsigned long long)(g_pal_mem[PAL_MEM_SOUND] >> 20),
             (unsigned long long)(g_pal_mem[PAL_MEM_VORBIS] >> 20));
    fnv_host_log(ln);
    fnv_memmgr_report_sites();
#ifdef __SWITCH__
    // mallinfo's arena is what newlib has sbrk'd so far, which grows to meet demand and is therefore always about equal
    // to what is in use; the budget is the heap the process reserved at boot (FNV_HOST_HEAP_MB). That, not the arena, is
    // how close the game is to a std::bad_alloc.
    const struct mallinfo mi = mallinfo();
    const uint64_t used = (uint64_t)mi.uordblks >> 20;
#ifndef FNV_HOST_HEAP_MB
#define FNV_HOST_HEAP_MB 992
#endif
    const uint64_t budget = (uint64_t)FNV_HOST_HEAP_MB;
    snprintf(ln, sizeof ln, "[memmgr] host heap %llu MB used of %llu MB\n", (unsigned long long)used,
             (unsigned long long)budget);
    fnv_host_log(ln);
    if (budget && used * 100 / budget >= 92)
    {
        snprintf(ln, sizeof ln,
                 "[memmgr] WARNING: the host heap is nearly full (%llu%% of its budget); a new thread or a pipeline may "
                 "fail\n",
                 (unsigned long long)(used * 100 / budget));
        fnv_host_log(ln);
    }
#endif
}

uint32_t trap()                                  // a guest page whose every word is its own address
{
    static const uint32_t t = [] {
        const uint32_t p = fnv_galloc(kTrapBytes, false);
        for (uint32_t i = 0; i < kTrapBytes; i += 4) M32(p + i) = p;
        char ln[160];
        snprintf(ln, sizeof ln, "[memmgr] freed blocks <= 16 KB are filled with %08x and quarantined (32 MB)\n", p);
        fnv_host_log(ln);
        return p;
    }();
    return t;
}

// the first two calls on the guest stack above esp (the immediate caller is often a thin new/delete wrapper)
void callers(uint32_t esp, uint32_t& c1, uint32_t& c2)
{
    c1 = c2 = 0;
    for (uint32_t i = 0; i < 32; ++i)
    {
        const uint32_t v = M32(esp + 4 * i);
        if (v >= kTextLo && v < kTextHi && M8(v - 5) == 0xe8u)
        {
            if (!c1) c1 = v;
            else { c2 = v; return; }
        }
    }
}

inline uint32_t user_size(uint32_t size) { return size < kMinUser ? kMinUser : size; }

void release_oldest_locked()                     // g_q held
{
    const uint32_t a = g_quar.front();
    g_quar.pop_front();
    const uint32_t size = M32(a), user = user_size(size), p = a + kHdr, t = trap();
    g_quar_bytes -= user;
    uint32_t bad = 0xffffffffu;
    for (uint32_t i = 0; i + 4 <= user; i += 4)
        if (M32(p + i) != t) { bad = i; break; }
    if (bad != 0xffffffffu && g_log_write.fetch_add(1) < 32)
    {
        char ln[256];
        snprintf(ln, sizeof ln, "[memmgr] USE-AFTER-FREE WRITE: block %08x (%u bytes) changed at +%u (now %08x) after "
                 "it was freed; allocated from %08x/%08x, freed from %08x/%08x\n", p, size, bad, M32(p + bad),
                 M32(a + 8), M32(a + 12), M32(a + 16), M32(a + 20));
        fnv_host_log(ln);
    }
    memset((void*)FNV_G(p), 0, user);
    M32(a + 4) = 0;
    fnv_gfree(a);
}

void drain_quarantine()
{
    std::lock_guard<std::mutex> lk(g_q);
    while (!g_quar.empty()) release_oldest_locked();
}
}  // namespace

// Called by the bad-dispatch autopsy (host_posix.cpp, weak) for each interesting register value.
void fnv_memmgr_explain(const char* reg, uint32_t v)
{
    if (!on()) return;
    static std::atomic<bool> stats_said{false};
    if (!stats_said.exchange(true)) log_stats("at the crash");
    if (v < kMinPtr + kHdr || v > 0xffff0000u) return;
    char ln[256];
    const uint32_t t = trap();
    if (v >= t && v < t + kTrapBytes)
    {
        snprintf(ln, sizeof ln, "[memmgr]   %s=%08x is the freed-memory trap page: a FREED block was used\n", reg, v);
        fnv_host_log(ln);
        return;
    }
    const uint32_t a = v - kHdr, tag = M32(a + 4);
    if (tag == kDead)
        snprintf(ln, sizeof ln, "[memmgr]   %s=%08x is a FREED block (%u bytes): allocated from %08x/%08x, freed from "
                 "%08x/%08x\n", reg, v, M32(a), M32(a + 8), M32(a + 12), M32(a + 16), M32(a + 20));
    else if (tag == kLive)
        snprintf(ln, sizeof ln, "[memmgr]   %s=%08x is a live block (%u bytes) allocated from %08x/%08x\n", reg, v, M32(a),
                 M32(a + 8), M32(a + 12));
    else return;
    fnv_host_log(ln);
}

// MemoryManager::Allocate(size)
static bool guest_readable(uint32_t p, uint32_t n)
{
    return p >= 0x10000u && (uint64_t)p + n <= 0x80000000ull;   // one mapping; only the first page is revoked
}

static void log_word_rows(const char* what, uint32_t p, int rows)
{
    if (!guest_readable(p, (uint32_t)rows * 16)) return;
    char ln[256];
    snprintf(ln, sizeof ln, "[memmgr]   %s %08x:\n", what, p);
    fnv_host_log(ln);
    for (int r = 0; r < rows; ++r)
    {
        int o = snprintf(ln, sizeof ln, "[memmgr]    ");
        for (int i = 0; i < 4; ++i) o += snprintf(ln + o, sizeof ln - o, " %08x", M32(p + r * 16 + i * 4));
        snprintf(ln + o, sizeof ln - o, "\n");
        fnv_host_log(ln);
    }
}

// A big request means something went wrong upstream (the game sizes its own pools from values we feed it), so dump the
// registers, the caller's stack, the objects near the arguments and the return-address candidates: enough to name the
// function and the field that produced the size without another boot.
static void log_big_alloc(FnvCpu& s, uint32_t size)
{
    char ln[320];
    snprintf(ln, sizeof ln,
             "[memmgr] allocate %u MB (%u bytes); eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x ebp=%08x\n",
             size >> 20, size, s.eax, s.ebx, s.ecx, s.edx, s.esi, s.edi, s.ebp);
    fnv_host_log(ln);
    log_word_rows("stack", s.esp, 4);
    log_word_rows("edi", s.edi, 3);
    log_word_rows("esi", s.esi, 3);
    log_word_rows("ebx", s.ebx, 3);
    log_word_rows("obj 06882840", 0x06882840u, 4);
    int n = 0, o = 0;
    o += snprintf(ln, sizeof ln, "[memmgr]   frames:");
    for (uint32_t i = 0; i < 64 && n < 8; ++i)
    {
        const uint32_t v = M32(s.esp + 4 * i);
        if (v >= kTextLo && v < kTextHi && M8(v - 5) == 0xe8u)
        {
            o += snprintf(ln + o, sizeof ln - o, " %08x", v);
            ++n;
        }
    }
    snprintf(ln + o, sizeof ln - o, "\n");
    fnv_host_log(ln);
}

// public: host_window_switch.cpp, the mem_trace setting
void fnv_memmgr_trace(bool on) { g_trace_on = on; }
// The busiest sampled allocation sites, printed and cleared. The periodic stats call it, and the stall watchdog
// calls it during a runaway loop (the periodic line cannot run while the game thread is stuck in it).
void fnv_memmgr_report_sites()
{
    if (!g_trace_on.load(std::memory_order_relaxed)) return;
    static TraceSite top[8];
    {
        std::lock_guard<std::mutex> lk(g_sites_mx);
        memset(top, 0, sizeof top);
        for (const TraceSite& t : g_sites)
        {
            if (!t.n) continue;
            for (int k = 0; k < 8; ++k)
                if (t.n > top[k].n) { memmove(&top[k + 1], &top[k], sizeof(TraceSite) * (7 - k)); top[k] = t; break; }
        }
        memset(g_sites, 0, sizeof g_sites);
    }
    fnv_host_log("[memmgr] top allocation sites (sampled):\n");
    for (const TraceSite& t : top)
        if (t.n)
        {
            char ln[96];
            snprintf(ln, sizeof ln, "[memmgr]   %08x  %llu samples\n", t.ret, (unsigned long long)t.n);
            fnv_host_log(ln);
        }
}

// public: the stall watch reads it, to tell a slow load from a runaway loop
uint32_t fnv_memmgr_live() { return (uint32_t)g_live.load(std::memory_order_relaxed); }

void f_0086b930(FnvCpu& s_)
{
    if (!on()) return fo_0086b930(s_);
    FNV_ENTER(0x0086b930u);
    FnvCpu& s = s_;
    const uint32_t esp = s.esp, size = M32(esp + 4);
    trap();
    uint32_t p = 0, d1 = 0, d2 = 0;
    if (size >= (32u << 20))
    {
        if (guard_on()) callers(esp, d1, d2);
        log_big_alloc(s, size);
    }
    const uint64_t n = g_n_alloc.fetch_add(1, std::memory_order_relaxed) + 1;
    if (g_trace_on.load(std::memory_order_relaxed) && (n & 63) == 0) site_add(M32(esp));
    if ((n & ((1u << 21) - 1)) == 0) log_stats("periodic");          // every ~2M allocations
    if (size && size <= kSlabMax && !guard_on())
    {
        const int c = size_class(size);
        uint32_t a = slab_get(c);
        if (a)
        {
            M32(a) = size;
            M32(a + 4) = kSmallLive;
            M32(a + 8) = 0;
            M32(a + 12) = 0x5a5a0000u | (uint32_t)c;
            g_live.fetch_add(1, std::memory_order_relaxed);
            const int k = sc_of(size);
            g_sc_cnt[k].fetch_add(1, std::memory_order_relaxed);
            g_sc_bytes[k].fetch_add(size, std::memory_order_relaxed);
            s.eax = a + kSmallHdr;
            s.esp = esp + 8;                                     // ret 4
            FNV_PROF_LEAVE();
            return;
        }
    }
    uint32_t a = size <= 0xfffff000u - kHdr ? fnv_galloc(user_size(size) + kHdr, false) : 0;
    if (!a && size <= 0xfffff000u - kHdr)
    {
        drain_quarantine();                                          // out of memory: give the quarantine back, retry
        a = fnv_galloc(user_size(size) + kHdr, false);
        if (!a)
        {
            // A single block >= 1 GB cannot be served by this heap: the game's own allocator draws on the same pages,
            // so the only thing its fallback can do is run the out-of-memory purge (0x6e2080 -> 0x434d90), which
            // faults at guest 0xfffffffc on a half-built TESMain. Refuse instead of crashing in the purge.
            if (size >= (1024u << 20))
            {
                if (g_log_oom.fetch_add(1) < 16)
                {
                    char ln[160];
                    snprintf(ln, sizeof ln, "[memmgr] REFUSED %u byte allocation from %08x/%08x (no purge fallback)\n",
                             size, d1, d2);
                    fnv_host_log(ln);
                    log_stats("oversized request refused");
                }
                s.eax = 0;
                s.esp = esp + 8;                                     // ret 4
                FNV_PROF_LEAVE();
                return;
            }
            // still none: let the game's own allocator have it (its pools, and its out-of-memory handler that purges
            // caches). Its blocks are foreign to Deallocate/Size here and go back to it.
            if (g_log_oom.fetch_add(1) < 16)
            {
                char ln[160];
                // the caller is always available (the return address the RCALL pushed), so the next storm names its site
                // even without the detector; d1/d2 are its two-frame scan when mem_guard is on.
                snprintf(ln, sizeof ln, "[memmgr] OUT OF MEMORY allocating %u bytes from %08x/%08x (caller %08x): falling back to the game's allocator\n",
                         size, d1, d2, M32(esp));
                fnv_host_log(ln);
                log_stats("out of memory");
            }
            g_n_fallback.fetch_add(1, std::memory_order_relaxed);
            fo_0086b930(s);
            FNV_PROF_LEAVE();
            return;
        }
    }
    if (a)
    {
        uint32_t c1 = 0, c2 = 0;
        if (guard_on()) callers(esp, c1, c2);
        M32(a) = size; M32(a + 4) = kLive; M32(a + 8) = c1; M32(a + 12) = c2;
        M32(a + 16) = 0; M32(a + 20) = 0; M32(a + 24) = 0; M32(a + 28) = 0;
        p = a + kHdr;
        g_live.fetch_add(1, std::memory_order_relaxed);
        const int k = sc_of(size);
        g_sc_cnt[k].fetch_add(1, std::memory_order_relaxed);
        g_sc_bytes[k].fetch_add(size, std::memory_order_relaxed);
    }
    s.eax = p;
    s.esp = esp + 8;                             // ret 4
    FNV_PROF_LEAVE();
}

// MemoryManager::Deallocate(ptr)
void f_0086ba60(FnvCpu& s_)
{
    if (!on()) return fo_0086ba60(s_);
    FNV_ENTER(0x0086ba60u);
    FnvCpu& s = s_;
    const uint32_t esp = s.esp, p = M32(esp + 4);
    {
        uint32_t ssz = 0;
        int scls = 0;
        if (is_small(p, &ssz, &scls))
        {
            const uint32_t a = p - kSmallHdr;
            if (M32(a + 4) != kSmallLive)
            {
                if (g_log_double.fetch_add(1) < 32) fnv_host_log("[memmgr] DOUBLE FREE of a small block\n");
                s.esp = esp + 8;
                FNV_PROF_LEAVE();
                return;
            }
            M32(a + 4) = kSmallDead;
            g_live.fetch_sub(1, std::memory_order_relaxed);
            const int k = sc_of(ssz);
            g_sc_cnt[k].fetch_sub(1, std::memory_order_relaxed);
            g_sc_bytes[k].fetch_sub(ssz, std::memory_order_relaxed);
            slab_push(scls, a);
            s.esp = esp + 8;
            FNV_PROF_LEAVE();
            return;
        }
    }
    const uint32_t a = p - kHdr, tag = p >= kMinPtr + kHdr ? M32(a + 4) : 0;
    if (tag != kLive && tag != kDead) { fo_0086ba60(s); FNV_PROF_LEAVE(); return; }   // not ours (or null)
    uint32_t f1 = 0, f2 = 0;
    if (guard_on()) callers(esp, f1, f2);
    if (tag == kDead)
    {
        if (g_log_double.fetch_add(1) < 32)
        {
            char ln[256];
            snprintf(ln, sizeof ln, "[memmgr] DOUBLE FREE of %08x (%u bytes): allocated from %08x/%08x, first freed from "
                     "%08x/%08x, freed again from %08x/%08x\n", p, M32(a), M32(a + 8), M32(a + 12), M32(a + 16),
                     M32(a + 20), f1, f2);
            fnv_host_log(ln);
        }
        s.esp = esp + 8;
        FNV_PROF_LEAVE();
        return;
    }
    const uint32_t size = M32(a), user = user_size(size);
    M32(a + 4) = kDead; M32(a + 16) = f1; M32(a + 20) = f2;
    g_live.fetch_sub(1, std::memory_order_relaxed);
    {
        const int k = sc_of(size);
        g_sc_cnt[k].fetch_sub(1, std::memory_order_relaxed);
        g_sc_bytes[k].fetch_sub(size, std::memory_order_relaxed);
    }
    if (user <= kQuarMaxBlock && !guard_on())
    {
        M32(a + 4) = 0;                          // no detector: the block goes straight back to the heap
        fnv_gfree(a);
    }
    else if (user <= kQuarMaxBlock)
    {
        const uint32_t t = trap();
        for (uint32_t i = 0; i + 4 <= user; i += 4) M32(p + i) = t;
        std::lock_guard<std::mutex> lk(g_q);
        g_quar.push_back(a);
        g_quar_bytes += user;
        while (g_quar_bytes > kQuarBytes && !g_quar.empty()) release_oldest_locked();
    }
    else
    {
        M32(a + 4) = 0;                          // large blocks are not quarantined
        fnv_gfree(a);
    }
    s.esp = esp + 8;                             // ret 4
    FNV_PROF_LEAVE();
}

// MemoryManager::Size(ptr)
void f_0086b8c0(FnvCpu& s_)
{
    if (!on()) return fo_0086b8c0(s_);
    FNV_ENTER(0x0086b8c0u);
    FnvCpu& s = s_;
    const uint32_t esp = s.esp, p = M32(esp + 4);
    {
        uint32_t ssz = 0;
        if (is_small(p, &ssz))
        {
            s.eax = ssz;
            s.esp = esp + 8;
            FNV_PROF_LEAVE();
            return;
        }
    }
    const uint32_t a = p - kHdr, tag = p >= kMinPtr + kHdr ? M32(a + 4) : 0;
    if (tag != kLive && tag != kDead) { fo_0086b8c0(s); FNV_PROF_LEAVE(); return; }
    if (tag == kDead && g_log_size.fetch_add(1) < 16)
    {
        char ln[200];
        snprintf(ln, sizeof ln, "[memmgr] Size() of FREED block %08x: allocated from %08x/%08x, freed from %08x/%08x\n",
                 p, M32(a + 8), M32(a + 12), M32(a + 16), M32(a + 20));
        fnv_host_log(ln);
    }
    s.eax = M32(a);
    s.esp = esp + 8;                             // ret 4
    FNV_PROF_LEAVE();
}

// Portable part of the whole-game recompiler runtime (docs/RECOMP.md): the address -> function table that indirect
// calls dispatch through, host functions, traps. Platform code (host_win32.cpp, later the browser host) supplies
// fnv_host_unknown() for addresses that are neither lifted nor host functions, and fnv_host_log().
#include "fnv_recomp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include "fnv_recomp_host.h"

extern "C" uint32_t fnv_tls_gen[FNV_TLS_SLOTS];   // Win32 TLS slot generations (fnv_recomp.h fnv_tls_get)
uint32_t fnv_tls_gen[FNV_TLS_SLOTS];

// FNV_CALLEE_CHECK (fnv_recomp.h): a callee changed a register its caller kept in a host register across the call
extern "C" void fnv_callee_mismatch(uint32_t ret, int reg, uint32_t mine, uint32_t now)
{
    static const char* names[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    static std::atomic<int> n{0};
    int k = n++;
    if (k < 200 || (k & (k - 1)) == 0)
    {
        char line[160];
        snprintf(line, sizeof line, "[callee] call returning to %08x changed %s: %08x -> %08x (%d)\n", ret, names[reg & 7],
                 mine, now, k + 1);
        fnv_host_log(line);
    }
}

// FNV_SLOT_CHECK (fnv_recomp.h): which functions keep their promoted slots in guest memory too (FNV_SLOT_WT=lo-hi,
// hex addresses; default all), for bisecting a function whose frame something else reads
static uint32_t slot_range(int hi)
{
    const char* e = getenv("FNV_SLOT_WT");
    if (!e || !*e) return hi ? 0xffffffffu : 0;
    const char* d = strchr(e, '-');
    return hi ? (d ? (uint32_t)strtoul(d + 1, nullptr, 16) : 0xffffffffu) : (uint32_t)strtoul(e, nullptr, 16);
}
extern "C" uint32_t fnv_slot_lo = slot_range(0), fnv_slot_hi = slot_range(1);

// FNV_SLOT_CHECK (fnv_recomp.h): a promoted frame slot whose guest memory changed behind the function's back
extern "C" void fnv_slot_mismatch(uint32_t fn, int off, uint64_t local, uint64_t mem)
{
    static std::atomic<int> n{0};
    int k = n++;
    if (k < 200 || (k & (k - 1)) == 0)
    {
        char line[160];
        snprintf(line, sizeof line, "[slots] f_%08x slot %+d: local %llx, memory %llx (%d)\n", fn, off,
                 (unsigned long long)local, (unsigned long long)mem, k + 1);
        fnv_host_log(line);
    }
}

#include <stdio.h>
#include <stdlib.h>

#include <atomic>
#include <mutex>
#include <vector>

namespace {
// open-addressing table, power-of-two size, key 0 = empty (no function lives at address 0)
uint32_t* g_keys;
FnvFn* g_vals;
uint32_t g_mask, g_count;
HostFn g_host[kHostFnMax];
const char* g_host_names[kHostFnMax];
uint32_t g_host_n;
bool g_trace_host = getenv("FNV_TRACE_IMPORTS") != nullptr;
FnvCpu* g_timed_cpu;                             // fnv_time_host_calls: the thread whose platform calls are timed
bool g_timing;                                   // a timed platform call is in progress (a callback into the game and back counts once)
uint32_t g_timed_n;                              // that thread's platform calls: 1 in kTimeEvery is timed
constexpr uint32_t kTimeEvery = 8;
std::atomic<uint64_t> g_host_ns{0};               // time in timed platform calls, in host_ticks() units
uint32_t g_hb;                                   // fnv_host_base(), cached at the first registration
#ifdef FNV_PROFILE_STACK
std::atomic<uint32_t> g_host_calls[kHostFnMax];  // profiler: platform calls made by the timed (main) thread
#endif

// A cheap clock for timing every platform call on the main thread (the perf log's "in the platform layer" share):
// the counter register on aarch64 (std::chrono's clock costs a conversion per read), std::chrono elsewhere.
inline uint64_t host_ticks()
{
#if defined(__aarch64__)
    uint64_t v;
    asm volatile("mrs %0, cntpct_el0" : "=r"(v));
    return v;
#else
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}
inline uint64_t host_ticks_to_ns(uint64_t t)
{
#if defined(__aarch64__)
    uint64_t f;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? (uint64_t)((double)t * 1e9 / (double)f) : t;
#else
    return t;
#endif
}

inline uint32_t hash(uint32_t a) { a ^= a >> 15; a *= 0x2c1b3c6du; a ^= a >> 12; return a; }

void grow()
{
    uint32_t n = g_mask ? (g_mask + 1) * 2 : 1u << 18;
    uint32_t* keys = (uint32_t*)calloc(n, 4);
    FnvFn* vals = (FnvFn*)calloc(n, sizeof(FnvFn));
    for (uint32_t i = 0; g_mask && i <= g_mask; ++i)
        if (g_keys[i])
        {
            uint32_t j = hash(g_keys[i]) & (n - 1);
            while (keys[j]) j = (j + 1) & (n - 1);
            keys[j] = g_keys[i];
            vals[j] = g_vals[i];
        }
    free(g_keys);
    free(g_vals);
    g_keys = keys;
    g_vals = vals;
    g_mask = n - 1;
    fnv_fn_vals = vals;
}
bool g_ic_frozen;                       // an inline cache holds a table slot: the table may no longer move
} // namespace

FnvFn* fnv_fn_vals;

extern "C" void fnv_register_functions(const uint32_t* addrs, const FnvFn* fns, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i)
    {
        if ((g_count + 1) * 2 > g_mask)
        {
            if (g_ic_frozen) { fnv_host_log("[recomp] function table grown after an inline cache used it\n"); abort(); }
            grow();
        }
        uint32_t j = hash(addrs[i]) & g_mask;
        while (g_keys[j] && g_keys[j] != addrs[i]) j = (j + 1) & g_mask;
        if (!g_keys[j]) ++g_count;
        g_keys[j] = addrs[i];
        g_vals[j] = fns[i];
    }
}

FnvFn fnv_lookup(uint32_t addr)
{
    if (!g_mask) return nullptr;
    uint32_t j = hash(addr) & g_mask;
    while (g_keys[j])
    {
        if (g_keys[j] == addr) return g_vals[j];
        j = (j + 1) & g_mask;
    }
    return nullptr;
}

uint32_t fnv_function_count() { return g_count; }

uint32_t fnv_host_register(const char* name, HostFn fn)
{
    if (g_host_n >= kHostFnMax) { fnv_host_log("[recomp] too many host functions\n"); abort(); }
    g_host[g_host_n] = fn;
    g_host_names[g_host_n] = name;
    g_hb = fnv_host_base();
    return g_hb + 16u * g_host_n++;
}

uint32_t fnv_host_current(const FnvCpu& s) { return s.host_index; }
std::atomic<uint32_t> g_main_call{0};
uint32_t fnv_main_host_call() { return g_main_call.load(std::memory_order_relaxed); }

#if UINTPTR_MAX == 0xffffffffu
uint32_t fnv_hobj_put(void* p) { return (uint32_t)(uintptr_t)p; }
void* fnv_hobj_get(uint32_t h) { return (void*)(uintptr_t)h; }
void fnv_hobj_drop(uint32_t) {}
#else
// Handles are (slot << 4) | 0xd: never 0, never a plausible guest pointer or small integer, and a stale or foreign
// value is caught (slot range, tag) instead of being followed. Slots are reused through a free list. Lookups are
// lock-free (critical sections look their mutex up on every enter): chunks are allocated once and never move.
namespace {
const uint32_t kHobjChunk = 4096, kHobjChunks = 4096;   // up to 16M live objects
std::atomic<void*>* g_hobj[kHobjChunks];
std::mutex g_hobj_mx;
uint32_t g_hobj_next = 1;                                 // slot 0 is never used
std::vector<uint32_t> g_hobj_free;
[[noreturn]] void hobj_bad(uint32_t h)
{
    char buf[96];
    snprintf(buf, sizeof buf, "[recomp] bad host object handle %08x\n", h);
    fnv_host_log(buf);
    abort();
}
}
uint32_t fnv_hobj_put(void* p)
{
    if (!p) return 0;
    std::lock_guard<std::mutex> lk(g_hobj_mx);
    uint32_t slot;
    if (!g_hobj_free.empty()) { slot = g_hobj_free.back(); g_hobj_free.pop_back(); }
    else
    {
        slot = g_hobj_next++;
        if (slot >= kHobjChunk * kHobjChunks) hobj_bad(0);
        if (!g_hobj[slot / kHobjChunk]) g_hobj[slot / kHobjChunk] = new std::atomic<void*>[kHobjChunk]();
    }
    g_hobj[slot / kHobjChunk][slot % kHobjChunk].store(p, std::memory_order_release);
    return (slot << 4) | 0xdu;
}
void* fnv_hobj_get(uint32_t h)
{
    if (!h) return nullptr;
    uint32_t slot = h >> 4;
    std::atomic<void*>* c = (h & 0xfu) == 0xdu ? g_hobj[slot / kHobjChunk] : nullptr;
    void* p = c ? c[slot % kHobjChunk].load(std::memory_order_acquire) : nullptr;
    if (!p) hobj_bad(h);
    return p;
}
void fnv_hobj_drop(uint32_t h)
{
    if (!h) return;
    std::lock_guard<std::mutex> lk(g_hobj_mx);
    uint32_t slot = h >> 4;
    std::atomic<void*>* c = (h & 0xfu) == 0xdu ? g_hobj[slot / kHobjChunk] : nullptr;
    if (c && c[slot % kHobjChunk].exchange(nullptr)) g_hobj_free.push_back(slot);
}
#endif

#ifdef FNV_CALL_TRACE
// The first thread to enter recompiled code (the game's main thread) writes its first 4M function entries to the file
// named by FNV_CALL_TRACE_FILE, as little-endian u32 addresses (tools compare two builds' files).
namespace {
FILE* g_trace_file;
uint32_t g_trace_n;
thread_local int t_trace_role;   // 0 unknown, 1 traced, 2 not traced
std::atomic<bool> g_trace_claimed;
}
extern "C" void fnv_trace_enter(uint32_t addr)
{
    if (t_trace_role == 0)
    {
        bool f = false;
        t_trace_role = g_trace_claimed.compare_exchange_strong(f, true) ? 1 : 2;
        if (t_trace_role == 1 && getenv("FNV_CALL_TRACE_FILE")) g_trace_file = fopen(getenv("FNV_CALL_TRACE_FILE"), "wb");
    }
    if (t_trace_role != 1 || !g_trace_file || g_trace_n >= (4u << 20)) return;
    fwrite(&addr, 4, 1, g_trace_file);
    if ((++g_trace_n & 0xfff) == 0) fflush(g_trace_file);
}
#endif

const char* fnv_host_name(uint32_t addr)
{
    uint32_t i = (addr - fnv_host_base()) / 16u;
    return i < g_host_n ? g_host_names[i] : "?";
}

// FNV_IC (fnv_recomp.h): an indirect call site's cache missed. A recompiled function's table slot goes into the
// site's cache (address in the high half, slot in the low half: one atomic word, so threads never see a torn pair);
// platform-layer and unknown addresses take the full dispatch every time.
extern "C" void fnv_dispatch_ic(FnvCpu& s, uint32_t addr, uint64_t* ic)
{
    if (addr - g_hb >= 16u * g_host_n && g_mask)
    {
        uint32_t j = hash(addr) & g_mask;
        while (g_keys[j])
        {
            if (g_keys[j] == addr)
            {
                g_ic_frozen = true;
                __atomic_store_n(ic, ((uint64_t)addr << 32) | j, __ATOMIC_RELAXED);
                return g_vals[j](s);
            }
            j = (j + 1) & g_mask;
        }
    }
    fnv_dispatch(s, addr);
}

extern "C" void fnv_dispatch(FnvCpu& s, uint32_t addr)
{
    // platform-layer calls first: a range check, where the function table would hash and miss (no recompiled function
    // lives in the host range)
    const uint32_t hb = g_hb;
    if (addr - hb >= 16u * g_host_n)
    {
        if (FnvFn f = fnv_lookup(addr))
            return f(s);
    }
    else if ((addr - hb) % 16u == 0)
    {
        const uint32_t i = (addr - hb) / 16u;
        s.host_index = i;
        // What the main thread is inside right now (i + 1, 0 when it is back in the game's own code), for the stall
        // watch: host_index itself is not cleared, so on its own it would name a call that returned long ago.
        if (&s == g_timed_cpu) g_main_call.store(i + 1, std::memory_order_relaxed);
#ifdef FNV_PROFILE_STACK
        // the profiler sees a platform-layer call as a frame of its own (its host-function address, fnv_host_name)
        struct ProfFrame
        {
            FnvCpu& c;
            uint32_t d;
            ProfFrame(FnvCpu& c_, uint32_t a) : c(c_), d(c_.prof_depth) { c.prof_stack[d & FNV_PROF_MASK] = a; c.prof_depth = d + 1; }
            ~ProfFrame() { c.prof_depth = d; }
        } prof_frame(s, addr);
        if (&s == g_timed_cpu) g_host_calls[i].fetch_add(1, std::memory_order_relaxed);
#endif
        // the perf log's time in the platform layer: a sample of the main thread's calls (1 in kTimeEvery), scaled;
        // timing every call cost more than the cheap calls themselves (TlsGetValue, Interlocked*: thousands a frame)
        if (&s == g_timed_cpu && !g_timing && ++g_timed_n % kTimeEvery == 0)
        {
            const uint64_t t0 = host_ticks();
            g_timing = true;
            g_host[i](s);
            g_timing = false;
            if (&s == g_timed_cpu) g_main_call.store(0, std::memory_order_relaxed);
            g_host_ns.fetch_add((host_ticks() - t0) * kTimeEvery, std::memory_order_relaxed);
            return;
        }
        if (!g_trace_host)
        {
            g_host[i](s);
            if (&s == g_timed_cpu) g_main_call.store(0, std::memory_order_relaxed);
            return;
        }
        uint32_t ret = M32(s.esp), a0 = M32(s.esp + 4), a1 = M32(s.esp + 8), a2 = M32(s.esp + 12);
        g_host[(addr - hb) / 16u](s);
        char buf[200];
        snprintf(buf, sizeof buf, "[host] %s(%08x, %08x, %08x) -> %08x (from %08x)%c", g_host_names[(addr - hb) / 16u], a0, a1,
                 a2, s.eax, ret, 10);
        fnv_host_log(buf);
        return;
    }
    fnv_host_unknown(s, addr);
}

extern "C" void fnv_rtrap(FnvCpu& s, uint32_t addr, const char* what)
{
    char buf[256];
    snprintf(buf, sizeof buf, "[recomp] trap at %08x: %s (eax=%08x ecx=%08x edx=%08x esp=%08x ebp=%08x)\n", addr, what,
             s.eax, s.ecx, s.edx, s.esp, s.ebp);
    fnv_host_log(buf);
    fnv_host_fatal(s, addr, what);
}

extern "C" void fnv_rtrap_soft(uint32_t addr, const char* what)
{
    static uint32_t seen[256];
    static uint32_t nseen;
    for (uint32_t i = 0; i < nseen; ++i)
        if (seen[i] == addr) return;
    if (nseen < 256) seen[nseen++] = addr;
    char buf[256];
    snprintf(buf, sizeof buf, "[recomp] warning at %08x: %s\n", addr, what);
    fnv_host_log(buf);
}

// Host -> guest call: arguments are pushed right to left (stdcall/cdecl), then a sentinel return address. Returns
// eax; the callee's pop (stdcall) or the caller's cleanup (cdecl) are both handled by restoring esp.
uint32_t fnv_guest_call(FnvCpu& s, uint32_t fn, const uint32_t* args, int nargs)
{
    uint32_t esp0 = s.esp;
    for (int i = nargs - 1; i >= 0; --i)
        PUSH(args[i]);
    PUSH(kGuestReturnSentinel);
    fnv_dispatch(s, fn);
    s.esp = esp0;
    return s.eax;
}

void fnv_time_host_calls(FnvCpu& s) { g_timed_cpu = &s; }
#ifdef FNV_PROFILE_STACK
uint32_t fnv_host_calls_take(uint32_t i) { return i < kHostFnMax ? g_host_calls[i].exchange(0) : 0; }
uint32_t fnv_host_count() { return g_host_n; }
#endif
uint64_t fnv_host_call_ns_take() { return host_ticks_to_ns(g_host_ns.exchange(0)); }

extern "C" void fnv_x87_mismatch(FnvCpu& s, uint32_t ret, int want)
{
    char what[128];
    snprintf(what, sizeof what, "x87 stack depth %d after the call, the static analysis expected %d (tools/x87_static.py)",
             s.depth, want);
    fnv_rtrap(s, ret, what);
}

#ifdef FNV_IC_STATS
// Classifies each indirect target by its first bytes: the bodies short enough to answer at the call site
#include <atomic>
namespace {
const char* const kIcKinds[] = {"other", "mov eax,ecx;ret", "xor eax,eax;ret", "xor al,al;ret", "mov al,imm;ret",
                                "mov eax,imm;ret", "mov eax,[ecx+d8];ret", "mov al,[ecx+d8];ret", "ret", "ret n",
                                "mov eax,[ecx+d32];ret", "lea eax,[ecx+d8];ret", "other ...;ret n (args)"};
constexpr int kIcN = sizeof kIcKinds / sizeof *kIcKinds;
std::atomic<uint64_t> g_ic_kind[kIcN], g_ic_total;
int ic_kind(uint32_t a)
{
    if (a < 0x00401000u || a >= 0x01000000u) return 0;
    const uint8_t* p = (const uint8_t*)FNV_G(a);
    if (p[0] == 0x8b && p[1] == 0xc1 && p[2] == 0xc3) return 1;
    if (p[0] == 0x33 && p[1] == 0xc0 && p[2] == 0xc3) return 2;
    if (p[0] == 0x32 && p[1] == 0xc0 && p[2] == 0xc3) return 3;
    if (p[0] == 0xb0 && p[2] == 0xc3) return 4;
    if (p[0] == 0xb8 && p[5] == 0xc3) return 5;
    if (p[0] == 0x8b && p[1] == 0x41 && p[3] == 0xc3) return 6;
    if (p[0] == 0x8a && p[1] == 0x41 && p[3] == 0xc3) return 7;
    if (p[0] == 0xc3) return 8;
    if (p[0] == 0xc2) return 9;
    if (p[0] == 0x8b && p[1] == 0x81 && p[6] == 0xc3) return 10;
    if (p[0] == 0x8d && p[1] == 0x41 && p[3] == 0xc3) return 11;
    if ((p[0] == 0xb0 && p[2] == 0xc2) || (p[0] == 0x33 && p[1] == 0xc0 && p[2] == 0xc2) ||
        (p[0] == 0x32 && p[1] == 0xc0 && p[2] == 0xc2) || (p[0] == 0xb8 && p[5] == 0xc2)) return 12;
    return 0;
}
} // namespace
extern "C" void fnv_ic_stat(uint32_t addr)
{
    g_ic_kind[ic_kind(addr)].fetch_add(1, std::memory_order_relaxed);
    const uint64_t n = g_ic_total.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & ((1ull << 26) - 1)) == 0)
    {
        char line[1024];
        int k = snprintf(line, sizeof line, "[icstat] %llu indirect calls:", (unsigned long long)n);
        for (int i = 0; i < kIcN; ++i)
            k += snprintf(line + k, sizeof line - k, " %s %.1f%%;", kIcKinds[i], 100.0 * g_ic_kind[i].load() / n);
        snprintf(line + k, sizeof line - k, "\n");
        fnv_host_log(line);
    }
}
#endif

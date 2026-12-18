// POSIX host for the whole-game recompiler on a 64-bit machine (Linux now; the Switch 1 host shares its shape). The
// first host where a guest address is not a host address: the guest's 4 GB address space is a window mapped at
// FNV_GUEST_BASE (fnv_recomp.h FNV_G), the exe sits at its original addresses inside it, and everything the guest can
// see (stacks, TEBs, heaps, VirtualAlloc, platform-layer blocks) comes from the window's allocator (guest_heap.cpp).
//
// Window layout (guest addresses):
//   0x00000000-0x0000ffff  no access (null pointer guard)
//   0x00400000-...         the exe image
//   0x01600000-0x0fffffff  allocator
//   0x10000000-0x37ffffff  fixed-address area: the game's heaps probe 16 MB-aligned addresses (as on the web host)
//   0x38000000-0xefffffff  allocator (the 2 GB window ends at 0x7fffffff)
//   0xf0000000-0xffffffff  no host access: dispatch keys, never dereferenced
//
// The window, input and Vulkan renderer live in host_window_sdl.cpp and renderer_vk.cpp. FNV_HEADLESS=1 runs without
// them: no renderer consumes the D3D9 command ring, so its packets are dropped (as in node).
//
// On the Switch 1 (__SWITCH__) the same file is the console host: at startup __libnx_initheap asks the kernel for the
// window plus a fixed host heap and carves the window out (no mmap), faults come through libnx's exception handler, and
// paths derive from where the NRO is (argv[0]): the game in that folder, documents in <folder>/docs, the log
// <folder>/megaton.log. host_window_switch.cpp replaces host_window_sdl.cpp.
//
// usage: fnv_posix --exe <Fallout3.exe> [--docs <folder>] [--log <file>]
//   FNV_EXIT_AT=menu|world  exit 0 when start-up reaches that stage (automated runs); FNV_TIMEOUT=<s> exit 4 after that
//   FNV_RING_DUMP, FNV_INPUT_SCRIPT, FNV_START=quick as on the web host
//   FNV_CONSOLE="ms:line;ms:line" console lines, each after that many ms (the first from start-up), for load tests
//   (e.g. "35000:player.placeatme 0017a2e0 4" spawns NCR troopers next to the player)
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#ifdef __SWITCH__
#include <malloc.h>
#include <sys/stat.h>
#include <switch.h>
#include <switch/runtime/env.h>
#ifdef __SWITCH2__
#include <switch2/memory/heap.h>
#endif
#include <signal.h>
#else
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#endif

#include <algorithm>
#include <exception>
#include <atomic>
#include <chrono>
#include <thread>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "guest_heap.h"
#include "pal.h"
#include "pal_d3d9.h"
#include "pal_fs.h"
#include "pal_sound.h"

// host_window_sdl.cpp (desktop window, input and the Vulkan renderer); FNV_HEADLESS=1 runs without them
bool host_window_open();
[[noreturn]] void host_window_loop();
void host_flush_log();
[[noreturn]] void host_exit(int code);   // orderly exit: pending save put in place, log written
#ifdef __SWITCH__
void host_window_dev_launcher_mode();    // host_window_switch.cpp: developer-only launcher with no game thread
#ifdef MEGATON_DEV_LAUNCHER_ONLY
void host_window_emu_headless_init();   // host_window_switch.cpp: dev emulator run without Vulkan: settings + menu host
#endif
#endif

#if !defined(FNV_GUEST_BASE) || (!defined(FNV_GUEST_BASE_RUNTIME) && FNV_GUEST_BASE == 0)
#error "host_posix needs a guest window: build with -DFNV_GUEST_BASE=<address> or -DFNV_GUEST_BASE_RUNTIME"
#endif
#ifdef FNV_GUEST_BASE_RUNTIME
extern "C" { uintptr_t fnv_gb; }     // where the kernel put the window (as ASLR places it on the Switch)
#endif

extern "C" void pal_frame_done_notify();
void host_thread_place(int role);                     // below: which core a thread runs on (Switch)
uint64_t rvk_present_count();                       // renderer_vk.cpp: frames presented (Switch hang watchdog)
#ifdef __SWITCH__
void reap_finished_threads();                       // below: join and free stacks of finished threads
void thread_stack_finished(pthread_t th, void* mem);
#endif

#ifdef __SWITCH__
extern size_t g_heap_size_mb;                        // heap the kernel granted this process (host_posix.cpp, bottom)
extern void* g_window_reserved;                      // guest window carved out of that heap (host_posix.cpp, bottom)
extern size_t g_window_reserved_size;
#endif

namespace {
struct ImportInfo { const char* dll; const char* name; const char* real; uint32_t arg_bytes; int cdecl_; };
const ImportInfo kImports[] = {
#include "../../out/recomp/import_table.inc"
};

const uint32_t kNullGuard = 0x00010000u;
// The guest's 4 GB address space is mapped as one host window. The Switch 2 has the RAM for the whole 4 GB; the
// Switch 1 (about 3.2 GB for the application) does not, so its window is smaller and the upper heap is clipped to fit
// (FNV_GUEST_WINDOW_MB, set by port/switch/fo3/Makefile). The fixed-address area and the first heap are unchanged.
#ifndef FNV_GUEST_WINDOW_MB
#define FNV_GUEST_WINDOW_MB 4096
#endif
#ifndef FNV_GAME_STACK_MB
#define FNV_GAME_STACK_MB 256
#endif
#ifndef FNV_HOST_STACK_MB
#define FNV_HOST_STACK_MB 64
#endif
#ifndef FNV_HOST_HEAP_MB
#define FNV_HOST_HEAP_MB 992
#endif
const uint64_t kWindowSize = (uint64_t)FNV_GUEST_WINDOW_MB << 20;
const uint32_t kHeapLo1 = 0x01600000u, kHeapHi1 = 0x10000000u;
// The game's fixed-address reservations all live in 0x10000000..0x2f100000 (about 500 MB of 4/8/32 MB blocks, see the
// boot log). Holding 0x10000000..0x60000000 for them wasted 600 MB of the guest window that the heap could use: the
// game asked for a 422 MB block after 586 MB in use and the 730 MB heap of a 2 GB window could not serve it. With the
// fixed area ending at 0x38000000 the same window has a 1.3 GB heap, and 0x2f100000..0x38000000 stays free for any
// further fixed reservations the game makes during play.
const uint32_t kFixedLo = 0x10000000u, kFixedHi = 0x30000000u;   // the game reserves fixed blocks up to 0x2f000000
// 0xf0000000..0xffffffff is not accessible (the host-function range: PROT_NONE on the PC host, Perm_None on Switch 1
// windows over 3840 MB), so a larger window must clip the upper heap there instead of running into it.
const uint32_t kHostFnLo = 0xf0000000u;
const uint32_t kHeapLo2 = kFixedHi;
const uint32_t kHeapHi2 = (uint32_t)(kWindowSize - 0x01000000u < kHostFnLo ? kWindowSize - 0x01000000u : kHostFnLo);
static_assert(kWindowSize >= 0x38000000ull + 0x01000000ull, "guest window too small for the fixed-address area");
static_assert(kHeapHi1 <= kFixedLo && kFixedLo < kFixedHi && kFixedHi == kHeapLo2 && kHeapLo2 < kHeapHi2,
              "guest heap / fixed-address split");

FILE* g_log;
std::string g_log_path;
std::mutex g_log_mx;
uint32_t g_image_lo, g_image_hi, g_entry;
std::string g_exe_path, g_docs;
uint32_t g_tls_start, g_tls_end, g_tls_zero, g_tls_index, g_tls_callbacks;
bool g_has_tls;
auto g_t0 = std::chrono::steady_clock::now();

static std::atomic<bool> g_log_batched{false};
void logf(const char* fmt, ...)
{
    std::lock_guard<std::mutex> lk(g_log_mx);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log ? g_log : stderr, fmt, ap);
    va_end(ap);
#ifndef __SWITCH__
    fflush(g_log ? g_log : stderr);    // the Switch flushes once a second (watch_boot): fewer small SD card writes
#else
    if (!g_log_batched && g_log) fflush(g_log);     // until the game's code runs, every line goes to the card at once
#endif
}

// ---- the guest window ----------------------------------------------------------------------------------------------
#ifdef __SWITCH__
static unsigned long heap_free_mb()
{
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    return (unsigned long)((total > used ? total - used : 0) >> 20);
}
#endif
bool map_window()
{
#ifdef __SWITCH__
    // The window was carved out of the heap at startup (__libnx_initheap, bottom of the file): the newlib allocator
    // cannot serve one 2 GB request (it fails even with a 3 GB heap), and a 2 GB .bss array breaks the libnx crt0's
    // 32-bit PC-relative relocations. What was not claimed for the window and the host heap stays in the kernel's
    // process budget, where nvmap (Vulkan textures, buffers, swapchain) draws from.
    {
        u64 tot = 0, used = 0;
        svcGetInfo(&tot, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        logf("[switch] heap %zu MB, process %llu MB/%llu MB used, applet type %d\n", g_heap_size_mb,
             used >> 20, tot >> 20, (int)appletGetAppletType());
    }
    if (!g_window_reserved)
    {
        logf("[switch] no %u MB guest window reserved (heap %zu MB)\n", FNV_GUEST_WINDOW_MB, g_heap_size_mb);
        return false;
    }
    void* raw = g_window_reserved;
    fnv_gb = (uintptr_t)raw;
    Result r1 = svcSetMemoryPermission((void*)FNV_G(0), kNullGuard, Perm_None);
    Result r2 = 0;
#if FNV_GUEST_WINDOW_MB > 3840
    r2 = svcSetMemoryPermission(gptr(0xf0000000u), 0x10000000u, Perm_None);
#endif
    logf("[switch] guest window at %p (%u MB); guards: null %#x, host range %#x; free %lu MB\n", (void*)fnv_gb,
         FNV_GUEST_WINDOW_MB, r1, r2, heap_free_mb());
    logf("[switch] guest heap: low %u MB + high %u MB = %u MB; fixed area %08x..%08x\n",
         (kHeapHi1 - kHeapLo1) >> 20, (kHeapHi2 - kHeapLo2) >> 20,
         ((kHeapHi1 - kHeapLo1) + (kHeapHi2 - kHeapLo2)) >> 20, kFixedLo, kFixedHi);
    gheap_init(kHeapLo1, kHeapHi1);
    gheap_add(kHeapLo2, kHeapHi2);
    return true;
#else
#ifdef FNV_GUEST_BASE_RUNTIME
    void* p = mmap(nullptr, (size_t)kWindowSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    void* want = p;
    if (p != MAP_FAILED) fnv_gb = (uintptr_t)p;
#else
    void* want = (void*)(uintptr_t)(FNV_GUEST_BASE);
    void* p = mmap(want, (size_t)kWindowSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
                   -1, 0);
#endif
    if (p != want || p == MAP_FAILED)
    {
        logf("[posix] cannot map the guest window at %p (got %p)\n", want, p);
        return false;
    }
    mprotect((void*)FNV_G(0), kNullGuard, PROT_NONE);
    mprotect(gptr(0xf0000000u), 0x10000000u, PROT_NONE);
    gheap_init(kHeapLo1, kHeapHi1);
    gheap_add(kHeapLo2, kHeapHi2);
    return true;
#endif
}

uint32_t galloc_pages(uint32_t size)               // zeroed, 64 KB aligned (stacks, TEBs, TLS blocks)
{
    uint32_t p = gheap_pages(size);
    if (!p) { logf("[posix] out of guest address space (%u KB)\n", size >> 10); abort(); }
    return p;
}

struct HostThread
{
    FnvCpu cpu;
    uint32_t teb, stack_lo, stack_hi;
};
thread_local HostThread* t_ht;
HostThread* g_main_ht;
HostThread* g_all_threads[256];
std::atomic<int> g_nthreads;

HostThread* new_thread(uint32_t stack_size)
{
    HostThread* ht = (HostThread*)aligned_alloc(64, (sizeof(HostThread) + 63) & ~63ul);
    memset(ht, 0, sizeof(HostThread));
    int slot = g_nthreads++;
    if (slot < 256) g_all_threads[slot] = ht;
    ht->stack_lo = galloc_pages(stack_size);
    ht->stack_hi = ht->stack_lo + stack_size;
    uint32_t teb = ht->teb = galloc_pages(0x1000);
    M32(teb + 0x00) = 0xffffffffu;
    M32(teb + 0x04) = ht->stack_hi;
    M32(teb + 0x08) = ht->stack_lo;
    M32(teb + 0x18) = teb;
    M32(teb + 0x2c) = teb + 0x800;
    if (g_has_tls)
    {
        uint32_t len = g_tls_end - g_tls_start;
        uint32_t block = galloc_pages(len + g_tls_zero + 16);
        memcpy(gptr(block), gptr(g_tls_start), len);
        M32(teb + 0x800) = block;
    }
    ht->cpu.fs_base = teb;
    ht->cpu.esp = ht->stack_hi - 64;
    ht->cpu.host = ht;
    return ht;
}

void run_tls_callbacks(HostThread* ht, uint32_t reason)
{
    if (!g_has_tls || !g_tls_callbacks) return;
    for (uint32_t p = g_tls_callbacks; M32(p); p += 4)
    {
        uint32_t args[3] = {g_image_lo, reason, 0};
        fnv_guest_call(ht->cpu, M32(p), args, 3);
    }
}

// ---- generic stub for imports nobody implements yet --------------------------------------------------------------
const ImportInfo* g_stub_of[kHostFnMax];
std::atomic<bool> g_stub_seen[kHostFnMax];
void stub(FnvCpu& s)
{
    const ImportInfo* im = g_stub_of[fnv_host_current(s)];
    if (!g_stub_seen[fnv_host_current(s)].exchange(true))
        logf("[stub] %s!%s called (returns 0)\n", im->dll, im->real);
    s.eax = 0;
    s.esp += 4 + (im->cdecl_ ? 0 : im->arg_bytes);
}

// ---- host overrides (as host_web.cpp) ------------------------------------------------------------------------------
void p_SHGetFolderPathA(FnvCpu& s)
{
    strcpy(gbuf(harg(s, 4)), g_docs.c_str());
    hret(s, 0, 5);
}
uint32_t fake_module(const char* name)
{
    if (!name) return g_image_lo;
    uint32_t h = 2166136261u;
    for (const char* p = name; *p; ++p) h = (h ^ (uint32_t)tolower((unsigned char)*p)) * 16777619u;
    return 0x7e000000u + ((h & 0xff) << 16);
}
void p_GetModuleHandleA(FnvCpu& s) { hret(s, fake_module(harg(s, 0) ? gstr(harg(s, 0)) : nullptr), 1); }
void p_GetModuleHandleW(FnvCpu& s) { hret(s, harg(s, 0) ? 0x7e010000u : g_image_lo, 1); }
void p_LoadLibraryA(FnvCpu& s)
{
    logf("[posix] LoadLibraryA(%s)\n", gstr(harg(s, 0)));
    hret(s, fake_module(gstr(harg(s, 0))), 1);
}
void p_FreeLibrary(FnvCpu& s) { hret(s, 1, 1); }
uint32_t lookup_export(const char* name);
void p_GetProcAddress(FnvCpu& s)
{
    uint32_t name = harg(s, 1);
    if (name < 0x10000) { hret(s, 0, 2); return; }
    uint32_t v = lookup_export(gstr(name));
    logf("[posix] GetProcAddress(%s) -> %08x\n", gstr(name), v);
    hret(s, v, 2);
}
void p_GetModuleFileNameA(FnvCpu& s)
{
    uint32_t n = harg(s, 2);
    // the game sees a Windows-looking path: its own folder logic splits on backslashes
    std::string win = "C:\\Fallout3\\Fallout3.exe";
    strncpy(gbuf(harg(s, 1)), win.c_str(), n);
    hret(s, (uint32_t)std::min<size_t>(win.size(), n), 3);
}
void p_MessageBoxA(FnvCpu& s)
{
    logf("[posix] MessageBoxA: %s | %s\n", gstr(harg(s, 2)), gstr(harg(s, 1)));
    hret(s, 1, 4);
}
void p_ExitProcess(FnvCpu& s)
{
    logf("[posix] ExitProcess(%u)\n", harg(s, 0));
    host_exit((int)harg(s, 0));
}

// Memory: blocks from the window's page allocator, recorded here so commits and queries answer like Windows. Fixed-
// address reservations are granted inside the fixed area only (the game's heaps probe 16 MB-aligned addresses and fall
// back), as on the web host.
std::mutex g_vm_mx;
std::map<uint32_t, uint32_t> g_vm;               // base -> size
bool vm_owned(uint32_t addr, uint32_t size, uint32_t* base_out = nullptr, uint32_t* size_out = nullptr)
{
    auto it = g_vm.upper_bound(addr);
    if (it == g_vm.begin()) return false;
    --it;
    if (addr < it->first || (uint64_t)addr + size > (uint64_t)it->first + it->second) return false;
    if (base_out) *base_out = it->first;
    if (size_out) *size_out = it->second;
    return true;
}
bool vm_overlaps(uint32_t addr, uint32_t size)
{
    auto it = g_vm.lower_bound(addr);
    if (it != g_vm.end() && it->first < addr + size) return true;
    if (it != g_vm.begin() && (--it, it->first + it->second > addr)) return true;
    return false;
}
void p_VirtualAlloc(FnvCpu& s)
{
    uint32_t addr = harg(s, 0), size = harg(s, 1), type = harg(s, 2);
    if (size >= (32u << 20))
        logf("[posix] VirtualAlloc %u MB (%u bytes) at %08x type %#x (ret %08x)\n", size >> 20, size, addr, type,
             M32(s.esp));
    std::lock_guard<std::mutex> lk(g_vm_mx);
    if (addr)
    {
        bool commit_only = (type & 0x1000) && !(type & 0x2000);
        if (commit_only) { hret(s, vm_owned(addr, size) ? addr : 0, 4); return; }
        uint32_t rs = (size + 65535) & ~65535u;
        if (addr >= kFixedLo && (uint64_t)addr + rs <= kFixedHi && !(addr & 0xffff) && !vm_overlaps(addr, rs))
        {
            g_vm[addr] = rs;
            logf("[posix] fixed reservation %08x +%u KB granted\n", addr, rs >> 10);
            hret(s, addr, 4);
            return;
        }
        static uint32_t last_failed_size;
        if (rs != last_failed_size)
            logf("[posix] fixed reservation of %u KB at %08x refused (more probes may follow)\n", rs >> 10, addr);
        last_failed_size = rs;
        hret(s, 0, 4);
        return;
    }
    uint32_t p = gheap_pages(size);
    if (p) g_vm[p] = (size + 65535) & ~65535u;
    else logf("[posix] VirtualAlloc of %u KB: out of guest address space\n", size >> 10);
    hret(s, p, 4);
}
void p_VirtualFree(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_vm_mx);
    uint32_t addr = harg(s, 0), size = harg(s, 1), type = harg(s, 2);
    auto it = g_vm.find(addr);
    if ((type & 0x8000) && it != g_vm.end())   // MEM_RELEASE of a whole block
    {
        uint32_t rsize = it->second;
        g_vm.erase(it);
        if (addr >= kFixedLo && addr < kFixedHi) gheap_host_discard(addr, rsize);
        else gheap_pages_free(addr, rsize);
    }
    else if (type & 0x4000)                    // MEM_DECOMMIT
    {
        // Windows drops decommitted pages' contents: a later MEM_COMMIT of the range sees zero pages. The game's
        // MemoryManager heaps (0xAA5xxx-0xAA7xxx) decommit pages when they shrink and recommit them when they grow,
        // relying on that. Treating decommit as a no-op handed the stale data back as "fresh" heap memory, which the
        // allocator read as live blocks -> overlapping allocations -> random corrupt-object crashes.
        if (!size && it != g_vm.end()) size = it->second;                  // size 0 = the whole region from its base
        const uint32_t lo = addr & ~0xfffu;
        const uint64_t hi = ((uint64_t)addr + size + 0xfff) & ~0xfffull;   // every page touching [addr, addr+size)
        const bool ok = size && hi > lo && vm_owned(lo, (uint32_t)(hi - lo));
        // proof the old no-op mattered: count the non-zero bytes being wiped = data that used to come back on recommit
        uint64_t stale = 0;
        if (ok)
        {
            const uint8_t* q = (const uint8_t*)gptr(lo);
            for (uint64_t i = 0; i < hi - lo; ++i) stale += q[i] != 0;
            gheap_host_discard(lo, (uint32_t)(hi - lo));
        }
        static uint64_t n_dec, total_kb, stale_kb;
        ++n_dec; total_kb += (hi - lo) >> 10; stale_kb += stale >> 10;
        if (n_dec <= 10 || (n_dec & (n_dec - 1)) == 0)   // the first ten, then at powers of two
            logf("[posix] VirtualFree decommit #%llu %08x +%u KB from %08x: %s, %llu KB stale wiped "
                 "(totals: %llu KB decommitted, %llu KB stale)\n", (unsigned long long)n_dec, addr, size >> 10,
                 M32(s.esp), ok ? "zeroed" : "not ours, ignored", (unsigned long long)(stale >> 10),
                 (unsigned long long)total_kb, (unsigned long long)stale_kb);
    }
    hret(s, 1, 3);
}
void p_VirtualQuery(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_vm_mx);
    uint32_t addr = harg(s, 0), out = harg(s, 1), base, size;
    memset(gbuf(out), 0, 28);
    if (vm_owned(addr, 1, &base, &size))
    {
        M32(out) = addr & ~4095u; M32(out + 4) = base; M32(out + 8) = 4;
        M32(out + 12) = base + size - (addr & ~4095u); M32(out + 16) = 0x1000; M32(out + 20) = 4; M32(out + 24) = 0x20000;
    }
    else if (addr >= g_image_lo && addr < g_image_hi)
    {
        M32(out) = addr & ~4095u; M32(out + 4) = g_image_lo; M32(out + 8) = 0x80;
        M32(out + 12) = g_image_hi - (addr & ~4095u); M32(out + 16) = 0x1000; M32(out + 20) = 4; M32(out + 24) = 0x1000000;
    }
    else
    {
        M32(out) = addr & ~4095u; M32(out + 12) = 4096; M32(out + 16) = 0x2000; M32(out + 24) = 0x20000;
    }
    hret(s, 28, 3);
}

struct Override { const char* name; HostFn fn; };
const Override kHost[] = {
    {"SHGetFolderPathA", p_SHGetFolderPathA}, {"GetModuleHandleA", p_GetModuleHandleA},
    {"GetModuleHandleW", p_GetModuleHandleW}, {"GetModuleFileNameA", p_GetModuleFileNameA},
    {"LoadLibraryA", p_LoadLibraryA}, {"FreeLibrary", p_FreeLibrary}, {"GetProcAddress", p_GetProcAddress},
    {"MessageBoxA", p_MessageBoxA}, {"ExitProcess", p_ExitProcess}, {"VirtualAlloc", p_VirtualAlloc},
    {"VirtualFree", p_VirtualFree}, {"VirtualQuery", p_VirtualQuery},
};

const PalEntry* const* pal_groups()
{
    static const PalEntry* groups[] = {pal_kernel_entries(), pal_user_entries(), pal_input_entries(), pal_sound_entries(),
                                       pal_d3d9_entries(), pal_d3dx_entries(), nullptr};
    return groups;
}

uint32_t lookup_export(const char* name)
{
    static std::mutex mx;
    static std::map<std::string, uint32_t> done;
    std::lock_guard<std::mutex> lk(mx);
    auto it = done.find(name);
    if (it != done.end()) return it->second;
    uint32_t v = 0;
    for (const PalEntry* const* g = pal_groups(); *g && !v; ++g)
        for (const PalEntry* p = *g; p->name && !v; ++p)
            if (!strcmp(p->name, name)) v = fnv_host_register(p->name, p->fn);
    for (const Override& o : kHost)
        if (!v && !strcmp(o.name, name)) v = fnv_host_register(o.name, o.fn);
    done[name] = v;
    return v;
}

const ImportInfo* import_info(const char* dll, const char* name)
{
    for (const ImportInfo& im : kImports)
        if (!strcasecmp(im.dll, dll) && !strcmp(im.name, name)) return &im;
    return nullptr;
}

// ---- mapping the exe -----------------------------------------------------------------------------------------------
bool map_exe(const char* path)
{
    PalFile* f = pal_fs_open(path, "rb");
    if (!f) { logf("[posix] cannot open %s\n", path); return false; }
    std::string file;
    char chunk[1 << 16];
    for (size_t n; (n = pal_fs_read(chunk, sizeof chunk, f)) > 0;) file.append(chunk, n);
    pal_fs_close(f);
    const uint8_t* d = (const uint8_t*)file.data();
    uint32_t pe = *(const uint32_t*)(d + 0x3c), opt = pe + 24;
    uint16_t nsec = *(const uint16_t*)(d + pe + 6), optsize = *(const uint16_t*)(d + pe + 20);
    uint32_t base = *(const uint32_t*)(d + opt + 28), img = *(const uint32_t*)(d + opt + 56), hdrs = *(const uint32_t*)(d + opt + 60);
    if (base < kNullGuard || base + img > kHeapLo1)
    {
        logf("[posix] the exe (%08x-%08x) does not fit below the allocator (%08x)\n", base, base + img, kHeapLo1);
        return false;
    }
    memcpy(gptr(base), d, hdrs);
    for (int i = 0; i < nsec; ++i)
    {
        const uint8_t* sh = d + opt + optsize + 40 * i;
        uint32_t vsize = *(const uint32_t*)(sh + 8), rva = *(const uint32_t*)(sh + 12), rsize = *(const uint32_t*)(sh + 16),
                 raw = *(const uint32_t*)(sh + 20);
        memcpy(gptr(base + rva), d + raw, std::min(rsize, vsize ? vsize : rsize));
    }
    g_image_lo = base;
    g_image_hi = base + img;
    g_entry = base + *(const uint32_t*)(d + opt + 16);
    // The 1.7.0.3 exe in use carries the FOSE entry patch: the PE entry point lives in an added section and only does
    // LoadLibraryA("fose_1_7.dll") followed by a jmp to the real CRT entry. That loader has no meaning on the console
    // and is not part of the recompiled code, so follow its jump and start at the real entry (the security-cookie
    // thunk that then jumps to __tmainCRTStartup).
    {
        const uint8_t* e = (const uint8_t*)gptr(g_entry);
        if (e && e[0] == 0x60 && e[1] == 0x68 && e[6] == 0xff && e[7] == 0x15 && e[12] == 0x61 && e[13] == 0xe9)
        {
            int32_t rel;
            memcpy(&rel, e + 14, sizeof rel);
            const uint32_t real_entry = g_entry + 18 + rel;
            logf("[posix] entry %08x is the FOSE loader stub; real entry %08x\n", g_entry, real_entry);
            g_entry = real_entry;
        }
    }

    uint32_t tls_rva = *(const uint32_t*)(d + opt + 96 + 9 * 8);
    if (tls_rva)
    {
        uint32_t t = base + tls_rva;
        g_tls_start = M32(t); g_tls_end = M32(t + 4); g_tls_index = M32(t + 8); g_tls_callbacks = M32(t + 12);
        g_tls_zero = M32(t + 16);
        g_has_tls = true;
        M32(g_tls_index) = 0;
    }
    uint32_t imp = base + *(const uint32_t*)(d + opt + 96 + 1 * 8);
    int n = 0, pal = 0, host = 0, stubs = 0;
    for (uint32_t desc = imp; M32(desc + 12); desc += 20)
    {
        const char* dll = gstr(base + M32(desc + 12));
        uint32_t names = base + (M32(desc) ? M32(desc) : M32(desc + 16)), slots = base + M32(desc + 16);
        for (int k = 0; M32(names + 4 * k); ++k, ++n)
        {
            uint32_t e = M32(names + 4 * k);
            char ord[16];
            const char* nm;
            if (e & 0x80000000u) { snprintf(ord, sizeof ord, "#%u", e & 0xffff); nm = ord; }
            else nm = gstr(base + e + 2);
            const ImportInfo* im = import_info(dll, nm);
            const char* real = im ? im->real : nm;
            uint32_t v = 0;
            for (const PalEntry* const* g = pal_groups(); *g && !v; ++g)
                for (const PalEntry* p = *g; p->name && !v; ++p)
                    if (!strcmp(p->name, real)) { v = fnv_host_register(p->name, p->fn); ++pal; }
            for (const Override& o : kHost)
                if (!v && !strcmp(o.name, real)) { v = fnv_host_register(o.name, o.fn); ++host; }
            if (!v)
            {
                if (!im) { logf("[posix] no argument size for %s!%s\n", dll, nm); return false; }
                v = fnv_host_register(im->real, stub);
                g_stub_of[(v - fnv_host_base()) / 16] = im;
                ++stubs;
            }
            M32(slots + 4 * k) = v;
        }
    }
    logf("[posix] exe mapped at %08x-%08x, entry %08x, %d imports: %d PAL, %d host, %d stubs; TLS %s\n", g_image_lo,
         g_image_hi, g_entry, n, pal, host, stubs, g_has_tls ? "yes" : "no");
    return true;
}

// FO3: the plugin list. Every SHGetFolderPathA folder is the documents folder here, so the game reads
// <docs>/Fallout3/plugins.txt (Windows: %LOCALAPPDATA%\Fallout3). Without one only Fallout3.esm loads and the GOTY
// add-ons stay off; seed it once with the masters found in Data/, in the usual GOTY order.
//
// A list that already exists is *merged*, not replaced: any .esm/.esp sitting in Data/ that it does not name is
// appended. A save made with a mod needs that mod in the load order — without it the game loads unresolved forms, and
// a player's death in such a save spun the script engine until the heap was gone (the Steam saves that referenced
// Unofficial Fallout 3 Patch.esm and IMPACT.esp, neither of which was installed).
void seed_plugins()
{
    const std::string dir = g_docs + "/Fallout3", path = dir + "/plugins.txt";
    PalStat st;
    const bool existed = pal_fs_stat(path.c_str(), &st) && !st.dir;
    pal_fs_mkdir(dir.c_str());
    const std::string data = g_exe_path.substr(0, g_exe_path.find_last_of('/')) + "/Data/";
    std::string list;
    std::vector<std::string> have;
    auto add = [&](const std::string& name) {
        for (auto& h : have)
            if (!strcasecmp(h.c_str(), name.c_str())) return;
        have.push_back(name);
        list += name + "\r\n";
    };
    if (existed)
    {
        if (PalFile* f = pal_fs_open(path.c_str(), "rb"))
        {
            std::string cur;
            char buf[512];
            size_t n;
            while ((n = pal_fs_read(buf, sizeof buf, f)) > 0) cur.append(buf, n);
            pal_fs_close(f);
            size_t i = 0;
            while (i < cur.size())
            {
                size_t e = cur.find_first_of("\r\n", i);
                if (e == std::string::npos) e = cur.size();
                std::string line = cur.substr(i, e - i);
                i = e + 1;
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                while (!line.empty() && line.front() == ' ') line.erase(0, 1);
                if (line.empty() || line[0] == '#') continue;
                add(line);
            }
        }
    }
    else
        for (const char* esm : {"Fallout3.esm", "Anchorage.esm", "ThePitt.esm", "BrokenSteel.esm", "PointLookout.esm",
                                "Zeta.esm"})
            if (pal_fs_stat((data + esm).c_str(), &st) && !st.dir) add(esm);
    // the masters come first, in the GOTY order, even if the file had them in another order
    std::vector<std::string> found;
    if (pal_fs_list(data.c_str(), found))
    {
        static const char* const kOrder[] = {"Fallout3.esm", "Anchorage.esm", "ThePitt.esm", "BrokenSteel.esm",
                                             "PointLookout.esm", "Zeta.esm"};
        std::vector<std::string> rest;
        for (auto& name : found)
        {
            const size_t dot = name.find_last_of('.');
            if (dot == std::string::npos) continue;
            std::string ext = name.substr(dot);
            for (char& c : ext) c = (char)tolower((unsigned char)c);
            if (ext != ".esm" && ext != ".esp") continue;
            bool ordered = false;
            for (const char* o : kOrder) ordered |= !strcasecmp(o, name.c_str());
            if (!ordered) rest.push_back(name);
        }
        std::sort(rest.begin(), rest.end());
        // the masters first, in the GOTY order, then everything else in the order the file had, then the new mods
        std::vector<std::string> final_list, rest_have;
        for (auto& h : have)
        {
            bool is_master = false;
            for (const char* o : kOrder) is_master |= !strcasecmp(o, h.c_str());
            if (!is_master) rest_have.push_back(h);
        }
        for (const char* o : kOrder)
        {
            bool in_data = pal_fs_stat((data + o).c_str(), &st) && !st.dir;
            if (in_data) final_list.push_back(o);
        }
        for (auto& h : rest_have) final_list.push_back(h);
        for (auto& name : rest) final_list.push_back(name);
        std::vector<std::string> dedup;
        for (auto& n : final_list)
        {
            bool dup = false;
            for (auto& d : dedup) dup |= !strcasecmp(d.c_str(), n.c_str());
            if (!dup) dedup.push_back(n);
        }
        if (dedup.size() != have.size())
            logf("[posix] plugins.txt: %zu plugins in Data/, added the ones missing from the list\n", dedup.size());
        list.clear();
        for (auto& n : dedup) list += n + "\r\n";
        have = dedup;
    }
    if (existed && have.empty()) return;
    if (PalFile* f = pal_fs_open(path.c_str(), "w+b"))
    {
        pal_fs_write(list.data(), list.size(), f);
        pal_fs_close(f);
        logf("[posix] plugins.txt written (%zu bytes, %zu plugins)\n", list.size(), have.size());
    }
}

void seed_prefs()
{
    // The PC launcher writes the display mode before running FalloutNV.exe; a fresh documents folder has no launcher.
    std::string dir = g_docs + "/My Games/Fallout3";
    pal_fs_mkdir((g_docs + "/My Games").c_str());
    pal_fs_mkdir(dir.c_str());
    PalStat st;
    // a FALLOUT.INI left nearly empty (an earlier build copied Fallout_default.ini without its contents): remove it
    // so the game copies it again
    const std::string ini = dir + "/FALLOUT.INI";
    if (pal_fs_stat(ini.c_str(), &st) && !st.dir && st.size < 1024)
    {
        logf("[posix] FALLOUT.INI is only %llu bytes: removed, the game makes a new one\n", (unsigned long long)st.size);
        pal_fs_remove(ini.c_str());
    }
    const std::string path = dir + "/FalloutPrefs.ini";
#if defined(__SWITCH__) && defined(__SWITCH2__)
    // the Switch 2 runs at the launcher's highest preset (VeryHigh.ini beside the exe: 4x MSAA, 15x anisotropy, shadows,
    // full fade distances, water reflections) at 1080p. A prefs file an earlier build seeded with the display mode
    // alone (a few lines) is upgraded; one the game or the player has filled in is left alone.
    if (pal_fs_stat(path.c_str(), &st) && !(st.size < 300)) return;
    std::string preset;
    const std::string vh = g_exe_path.substr(0, g_exe_path.find_last_of('/')) + "/VeryHigh.ini";
    if (PalFile* f = pal_fs_open(vh.c_str(), "rb"))
    {
        char buf[4096];
        size_t n;
        while ((n = pal_fs_read(buf, sizeof buf, f)) > 0) preset.append(buf, n);
        pal_fs_close(f);
    }
    const char* size = "iSize W=1920\r\niSize H=1080\r\n";           // the handheld screen's native size
#elif defined(__SWITCH__)
    // the Switch 1 runs the game's High preset (High.ini beside the exe) at the handheld screen's native 1280x720.
    // A prefs file an earlier build seeded with the display mode alone (a few lines) is upgraded; one the game or the
    // player has filled in is left alone.
    if (pal_fs_stat(path.c_str(), &st) && !(st.size < 300)) return;
    std::string preset;
    const std::string high = g_exe_path.substr(0, g_exe_path.find_last_of('/')) + "/High.ini";
    if (PalFile* f = pal_fs_open(high.c_str(), "rb"))
    {
        char buf[4096];
        size_t n;
        while ((n = pal_fs_read(buf, sizeof buf, f)) > 0) preset.append(buf, n);
        pal_fs_close(f);
    }
    const char* size = "iSize W=1280\r\niSize H=720\r\n";
#else
    if (pal_fs_stat(path.c_str(), &st)) return;
    std::string preset;
    const char* size = "iSize W=1280\r\niSize H=720\r\n";
#endif
    if (PalFile* file = pal_fs_open(path.c_str(), "w+b"))
    {
        std::string prefs = std::string("[Display]\r\nbFull Screen=0\r\n") + size + "sD3DDevice=\"" +
                            pal_d3d9_adapter_name() + "\"\r\n";
        // the preset's own [Display] keys follow ours (the game takes the first of a key it finds in a section)
        size_t at = preset.find("[Display]");
        if (at != std::string::npos) preset.erase(at, 9);
        prefs += preset;
        pal_fs_write(prefs.data(), prefs.size(), file);
        pal_fs_close(file);
#if defined(__SWITCH__) && !defined(__SWITCH2__)
        logf("[posix] FalloutPrefs.ini written (%s)\n", preset.empty() ? "display mode only" : "High preset, 720p");
#else
        logf("[posix] FalloutPrefs.ini written (%s)\n", preset.empty() ? "display mode only" : "VeryHigh preset, 1080p");
#endif
    }
}

void dump_guest_stack(FnvCpu& s, HostThread* ht)
{
    for (int i = 0; i < 16 && ht && s.esp + 4u * i + 16u <= ht->stack_hi; i += 4)
        logf("[posix]   [esp+%02x] %08x %08x %08x %08x\n", 4 * i, M32(s.esp + 4 * i), M32(s.esp + 4 * i + 4),
             M32(s.esp + 4 * i + 8), M32(s.esp + 4 * i + 12));
    if (ht)
        for (uint32_t p = s.esp, shown = 0; p >= ht->stack_lo && p + 4 <= ht->stack_hi && shown < 24; p += 4)
        {
            uint32_t v = M32(p);
            if (v >= g_image_lo + 0x1005 && v < 0x00fdf000u && M8(v - 5) == 0xe8)
            {
                logf("[posix]   guest stack +%04x: return to %08x\n", p - s.esp, v);
                ++shown;
            }
        }
}

// a fault inside the window is a guest bug (or a missing piece of the PAL): report it in guest terms
void report_fault(const char* what, uintptr_t a)
{
    uintptr_t base = (uintptr_t)FNV_G(0);
    if (a >= base && a - base < (1ull << 32))
        logf("[posix] %s at guest address %08x\n", what, (uint32_t)(a - base));
    else
        logf("[posix] %s at host address %p (outside the guest window)\n", what, (void*)a);
    if (t_ht)
    {
        FnvCpu& s = t_ht->cpu;
        logf("[posix] last synced guest state: eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x\n",
             s.eax, s.ecx, s.edx, s.ebx, s.esp, s.ebp, s.esi, s.edi);
        dump_guest_stack(s, t_ht);
    }
}
#ifndef __SWITCH__
void on_fault(int sig, siginfo_t* si, void*)
{
    report_fault(sig == SIGSEGV ? "segfault" : "bus error", (uintptr_t)si->si_addr);
    _exit(3);
}
#endif

void host_flush_log_locked() { if (g_log) fflush(g_log); }
void watch_boot(void*)
{
    bool g_tap_intro = getenv("FNV_SKIP_INTRO") != nullptr;   // set by host_window_switch.cpp, after this thread starts
    const char* exit_at = getenv("FNV_EXIT_AT");
    uint32_t want = !exit_at ? 0 : !strcmp(exit_at, "world") ? (uint32_t)kBootWorld : (uint32_t)kBootMenu;
    double timeout = getenv("FNV_TIMEOUT") ? atof(getenv("FNV_TIMEOUT")) : 0;
    uint32_t seen = 0;
    for (int tick = 0;; ++tick)
    {
        usleep(100000);
#ifdef __SWITCH__
        reap_finished_threads();                       // the game starts and stops threads while streaming; their stacks
                                                       // are malloc memory, so free them once the thread has exited
        if (tick % 10 == 0) host_flush_log();
#endif
        // intro=1: the opening title cards answer to a key press, so tap Escape once they are on screen (by presented
        // frame, not by wall clock: the cards only appear after the game has loaded)
        if (!g_tap_intro && getenv("FNV_SKIP_INTRO")) g_tap_intro = true;
        if (g_tap_intro && g_pal_boot.stage < kBootMenu)
        {
            // The opening cards (PLEASE STAND BY, Bethesda, legal) answer to a key press and the game takes tens of
            // seconds to reach them, so keep tapping until the main menu actually exists (stage kBootMenu) instead of
            // six fixed attempts. Escape only: it dismisses the cards and cannot start a game if one lands after the
            // menu appeared (Space/Return could activate New Game).
            static int taps = 0, held = 0;
            static uint64_t down_at = 0;
            const uint64_t fr = rvk_present_count();
            if (held)
            {
                if (fr >= down_at + 3)
                {
                    pal_input_key(held, false);
                    held = 0;
                }
            }
            else if (taps < 400 && fr >= 30u + 45u * (uint64_t)taps)
            {
                held = 0x01;                            // DIK_ESCAPE
                pal_input_key(held, true);
                down_at = fr ? fr : 1;
                if (taps < 8 || taps % 10 == 0)
                    logf("[switch] intro: escape tap %d at frame %llu\n", taps + 1, (unsigned long long)fr);
                ++taps;
            }
        }
        double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
        uint32_t st = g_pal_boot.stage;
        if (st != seen)
        {
            static const char* names[] = {"", "main started", "main menu", "in the world", "on the porch"};
            logf("[posix] %.1f s: %s (%u blocks, %u KB read)\n", t, st < 5 ? names[st] : "?", g_pal_boot.fetches,
                 g_pal_boot.kb);
            seen = st;
            if (want && st >= want)
            {
                GheapStats g = gheap_stats();
                logf("[posix] reached the requested stage; guest memory: %llu MB in pages, %llu blocks, %llu MB free\n",
                     (unsigned long long)(g.pages_used >> 20), (unsigned long long)g.blocks_used,
                     (unsigned long long)(g.pages_free >> 20));
                host_exit(0);
            }
        }
        // Exit Game: the main loop ends when OSGlobals' quit flag (its byte 1, quitRequested; FO3 OSGlobals* at 0x0107a0d4, FNV 0x011dea0c) is set, and the
        // game's own shutdown after it hangs (a worker spins on a semaphore the shutdown already closed). End here
        // instead, as PC "fast exit" mods do: file writes finish first (host_exit), nothing is lost
#ifndef __SWITCH__
        static const double quit_at = getenv("FNV_TEST_QUIT") ? atof(getenv("FNV_TEST_QUIT")) : 0;   // tests: as qqq does
        if (quit_at > 0 && t > quit_at && st >= kBootWorld && M32(0x0107a0d4u)) M8(M32(0x0107a0d4u) + 1) = 1;
#endif
        if (st >= kBootMain)
            if (uint32_t main = M32(0x0107a0d4u))
                if (M8(main + 1))
                {
                    logf("[posix] the game quit (Exit Game): ending without its shutdown\n");
                    usleep(300000);                  // the frame in progress finishes
                    host_exit(0);
                }
        if (timeout > 0 && t > timeout)
        {
            logf("[posix] timeout after %.0f s at stage %u\n", t, st);
            host_exit(4);
        }
    }
}

// A sampling profiler for the game's main thread: every millisecond, the return addresses on its guest stack (the
// calls in progress). Every 10 s the log gets the most frequent innermost one (where the time goes) and the most
// frequent anywhere on the stack (inclusive: the subsystems). On the console always (fo3_settings.ini: profile=0
// turns it off); on PC with FNV_PROFILE=1.
std::atomic<bool> g_profile{false};
std::string g_prof_path;                             // FNV_PROFILE_STACK: where the per-function counts go
#ifdef FNV_PROFILE_STACK
// Built with -DFNV_PROFILE_STACK (fnv_recomp.h): the main thread's shadow call stack names the recompiled function
// running, whatever called it (direct, virtual or through a table), and the platform-layer call it is in. Every 10 s
// the interval's counts go to fnv_prof.txt next to the log (FNV_PROFILE_FILE on PC), all functions, for
// tools/prof_report.py:
//   I <interval> <seconds since start> <samples> <samples outside guest code>
//   F <addr> <self> <inclusive> [platform-layer name]
//   E <caller> <callee> <self samples of callee under that caller>
//   C <host function> <calls from the main thread in the interval> <name>
void profiler(void*)
{
    struct Counts { uint32_t self = 0, incl = 0; };
    std::map<uint32_t, Counts> fn;
    std::map<uint64_t, uint32_t> edge;
    uint32_t samples = 0, outside = 0, interval = 0;
    const auto t_start = std::chrono::steady_clock::now();
    auto last = t_start;
    FILE* out = g_prof_path.empty() ? nullptr : fopen(g_prof_path.c_str(), "w");
    if (!out && !g_prof_path.empty()) logf("[prof] cannot write %s\n", g_prof_path.c_str());
    const uint32_t hb = fnv_host_base();
    uint32_t stack[1024];
    for (;;)
    {
        usleep(1000);
        HostThread* ht = g_main_ht;
        if (!ht) continue;
        const uint32_t d = std::min<uint32_t>(__atomic_load_n(&ht->cpu.prof_depth, __ATOMIC_ACQUIRE), FNV_PROF_MASK + 1);
        for (uint32_t i = 0; i < d; ++i) stack[i] = ht->cpu.prof_stack[i];
        ++samples;
        if (d == 0) ++outside;
        else
        {
            ++fn[stack[d - 1]].self;
            if (d >= 2) ++edge[(uint64_t)stack[d - 2] << 32 | stack[d - 1]];
            for (uint32_t i = 0; i < d; ++i)       // inclusive: once per sample however often it recurses
            {
                bool dup = false;
                for (uint32_t j = i + 1; j < d && !dup; ++j) dup = stack[j] == stack[i];
                if (!dup) ++fn[stack[i]].incl;
            }
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - last < std::chrono::seconds(10)) continue;
        last = now;
        const double t = std::chrono::duration<double>(now - t_start).count();
        std::vector<std::pair<uint32_t, Counts>> v(fn.begin(), fn.end());
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.self > b.second.self; });
        std::string line = "[prof] self:";
        char item[48];
        for (size_t i = 0; i < v.size() && i < 12; ++i)
        {
            snprintf(item, sizeof item, " %08x %.1f%%", v[i].first, samples ? v[i].second.self * 100.0 / samples : 0);
            line += item;
        }
        logf("[prof] interval %u: %u samples of the game's main thread, %u outside guest code\n%s\n", interval, samples,
             outside, line.c_str());
        if (out)
        {
            fprintf(out, "I %u %.1f %u %u\n", interval, t, samples, outside);
            for (auto& [a, c] : v)
                if (a >= hb) fprintf(out, "F %08x %u %u %s\n", a, c.self, c.incl, fnv_host_name(a));
                else fprintf(out, "F %08x %u %u\n", a, c.self, c.incl);
            for (auto& [k, n] : edge)
                if (n >= 2) fprintf(out, "E %08x %08x %u\n", (uint32_t)(k >> 32), (uint32_t)k, n);
            for (uint32_t i = 0; i < fnv_host_count(); ++i)          // main-thread platform calls in the interval
                if (uint32_t n = fnv_host_calls_take(i)) fprintf(out, "C %08x %u %s\n", hb + 16u * i, n, fnv_host_name(hb + 16u * i));
            fflush(out);
        }
        ++interval;
        fn.clear();
        edge.clear();
        samples = outside = 0;
    }
}
#else
void profiler(void*)
{
    std::map<uint32_t, uint32_t> self, incl;
    uint32_t samples = 0;
    auto last = std::chrono::steady_clock::now();
    for (;;)
    {
        usleep(1000);
        HostThread* ht = g_main_ht;
        if (!ht) continue;
        const uint32_t esp = ht->cpu.esp, lo = ht->stack_lo, hi = ht->stack_hi;
        if (esp < lo || esp >= hi) continue;
        ++samples;
        uint32_t seen[32], n = 0;
        for (uint32_t p = esp; p + 4 <= hi && p < esp + 0x4000 && n < 32; p += 4)
        {
            uint32_t v = M32(p);
            if (v >= g_image_lo + 0x1005 && v < 0x00fdf000u && M8(v - 5) == 0xe8)
            {
                if (n == 0) ++self[v];
                bool dup = false;
                for (uint32_t i = 0; i < n; ++i) dup |= seen[i] == v;
                if (!dup) { ++incl[v]; seen[n++] = v; }
            }
        }
        if (std::chrono::steady_clock::now() - last < std::chrono::seconds(10)) continue;
        last = std::chrono::steady_clock::now();
        auto top = [&](std::map<uint32_t, uint32_t>& m, const char* what) {
            std::vector<std::pair<uint32_t, uint32_t>> v(m.begin(), m.end());
            std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
            std::string line = std::string("[prof] ") + what + ":";
            char item[32];
            for (size_t i = 0; i < v.size() && i < 16; ++i)
            {
                snprintf(item, sizeof item, " %08x %u%%", v[i].first, samples ? v[i].second * 100 / samples : 0);
                line += item;
            }
            logf("%s\n", line.c_str());
        };
        logf("[prof] %u samples of the game's main thread\n", samples);
        top(self, "innermost call");
        top(incl, "anywhere on the stack");
        self.clear();
        incl.clear();
        samples = 0;
    }
}
#endif
#ifdef __SWITCH__
// Hang watchdog (Switch): a freeze leaves no trace in megaton.log, because the log only reaches the card once a second and
// a stuck game can starve that thread too. When no frame has been presented for 8 s (again at 16 and 24 s), this writes
// every game thread's guest call stack and its last platform call to megaton_hang.log, through its own FILE and without
// taking any lock a stuck thread could hold. It runs above the game threads' priority, so a spinning thread can't
// starve it. Return addresses come from a scan of each guest stack (as the profiler does), so some may be stale.
std::string g_hang_path;
static bool hang_retaddr(uint32_t v)
{
    if (v < g_image_lo + 0x1005 || v >= 0x00fdf000u) return false;
    return M8(v - 5) == 0xe8 || M8(v - 6) == 0xff || M8(v - 2) == 0xff || M8(v - 3) == 0xff;
}
static void hang_dump(int seconds)
{
    if (g_log_mx.try_lock()) { if (g_log) fflush(g_log); g_log_mx.unlock(); }   // the main log's last lines, if free
    FILE* f = fopen(g_hang_path.c_str(), "a");
    if (!f) return;
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
    fprintf(f, "==== no frame for %d s (%.1f s since start, %llu frames, stage %u) ====\n", seconds, t,
            (unsigned long long)rvk_present_count(), (unsigned)g_pal_boot.stage);
    const int n = std::min<int>(g_nthreads.load(), 256);
    for (int i = 0; i < n; ++i)
    {
        HostThread* ht = g_all_threads[i];
        if (!ht) continue;
        const uint32_t esp = ht->cpu.esp, lo = ht->stack_lo, hi = ht->stack_hi;
        const uint32_t hb = fnv_host_base() + 16u * ht->cpu.host_index;
        fprintf(f, "thread %d%s esp=%08x eax=%08x ecx=%08x edx=%08x last platform call: %s\n", i,
                ht == g_main_ht ? " (main)" : "", esp, ht->cpu.eax, ht->cpu.ecx, ht->cpu.edx, fnv_host_name(hb));
        if (esp < lo || esp >= hi) { fprintf(f, "  (esp outside its stack)\n"); continue; }
        int shown = 0;
        for (uint32_t p = esp; p + 4 <= hi && p < esp + 0x3000 && shown < 28; p += 4)
        {
            const uint32_t v = M32(p);
            if (!hang_retaddr(v)) continue;
            fprintf(f, "%s%08x", shown % 8 ? " " : "  ", v);
            if (++shown % 8 == 0) fputc('\n', f);
        }
        if (shown % 8) fputc('\n', f);
    }
    fclose(f);
}
// Stall watch (Switch): a freeze shorter than the hang watchdog's 8 s leaves no trace at all. This samples the presented
// frame counter every 25 ms and, when it has not moved for 250 ms, records where the game's main thread is; when the
// frames come back it writes one line with the duration and that call. That is what tells a level load (a file read), a
// pipeline compile (the thread is in Present, waiting for the renderer) and a guest-side stall (no platform call) apart.
static double stall_ms()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g_t0).count();
}
void stall_watch(void*)
{
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x20);
    uint64_t last = rvk_present_count();
    bool in = false;
    double t0 = 0, last_report = 0;
    uint32_t live0 = 0;
    std::string where;
    uint32_t ret = 0, esp = 0;
    // the return addresses on the main thread's guest stack, as one string (mappable with f3_decomp)
    auto chain = [](uint32_t from, char* out, size_t n) {
        out[0] = 0;
        if (!g_main_ht || from < g_main_ht->stack_lo || from >= g_main_ht->stack_hi) return;
        size_t used = 0;
        int shown = 0;
        for (uint32_t p = from; p + 4 <= g_main_ht->stack_hi && p < from + 0x1000 && shown < 8; p += 4)
        {
            const uint32_t v = M32(p);
            if (!hang_retaddr(v)) continue;
            used += (size_t)snprintf(out + used, n - used, "%s%08x", shown ? " " : "", v);
            ++shown;
        }
    };
    for (;;)
    {
        svcSleepThread(25000000ll);
        const uint64_t now = rvk_present_count();
        if (now != last)
        {
            if (in && stall_ms() - t0 >= 250.0)
            {
                char stk[200];
                chain(esp, stk, sizeof stk);
                logf("[stall] %.0f ms with no frame (frame %llu): main thread in %s, ret %08x esp %08x stack %s\n",
                     stall_ms() - t0, (unsigned long long)now, where.c_str(), ret, esp, stk);
            }
            last = now;
            in = false;
            continue;
        }
        static bool traced = false;          // allocation-site sampling turned on for this stall
        static int site_dumps = 0;
        if (!in)
        {
            in = true;
            t0 = stall_ms();
            last_report = 0;
            live0 = fnv_memmgr_live();
            where.clear();
            traced = false;
            site_dumps = 0;
        }
        if (g_main_ht)
        {
            const uint32_t e = g_main_ht->cpu.esp, call = fnv_main_host_call();
            const bool inside = e >= g_main_ht->stack_lo && e < g_main_ht->stack_hi;
            ret = inside ? M32(e) : 0;
            esp = e;
            if (inside && call)
                where = fnv_host_name(fnv_host_base() + 16u * (call - 1));
            else if (inside)
                where = "the game's own code (no platform call)";
        }
        // while it lasts, one line a second with the same information: a run of these is the trace of the loop
        const double d = stall_ms() - t0;
        // A freeze that keeps allocating is a runaway loop: sample the allocation sites and dump them, so the log
        // names the loop (the periodic stats cannot run while the game thread is stuck inside it).
        if (!traced && d > 15000.0 && fnv_memmgr_live() - live0 > 300000u)
        {
            traced = true;
            fnv_memmgr_trace(true);
            logf("[stall] runaway allocation: sampling allocation sites\n");
        }
        if (traced && site_dumps < 3 && d > 20000.0 + site_dumps * 15000.0)
        {
            ++site_dumps;
            fnv_memmgr_report_sites();
        }
        // A freeze that keeps creating blocks is a runaway loop, not a load: it will never finish and the console stays
        // locked. Say so and leave cleanly after a minute (the save on the card is untouched).
        if (d > 60000.0 && fnv_memmgr_live() - live0 > 2000000u)
        {
            logf("[stall] runaway: %.0f s without a frame and %u blocks created; closing cleanly\n", d / 1000.0,
                 (unsigned)(fnv_memmgr_live() - live0));
            host_exit(0);
        }
        if (d - last_report >= 1000.0)
        {
            last_report = d;
            char stk[200];
            chain(esp, stk, sizeof stk);
            logf("[stall] still %.0f ms: %s esp %08x stack %s\n", d, where.empty() ? "?" : where.c_str(), esp, stk);
        }
    }
}
void hang_watch(void*)
{
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x20);   // above the game's threads (libnx default 0x2c)
    uint64_t last = 0;
    int still = 0, dumps = 0;
    for (;;)
    {
        svcSleepThread(1000000000ll);
        const uint64_t frames = rvk_present_count();
        if (frames != last || frames == 0) { last = frames; still = 0; continue; }
        ++still;
        if (still % 8 == 0 && still <= 24 && dumps < 6) { ++dumps; hang_dump(still); }
    }
}
#endif
void start_profiler(bool on)
{
    if (on && !g_profile.exchange(true)) fnv_host_spawn_stack(profiler, nullptr, 1u << 20);
}

void* game_main(void*)
{
    host_thread_place(1);
    logf("[posix] game thread started\n");
    seed_prefs();
    seed_plugins();
    {   // FO3 builds FALLOUT.INI from Fallout_default.ini beside the exe; without either it crashes during start-up
        PalStat st;      // (a null call at 0x00beb7dc right after CreateDevice), so say what is missing first
        const std::string dir = g_exe_path.substr(0, g_exe_path.find_last_of('/'));
        if (!pal_fs_stat((dir + "/Fallout_default.ini").c_str(), &st) &&
            !pal_fs_stat((g_docs + "/My Games/Fallout3/FALLOUT.INI").c_str(), &st))
            logf("[posix] MISSING: %s/Fallout_default.ini. Copy Fallout_default.ini (and VeryHigh.ini) from the PC "
                 "install next to Fallout3.exe; the game crashes at start-up without it\n", dir.c_str());
    }
    logf("[posix] display settings in place\n");
    t_ht = g_main_ht = new_thread(16u << 20);
    fnv_time_host_calls(t_ht->cpu);                 // the perf log's "in the platform layer" share
    run_tls_callbacks(t_ht, 1);
    pal_boot_stage(kBootMain);
    logf("[posix] calling the original entry point %08x\n", g_entry);
    g_log_batched = true;
    uint32_t r = fnv_guest_call(t_ht->cpu, g_entry, nullptr, 0);
    logf("[posix] entry point returned %u\n", r);
    host_exit((int)r);
}

void start_ring_dump(const char* path)
{
    pal_d3d_enable_ring(64u << 20);
    static FILE* f = fopen(path, "wb");
    static int limit = getenv("FNV_RING_FRAMES") ? atoi(getenv("FNV_RING_FRAMES")) : 600;
    fnv_host_spawn_stack([](void*) {
        D3dRing* r = pal_d3d_ring();
        int frames = 0;
        for (;;)
        {
            uint32_t rd = r->read, w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
            if (rd == w) { usleep(200); continue; }
            uint32_t op = M32(r->data + rd), len = M32(r->data + rd + 4);
            if (op == OP_WRAP) { __atomic_store_n(&r->read, 0u, __ATOMIC_RELEASE); continue; }
            if (f && frames < limit) fwrite(gptr(r->data + rd), 1, 8 + len, f);
            if (op == OP_PRESENT) { __atomic_add_fetch(&r->frames_done, 1, __ATOMIC_RELEASE); pal_frame_done_notify(); }
            if (op == OP_PRESENT && ++frames == limit && f) { fclose(f); f = nullptr; logf("[posix] ring dump done\n"); }
            __atomic_store_n(&r->read, rd + 8 + len, __ATOMIC_RELEASE);
        }
    }, nullptr, 1u << 20);
}
} // namespace

void profiler_start(bool on) { start_profiler(on); }   // host_window_switch.cpp (fo3_settings.ini)

// ---- guest memory for the PAL ----------------------------------------------------------------------------------------
void (*fnv_evict_hook)(uint32_t want) = nullptr;
uint32_t fnv_host_cpu_mhz, fnv_host_gpu_mhz, fnv_host_emc_mhz;
uint32_t fnv_galloc(uint32_t size, bool zero)
{
    uint32_t p = gheap_alloc(size ? size : 1, zero);
    if (!p && fnv_evict_hook)
    {
        fnv_evict_hook(size);                        // the PAL drops what it can rebuild (texture CPU copies)
        p = gheap_alloc(size ? size : 1, zero);
    }
    // A failing allocation under pressure is usually asked for again in a loop: logging every one of them wrote 20 MB
    // to the card in a few seconds and made the stall far worse than the shortage itself.
    if (!p)
    {
        static std::atomic<uint32_t> n{0};
        const uint32_t i = n.fetch_add(1, std::memory_order_relaxed);
        if (i < 32 || i % 100000 == 0) logf("[posix] guest allocation of %u bytes failed (%u so far)\n", size, i + 1);
    }
    return p;
}
void fnv_gfree(uint32_t p) { gheap_free(p); }
#ifdef __SWITCH__
void gheap_host_discard(uint32_t p, uint32_t size) { memset(gptr(p), 0, size); }   // memory stays ours: just zero it
#else
void gheap_host_discard(uint32_t p, uint32_t size) { madvise(gptr(p), size, MADV_DONTNEED); }
#endif

// ---- runtime and PAL hooks -------------------------------------------------------------------------------------------
// the log to the card now (the Switch batches it; host_window_switch.cpp calls this before exiting)
void host_flush_log()
{
    std::lock_guard<std::mutex> lk(g_log_mx);
    host_flush_log_locked();
}
#ifdef __SWITCH__
bool host_window_request_exit(int code);           // host_window_switch.cpp
#endif
// profile-guided builds (clang -fprofile-instr-generate, GCC -fprofile-generate): the counters are written at exit(),
// which _exit skips, so host_exit writes them itself; in other builds these symbols are absent
extern "C" int __llvm_profile_write_file(void) __attribute__((weak));
extern "C" void __gcov_dump(void) __attribute__((weak));

void host_profile_flush()
{
    if (__llvm_profile_write_file) __llvm_profile_write_file();
    if (__gcov_dump) __gcov_dump();
}

[[noreturn]] void host_exit(int code)
{
    host_profile_flush();
#ifdef __SWITCH__
    if (host_window_request_exit(code))             // the main thread ends the process; this thread waits for it
        for (;;) svcSleepThread(1000000000ll);
#endif
    pal_fs_quiesce();
    host_flush_log();
    _exit(code);
}
uint32_t fnv_host_base() { return 0xf0000000u; }
void fnv_host_log(const char* text) { logf("%s", text); }
bool fnv_host_is_main_thread() { return t_ht && t_ht == g_main_ht; }
// ---- bad-dispatch diagnostic ---------------------------------------------------------------------------------------
// An indirect call/jump landed on an address with no function: the object it dispatched through has a corrupted
// vtable / function-pointer slot (seen: a null, a .text address, a float). This dumps the object and vtable memory and
// finds which slot held the garbage, to pin down the corruption. It runs only at a crash, so it costs nothing normally.
// Essentials (registers, [ecx]/[edx], the stack) are logged and flushed first; the heavier memory dumps come last, so a
// fault inside a dump still leaves the essentials on the card.
static void diag_flush() { if (g_log) fflush(g_log); }
static bool diag_ptr(uint32_t p) { return p >= 0x00010000u && p < 0x7f000000u; }   // a plausibly-mapped guest pointer
static void diag_dump(const char* tag, uint32_t base, int dwords)
{
    if (!diag_ptr(base)) { logf("[diag]   %s=%08x: not a plausible pointer\n", tag, base); diag_flush(); return; }
    for (int i = 0; i < dwords; i += 4)
    {
        diag_flush();   // before each (possibly faulting) line, so earlier lines survive a fault
        logf("[diag]   %s+%02x: %08x %08x %08x %08x\n", tag, i * 4,
             M32(base + (i + 0) * 4u), M32(base + (i + 1) * 4u), M32(base + (i + 2) * 4u), M32(base + (i + 3) * 4u));
    }
    diag_flush();
}
static void diag_scan(const char* tag, uint32_t base, int dwords, uint32_t want)
{
    if (!diag_ptr(base)) return;
    for (int i = 0; i < dwords; ++i)
    {
        diag_flush();
        if (M32(base + (uint32_t)i * 4u) == want) { logf("[diag]   >>> garbage target %08x sits at %s+0x%x\n", want, tag, i * 4); diag_flush(); }
    }
}
// fnv-native's MemoryManager replacement (hook_memmgr.cpp) says whether a value is a freed/live heap block and who
// allocated/freed it; weak, so builds without that hook still link.
void fnv_memmgr_explain(const char* reg, uint32_t v) __attribute__((weak));
void fnv_host_unknown(FnvCpu& s, uint32_t addr)
{
    const uint32_t ret = M32(s.esp);                     // the lifted call site (return address just pushed)
    const char* cls = addr < 0x00010000u ? "near-null" :
                      (addr >= 0x00400000u && addr < 0x01000000u) ? "code range, but no function there" :
                      "NOT code (data / float / wild)";
    logf("[diag] ==== bad dispatch: target=%08x (%s), from call site %08x ====\n", addr, cls, ret);
    logf("[diag]   eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x ebp=%08x esp=%08x\n",
         s.eax, s.ebx, s.ecx, s.edx, s.esi, s.edi, s.ebp, s.esp);
    const uint32_t ecx_vt = diag_ptr(s.ecx) ? M32(s.ecx) : 0;   // [this] — the crash instruction already read this, so safe
    logf("[diag]   [ecx]=%08x %s ; [edx]=%08x\n", ecx_vt,
         ecx_vt >= 0x01000000u ? "(plausible vtable)" : "(NOT a vtable -> this object is corrupt)",
         diag_ptr(s.edx) ? M32(s.edx) : 0);
    diag_flush();
    if (fnv_memmgr_explain)                               // is the object / vtable / target a freed heap block?
    {
        fnv_memmgr_explain("target", addr);
        fnv_memmgr_explain("eax", s.eax); fnv_memmgr_explain("ecx", s.ecx); fnv_memmgr_explain("edx", s.edx);
        fnv_memmgr_explain("esi", s.esi); fnv_memmgr_explain("edi", s.edi);
        if (diag_ptr(s.esi)) fnv_memmgr_explain("[esi]", M32(s.esi));
        diag_flush();
    }
    dump_guest_stack(s, t_ht);                            // bounds-checked against the thread stack (safe)
    diag_flush();
    diag_dump("ecx", s.ecx, 16);                          // the object (this)
    diag_dump("edx", s.edx, 16);                          // the vtable / functor the call indexed
    if (diag_ptr(ecx_vt) && ecx_vt != s.edx) diag_dump("[ecx]", ecx_vt, 16);
    diag_scan("ecx", s.ecx, 48, addr);                    // which slot held the garbage target?
    diag_scan("edx", s.edx, 48, addr);
    if (diag_ptr(ecx_vt) && ecx_vt != s.edx) diag_scan("[ecx]", ecx_vt, 48, addr);
    diag_flush();
    fnv_rtrap(s, addr, "dispatch to an address with no function");
}
[[noreturn]] void fnv_host_fatal(FnvCpu& s, uint32_t addr, const char* what)
{
    logf("[posix] stopping: %s at %08x (guest esp %08x)\n", what, addr, s.esp);
    dump_guest_stack(s, t_ht);
    host_exit(3);
}
uint32_t fnv_host_thread_main(uint32_t fn, uint32_t arg)
{
    t_ht = new_thread(4u << 20);
    run_tls_callbacks(t_ht, 2);
    uint32_t args[1] = {arg};
    return fnv_guest_call(t_ht->cpu, fn, args, 1);
}
// Cores (Switch): libnx starts every thread on the process's default core and Horizon never moves it, so without
// this the game's main thread, the renderer, the mixer and every game thread share one core. Each thread places
// itself as it starts: the game's main thread on a core of its own, the renderer on another, every other thread
// spread over the remaining cores (allowed to run anywhere except the main thread's core).
#ifdef __SWITCH__
struct CorePlan { uint64_t mask = 0; int main = -1, renderer = -1; std::vector<int> others; };
const CorePlan& core_plan()
{
    static const CorePlan plan = [] {
        CorePlan p;
        svcGetInfo(&p.mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
        std::vector<int> cores;
        for (int c = 0; c < 64; ++c)
            if (p.mask >> c & 1) cores.push_back(c);
        const int home = svcGetCurrentProcessorNumber();     // the default core: the applet loop stays there
        std::vector<int> free_cores;
        for (int c : cores)
            if (c != home) free_cores.push_back(c);
        if (free_cores.size() >= 2) { p.main = free_cores[0]; p.renderer = free_cores[1]; }
        else if (free_cores.size() == 1) { p.main = free_cores[0]; p.renderer = home; }
        for (int c : cores)
            if (c != p.main && c != p.renderer) p.others.push_back(c);
        if (p.others.empty()) p.others.push_back(home);
        std::string list;
        for (int c : cores) list += " " + std::to_string(c);
        logf("[switch] cores:%s (default %d); game main thread on %d, renderer on %d, the rest on the others\n",
             list.c_str(), home, p.main, p.renderer);
        return p;
    }();
    return plan;
}
#endif
void host_thread_place(int role)                     // 0 any thread, 1 the game's main thread, 2 the renderer
{
#ifdef __SWITCH__
    const CorePlan& p = core_plan();
    if (!p.mask || p.main < 0) return;
    static std::atomic<uint32_t> next{0};
    const uint32_t all = (uint32_t)p.mask, not_main = all & ~(1u << p.main);
    int ideal = role == 1 ? p.main : role == 2 ? p.renderer : p.others[next++ % p.others.size()];
    // Each role gets its own core(s): the renderer used to share a mask with every game worker, so the two
    // competed for the same core. The workers keep the remaining core(s).
    uint32_t mask;
    if (role == 1) mask = 1u << p.main;
    else if (role == 2) mask = 1u << p.renderer;
    else
    {
        // FNV_THREADS_SHARE (the launcher's SHARE CORE 2): experiment that lets the game's workers also use the
        // renderer's core, instead of pinning them to the remaining one.
        mask = 0;
        if (getenv("FNV_THREADS_SHARE")) mask = not_main;
        else for (int c : p.others) mask |= 1u << c;
    }
    if (!mask) mask = not_main;
    Result r = svcSetThreadCoreMask(CUR_THREAD_HANDLE, ideal, mask);
    if (R_FAILED(r))
    {
        static std::atomic<int> warned{0};
        if (warned++ < 3) logf("[switch] placing a thread on core %d failed (%#x)\n", ideal, r);
    }
#else
    (void)role;
#endif
}

#ifdef __SWITCH__
// A thread created with pthread_attr_setstack owns a malloc'd stack that must be freed after the thread exits, from
// another thread (freeing the memory a thread is still running on is not safe). The exiting thread hands {pthread_self,
// stack} to a small fixed table without allocating; watch_boot joins and frees the entries every 100 ms. Without this
// every game thread that starts and stops while a cell streams leaked its whole stack from the host heap.
namespace {
struct ReapEntry { pthread_t th; void* mem; };
constexpr int kReapMax = 256;
std::mutex g_reap_mx;
ReapEntry g_reap[kReapMax];
int g_reap_n;
}
void thread_stack_finished(pthread_t th, void* mem)
{
    std::lock_guard<std::mutex> lk(g_reap_mx);
    if (g_reap_n < kReapMax) g_reap[g_reap_n++] = {th, mem};
}
void reap_finished_threads()
{
    ReapEntry local[kReapMax];
    int n = 0;
    {
        std::lock_guard<std::mutex> lk(g_reap_mx);
        n = g_reap_n;
        if (n) memcpy(local, g_reap, (size_t)n * sizeof local[0]);
        g_reap_n = 0;
    }
    for (int i = 0; i < n; ++i)
    {
        // join() waits for a thread that has already signalled its finish; its stack is no longer in use afterwards
        if (pthread_join(local[i].th, nullptr) == 0) free(local[i].mem);
    }
}
#endif
// a native thread with a big stack (recompiled code nests one host frame per guest call). On the Switch the stack is
// plain malloc memory: the libnx heap can be fragmented by the 2 GB guest window, so a large stack may be refused.
bool start_thread(pthread_t* th, void* (*fn)(void*), void* arg, size_t stack, const char* what)
{
    pthread_attr_t at;
    pthread_attr_init(&at);
    int r = -1;
#ifdef __SWITCH__
    struct Thunk { void* (*fn)(void*); void* arg; void* mem; };
    for (size_t sz = stack; sz >= (1u << 20) && r != 0; sz /= 2)
    {
        void* mem = malloc(sz + 0x1000);
        if (!mem) { logf("[switch] %s: no memory for a %zu MB stack\n", what, sz >> 20); continue; }
        Thunk* t = (Thunk*)malloc(sizeof(Thunk));
        if (!t) { logf("[switch] %s: no memory for a thread start record\n", what); free(mem); continue; }
        *t = {fn, arg, mem};
        void* top = (void*)(((uintptr_t)mem + 0xfff) & ~(uintptr_t)0xfff);
        pthread_attr_setstack(&at, top, sz);
        r = pthread_create(th, &at, [](void* p) -> void* {
            Thunk t = *(Thunk*)p;
            free(p);
            void* ret = t.fn(t.arg);
            thread_stack_finished(pthread_self(), t.mem);
            return ret;
        }, t);
        if (r != 0) { logf("[switch] %s: thread with a %zu MB stack failed (%d)\n", what, sz >> 20, r); free(t); free(mem); }
        else if (sz != stack) logf("[switch] %s: running on a %zu MB stack\n", what, sz >> 20);
    }
#else
    pthread_attr_setstacksize(&at, stack);
    r = pthread_create(th, &at, fn, arg);
    if (r != 0) logf("[posix] %s: pthread_create failed (%d)\n", what, r);
#endif
    pthread_attr_destroy(&at);
    return r == 0;
}
uintptr_t fnv_host_spawn(void (*fn)(void*), void* arg)
{
    return fnv_host_spawn_stack(fn, arg, (size_t)FNV_HOST_STACK_MB << 20);
}
uintptr_t fnv_host_spawn_stack(void (*fn)(void*), void* arg, size_t stack)
{
    struct P { void (*fn)(void*); void* arg; };
    pthread_t th;
    P* p = new P{fn, arg};
    if (!start_thread(&th, [](void* p) -> void* {
            host_thread_place(0);
            P q = *(P*)p;
            delete (P*)p;
            q.fn(q.arg);
            return nullptr;
        }, p, stack, "thread"))
    {
        delete p;
        return 0;
    }
#ifndef __SWITCH__
    pthread_detach(th);                              // Switch threads are joined by reap_finished_threads so their
                                                     // malloc'd stacks can be freed
#endif
    return 1;
}
void fnv_host_set_priority(uintptr_t, int) {}
// A handle the PAL doesn't track (closed/stale) — Windows' WaitForSingleObject returns WAIT_FAILED (0xFFFFFFFF) for an
// invalid handle, so return that rather than -1. (-1 made k_WaitForSingleObject fall through to wait_many, which treats
// a null-slot handle as WAIT_OBJECT_0 — a false "signaled" that breaks the game's task/semaphore logic, incl. saving.)
int64_t fnv_host_wait_foreign(uint32_t, uint32_t) { return (int64_t)0xFFFFFFFFu; /* WAIT_FAILED */ }
bool fnv_host_close_foreign(uint32_t) { return false; }
uint32_t fnv_host_image_base() { return g_image_lo; }
const char* fnv_host_exe_path() { return g_exe_path.c_str(); }
const char* fnv_host_log_path() { return g_log_path.c_str(); }
void fnv_host_guest_heap(uint64_t* free_mb, uint64_t* total_mb)
{
    const GheapStats g = gheap_stats();
    if (free_mb) *free_mb = g.pages_free >> 20;
    if (total_mb) *total_mb = (g.pages_free + g.pages_used) >> 20;
}
uint64_t fnv_host_free_mb()
{
#ifdef __SWITCH__
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    return total > used ? (total - used) >> 20 : 0;
#else
    return 0;
#endif
}
uint64_t fnv_host_heap_used_mb()
{
#ifdef __SWITCH__
    const struct mallinfo mi = mallinfo();
    return (uint64_t)mi.uordblks >> 20;
#else
    return 0;
#endif
}
uint64_t fnv_host_rdtsc(void)
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() * 3u;
}
void fnv_host_cpuid(int out[4], int leaf, int)
{
    memset(out, 0, 16);
    if (leaf == 0) { out[0] = 1; memcpy(&out[1], "Genu", 4); memcpy(&out[3], "ineI", 4); memcpy(&out[2], "ntel", 4); }
    else if (leaf == 1) { out[0] = 0x000006f2; out[3] = (1 << 0) | (1 << 4) | (1 << 15) | (1 << 23) | (1 << 25) | (1 << 26); }
}

#ifdef __SWITCH__
// libnx calls this for a CPU exception in any thread (data abort, bad instruction): the Switch's SIGSEGV
extern "C" {
alignas(16) u8 __nx_exception_stack[0x10000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
u32 __nx_exception_ignoredebug = 1;
extern void _start();
void __libnx_exception_handler(ThreadExceptionDump* ctx)
{
    const char* what = ctx->error_desc == ThreadExceptionDesc_InstructionAbort ? "instruction abort"
                       : ctx->error_desc == ThreadExceptionDesc_MisalignedPC ? "misaligned pc"
                       : ctx->error_desc == ThreadExceptionDesc_BadSVC ? "bad svc"
                       : "data abort";
    // _start is the first byte of the image, so its runtime address is the module's load base: pc and lr
    // minus it are the addresses in port/switch/fo3/build/fo3.map.
    const uintptr_t base = (uintptr_t)&_start;
    logf("[switch] %s (desc %#x) pc %p (+0x%lx) lr %p (+0x%lx) sp %p far %p esr %#x\n", what, ctx->error_desc,
         (void*)ctx->pc.x, (unsigned long)(ctx->pc.x - base), (void*)ctx->lr.x, (unsigned long)(ctx->lr.x - base),
         (void*)ctx->sp.x, (void*)ctx->far.x, ctx->esr);
    logf("[switch] registers:");
    for (int i = 0; i < 29; ++i) logf(" x%d=%llx", i, (unsigned long long)ctx->cpu_gprs[i].x);
    logf(" fp=%llx pstate=%#x\n", (unsigned long long)ctx->fp.x, ctx->pstate);
    report_fault(what, (uintptr_t)ctx->far.x);
    if (g_log) fclose(g_log);
    _exit(3);
}
}

// libnx's default __libnx_initheap sizes the heap from svcGetInfo's TotalMemorySize - UsedMemorySize. On this console
// those values can report almost nothing free, and libnx then falls back to its 512 MB default - too small for the
// guest window. Ask for the largest size the kernel accepts instead: svcSetHeapSize enforces the process's own memory
// limit, so the first accepted request is the real budget of this process (application, applet or hbmenu override).
// The guest window is then carved out of the front of that heap and the rest is handed to newlib, because the newlib
// allocator cannot serve one 2 GB request (and a 2 GB .bss array breaks the crt0's PC-relative relocations).
size_t g_heap_size_mb;
void* g_window_reserved;
size_t g_window_reserved_size;
extern "C" void __libnx_initheap(void)
{
    extern char* fake_heap_start;
    extern char* fake_heap_end;
    void* addr = nullptr;
    size_t size = 0;
    const size_t window = (size_t)FNV_GUEST_WINDOW_MB << 20;
    if (envHasHeapOverride())
    {
        addr = envGetHeapOverrideAddr();
        size = envGetHeapOverrideSize();
    }
    else
    {
        // Window plus host heap. The guest heap inside the window is where the game's own MemoryManager lives, and
        // 2048 MB gave it 1370 MB, which a full cell with the DLC masters exhausted (null allocation -> crash). 2240 MB
        // gives it ~1560 MB; the host heap comes down to 896 MB, which still covers the 128 MB game stack, Mesa's own
        // state (~800 MB in the wasteland) and the file buffers.
        const size_t host = (size_t)FNV_HOST_HEAP_MB << 20;
        for (size_t want = window + host; want >= ((size_t)256 << 20); want -= (size_t)256 << 20)
            if (R_SUCCEEDED(svcSetHeapSize(&addr, want))) { size = want; break; }
        if (!size) diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
    }
    g_heap_size_mb = size >> 20;
    if (size >= window + ((size_t)128 << 20))
    {
        g_window_reserved = addr;
        g_window_reserved_size = window;
        addr = (char*)addr + window;
        size -= window;
    }
    fake_heap_start = (char*)addr;
    fake_heap_end = (char*)addr + size;
}
#endif

// The log of the previous run is kept: megaton.log is moved to logs/session-<time>.log (the hang dump too, as
// -hang.log). The folder keeps log_max_files sessions (default 3) and at most log_max_mb (default 40 MB) in total;
// the oldest are deleted first and the newest archive is always kept. Returns the archived file, "" when there was
// nothing to keep.
static std::string host_log_archive(const std::string& dir)
{
    const std::string logs = dir + "/logs";
    pal_fs_mkdir(logs.c_str());
    PalStat st;
    const std::string cur = dir + "/megaton.log";
    if (!pal_fs_stat(cur.c_str(), &st) || st.dir || !st.size) return "";
    time_t when = (time_t)st.mtime;
    struct tm tv {};
    localtime_r(&when, &tv);
    char base[64], path[96];
    snprintf(base, sizeof base, "/session-%04d%02d%02d-%02d%02d%02d", tv.tm_year + 1900, tv.tm_mon + 1, tv.tm_mday,
             tv.tm_hour, tv.tm_min, tv.tm_sec);
    std::string dst = logs + base + ".log";
    for (int n = 2; pal_fs_stat(dst.c_str(), &st); ++n)
    {
        snprintf(path, sizeof path, "%s-%d.log", base, n);
        dst = logs + path;
    }
    if (!pal_fs_rename(cur.c_str(), dst.c_str())) return "";
    // the hang dump of the same run, if any
    std::string hang = dir + "/megaton_hang.log";
    if (pal_fs_stat(hang.c_str(), &st) && !st.dir && st.size)
        pal_fs_rename(hang.c_str(), (logs + base + "-hang.log").c_str());
    // prune the oldest (the names sort by time) while there are too many or they are too big; the newest stays
    uint32_t cap_mb = 40, max_files = 3;
    if (FILE* f = fopen((dir + "/megaton.ini").c_str(), "r"))
    {
        char line[160];
        uint32_t v;
        while (fgets(line, sizeof line, f))
        {
            if (sscanf(line, " log_max_mb = %u", &v) == 1) { cap_mb = v; continue; }
            if (sscanf(line, " log_max_files = %u", &v) == 1) max_files = v;
        }
        fclose(f);
    }
    if (cap_mb < 1) cap_mb = 1;
    if (cap_mb > 512) cap_mb = 512;
    if (max_files < 1) max_files = 1;
    if (max_files > 32) max_files = 32;
    std::vector<std::string> names;
    if (pal_fs_list(logs.c_str(), names))
    {
        std::sort(names.begin(), names.end());
        std::vector<std::pair<std::string, uint64_t>> files;
        uint64_t total = 0;
        for (const std::string& n : names)
            if (pal_fs_stat((logs + "/" + n).c_str(), &st) && !st.dir) { files.push_back({n, st.size}); total += st.size; }
        const uint64_t cap = (uint64_t)cap_mb << 20;
        size_t kept = files.size();
        for (size_t i = 0; i + 1 < files.size(); ++i)
        {
            if (kept <= max_files && total <= cap) break;
            pal_fs_remove((logs + "/" + files[i].first).c_str());
            total -= files[i].second;
            --kept;
        }
    }
    return dst;
}

int main(int argc, char** argv)
{
    const char* exe = nullptr;
    const char* docs = nullptr;
#ifdef __SWITCH__
    // everything lives next to the NRO (hbmenu passes its path as argv[0]); sdmc:/switch/megaton if that is missing.
    // Installed as an NSP there is no such folder (the executable comes from its NCA), so fall back to the SD card
    // folder the game files were copied to; sdmc:/switch/fo3 is the pre-Megaton name and still works.
    std::string here = argc > 0 && argv[0] && strchr(argv[0], '/') ? argv[0] : "sdmc:/switch/megaton/megaton.nro";
    here = here.substr(0, here.find_last_of('/'));
    const auto has_game = [](const std::string& d) {
        struct stat st {};
        return stat((d + "/Fallout3.exe").c_str(), &st) == 0;
    };
    if (!has_game(here)) here = "sdmc:/switch/megaton";
    if (!has_game(here) && has_game("sdmc:/switch/fo3")) here = "sdmc:/switch/fo3";
    // Developer-only launcher smoke test on an emulator / console with no game files: requires BOTH a build with
    // DEV_LAUNCHER_ONLY=1 and the marker file sdmc:/switch/megaton/dev_launcher_only. A normal release build ignores
    // the marker, and any install with Fallout3.exe present always boots the game.
    bool dev_launcher_only = false;
#ifdef MEGATON_DEV_LAUNCHER_ONLY
    {
        struct stat st {};
        const auto has_marker = [&](const std::string& d) {
            return stat((d + "/dev_launcher_only").c_str(), &st) == 0 && !S_ISDIR(st.st_mode);
        };
        dev_launcher_only = !has_game(here) && (has_marker(here) || has_marker("sdmc:/switch/megaton"));
    }
#endif
    static std::string s_exe = here + "/Fallout3.exe", s_docs = here + "/docs";
    exe = s_exe.c_str();
    docs = s_docs.c_str();
    mkdir(s_docs.c_str(), 0777);
#ifdef FNV_PGO_GEN
    mkdir("/src/local/pgo", 0777);                   // where the PGO counters go (sdmc:/src/local/pgo)
    logf("[pgo] training build: profile counters to /src/local/pgo\n");
#endif
    g_log_path = here + "/megaton.log";
    const std::string kept_log = host_log_archive(here);
    g_log = fopen(g_log_path.c_str(), "w");
    if (g_log) setvbuf(g_log, nullptr, _IOFBF, 1 << 16);
    g_prof_path = here + "/fnv_prof.txt";
    g_hang_path = here + "/megaton_hang.log";
    remove(g_hang_path.c_str());                     // only this run's hangs
    logf("[megaton] Fallout 3 for Switch 1 (built %s %s); folder %s\n", __DATE__, __TIME__, here.c_str());
    if (!kept_log.empty()) logf("[megaton] previous log kept as %s\n", kept_log.c_str());
    std::set_terminate([] {                          // an uncaught C++ exception: its message first
        const char* m = "unknown";
        try { if (auto e = std::current_exception()) std::rethrow_exception(e); }
        catch (const std::exception& e) { m = e.what(); }
        catch (...) {}
        logf("[switch] uncaught C++ exception: %s\n", m);
        logf("[switch] host heap %llu MB used of %llu MB at the exception\n", (unsigned long long)fnv_host_heap_used_mb(),
             (unsigned long long)FNV_HOST_HEAP_MB);
        abort();
    });
    signal(SIGABRT, [](int) {                        // abort() (a failed Vulkan call, a C++ error): say so in the log
        logf("[switch] aborted\n");
        host_flush_log_locked();
        _exit(3);
    });
#else
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (!strcmp(argv[i], "--exe")) exe = argv[i + 1];
        if (!strcmp(argv[i], "--docs")) docs = argv[i + 1];
        if (!strcmp(argv[i], "--log")) g_log = fopen(argv[i + 1], "w");
    }
    if (!exe) { fprintf(stderr, "usage: fnv_posix --exe <Fallout3.exe> [--docs <folder>] [--log <file>]\n"); return 2; }
    struct sigaction sa = {};
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
#endif
    if (!map_window()) return 1;
#ifdef __SWITCH__
    g_exe_path = exe;
    g_docs = docs;
#else
    char real[4096];
    g_exe_path = realpath(exe, real) ? real : exe;
    g_docs = docs ? docs : "fnv_docs";
    if (realpath(g_docs.c_str(), real)) g_docs = real;
#endif
    pal_fs_safe_dir(g_docs.c_str());        // saves and INI files: written beside, put in place on close
#ifdef __SWITCH__
    if (dev_launcher_only)
    {
        logf("[switch] DEV launcher-only mode: no Fallout3.exe and marker dev_launcher_only present\n");
        host_window_dev_launcher_mode();
        if (!host_window_open())
        {
            logf("[switch] DEV launcher-only mode: Vulkan window unavailable\n");
            return 1;
        }
        host_window_loop();
    }
#endif
    logf("[posix] %u recompiled functions; guest window at %p\n", fnv_function_count(), (void*)FNV_G(0));
    if (!map_exe(g_exe_path.c_str())) return 1;
    std::string dir = g_exe_path.substr(0, g_exe_path.find_last_of('/'));
    pal_fs_chdir(dir.c_str());
    if (const char* rd = getenv("FNV_RING_DUMP")) start_ring_dump(rd);
    if (const char* sc = getenv("FNV_INPUT_SCRIPT")) pal_input_script(sc);
    if (const char* cl = getenv("FNV_CONSOLE"))
    {
        static std::string lines;
        lines = cl;
        fnv_host_spawn_stack([](void*) {
            size_t i = 0;
            while (i < lines.size())
            {
                size_t semi = lines.find(';', i);
                std::string step = lines.substr(i, semi == std::string::npos ? std::string::npos : semi - i);
                i = semi == std::string::npos ? lines.size() : semi + 1;
                size_t colon = step.find(':');
                if (colon == std::string::npos) continue;
                std::this_thread::sleep_for(std::chrono::milliseconds(atoi(step.c_str())));
                logf("[posix] console: %s\n", step.c_str() + colon + 1);
                pal_console_line(step.c_str() + colon + 1);
            }
        }, nullptr, 1u << 20);
    }
    if (const char* st = getenv("FNV_START")) if (!strcmp(st, "quick")) pal_start_quick();
    // The host's own threads do not run recompiled guest code, so they do not need the 16 MB large-stack budget:
    // those stacks live in the 992 MB newlib heap (the same heap as NVK device memory and Mesa pipeline state).
    fnv_host_spawn_stack(watch_boot, nullptr, 1u << 20);
#ifdef __SWITCH__
    fnv_host_spawn_stack(hang_watch, nullptr, 1u << 20);
    fnv_host_spawn_stack(stall_watch, nullptr, 1u << 20);
#endif
#ifndef __SWITCH__
    if (getenv("FNV_PROFILE_FILE")) g_prof_path = getenv("FNV_PROFILE_FILE");
    if (getenv("FNV_PROFILE")) start_profiler(atoi(getenv("FNV_PROFILE")) != 0);
#endif
    bool windowed = !getenv("FNV_HEADLESS") && !getenv("FNV_RING_DUMP");
#ifdef MEGATON_DEV_LAUNCHER_ONLY
    // developer-only emulator smoke test with the game present: skip the guest NVK path (Eden crashes in it) so the
    // game thread still boots and writes its log. Gated at build time like the launcher-only mode.
    {
        struct stat st {};
        if (stat("sdmc:/switch/megaton/emu_headless", &st) == 0 && !S_ISDIR(st.st_mode))
        {
            logf("[switch] DEV emu_headless: skipping Vulkan\n");
            host_window_emu_headless_init();
            windowed = false;
        }
    }
#endif
    if (windowed && !host_window_open()) { logf("[posix] no window: running headless\n"); windowed = false; }
    logf("[posix] window ready; starting the game thread\n");
    // the game's main thread gets a big native stack (deep call chains during loading)
    pthread_t th;
    if (!start_thread(&th, game_main, nullptr, (size_t)FNV_GAME_STACK_MB << 20, "game thread"))
    {
        logf("[posix] could not start the game thread\n");
        host_exit(1);
    }
    if (windowed) host_window_loop();
    pthread_join(th, nullptr);
    return 0;
}

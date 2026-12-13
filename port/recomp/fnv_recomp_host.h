// Interface between the portable recompiler runtime (fnv_recomp_rt.cpp) and a platform host (host_win32.cpp now,
// the browser host later).
#pragma once
#include "fnv_recomp.h"

typedef void (*HostFn)(FnvCpu& s);   // reads its arguments at esp+4, sets eax, pops like the function it replaces
static const uint32_t kHostFnMax = 4096;
static const uint32_t kGuestReturnSentinel = 0xfffffff0u;

// runtime (portable)
FnvFn fnv_lookup(uint32_t addr);
uint32_t fnv_function_count();
uint32_t fnv_host_register(const char* name, HostFn fn);   // returns the guest address of the host function
const char* fnv_host_name(uint32_t addr);
uint32_t fnv_host_current(const FnvCpu& s);
uint32_t fnv_main_host_call();                              // i+1 while the main thread is inside platform call i, else 0                 // index of the host function being dispatched on s's thread
uint32_t fnv_guest_call(FnvCpu& s, uint32_t fn, const uint32_t* args, int nargs);

// platform
uint32_t fnv_host_base();                                  // start of the reserved host-function address range
void fnv_host_unknown(FnvCpu& s, uint32_t addr);           // dispatch to an address nobody claims
void fnv_host_log(const char* text);
bool fnv_host_is_main_thread();                            // the game's main thread (the one that draws the frames)
[[noreturn]] void fnv_host_fatal(FnvCpu& s, uint32_t addr, const char* what);

// Guest <-> host addresses (FNV_G in fnv_recomp.h). gaddr() is only for host pointers into guest memory (the exe image,
// guest stacks, fnv_galloc blocks); a 64-bit host's own heap and statics are outside the window.
// Guest 0 stays a null host pointer (and back): the PAL tests optional arguments as pointers (`if (name)`, gstr(0)).
inline void* gptr(uint32_t a) { return a ? (void*)FNV_G(a) : nullptr; }
inline uint32_t gaddr(const void* p) { return p ? (uint32_t)((uintptr_t)p - (uintptr_t)(FNV_GUEST_BASE)) : 0; }

// Guest memory for the platform layer: blocks the guest may read or write (lock buffers, COM vtables, strings it is
// handed, heaps). The host provides them: the C heap on 32-bit hosts, the guest window's allocator on 64-bit ones.
// Blocks are 16-byte aligned; fnv_gfree(0) is a no-op.
uint32_t fnv_galloc(uint32_t size, bool zero);
void fnv_gfree(uint32_t p);

// Host objects the guest holds as a 32-bit value (a COM object's host half, a critical section's mutex). 32-bit hosts
// store the pointer itself; 64-bit hosts store an index into a table (fnv_recomp_rt.cpp). 0 stays null.
uint32_t fnv_hobj_put(void* p);
void* fnv_hobj_get(uint32_t h);
void fnv_hobj_drop(uint32_t h);

// stdcall helpers for host functions
inline uint32_t harg(FnvCpu& s, int i) { return M32(s.esp + 4u + 4u * (uint32_t)i); }
inline void hret(FnvCpu& s, uint32_t eax, int nargs) { s.eax = eax; s.esp += 4u + 4u * (uint32_t)nargs; }

// Perf: the calling thread's calls into host functions (the platform layer) are timed from now on; the total in
// nanoseconds since the last take (the main thread only, in practice)
void fnv_time_host_calls(FnvCpu& s);                         // time this thread's platform calls (the perf log)
uint64_t fnv_host_call_ns_take();
uint32_t fnv_host_calls_take(uint32_t i);                    // FNV_PROFILE_STACK: main-thread calls of host function i
uint32_t fnv_host_count();                                   // host functions registered

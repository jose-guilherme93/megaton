// Host implementations of guest routines (addresses: tools/recomp.py INTRINSICS).
// All are cdecl: arguments start at esp+4, and the caller pops them.
// "C" locale semantics, as the game's CRT runs without setlocale.
#include "fnv_recomp.h"
#include "fnv_recomp_host.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include <atomic>

#define A(i) M32(s.esp + 4u + 4u * (i))
#define P(i) ((char*)gptr(A(i)))
#define CP(i) ((const char*)gptr(A(i)))
inline uint32_t rv(uint32_t v) { return v; }
inline uint32_t rv(int v) { return (uint32_t)v; }
inline uint32_t rv(size_t v) { return (uint32_t)v; }
inline uint32_t rv(const char* p) { return p ? gaddr(p) : 0; }   // a pointer into a guest string, or null
#define R(v) (s.eax = rv(v))

void fnv_i_memmove(FnvCpu& s)
{
    // A negative length is a 32-bit count: 0xFFFFFF82 means ~4 GB, and memmove dereferences past the guest window.
    // The archive stream can ask for that when its cursor is past the entry size; refuse and report instead.
    const uint32_t n = A(2);
    if (n > (256u << 20))
    {
        static std::atomic<int> warned{0};
        if (warned++ < 8)
        {
            char ln[220];
            snprintf(ln, sizeof ln, "[memmove] refused %u bytes dst %08x src %08x\n", n, A(0), A(1));
            fnv_host_log(ln);
        }
        R(A(0));
        return;
    }
    memmove(P(0), CP(1), n);
    R(A(0));
}
void fnv_i_memset(FnvCpu& s) { memset(P(0), (int)(A(1) & 0xff), A(2)); R(A(0)); }
void fnv_i_memcmp(FnvCpu& s) { int r = memcmp(CP(0), CP(1), A(2)); R(r < 0 ? -1 : r > 0 ? 1 : 0); }
void fnv_i_strlen(FnvCpu& s) { R(strlen(CP(0))); }
void fnv_i_strcpy(FnvCpu& s) { strcpy(P(0), CP(1)); R(A(0)); }
void fnv_i_strcat(FnvCpu& s) { strcat(P(0), CP(1)); R(A(0)); }
void fnv_i_strcmp(FnvCpu& s) { int r = strcmp(CP(0), CP(1)); R(r < 0 ? -1 : r > 0 ? 1 : 0); }
void fnv_i_strncmp(FnvCpu& s) { int r = strncmp(CP(0), CP(1), A(2)); R(r < 0 ? -1 : r > 0 ? 1 : 0); }
void fnv_i_strncpy(FnvCpu& s) { strncpy(P(0), CP(1), A(2)); R(A(0)); }
void fnv_i_strchr(FnvCpu& s) { const char* r = strchr(CP(0), (int)(A(1) & 0xff)); R(r); }
void fnv_i_strrchr(FnvCpu& s) { const char* r = strrchr(CP(0), (int)(A(1) & 0xff)); R(r); }
void fnv_i_strstr(FnvCpu& s) { const char* r = strstr(CP(0), CP(1)); R(r); }
void fnv_i_strpbrk(FnvCpu& s) { const char* r = strpbrk(CP(0), CP(1)); R(r); }
void fnv_i_wcslen(FnvCpu& s)
{
    const uint16_t* p = (const uint16_t*)gptr(A(0));
    uint32_t n = 0;
    while (p[n]) ++n;
    R(n);
}

namespace {
uint64_t archive_key(uint32_t entry)
{
    return (uint64_t(M32(entry + 4u)) << 32) | M32(entry);
}

void archive_sort(uint32_t* entries, int first, int last)
{
    // Keep the original first-pivot partition and its ordering of equal keys. Only recurse into
    // the smaller range so sorted or equal keys cannot grow the host stack linearly.
    while (first < last)
    {
        int left = first, right = last;
        const uint32_t pivot = entries[first];
        const uint64_t key = archive_key(pivot);
        while (left < right)
        {
            while (left < right && archive_key(entries[right]) >= key) --right;
            if (left < right) entries[left++] = entries[right];
            while (left < right && archive_key(entries[left]) <= key) ++left;
            if (left < right) entries[right--] = entries[left];
        }
        entries[left] = pivot;
        if (left - first < last - left)
        {
            archive_sort(entries, first, left - 1);
            first = left + 1;
        }
        else
        {
            archive_sort(entries, left + 1, last);
            last = left - 1;
        }
    }
}
} // namespace

void fnv_i_archive_sort(FnvCpu& s)
{
    archive_sort((uint32_t*)gptr(A(0)), (int32_t)A(1), (int32_t)A(2));
}

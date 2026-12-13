// FO3 Switch 1 port: diagnostics for the Gamebryo archive streams (BSA v104) that feed the texture loader.
//
// Why: at boot the loader 0x0087bb80 asks the archive opener 0xbc8120 (installed by the archive-manager ctor
// 0xbc8140, global 0xf77ea4) for a stream, calls Open (vtable+4) and then GetSize (vtable+0x18), and allocates the
// whole file. In the last console run the two sizes were 0x1A5FACC7 and 0xB006D1CF -- neither matches any correct
// source for those files (aniso.dds is a compressed entry of 0x155F0 bytes; WindowEnvironmentMap10.dds does not
// exist in Fallout - Textures.bsa at all). The size of a compressed BSA entry lives in [stream+0x168] and is written
// only by the 4-byte read in 0xbcbda0; the port's guest heap hands out recycled, unzeroed blocks, so a failed or
// misplaced archive read leaves that field as garbage.
//
// These overrides (tools/recomp.py NATIVE_FUNCS; the lifted bodies stay as fo_XXXXXXXX) only log, except that an
// impossible size is turned into 0 so the loader takes its existing clean-failure path (dtor, return false) instead of
// asking for gigabytes. Remove once the read path is fixed.
#include "fnv_recomp.h"
#include "fnv_recomp_host.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>

#include <atomic>

void fo_00bc8120(FnvCpu& s);   // archive stream opener: (const char* path, int mode, int bufsize) -> stream*
void fo_00bcb4a0(FnvCpu& s);   // archive has-file: (const char* name, const char* dir) -> bool
void fo_00bcd540(FnvCpu& s);   // stream GetSize: this->[0x154], else vtable+0x24; returns [0x154]

namespace {
// The per-read traces are only useful while debugging the archive path: FNV_BSADBG=1 brings them back. Without it the
// log stays small (it is written to the SD card, and the game reads archives constantly).
bool dbg()
{
    static const bool v = [] {
        const char* e = getenv("FNV_BSADBG");
        return e && *e && *e != '0';
    }();
    return v;
}
constexpr uint32_t kAbsurd = 64u << 20;    // the uncompressed size of a BSA entry; no DDS/NIF/sound file is this big
std::atomic<int> g_open{0}, g_lookup{0}, g_size{0};

void log_line(const char* fmt, ...)
{
    char ln[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ln, sizeof ln, fmt, ap);
    va_end(ap);
    fnv_host_log(ln);
}

// aniso.dds and WindowEnvironmentMap*.dds: the two names the last crash log pointed at. Log them without a cap.
bool interesting(const char* p)
{
    if (!p) return false;
    static const char* const keys[] = {"aniso", "nvironment"};
    for (const char* k : keys)
        for (const char* q = p; *q; ++q)
        {
            const char* a = q;
            const char* b = k;
            while (*b && (*a | 0x20) == *b) { ++a; ++b; }
            if (!*b) return true;
        }
    return false;
}
}  // namespace

void f_00bc8120(FnvCpu& s_)
{
    FnvCpu& s = s_;
    const uint32_t path = M32(s.esp + 4), mode = M32(s.esp + 8), buf = M32(s.esp + 12);
    const char* p = path ? (const char*)gptr(path) : "(null)";
    fo_00bc8120(s);                            // the lifted body: it leaves the stack and s.eax as the caller expects
    const uint32_t obj = s.eax, n = (uint32_t)++g_open;
    if (dbg() && (n <= 256 || interesting(p)))
        log_line("[bsa] open mode %u buf %u %s -> %08x%s\n", mode, buf, p, obj, obj ? "" : " (none)");
}

void f_00bcb4a0(FnvCpu& s_)
{
    FnvCpu& s = s_;
    const uint32_t name = M32(s.esp + 4);
    const char* p = name ? (const char*)gptr(name) : "(null)";
    fo_00bcb4a0(s);
    const uint32_t found = s.eax & 0xffu, n = (uint32_t)++g_lookup;
    if (dbg() && (n <= 256 || interesting(p)))
        log_line("[bsa] has-file %u %s\n", found, p);
}

void f_00bcd540(FnvCpu& s_)
{
    FnvCpu& s = s_;
    const uint32_t obj = s.ecx;
    fo_00bcd540(s);
    const uint32_t sz = s.eax, n = (uint32_t)++g_size;
    const bool absurd = (int32_t)sz < 0 || sz > kAbsurd;
    if (absurd || (dbg() && n <= 128))
        log_line("[bsa] GetSize %08x vtable %08x open %02x @154 %08x @15c %08x @168 %08x -> %08x%s\n", obj,
                 obj ? M32(obj) : 0, obj ? M8(obj + 0x2c) : 0, obj ? M32(obj + 0x154) : 0,
                 obj ? M32(obj + 0x15c) : 0, obj ? M32(obj + 0x168) : 0, sz, absurd ? " (refused)" : "");
    if (absurd) s.eax = 0;
}

void f_00bc8640(FnvCpu& s_)
{
    FNV_ENTER(0x00bc8640u);
    FnvCpu& s = s_;
    const uint32_t obj = s.ecx;
    uint32_t sz = obj ? M32(obj + 0x168) : 0;
    const uint32_t n = (uint32_t)++g_size;
    const bool absurd = (int32_t)sz < 0 || sz > kAbsurd;
    if (absurd || (dbg() && n <= 128))
    {
        const uint32_t pos = obj ? M32(obj + 0x150) : 0, child = obj ? M32(obj + 0x158) : 0;
        const uint32_t cap = obj ? M32(obj + 0x10) : 0, end = obj ? M32(obj + 0x14) : 0;
        const uint32_t cur = obj ? M32(obj + 0x18) : 0, buf = obj ? M32(obj + 0x20) : 0;
        char nm[80] = {0};
        for (int i = 0; obj && i < 60; ++i)
        {
            const unsigned char c = M8(obj + 0x44 + i);
            if (!c) break;
            nm[i] = (c >= 32 && c < 127) ? (char)c : '?';
        }
        log_line("[bsa] GetSize(compressed) %08x vtable %08x open %02x @154 %08x @15c %08x @168 %08x -> %08x%s\n"
                 "[bsa]   @150 %08x cap %08x end %08x cur %08x buf %08x; child %08x pos %08x size %08x cap %08x "
                 "end %08x cur %08x buf %08x; name \"%s\"\n",
                 obj, obj ? M32(obj) : 0, obj ? M8(obj + 0x2c) : 0, obj ? M32(obj + 0x154) : 0,
                 obj ? M32(obj + 0x15c) : 0, sz, sz, absurd ? " (refused)" : "", pos, cap, end, cur, buf,
                 child, child ? M32(child + 0x150) : 0, child ? M32(child + 0x154) : 0,
                 child ? M32(child + 0x10) : 0, child ? M32(child + 0x14) : 0, child ? M32(child + 0x18) : 0,
                 child ? M32(child + 0x20) : 0, nm);
        if (absurd && obj)
        {
            // What the record offset really holds, straight from the card: the embedded name + u32 original size.
            static const char* const bsas[] = {"DATA/Fallout - Textures.bsa", "DATA/Fallout - Meshes.bsa",
                                               "DATA/Fallout - Misc.bsa",    "DATA/Fallout - Voices.bsa",
                                               "DATA/Fallout - Sound.bsa",   "DATA/Fallout - MenuVoices.bsa"};
            const uint32_t off = M32(obj + 0x15c);
            for (const char* b : bsas)
            {
                FILE* f = fopen(b, "rb");
                if (!f) continue;
                if (fseeko(f, (off_t)off, SEEK_SET)) { fclose(f); continue; }
                unsigned char d[16] = {0};
                const size_t got = fread(d, 1, sizeof d, f);
                fclose(f);
                if (got < 4) continue;
                log_line("[bsa]   probe %s @%x got %zu %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x "
                         "%02x%02x%02x%02x\n",
                         b, off, got, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10], d[11],
                         d[12], d[13], d[14], d[15]);
            }
        }
    }
    s.eax = absurd ? 0 : sz;
    RETURN(0);                                 // ret
}

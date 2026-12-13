// Megaton's in-game menu (see megaton_ui.h). A 960x540 BGRA screen: header, the option list, one status line. Drawn
// with a 5x7 bitmap font so it needs no texture, no shader and no D3D9 state from the game.
#include "megaton_ui.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

const uint32_t kW = 960, kH = 540;                   // the menu
const uint32_t kStatsW = 480, kStatsH = 148;         // the stats panel (1:1 at the top-left)
constexpr uint32_t rgb(uint32_t r, uint32_t g, uint32_t b) { return 0xff000000u | (r << 16) | (g << 8) | b; }
const uint32_t kBg = rgb(16, 20, 26), kPanel = rgb(26, 33, 42), kLine = rgb(45, 57, 71), kAmber = rgb(232, 163, 61),
               kText = rgb(233, 239, 246), kDim = rgb(140, 154, 170), kDark = rgb(20, 24, 30), kSel = rgb(38, 51, 64);

// 5x7 glyphs, one byte per row, bit 4 is the leftmost column. Uppercase only: lowercase is folded in glyph_for.
struct Glyph { char c; uint8_t rows[7]; };
const Glyph kGlyphs[] = {
    {' ', {0, 0, 0, 0, 0, 0, 0}},      {'A', {0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}},
    {'B', {0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e}}, {'C', {0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e}},
    {'D', {0x1e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1e}}, {'E', {0x1f, 0x10, 0x1e, 0x10, 0x10, 0x10, 0x1f}},
    {'F', {0x1f, 0x10, 0x1e, 0x10, 0x10, 0x10, 0x10}}, {'G', {0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f}},
    {'H', {0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}}, {'I', {0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x1f}},
    {'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0c}}, {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f}}, {'M', {0x11, 0x1b, 0x15, 0x11, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}}, {'O', {0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}},
    {'P', {0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10}}, {'Q', {0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d}},
    {'R', {0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11}}, {'S', {0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e}},
    {'T', {0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}}, {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04}}, {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1b, 0x11}},
    {'X', {0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11}}, {'Y', {0x11, 0x11, 0x0a, 0x04, 0x04, 0x04, 0x04}},
    {'Z', {0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f}},  {'0', {0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e}},
    {'1', {0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e}}, {'2', {0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f}},
    {'3', {0x1f, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0e}}, {'4', {0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02}},
    {'5', {0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e}}, {'6', {0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e}},
    {'7', {0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}}, {'8', {0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e}},
    {'9', {0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c}}, {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x0c}},
    {',', {0x00, 0x00, 0x00, 0x00, 0x0c, 0x04, 0x08}}, {':', {0x00, 0x0c, 0x0c, 0x00, 0x0c, 0x0c, 0x00}},
    {'-', {0x00, 0x00, 0x00, 0x1f, 0x00, 0x00, 0x00}}, {'_', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1f}},
    {'/', {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10}}, {'(', {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}},
    {')', {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08}}, {'%', {0x19, 0x1a, 0x02, 0x04, 0x08, 0x0b, 0x13}},
    {'+', {0x00, 0x04, 0x04, 0x1f, 0x04, 0x04, 0x00}}, {'>', {0x10, 0x08, 0x04, 0x02, 0x04, 0x08, 0x10}},
    {'<', {0x01, 0x02, 0x04, 0x08, 0x04, 0x02, 0x01}}, {'!', {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04}},
    {'?', {0x0e, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04}}, {'=', {0x00, 0x00, 0x1f, 0x00, 0x1f, 0x00, 0x00}},
    {'*', {0x00, 0x0a, 0x04, 0x1f, 0x04, 0x0a, 0x00}}, {'#', {0x0a, 0x0a, 0x1f, 0x0a, 0x1f, 0x0a, 0x0a}},
    {'\'', {0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00}}, {'"', {0x0a, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'[', {0x0e, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0e}}, {']', {0x0e, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0e}},
    {'&', {0x0c, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0d}},
};

const uint8_t* glyph_for(char c)
{
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    for (const Glyph& g : kGlyphs)
        if (g.c == c) return g.rows;
    return nullptr;
}

int text_width(int scale, const char* t)
{
    const int n = (int)strlen(t);
    return n > 0 ? n * 6 * scale - scale : 0;
}

void fill_rect(uint32_t* px, int sw, int sh, int x, int y, int w, int h, uint32_t c)
{
    for (int yy = y; yy < y + h; ++yy)
    {
        if (yy < 0 || yy >= sh) continue;
        uint32_t* row = px + (size_t)yy * sw;
        for (int xx = x; xx < x + w; ++xx)
            if (xx >= 0 && xx < sw) row[xx] = c;
    }
}

void draw_text(uint32_t* px, int sw, int sh, int x, int y, int scale, uint32_t c, const char* t)
{
    for (const char* p = t; *p; ++p, x += 6 * scale)
    {
        if (*p == ' ') continue;
        const uint8_t* g = glyph_for(*p);
        if (!g) g = glyph_for('?');
        for (int row = 0; row < 7; ++row)
            for (int col = 0; col < 5; ++col)
                if (g[row] & (0x10u >> col))
                    fill_rect(px, sw, sh, x + col * scale, y + row * scale, scale, scale, c);
    }
}

// ---- state -----------------------------------------------------------------------------------------------------------
std::mutex g_mx;
bool g_open = false;
int g_sel = 0;
uint64_t g_version = 1;
bool g_dirty = true;
std::string g_status;
std::string g_status_shown;
double g_fps = 0;
uint32_t g_w = 1280, g_h = 720;
int g_fps_shown = -1;
MegatonStats g_stats;
bool g_stats_on = false;
double g_stats_t0 = 0;
std::string g_stats_last;
std::vector<uint32_t> g_px((size_t)kW * kH, kBg);
std::vector<uint32_t> g_stats_px((size_t)kStatsW * kStatsH, kBg);
MegatonHost g_host{};

enum Item { kResume, kFps, kStats, kLimit, kAA, kIntro, kGraphics, kScreenshot, kTelemetry, kQuit, kCount };
const char* const kLabels[kCount] = {"RESUME GAME", "FPS COUNTER", "STATS OVERLAY",  "FRAME LIMIT", "ANTIALIASING",
                                     "SKIP INTRO",  "GRAPHICS PRESET", "TAKE SCREENSHOT", "SAVE TELEMETRY",
                                     "QUIT TO HOME MENU"};

std::string setting(const char* key)
{
    const char* v = g_host.get ? g_host.get(key) : nullptr;
    return v ? v : "";
}
void set_setting(const char* key, const char* v)
{
    if (g_host.set) g_host.set(key, v);
}
std::string upper(std::string s)
{
    for (char& c : s)
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    return s;
}
std::string value_of(int item)
{
    if (item == kFps) return setting("show_fps") == "0" ? "OFF" : "ON";
    if (item == kStats) return setting("stats") == "1" ? "ON" : "OFF";
    if (item == kLimit)
    {
        const std::string v = setting("fps_limit");
        return v.empty() || v == "0" ? "OFF" : v;
    }
    if (item == kAA)
    {
        const std::string v = setting("aa");
        if (v == "off") return "OFF";
        if (v == "fxaa+") return "FXAA + SHARP";
        return "FXAA";
    }
    if (item == kIntro) return setting("intro") == "0" ? "OFF" : "ON";
    if (item == kGraphics)
    {
        std::string g = upper(setting("graphics"));
        return g.empty() ? "MEDIUM" : g;
    }
    return "";
}
void status(const std::string& s)
{
    g_status = s;
    g_dirty = true;
}
const char* next_graphics()
{
    static const char* const order[] = {"low", "medium", "high", "ultra"};
    const std::string cur = setting("graphics");
    for (int i = 0; i < 4; ++i)
        if (cur == order[i]) return order[(i + 1) % 4];
    return order[1];
}
void cycle(int dir)
{
    if (g_sel == kFps)
    {
        const bool on = setting("show_fps") != "0";
        set_setting("show_fps", on ? "0" : "1");
        status(on ? "fps counter off" : "fps counter on");
    }
    else if (g_sel == kLimit)
    {
        const std::string cur = setting("fps_limit");
        const char* next = (cur.empty() || cur == "0") ? "30" : cur == "30" ? "60" : "0";
        set_setting("fps_limit", next);
        status(!strcmp(next, "0") ? "frame limit off" : std::string("frame limit ") + next + " fps");
    }
    else if (g_sel == kStats)
    {
        const bool on = setting("stats") == "1";
        set_setting("stats", on ? "0" : "1");
        g_stats_on = !on;
        g_dirty = true;
        status(on ? "stats overlay off" : "stats overlay on");
    }
    else if (g_sel == kAA)
    {
        const std::string cur = setting("aa");
        const char* next = cur == "off" ? "fxaa" : cur == "fxaa" ? "fxaa+" : "off";
        set_setting("aa", next);
        status(!strcmp(next, "off") ? "antialiasing off" : !strcmp(next, "fxaa") ? "FXAA on" : "FXAA + sharpening on");
    }
    else if (g_sel == kIntro)
    {
        const bool on = setting("intro") != "0";
        set_setting("intro", on ? "0" : "1");
        status(on ? "intro movie will play (next start)" : "intro movie skipped (next start)");
    }
    else if (g_sel == kGraphics && dir != 0)
    {
        const char* g = next_graphics();
        set_setting("graphics", g);
        status(std::string("graphics preset: ") + upper(g) + " (restart the game to apply)");
    }
}

void do_action()
{
    static bool quit_armed = false;
    switch (g_sel)
    {
        case kResume: g_open = false; g_dirty = true; break;
        case kFps:
        case kStats:
        case kLimit:
        case kAA:
        case kIntro:
        case kGraphics: cycle(1); break;
        case kScreenshot:
            if (g_host.screenshot) g_host.screenshot();
            break;
        case kTelemetry:
            if (g_host.save_telemetry) g_host.save_telemetry();
            break;
        case kQuit:
            if (!quit_armed)
            {
                quit_armed = true;
                status("press A again to quit (unsaved progress is lost)");
            }
            else if (g_host.quit)
                g_host.quit();
            break;
        default: break;
    }
    if (g_sel != kQuit) quit_armed = false;
}

void draw()
{
    uint32_t* px = g_px.data();
    std::fill(g_px.begin(), g_px.end(), kBg);
    fill_rect(px, (int)kW, (int)kH, 0, 0, kW, 68, kPanel);
    fill_rect(px, (int)kW, (int)kH, 0, 68, kW, 3, kAmber);
    draw_text(px, (int)kW, (int)kH, 28, 22, 3, kAmber, g_host.title ? g_host.title : "MEGATON");
    if (g_host.version)
    {
        const int w = text_width(2, g_host.version);
        draw_text(px, (int)kW, (int)kH, (int)kW - 28 - w, 30, 2, kDim, g_host.version);
    }
    char info[128];
    snprintf(info, sizeof info, "FALLOUT 3 1.7.0.3    %ux%u    %d FPS", g_w, g_h, (int)(g_fps + 0.5));
    draw_text(px, (int)kW, (int)kH, 28, 86, 2, kDim, info);
    fill_rect(px, (int)kW, (int)kH, 28, 112, (int)kW - 56, 1, kLine);

    for (int i = 0; i < kCount; ++i)
    {
        const int y = 126 + i * 38;
        if (i == g_sel)
        {
            fill_rect(px, (int)kW, (int)kH, 28, y - 9, (int)kW - 56, 34, kSel);
            fill_rect(px, (int)kW, (int)kH, 28, y - 9, 6, 34, kAmber);
        }
        draw_text(px, (int)kW, (int)kH, 56, y, 2, i == g_sel ? kText : kText, kLabels[i]);
        const std::string v = value_of(i);
        if (!v.empty())
        {
            const int w = text_width(2, v.c_str());
            draw_text(px, (int)kW, (int)kH, (int)kW - 56 - w, y, 2, i == g_sel ? kAmber : kDim, v.c_str());
        }
        else if (i == kScreenshot || i == kTelemetry || i == kQuit)
        {
            const char* hint = i == kQuit ? "A: EXIT" : "A: RUN";
            const int w = text_width(2, hint);
            draw_text(px, (int)kW, (int)kH, (int)kW - 56 - w, y, 2, i == g_sel ? kAmber : kDim, hint);
        }
    }

    if (!g_status.empty())
    {
        // wrap at 78 characters to stay inside the panel
        std::string s = g_status;
        int line = 0;
        while (!s.empty() && line < 2)
        {
            std::string part = s.substr(0, 78);
            const size_t sp = part.find_last_of(' ');
            if (s.size() > 78 && sp != std::string::npos && sp > 40) part = s.substr(0, sp);
            draw_text(px, (int)kW, (int)kH, 28, 448 + line * 18, 2, kAmber, part.c_str());
            s = s.size() > part.size() ? s.substr(part.size() + (s[part.size()] == ' ' ? 1 : 0)) : std::string();
            ++line;
        }
    }
    fill_rect(px, (int)kW, (int)kH, 28, 494, (int)kW - 56, 1, kLine);
    draw_text(px, (int)kW, (int)kH, 28, 506, 2, kDim,
              "L+R+UP CLOSE   UP/DOWN MOVE   LEFT/RIGHT CHANGE   A SELECT   B CLOSE");
    g_dirty = false;
    ++g_version;
}

} // namespace

void megaton_bind(const MegatonHost& host)
{
    std::lock_guard<std::mutex> lk(g_mx);
    g_host = host;
    g_stats_on = host.get && host.get("stats") && !strcmp(host.get("stats"), "1");
}

bool megaton_open()
{
    std::lock_guard<std::mutex> lk(g_mx);
    return g_open;
}

void megaton_status(const char* text)
{
    std::lock_guard<std::mutex> lk(g_mx);
    if (text) status(text);
}

void megaton_tick(const MegatonStats& stats)
{
    std::lock_guard<std::mutex> lk(g_mx);
    g_stats = stats;
    g_fps = stats.fps;
    if (stats.width != g_w || stats.height != g_h)
    {
        g_w = stats.width;
        g_h = stats.height;
        g_dirty = true;
    }
    const int f = (int)(stats.fps + 0.5);
    if (f != g_fps_shown)
    {
        g_fps_shown = f;
        g_dirty = true;
    }
}

void megaton_input(const MegatonPad& pad)
{
    std::lock_guard<std::mutex> lk(g_mx);
    static MegatonPad prev{};
    const bool combo = pad.l && pad.r && pad.up;
    const bool combo_prev = prev.l && prev.r && prev.up;
    if (combo && !combo_prev)
    {
        g_open = !g_open;
        g_dirty = true;
        if (g_open) g_status.clear();
        prev = pad;
        return;
    }
    if (!g_open)
    {
        prev = pad;
        return;
    }
    if (pad.up && !prev.up) { g_sel = (g_sel + kCount - 1) % kCount; g_dirty = true; }
    if (pad.down && !prev.down) { g_sel = (g_sel + 1) % kCount; g_dirty = true; }
    if (pad.left && !prev.left) cycle(-1);
    if (pad.right && !prev.right) cycle(1);
    if (pad.a && !prev.a) do_action();
    if ((pad.b && !prev.b) || (pad.plus && !prev.plus)) { g_open = false; g_dirty = true; }
    prev = pad;
}

// the stats panel: four short lines, redrawn at most four times a second (each redraw is an upload)
void draw_stats()
{
    uint32_t* px = g_stats_px.data();
    std::fill(g_stats_px.begin(), g_stats_px.end(), kBg);
    fill_rect(px, (int)kStatsW, (int)kStatsH, 0, 0, kStatsW, 2, kAmber);
    char l0[64], l1[64], l2[64], l3[64];
    snprintf(l0, sizeof l0, "FPS %.1f  FRAME %.1f  WORST %.0f MS", g_stats.fps, g_stats.frame_ms, g_stats.worst_ms);
    snprintf(l1, sizeof l1, "GPU %.1f MS  DRAWS %u", g_stats.gpu_ms, g_stats.draws);
    snprintf(l2, sizeof l2, "HEAP %llu/%llu MB", (unsigned long long)g_stats.heap_free_mb,
             (unsigned long long)g_stats.heap_total_mb);
    snprintf(l3, sizeof l3, "PROC %llu MB  %ux%u %s", (unsigned long long)g_stats.proc_free_mb, g_stats.width,
             g_stats.height, g_stats.preset ? g_stats.preset : "");
    draw_text(px, (int)kStatsW, (int)kStatsH, 10, 10, 2, kText, l0);
    draw_text(px, (int)kStatsW, (int)kStatsH, 10, 32, 2, kDim, l1);
    draw_text(px, (int)kStatsW, (int)kStatsH, 10, 54, 2, kDim, l2);
    draw_text(px, (int)kStatsW, (int)kStatsH, 10, 76, 2, kDim, l3);
    char l4[64];
    snprintf(l4, sizeof l4, "CPU %u  GPU %u  EMC %u MHZ", g_stats.cpu_mhz, g_stats.gpu_mhz, g_stats.emc_mhz);
    draw_text(px, (int)kStatsW, (int)kStatsH, 10, 98, 2, kDim, l4);
    char l5[80];
    if (g_stats.compiling)
        snprintf(l5, sizeof l5, "COMPILING SHADER %u...", g_stats.shaders_compiled + 1);
    else if (g_stats.first_run)
        snprintf(l5, sizeof l5, "FIRST RUN: %u BUILT, CACHED NEXT", g_stats.shaders_compiled);
    else
        snprintf(l5, sizeof l5, "PIPES %u (%u NEW) CACHE %u KB", g_stats.shaders_total, g_stats.shaders_compiled,
                 g_stats.cache_kb);
    draw_text(px, (int)kStatsW, (int)kStatsH, 10, 120, 2, g_stats.compiling ? kAmber : kDim, l5);
    ++g_version;
}

const uint8_t* megaton_frame(uint32_t* w, uint32_t* h, uint64_t* version, bool* fullscreen)
{
    std::lock_guard<std::mutex> lk(g_mx);
    if (g_open)
    {
        if (g_dirty || g_status != g_status_shown)
        {
            g_status_shown = g_status;
            draw();
        }
        *w = kW;
        *h = kH;
        *version = g_version;
        *fullscreen = true;
        return (const uint8_t*)g_px.data();
    }
    if (!g_stats_on) return nullptr;
    // the panel is uploads: refresh it four times a second, not every frame
    char now[96];
    snprintf(now, sizeof now, "%.0f %.0f %.0f %u %llu %llu", g_stats.fps, g_stats.frame_ms, g_stats.gpu_ms, g_stats.draws,
             (unsigned long long)g_stats.heap_free_mb, (unsigned long long)g_stats.proc_free_mb);
    static std::chrono::steady_clock::time_point last{};
    const auto t = std::chrono::steady_clock::now();
    const double dt = std::chrono::duration<double>(t - last).count();
    if (std::string(now) != g_stats_last || dt > 0.25)
    {
        g_stats_last = now;
        last = t;
        draw_stats();
    }
    *w = kStatsW;
    *h = kStatsH;
    *version = g_version;
    *fullscreen = false;
    return (const uint8_t*)g_stats_px.data();
}

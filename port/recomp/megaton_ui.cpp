// Megaton's in-game menu (see megaton_ui.h). A 960x540 BGRA screen styled like a green phosphor CRT/Pip-Boy terminal:
// rounded dark bezel, rounded glass screen with scanlines/phosphor mask/vignette, three tabbed pages, a nested stats
// dropdown and a status line. Drawn with a 5x7 bitmap font so it needs no texture, no shader and no D3D9 state from the
// game.
#include "megaton_ui.h"
#include "megaton_clocks.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

const uint32_t kW = 960, kH = 540;                   // the menu
const uint32_t kStatsW = 480, kStatsMaxH = 240;      // the stats panel (1:1 at the top-left; height follows fields)
constexpr uint32_t rgb(uint32_t r, uint32_t g, uint32_t b) { return 0xff000000u | (r << 16) | (g << 8) | b; }
// Phosphor green CRT palette: near-black green screen, monochrome green type, inverted bright selection bar.
// Amber/red are used only for update warnings and compile notices so they read at a glance.
const uint32_t kBg = rgb(3, 11, 7), kPanel = rgb(6, 24, 14), kInk = rgb(2, 10, 6),
               kPhosHi = rgb(150, 255, 190), kPhos = rgb(74, 232, 142), kPhosDim = rgb(42, 156, 96),
               kPhosFaint = rgb(22, 78, 48), kLine = rgb(25, 92, 56), kRowLine = rgb(10, 35, 21),
               kWarn = rgb(255, 202, 76), kErr = rgb(255, 104, 84);
const uint32_t kBezel = rgb(11, 27, 18), kBezelHi = rgb(34, 74, 52), kBezelLo = rgb(4, 12, 8), kGlassEdge = rgb(64, 194, 124);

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

void outline_rect(uint32_t* px, int sw, int sh, int x, int y, int w, int h, int t, uint32_t c)
{
    fill_rect(px, sw, sh, x, y, w, t, c);
    fill_rect(px, sw, sh, x, y + h - t, w, t, c);
    fill_rect(px, sw, sh, x, y, t, h, c);
    fill_rect(px, sw, sh, x + w - t, y, t, h, c);
}

// soft phosphor halo for the title: four dim copies around the bright glyphs
void draw_text_glow(uint32_t* px, int sw, int sh, int x, int y, int scale, uint32_t c, uint32_t glow, const char* t)
{
    draw_text(px, sw, sh, x - 1, y, scale, glow, t);
    draw_text(px, sw, sh, x + 1, y, scale, glow, t);
    draw_text(px, sw, sh, x, y - 1, scale, glow, t);
    draw_text(px, sw, sh, x, y + 1, scale, glow, t);
    draw_text(px, sw, sh, x, y, scale, c, t);
}

void draw_line_thick(uint32_t* px, int sw, int sh, int x0, int y0, int x1, int y1, int t, uint32_t c)
{
    const int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    const int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;)
    {
        fill_rect(px, sw, sh, x0 - t / 2, y0 - t / 2, t, t, c);
        if (x0 == x1 && y0 == y1) break;
        const int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

// horizontal inset of each row of a rounded rectangle (r must be <= h/2)
int rr_inset(int row, int h, int r)
{
    if (r <= 0 || h <= 0) return 0;
    if (r > h / 2) r = h / 2;
    int dy;
    if (row < r)
        dy = r - row;
    else if (row >= h - r)
        dy = row - (h - r - 1);
    else
        return 0;
    int dx = 0;
    while (dx < r && (r - dx) * (r - dx) + dy * dy > r * r) ++dx;
    return dx;
}

void fill_rrect(uint32_t* px, int sw, int sh, int x, int y, int w, int h, int r, uint32_t c)
{
    for (int row = 0; row < h; ++row)
    {
        const int inset = rr_inset(row, h, r);
        fill_rect(px, sw, sh, x + inset, y + row, w - 2 * inset, 1, c);
    }
}

void stroke_rrect(uint32_t* px, int sw, int sh, int x, int y, int w, int h, int r, int t, uint32_t c)
{
    if (t <= 0 || w <= 0 || h <= 0) return;
    for (int row = 0; row < h; ++row)
    {
        const int o = rr_inset(row, h, r);
        const int x0 = x + o, x1 = x + w - o;
        if (x1 <= x0) continue;
        if (row < t || row >= h - t)
        {
            fill_rect(px, sw, sh, x0, y + row, x1 - x0, 1, c);
            continue;
        }
        const int ih = h - 2 * t;
        if (ih <= 0) continue;
        const int ir = r > t ? r - t : 0;
        const int i = rr_inset(row - t, ih, ir);
        const int ix0 = x + t + i, ix1 = x + w - t - i;
        if (ix0 > x0) fill_rect(px, sw, sh, x0, y + row, ix0 - x0, 1, c);
        if (x1 > ix1) fill_rect(px, sw, sh, ix1, y + row, x1 - ix1, 1, c);
    }
}

void fill_circle(uint32_t* px, int sw, int sh, int cx, int cy, int rad, uint32_t c)
{
    for (int dy = -rad; dy <= rad; ++dy)
        for (int dx = -rad; dx <= rad; ++dx)
            if (dx * dx + dy * dy <= rad * rad)
            {
                const int x = cx + dx, y = cy + dy;
                if (x >= 0 && x < sw && y >= 0 && y < sh) px[(size_t)y * sw + x] = c;
            }
}

void draw_screw(uint32_t* px, int sw, int sh, int cx, int cy)
{
    fill_circle(px, sw, sh, cx, cy, 4, kBezelLo);
    fill_circle(px, sw, sh, cx, cy, 3, rgb(40, 86, 60));
    fill_rect(px, sw, sh, cx - 1, cy - 3, 2, 1, rgb(64, 122, 88));
    fill_rect(px, sw, sh, cx - 3, cy, 6, 1, rgb(5, 13, 9));
    fill_rect(px, sw, sh, cx, cy - 3, 1, 6, rgb(5, 13, 9));
}

void draw_checkbox(uint32_t* px, int sw, int sh, int x, int y, int size, bool on, uint32_t edge, uint32_t mark)
{
    outline_rect(px, sw, sh, x, y, size, size, 2, edge);
    if (on)
    {
        draw_line_thick(px, sw, sh, x + 3, y + 7, x + 6, y + 10, 2, mark);
        draw_line_thick(px, sw, sh, x + 6, y + 10, x + 11, y + 4, 2, mark);
    }
}

void draw_chevron(uint32_t* px, int sw, int sh, int x, int y, bool down, uint32_t c)
{
    if (down)
    {
        draw_line_thick(px, sw, sh, x, y, x + 4, y + 4, 2, c);
        draw_line_thick(px, sw, sh, x + 8, y, x + 4, y + 4, 2, c);
    }
    else
    {
        draw_line_thick(px, sw, sh, x, y, x + 4, y + 4, 2, c);
        draw_line_thick(px, sw, sh, x, y + 8, x + 4, y + 4, 2, c);
    }
}

// dark-green CRT background inside the rounded glass: a faint radial glow in the middle falling off to nearly black
void draw_screen_bg(uint32_t* px, int W, int H, int sx, int sy, int sw, int sh, int sr)
{
    const int cx = sx + sw / 2, cy = sy + sh / 2;
    for (int row = 0; row < sh; ++row)
    {
        const int y = sy + row;
        if (y < 0 || y >= H) continue;
        const int inset = rr_inset(row, sh, sr);
        uint32_t* out = px + (size_t)y * W;
        const int dy = y - cy, dy2 = dy * dy;
        for (int x = sx + inset; x < sx + sw - inset; ++x)
        {
            if (x < 0 || x >= W) continue;
            const int dx = x - cx;
            int f = 256 - (dx * dx + dy2) / 2600;
            if (f < 64) f = 64;
            const uint32_t r = (4u * (uint32_t)f) >> 8, g = (17u * (uint32_t)f) >> 8, b = (10u * (uint32_t)f) >> 8;
            out[x] = 0xff000000u | (r << 16) | (g << 8) | b;
        }
    }
}

// simple CRT filter inside the rounded glass: every third scanline dimmed, a faint vertical phosphor grille, and a
// gentle vignette toward the curved corners. Applied only when the menu redraws (input changes), never per frame.
void draw_crt_filter(uint32_t* px, int W, int H, int sx, int sy, int sw, int sh, int sr)
{
    const int cy2 = 2 * sy + sh - 1, cx2 = 2 * sx + sw - 1;
    for (int row = 0; row < sh; ++row)
    {
        const int y = sy + row;
        if (y < 0 || y >= H) continue;
        const int inset = rr_inset(row, sh, sr);
        const int vy = (int)(((long long)(2 * y - cy2) * 256) / sh);
        const int vy2 = vy * vy;
        const int rowf = (row % 3 == 2) ? 206 : 256;
        uint32_t* out = px + (size_t)y * W;
        for (int x = sx + inset; x < sx + sw - inset; ++x)
        {
            if (x < 0 || x >= W) continue;
            const int vx = (int)(((long long)(2 * x - cx2) * 256) / sw);
            const int d2 = vx * vx + vy2;
            int vig = 256 - (int)(((long long)d2 * 26) >> 16);
            if (vig < 180) vig = 180;
            const int colf = (((x - sx) % 3) == 0) ? 236 : 256;
            const int f = (((rowf * colf) >> 8) * vig) >> 8;
            const uint32_t c = out[x];
            out[x] = (c & 0xff000000u) | ((((c >> 16) & 0xffu) * (uint32_t)f >> 8) << 16) |
                     ((((c >> 8) & 0xffu) * (uint32_t)f >> 8) << 8) | (((c & 0xffu) * (uint32_t)f) >> 8);
        }
    }
}

// CRT scanlines over the small stats panel (kept subtle so the numbers stay easy to read)
void draw_scanlines(uint32_t* px, int sw, int sh, int step)
{
    for (int y = step - 1; y < sh; y += step)
    {
        uint32_t* row = px + (size_t)y * sw;
        for (int x = 0; x < sw; ++x)
        {
            const uint32_t c = row[x], a = c & 0xff000000u;
            const uint32_t r = ((((c >> 16) & 0xffu) * 13u) >> 4);
            const uint32_t g = ((((c >> 8) & 0xffu) * 13u) >> 4);
            const uint32_t b = (((c & 0xffu) * 13u) >> 4);
            row[x] = a | (r << 16) | (g << 8) | b;
        }
    }
}

// ---- state -----------------------------------------------------------------------------------------------------------
// Recursive: menu actions (telemetry, screenshot, quit) call back into the host and report through megaton_status()
// while megaton_input() is still holding the lock; a plain mutex deadlocked the launcher thread there.
std::recursive_mutex g_mx;
bool g_open = false;
#ifdef MEGATON_DEV_LAUNCHER_ONLY
bool g_launcher_only = false;                        // developer-only: menu without a game (megaton_launcher_only)
#endif
int g_tab = 0;
bool g_quit_armed = false;
uint64_t g_version = 1;
bool g_dirty = true;
std::string g_status;
std::string g_status_shown;
double g_fps = 0;
uint32_t g_w = 1280, g_h = 720;
int g_fps_shown = -1;
MegatonStats g_stats;
MegatonUpdateInfo g_update;
bool g_stats_on = false;
std::string g_stats_last;
uint32_t g_stats_cur_h = 40;
std::vector<uint32_t> g_px((size_t)kW * kH, kBg);
std::vector<uint32_t> g_stats_px((size_t)kStatsW * kStatsMaxH, kBg);
MegatonHost g_host{};

enum Tab { kTabGame, kTabGraphics, kTabControls, kTabPerf, kTabTelemetry, kTabCount };
const char* const kTabLabels[kTabCount] = {"GAME", "GRAPHICS", "CONTROLS", "PERF", "TELEMETRY"};
// one selected row per tab (it used to be g_row[3] with three tabs: the fourth tab wrote over g_quit_armed next to it,
// and every action reset the telemetry selection)
int g_row[kTabCount] = {};

enum Item
{
    kResume,
    kUpdate,
    kQuit,
    kGraphics,
    kLimit,
    kAA,
    kPerfShadow,
    kPerfGrass,
    kPerfDecal,
    kPerfWater,
    kPerfLod,
    kPerfActors,
    kStats,
    kStatsFps,
    kStatsFrame,
    kStatsGpu,
    kStatsMem,
    kStatsClocks,
    kStatsShaders,
    kStatsDisplay,
    kScreenshot,
    kTelemetry,
    kMark,
    kSnapAB,
    kLogSize,
    kBtnA,
    kBtnB,
    kBtnX,
    kBtnY,
    kGyro,
    kGyroSens,
    kLogUpload,
    kLogAuto,
    kThreads,
    kGyroFire,
    kVSync,
    kPresentDelay,
    kIntro,
    kPipboyZoom,
    kHwThreads,
    kHavokThreads,
    kShareCores,
    kCount
};
Item g_remap = kCount;                      // the face-button row waiting for the user to press the new button
const char* const kLabels[kCount] = {
    "RESUME GAME",    "UPDATE NSP",     "QUIT TO HOME MENU", "GRAPHICS PRESET", "FRAME LIMIT",    "ANTIALIASING",
    "SHADOWS",        "GRASS",          "DECALS",            "WATER",           "LOD DISTANCE",
    "ACTOR DISTANCE", "STATS OVERLAY",     "FPS",             "FRAME TIME",     "GPU TIME",
    "MEMORY",
    "CLOCKS",         "SHADERS",        "DISPLAY",           "TAKE SCREENSHOT", "SAVE TELEMETRY", "MARK SCENE",
    "SNAP A/B (1 S)",  "LOG SIZE",       "SWITCH A",          "SWITCH B",        "SWITCH X",
    "SWITCH Y",        "GYRO AIM",       "GYRO SENSITIVITY",  "UPLOAD LOG",      "AUTO UPLOAD LOGS",
    "GAME THREADS",    "GYRO ON FIRE",   "VSYNC",             "PRESENT DELAY",   "SKIP INTRO",
    "PIP-BOY ZOOM",    "HW THREADS",     "HAVOK THREADS",     "SHARE CORE 2",
};

static const Item kGameItems[] = {kResume, kUpdate, kQuit};
static const Item kGraphicsItems[] = {kGraphics, kLimit, kAA, kVSync, kPipboyZoom};
// what each Switch face button sends to the game, and the gyro aim
static const Item kControlsItems[] = {kBtnA, kBtnB, kBtnX, kBtnY, kGyro, kGyroSens, kGyroFire};
// The performance reductions: each one is an extra INI override on top of the preset, applied at the next start.
static const Item kPerfItems[] = {kPerfShadow, kPerfGrass, kPerfDecal, kPerfWater, kPerfLod, kPerfActors, kThreads,
                                  kHwThreads, kHavokThreads, kShareCores};
static const Item kTelemetryClosed[] = {kStats, kScreenshot, kMark, kSnapAB, kTelemetry, kLogSize, kLogUpload, kLogAuto};
static const Item kTelemetryOpen[] = {kStats,  kStatsFps,  kStatsFrame, kStatsGpu, kStatsMem,
                                      kStatsClocks, kStatsShaders, kStatsDisplay, kScreenshot, kMark, kSnapAB, kTelemetry,
                                      kLogSize, kLogUpload, kLogAuto};

struct StatChild
{
    Item item;
    const char* key;
    const char* name;
};
const StatChild kStatChildren[] = {
    {kStatsFps, "stats_fps", "fps"},           {kStatsFrame, "stats_frame", "frame time"},
    {kStatsGpu, "stats_gpu", "gpu time"},      {kStatsMem, "stats_mem", "memory"},
    {kStatsClocks, "stats_clocks", "clocks"},  {kStatsShaders, "stats_shaders", "shaders"},
    {kStatsDisplay, "stats_display", "display"},
};

bool is_stats_child(Item it) { return it >= kStatsFps && it <= kStatsDisplay; }

// The megaton.ini key behind each performance reduction (host_window_switch.cpp turns them into INI overrides).
const char* perf_key(Item it)
{
    switch (it)
    {
    case kPerfShadow: return "perf_shadows";
    case kPerfGrass: return "perf_grass";
    case kPerfDecal: return "perf_decals";
    case kPerfWater: return "perf_water";
    case kPerfLod: return "perf_lod";
    case kPerfActors: return "perf_actors";
    default: return "";
    }
}

const StatChild* child_info(Item it)
{
    for (const StatChild& c : kStatChildren)
        if (c.item == it) return &c;
    return nullptr;
}

bool same_update(const MegatonUpdateInfo& a, const MegatonUpdateInfo& b)
{
    return a.state == b.state && a.progress == b.progress && !strcmp(a.latest, b.latest) &&
           !strcmp(a.message, b.message);
}
void refresh_update()
{
    if (!g_host.update_get) return;
    MegatonUpdateInfo n{};
    g_host.update_get(&n);
    if (!same_update(n, g_update))
    {
        g_update = n;
        g_dirty = true;
    }
}
bool update_banner_visible()
{
    // Only a release worth acting on: an offline console or a failed check is not the player's business (the check
    // retries quietly when the menu opens). An install in progress or done stays visible.
    return g_update.state == MEGATON_UPDATE_AVAILABLE || g_update.state == MEGATON_UPDATE_DOWNLOADING ||
           g_update.state == MEGATON_UPDATE_INSTALLING || g_update.state == MEGATON_UPDATE_DONE ||
           g_update.state == MEGATON_UPDATE_ERROR;      // a failure must be visible: A retries
}

std::string setting(const char* key)
{
    const char* v = g_host.get ? g_host.get(key) : nullptr;
    return v ? v : "";
}
void set_setting(const char* key, const char* v)
{
    if (g_host.set) g_host.set(key, v);
}
bool setting_on(const char* key)
{
    const std::string v = setting(key);
    return v.empty() || v != "0";
}
bool stats_master_on() { return setting("stats") == "1"; }
// an overlay with every field off would draw an empty panel: nothing is shown then
bool stats_field_on()
{
    for (const StatChild& c : kStatChildren)
        if (setting_on(c.key)) return true;
    return false;
}

std::string upper(std::string s)
{
    for (char& c : s)
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    return s;
}

// "CPU/GPU/EMC" caps of a preset; MAX is the console's stock maximum for the mode.
std::string clock_text(const MegatonClockPreset& c)
{
    char b[48];
    if (c.gpu_mhz && c.emc_mhz) snprintf(b, sizeof b, "%u/%u/%u", c.cpu_mhz, c.gpu_mhz, c.emc_mhz);
    else if (c.gpu_mhz) snprintf(b, sizeof b, "%u/%u/MAX", c.cpu_mhz, c.gpu_mhz);
    else if (c.emc_mhz) snprintf(b, sizeof b, "%u/MAX/%u", c.cpu_mhz, c.emc_mhz);
    else snprintf(b, sizeof b, "%u/MAX/MAX", c.cpu_mhz);
    return b;
}

void visible_items(const Item** out, int* count)
{
    if (g_tab == kTabGame)
    {
        *out = kGameItems;
        *count = (int)(sizeof kGameItems / sizeof kGameItems[0]);
    }
    else if (g_tab == kTabGraphics)
    {
        *out = kGraphicsItems;
        *count = (int)(sizeof kGraphicsItems / sizeof kGraphicsItems[0]);
    }
    else if (g_tab == kTabControls)
    {
        *out = kControlsItems;
        *count = (int)(sizeof kControlsItems / sizeof kControlsItems[0]);
    }
    else if (g_tab == kTabPerf)
    {
        *out = kPerfItems;
        *count = (int)(sizeof kPerfItems / sizeof kPerfItems[0]);
    }
    else if (stats_master_on())
    {
        *out = kTelemetryOpen;
        *count = (int)(sizeof kTelemetryOpen / sizeof kTelemetryOpen[0]);
    }
    else
    {
        *out = kTelemetryClosed;
        *count = (int)(sizeof kTelemetryClosed / sizeof kTelemetryClosed[0]);
    }
}

Item current_item()
{
    const Item* items = nullptr;
    int n = 0;
    visible_items(&items, &n);
    int& row = g_row[g_tab];
    if (row < 0) row = 0;
    if (row >= n) row = n - 1;
    return n > 0 ? items[row] : kResume;
}

const char* face_key(Item it)
{
    return it == kBtnA ? "btn_a" : it == kBtnB ? "btn_b" : it == kBtnX ? "btn_x" : "btn_y";
}

std::string value_of(Item item)
{
    if (item == kResume)
    {
#ifdef MEGATON_DEV_LAUNCHER_ONLY
        if (g_launcher_only) return "NO GAME";
#endif
        return "";
    }
    if (item == kUpdate)
    {
        char b[64];
        // Nothing to show when there is no update, the console is offline or the check failed: silent, unless there
        // is a release to act on or an install to follow.
        switch (g_update.state)
        {
            case MEGATON_UPDATE_AVAILABLE: return upper(g_update.latest[0] ? g_update.latest : "new release") + " AVAILABLE";
            case MEGATON_UPDATE_DOWNLOADING:
                snprintf(b, sizeof b, "DOWNLOADING %d%%", g_update.progress);
                return b;
            case MEGATON_UPDATE_INSTALLING:
                snprintf(b, sizeof b, "INSTALLING %d%%", g_update.progress);
                return b;
            case MEGATON_UPDATE_DONE: return "RELAUNCH TO APPLY";
            case MEGATON_UPDATE_ERROR: return "FAILED - A: RETRY";
            default: return "";
        }
    }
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
    if (item == kGraphics)
    {
        const std::string cur = setting("graphics").empty() ? "low" : setting("graphics");
        if (cur == "custom") return "CUSTOM  GAME MENU";
        return upper(cur) + "  " + clock_text(megaton_clocks_for(cur.c_str()));
    }
    if (item >= kBtnA && item <= kBtnY)
    {
        if (g_remap == item) return "PRESS A/B/X/Y";
        const std::string v = setting(face_key(item));
        return v.empty() ? "?" : upper(v);
    }
    if (item == kGyro) return setting("gyro_aim") == "1" ? "ON" : "OFF";
    if (item == kLogAuto) return setting("log_upload") == "1" ? "ON" : "OFF";
    if (item == kThreads) return setting_on("threads") ? "ON" : "OFF";
    if (item == kHwThreads)
    {
        const std::string v = setting("hw_threads");
        return v.empty() ? "3" : v;
    }
    if (item == kHavokThreads)
    {
        const std::string v = setting("havok_threads");
        return v.empty() ? "2" : v;
    }
    if (item == kShareCores) return setting_on("share_cores") ? "ON" : "OFF";
    if (item == kGyroFire) return setting_on("gyro_fire") ? "ON" : "OFF";
    if (item == kVSync) return setting_on("vsync") ? "ON" : "OFF";
    if (item == kPresentDelay) return setting_on("present_delay") ? "ON" : "OFF";
    if (item == kIntro) return setting_on("intro") ? "ON" : "OFF";
    if (item == kPipboyZoom) return setting_on("pipboy_zoom") ? "ON" : "OFF";
    if (item == kGyroSens)
    {
        const std::string v = setting("gyro_sensitivity");
        return v.empty() ? "5" : v;
    }
    if (item == kLogSize)
    {
        uint64_t cur = 0, arch = 0, cap = 40;
        int files = 0;
        if (g_host.log_info) g_host.log_info(&cur, &arch, &files, &cap);
        char b[96];
        snprintf(b, sizeof b, "NOW %llu KB  ARCH %.1f/%llu MB (%d)", (unsigned long long)(cur >> 10),
                 (double)arch / 1048576.0, (unsigned long long)cap, files);
        return b;
    }
    if (item == kPerfLod)
    {
        const int v = atoi(setting("perf_lod").c_str());
        return v >= 2 ? "MINIMAL" : v == 1 ? "SHORT" : "FULL";
    }
    // the reductions are stored as "1 = reduced"; the row shows the feature itself, so its default is ON
    if (item >= kPerfShadow && item <= kPerfActors) return setting_on(perf_key(item)) ? "OFF" : "ON";
    return "";
}

void status(const std::string& s)
{
    g_status = s;
    g_dirty = true;
}

const char* next_graphics(int dir)
{
    static const char* const order[] = {"low", "medium", "high", "ultra", "custom"};
    const std::string cur = setting("graphics");
    for (int i = 0; i < 4; ++i)
        if (cur == order[i]) return order[(i + (dir < 0 ? 3 : 1)) % 4];
    return order[0];   // low is the default
}

void change_item(int dir)
{
    const Item item = current_item();
    if (item == kStats)
    {
        const bool on = stats_master_on();
        set_setting("stats", on ? "0" : "1");
        if (!on && !stats_field_on()) set_setting("stats_fps", "1");   // nothing to show: start with the fps line
        g_stats_on = !on;
        g_row[kTabTelemetry] = 0;
        g_stats_last.clear();
        g_dirty = true;
        status(on ? "stats overlay off" : "stats overlay on");
    }
    else if (is_stats_child(item))
    {
        const StatChild* c = child_info(item);
        if (!c) return;
        const bool on = setting_on(c->key);
        set_setting(c->key, on ? "0" : "1");
        g_stats_last.clear();
        g_dirty = true;
        status(std::string("stats field ") + c->name + (on ? " off" : " on"));
    }
    else if (item == kLimit)
    {
        // 0, 30, 35, ... 60: every step a rate the game can be held at
        static const char* const rates[] = {"0", "30", "35", "40", "45", "50", "55", "60"};
        const std::string cur = setting("fps_limit");
        int at = 0;
        for (int i = 0; i < 8; ++i)
            if (cur == rates[i]) at = i;
        at = (at + (dir < 0 ? 7 : 1)) % 8;
        const char* next = rates[at];
        set_setting("fps_limit", next);
        status(!strcmp(next, "0") ? "frame limit off" : std::string("frame limit ") + next + " fps");
    }
    else if (item == kAA)
    {
        const std::string cur = setting("aa");
        const char* next;
        if (dir < 0)
            next = cur == "off" ? "fxaa+" : cur == "fxaa+" ? "fxaa" : "off";
        else
            next = cur == "off" ? "fxaa" : cur == "fxaa" ? "fxaa+" : "off";
        set_setting("aa", next);
        status(!strcmp(next, "off") ? "antialiasing off" : !strcmp(next, "fxaa") ? "FXAA on" : "FXAA + sharpening on");
    }
    else if (item >= kBtnA && item <= kBtnY)
    {
        const char* key = face_key(item);
        const std::string cur = setting(key);
        const char next = cur == "a" ? 'b' : cur == "b" ? 'x' : cur == "x" ? 'y' : 'a';
        char v[2] = {next, 0};
        set_setting(key, v);
        status(std::string(kLabels[item]) + " sends " + upper(v));
    }
    else if (item == kThreads)
    {
        const bool on = setting_on("threads");
        set_setting("threads", on ? "0" : "1");
        status(on ? "game threads off (restart to apply)"
                  : "game threads on: AI, particles and Havok across 3 cores (restart to apply)");
    }
    else if (item == kHwThreads)
    {
        int v = atoi(setting("hw_threads").c_str());
        if (v < 1 || v > 4) v = 3;
        v = v % 4 + 1;
        char b[4];
        snprintf(b, sizeof b, "%d", v);
        set_setting("hw_threads", b);
        status(std::string("iNumHWThreads: ") + b + " (restart to apply)");
    }
    else if (item == kHavokThreads)
    {
        int v = atoi(setting("havok_threads").c_str());
        if (v < 1 || v > 3) v = 2;
        v = v % 3 + 1;
        char b[4];
        snprintf(b, sizeof b, "%d", v);
        set_setting("havok_threads", b);
        status(std::string("iNumHavokThreads: ") + b + " (restart to apply)");
    }
    else if (item == kShareCores)
    {
        const bool on = setting_on("share_cores");
        set_setting("share_cores", on ? "0" : "1");
        status(on ? "workers pinned to their core (restart to apply)"
                  : "workers may share the renderer's core (restart to apply)");
    }
    else if (item == kVSync)
    {
        const bool on = setting_on("vsync");
        set_setting("vsync", on ? "0" : "1");
        status(on ? "vsync off (restart to apply)" : "vsync on (restart to apply)");
    }
    else if (item == kPipboyZoom)
    {
        const bool on = setting_on("pipboy_zoom");
        set_setting("pipboy_zoom", on ? "0" : "1");
        status(on ? "pip-boy zoom off (restart to apply)" : "pip-boy zoom on: fills the screen (restart to apply)");
    }
    else if (item == kIntro)
    {
        const bool on = setting_on("intro");
        set_setting("intro", on ? "0" : "1");
        status(on ? "intro plays at the next start" : "intro skipped at the next start");
    }
    else if (item == kPresentDelay)
    {
        const bool on = setting_on("present_delay");
        set_setting("present_delay", on ? "0" : "1");
        status(on ? "present delay off (one frame less latency)" : "present delay on (CPU/GPU overlap, one frame more latency)");
    }
    else if (item == kGyroFire)
    {
        const bool on = setting_on("gyro_fire");
        set_setting("gyro_fire", on ? "0" : "1");
        status(on ? "gyro on fire off (aim only)" : "gyro on fire on (aim and shoot)");
    }
    else if (item == kLogAuto)
    {
        const bool on = setting("log_upload") == "1";
        set_setting("log_upload", on ? "0" : "1");
        status(on ? "automatic log upload off" : "automatic log upload on (sent at the next start)");
    }
    else if (item == kGyro)
    {
        const bool on = setting("gyro_aim") == "1";
        set_setting("gyro_aim", on ? "0" : "1");
        status(on ? "gyro aim off" : "gyro aim on (sensitivity " + setting("gyro_sensitivity") + ")");
    }
    else if (item == kGyroSens)
    {
        int v = atoi(setting("gyro_sensitivity").c_str());
        if (v < 1 || v > 10) v = 5;
        v = (v - 1 + (dir < 0 ? 9 : 1)) % 10 + 1;    // left lowers the number, right raises it
        char b[4];
        snprintf(b, sizeof b, "%d", v);
        set_setting("gyro_sensitivity", b);
        status(std::string("gyro sensitivity: ") + b);
    }
    else if (item == kPerfLod)
    {
        const int v = atoi(setting("perf_lod").c_str());
        const int next = (v + (dir < 0 ? 2 : 1)) % 3;
        set_setting("perf_lod", next == 2 ? "2" : next == 1 ? "1" : "0");
        status(std::string("lod distance: ") + (next == 2 ? "MINIMAL" : next == 1 ? "SHORT" : "FULL") +
               " (restart the game to apply)");
    }
    else if (item >= kPerfShadow && item <= kPerfActors)
    {
        const char* k = perf_key(item);
        const bool reduced = setting_on(k);
        set_setting(k, reduced ? "0" : "1");
        status(std::string(kLabels[item]) + (reduced ? ": ON" : ": OFF") + " (restart the game to apply)");
    }

    else if (item == kGraphics)
    {
        const char* g = next_graphics(dir);
        set_setting("graphics", g);
        status(!strcmp(g, "custom")
                   ? "graphics preset: CUSTOM - the game's own Display menu decides (restart the game to apply)"
                   : std::string("graphics preset: ") + upper(g) + "  clocks " + clock_text(megaton_clocks_for(g)) +
                         " (restart the game to apply)");
    }
}

void do_action()
{
    const Item item = current_item();
    if (item != kQuit) g_quit_armed = false;
    switch (item)
    {
        case kResume:
#ifdef MEGATON_DEV_LAUNCHER_ONLY
            if (g_launcher_only)
            {
                status("dev launcher only: no game is running");
                break;
            }
#endif
            g_open = false;
            g_dirty = true;
            break;
        case kUpdate:
            if (g_host.update_action) g_host.update_action();
            break;
        case kGraphics:
        case kLimit:
        case kAA:
        case kPerfShadow:
        case kPerfGrass:
        case kPerfDecal:
        case kPerfWater:
        case kPerfLod:
        case kPerfActors:
        case kStats:
        case kStatsFps:
        case kStatsFrame:
        case kStatsGpu:
        case kStatsMem:
        case kStatsClocks:
        case kStatsShaders:
        case kStatsDisplay:
        case kGyro:
        case kGyroSens:
        case kLogAuto:
        case kThreads:
        case kHwThreads:
        case kHavokThreads:
        case kShareCores:
        case kGyroFire:
        case kVSync:
        case kPresentDelay:
        case kIntro:
        case kPipboyZoom: change_item(1); break;
        case kBtnA:
        case kBtnB:
        case kBtnX:
        case kBtnY:
            // A asks for the new button instead of cycling: clearer than guessing the value order
            g_remap = item;
            status(std::string("press the new button for ") + kLabels[item] + ": A, B, X or Y (PLUS cancels)");
            g_dirty = true;
            break;
        case kScreenshot:
            if (g_host.screenshot) g_host.screenshot();
            break;
        case kMark:
            if (g_host.mark_scene) g_host.mark_scene();
            break;
        case kSnapAB:
            if (g_host.snap_ab) g_host.snap_ab();
            break;
        case kLogSize:
        {
            uint64_t cur = 0, arch = 0, cap = 40;
            int files = 0;
            if (g_host.log_info) g_host.log_info(&cur, &arch, &files, &cap);
            char b[128];
            snprintf(b, sizeof b, "logs: now %llu KB; %d past sessions, %.1f MB of %llu MB (oldest deleted first)",
                     (unsigned long long)(cur >> 10), files, (double)arch / 1048576.0, (unsigned long long)cap);
            status(b);
            break;
        }
        case kTelemetry:
            if (g_host.save_telemetry) g_host.save_telemetry();
            break;
        case kLogUpload:
            if (g_host.upload_log) g_host.upload_log();
            break;
        case kQuit:
            if (!g_quit_armed)
            {
                g_quit_armed = true;
                status("press A again to quit (unsaved progress is lost)");
            }
            else if (g_host.quit)
                g_host.quit();
            break;
        default: break;
    }
}

void draw_menu()
{
    uint32_t* px = g_px.data();
    const int W = (int)kW, H = (int)kH;

    // Pip-Boy-style housing: rounded dark-green bezel with a raised rim, corner screws and a recessed glass screen.
    const int sx = 18, sy = 10, sw = W - 36, sh = H - 20, sr = 26;
    fill_rect(px, W, H, 0, 0, W, H, rgb(1, 4, 3));
    fill_rrect(px, W, H, 1, 1, W - 2, H - 2, 30, kBezel);
    stroke_rrect(px, W, H, 1, 1, W - 2, H - 2, 30, 2, kBezelHi);
    stroke_rrect(px, W, H, 3, 3, W - 6, H - 6, 28, 1, rgb(17, 40, 28));
    fill_rrect(px, W, H, sx - 5, sy - 5, sw + 10, sh + 10, sr + 5, kBezelLo);
    stroke_rrect(px, W, H, sx - 4, sy - 4, sw + 8, sh + 8, sr + 4, 1, rgb(28, 68, 46));
    draw_screen_bg(px, W, H, sx, sy, sw, sh, sr);

    // header: title, version box, game/display line
    draw_text_glow(px, W, H, 40, 20, 4, kPhosHi, kPhosFaint, g_host.title ? g_host.title : "MEGATON");
    if (g_host.version)
    {
        const int tw = text_width(2, g_host.version);
        const int bx = W - 40 - tw - 20;
        fill_rrect(px, W, H, bx, 22, tw + 20, 26, 6, kPanel);
        stroke_rrect(px, W, H, bx, 22, tw + 20, 26, 6, 1, kLine);
        draw_text(px, W, H, bx + 10, 29, 2, kPhos, g_host.version);
    }
    char info[160];
#ifdef MEGATON_DEV_LAUNCHER_ONLY
    if (g_launcher_only)
        snprintf(info, sizeof info, "FALLOUT 3 1.7.0.3   %ux%u   %d FPS   DEV LAUNCHER (NO GAME FILES)", g_w, g_h,
                 (int)(g_fps + 0.5));
    else
#endif
        snprintf(info, sizeof info, "FALLOUT 3 1.7.0.3   %ux%u   %d FPS", g_w, g_h, (int)(g_fps + 0.5));
    draw_text(px, W, H, 40, 62, 2, kPhosDim, info);
    fill_rect(px, W, H, 40, 86, W - 80, 1, kLine);
    fill_rect(px, W, H, 40, 85, 96, 2, kPhos);
    for (int i = 0; i < 8; ++i) fill_rect(px, W, H, W - 46 - i * 12, 85, 6, 2, kPhosFaint);

    // The update banner: a full-width strip under the header when a release is available, being installed or done.
    // Nothing for offline or a failed check (see update_banner_visible).
    const bool banner = update_banner_visible();
    if (banner)
    {
        const int bx = 40, by = 94, bw = W - 80, bh = 42;
        uint32_t edge = kPhos, fillc = kPanel, fg = kPhosHi;
        int progress = -1;
        char text[128] = {};
        const std::string tag = upper(g_update.latest[0] ? g_update.latest : "NEW RELEASE");
        switch (g_update.state)
        {
            case MEGATON_UPDATE_AVAILABLE:
                edge = kPhos;
                snprintf(text, sizeof text, "NEW RELEASE %s AVAILABLE - UPDATE NSP (GAME TAB)", tag.c_str());
                break;
            case MEGATON_UPDATE_DOWNLOADING:
                edge = kPhos;
                progress = g_update.progress;
                snprintf(text, sizeof text, "1/2 DOWNLOADING UPDATE %s  %d%% - KEEP THE CONSOLE ON", tag.c_str(),
                         g_update.progress);
                break;
            case MEGATON_UPDATE_INSTALLING:
                edge = kPhos;
                progress = g_update.progress;
                snprintf(text, sizeof text, "2/2 INSTALLING UPDATE %s  %d%% - DO NOT TURN OFF", tag.c_str(),
                         g_update.progress);
                break;
            case MEGATON_UPDATE_DONE:
                edge = kPhosHi;
                fillc = kPhos;
                fg = kInk;
                snprintf(text, sizeof text, "UPDATE %s INSTALLED - PRESS A TO RELAUNCH MEGATON", tag.c_str());
                break;
            default:
                edge = kErr;
                fg = kErr;
                snprintf(text, sizeof text, "UPDATE FAILED: %.100s",
                         g_update.message[0] ? g_update.message : "SELECT UPDATE NSP TO TRY AGAIN");
                break;
        }
        if (strlen(text) > 69) text[69] = 0;
        fill_rrect(px, W, H, bx, by, bw, bh, 6, fillc);
        stroke_rrect(px, W, H, bx, by, bw, bh, 6, 2, edge);
        if (fillc != kPhos) fill_rect(px, W, H, bx + 6, by + 6, 5, bh - 12, edge);
        draw_text(px, W, H, bx + 20, by + 11, 2, fg, text);
        if (progress >= 0 && fillc != kPhos)
        {
            const int p = progress < 0 ? 0 : progress > 100 ? 100 : progress;
            fill_rect(px, W, H, bx + 20, by + bh - 10, bw - 40, 3, kPhosFaint);
            fill_rect(px, W, H, bx + 20, by + bh - 10, (bw - 40) * p / 100, 3, edge);
        }
    }

    // Pip-Boy tab bar: four pages (Game, Graphics, Perf, Telemetry), switched with L/R.
    const int tab_y = banner ? 144 : 96;
    const int tab_h = 28;
    const int tabs_x = 30, tabs_w = W - 60, tab_gap = 6;
    const int tab_w = (tabs_w - tab_gap * (kTabCount - 1)) / kTabCount;
    for (int i = 0; i < kTabCount; ++i)
    {
        const int x = tabs_x + i * (tab_w + tab_gap);
        const bool active = i == g_tab;
        if (active)
        {
            fill_rrect(px, W, H, x, tab_y, tab_w, tab_h, 6, kPhos);
            stroke_rrect(px, W, H, x, tab_y, tab_w, tab_h, 6, 2, kPhosHi);
        }
        else
        {
            fill_rrect(px, W, H, x, tab_y, tab_w, tab_h, 6, kPanel);
            stroke_rrect(px, W, H, x, tab_y, tab_w, tab_h, 6, 1, kLine);
        }
        const char* label = kTabLabels[i];
        const int lw = text_width(2, label);
        draw_text(px, W, H, x + (tab_w - lw) / 2, tab_y + 7, 2, active ? kInk : kPhosDim, label);
    }

    // content panel: fixed frame so switching tabs or opening the dropdown does not jump
    const int box_x = 30, box_w = W - 60;
    const int box_y = tab_y + tab_h + 6;
    const int box_bottom = 438;
    const int box_h = box_bottom - box_y;
    fill_rrect(px, W, H, box_x, box_y, box_w, box_h, 10, rgb(4, 16, 10));
    stroke_rrect(px, W, H, box_x, box_y, box_w, box_h, 10, 2, kLine);
    fill_rect(px, W, H, box_x + 10, box_y, 22, 2, kPhos);
    fill_rect(px, W, H, box_x + box_w - 32, box_y + box_h - 2, 22, 2, kPhos);

    const Item* items = nullptr;
    int n = 0;
    visible_items(&items, &n);
    if (g_row[g_tab] < 0) g_row[g_tab] = 0;
    if (g_row[g_tab] >= n) g_row[g_tab] = n - 1;
    const int sel_idx = g_row[g_tab];

    int y = box_y + 12;
    int top_no = 0;
    int stats_header_y = -1;
    int prev_child_y = -1;
    int content_bottom = box_y + 12;               // where the last drawn row ends: the blocks below start under it
    for (int idx = 0; idx < n; ++idx)
    {
        const Item it = items[idx];
        const bool child = is_stats_child(it);
        const bool sel = idx == sel_idx;
        const int pitch = child ? 22 : 27;
        if (!child)
        {
            ++top_no;
            if (it == kStats) stats_header_y = y;
        }
        if (sel)
        {
            if (child)
                fill_rect(px, W, H, 34, y - 4, W - 68, 21, kPhos);
            else
                fill_rect(px, W, H, 34, y - 6, W - 68, 25, kPhos);
        }
        else if (!child && idx > 0)
        {
            fill_rect(px, W, H, 42, y - 7, W - 84, 1, kRowLine);
        }

        const uint32_t lc = sel ? kInk : kPhos;
        if (child)
        {
            const uint32_t bc = sel ? kInk : kLine;
            const int top = y - 4;
            if (prev_child_y < 0 && stats_header_y >= 0 && top > stats_header_y + 19)
                fill_rect(px, W, H, 90, stats_header_y + 20, 1, top - (stats_header_y + 20), kLine);
            fill_rect(px, W, H, 90, top, 1, 21, bc);
            fill_rect(px, W, H, 90, y + 7, 14, 1, bc);
            draw_text(px, W, H, 112, y, 2, lc, kLabels[it]);
        }
        else
        {
            char num[16];
            snprintf(num, sizeof num, "%02d", top_no);
            draw_text(px, W, H, 56, y, 2, sel ? kInk : kPhosFaint, num);
            if (sel) draw_text(px, W, H, 40, y, 2, kInk, ">");
            draw_text(px, W, H, 84, y, 2, lc, kLabels[it]);
            if (it == kStats)
            {
                const int cx = 84 + text_width(2, kLabels[it]) + 14;
                draw_chevron(px, W, H, cx, y + 2, stats_master_on(), sel ? kInk : kPhos);
            }
        }

        if (it == kStats || child)
        {
            bool on;
            if (child)
            {
                const StatChild* c = child_info(it);
                on = c && setting_on(c->key);
            }
            else
                on = stats_master_on();
            const int cb_size = 14;
            const int text_col = W - 46 - text_width(2, "OFF");
            const int cb_x = text_col - 10 - cb_size;
            const uint32_t edge = sel ? kInk : (on ? kPhos : kPhosDim);
            const uint32_t mark = sel ? kInk : kPhosHi;
            draw_checkbox(px, W, H, cb_x, y, cb_size, on, edge, mark);
            const char* state = on ? "ON" : "OFF";
            const int swid = text_width(2, state);
            const int ox = text_col + (text_width(2, "OFF") - swid) / 2;
            draw_text(px, W, H, ox, y, 2, sel ? kInk : (on ? kPhos : kPhosDim), state);
        }
        else
        {
            const std::string v = value_of(it);
            if (!v.empty())
            {
                uint32_t vc = sel ? kInk : kPhosDim;
                if (!sel && it == kUpdate &&
                    (g_update.state == MEGATON_UPDATE_AVAILABLE || g_update.state == MEGATON_UPDATE_DONE))
                    vc = kPhosHi;
                const int vw = text_width(2, v.c_str());
                draw_text(px, W, H, W - 46 - vw, y, 2, vc, v.c_str());
            }
            else if (it == kQuit || it == kScreenshot || it == kTelemetry || it == kMark || it == kSnapAB || it == kLogUpload)
            {
                const char* hint = it == kQuit ? "A: EXIT" : it == kScreenshot || it == kSnapAB ? "A: RUN" : it == kMark ? "A: MARK" : it == kLogUpload ? "A: SEND" : "A: SAVE";
                const int hw = text_width(2, hint);
                draw_text(px, W, H, W - 46 - hw, y, 2, sel ? kInk : kPhosDim, hint);
            }
        }
        content_bottom = y + (child ? 17 : 19);
        if (child) prev_child_y = y;
        y += pitch;
        if (child && idx + 1 < n && !is_stats_child(items[idx + 1])) y += 4;
    }

    // GRAPHICS: the clock profile each preset asks for at the next start, and the clocks running now.
    if (g_tab == kTabGraphics)
    {
        const std::string cur = setting("graphics").empty() ? "low" : setting("graphics");
        struct Entry { const char* name; std::string text; };
        std::vector<Entry> list;
        for (const MegatonClockPreset& c : kMegatonClockPresets) list.push_back({c.preset, clock_text(c)});
        list.push_back({"custom", "game menu"});         // no overrides from us: the game's Display menu
        // Under the item list, never over it, and only what fits above the panel's bottom edge (the list grows
        // with every option added: a fixed y here drew the table on top of the rows).
        const int block_h = 20 + (int)((list.size() + 1) / 2) * 17 + 4 + 17 + 14;
        int iy = content_bottom + 12 > box_y + 140 ? content_bottom + 12 : box_y + 140;
        if (iy + block_h <= box_bottom - 4)
        {
            draw_text(px, W, H, 56, iy, 2, kPhos, "CLOCKS BY PRESET (NEXT START)");
            iy += 20;
            for (size_t i = 0; i < list.size(); ++i)
            {
                const int x = (i & 1) ? 500 : 56, y = iy + (int)(i / 2) * 17;
                const bool active = cur == list[i].name;
                char line[64];
                snprintf(line, sizeof line, "%-7s %s", upper(list[i].name).c_str(), list[i].text.c_str());
                draw_text(px, W, H, x, y, 2, active ? kPhosHi : kPhosDim, line);
            }
            iy += (int)((list.size() + 1) / 2) * 17 + 4;
            char now[64];
            snprintf(now, sizeof now, "NOW     %u/%u/%u MHZ", g_stats.cpu_mhz, g_stats.gpu_mhz, g_stats.emc_mhz);
            draw_text(px, W, H, 56, iy, 2, kPhos, now);
            draw_text(px, W, H, 56, iy + 17, 1, kPhosFaint, "MAX = THE CONSOLE'S STOCK MAXIMUM FOR THE MODE");
        }
    }

    // CONTROLS: how the mapper is used, at the bottom of the panel.
    if (g_tab == kTabControls)
    {
        int iy = box_bottom - 60;
        if (iy < content_bottom + 12) iy = content_bottom + 12;     // under the list, never over it
        // each line only while it still fits above the panel's bottom edge
        auto hint = [&](int size, uint32_t c, const char* text) {
            if (iy + size + 4 > box_bottom) return;
            draw_text(px, W, H, 56, iy, size, c, text);
            iy += size + 6;
        };
        hint(2, kPhos, "A: PRESS THE BUTTON TO ASSIGN");
        hint(2, kPhosDim, "LEFT/RIGHT: CYCLE THE VALUE");
        hint(2, kPhosDim, "SKYRIM-LIKE: SWITCH X = Y, SWITCH Y = X");
        hint(1, kPhosFaint, "SWITCH X = Y MEANS: PRESSING X SENDS THE GAME'S Y BUTTON (JUMP)");
    }

    // status/console line: wrapped once, prompt marker, bright on the first line
    if (!g_status.empty())
    {
        std::string s = g_status;
        int line = 0;
        while (!s.empty() && line < 2)
        {
            std::string part = s.substr(0, 72);
            const size_t sp = part.find_last_of(' ');
            if (s.size() > 72 && sp != std::string::npos && sp > 40) part = s.substr(0, sp);
            if (line == 0) draw_text(px, W, H, 40, 458, 2, kPhosHi, ">");
            draw_text(px, W, H, 58, 458 + line * 17, 2, line == 0 ? kPhosHi : kPhosDim, part.c_str());
            s = s.size() > part.size() ? s.substr(part.size() + (s[part.size()] == ' ' ? 1 : 0)) : std::string();
            ++line;
        }
    }
    else
        draw_text(px, W, H, 40, 458, 2, kPhosFaint, "> AWAITING INPUT_");

    fill_rect(px, W, H, 40, 500, W - 80, 1, kLine);
    static const char* const kFooter = "L/R TAB   UP/DOWN MOVE   LEFT/RIGHT CHANGE   A SELECT   B CLOSE";
    const int fw = text_width(2, kFooter);
    draw_text(px, W, H, (W - fw) / 2, 508, 2, kPhosDim, kFooter);

    // CRT filter over the glass, then a crisp bezel edge and the corner screws on top.
    draw_crt_filter(px, W, H, sx, sy, sw, sh, sr);
    stroke_rrect(px, W, H, sx, sy, sw, sh, sr, 2, kGlassEdge);
    stroke_rrect(px, W, H, sx + 2, sy + 2, sw - 4, sh - 4, sr - 2, 1, rgb(22, 68, 43));
    draw_screw(px, W, H, 12, 13);
    draw_screw(px, W, H, W - 13, 13);
    draw_screw(px, W, H, 12, H - 13);
    draw_screw(px, W, H, W - 13, H - 13);

    g_dirty = false;
    ++g_version;
}

// A line in the stats panel's pixel buffer (Bresenham, clipped).
void draw_line(uint32_t* px, int sw, int sh, int x0, int y0, int x1, int y1, uint32_t c)
{
    int dx = x1 - x0, dy = y1 - y0;
    const int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1;
    dx = dx < 0 ? -dx : dx;
    dy = dy < 0 ? -dy : dy;
    int err = dx - dy;
    for (;;)
    {
        if (x0 >= 0 && x0 < sw && y0 >= 0 && y0 < sh) px[(size_t)y0 * sw + x0] = c;
        if (x0 == x1 && y0 == y1) break;
        const int e2 = 2 * err;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx) { err += dx; y0 += sy; }
    }
}

// The frame-time history: one point per 0.5 s slice (the worst frame in it), a fixed scale of at least 50 ms so a
// calm run looks calm, the 30 fps budget as a dotted line, yellow past 33 ms and red past 60 ms.
void draw_spark(uint32_t* px, int W, int H, int y0)
{
    const int x0 = 12, gw = W - 24, gh = 36;
    const uint32_t vmax = g_stats.spark_max_ms > 50 ? g_stats.spark_max_ms : 50;
    fill_rect(px, W, H, x0, y0, gw, 1, kLine);
    fill_rect(px, W, H, x0, y0 + gh - 1, gw, 1, kLine);
    fill_rect(px, W, H, x0, y0, 1, gh, kLine);
    fill_rect(px, W, H, x0 + gw - 1, y0, 1, gh, kLine);
    auto yv = [&](uint32_t ms) { return y0 + gh - 2 - (int)((uint64_t)(gh - 3) * (ms > vmax ? vmax : ms) / vmax); };
    const int y33 = yv(33);
    for (int x = x0 + 1; x < x0 + gw - 1; x += 4) fill_rect(px, W, H, x, y33, 2, 1, kPhosFaint);
    int lastx = -1, lasty = 0;
    for (int i = 0; i < g_stats.spark_n; ++i)
    {
        const uint32_t ms = g_stats.spark[i];
        const int x = x0 + 1 + (gw - 2) * i / (g_stats.spark_n > 1 ? g_stats.spark_n - 1 : 1);
        const int y = yv(ms);
        const uint32_t c = ms > 60 ? kErr : ms > 33 ? kWarn : kPhos;
        if (lastx < 0) fill_rect(px, W, H, x, y, 1, 1, c);
        else draw_line(px, W, H, lastx, lasty, x, y, c);
        lastx = x;
        lasty = y;
    }
    char b[24];
    snprintf(b, sizeof b, "%u MS", vmax);
    draw_text(px, W, H, x0 + gw - text_width(1, b) - 3, y0 + 2, 1, kPhosDim, b);
}

// the stats panel: each enabled field is one row (height follows the selected fields), redrawn at most four times a
// second (each redraw is an upload). Master stats switch and child fields live in Telemetry > Stats overlay.
void draw_stats()
{
    const bool fps_on = setting_on("stats_fps");
    const bool frame_on = setting_on("stats_frame");
    const bool gpu_on = setting_on("stats_gpu");
    const bool mem_on = setting_on("stats_mem");
    const bool clocks_on = setting_on("stats_clocks");
    const bool shaders_on = setting_on("stats_shaders");
    const bool display_on = setting_on("stats_display");

    struct Row { char text[96]; uint32_t color; int h; bool graph; };
    Row rows[9];
    int n = 0;
    auto add = [&](const char* text, uint32_t color, bool graph = false) {
        if (n >= 9) return;
        snprintf(rows[n].text, sizeof rows[n].text, "%s", text);
        rows[n].color = color;
        rows[n].h = graph ? 44 : 22;
        rows[n].graph = graph;
        ++n;
    };
    char b[96];
    if (fps_on)
    {
        snprintf(b, sizeof b, "FPS %.0f  AVG %.0f  1%%LOW %.0f", g_stats.fps, g_stats.avg_fps, g_stats.low_1pct);
        add(b, kPhosHi);
    }
    if (frame_on)
    {
        snprintf(b, sizeof b, "FRAME %.1f MS  WORST %.0f MS", g_stats.frame_ms, g_stats.worst_ms);
        add(b, kPhos);
        if (g_stats.spark && g_stats.spark_n > 1) add("", kPhos, true);   // the stutter graph
    }
    if (gpu_on)
    {
        snprintf(b, sizeof b, "GPU %.1f MS  DRAWS %u", g_stats.gpu_ms, g_stats.draws);
        add(b, kPhos);
    }
    if (mem_on)
    {
        snprintf(b, sizeof b, "HEAP %llu/%llu MB  PROC %llu MB", (unsigned long long)g_stats.heap_free_mb,
                 (unsigned long long)g_stats.heap_total_mb, (unsigned long long)g_stats.proc_free_mb);
        add(b, kPhosDim);
    }
    if (clocks_on)
    {
        snprintf(b, sizeof b, "CPU %u  GPU %u  EMC %u MHZ", g_stats.cpu_mhz, g_stats.gpu_mhz, g_stats.emc_mhz);
        add(b, kPhosDim);
    }
    if (shaders_on)
    {
        if (g_stats.compiling)
            snprintf(b, sizeof b, "COMPILING SHADER %u...", g_stats.shaders_compiled + 1);
        else if (g_stats.first_run)
            snprintf(b, sizeof b, "FIRST RUN: %u BUILT, CACHED NEXT", g_stats.shaders_compiled);
        else
            snprintf(b, sizeof b, "PIPES %u (%u NEW)  CACHE %u KB", g_stats.shaders_total, g_stats.shaders_compiled,
                     g_stats.cache_kb);
        add(b, g_stats.compiling ? kWarn : kPhosDim);
    }
    if (display_on)
    {
        if (g_stats.preset && g_stats.preset[0])
            snprintf(b, sizeof b, "DISPLAY %ux%u  %s", g_stats.width, g_stats.height, g_stats.preset);
        else
            snprintf(b, sizeof b, "DISPLAY %ux%u", g_stats.width, g_stats.height);
        add(b, kPhosDim);
    }
    const int W = (int)kStatsW;
    int H = 12;
    for (int i = 0; i < n; ++i) H += rows[i].h;
    g_stats_cur_h = (uint32_t)H;
    uint32_t* px = g_stats_px.data();
    std::fill(g_stats_px.begin(), g_stats_px.end(), rgb(1, 6, 4));
    fill_rrect(px, W, H, 0, 0, W, H, 12, rgb(8, 22, 14));
    stroke_rrect(px, W, H, 1, 1, W - 2, H - 2, 11, 1, kBezelHi);
    fill_rrect(px, W, H, 4, 4, W - 8, H - 8, 8, kBg);
    int y = 8;
    for (int i = 0; i < n; ++i)
    {
        if (rows[i].graph) draw_spark(px, W, H, y);
        else draw_text(px, W, H, 12, y, 2, rows[i].color, rows[i].text);
        y += rows[i].h;
    }
    draw_scanlines(px, W, H, 3);
    stroke_rrect(px, W, H, 4, 4, W - 8, H - 8, 8, 2, kGlassEdge);
    ++g_version;
}

std::string stats_signature()
{
    int flags = 0;
    for (int i = 0; i < (int)(sizeof kStatChildren / sizeof kStatChildren[0]); ++i)
        if (setting_on(kStatChildren[i].key)) flags |= 1 << i;
    char b[256];
    snprintf(b, sizeof b, "%d %.2f %.2f %.2f %.2f %.2f %.2f %u %u %u %u %u %u %llu %llu %llu %s %u %u %u %u %u %u %d %d", flags,
             g_stats.fps, g_stats.frame_ms, g_stats.gpu_ms, g_stats.worst_ms, g_stats.avg_fps, g_stats.low_1pct,
             g_stats.spark_n, g_stats.spark_max_ms, g_stats.spark && g_stats.spark_n ? g_stats.spark[g_stats.spark_n - 1] : 0u,
             g_stats.draws, g_stats.width,
             g_stats.height, (unsigned long long)g_stats.heap_free_mb, (unsigned long long)g_stats.heap_total_mb,
             (unsigned long long)g_stats.proc_free_mb, g_stats.preset ? g_stats.preset : "", g_stats.cpu_mhz,
             g_stats.gpu_mhz, g_stats.emc_mhz, g_stats.shaders_total, g_stats.shaders_compiled, g_stats.cache_kb,
             g_stats.compiling ? 1 : 0, g_stats.first_run ? 1 : 0);
    return b;
}

} // namespace

void megaton_bind(const MegatonHost& host)
{
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    g_host = host;
    g_update = MegatonUpdateInfo{};
    g_stats_on = host.get && host.get("stats") && !strcmp(host.get("stats"), "1");
    g_stats_last.clear();
    g_dirty = true;
}

bool megaton_open()
{
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    return g_open;
}

#ifdef MEGATON_DEV_LAUNCHER_ONLY
void megaton_launcher_only(bool on)
{
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    g_launcher_only = on;
    if (on)
    {
        g_open = true;
        g_tab = kTabGame;
        g_row[kTabGame] = 0;
        g_row[kTabGraphics] = 0;
        g_row[kTabTelemetry] = 0;
        g_quit_armed = false;
        g_status = "dev launcher only: no game files loaded";
        refresh_update();
        g_dirty = true;
    }
}
#endif

void megaton_status(const char* text)
{
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (text) status(text);
}

void megaton_tick(const MegatonStats& stats)
{
    std::lock_guard<std::recursive_mutex> lk(g_mx);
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
    refresh_update();
}

void megaton_input(const MegatonPad& pad)
{
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    static MegatonPad prev{};
    // The menu opens on a 2 s hold of Minus (it used to be L + R + D-pad up). Closing is the menu's own
    // (B or RESUME GAME), so a hold never toggles it shut.
    static std::chrono::steady_clock::time_point held{};
    bool open_now = false;
    if (!g_open && pad.minus)
    {
        const auto now = std::chrono::steady_clock::now();
        if (held.time_since_epoch().count() == 0) held = now;
        else if (std::chrono::duration<double>(now - held).count() >= 2.0) { open_now = true; held = {}; }
    }
    else held = {};
    if (open_now)
    {
        g_open = true;
        g_quit_armed = false;
        g_dirty = true;
        if (g_open)
        {
            g_status.clear();
            refresh_update();
            // The boot check may have run before the console joined Wi-Fi: retry quietly when the menu opens.
            if ((g_update.state == MEGATON_UPDATE_ERROR || g_update.state == MEGATON_UPDATE_IDLE) &&
                g_host.update_action)
                g_host.update_action();
            if (g_update.state == MEGATON_UPDATE_AVAILABLE)
            {
                g_tab = kTabGame;
                g_row[kTabGame] = 1;            // Update NSP
            }
        }
        prev = pad;
        return;
    }
    if (!g_open)
    {
        prev = pad;
        return;
    }
    if (g_remap != kCount)
    {
        // Waiting for the new button: A/B/X/Y assigns it, PLUS cancels; the menu does not navigate meanwhile.
        const char* target = (pad.a && !prev.a) ? "a" : (pad.b && !prev.b) ? "b" : (pad.x && !prev.x) ? "x"
                           : (pad.y && !prev.y) ? "y" : nullptr;
        if (target)
        {
            const char* key = face_key(g_remap);
            const std::string old = setting(key);
            const char* other = nullptr;      // whoever sends the target now takes the old value (a swap)
            for (Item it : {kBtnA, kBtnB, kBtnX, kBtnY})
                if (it != g_remap && setting(face_key(it)) == target) other = face_key(it);
            set_setting(key, target);
            if (other) set_setting(other, old.c_str());
            status(std::string(kLabels[g_remap]) + " now sends " + upper(target) +
                   (other ? std::string(" (") + upper(other) + " takes " + upper(old) + ")" : ""));
            g_remap = kCount;
        }
        else if (pad.plus && !prev.plus)
        {
            g_remap = kCount;
            status("button mapping cancelled");
        }
        prev = pad;
        return;
    }
    if (pad.l && !prev.l)
    {
        g_tab = (g_tab + kTabCount - 1) % kTabCount;
        g_quit_armed = false;
        g_dirty = true;
    }
    if (pad.r && !prev.r)
    {
        g_tab = (g_tab + 1) % kTabCount;
        g_quit_armed = false;
        g_dirty = true;
    }
    const Item* items = nullptr;
    int n = 0;
    visible_items(&items, &n);
    if (n > 0)
    {
        int& row = g_row[g_tab];
        if (row >= n) row = n - 1;
        if (pad.up && !prev.up)
        {
            row = (row + n - 1) % n;
            g_quit_armed = false;
            g_dirty = true;
        }
        if (pad.down && !prev.down)
        {
            row = (row + 1) % n;
            g_quit_armed = false;
            g_dirty = true;
        }
    }
    if (pad.left && !prev.left)
    {
        change_item(-1);
        g_quit_armed = false;
    }
    if (pad.right && !prev.right)
    {
        change_item(1);
        g_quit_armed = false;
    }
    if (pad.a && !prev.a) do_action();
    if ((pad.b && !prev.b) || (pad.plus && !prev.plus))
    {
        g_open = false;
        g_quit_armed = false;
        g_dirty = true;
    }
    prev = pad;
}

const uint8_t* megaton_frame(uint32_t* w, uint32_t* h, uint64_t* version, bool* fullscreen)
{
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (g_open)
    {
        refresh_update();
        if (g_dirty || g_status != g_status_shown)
        {
            g_status_shown = g_status;
            draw_menu();
        }
        *w = kW;
        *h = kH;
        *version = g_version;
        *fullscreen = true;
        return (const uint8_t*)g_px.data();
    }
    if (!g_stats_on || !stats_field_on()) return nullptr;
    // the panel is uploads: refresh it four times a second, not every frame
    const std::string now = stats_signature();
    static std::chrono::steady_clock::time_point last{};
    const auto t = std::chrono::steady_clock::now();
    const double dt = std::chrono::duration<double>(t - last).count();
    if (now != g_stats_last || dt > 0.25)
    {
        g_stats_last = now;
        last = t;
        draw_stats();
    }
    *w = kStatsW;
    *h = g_stats_cur_h;
    *version = g_version;
    *fullscreen = false;
    return (const uint8_t*)g_stats_px.data();
}

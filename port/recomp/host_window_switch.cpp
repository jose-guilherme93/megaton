// Switch 1 window layer for host_posix.cpp (the console counterpart of host_window_sdl.cpp): the Vulkan surface on the
// default display window (VK_NN_vi_surface, Mesa NVK over libnx nv services), the controllers as XInput pad 0
// (pal_user.cpp pal_gamepad_set), and the DirectSound mix (pal_dsound.cpp's ring) played through audout.
//
// Buttons go by label (Nintendo style): Switch A is XInput A (accept), B is B (back), X is X, Y is Y, so the game's
// prompts name the button to press by its letter. + is Start, - is Back, ZL/ZR are the triggers.
//
// Options: megaton.ini next to the NRO (written with the defaults on first start), read at start-up.
// The in-game menu (L + R + D-pad up) changes the options, saves the telemetry bundle and takes screenshots.
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <switch.h>
#include <switch/arm/cache.h>
#include <switch/nvidia/address_space.h>
#include <switch/nvidia/gpu_channel.h>
#include <switch/nvidia/map.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <curl/curl.h>

#define VK_USE_PLATFORM_VI_NN 1
#include "pal.h"
#include "pal_d3d9.h"
#include "pal_fs.h"
#include "pal_sound.h"
#include "renderer_vk.h"
#include "megaton_ui.h"
#include "megaton_updater.h"
#include "megaton_perf.h"
#include "megaton_clocks.h"

uint32_t fnv_host_core_busy[3];                      // busy % of cores 0..2, refreshed once a second

void host_flush_log();                              // host_posix.cpp
void profiler_start(bool on);                       // host_posix.cpp
void host_thread_place(int role);                   // host_posix.cpp
bool host_window_request_exit(int code);            // this file, below
void host_window_dev_launcher_mode();               // this file, below

namespace {
PadState g_pad;

VkSurfaceKHR make_surface(VkInstance inst, void*)
{
    VkViSurfaceCreateInfoNN ci{VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN};
    ci.window = nwindowGetDefault();
    VkSurfaceKHR s = VK_NULL_HANDLE;
    auto create = (PFN_vkCreateViSurfaceNN)vkGetInstanceProcAddr(inst, "vkCreateViSurfaceNN");
    if (!create || create(inst, &ci, nullptr, &s) != VK_SUCCESS) return VK_NULL_HANDLE;
    return s;
}

void renderer_thread(void*) { host_thread_place(2); rvk_run(); }   // its own core (host_posix.cpp)

// ---- audio: the mixer's ring (48 kHz stereo float) converted to s16 and queued to audout --------------------------
const uint32_t kAudioFrames = 1024;                 // per buffer (~21 ms); three in flight
const int kAudioBuffers = 3;
AudioOutBuffer g_abuf[kAudioBuffers];

void fill(int16_t* dst)
{
    PalAudioRing* r = pal_sound_ring();
    uint32_t rd = __atomic_load_n(&r->read, __ATOMIC_ACQUIRE), w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
    uint32_t have = w - rd < kAudioFrames ? w - rd : kAudioFrames;
    const float* ring = (const float*)gptr(r->data);
    auto s16 = [](float v) { v = v < -1.f ? -1.f : v > 1.f ? 1.f : v; return (int16_t)(v * 32767.f); };
    for (uint32_t i = 0; i < have; ++i)
    {
        uint32_t at = (rd + i) % r->frames;
        dst[2 * i] = s16(ring[2 * at]);
        dst[2 * i + 1] = s16(ring[2 * at + 1]);
    }
    memset(dst + 2 * have, 0, (kAudioFrames - have) * 4);     // underrun: silence
    __atomic_store_n(&r->read, rd + have, __ATOMIC_RELEASE);
}

void audio_thread(void*)
{
    for (;;)
    {
        AudioOutBuffer* done = nullptr;
        u32 count = 0;
        if (R_FAILED(audoutWaitPlayFinish(&done, &count, UINT64_MAX)) || !done) continue;
        fill((int16_t*)done->buffer);
        audoutAppendAudioOutBuffer(done);
    }
}

void open_audio()
{
    fnv_host_log("[switch] opening audio\n");
    Result r = audoutInitialize();
    fnv_host_log(R_SUCCEEDED(r) ? "[switch] audout service open\n" : "[switch] audout service failed\n");
    if (R_SUCCEEDED(r)) r = audoutStartAudioOut();
    if (R_FAILED(r))
    {
        char m[96];
        snprintf(m, sizeof m, "[switch] no audio (audout %#x)\n", r);
        fnv_host_log(m);
        return;
    }
    pal_sound_enable(16384, 4096);
    const size_t bytes = (kAudioFrames * 4 + 0xfff) & ~(size_t)0xfff;
    for (AudioOutBuffer& b : g_abuf)
    {
        b.next = nullptr;
        b.buffer = memalign(0x1000, bytes);
        b.buffer_size = bytes;
        b.data_size = kAudioFrames * 4;
        b.data_offset = 0;
        memset(b.buffer, 0, bytes);
        audoutAppendAudioOutBuffer(&b);
    }
    fnv_host_spawn_stack(audio_thread, nullptr, 1u << 20);
    char m[96];
    snprintf(m, sizeof m, "[switch] audio %u Hz, %u channels\n", audoutGetSampleRate(), audoutGetChannelCount());
    fnv_host_log(m);
}

// ---- controller ------------------------------------------------------------------------------------------------------
bool g_snap_ab_pending = false;              // armed by the menu's A/B tool, taken when it closes (the game runs again)

// Per-core utilization: the kernel counts idle ticks per core, and only a thread running on that core can read
// them, so this thread moves itself to each core once a second and takes the delta against the system tick.
void core_sampler(void*)
{
    uint64_t idle_prev[3] = {};
    bool have[3] = {};
    uint64_t t_prev = armGetSystemTick();
    for (;;)
    {
        svcSleepThread(1000000000ll);
        const uint64_t now = armGetSystemTick();
        for (int c = 0; c < 3; ++c)
        {
            if (R_FAILED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, c, 1u << c))) continue;
            uint64_t idle = 0;
            if (R_FAILED(svcGetInfo(&idle, InfoType_IdleTickCount, CUR_PROCESS_HANDLE, 0))) continue;
            if (have[c] && now > t_prev)
            {
                // The idle counter runs in CPU cycles; armGetSystemTick is the 19.2 MHz counter.
                const uint64_t dt_ns = (now - t_prev) * 1000000000ull / armGetSystemTickFreq();
                const uint64_t idle_ns = (idle - idle_prev[c]) * 1000ull / (fnv_host_cpu_mhz ? fnv_host_cpu_mhz : 1020);
                fnv_host_core_busy[c] = (uint32_t)(idle_ns >= dt_ns ? 0 : 100 - idle_ns * 100 / dt_ns);
            }
            idle_prev[c] = idle;
            have[c] = true;
        }
        t_prev = now;
    }
}
// CONTROLS tab: what each face button sends (a/b/x/y), and gyro aim. apply_controls() (below) fills them.
char g_face[4] = {'a', 'b', 'x', 'y'};
bool g_gyro_on = false;
bool g_gyro_fire = true;                      // also while shooting (ZR), not only aiming (ZL)
int g_gyro_sens = 5;
float g_gyro_fx = 0, g_gyro_fy = 0;           // smoothed angular velocity, for the aim
HidSixAxisSensorHandle g_six[4];
bool g_six_started = false;

// ---- the software keyboard for the game's text edit dialog -----------------------------------------------------------
// Fallout 3 edits text with a keyboard: the player's name at the start of the game, and every rename through the same
// dialog. The dialog is TextEditMenu, whose pointer the game keeps at 0x01077404 while it is up. When it appears, the
// console's own keyboard is shown; its text goes to pal_start.cpp, which types it into the dialog's text field as key
// events (the game's own editing: length limit, validation, display).
uint32_t g_kbd_menu = 0;                     // the text dialog the keyboard was shown for
bool g_kbd_shown = false;                    // ... and whether it was shown for it
bool g_kbd_minus = false;                    // Minus edge: ask for the keyboard again

void open_software_keyboard(bool pad_connected)
{
    fnv_host_log("[kbd] opening the software keyboard\n");
    // The game keeps polling while the applet is up: leave the pad neutral, so no button stays held.
    pal_gamepad_set(pad_connected, 0, 0, 0, 0, 0, 0, 0);
    SwkbdConfig kbd;
    Result rc = swkbdCreate(&kbd, 0);
    if (R_FAILED(rc))
    {
        char m[80];
        snprintf(m, sizeof m, "[kbd] swkbdCreate failed: %#x\n", rc);
        fnv_host_log(m);
        return;
    }
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, "Enter the text");
    swkbdConfigSetGuideText(&kbd, "It is typed into the game's text field");
    swkbdConfigSetStringLenMax(&kbd, 64);
    char out[512] = {};
    rc = swkbdShow(&kbd, out, sizeof out);
    swkbdClose(&kbd);
    if (R_FAILED(rc))
    {
        char m[80];
        snprintf(m, sizeof m, "[kbd] swkbdShow failed: %#x\n", rc);
        fnv_host_log(m);
        return;
    }
    if (!out[0])
    {
        fnv_host_log("[kbd] cancelled\n");
        return;
    }
    pal_text_input(out);
}

void refresh_clock_display();                // the clock section: the stats must show the real rates

void poll_pad()
{
    refresh_clock_display();
    padUpdate(&g_pad);
    const bool connected = padIsConnected(&g_pad);
    const u64 k = connected ? padGetButtons(&g_pad) : 0;
    // the in-game menu (L + R + D-pad up) sees the pad first; while it is open the game gets neutral input
    MegatonPad mp{};
    if (connected)
        mp = MegatonPad{(k & HidNpadButton_Up) != 0,    (k & HidNpadButton_Down) != 0, (k & HidNpadButton_Left) != 0,
                        (k & HidNpadButton_Right) != 0, (k & HidNpadButton_A) != 0,    (k & HidNpadButton_B) != 0,
                        (k & HidNpadButton_X) != 0,     (k & HidNpadButton_Y) != 0,    (k & HidNpadButton_Plus) != 0,
                        (k & HidNpadButton_L) != 0,     (k & HidNpadButton_R) != 0};
    // The launcher freezes the game while it is open, with the game's own pause: a short START (Plus) press when it
    // opens and again when it closes. And B closes the launcher but is also the Pip-Boy button, so the closing press
    // must not reach the game: input stays neutral until the buttons are released (or 300 ms pass).
    static int pause_taps = 0, closed_hold = 0;
    const bool was_open = megaton_open();
    megaton_input(mp);
    const bool is_open = megaton_open();
    if (is_open != was_open)
    {
        pause_taps = 20;                               // ~100 ms, one game frame surely sees it
        if (!is_open)
        {
            closed_hold = 60;
            if (g_snap_ab_pending)
            {
                g_snap_ab_pending = false;
                rvk_snap_pair(rvk_present_count(), 30);   // two pictures of the same viewpoint, 1 s apart
            }
        }
    }
    if (!k) closed_hold = 0;
    if (pause_taps > 0)
    {
        --pause_taps;
        pal_gamepad_set(connected, 0x0010, 0, 0, 0, 0, 0, 0);   // XInput START
        return;
    }
    if (is_open || closed_hold > 0)
    {
        if (closed_hold > 0) --closed_hold;
        pal_gamepad_set(connected, 0, 0, 0, 0, 0, 0, 0);
        return;
    }
    uint16_t b = 0;
    if (k & HidNpadButton_Up) b |= 0x0001;
    if (k & HidNpadButton_Down) b |= 0x0002;
    if (k & HidNpadButton_Left) b |= 0x0004;
    if (k & HidNpadButton_Right) b |= 0x0008;
    if (k & HidNpadButton_Plus) b |= 0x0010;
    if (k & HidNpadButton_Minus) b |= 0x0020;
    if (k & HidNpadButton_StickL) b |= 0x0040;
    if (k & HidNpadButton_StickR) b |= 0x0080;
    if (k & HidNpadButton_L) b |= 0x0100;
    if (k & HidNpadButton_R) b |= 0x0200;
    // Face buttons through the user's map (CONTROLS tab): each Switch button sends the chosen XInput one.
    auto face = [](char v) -> uint16_t { return v == 'a' ? 0x1000 : v == 'b' ? 0x2000 : v == 'x' ? 0x4000 : 0x8000; };
    if (k & HidNpadButton_A) b |= face(g_face[0]);
    if (k & HidNpadButton_B) b |= face(g_face[1]);
    if (k & HidNpadButton_X) b |= face(g_face[2]);
    if (k & HidNpadButton_Y) b |= face(g_face[3]);
    // The game's text edit dialog (TextEditMenu): there Minus is the keyboard key, not XInput Back. The read needs
    // the game's image mapped; before the game starts (the launcher-only dev build) stage is 0 and nothing is read.
    const uint32_t menu = g_pal_boot.stage ? M32(0x01077404u) : 0;
    if (menu) b &= ~(uint16_t)0x0020;
    HidAnalogStickState l = padGetStickPos(&g_pad, 0), r = padGetStickPos(&g_pad, 1);
    auto c = [](s32 v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); };   // both: y points up
    // Gyro aim: only while aiming (ZL, the left trigger), where the game is in iron sights. The angular velocity
    // adds to the right stick (the camera): dead zone against drift, the CONTROLS sensitivity (1-10) as the scale.
    int16_t gyro_x = 0, gyro_y = 0;
    const bool gyro_held = (k & HidNpadButton_ZL) || (g_gyro_fire && (k & HidNpadButton_ZR));
    if (g_gyro_on && g_six_started && gyro_held)
    {
        HidSixAxisSensorState six{};
        const u64 style = padGetStyleSet(&g_pad);
        if (style & HidNpadStyleTag_NpadHandheld) hidGetSixAxisSensorStates(g_six[0], &six, 1);
        else if (style & HidNpadStyleTag_NpadFullKey) hidGetSixAxisSensorStates(g_six[1], &six, 1);
        else if (style & HidNpadStyleTag_NpadJoyDual)
        {
            const u64 attrib = padGetAttributes(&g_pad);
            if (attrib & HidNpadAttribute_IsLeftConnected) hidGetSixAxisSensorStates(g_six[2], &six, 1);
            else if (attrib & HidNpadAttribute_IsRightConnected) hidGetSixAxisSensorStates(g_six[3], &six, 1);
        }
        if (six.attributes & HidSixAxisSensorAttribute_IsConnected)
        {
            float yaw = six.angular_velocity.y, pitch = six.angular_velocity.x;
            const float dz = 0.002f;                // rad/s: only sensor rest noise is cut
            if (yaw > -dz && yaw < dz) yaw = 0;
            if (pitch > -dz && pitch < dz) pitch = 0;
            // a short exponential filter, the feel of a console shooter's motion aim (BotW-like)
            g_gyro_fx += (yaw - g_gyro_fx) * 0.18f;
            g_gyro_fy += (pitch - g_gyro_fy) * 0.18f;
            // Square-root response: a slow rotation must clear the game's own stick dead zone, which a linear
            // mapping barely does. Small speeds are boosted, fast ones saturate.
            auto axis = [](float v) {
                const float m = fabsf(v) * g_gyro_sens;
                const float out = sqrtf(m > 1.0f ? 1.0f : m) * 32767.0f;
                return copysignf(out, v);
            };
            const float gx = -axis(g_gyro_fx), gy = axis(g_gyro_fy);
            gyro_x = (int16_t)(gx > 32767 ? 32767 : gx < -32768 ? -32768 : gx);
            gyro_y = (int16_t)(gy > 32767 ? 32767 : gy < -32768 ? -32768 : gy);
        }
    }
    else
        g_gyro_fx = g_gyro_fy = 0;                  // no carry-over into the next aim
    auto add = [](int16_t base, int16_t extra) {
        const int v = base + extra;
        return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    };
    pal_gamepad_set(true, b, (k & HidNpadButton_ZL) ? 255 : 0, (k & HidNpadButton_ZR) ? 255 : 0, c(l.x), c(l.y),
                    add(c(r.x), gyro_x), add(c(r.y), gyro_y));

    // Bring up the console's keyboard for the dialog, once per dialog. Minus opens it again (after a cancel).
    // Nothing is done while a delivery is still being typed.
    if (menu != g_kbd_menu) { g_kbd_menu = menu; g_kbd_shown = false; }
    const bool minus = (k & HidNpadButton_Minus) != 0;
    if (menu && !pal_text_busy() && (!g_kbd_shown || (minus && !g_kbd_minus)))
    {
        g_kbd_shown = true;
        g_kbd_minus = true;                     // one keyboard per press: a held Minus must be released first
        open_software_keyboard(connected);
    }
    else
        g_kbd_minus = minus;
}
// ---- the in-game menu's data: options in megaton.ini, the telemetry bundle, screenshots -------------------------------
std::string g_game_dir;                             // the folder with Fallout3.exe (sdmc:/switch/megaton)
std::string g_ini_path;
std::map<std::string, std::string> g_settings;

// CONTROLS tab: the face-button map and the gyro settings, cached for the 200 Hz pad poll.
void apply_controls()
{
    auto face = [](const char* key, char dflt) {
        const auto it = g_settings.find(key);
        const char v = it != g_settings.end() && !it->second.empty() ? it->second[0] : dflt;
        return v == 'a' || v == 'b' || v == 'x' || v == 'y' ? v : dflt;
    };
    g_face[0] = face("btn_a", 'a');
    g_face[1] = face("btn_b", 'b');
    g_face[2] = face("btn_x", 'x');
    g_face[3] = face("btn_y", 'y');
    const auto gy = g_settings.find("gyro_aim");
    g_gyro_on = gy != g_settings.end() && gy->second == "1";
    const auto gf = g_settings.find("gyro_fire");
    g_gyro_fire = gf == g_settings.end() || gf->second != "0";
    const auto gs = g_settings.find("gyro_sensitivity");
    g_gyro_sens = gs != g_settings.end() ? atoi(gs->second.c_str()) : 5;
    if (g_gyro_sens < 1 || g_gyro_sens > 10) g_gyro_sens = 5;
}

const char* settings_get(const char* key)
{
    const auto it = g_settings.find(key);
    return it == g_settings.end() ? "" : it->second.c_str();
}
void settings_set(const char* key, const char* value)
{
    g_settings[key] = value;
    std::string text;
    if (FILE* f = fopen(g_ini_path.c_str(), "r"))
    {
        char b[4096];
        size_t n;
        while ((n = fread(b, 1, sizeof b, f)) > 0) text.append(b, n);
        fclose(f);
    }
    // rewrite the option in place, so the comments and the order stay as the user (or the defaults) left them
    const std::string kv = std::string(key) + "=" + value, key_prefix = std::string(key) + "=";
    std::string out;
    bool done = false;
    size_t pos = 0;
    while (true)
    {
        const size_t e = text.find('\n', pos);
        const size_t end = e == std::string::npos ? text.size() : e;
        std::string line = text.substr(pos, end - pos);
        if (line.compare(0, key_prefix.size(), key_prefix) == 0) { line = kv; done = true; }
        out += line;
        out += '\n';
        if (e == std::string::npos) break;
        pos = e + 1;
    }
    if (!done) out += kv + "\n";
    if (FILE* f = fopen(g_ini_path.c_str(), "w"))
    {
        fwrite(out.data(), 1, out.size(), f);
        fclose(f);
    }
    // The little fps counter belongs to the stats overlay: with the overlay off it must not linger in the corner.
    if (!strcmp(key, "show_fps") || !strcmp(key, "stats"))
    {
        auto on = [](const char* k) {
            const auto it = g_settings.find(k);
            return it != g_settings.end() && atoi(it->second.c_str()) != 0;
        };
        rvk_show_fps(on("show_fps") && on("stats"));
    }
    if (!strcmp(key, "fps_limit")) rvk_set_fps_limit(atoi(value));
    if (!strcmp(key, "aa")) rvk_set_aa(!strcmp(value, "off") ? 0 : !strcmp(value, "fxaa+") ? 2 : 1);
    if (!strcmp(key, "btn_a") || !strcmp(key, "btn_b") || !strcmp(key, "btn_x") || !strcmp(key, "btn_y") ||
        !strcmp(key, "gyro_aim") || !strcmp(key, "gyro_sensitivity"))
        apply_controls();
}

std::string stamp()
{
    time_t t = time(nullptr);
    struct tm tmv {};
    localtime_r(&t, &tmv);
    char b[32];
    snprintf(b, sizeof b, "%04d%02d%02d-%02d%02d%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour,
             tmv.tm_min, tmv.tm_sec);
    return b;
}
void copy_file(const std::string& from, const std::string& to)
{
    FILE* in = fopen(from.c_str(), "rb");
    if (!in) return;
    FILE* out = fopen(to.c_str(), "wb");
    if (!out) { fclose(in); return; }
    char b[65536];
    size_t n;
    while ((n = fread(b, 1, sizeof b, in)) > 0) fwrite(b, 1, n, out);
    fclose(in);
    fclose(out);
}
// "Save telemetry": one folder with the log so far, the settings and a report the user can send. Everything is written
// on the SD card; nothing leaves the console by itself. It runs on a thread of its own: on the main thread the copy
// stopped the game (the card is slow and the log can be several MB while a cell streams).
void write_telemetry_bundle(bool copy_log)
{
    // No host_flush_log() here: the game flushes the log itself (crash_log=on does it every frame), and taking the log
    // mutex from this thread while the game writes is one way to stall it. The copy below is the slow part; each step
    // is logged so a stall names itself.
    fnv_host_log("[telemetry] start\n");
    const std::string base = g_game_dir + "/telemetry";
    mkdir(base.c_str(), 0777);
    const std::string dir = base + "/" + stamp();
    mkdir(dir.c_str(), 0777);
    fnv_host_log("[telemetry] folders ready\n");
    if (copy_log)
    {
        copy_file(fnv_host_log_path(), dir + "/megaton.log");
        fnv_host_log("[telemetry] log copied\n");
        // the structured performance records and the per-function profile, when this run produced them
        copy_file(perf_log_path(), dir + "/perf.jsonl");
        copy_file(g_game_dir + "/fnv_prof.txt", dir + "/fnv_prof.txt");
    }
    // the summary is small and is refreshed before a menu save, so the light report carries it too
    copy_file(perf_log_summary_path(), dir + "/summary.json");
    copy_file(g_ini_path, dir + "/settings.ini");
    copy_file(g_game_dir + "/megaton_hang.log", dir + "/hang.log");
    FILE* f = fopen((dir + "/report.txt").c_str(), "w");
    if (f)
    {
        u64 total = 0, used = 0;
        svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        SetSysFirmwareVersion fw{};
        if (R_SUCCEEDED(setsysInitialize()))
        {
            setsysGetFirmwareVersion(&fw);
            setsysExit();
        }
        fprintf(f, "Megaton telemetry report\nbuilt %s %s\n", __DATE__, __TIME__);
        fprintf(f, "firmware %s (%.*s)\n", fw.display_version, (int)sizeof fw.display_title, fw.display_title);
        fprintf(f, "applet type %d, handheld %d\n", (int)appletGetAppletType(), (int)appletGetOperationMode());
        fprintf(f, "process memory %llu MB used of %llu MB\n", (unsigned long long)(used >> 20),
                (unsigned long long)(total >> 20));
        fprintf(f, "folder %s\n\nsettings:\n", g_game_dir.c_str());
        for (const auto& kv : g_settings) fprintf(f, "  %s=%s\n", kv.first.c_str(), kv.second.c_str());
        fclose(f);
    }
    megaton_status(("telemetry saved: " + dir).c_str());
    fnv_host_log("[telemetry] done\n");
}
// The menu action only writes the small report: copying the open log from here froze the game on some cards. The log
// itself is always on the card (megaton.log), and the full bundle (with the log) is written automatically at exit.
void save_telemetry()
{
    perf_log_summary(false);                       // the run so far; written again, final, at exit
    write_telemetry_bundle(false);
    megaton_status(("report saved; the log is " + std::string(fnv_host_log_path())).c_str());
}

// "Mark scene" in the launcher: a point in perf.jsonl. A mark starts a benchmark segment that runs to the next mark
// (the last one to the end of the session); perf_report.py and perf_compare.py segment by them.
int g_mark_no = 0;
void mark_scene()
{
    char label[32];
    snprintf(label, sizeof label, "scene-%d", ++g_mark_no);
    perf_log_mark(label);
    megaton_status((std::string(perf_log_on() ? "scene marked: " : "scene mark needs perf_log=1: ") + label).c_str());
}

// Debug A/B in the launcher: two snapshots 1 s apart (30 frames) from the same viewpoint, written to screenshots/ as
// frame_NNNN.png. Same camera means a pixel diff of the two pictures isolates what animates (the water mist, say).
void snap_ab()
{
    const std::string sd = g_game_dir + "/screenshots";
    mkdir(sd.c_str(), 0777);
    setenv("FNV_SNAP_DIR", sd.c_str(), 1);
    // While the launcher is open the game is paused, and the pause camera orbits: the two pictures would be of
    // different viewpoints. So the pair is taken after the launcher closes, 1 s apart, while the player stands still.
    g_snap_ab_pending = true;
    megaton_status("A/B armed: close the menu and stand still, the two snapshots follow 1 s apart");
}

int g_shot_no = 0;
void take_screenshot()
{
    const std::string dir = g_game_dir + "/screenshots";
    mkdir(dir.c_str(), 0777);
    char path[512];
    snprintf(path, sizeof path, "%s/shot_%04d.png", dir.c_str(), ++g_shot_no);
    rvk_screenshot(path);                           // written by the renderer at the next present
    megaton_status((std::string("screenshot: ") + path).c_str());
}
void quit_to_home()
{
    megaton_status("closing: finishing the file writes");
    host_window_request_exit(0);
}

// megaton.ini beside the NRO: "key=value" lines, # comments. Missing: written with the defaults.
void load_settings()
{
    std::string dir = fnv_host_exe_path();
    dir = dir.substr(0, dir.find_last_of('/'));
    g_game_dir = dir;
    g_ini_path = dir + "/megaton.ini";
    const std::string path = g_ini_path;
    bool show_fps = false, profile = false, threads = true;
    std::string graphics = "low";
    int frames_ahead = 2;
    std::string barriers = "all";                   // GPU pipeline barriers: all (safe) | fine (scoped)
    std::string layouts = "general";                // image layouts: general (safe) | optimal (compressed)
    std::string crash = "on";                        // crash logging: flush the log every frame so a crash keeps its tail
    bool mem_guard = false;                          // the allocator's use-after-free detector (debug only, costs CPU)
    int fps_limit = 30;                              // present rate cap (default 30: the port is tuned for a flat 30 fps)
    std::string aa = "fxaa";                         // antialiasing of the picture: off | fxaa | fxaa+
    bool skip_intro = true;                          // start at the main menu instead of playing the intro movie
    bool pipboy_zoom = false;                        // zoom the Pip-Boy camera so it fills the screen
    std::string snap_frames;                         // debugging: frames whose picture is written to screenshots/
    bool mem_trace = false;                          // debugging: sampled allocation sites in the periodic stats
    int perf_log = 1;                                // structured perf.jsonl: 0 off, 1 every 5 s, 2 every 1 s
    // the PERF tab's reductions: each one is an extra INI override on top of the graphics preset, applied at the next start
    bool perf_shadows = false, perf_grass = false, perf_decals = false, perf_water = false;
    int perf_lod = 2;                               // 0 full, 1 short, 2 minimal view distance (the default)
    bool perf_actors = false;
    g_settings = {{"show_fps", "0"},  {"profile", "0"},    {"graphics", "low"},
                  {"threads", "1"},   {"frames_ahead", "2"}, {"barriers", "all"},
                  {"layouts", "general"}, {"crash_log", "on"}, {"stats", "0"}, {"mem_guard", "0"}, {"fps_limit", "30"},
                  {"aa", "fxaa"}, {"intro", "1"}, {"perf_log", "1"}, {"pipboy_zoom", "0"},
                  {"perf_shadows", "0"}, {"perf_grass", "0"}, {"perf_decals", "0"}, {"perf_water", "0"},
                  {"perf_lod", "2"}, {"perf_actors", "0"},
                  {"stats_fps", "1"}, {"stats_frame", "1"}, {"stats_gpu", "1"}, {"stats_mem", "1"},
                  {"stats_clocks", "1"}, {"stats_shaders", "1"}, {"stats_display", "1"},
                  {"snap_frames", ""}, {"mem_trace", "0"},
                  {"btn_a", "a"}, {"btn_b", "b"}, {"btn_x", "x"}, {"btn_y", "y"},
                  {"gyro_aim", "0"}, {"gyro_sensitivity", "5"}, {"gyro_fire", "1"},
                  {"log_upload", "0"}, {"log_upload_url", ""}, {"log_upload_token", ""}, {"vsync", "1"}};
    bool stats = false;                              // the stats panel (frame time, GPU, heaps) over the game
    std::set<std::string> seen;                     // the options the file has
    if (FILE* f = fopen(path.c_str(), "r"))
    {
        char line[256];
        while (fgets(line, sizeof line, f))
        {
            char key[64], val[64];
            if (line[0] == '#' || sscanf(line, " %63[^= ] = %63s", key, val) != 2) continue;
            const int v = atoi(val);
            g_settings[key] = val;
            if (!strcmp(key, "show_fps")) show_fps = v != 0;
            if (!strcmp(key, "profile")) profile = v != 0;
            if (!strcmp(key, "threads")) threads = v != 0;
            if (!strcmp(key, "graphics")) graphics = val;
            if (!strcmp(key, "frames_ahead")) frames_ahead = v < 1 ? 1 : v > 3 ? 3 : v;
            if (!strcmp(key, "barriers")) barriers = val;      // all | fine (scoped GPU barriers)
            if (!strcmp(key, "layouts")) layouts = val;        // general | optimal (image layouts)
            if (!strcmp(key, "crash_log")) crash = val;        // on | off (flush the log every frame)
            if (!strcmp(key, "stats")) stats = v != 0;          // the stats panel
            if (!strcmp(key, "mem_guard")) mem_guard = v != 0;  // the allocator's detector
            if (!strcmp(key, "fps_limit")) fps_limit = v;
            if (!strcmp(key, "aa")) aa = val;                  // off | fxaa | fxaa+ (FXAA with sharpening)
            if (!strcmp(key, "intro")) skip_intro = v != 0;     // 0 plays the intro movie, 1 goes straight to the menu
            if (!strcmp(key, "pipboy_zoom")) pipboy_zoom = v != 0;
            if (!strcmp(key, "snap_frames")) snap_frames = val; // e.g. 20,60,120,300: PNGs of those frames
            if (!strcmp(key, "mem_trace")) mem_trace = v != 0;
            if (!strcmp(key, "perf_log")) perf_log = v < 0 ? 0 : v > 2 ? 2 : v;
            if (!strcmp(key, "perf_shadows")) perf_shadows = v != 0;
            if (!strcmp(key, "perf_grass")) perf_grass = v != 0;
            if (!strcmp(key, "perf_decals")) perf_decals = v != 0;
            if (!strcmp(key, "perf_water")) perf_water = v != 0;
            if (!strcmp(key, "perf_lod")) perf_lod = v < 0 ? 0 : v > 2 ? 2 : v;
            if (!strcmp(key, "perf_actors")) perf_actors = v != 0;
            seen.insert(key);
        }
        fclose(f);
    }
    // options missing from the file (a new option, or no file yet) are added with their defaults and notes
    static const struct { const char* key; const char* text; } kDefaults[] = {
        {"show_fps", "# show_fps: legacy. 1 shows the small frames-per-second counter in the top-left corner, but only\n"
                      "#   while the stats overlay (stats=1) is on; the Telemetry tab's FPS field is the overlay's line.\n"
                      "show_fps=0\n"},
        {"profile", "# profile: 1 writes where the game's time goes to megaton.log every 10 seconds (for performance work), "
                    "0 stops it (default: off, the sampler costs a few percent)\nprofile=0\n"},
        {"graphics", "# graphics: low, medium, high or ultra. low and medium are the game's own Low and Medium presets, minus\n"
                     "#   their texture and filtering cuts (the console's GPU has room; its CPU does not). high: the\n"
                     "#   game's defaults. ultra: its Very High preset (longest view distances, shadows, full water), the\n"
                     "#   most work for the CPU. low is the default on Switch 1 (it is where the frame rate holds).\n"
                     "#   custom: nothing of ours overrides the picture - the game's own Display menu and INIs\n"
                     "#   decide (the PERF reductions are off in that mode). The preset also sets the clocks:\n"
                     "#   low/medium stock, high/ultra CPU 1300 + GPU/EMC boost.\ngraphics=low\n"},
        {"frames_ahead", "# frames_ahead: how many frames the game may prepare while the screen is still being drawn: 2 is "
                         "smoother,\n#   1 has the least input delay\nframes_ahead=2\n"},
        {"threads", "# threads: 1 runs the game's AI, particles, blood and face animation on their own threads (the game's "
                    "own\n#   switches, off in its default settings), freeing the main thread; 0 if it proves unstable\n"
                    "threads=1\n"},
        {"barriers", "# barriers: GPU pipeline barriers between render passes. all = a full stop (safe, default); fine =\n"
                     "#   scoped to the stages that actually conflict (less GPU stalling). A performance toggle only.\n"
                     "barriers=all\n"},
        {"layouts", "# layouts: GPU image layouts. general = one layout for everything (safe, default); optimal = per-use\n"
                    "#   layouts (color/depth attachment, shader-read) so the GPU can compress render targets and depth.\n"
                    "#   A performance toggle; the image is identical either way.\nlayouts=general\n"},
        {"crash_log", "# crash_log: on (default) flushes megaton.log to the card every frame, so if the game crashes the log\n"
                      "#   keeps the final moments (and any GPU-fault detail) instead of losing the last second. off keeps\n"
                      "#   the once-a-second flush (a few fewer card writes); turn off only once crashes are sorted.\ncrash_log=on\n"},
        {"fps_limit", "# fps_limit: 0 or 30, 35, 40, 45, 50, 55, 60 (the in-game menu cycles them). Default 30: the port\n"
                      "#   is tuned for a flat 30 fps (33 ms frames); 0 lets\n"
                      "#   the frame rate swing between 25 and 60 and saves nothing. Also in the in-game menu.\nfps_limit=30\n"},
        {"mem_guard", "# mem_guard: 1 turns on the allocator's use-after-free detector (fills freed blocks with a trap and\n"
                      "#   keeps a 32 MB quarantine, and records the allocation site of every block: useful for diagnostics,\n"
                      "#   several percent of the CPU). 0 (default) is a plain heap.\nmem_guard=0\n"},
        {"stats", "# stats: 1 shows the stats overlay in the top-left corner while playing; 0 hides it. The in-game\n"
                  "#   menu's Telemetry tab toggles it and picks which fields it shows (stats_fps ... stats_display).\nstats=0\n"},
        {"stats_fps", "# stats_fps: 1 shows the FPS line in the stats overlay (0 hides it). Set from Telemetry > Stats\n"
                      "#   overlay; only visible while stats=1.\nstats_fps=1\n"},
        {"stats_frame", "# stats_frame: 1 shows frame time and worst frame (ms) in the stats overlay.\nstats_frame=1\n"},
        {"stats_gpu", "# stats_gpu: 1 shows GPU time and draw count in the stats overlay.\nstats_gpu=1\n"},
        {"stats_mem", "# stats_mem: 1 shows guest heap and free process memory in the stats overlay.\nstats_mem=1\n"},
        {"stats_clocks", "# stats_clocks: 1 shows the CPU/GPU/EMC clocks in the stats overlay.\nstats_clocks=1\n"},
        {"stats_shaders", "# stats_shaders: 1 shows pipeline/shader compilation and cache info in the stats overlay.\n"
                          "stats_shaders=1\n"},
        {"stats_display", "# stats_display: 1 shows resolution and graphics preset in the stats overlay.\nstats_display=1\n"},
        {"mem_trace", "# mem_trace: debugging. 1 reports the busiest allocation sites in the periodic stats (one sample in\n"
                      "#   64), for tracking down a runaway allocator. Off by default.\nmem_trace=0\n"},
        {"btn_a", "# Controls: what each Switch face button sends to the game (a, b, x or y). The Skyrim-like\n"
                  "#   layout is x=y (jump) and y=x (reload). Also in the CONTROLS tab.\nbtn_a=a\n"},
        {"btn_b", "btn_b=b\n"},
        {"btn_x", "btn_x=x\n"},
        {"btn_y", "btn_y=y\n"},
        {"gyro_aim", "# gyro_aim: 1 moves the camera with the console's or controller's gyroscope while aiming\n"
                     "#   (ZL held; added to the right stick), 0 turns it off. gyro_sensitivity is 1-10. Also in\n"
                     "#   the CONTROLS tab.\ngyro_aim=0\n"},
        {"gyro_sensitivity", "gyro_sensitivity=5\n"},
        {"gyro_fire", "# gyro_fire: 1 keeps the gyro aim active while shooting (ZR) too, not only while aiming (ZL).\n"
                      "#   0 uses it only while aiming. Also in the CONTROLS tab.\ngyro_fire=1\n"},
        {"log_upload", "# log_upload: 1 sends the previous session's log, the newest telemetry bundle and the\n"
                       "#   running log to log_upload_url at start-up (X-Megaton-Token: log_upload_token). Off by\n"
                       "#   default: nothing leaves the console unless you turn it on.\nlog_upload=0\n"},
        {"log_upload_url", "log_upload_url=\n"},
        {"log_upload_token", "log_upload_token=\n"},
        {"vsync", "# vsync: 1 waits for the display (no tearing, but Present can block a refresh), 0 presents\n"
                  "#   immediately and lets fps_limit pace the frames. Also in the GRAPHICS tab.\nvsync=1\n"},
        {"pipboy_zoom", "# pipboy_zoom: 1 zooms the Pip-Boy so its screen fills the handheld display (its camera\n"
                        "#   FOV goes 47 -> 33.6), 0 leaves it. Also in the GRAPHICS tab.\npipboy_zoom=0\n"},
        {"perf_log", "# perf_log: structured performance log for tuning: 1 (default) writes perf.jsonl next to\n"
                     "#   megaton.log every 5 s (fps, frame-time percentiles, where the time went, memory), 2 every 1 s,\n"
                     "#   0 turns it off. Mark scene in the launcher splits it into benchmark segments;\n"
                     "#   tools/perf_report.py reads it.\nperf_log=1\n"},
        {"log_max_mb", "# log_max_mb / log_max_files: each start moves the previous megaton.log (and hang dump) into\n"
                       "#   logs/ as a session file; the folder keeps at most this many MB and this many files, oldest\n"
                       "#   deleted first (the newest is always kept). The Telemetry tab shows the size.\n"
                       "log_max_mb=40\n"},
        {"log_max_files", "log_max_files=3\n"},
        {"perf_shadows", "# The PERF tab: extra reductions on top of the graphics preset, at the next start.\n"
                         "#   perf_shadows: 1 removes all shadows (actor shadows and shadow maps)\nperf_shadows=0\n"},
        {"perf_grass", "#   perf_grass: 1 removes grass\nperf_grass=0\n"},
        {"perf_decals", "#   perf_decals: 1 removes decals (bullet holes, blood splats)\nperf_decals=0\n"},
        {"perf_water", "#   perf_water: 1 removes water reflections, refractions, depth and displacement\nperf_water=0\n"},
        {"perf_lod", "#   perf_lod: view distance. 0 full, 1 short (objects/terrain/trees), 2 minimal (the heaviest\n"
                     "#   reduction; expect pop-in). 2 is the default on Switch 1. Also in the in-game menu as\n"
                     "#   LOD DISTANCE\nperf_lod=2\n"},
        {"perf_actors", "#   perf_actors: 1 shortens the distance actors and items stay visible\nperf_actors=0\n"},
        {"snap_frames", "# snap_frames: debugging. A comma list of frame numbers whose picture is written to\n"
                        "#   screenshots/boot_<frame>.png, e.g. 20,60,120,300. Empty (default) writes none.\nsnap_frames=\n"},
        {"intro", "# intro: 1 starts at the main menu (the game's intro movie is skipped), 0 plays it. Kept in the INI\n"
                  "#   for compatibility; this switch is not shown in the launcher while it still does not work.\nintro=1\n"},
        {"aa", "# aa: antialiasing of the finished picture. The game's own Direct3D 9 settings have none, so its edges are\n"
               "#   hard. fxaa (default) smooths them with one cheap pass; fxaa+ adds a light unsharp mask to give back the\n"
               "#   detail the filter blurs; off leaves the picture untouched. Also in the in-game menu.\naa=fxaa\n"},
    };
    std::string add;
    for (auto& d : kDefaults)
        if (!seen.count(d.key)) add += d.text;
    if (!add.empty())
        if (FILE* f = fopen(path.c_str(), "a"))
        {
            if (seen.empty()) fputs("# Megaton: Fallout 3 for Switch 1, options, read when the game starts\n", f);
            fputs(add.c_str(), f);
            fclose(f);
        }
    rvk_show_fps(show_fps && stats);              // no corner counter while the stats overlay is off
    // The opening sequence is the game's own title cards (no [bink] line ever runs: the .bik is not what is on screen).
    // It answers to a key press. The taps are made by the boot watcher (host_posix.cpp, watch_boot), which already runs
    // on a timer: creating a std::thread here threw and killed the process before the game started.
    if (skip_intro) setenv("FNV_SKIP_INTRO", "1", 1);
    rvk_set_fps_limit(fps_limit);
    fnv_memmgr_trace(mem_trace);
    if (!snap_frames.empty())
    {
        setenv("FNV_SNAP", snap_frames.c_str(), 1);
        const std::string sd = g_game_dir + "/screenshots";
        mkdir(sd.c_str(), 0777);
        setenv("FNV_SNAP_DIR", sd.c_str(), 1);
    }                    // the ini's value was only applied when the menu changed it
    rvk_set_aa(!strcmp(aa.c_str(), "off") ? 0 : !strcmp(aa.c_str(), "fxaa+") ? 2 : 1);
    fnv_host_log("[switch] settings applied\n");
    profiler_start(profile);
    // graphics and threads: answered as INI overrides when the game reads its settings (pal_kernel.cpp, FNV_INI)
    static const char* const kLow =
        "iMaxDecalsPerFrame:Display=2;iActorShadowCountInt:Display=2;iActorShadowCountExt:Display=2;"
        "fSpecularLODStartFade:Display=200;fShadowLODStartFade:Display=100;fLightLODStartFade:Display=200;"
        "bDrawShadows:Display=0;fLODFadeOutMultActors:LOD=2.5;fLODFadeOutMultObjects:LOD=2.5;fLODFadeOutMultItems:LOD=3;"
        "fTreeLoadDistance:TerrainManager=0;fBlockLoadDistanceLow:TerrainManager=25000;"
        "fSplitDistanceMult:TerrainManager=0.75;fHighBlockLoadDistanceLow:TerrainManager=20000;"
        "fGrassStartFadeDistance:Grass=0;bUseWaterRefractions:Water=0;bUseWaterReflections:Water=0;"
        "bUseWaterDisplacements:Water=0;bUseWaterDepth:Water=0;bDoDepthOfField:Imagespace=0";
    static const char* const kMedium =
        "iMaxDecalsPerFrame:Display=5;iActorShadowCountInt:Display=4;iActorShadowCountExt:Display=2;"
        "fSpecularLODStartFade:Display=500;fShadowLODStartFade:Display=200;fLightLODStartFade:Display=1000;"
        "fLODFadeOutMultActors:LOD=2.5;fLODFadeOutMultObjects:LOD=2.5;fLODFadeOutMultItems:LOD=3.5;"
        "fTreeLoadDistance:TerrainManager=25000;fBlockLoadDistanceLow:TerrainManager=50000;"
        "fGrassStartFadeDistance:Grass=3000;bDoDepthOfField:Imagespace=0;bUseWaterDisplacements:Water=0";
    // high: the game's own defaults, except water displacement (its simulated normal-map ripples produce the
    // missing/white square and shifting mist over the water at Megaton on the D3D9 path)
    static const char* const kHigh = "bUseWaterDisplacements:Water=0";
    // the game's Very High preset, without its multisampling (the renderer has none)
    static const char* const kUltra =
        "iMaxDecalsPerFrame:Display=10;iMaxAnisotropy:Display=15;iActorShadowCountInt:Display=6;"
        "iActorShadowCountExt:Display=6;fSpecularLODStartFade:Display=2000;fShadowLODStartFade:Display=1000;"
        "fLightLODStartFade:Display=3500;bDrawShadows:Display=1;iShadowFilter:Display=2;"
        "iShadowMapResolution:Display=1024;fLODFadeOutMultActors:LOD=15;fLODFadeOutMultObjects:LOD=15;"
        "fLODFadeOutMultItems:LOD=15;fTreeLoadDistance:TerrainManager=40000;fBlockLoadDistanceLow:TerrainManager=50000;"
        "fBlockLoadDistance:TerrainManager=125000;fSplitDistanceMult:TerrainManager=1.5;"
        "fHighBlockLoadDistanceLow:TerrainManager=20000;b30GrassVS:Grass=1;fGrassStartFadeDistance:Grass=7000;"
        "bDoDepthOfField:Imagespace=1;iRadialBlurLevel:Imagespace=2;bUseWaterRefractions:Water=1;"
        // water displacement stays off: its simulated normal-map ripples shift over the water surface on the D3D9
        // path (the flickering puddles, also next to Megaton's caravan)
        "bUseWaterReflections:Water=1;bUseWaterReflectionBlur:Water=1;bUseWaterDisplacements:Water=0;"
        "bUseWaterDepth:Water=1;iWaterReflectWidth:Water=1024;iWaterReflectHeight:Water=1024;iWaterBlurAmount:Water=4;"
        "bAutoWaterSilhouetteReflections:Water=0;bForceHighDetailReflections:Water=1";
    // The game's own worker threads plus its thread-pool size: the console gives this process 3 cores and the game's
    // default INIs ask for 2 (iNumHWThreads) and 1 Havok thread. 3 and 2 keep the workers fed without piling every
    // thread on one core.
    static const char* const kThreads =
        "bUseThreadedAI:General=1;bUseThreadedMorpher:General=1;bUseThreadedBlood:General=1;"
        "bUseThreadedParticleSystem:General=1;bUseThreadedTempEffects:General=1;"
        "iNumHWThreads:General=3;iNumHavokThreads:General=2";
    // the PERF tab's reductions come BEFORE the preset: ini_lookup answers with the first matching override, so the
    // first entry wins and these must precede the preset's own values for the same keys.
    std::string perf_ini;
    auto reduce = [&](bool on, const char* kv) {
        if (on) perf_ini += std::string(perf_ini.empty() ? "" : ";") + kv;
    };
    reduce(perf_shadows, "bDrawShadows:Display=0;iActorShadowCountInt:Display=0;iActorShadowCountExt:Display=0");
    reduce(perf_grass, "fGrassStartFadeDistance:Grass=0");
    reduce(perf_decals, "iMaxDecalsPerFrame:Display=0");
    // the shader itself too: its animated normal map is what keeps moving when only the effects are off
    reduce(perf_water, "bUseWaterShader:Water=0;bUseWaterRefractions:Water=0;bUseWaterReflections:Water=0;"
                       "bUseWaterDepth:Water=0;bUseWaterDisplacements:Water=0;bUseWaterReflectionBlur:Water=0;"
                       "bUseWaterLOD:Water=0;bUsePerWorldSpaceWaterNoise:Water=0;bUseWaterHiRes:Water=0");
    if (perf_lod >= 2)
        reduce(true, "fBlockLoadDistance:TerrainManager=25000;fBlockLoadDistanceLow:TerrainManager=12000;"
                     "fHighBlockLoadDistanceLow:TerrainManager=8000;fTreeLoadDistance:TerrainManager=0;"
                     "fSplitDistanceMult:TerrainManager=0.4;fLODFadeOutMultObjects:LOD=1.5");
    else if (perf_lod == 1)
        reduce(true, "fBlockLoadDistance:TerrainManager=60000;fBlockLoadDistanceLow:TerrainManager=30000;"
                     "fHighBlockLoadDistanceLow:TerrainManager=15000;fTreeLoadDistance:TerrainManager=15000;"
                     "fSplitDistanceMult:TerrainManager=1.0");
    reduce(perf_actors, "fLODFadeOutMultActors:LOD=2.5;fLODFadeOutMultItems:LOD=3.5");
    // High dynamic range stays off: the Switch has no HDR display, and its FP16 render targets
    // (1280x720 A16B16G16R16F = 7 MB each) are what ran the host heap out on the heavy Rivet City save.
    std::string ini = "bDoHighDynamicRange:BlurShaderHDR=0";
    // custom: the game's own Display menu and INIs decide the picture; nothing of ours overrides them (the two
    // known-bad effects still stay off)
    const bool custom = graphics == "custom";
    if (custom)
        ini += ";bUseWaterDisplacements:Water=0";
    else
    {
        if (!perf_ini.empty()) ini += ";" + perf_ini;
        const std::string preset = graphics == "low" ? kLow : graphics == "medium" ? kMedium
                                : graphics == "high" ? kHigh : graphics == "ultra" ? kUltra : "";
        if (!preset.empty()) ini += ";" + preset;
    }
    if (threads) { ini += ";"; ini += kThreads; }
    // the Pip-Boy camera at 47 degrees fills only the middle of the screen on a handheld: 47 / 1.2 zooms it 1.2x
    // (1.4 cut the Pip-Boy's corners)
    if (pipboy_zoom) ini += ";fPipboy1stPersonFOV:Display=39.2";
    // the intro movie: the game reads SIntroSequence when it starts and plays that .bik before the main menu; empty
    // means none. It is also the first thing that takes a few seconds (a DirectShow graph and a 3 s stall).
    // Fallout 3 keeps the opening movie in sIntroMovie, not SIntroSequence (which is empty in its own INI), and
    // preloading it is what makes the wait before the menu. Empty both, and stop the preload.
    if (skip_intro)
        ini += std::string(ini.empty() ? "" : ";") +
               "sIntroMovie:General=;SIntroSequence:General=;bPreloadIntroSequence:General=0;SMainMenuMovieIntro:General=;"
               "fStaticScreenWaitTime:General=0.1";
    if (!ini.empty()) setenv("FNV_INI", ini.c_str(), 1);
    apply_controls();                              // the CONTROLS tab's map and gyro settings
    setenv("FNV_FRAMES_AHEAD", std::to_string(frames_ahead).c_str(), 1);
    setenv("FNV_BARRIER", barriers.c_str(), 1);     // renderer_vk.cpp reads this (fine_barriers())
    setenv("FNV_LAYOUTS", layouts.c_str(), 1);       // renderer_vk.cpp reads this (optimal_layouts())
    setenv("FNV_CRASH_LOG", crash == "off" ? "0" : "1", 1);   // renderer_vk.cpp reads this (crash_log())
    char m[320];
    snprintf(m, sizeof m, "[switch] settings: show_fps=%d profile=%d graphics=%s threads=%d frames_ahead=%d barriers=%s layouts=%s crash_log=%s aa=%s intro=%d perf_log=%d reductions=%d%d%d%d%d%d\n",
             show_fps ? 1 : 0, profile ? 1 : 0, graphics.c_str(), threads ? 1 : 0, frames_ahead, barriers.c_str(), layouts.c_str(), crash.c_str(), aa.c_str(), skip_intro ? 1 : 0, perf_log,
             perf_shadows ? 1 : 0, perf_grass ? 1 : 0, perf_decals ? 1 : 0, perf_water ? 1 : 0, perf_lod, perf_actors ? 1 : 0);
    fnv_host_log(m);
#if defined(FNV_TSO_BUILD) && FNV_TSO_BUILD
    fnv_host_log("[switch] x86 store order: on (the game's stores are release stores)\n");
#else
    fnv_host_log("[switch] x86 store order: off\n");
#endif
    // Structured performance telemetry (perf_log): the run record carries every setting, so a bundle describes itself.
    perf_log_init(g_game_dir.c_str(), perf_log);
    if (perf_log_on())
    {
        for (const auto& kv : g_settings) perf_log_setting(kv.first.c_str(), kv.second.c_str());
        fnv_host_log((std::string("[perf] structured log: ") + perf_log_path() + "\n").c_str());
    }
    else if (perf_log)
        fnv_host_log("[perf] perf_log is set but perf.jsonl could not be opened here\n");
}
// The clocks. Stock is CPU 1020 MHz, GPU 384 (768 docked) and memory 1331 (1600 docked). The GPU also takes a boost
// above Nintendo's rates (921 asked; this unit offers 844) and memory 1600. The graphics preset picks the profile:
// low/medium stock, high/ultra GPU+EMC boost (raise_clocks). The CPU's 1785 MHz boost is never used: it was measured
// to lower the frame rate by taking power from the GPU and memory. The clkrst sessions stay open for the life of the
// process (closing them lets the clocks fall back).
struct ClockUnit
{
    ClkrstSession s;
    bool open = false;
    uint32_t target = 0;
    const char* name;
};
ClockUnit g_clk[3] = {{ {}, false, 0, "CPU" }, { {}, false, 0, "GPU" }, { {}, false, 0, "EMC" }};

// The graphics preset, straight from megaton.ini (raise_clocks runs before the menu settings are loaded).
std::string clock_graphics()
{
    std::string ini = fnv_host_exe_path();
    ini = ini.substr(0, ini.find_last_of('/')) + "/megaton.ini";
    char v[64] = "medium";
    if (FILE* f = fopen(ini.c_str(), "r"))
    {
        char line[160];
        while (fgets(line, sizeof line, f))
            if (sscanf(line, " graphics = %63s", v) == 1) break;
        fclose(f);
    }
    return v;
}

// picks the highest rate the console offers that is <= cap (cap 0: no cap), sets it, and logs it
uint32_t set_clock(ClockUnit& u, PcvModuleId mod, uint32_t cap)
{
    if (R_FAILED(clkrstOpenSession(&u.s, mod, 3))) { fnv_host_log("[switch] clock: no session for the unit\n"); return 0; }
    u.open = true;
    uint32_t before = 0;
    clkrstGetClockRate(&u.s, &before);
    uint32_t rates[32];
    s32 count = 0;
    PcvClockRatesListType type = PcvClockRatesListType_Invalid;
    uint32_t target = 0;
    bool listed = R_SUCCEEDED(clkrstGetPossibleClockRates(&u.s, rates, 32, &type, &count)) && count > 0;
    if (listed)
        for (s32 i = 0; i < count; ++i)
            if ((!cap || rates[i] <= cap * 1000000u) && rates[i] > target) target = rates[i];
    // A cap the console cannot match closely is worse than no cap: this unit has no settable 1331 MHz EMC, so asking
    // for the stock memory rate selected the next rate down, 204 MHz, and the game crawled to a halt. If the best rate
    // under the cap is less than half of it, take the highest rate there is (and say so).
    if (listed && cap && target < cap / 2 * 1000000u)
    {
        uint32_t best = 0;
        for (s32 i = 0; i < count; ++i) best = rates[i] > best ? rates[i] : best;
        char m[160];
        snprintf(m, sizeof m, "[switch] %s: no rate near %u MHz (best under it %u), using %u MHz\n", u.name, cap,
                 target / 1000000u, best / 1000000u);
        fnv_host_log(m);
        target = best;
    }
    if (!target) return 0;
    u.target = target;
    const Result r = clkrstSetClockRate(&u.s, target);
    uint32_t after = 0;
    clkrstGetClockRate(&u.s, &after);
    char m[160];
    snprintf(m, sizeof m, "[switch] %s clock %u -> %u MHz (%s)\n", u.name, before / 1000000u, after / 1000000u,
             R_FAILED(r) ? "set failed" : "ok");
    fnv_host_log(m);
    return after / 1000000u;
}

void raise_clocks()
{
    if (R_FAILED(clkrstInitialize()))
    {
        fnv_host_log("[switch] clkrst init failed; clocks stay at the system defaults\n");
        return;
    }
    const bool docked = appletGetOperationMode() == AppletOperationMode_Console;
    // The graphics preset carries the clock profile (megaton_clocks.h): the CPU cap is the same table the launcher
    // shows. GPU/EMC caps are clamped to the mode's stock rates so a preset never downclocks below them.
    const std::string preset = clock_graphics();
    const MegatonClockPreset& clk = megaton_clocks_for(preset == "custom" ? "low" : preset.c_str());
    const uint32_t gpu_cap = clk.gpu_mhz ? (clk.gpu_mhz > (docked ? 768u : 384u) ? clk.gpu_mhz : (docked ? 768u : 384u))
                                        : (docked ? 768u : 384u);
    const uint32_t emc_cap = clk.emc_mhz ? (clk.emc_mhz > (docked ? 1600u : 1331u) ? clk.emc_mhz : (docked ? 1600u : 1331u))
                                        : (docked ? 1600u : 1331u);
    fnv_host_cpu_mhz = set_clock(g_clk[0], PcvModuleId_CpuBus, clk.cpu_mhz);
    fnv_host_gpu_mhz = set_clock(g_clk[1], PcvModuleId_GPU, gpu_cap);
    fnv_host_emc_mhz = set_clock(g_clk[2], PcvModuleId_EMC, emc_cap);
    char m[160];
    snprintf(m, sizeof m, "[switch] clock profile: graphics=%s -> CPU %u, GPU %u, EMC %u MHz\n", preset.c_str(),
             fnv_host_cpu_mhz, fnv_host_gpu_mhz, fnv_host_emc_mhz);
    fnv_host_log(m);
}

// The system drops the clocks back to its defaults across a HOME-menu suspend or a dock/undock. Called when the game
// regains focus, this puts them back. Cheap, and a no-op while nothing moved.
void reapply_clocks()
{
    for (ClockUnit& u : g_clk)
    {
        if (!u.open || !u.target) continue;
        uint32_t now = 0;
        clkrstGetClockRate(&u.s, &now);
        if (now == u.target) continue;
        clkrstSetClockRate(&u.s, u.target);
        uint32_t after = 0;
        clkrstGetClockRate(&u.s, &after);
        char m[112];
        snprintf(m, sizeof m, "[switch] %s clock re-applied after resume: %u -> %u MHz\n", u.name, now / 1000000u,
                 after / 1000000u);
        fnv_host_log(m);
    }
}

// The stats overlay must show the real clocks, not only what was set at start-up: an external tool (sys-clk), a
// dock/undock or a HOME suspend can change them afterwards. Once a second, ask the open clkrst sessions.
void refresh_clock_display()
{
    static std::chrono::steady_clock::time_point last{};
    const auto now = std::chrono::steady_clock::now();
    if (last.time_since_epoch().count() && std::chrono::duration<double>(now - last).count() < 1.0) return;
    last = now;
    uint32_t mhz[3] = {fnv_host_cpu_mhz, fnv_host_gpu_mhz, fnv_host_emc_mhz};
    for (int i = 0; i < 3; ++i)
    {
        uint32_t v = 0;
        if (g_clk[i].open && R_SUCCEEDED(clkrstGetClockRate(&g_clk[i].s, &v)) && v) mhz[i] = v / 1000000u;
    }
    fnv_host_cpu_mhz = mhz[0];
    fnv_host_gpu_mhz = mhz[1];
    fnv_host_emc_mhz = mhz[2];
}

} // namespace

// ---- Horizon GPU engine bootstrap for NVK in emulators -----------------------------------------------
// NVK's Switch backend creates a GPU channel and immediately submits methods on subchannel 0, relying on the 3D
// engine being bound first (the hardware driver does this implicitly through the channel's context). Eden does not
// infer that binding from AllocObjCtx: DmaPusher dereferences a null engine pointer on method 0x4A2. Newer mesa-switch
// emits a SET_OBJECT command before the first GPFIFO entry for this; wrap libnx's channel calls and do the same here
// without patching the prebuilt libvulkan.a. The bind page is a 4 KB nvmap buffer mapped into the Vulkan GPU VA space.
namespace {
struct NvkBindState
{
    NvAddressSpace* as = nullptr;
    void* cpu = nullptr;
    NvMap map{};
    iova_t iova = 0;
    bool ready = false;
    bool failed = false;
};
NvkBindState g_nvk_bind;
NvGpuChannel* g_nvk_bound[32] = {};
unsigned g_nvk_bound_count = 0;

bool nvk_channel_bound(NvGpuChannel* c)
{
    for (unsigned i = 0; i < g_nvk_bound_count; ++i)
        if (g_nvk_bound[i] == c) return true;
    return false;
}
void nvk_mark_bound(NvGpuChannel* c)
{
    if (g_nvk_bound_count < sizeof g_nvk_bound / sizeof g_nvk_bound[0]) g_nvk_bound[g_nvk_bound_count++] = c;
}
bool nvk_ensure_bind_page(NvAddressSpace* as)
{
    if (g_nvk_bind.ready) return true;
    if (g_nvk_bind.failed || !as) return false;
    g_nvk_bind.failed = true;                       // retry only after success
    g_nvk_bind.cpu = memalign(0x1000, 0x1000);
    if (!g_nvk_bind.cpu)
    {
        fnv_host_log("[switch] horizon bind: out of memory for bind page\n");
        return false;
    }
    Result rc = nvMapCreate(&g_nvk_bind.map, g_nvk_bind.cpu, 0x1000, 0x1000, NvKind_Pitch, false);
    if (R_FAILED(rc))
    {
        char m[128];
        snprintf(m, sizeof m, "[switch] horizon bind: nvMapCreate failed (0x%x)\n", rc);
        fnv_host_log(m);
        return false;
    }
    uint32_t* w = (uint32_t*)g_nvk_bind.cpu;
    // Horizon's built-in cache/fence packets and NVK's client stream expect the engines already bound on fixed
    // subchannels: SET_OBJECT (method 0, 1 argument, Increasing mode) followed by the engine class number.
    static const uint32_t kBind[][2] = {
        {0x20010000u, 0x0000B197u},               // subchannel 0: MAXWELL_B (3D)
        {0x20012000u, 0x0000B1C0u},               // subchannel 1: MAXWELL_COMPUTE_B
        {0x20014000u, 0x0000A140u},               // subchannel 2: KEPLER_INLINE_TO_MEMORY_B (M2MF)
        {0x20016000u, 0x0000902Du},               // subchannel 3: FERMI_TWOD_A (2D)
        {0x20018000u, 0x0000B0B5u},               // subchannel 4: MAXWELL_DMA_COPY_A (copy)
    };
    for (unsigned i = 0; i < sizeof kBind / sizeof kBind[0]; ++i)
    {
        w[2 * i] = kBind[i][0];
        w[2 * i + 1] = kBind[i][1];
    }
    armDCacheFlush(g_nvk_bind.cpu, sizeof kBind);
    rc = nvAddressSpaceMap(as, nvMapGetHandle(&g_nvk_bind.map), false, NvKind_Pitch, &g_nvk_bind.iova);
    if (R_FAILED(rc))
    {
        char m[128];
        snprintf(m, sizeof m, "[switch] horizon bind: nvAddressSpaceMap failed (0x%x)\n", rc);
        fnv_host_log(m);
        return false;
    }
    g_nvk_bind.as = as;
    g_nvk_bind.ready = true;
    fnv_host_log("[switch] horizon bind: 3D/compute/M2MF/2D/copy engines bound for NVK before first submit\n");
    return true;
}
} // namespace

extern "C" {
Result __real_nvGpuChannelCreate(NvGpuChannel* c, NvAddressSpace* as, NvChannelPriority prio);
Result __wrap_nvGpuChannelCreate(NvGpuChannel* c, NvAddressSpace* as, NvChannelPriority prio)
{
    nvk_ensure_bind_page(as);
    return __real_nvGpuChannelCreate(c, as, prio);
}
Result __real_nvGpuChannelAppendEntry(NvGpuChannel* c, iova_t start, size_t num_cmds, u32 flags, u32 flush_threshold);
Result __wrap_nvGpuChannelAppendEntry(NvGpuChannel* c, iova_t start, size_t num_cmds, u32 flags, u32 flush_threshold)
{
    if (g_nvk_bind.ready && num_cmds && !nvk_channel_bound(c))
    {
        Result rc = __real_nvGpuChannelAppendEntry(c, g_nvk_bind.iova, 10, GPFIFO_ENTRY_NOT_MAIN, 0);
        if (R_FAILED(rc)) return rc;
        nvk_mark_bound(c);
    }
    return __real_nvGpuChannelAppendEntry(c, start, num_cmds, flags, flush_threshold);
}
}

#ifdef MEGATON_DEV_LAUNCHER_ONLY
static std::atomic<bool> g_dev_launcher_only{false};
static Framebuffer g_dev_fb;
static bool g_dev_fb_on = false;
#endif
// menu callbacks/settings shared by the Vulkan path and the dev software-framebuffer path
// ---- optional log upload --------------------------------------------------------------------------------------------
// log_upload=1 sends the previous session's log (logs/), the newest telemetry bundle and the running megaton.log to
// log_upload_url (with X-Megaton-Token when log_upload_token is set), so the developer sees the logs without a USB
// cable. Off by default: nothing leaves the console unless the user turns it on.
struct UploadJob { std::string url, token; };
size_t upload_read(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    return fread(ptr, 1, size * nmemb, (FILE*)userdata);
}
int upload_seek(void* userdata, curl_off_t off, int origin)
{
    return fseeko((FILE*)userdata, (off_t)off, origin);
}

// Every install gets its own token (the server keeps an allow-list): generated once from the console's CSPRNG and
// stored in megaton.ini.
void ensure_log_token()
{
    const auto it = g_settings.find("log_upload_token");
    if (it != g_settings.end() && !it->second.empty()) return;
    u8 rnd[16] = {};
    bool ok = false;
    if (R_SUCCEEDED(csrngInitialize()))
    {
        ok = R_SUCCEEDED(csrngGetRandomBytes(rnd, sizeof rnd));
        csrngExit();
    }
    if (!ok)
    {
        const uint64_t t = svcGetSystemTick();
        memcpy(rnd, &t, sizeof t);
        const uintptr_t a = (uintptr_t)&rnd;
        memcpy(rnd + 8, &a, sizeof a);
    }
    static const char digits[] = "0123456789abcdef";
    char hex[33];
    for (int i = 0; i < 16; ++i) { hex[2 * i] = digits[rnd[i] >> 4]; hex[2 * i + 1] = digits[rnd[i] & 15]; }
    hex[32] = 0;
    settings_set("log_upload_token", hex);
    fnv_host_log("[upload] generated this install's log token (megaton.ini)\n");
}

void upload_thread(void*)
{
    std::string url, token;
    {
        const auto u = g_settings.find("log_upload_url");
        if (u != g_settings.end()) url = u->second;
        const auto t = g_settings.find("log_upload_token");
        if (t != g_settings.end()) token = t->second;
    }
    if (url.empty())
    {
        megaton_status(("log upload: set log_upload_url in megaton.ini; token " +
                        (token.empty() ? std::string("(none)") : token)).c_str());
        return;
    }
    if (url.back() != '/') url += '/';
    std::vector<std::string> files;
    std::vector<std::string> names;
    // the previous session's log (and hang dump) archived at boot
    if (pal_fs_list((g_game_dir + "/logs").c_str(), names) && !names.empty())
    {
        std::sort(names.begin(), names.end());
        files.push_back(g_game_dir + "/logs/" + names.back());
    }
    // the newest telemetry bundle
    names.clear();
    if (pal_fs_list((g_game_dir + "/telemetry").c_str(), names) && !names.empty())
    {
        std::sort(names.begin(), names.end());
        const std::string dir = g_game_dir + "/telemetry/" + names.back();
        std::vector<std::string> inside;
        if (pal_fs_list(dir.c_str(), inside))
            for (const std::string& n : inside) files.push_back(dir + "/" + n);
    }
    files.push_back(g_game_dir + "/megaton.log");
    int ok = 0, bad = 0;
    for (const std::string& path : files)
    {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) continue;
        struct stat st;
        if (stat(path.c_str(), &st) || S_ISDIR(st.st_mode)) { fclose(f); continue; }
        CURL* c = curl_easy_init();
        if (!c) { fclose(f); ++bad; continue; }
        struct curl_slist* headers = nullptr;
        if (!token.empty()) headers = curl_slist_append(headers, ("X-Megaton-Token: " + token).c_str());
        const std::string name = path.substr(path.find_last_of('/') + 1);
        curl_easy_setopt(c, CURLOPT_URL, (url + name).c_str());
        curl_easy_setopt(c, CURLOPT_UPLOAD, 1L);
        curl_easy_setopt(c, CURLOPT_READFUNCTION, upload_read);
        curl_easy_setopt(c, CURLOPT_READDATA, f);
        curl_easy_setopt(c, CURLOPT_SEEKFUNCTION, upload_seek);
        curl_easy_setopt(c, CURLOPT_SEEKDATA, f);
        curl_easy_setopt(c, CURLOPT_INFILESIZE_LARGE, (curl_off_t)st.st_size);
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
        curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(c, CURLOPT_USERAGENT, "Megaton-Switch");
        const CURLcode r = curl_easy_perform(c);
        long http = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
        if (headers) curl_slist_free_all(headers);
        curl_easy_cleanup(c);
        fclose(f);
        char m[240];
        snprintf(m, sizeof m, "[upload] %s: %s (http %ld)", name.c_str(), curl_easy_strerror(r), http);
        fnv_host_log((std::string(m) + "\n").c_str());
        if (r == CURLE_OK) ++ok; else ++bad;
    }
    char m[128];
    snprintf(m, sizeof m, "log upload: %d sent, %d failed", ok, bad);
    megaton_status(m);
}

// The launcher's LOG SIZE row: the running log and the archived sessions (host_posix.cpp keeps them under logs/).
// Cached for a couple of seconds: the row is redrawn whenever the menu is, and the folder lives on the SD card.
void log_info(uint64_t* current, uint64_t* archived, int* files, uint64_t* cap_mb)
{
    static uint64_t c_cur, c_arch, c_cap;
    static int c_files;
    static std::chrono::steady_clock::time_point last{};
    const auto now = std::chrono::steady_clock::now();
    if (last.time_since_epoch().count() == 0 || std::chrono::duration<double>(now - last).count() > 2.0)
    {
        last = now;
        c_cur = c_arch = 0;
        c_files = 0;
        c_cap = 40;
        const auto cap = g_settings.find("log_max_mb");
        if (cap != g_settings.end()) c_cap = strtoull(cap->second.c_str(), nullptr, 10);
        struct stat st;
        if (!stat((g_game_dir + "/megaton.log").c_str(), &st)) c_cur = (uint64_t)st.st_size;
        if (DIR* d = opendir((g_game_dir + "/logs").c_str()))
        {
            while (struct dirent* e = readdir(d))
            {
                if (e->d_name[0] == '.') continue;
                if (!stat((g_game_dir + "/logs/" + e->d_name).c_str(), &st) && !S_ISDIR(st.st_mode))
                {
                    c_arch += (uint64_t)st.st_size;
                    ++c_files;
                }
            }
            closedir(d);
        }
    }
    *current = c_cur;
    *archived = c_arch;
    *files = c_files;
    *cap_mb = c_cap;
}

static void init_menu_host()
{
    load_settings();
    std::string ver = megaton_update_version();
    if (!ver.empty() && (ver[0] == 'v' || ver[0] == 'V')) ver.erase(0, 1);
    ver += "  SWITCH 1";
    static std::string g_menu_version;
    g_menu_version = ver;
    static const MegatonHost menu_host{settings_get, settings_set, save_telemetry, take_screenshot, mark_scene, snap_ab, quit_to_home,
                                       megaton_update_action, megaton_update_get, log_info, [] { fnv_host_spawn_stack(upload_thread, nullptr, 1u << 20); }, "MEGATON",
                                       g_menu_version.c_str()};
    perf_log_meta("version", g_menu_version.c_str());
    megaton_bind(menu_host);
    megaton_update_init(g_game_dir.c_str());
    ensure_log_token();                            // per install, before any upload
    // opt-in: push this console's logs to the developer's server (curl is initialized by the updater above)
    const char* upload = settings_get("log_upload");
    if (upload && *upload && strcmp(upload, "0") && settings_get("log_upload_url")[0])
        fnv_host_spawn_stack(upload_thread, nullptr, 1u << 20);
}
#ifdef MEGATON_DEV_LAUNCHER_ONLY
// developer-only emulator boot with the game present but no Vulkan: apply megaton.ini and prepare the menu/update host
void host_window_emu_headless_init()
{
    init_menu_host();
    fnv_host_log("[switch] DEV emu_headless: settings applied, no Vulkan renderer\n");
}
#endif
// Starts the renderer (and audio) before the game starts. false: no usable Vulkan (the host then runs headless).
bool host_window_open()
{
    // dev launcher smoke tests (emulators/servers often lack clkrst): the menu does not need the boost clocks
#ifdef MEGATON_DEV_LAUNCHER_ONLY
    if (!g_dev_launcher_only)
#endif
        raise_clocks();     // handheld maxima by default (see the clock section above)
    fnv_host_log("[switch] window: clocks done\n");
    // VSYNC is read straight from megaton.ini: the swapchain is built inside rvk_init below, before load_settings.
    {
        std::string ini = fnv_host_exe_path();
        ini = ini.substr(0, ini.find_last_of('/')) + "/megaton.ini";
        int vsync = 1;
        if (FILE* f = fopen(ini.c_str(), "r"))
        {
            char line[160];
            while (fgets(line, sizeof line, f))
                if (sscanf(line, " vsync = %d", &vsync) == 1) break;
            fclose(f);
        }
        if (!vsync) setenv("FNV_NO_VSYNC", "1", 1);
        else unsetenv("FNV_NO_VSYNC");
        fnv_host_log(vsync ? "[switch] vsync on\n" : "[switch] vsync off (the frame limiter paces)\n");
    }
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    // six-axis sensors for the gyro aim (CONTROLS tab): handheld, Pro Controller, detached Joy-Cons
    g_six_started = R_SUCCEEDED(hidGetSixAxisSensorHandles(&g_six[0], 1, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld)) &&
                    R_SUCCEEDED(hidGetSixAxisSensorHandles(&g_six[1], 1, HidNpadIdType_No1, HidNpadStyleTag_NpadFullKey)) &&
                    R_SUCCEEDED(hidGetSixAxisSensorHandles(&g_six[2], 2, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyDual));
    if (g_six_started)
        for (int i = 0; i < 4; ++i) hidStartSixAxisSensor(g_six[i]);
    // closing from HOME (or the system shutting down) asks first instead of ending the process at once: the loop
    // below then lets a save that is being put in place finish, and flushes the log (pal_fs_quiesce)
    appletLockExit();
    NWindow* win = nwindowGetDefault();
    const uint32_t w = 1280, h = 720;               // the handheld screen's native size (docked: scaled to 1080p)
    nwindowSetDimensions(win, w, h);
    fnv_host_log("[switch] window: surface ready\n");
#ifdef MEGATON_DEV_LAUNCHER_ONLY
    // Dev-only launcher smoke test on emulators (Eden cannot run NVK's nvdrv path): the same menu pixels go straight
    // to a CPU framebuffer, no Vulkan instance or shaders. Never compiled into a release build.
    if (g_dev_launcher_only)
    {
        Result rc = framebufferCreate(&g_dev_fb, win, w, h, PIXEL_FORMAT_BGRA_8888, 2);
        if (R_SUCCEEDED(rc)) rc = framebufferMakeLinear(&g_dev_fb);
        if (R_FAILED(rc))
        {
            char m[128];
            snprintf(m, sizeof m, "[switch] DEV launcher-only mode: software framebuffer failed (0x%x)\n", rc);
            fnv_host_log(m);
            return false;
        }
        g_dev_fb_on = true;
        init_menu_host();
        fnv_host_log("[switch] DEV launcher-only mode: software framebuffer 1280x720 (no Vulkan)\n");
        return true;
    }
#endif
    {
        // Mesa's disk cache for compiled shaders/pipelines: NVK compiles a pipeline on first use, and without the cache
        // that happens again every boot (and mid-game for new state, which is the stutter). On the card it survives.
        std::string dir = fnv_host_exe_path();
        dir = dir.substr(0, dir.find_last_of('/')) + "/mesa-cache";
        mkdir(dir.c_str(), 0777);
        // an empty cache means this boot compiles every shader/pipeline: say so on screen and in the log
        bool empty = true;
        if (DIR* d = opendir(dir.c_str()))
        {
            while (struct dirent* e = readdir(d))
                if (e->d_name[0] != '.') { empty = false; break; }
            closedir(d);
        }
        if (empty)
        {
            setenv("FNV_FIRST_RUN", "1", 1);
            fnv_host_log("[vk] first run: the shader cache is empty; this session compiles shaders as it goes\n");
        }
        setenv("MESA_SHADER_CACHE_DIR", dir.c_str(), 1);
        setenv("MESA_SHADER_CACHE_MAX_SIZE", "1G", 1);
        setenv("MESA_SHADER_CACHE_DISABLE", "false", 1);
        setenv("MESA_DISK_CACHE_SINGLE_FILE", "1", 1);
    }
    fnv_host_log("[switch] window: initializing Vulkan\n");
    static const char* const exts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_NN_VI_SURFACE_EXTENSION_NAME};
    RvkWindow rw{exts, 2, make_surface, nullptr, w, h};
    if (!rvk_init(rw))
    {
        fnv_host_log("[switch] window: Vulkan init failed\n");
        return false;
    }
    init_menu_host();
    pal_d3d_enable_ring(64u << 20);
    fnv_host_log("[switch] draw ring ready\n");
    fnv_host_spawn_stack(renderer_thread, nullptr, 4u << 20);
    fnv_host_spawn_stack(core_sampler, nullptr, 1u << 20);
#ifdef FNV_PGO_GEN
    // a training build writes its counters while the game runs, so a crash does not lose the whole session
    fnv_host_spawn_stack([](void*) {
        for (;;)
        {
            svcSleepThread(30000000000ll);
            host_profile_flush();
            fnv_host_log("[pgo] counters written\n");
        }
    }, nullptr, 1u << 20);
    fnv_host_log("[pgo] training build: counters to /src/local/pgo every 30 s and at exit\n");
#endif
    fnv_host_log("[switch] renderer thread started\n");
    open_audio();
    return true;
}

// The applet loop on the process's main thread: polls the controller (~200 Hz) until the user closes the program
// from the HOME menu. Never returns.
static std::atomic<int> g_quit_code{-1};
static std::atomic<bool> g_loop_running{false};
#ifdef MEGATON_DEV_LAUNCHER_ONLY
// developer-only launcher smoke tests: the game thread never starts, so this host loop submits menu frames itself
void host_window_dev_launcher_mode()
{
    g_dev_launcher_only = true;
    megaton_launcher_only(true);
    fnv_host_log("[switch] DEV launcher-only mode: menu opened with no game files\n");
}
// scale the 960x540 BGRA menu (or copy the 480x148 overlay) into the 1280x720 linear framebuffer; only when it changed
void dev_present_menu()
{
    if (!g_dev_fb_on) return;
    uint32_t w = 0, h = 0;
    uint64_t ver = 0;
    bool full = true;
    const uint8_t* src = megaton_frame(&w, &h, &ver, &full);
    if (!src) return;
    static uint64_t shown_ver = ~0ull;
    static uint32_t shown_w = 0, shown_h = 0;
    static bool shown_full = false;
    if (ver == shown_ver && w == shown_w && h == shown_h && full == shown_full) return;
    u32 stride = 0;
    uint32_t* dst = (uint32_t*)framebufferBegin(&g_dev_fb, &stride);
    if (!dst) return;
    const uint32_t dst_w = 1280, dst_h = 720;
    const size_t dst_pitch = stride / sizeof(uint32_t);
    const uint32_t* s = (const uint32_t*)src;
    if (full)
    {
        for (uint32_t y = 0; y < dst_h; ++y)
        {
            const uint32_t sy = y * h / dst_h;
            const uint32_t* srow = s + (size_t)sy * w;
            uint32_t* drow = dst + (size_t)y * dst_pitch;
            for (uint32_t x = 0; x < dst_w; ++x) drow[x] = srow[x * w / dst_w];
        }
    }
    else
    {
        for (uint32_t y = 0; y < dst_h; ++y) memset(dst + (size_t)y * dst_pitch, 0, dst_w * 4);
        for (uint32_t y = 0; y < h && 8 + y < dst_h; ++y)
            memcpy(dst + (size_t)(8 + y) * dst_pitch + 8, s + (size_t)y * w, w * 4);
    }
    framebufferEnd(&g_dev_fb);
    shown_ver = ver;
    shown_w = w;
    shown_h = h;
    shown_full = full;
}
#endif
// the game asked to quit (Exit Game ends in ExitProcess on the game's thread): the process's main thread ends it, the
// same way as closing from HOME, so the applet exit lock is released and hbmenu comes back
bool host_window_request_exit(int code)
{
    if (!g_loop_running) return false;
    int none = -1;
    g_quit_code.compare_exchange_strong(none, code);
    return true;
}
[[noreturn]] void host_window_loop()
{
    g_loop_running = true;
    AppletFocusState focus = appletGetFocusState();
    while (g_quit_code < 0 && appletMainLoop())
    {
        const AppletFocusState f = appletGetFocusState();
        if (f == AppletFocusState_InFocus && focus != AppletFocusState_InFocus)
        {
            reapply_clocks();                        // HOME/dock reset the clocks while we were away; restore them
        }
        focus = f;
        poll_pad();
#ifdef MEGATON_DEV_LAUNCHER_ONLY
        if (g_dev_launcher_only) dev_present_menu();
#endif
        svcSleepThread(5000000);
    }
    int code = g_quit_code < 0 ? 0 : g_quit_code.load();
    fnv_host_log(g_quit_code < 0 ? "[switch] closed from HOME: finishing file writes\n"
                                 : "[switch] the game quit: finishing file writes\n");
    pal_fs_quiesce();                                // waits for a save being put in place; blocks new ones
    host_flush_log();
    perf_log_summary(true);
    write_telemetry_bundle(true);
    rvk_pipeline_cache_save();                       // the compiled pipelines this session earned
    host_profile_flush();                            // a PGO=gen build writes its counters here (no-op otherwise)
    appletUnlockExit();
    _exit(code);                                     // libnx closes its services and returns to hbmenu; no C++
                                                     // destructors while the game's threads still run
}

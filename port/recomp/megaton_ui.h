// Megaton's in-game menu: the little "launcher" that opens over the game with a 2 s hold of Minus. It is drawn by the
// Vulkan renderer (renderer_vk.cpp, menu_blit) into the swapchain as an opaque screen, and it is driven by the raw
// Switch pad bits the console host polls (host_window_switch.cpp). The actions it offers are host callbacks, so this
// file stays free of platform headers.
#pragma once
#include <stdint.h>

enum MegatonUpdateState
{
    MEGATON_UPDATE_IDLE = 0,
    MEGATON_UPDATE_CHECKING,
    MEGATON_UPDATE_AVAILABLE,
    MEGATON_UPDATE_DOWNLOADING,
    MEGATON_UPDATE_INSTALLING,
    MEGATON_UPDATE_DONE,
    MEGATON_UPDATE_UP_TO_DATE,
    MEGATON_UPDATE_ERROR,
};

struct MegatonUpdateInfo
{
    int state = MEGATON_UPDATE_IDLE;
    int progress = 0;                          // 0..100 while downloading / installing
    char latest[48] = {};                      // release tag, e.g. v0.2-alpha
    char message[160] = {};                    // detail for the status/log
};

struct MegatonHost
{
    // megaton.ini, owned by the host
    const char* (*get)(const char* key);
    void (*set)(const char* key, const char* value);
    // actions (the host reports back through megaton_status)
    void (*save_telemetry)();
    void (*screenshot)();
    void (*mark_scene)();                  // a mark in the structured perf log (megaton_perf.h)
    void (*snap_ab)();                     // two debug snapshots 1 s apart from the same viewpoint
    void (*quit)();
    // self-update: one action button and a snapshot of its state
    void (*update_action)();
    void (*update_get)(MegatonUpdateInfo* out);
    // logs: megaton.log and the archived sessions in logs/, in bytes (files), and their cap in MB
    void (*log_info)(uint64_t* current, uint64_t* archived, int* files, uint64_t* cap_mb);
    void (*upload_log)();                 // send the logs to log_upload_url now
    // the version line in the header (build date, title)
    const char* title;
    const char* version;
};

struct MegatonPad
{
    bool up, down, left, right, a, b, x, y, plus, l, r, minus;
};

struct MegatonStats
{
    double fps = 0, frame_ms = 0, gpu_ms = 0;
    double worst_ms = 0;                  // the worst frame since the game started (not a short window)
    double avg_fps = 0, low_1pct = 0;      // fps since the first frame, and the 1% low (fps at the 99th percentile)
    const uint16_t* spark = nullptr;       // the worst frame of each 0.5 s slice, oldest first (renderer memory)
    int spark_n = 0;
    uint32_t spark_max_ms = 0;
    uint32_t draws = 0, width = 1280, height = 720;
    uint64_t heap_free_mb = 0, heap_total_mb = 0, proc_free_mb = 0;
    const char* preset = "";
    uint32_t cpu_mhz = 0, gpu_mhz = 0, emc_mhz = 0;
    uint32_t shaders_total = 0, shaders_compiled = 0, cache_kb = 0;
    bool compiling = false, first_run = false;
};

void megaton_bind(const MegatonHost& host);
// the pad once per poll (the host fills it from HidNpadButton_*)
void megaton_input(const MegatonPad& pad);
bool megaton_open();
// development-only launcher testing: open the menu with no game running and keep it open (gated at build time)
void megaton_launcher_only(bool on);
// a one-line message under the menu (an action's result, a warning)
void megaton_status(const char* text);
void megaton_tick(const MegatonStats& stats);
// BGRA8 pixels (little-endian 0xAARRGGBB words), null when nothing is drawn; *version changes when the picture does.
// fullscreen: the menu covers the screen; the stats overlay is a small panel to blit 1:1 at the top-left.
const uint8_t* megaton_frame(uint32_t* w, uint32_t* h, uint64_t* version, bool* fullscreen);

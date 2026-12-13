// Megaton's in-game menu: the little "launcher" that opens over the game with L + R + D-pad up. It is drawn by the
// Vulkan renderer (renderer_vk.cpp, menu_blit) into the swapchain as an opaque screen, and it is driven by the raw
// Switch pad bits the console host polls (host_window_switch.cpp). The actions it offers are host callbacks, so this
// file stays free of platform headers.
#pragma once
#include <stdint.h>

struct MegatonHost
{
    // megaton.ini, owned by the host
    const char* (*get)(const char* key);
    void (*set)(const char* key, const char* value);
    // actions (the host reports back through megaton_status)
    void (*save_telemetry)();
    void (*screenshot)();
    void (*quit)();
    // the version line in the header (build date, title)
    const char* title;
    const char* version;
};

struct MegatonPad
{
    bool up, down, left, right, a, b, plus, l, r;
};

void megaton_bind(const MegatonHost& host);
// the pad once per poll (the host fills it from HidNpadButton_*)
void megaton_input(const MegatonPad& pad);
bool megaton_open();
// a one-line message under the menu (an action's result, a warning)
void megaton_status(const char* text);
void megaton_tick(double fps, uint32_t width, uint32_t height);
// BGRA8 pixels (little-endian 0xAARRGGBB words), null while the menu is closed; *version changes when the picture does
const uint8_t* megaton_frame(uint32_t* w, uint32_t* h, uint64_t* version);

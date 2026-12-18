// Vulkan renderer for the whole-game recompiler: consumes the Direct3D 9 command ring that pal_d3d9.cpp writes
// (pal_d3d9.h) and draws it with the game's own shaders, translated to SPIR-V by vkd3d-shader when the game creates
// them. The native counterpart of web/recomp/renderer.js; written for desktop Linux first and the Switch 2 next, so
// it needs only Vulkan 1.3 (dynamic rendering, extended dynamic state) and VK_KHR_push_descriptor.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

struct RvkWindow
{
    // instance extensions the window system needs, and a callback that makes the surface (SDL, or the Switch's
    // native window)
    const char* const* instance_extensions;
    uint32_t instance_extension_count;
    VkSurfaceKHR (*create_surface)(VkInstance instance, void* user);
    void* user;
    uint32_t width, height;            // the window's size in pixels
};

// creates the device, swapchain and resources; false (with a log line) if Vulkan is unusable
bool rvk_init(const RvkWindow& win);
// the renderer's loop: consumes the ring until the process ends (run it on a thread of its own)
void rvk_run();
// the window changed size (the swapchain follows at the next present)
void rvk_window_resized(uint32_t width, uint32_t height);
// a movie frame (B G R x) drawn over the game's picture, letterboxed, until the next one; null ends the movie
// (pal_bink.cpp: the game's own movie quads are fixed-function Direct3D, which the renderer does not draw)
void rvk_movie_frame(const uint8_t* bgrx, uint32_t w, uint32_t h);
// the frames-per-second counter in the top-left corner (off by default)
void rvk_show_fps(bool on);
// writes the current back buffer to a PNG at `path` (the in-game menu's screenshot)
void rvk_screenshot(const char* path);
// frames presented so far (the debug snapshot tool numbers by it)
uint64_t rvk_present_count();
// Debug A/B: snapshots the back buffer `gap` and 2*gap frames after `now` (the same viewpoint, so two pictures can be
// compared pixel by pixel - the water mist that seems to jump, for one). Writes frame_NNNN.png next to the log.
void rvk_snap_pair(uint64_t now, uint32_t gap);
// writes the pipeline cache blob to the card (the exit path calls it; safe to call at any time)
void rvk_pipeline_cache_save();
// antialiasing of the finished picture: 0 off, 1 FXAA, 2 FXAA + sharpening (there is no MSAA: the game has none)
void rvk_set_aa(int mode);
// caps the present rate (0 = no cap): a steady 30 is smoother than the 25-45 the game swings through
void rvk_set_fps_limit(int fps);
void rvk_set_present_delay(bool on);    // present the previous frame (one frame of latency, CPU/GPU overlap)

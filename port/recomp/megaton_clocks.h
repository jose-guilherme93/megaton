// The clock caps of each graphics preset, shared by the host (host_window_switch.cpp applies them at start-up) and
// the launcher (megaton_ui.cpp shows them), so the menu always shows what the next start will do.
#pragma once
#include <stdint.h>
#include <string.h>

struct MegatonClockPreset
{
    const char* preset;
    uint32_t cpu_mhz;      // cap; the console's own rate list picks the highest rate at or below it
    uint32_t gpu_mhz;      // 0 = the mode's stock maximum
    uint32_t emc_mhz;      // 0 = the mode's stock maximum
};

// CPU is capped at 1300, not the 1785 boost (measured slower overall). GPU/EMC never go below the mode's stock
// values: the host clamps each cap to the stock rate of handheld/docked.
inline const MegatonClockPreset kMegatonClockPresets[] = {
    {"low", 1020, 0, 0},
    {"medium", 1020, 460, 1600},
    {"high", 1300, 460, 1600},
    {"ultra", 1300, 921, 1600},
};

inline const MegatonClockPreset& megaton_clocks_for(const char* preset)
{
    for (const MegatonClockPreset& p : kMegatonClockPresets)
        if (preset && !strcmp(p.preset, preset)) return p;
    return kMegatonClockPresets[0];          // low, the default
}

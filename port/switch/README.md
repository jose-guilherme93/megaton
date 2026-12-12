# Fallout 3 for the Nintendo Switch 1 (native port)

Fallout 3 recompiled to native ARM64 and running on the Nintendo Switch 1 as a homebrew application, rendered through
Vulkan (Mesa NVK, the loaderless `libvulkan.a` from the `ghcr.io/danfromtico/switch-dev` toolchain image).

It is the same recompiler and platform layer as the [Switch 2 port](../../README.md): the x86 `Fallout3.exe` (1.7.0.3,
Steam GOTY downgraded with the Fallout Anniversary Patcher) is lifted function-by-function and recompiled, the D3D9
calls become Vulkan, and a small host layer on the console drives libnx services, the window, audio and controller.

This port targets **the Switch 1 only** (the Switch 2 port in `port/switch2/` is a separate build).

## Status

Work in progress. The build, the package and the first console runs.

## The console host (`port/recomp/host_posix.cpp`, `port/recomp/host_window_switch.cpp`)

- The 2 GB guest window (the Switch 1 application gets about 3.2 GB; the Switch 2's 4 GB window does not fit) is
  reserved at startup by `__libnx_initheap`, which asks the kernel for the window plus a fixed 512 MB host heap and
  hands everything else to the process budget, where the Vulkan/nvmap allocations draw from.
- The native game thread stack is 128 MB; the rest of the host heap serves file buffers and the renderer.
- Vulkan through the NVK WSI (`VK_NN_vi_surface`, Mesa NVK from the switch-dev image). The renderer already speaks
  Vulkan 1.3 with dynamic rendering and push descriptors, which the NVK driver declares.
- The window is the handheld screen: 1280x720, 60 Hz. The Switch 2's 120 Hz path is not used.
- The CPU clock is raised to the highest the device accepts (1785 MHz on the Switch 1).
- The graphics preset is `medium` by default (see `fo3_settings.ini`).

## Build

```bash
python3 tools/recomp.py --exe ../Fallout3_1703.exe --shards 64      # the lifted shards
python3 tools/gen_import_table.py --exe ../Fallout3_1703.exe
python3 tools/gen_com_tables.py
python3 tools/gen_d3d9_caps.py
sh tools/switch/build.sh port/switch/fo3 make -j6                   # the NRO (port/switch/fo3/fo3.nro)
sh tools/switch/build_vkd3d.sh                                    # the vkd3d-shader translator
```

The first build compiles 64 shards plus the platform layer and takes a while; keep `-j6`.

## Package: the NSP

`tools/switch/make_nsp.sh` builds the installable NSP from the NRO build:

```bash
sh tools/switch/build_hacbrewpack.sh      # once: hacBrewPack into local/tools/hacbrewpack
sh tools/switch/make_nsp.sh               # -> dist/fo3.nsp  (title id 0x0100000000ff3000)
```

The NSP holds the application (exefs: `main` + `main.npdm`) and its control data (control.nacp + icon); the game files
are not inside it and stay on the SD card at `sdmc:/switch/fo3/`.

## Install and run

1. Stage the game files (from the Steam GOTY copy + the patched `Fallout3_1703.exe`) into `sdmc:/switch/fo3/`:

   ```
   sh tools/switch/stage_sd.sh /mnt/sd/switch/fo3
   ```

   ```
   sdmc:/switch/fo3/fo3.nro
   sdmc:/switch/fo3/Fallout3.exe        (the patched 1.7.0.3)
   sdmc:/switch/fo3/Fallout_default.ini
   sdmc:/switch/fo3/Data/...
   ```

2. Install `fo3.nsp` with your usual Homebrew NSP installer (Goldleaf/DBI + sigpatches; the NSP is signed with the
   Acid key, and an unsigned/hbmenu-made NRO still needs the sigpatch for the home menu).

3. Start the game from the home menu, or hbmenu.

4. The game writes `sdmc:/switch/fo3/fo3.log` (start-up, per-function profiler, crash tail), `fo3_hang.log`, and
   `fo3_settings.ini` is created on first start.

## Files

- `port/switch/fo3/` - the build (Makefile with `FNV_GUEST_WINDOW_MB=2048`, `-D__SWITCH__`, Cortex-A57).
- `port/switch/fo3/npdm.json` - the application descriptor (permissions; full filesystem and service access).
- `port/recomp/host_posix.cpp` - the console host (heap/window).
- `port/recomp/host_window_switch.cpp` - window/audio/controller/CPU clock.
- `port/recomp/renderer_vk.cpp` - D3D9 -> Vulkan.
- `tools/switch/` - containers, scripts: `build.sh`, `build_vkd3d.sh`, `make_nsp.sh`, `build_hacbrewpack.sh`, `stage_sd.sh`.

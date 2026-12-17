# Megaton — port state, decisions and field notes

This is the working memory of the Switch 1 port: what exists, why, what was measured, what broke and what is next.
It is written for whoever continues the work (including future me). Numbers here were measured on hardware, not guessed.

---

## 0. Where the port stands (2026-12-14)

**Playable at a locked 30 fps.** Boot → main menu → character creation → Vault 101 → Capital Wasteland, quests, combat,
dialogue, death and reload, and saves from both the PC and the port. Fresh installs default to **`graphics=low` and
`fps_limit=30`** (33 ms frames) at stock clocks (1020/384/1331); `high` also works, and maximum clocks
(1785/921/1600) reach **60 fps in interiors and light exteriors**, 30–50 in heavy urban cells. FXAA antialiasing, a
pipeline/shader cache, an in-game launcher with **self-update from GitHub releases**, and telemetry are in.

**What is not known yet:** that the *whole* game is crash-free. The far corners of the map and the five DLC areas have
not each been played end to end. Slow SD streaming and autosaves can still cause short hitches (see section 10);
`[perf]` now logs the max frame time and counts over 40/60 ms to track them. A crash report or telemetry bundle from
anywhere is the useful next contribution.

## 1. Goal and constraints

- **Target:** Fallout 3 (PC 1.7.0.3, patched with the Anniversary Patcher) running **natively on the Nintendo Switch 1**
  as an installable NSP, with the user's own game files on the SD card.
- **Not emulation:** the x86 executable is lifted function by function and recompiled to AArch64, with a platform layer
  standing in for Windows (kernel, files, DirectSound, DirectInput, COM) and a Vulkan renderer for D3D9.
- **Hardware reality:** the Switch 1 application budget is **3285 MB** (measured with `svcGetInfo`), of which the
  process reserves its whole heap up front (`svcSetHeapSize`). The CPU is a 4× Cortex-A57, stock handheld clocks
  **1020 MHz CPU / 384 MHz GPU / 1331 MHz EMC**. The 1785 MHz CPU rate is the console's boost, and using it *reduces*
  overall performance because the power budget then starves GPU/memory.
- **The user's targets, in order:** stable frame time without stutters, then 30 locked, then as close to 60 as the
  hardware allows. 60 fps at 1020 MHz in the open world is not physically reachable with this engine; the honest goal is
  30 steady in heavy scenes and 60 in light ones.

## 2. Repo, remotes, release

- Repository: `jose-guilherme93/megaton` (independent, not a fork; history starts from `Bugel/fo3Ounce` upstream).
- `origin` = the GitHub repo above, `upstream` = `https://github.com/Bugel/fo3Ounce` (Switch 2 base port).
- Release `v0.2-alpha` carries `fo3.nsp` (title ID `0100000000ff3000`); `v0.1-alpha` was the first public alpha.
- Self-update: on boot the launcher checks `releases/latest` and compares its `tag_name` with the build's
  `VERSION_TAG` (`port/switch/fo3/Makefile`, default `v0.2-alpha`; **bump it in each release**). `fo3.nsp` is
  downloaded to `sdmc:/switch/megaton/update/` and installed over the running title through NCM/NS (same SD
  storage, CNMT decrypted with the console keys via `spl`, no ticket needed for the homebrew NSP); then reboots.
  The old version's NCAs are removed after the new record is committed. The checker waits for `nifm` internet status
  (6 s on boot, no wait on manual retry), logs offline explicitly but shows nothing in the launcher (a banner appears only for an available, installing or
  installed update), never logs while holding its UI mutex, and the
  launcher retries once when opened after a failed boot check. Requires Wi-Fi and the NSP on the SD card.
- PlayPorted (`playported.com/ports/3692-fallout-3/`) indexed the repo automatically (it crawls GitHub topics/releases);
  nobody submitted it. The listing can be claimed with GitHub login to fix its "Not playable yet" status.

## 3. Layout of the port

```
port/recomp/
  fnv_recomp.h, fnv_recomp_rt.cpp, fnv_intrinsics.cpp   portable runtime: dispatch table, guest helpers
  host_posix.cpp        the Switch host: guest window, VirtualAlloc, threads, log, fault reports, profile flush
  host_window_switch.cpp the console: surface, audio, pad, clocks, settings store, menu actions, telemetry
  megaton_ui.*          the in-game menu and stats panel (drawn with a 5x7 font, blitted by the renderer)
  megaton_updater.*     self-update: GitHub latest-release check (libcurl), NSP download, NCM/NS install, reboot
  pal_kernel.cpp        Win32 kernel + files + threads + sync primitives
  pal_fs_std.cpp        stdio file backend used by pal_kernel (case-insensitive cache, saves, 512 KB .bsa read-ahead)
  pal_d3d9.cpp          D3D9 -> command ring, textures/buffers/shaders/state
  renderer_vk.cpp       Vulkan renderer: consumes the ring, translates shaders with vkd3d-shader, draws
  pal_dsound.cpp, pal_user.cpp, pal_input.cpp, pal_start.cpp, pal_bink.cpp, pal_d3dx.cpp, pal_dshow.cpp
  fo3_memmgr.cpp        the game's MemoryManager (0x86b930/0x86ba60/0x86b8c0) -> our allocator (slabs)
  fo3_bsadbg.cpp        archive diagnostics behind FNV_BSADBG=1
  guest_heap.cpp        allocator for the guest window (pages + variable blocks)
port/switch/fo3/        Switch 1 build: Makefile, npdm.json, icon, nacp/npdm
tools/recomp.py         the recompiler (generates out/recomp/recomp_NN.cpp from Fallout3.exe)
tools/switch/           build.sh (container), build_vkd3d.sh, build_hacbrewpack.sh, make_nsp.sh, stage_sd.sh, pgo.sh
```

The lifted shards (`out/recomp/*.cpp`) are generated, git-ignored and rebuilt from the user's executable. The PAL homes
the host functions; `tools/recomp.py`'s `NATIVE_FUNCS` lists the guest functions we replace (the MemoryManager trio and
the archive diagnostics).

## 4. Memory model (the most fragile part — read this first)

The process must reserve **one** heap at boot; nothing can grow later. Current split (Makefile variables):

| Piece | Size | Notes |
|---|---|---|
| Guest window | **2176 MB** (`WINDOW_MB`) | the 32-bit guest address space; passed to `svcSetHeapSize` first |
| Host heap | **992 MB** (`HOST_MB`) | what newlib gets: the 128 MB game-thread stack, Mesa/NVK state, file buffers |
| Total heap | 3168 MB | of the 3285 MB budget; ~105 MB stays for nvmap/GPU and the loader |

Inside the window (guest addresses):

| Range | Use |
|---|---|
| `0x00000000-0x0000ffff` | no access (null guard) |
| `0x00400000-0x0136c000` | the mapped Fallout3.exe |
| `0x01600000-0x10000000` | guest heap (low, 234 MB) |
| `0x10000000-0x30000000` | fixed-address area: the game's own `VirtualAlloc` reservations (it reserves up to `0x2f000000`) |
| `0x30000000-<window-16MB>` | guest heap (high, ~1392 MB) |
| `0xf0000000-0xffffffff` | host-function dispatch keys (never dereferenced) |

Guest heap total ≈ **1626 MB**. The game's `MemoryManager` (all small game objects) lives here, as do D3D9 texture CPU
copies and buffers. Observed peaks: ~1590 MB used during a death/menu load.

**Allocator (`fo3_memmgr.cpp`):** the game's allocator is replaced (crash-free compared to the original). Blocks up to
1 KB come from **64 KB slabs per size class** (16-byte header, lock-free free lists); bigger blocks use a 32-byte header.
`mem_guard=1` enables the old use-after-free detector (32-byte headers, trap fill, 32 MB quarantine, allocation-site
stack scans) — useful for debugging, costs several percent of CPU, so it is **off by default**.

A small block identifies itself with four consistent words (32-bit magic before the payload, live/dead tag, size ≤ 1 KB,
class matching the size). An earlier 16-bit magic matched foreign blocks under load and corrupted the heap — do not
weaken this check.

**PAL memory:** textures hold a CPU copy in the guest heap for Lock/Unlock (`PAL_MEM_TEX`, ~145 MB typical), plus vertex
and index buffers (~25 MB), sound and vorbis. When an allocation fails, `fnv_evict_hook` lets `pal_d3d9` drop the CPU
copies of static, already-uploaded textures and retries (`evict_textures`). In practice the game's own blocks are the
consumer, not the textures.

**Lessons learned the hard way:**

- Reserving less than ~900 MB for the host heap starves the game's thread stacks and Mesa → black screen with audio.
- Requesting every byte the kernel accepts leaves nvmap with nothing → texture creation fails at load.
- The guest heap ran out during the DLC master load (DLC masters add a lot) with 2048 MB window; 2176 MB + the fixed-area
  reduction fixed it. "Largest run 0 MB" with tens of MB free means fragmentation, not just exhaustion.
- 6.5M small blocks (a death/menu load) with 32-byte headers is what forced the slab allocator.

## 5. Clocks

`host_window_switch.cpp` opens `clkrst` sessions for **CPU (PcvModuleId_CpuBus)**, **GPU (PcvModuleId_Gpu)** and
**EMC (PcvModuleId_Emc)**. Since 2026-12-17 the **graphics preset decides the clock profile** (the manual
`cpu_mhz`/`gpu_mhz`/`emc_mhz` keys and the launcher's Clock profile item are gone):

| Preset | CPU | GPU | EMC |
|---|---|---|---|
| low, medium | 1020 MHz | stock: 384 handheld / 768 docked | stock: 1331 / 1600 |
| high, ultra | 1020 MHz | boost: 921 asked (844 on this unit) | 1600 |

The CPU stays at its stock 1020 MHz in every preset: the 1785 MHz boost was measured to lower the frame rate (it takes
power from GPU and memory), and the GPU is idle in the heavy CPU-bound scenes, so only the heaviest presets pay for the
GPU/EMC boost. The clocks are re-applied after HOME/dock. Not yet tested on hardware in this form.

## 6. Menu, overlays, telemetry, logs

- **In-game menu (launcher):** `L + R + D-pad up` opens it. It is styled as a green Pip-Boy/CRT terminal (rounded dark
  bezel with corner screws, glass border, phosphor glow, scanlines, faint grille/vignette applied only on redraw) and
  has three tabs switched with **L / R**:
  - **GAME:** Resume game, **Update NSP** (GitHub release check, update banner, download + NCM/NS install + reboot),
    Quit (double press).
  - **GRAPHICS:** Graphics preset (low/medium/high/ultra, next start), Frame limit (off/30/60, default 30), Antialiasing
    (off/FXAA/FXAA+sharp).
  - **PERF:** extra reductions on top of the preset, applied at the next start (`perf_*` keys): Shadows off, Grass off,
    Decals off, Water off, Short LOD, Near actors. They are prepended to the INI overrides (the first match wins).
    HDR is always off (the Switch has no HDR display, and its FP16 render targets cost 7 MB each at 720p).
  - **TELEMETRY:** Stats overlay (master checkbox + expandable nested child toggles: FPS, Frame time, GPU time, Memory,
    Clocks, Shaders, Display), Take screenshot, Mark scene (a point in the structured perf log), Save telemetry,
    Log size (the running log and the archived sessions against their cap).
  Child toggles live in `stats_fps` ... `stats_display`; stats collapse when `stats=0` and the overlay panel draws only
  the enabled fields. The old **Skip intro** item and FPS counter item are gone from the menu (legacy `intro` /
  `show_fps` keys still work in INI). While open the game receives neutral pad input. The 2026-12-15 redesign was
  previewed offline and smoke-tested in Eden's software-framebuffer dev mode, **not yet tested on real Switch 1
  hardware**.
- **Antialiasing:** the game asks D3D9 for no multisampling, so its edges are hard. The renderer runs **FXAA** as one
  fullscreen pass on the finished picture (`port/recomp/shaders/fxaa.frag`, compiled to SPIR-V by
  `port/recomp/shaders/gen_spv.py` into `fxaa_spv.h`), drawn straight into the swapchain before the menu and stats are
  composited. MSAA was rejected: it means making every one of the game's render targets multisampled and resolving
  them, a rewrite of the attachment path plus a large bandwidth cost. `fxaa+` adds a 4-neighbour unsharp mask to give
  back the detail the filter blurs.
- **Stats panel** (`stats=1`): each enabled field is one row, toggled from Telemetry > Stats overlay: fps, average fps,
  **1% low**, frame time, **worst frame of the session** (never reset), a frame-time graph (the worst frame of each
  0.5 s slice, the 30 fps budget dotted, yellow over 33 ms, red over 60), GPU ms, draws, guest/process memory, resolution + preset, the three clocks, and
  shader-cache state (`COMPILING SHADER`, `SHADERS n COMPILED / m PIPELINES`, `FIRST RUN` when the cache folder was empty
  at boot). Fields are controlled by `stats_fps`, `stats_frame`, `stats_gpu`, `stats_mem`, `stats_clocks`,
  `stats_shaders`, and `stats_display` (all default 1); with every field off the panel shows `STATS: NO FIELDS SELECTED`.
- **Shader cache:** `sdmc:/switch/megaton/mesa-cache/`. Two layers, both persistent on the card:
  1. Mesa's own disk cache, which on this driver is a **Fossilize database** (`mesa_shader_cache_sf/nvk_XXXX/foz_cache.foz`,
     header `FOSSILIZEDB`) — the same format Steam Deck's shader pre-caching uses. It holds the translated shaders.
  2. `megaton.pcache`: our own `vkGetPipelineCacheData` blob, loaded in `vkCreatePipelineCache` and rewritten at exit
     (and every two minutes of play if new pipelines appeared). This is the Vulkan equivalent of the "precompiled
     shaders" file a native game ships: the driver hands back compiled pipelines instead of compiling them.

  The game reaches ~960 D3D9 shaders / ~700 translated variants / ~1072 VkPipelines in a long session, and it keeps
  creating them while you play (3 at the main menu, 241 by the vault, 798 by Megaton, 1072 after hours), so a new
  area or material can still compile once. Deleting the folder forces a full recompile; copying `megaton.pcache`
  between installs of the same game data and driver build skips it (the only "precompile" that exists: the blob is
  built from the player's own assets, so it cannot ship with the port).
- **Files next to the game:** `megaton.log` (main log, flushed every frame with `crash_log=on`), `logs/` (each start
  moves the previous log, and its hang dump, here as `session-<date>-<time>.log`; the folder is capped by
  `log_max_files`/`log_max_mb`, 3 files and 40 MB by default, oldest deleted first), `megaton_hang.log`
  (watchdog: stack of every thread when no frame for 8 s), `megaton.ini` (settings), `fnv_prof.txt` (per-function
  counts when built with FNV_PROFILE_STACK), `telemetry/<date>/` (report + settings + log, written automatically at exit),
  `screenshots/`, `docs/My Games/Fallout3/Saves/` (the game's saves).
- **Telemetry:** the menu item writes only the small report (copying the open log from there froze the game once); the
  full bundle with the log is written at exit, after the file system is quiesced.

## 7. Settings reference (`megaton.ini`, created with defaults on first start)

| Key | Default | Meaning |
|---|---|---|
| `show_fps` | 0 | the old 3×5 fps counter in the corner; only while `stats=1` |
| `profile` | 0 | 1 = per-function profiler every 10 s (costs a few percent) |
| `perf_log` | 1 | structured `perf.jsonl` (`megaton_perf.cpp`): 1 every 5 s (default), 2 every 1 s, 0 off; marks from the launcher split it into benchmark segments. Read by `tools/perf_report.py`, compared by `tools/perf_compare.py` |
| `graphics` | low | low/medium/high/ultra: INI overrides (shadows, LOD, decals, water) and the clock profile. Do **not** change texture quality |
| `frames_ahead` | 2 | frames the game may prepare ahead (2 smoother, 1 less latency) |
| `threads` | 1 | the game's own threaded AI/particles/blood/morpher/temp effects |
| `barriers` | all | GPU pipeline barriers: `all` (safe) or `fine` (scoped, faster; once caused a hang — test alone) |
| `layouts` | general | image layouts: `general` (safe) or `optimal` (compressed; same caution) |
| `crash_log` | on | flush the log every frame so a crash keeps its tail |
| `stats` | 0 | master stats overlay (Telemetry > Stats overlay) |
| `stats_fps` | 1 | show FPS line (requires `stats=1`) |
| `stats_frame` | 1 | show frame time / worst frame (requires `stats=1`) |
| `stats_gpu` | 1 | show GPU time / draws (requires `stats=1`) |
| `stats_mem` | 1 | show guest heap / process memory (requires `stats=1`) |
| `stats_clocks` | 1 | show CPU/GPU/EMC clocks (requires `stats=1`) |
| `stats_shaders` | 1 | show pipeline/shader cache info (requires `stats=1`) |
| `stats_display` | 1 | show resolution / preset (requires `stats=1`) |
| `mem_guard` | 0 | the allocator's use-after-free detector |
| `fps_limit` | 30 | 0/30/60 present-rate cap (default 30; absolute deadline, 1 ms sleeps and a short final spin) |
| `aa` | fxaa | off / fxaa / fxaa+: antialiasing of the finished picture (the game has none) |
| `intro` | 1 | legacy INI key: 1 skips the intro movie and starts at the main menu, 0 plays it. Not shown in the launcher |
| `log_max_mb` | 40 | size cap of the `logs/` archive (oldest sessions deleted first; the newest is always kept) |
| `log_max_files` | 3 | file cap of the same archive |

The clocks are no longer INI keys: the `graphics` preset picks them (section 5).


Environment switches: `FNV_BSADBG=1` (per-read archive traces), `FNV_MEMMGR_OFF=1` (the game's own allocator),
`FNV_MEM_GUARD=1`, `FNV_SNAP`, `FNV_PROFILE_STACK`, `FNV_FIRST_RUN` (set by the host), `MESA_SHADER_CACHE_*`.

## 8. Build and install

```sh
sh tools/switch/build.sh port/switch/fo3 make -j6            # shards + port -> fo3.elf/nro (container, ~20 min cold)
sh tools/switch/build.sh port/switch/fo3 make fo3.nso
sh tools/switch/make_nsp.sh                                 # -> dist/fo3.nsp (needs local/tools/hacbrewpack + keys)
```

Make variables: `WINDOW_MB`, `HOST_MB`, `TSO` (0 default, 1 = x86 store-order emulation with release stores),
`PGO=gen|use` (see below), `OPT` (-O3).

### Launcher-only dev smoke test (not hardware validation)

`DEV_LAUNCHER_ONLY=1` adds a compile-time developer path that boots straight into the launcher with **no game files**.
Both the build flag and the runtime marker `sdmc:/switch/megaton/dev_launcher_only` are required, and the marker is
ignored when `Fallout3.exe` exists. Release builds (`DEV_LAUNCHER_ONLY=0`, the default) compile the whole path out and
ignore the marker:

```sh
sh tools/switch/build.sh port/switch/fo3 make -j6 DEV_LAUNCHER_ONLY=1
sh tools/switch/build.sh port/switch/fo3 make fo3.nso DEV_LAUNCHER_ONLY=1
sh tools/switch/make_nsp.sh                 # keep the dev NSP in local/dev/, never as a release
touch sdmc:/switch/megaton/dev_launcher_only
```

In this mode the launcher is drawn into a libnx CPU framebuffer (1280x720) instead of Vulkan, the game thread never
starts, boost clocks are skipped, and Resume/B/close actions explain that the menu stays open. That lets emulators
smoke-test the launcher UI, pad navigation, settings writes, update check, Save telemetry and Quit without game data.
Eden v0.2.1 (`eden-cli -g <nsp>` on a real X display, with synthesized firmware and the emulator's own `prod.keys`)
booted the dev NSP with no `Fallout3.exe`/`Data/`; its host process **SIGSEGV'd when the guest NVK path called
NVDRV/nvmap**, so the software framebuffer avoids Vulkan in dev mode. On 2026-12-15 the redesigned dev NSP (three
tabs, Pip-Boy bezel/CRT filter, Stats overlay dropdown with per-field child toggles) was smoke-tested there: `L`/`R`
tab switching, dropdown expansion, child toggles persisted to `megaton.ini`, the shortened stats overlay after closing,
Save telemetry, the update banner, and double-A Quit/exit telemetry all worked; the release build's `fo3.nro` was
checked to contain none of the dev-launcher strings. This path is a UI smoke test only: clocks, audio and game boot
still require the hardware test matrix. Not tested on real Switch 1 hardware as of 2026-12-15.

### Emulator headless boot with game data (dev only, no Vulkan)

With the game files staged in `sdmc:/switch/megaton/`, Eden v0.2.1 still cannot run the release Vulkan path: the
release NSP boots `megaton.log` through `[switch] window: initializing Vulkan`, `[vk] init: creating instance`,
surface creation, one physical device (NVIDIA Tegra X1 / NVK GM20B), features/formats/device-extension queries, then
Eden's host `GPU` thread takes a SIGSEGV inside `eden-cli` during `rvk_init` (the next call in the code is
`vkCreateDevice`). Before the eager-engine bindings described below, the release build had no workaround for that
emulator crash.

For game-log work there is a compile-time-gated (`DEV_LAUNCHER_ONLY=1`) marker `sdmc:/switch/megaton/emu_headless`: it
skips `host_window_open()`/NVK, applies `megaton.ini` and initializes the menu/update host, keeps the D3D9 command ring
disabled (draw commands are dropped, no visible image, audio device thread not opened) and starts the game thread.
On 2026-12-15 Eden v0.2.1 with the GOTY files staged (patched `Fallout3.exe` SHA-256 `03cf5ada...`) ran this headless dev
NSP to **`[posix] 35.4 s: main menu`** with the default settings (`graphics=medium`, `fps_limit=30`, `aa=fxaa`,
`intro=1`). The log showed entry mapping, `plugins.txt written (87 bytes, 6 plugins)`, all BSAs opening,
`CreateDevice: 1280x720`, `MainTitle.mp3` header decoded, `[d3d9] frame 1 presented`, and more than 13,000 frames
presented in the main-menu loop with no `aborted`, allocation failure or hang (evidence kept at
`/tmp/opencode/megaton_emu_headless_main_menu.log`, not committed). Release builds (`DEV_LAUNCHER_ONLY=0`) compile the
marker path out and ignore it; that was checked by booting the release NSP with the marker present (it still took the
NVK path and hit the Eden crash). This is CPU-emulated game logic only: no renderer pixels, no GPU path and no
hardware validation.

### NVK eager engine bindings: Eden reaches the first rendered frame (not yet playable)

The crash above is an unbound-subchannel bug: Eden's `DmaPusher::CallMethod` dereferences `subchannels[0] == nullptr`
on method `0x4A2` because NVK relies on the 3D engine being bound before its first pushbuffer. Newer mesa-switch
patches (`0005`/`0006` from `fear-nx`) prepend `SET_OBJECT` commands; the port now does the same without rebuilding
`libvulkan.a`, by wrapping `nvGpuChannelCreate`/`nvGpuChannelAppendEntry` (`--wrap` in the Makefile, host_window_switch.cpp),
allocating one 4 KB nvmap bind page mapped into NVK's `NvAddressSpace`, and appending one 10-word GPFIFO entry on each
channel's first submit. It binds subchannels 0..4: 3D `0xB197`, compute `0xB1C0`, M2MF `0xA140`, 2D `0x902D`, copy
`0xB0B5`.

With the release NSP and GOTY files staged in Eden v0.2.1, this gets well past the previous crash: NVK creates the
device and 1280x720 swapchain, the renderer/audio (48 kHz stereo) and game threads start, D3D9 creates its 1280x720
device, FXAA passes are created, `[music] MainTitle.mp3` starts, and `[vk] first frame presented at 11.3 s` reports
8 draws, 9 passes, 134 copies, 3 pipelines, 960 shaders, 2 variants and 128 MB device memory. Audio output began playing.

The game then stalls after frame 1 (FPS 0) while Eden's Maxwell GPU emulation floods critical errors: 16,114×
`Invalid insn 0x0000000000000000` (`shader_recompiler/frontend/maxwell/decode.cpp:49`), 100× `Macro JIT: invalid
parameter access` (`macro.cpp:1250`), `Instruction IMUL (cbuf) is not implemented` in a compute pipeline, plus
`maxwell_3d.cpp` `buffer_address != 0` / `const_buffer.offset <= size` asserts and a few fixed-pipeline/shader-env
asserts. Evidence: `local/dev/eden_nvk_first_frame_errors.log` (3.5 MB, ignored) and
`local/dev/megaton_nvk_first_frame.log`; logs left uncommitted. Next work is on Eden's Maxwell decode/macro/compute
support (or avoiding the NVK paths that trigger them); hardware testing is still outstanding.

Install over DBI's MTP:

```sh
export XDG_RUNTIME_DIR=/run/user/1000
kioclient cp file:///.../dist/fo3.nsp "mtp:/DBI MTP Responder/5: Instalação no cartão SD/0100000000ff3000.nsp"
```

Game files (`Fallout3.exe`, `Data/`, INIs, NRO) go to `sdmc:/switch/megaton/` with `tools/switch/stage_sd.sh`
(it verifies every file byte for byte over MTP or a mounted card).

**DBI MTP quirks (cost us hours):**

- It **refuses to overwrite** an existing file: delete first, then copy.
- The install folder consumes the NSP and installs it; the folder looks empty afterwards.
- Big writes can truncate silently (we found a `.bsa` identical for 385 MB and garbage after). Always read back and
  compare; `stage_sd.sh` does.
- The console must be in DBI's MTP responder; otherwise it enumerates as `057e:2000` and every path fails.

## 9. Measurement playbook

1. `stats=1`, play the scene, read the panel: frame time vs GPU ms tells CPU- or GPU-bound; `WORST` catches hitches.
2. `profile=1` for a session → `megaton.log` gets `[prof] innermost call: ...` (top guest addresses with %). Map the
   addresses with `f3_decomp` (`grep` the address in `src/`) to name the hot function.
3. `[perf]` lines every 5 s: renderer waits for the game %, GPU busy ms, platform-layer %, Present stalls.
4. `perf_log=1` for a session → `perf.jsonl` next to the log (one JSON object per 5 s: fps, frame-time p50/p95/p99,
   where the time went, GPU ms, heaps). Press **Mark scene** in the launcher at the start of each scene you want
   measured; the bundle's report is then `python3 tools/perf_report.py <telemetry dir>`. Two runs of the same route
   (one build or setting apart) are compared with `python3 tools/perf_compare.py A/ B/`. Measure with `fps_limit=0`
   to see CPU headroom, then confirm at the fps limit you actually use.
4. Crash → the tail of `megaton.log` has the fault, guest registers, stack return addresses; `megaton_hang.log` when it
   is a hang. `telemetry/<date>/` bundles both with settings.

## 10. Performance: what we know

Measured (handheld clocks, 1020/384/1331):

| Scene | fps | Notes |
|---|---|---|
| Closed interiors | 60 (capped) | light scene |
| Open world, graphics=low | 47–50 | ~21 ms; CPU-bound, GPU ~9–13 ms |
| Megaton saloon (NPCs) | ~25 at ultra, ~30 at medium | AI + lights + shadows |
| graphics=ultra, open world | ~30 with dips to 25 | ultra adds ~17 ms of CPU (shadows/LOD/water/decals) |
| graphics=medium, `fps_limit=30`, open world | **30 locked (33 ms)** | fresh-install default; GPU busy 13–17 ms; renderer mostly waits for the game |

The renderer waits for the game 80–90 % of the time: **the wall is the recompiled x86 on one A57 core**, not the GPU.
The platform layer is ~10 % of the frame; the rest is the game's own code (scene graph, culling, animation, AI, draw
setup).

Levers already applied: `-O3`, `TSO=0` (plain stores instead of release stores; the FNV port crashed with this, FO3 has
been stable so far), `mem_guard=0`, profiler off, more of the game's threaded subsystems, pipeline + Mesa shader cache,
frame limit.

Levers tried and rejected/failed:

- **PGO on device:** three instrumented builds (~160 MB, counters in `.bss`) died right after the guest window was
  mapped, with no fault, no hang and no exception. Instrumenting only the shards did not help. The pipeline
  (`PGO=gen/use`, `tools/switch/pgo.sh`, `host_profile_flush`) is in the tree for a future attempt with a smaller
  instrumentation set; do not spend another evening on it without a serial log.
- **`barriers=fine` / `layouts=optimal` as defaults:** produced a hang after the first presented frame with the game
  waiting forever on the D3D start-up thread. Kept as per-run options.

Remaining levers, in order of expected value:

1. **Dead-flag elimination in the recompiler** (10–20 %): every lifted `ADD/SUB` computes ZF/SF/CF/OF/PF even when the
   next instructions never read them. **Implemented (2026-12-16):** `tools/flag_liveness.py` does a backward liveness
   over each lifted function's control flow (fallthrough, labels, `goto`, flag-conditioned jumps, calls, returns; tail
   jumps keep every flag; function entry is all-live) and rewrites `ADDF/SUBF/LOGICF` to the `_M` variants in
   `port/runtime/fnv_lift_ops.h` with only the flags some later instruction can read. Conservative by design: lines
   with two macros, `inc/dec` (CF saved and restored), and macros written conditionally inside an `if`/`while` of the
   line (a shift by CL, a `rep` string op) are left or kept fully live. On the 64 shards of the current lift it rewrites
   **415k macros**, about half of them needing no flag at all. It runs as `tools/recomp.py --flag-liveness` (opt-in
   until the hardware A/B), and `tools/flag_liveness.py --selftest` covers the tricky cases. First hardware attempt
   (2026-12-16) hung at boot inside the CRT (`0x00c0...`): the pass now skips the CRT range, like
   `callee_saved_pass`, and bails out of any function with a jump it cannot follow. Not retested on hardware yet.
2. **Native replacements for the hottest guest functions** (the FNV port's approach; `native_math.cpp` exists upstream):
   needs a profile run, then reimplement the top function(s) in C++ and compare with `FNV_NATIVE_CHECK`.
3. **Graphics preset policy:** 60 in the open world is only plausible at low/medium. **2026-12-17:** low is the default
   now; ultra stays an explicit choice.
4. GPU-side: the pipeline cache already removes compile hitches; the GPU is below 16 ms at low/medium.

## 11. Fixed bugs and their causes (chronological, for context)

| Symptom | Cause | Fix |
|---|---|---|
| Purple textures, absurd texture sizes, OOM | `.bsa` files truncated on the SD (identical to 385 MB, garbage after) | re-copy and verify byte for byte |
| Boot hangs with audio only | 512 MB host heap starved the game thread's 128 MB stack and its worker stacks | keep ~1 GB host heap |
| Every game thread "SPAWN FAILED" / black screen | `start_thread` only retried sizes ≥ 8 MB after we asked for 2–4 MB | retry down to 1 MB |
| Overlay toggle crashed the game | one `VkImage` reused for the 960×540 menu and the 480×126 panel; recreation destroyed an image in flight | separate surfaces + deferred destruction |
| `std::bad_alloc` in the wasteland | host heap at 896 MB with Mesa filling it | 992 MB, window 2176 MB |
| `std::bad_alloc` on a long `graphics=high` session (2026-12-14) | 16 MB stacks for host-only threads, finished game-thread stacks never joined/freed, and unbounded `VkPipeline` objects in Mesa (~0.2-0.3 MB each) filled the 992 MB host heap | host threads sized 1-4 MB (`watch_boot`/`hang`/`stall`/audio 1 MB, mixer 2 MB, renderer 4 MB); completed thread stacks joined and freed by `watch_boot`; LRU pipeline eviction at 900/850 MB with deferred destruction; bad_alloc now logs host heap use |
| Freeze/crash on death | guest heap exhausted by 6.5M tiny blocks with 32-byte headers, fragmented to "largest run 0 MB" | size-class slab allocator |
| 3.8 s hitch when a load asks for files (`GetFileAttributesA`) | the case-insensitive path resolution ran a stat per path component on the SD card for every request, and the same paths are asked over and over | resolved-path cache (`pal_fs_std.cpp`), dropped whenever a write/remove/rename bumps the file-change counter |
| 2–4 fps in River City, pipelines created without end | the host-heap eviction valve evicted pipelines on every creation: the heap had crossed 900 MB when NVK allocated one more 64 MB device-memory block, and the first sweep freed 1 MB for 829 pipelines. As the heap never fell, the cache was emptied every time and every draw rebuilt its pipeline (~400/s) | a sweep keeps a floor, takes at most a quarter, runs every 600 frames, and stops the valve after two sweeps that did not lower the heap; a hard cap of 4096 entries; cached/evicted counters in the `[vk]` frame line |
| Crash walking a known area | slab blocks identified by 16-bit magic + tag; a foreign block matched | four-way consistency check |
| RenderingInfo.txt `w+b` fails with EIO | unknown; the file is diagnostic only | open issue |
| Menu Save telemetry / Screenshot / Quit froze the launcher | host callbacks called `megaton_status()`/host code while `megaton_input()` held a non-recursive `g_mx` mutex | changed `g_mx` to `std::recursive_mutex` (found in Eden dev-launcher smoke test, not yet hardware-tested) |

## 12. Freezes: what the stall watch measured

The music player was the biggest one: `mpg123_scan` walks the whole file to build an exact length and seek table, and it
ran on the game's thread. Every music change froze the game 2–3 s (`[stall] ... IMediaControl::Run`, right next to
`[music] Data/Music/...mp3`). Most tracks carry a VBR/Xing header that gives the same length from the first pages, so the
scan now only happens when there is no header, and the load time is logged (`(header, 3 ms)`).

Slow archive reads, for reference (a 4.8 MB read of Textures.bsa is 61 ms: the card is not the problem):

```
[fs] slow read DATA/Fallout - Textures.bsa @189450c want 4816896 got 4816896: 65 ms
```

And one 7.8 s stall in the game's own code (`no platform call`) whose return addresses are now printed, to map with
f3_decomp.

## 12x. Async save writes (2026-12-16)

The worst hitches of a Rivet City session are autosaves: `autosave.fos.tmp` written in dozens of 100-200 ms calls
on the game's main thread, six frames over 1 s (up to 4 s) in one session. `pal_fs_std.cpp` now buffers the writes of
files under `Saves/` and one worker thread puts them on the card in 256 KB chunks while the game runs; close waits for
it and writes what is left itself before `fflush`/`fclose`. Any failure (no worker, no memory, a write error, or a
seek/read/tell with data pending) drains the buffer in order on the calling thread and returns to the plain write: the
worst case is the old behavior. Checked on the host (content, order, seek, tell, read-back, two files at once, plain
files): all pass. Not yet tested on hardware.

## 12x2. Software keyboard for the game's text fields (2026-12-17, not hardware-tested)

Fallout 3 edits text with a keyboard, so on the Switch the character-name entry at the start (and every rename) had
no way to type. The game has exactly one text editor: **TextEditMenu**, whose pointer it keeps at `0x01077404` while
the dialog is up (`FUN_0068cc10` at `0x0068cc10` creates it; `0x0053e240`, the "Player Name Entry Menu" path, calls it
through `FUN_0066a590`). Its text field is `TextEditMenu + 0x34` (both `0x0068ce20` and `0x0068cbb0` read it there).

`host_window_switch.cpp` now opens the console's software keyboard (`swkbd` from libnx) while that dialog is up
(Minus opens it again after a cancel), and `pal_start.cpp` types its text into the field as the same DirectInput key
events a physical keyboard would send, one event per input poll: Home and Delete clear the old text, then each
character is pressed through the game's own key table (`0x00be91f0`, US layout; accented letters are folded to their
base letter). The game's own length limit, validation and display update stay in charge, and keys are released if the
dialog closes mid-typing.

Not tested on hardware. Pending checks: the name entry at the start of the game; cancel and Minus reopen; uppercase,
digits and symbols; accented names; no key left held when the dialog closes mid-typing. The desktop/web hosts have no
keyboard source yet (the function lives in the Switch host).

## 12w. The mist over water (open, 2026-12-17)

Over a puddle (and the water by Megaton's caravan traders) the fog has an extra texture layer that jumps side to
side about once a second. The fog itself looks right; the extra layer flickers.

Tried, and none of it stopped it:

- every water key off: shader, reflections, refractions, depth, displacement, reflection blur, LOD, per-worldspace
  noise, hi-res (`bUseWaterShader` etc., through WATER OFF). Turning the shader off changed the *speed*, so the water
  system drives it, but no setting removes it.
- the water depth target: the log showed a 512x512 depth surface (`[d3d9] depth surface 512x512`), raised to 1024x1024
  (d3d9 `standalone_surface`). No visible change.
- resolution is not the issue: the game runs 1280x720 (window, swapchain and back buffer in the log).

What the web says: water artifacts in FO3 are known engine behavior. lStewieAl's "High Resolution Water Fog" raises
the water depth target from 512x512 to the screen size; "Water edges fix" describes the water's upper/inner fog layer
and recommends `fNearDistance=9` against z-fighting at the edges (that touches the whole camera, untested here).

Next: two captures of the same viewpoint, 1 s apart, compared pixel by pixel. The launcher's SNAP A/B (1 S) does it
(`rvk_snap_pair`: armed from the menu, taken 30 and 60 frames after it closes so the pause camera does not orbit).
`tools/png_diff.py` compares two PNGs (changed pixels, bounding box, and whether the difference is a small shift).
Earlier attempts are inconclusive: the album captures were 4 s apart with the camera moved (79% changed), and the A/B
pair taken while paused was two different camera angles (98% and 30% changed).

## 12y. The pipeline storm (River City, 2026-12-16)

A session on hardware went from 35–60 fps to 2 fps in River City and stayed there. `perf.jsonl` (perf_log=1) and
`megaton.log` say: host heap 898 → 963 MB at the moment NVK's device memory went 448 → 512 MB (one 64 MB block), then
37,313 lines of `[vk] host heap pressure: evicted 1 old pipelines (heap 962 -> 962 MB, 1 cached, ...)`. The first sweep
evicted 829 pipelines for **1 MB**: the memory was not in the pipeline objects. Because the heap never fell below 900,
every new pipeline evicted the previous one, so every draw missed and rebuilt (`pipelines` in the 5 s interval records
went from 0–10 to ~2000, fps 2–4, and the main thread piled up in Present: 160 stalls over 250 ms, 61 s in total).
The valve was written for a memory consumer that is not the one that filled the heap; it now proves a sweep works
before continuing (see the table in section 11). Not yet tested on hardware.

## 12z. The death storm was a save from a modded install

Parsing the plugin list out of every `.fos` in the Saves folder settled it: the five saves that hung on death name
`Unofficial Fallout 3 Patch.esm` (and one also `IMPACT.esp`), and `Data/` has only the six official masters. A save
whose plugins are missing loads thousands of unresolved forms; on death the script engine walks them and creates
script/extra objects without end (the 10.6M blocks, section 12a). A save made inside the port lists only the installed
plugins and dies normally, and the heavy downtown cells (Dupont Circle, Farragut West) also ran worse for the same
reason. `seed_plugins` now merges: any `.esm`/`.esp` in `Data/` that `plugins.txt` does not name is appended (masters
first, in the GOTY order), so installing the mods back fixes those saves.

## 12a. The opening is the game's title cards, and the death hang is an allocation storm

Screenshots (`snap_frames`, `screenshots/frame_NNNN.png`) of a boot show, in order: the `PLEASE STAND BY` test card,
the same card with the camera pulling back, the `Bethesda SOFTWORKS` card, and the `P.0003 LEGAL CARD` — the film-reel
opening, rendered by the game itself (no `[bink]` line: the .bik is not what is on screen). It answers to a key press, so
`intro=1` also taps Escape twice 1.5 s and 4 s after start, and empties `sIntroMovie`/`SIntroSequence`/
`SMainMenuMovieIntro`, clears `bPreloadIntroSequence` and lowers `fStaticScreenWaitTime`.

The death hang, measured: dying loads `Saves/autosave.fos` and then the live block count climbs 1.39M -> 3.12M -> 5.01M
-> 6.89M -> 8.78M in about twenty seconds (the <64 B class alone, 109 MB of payload), the guest heap runs dry
(`guest allocation of 65536 bytes failed`), and the main thread sits in `Sleep` for 203 s without a frame. Loading that
whatever-it-is has to be understood, so `mem_trace=1` samples one allocation in 64 and prints the busiest return
addresses with the periodic stats (`[memmgr] top allocation sites`), to name the loop.

## 12b. The intro movie does not exist in this port

`[bink]` never appears in a log: the game never opens a movie. Fallout 3 keeps the opening in `sIntroMovie=Fallout INTRO
Vsk.bik` (`[General]`) and only *preloads* it when `bPreloadIntroSequence=1`; `SIntroSequence` is empty in its own INI, so
emptying that key changed nothing (the `intro` switch looked broken because it was working on a key the game does not
use). The override now empties `sIntroMovie`, `SIntroSequence` and `SMainMenuMovieIntro` and sets
`bPreloadIntroSequence=0`. The wait before the menu is load time, not a movie.

## 12c. First stall-watch session (superseded, kept for the method)

```
[stall] 3051 ms (frame 1)    IMediaControl::Run            the intro movie (DirectShow)
[stall]  975 ms (frame 391)  ReadFile                      return to 00c17d13
[stall] 2175 ms (frame 2140) ReadFile                      return to 00c17d13
[stall] 2425 ms (frame 2935) InterlockedDecrement
[stall] 3651 ms (frame 4913) LeaveCriticalSection          return to 00bf3626
[stall] 1950 ms (frame 4915) IDirectSoundBuffer8::GetStatus
[stall] 2600 ms (frame 5274) ReadFile
```

So the freezes are seconds long, not frames: the game's thread blocks. `ReadFile` is the archive stream reading from the card
on the game's thread, and every read over 40 ms is now logged as `[fs] slow read <file> @<offset> want/got: <ms>` so the
stall line and the file can be matched. The intro movie (3 s, once) is gone with `intro=1`.

## 13. Open issues

- **Freezes of 1–3 s:** measured (section 12). Now attributed per stall, with the slow file read named. Next: decide
  whether the archive stream can be moved off the game thread or served from a bigger cache.
- **Freeze on death (fixed candidate):** the death/menu load took the process to its limit; `[vk] out of video memory for
  a 512x512 texture (process free 18 MB)` shows the renderer failing to get a whole 64 MB block for a 4 MB texture. The
  game answers a failed texture by retrying, and the retries leaked: live blocks went 1.4M -> 10.1M in a few minutes and
  the guest heap hit `27 MB free, largest run 0 MB`. Two fixes: `gpu_alloc` now steps down 64/32/16/8/4/2/1 MB (and
  finally to the request size) instead of failing, and a failing guest allocation is logged 32 times, not 455,000 (that
  log alone wrote 20 MB to the card and made the stall far worse).
- **Antialiasing not visible:** the pass is created and runs (`[vk] antialiasing: FXAA pass ready`, and the new
  `filtering WxH into WxH` line), so the question is whether the effect is strong enough at 720p; take two screenshots,
  `aa=off` and `aa=fxaa`, at the same spot to compare pixel by pixel.

- **Stutter hunting (2026-12-14):** the pipeline cache removes compile hitches for pipelines already seen; a first
  encounter with a material still compiles (measured: 18 creations over 50 ms in a warm-cache session, out of 1072
  pipelines). Remaining sources seen in the log: synchronous `.bsa` reads on the SD card (40–237 ms each), autosave
  writes (up to ~2 s), guest-heap page faults, and the updater doing log I/O under its mutex. Fixes: `pal_fs_std.cpp`
  keeps a 512 KB read-ahead cache per open `.bsa` handle (`FNV_BSA_READAHEAD_KB` overrides, 0 disables), the 30 fps
  limiter sleeps in <= 1 ms slices and spins the last 1.5 ms (a long `usleep` could overshoot a refresh and turn 33 ms
  into 50 ms / 20 fps), the updater logs outside its lock and `fnv_host_spawn_stack` now returns non-zero on success
  (it returned 0, which made the retry button always report failure). Save writes and very slow cards can still hitch.
- **Host heap pressure (fixed 2026-12-14):** `[memmgr] host heap 969 MB used of 971 MB` after a long session — 99.8 %
  full, and `graphics=high` reached the ceiling sooner (`std::bad_alloc` just after frame 6600 with 8 Vulkan blocks /
  456 MB and 656 pipelines). It holds the game's thread stacks, all Vulkan device memory (NVK's `memalign`, 8 × 32-64 MB
  blocks) and Mesa's pipeline state. Three changes keep it below the ceiling: host-only threads no longer get 16 MB
  stacks (watchdogs/audio 1 MB, mixer 2 MB, renderer 4 MB), finished game-thread stacks are joined and freed by
  `watch_boot` instead of leaking, and `renderer_vk.cpp` retires the least recently used `VkPipeline` objects when the
  host heap reaches 900 MB (down to 850 MB), deferring `vkDestroyPipeline` until the frame fence; new use rebuilds
  from the pipeline cache. The event is logged as `[vk] host heap pressure: evicted ...` and the bad_alloc handler logs
  host heap use. The guest window cannot shrink (2176 MB is what the DLC master load needs) and the total is 3168 of
  3285 MB.
- **RenderingInfo.txt** write fails (`I/O error`) even with full permissions; harmless but unexplained.
- **Death path:** after the slab fix, the death/menu load should fit; confirm it returns to the menu reliably.
- **Telemetry menu action:** now writes only the report (no freeze); the full bundle is automatic at exit.
- **FPS target (decided):** default `graphics=low` + `fps_limit=30` (steady 30 fps); `high`/`ultra` remain
  selectable for users who want the extra view distance/shadows at more CPU cost.
- **Performance telemetry (Phase 0, 2026-12-15, not hardware-tested):** `perf_log` writes `perf.jsonl` (run record
  with every setting, 5 s or 1 s intervals with frame-time percentiles and waits, marks, slow events for archive reads,
  file writes, pipeline and shader compiles), `perf_summary.json` at exit or on demand, and the telemetry bundle now
  carries both (plus `fnv_prof.txt` when profiling). The launcher gained **Mark scene**. New tools:
  `tools/perf_report.py` (bundle → Markdown report with decomp names and a CPU/GPU/memory verdict) and
  `tools/perf_compare.py` (A/B of two runs per marked scene). Built for Switch 1 and checked in Eden: the run and slow
  records appear; Eden presents one frame and then stalls under NVK, so no interval could be measured there. The fps
  validation and the A/B baseline of Rivet City/Megaton still need real hardware.

## 13. Rules of thumb learned on this port

- Never trust an SD write; verify. The card and the MTP stack both lie.
- The heap split is a zero-sum budget: guest window + host heap + GPU must fit in 3285 MB.
- A silent death with no log line is usually memory or the loader, not a logic bug in the game.
- The guest allocator is on the hot path of everything: measure it, keep its headers small, and validate block identity
  deterministically.
- Change one variable per build (TSO, preset, heap, GPU options) and keep the previous NSP on the card for rollback.
- The console's own clocks are the right default; boost hurts.

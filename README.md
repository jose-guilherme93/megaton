# Megaton — Fallout 3 for the Nintendo Switch 1

[![Listed on PlayPorted](https://playported.com/badge.svg)](https://playported.com/ports/3692-fallout-3/)

Fallout 3 (PC 1.7.0.3) recompiled to native ARM64 and running on the **Nintendo Switch 1** as a homebrew application,
with Direct3D 9 translated to Vulkan (Mesa NVK) and the game's files read from the SD card.

**This project ships no game files.** The repository holds the recompiler platform layer, the console host and the
packaging scripts; the releases hold the installer (NSP). Your own copy of Fallout 3 is what makes it run — the setup
script puts it in place, and after that everything is automatic.

> Status: **playable alpha**. The whole game loop works — boot, main menu, character creation, Vault 101, quests, combat,
> dying and reloading, and saves made on the PC or in the port — and it holds a steady **30 fps (33 ms frames) at the
> stock handheld clocks**. Not every corner of the map has been visited yet, so a crash-free run through the whole
> Capital Wasteland is still unproven (see [Current state](#current-state)).

## Download and install

1. **Install the app:** take `fo3.nsp` from the [latest release](https://github.com/jose-guilherme93/megaton/releases/latest) and install it with DBI, Goldleaf
   or any NSP installer (Atmosphère with sigpatches). Title ID `0100000000ff3000`.
2. **Put your game files on the SD card:** you need a Fallout 3 GOTY install (Steam or GOG) patched to **1.7.0.3** in place (the
   Fallout Anniversary Patcher rewrites `Fallout3.exe`; if your patched file is somewhere else, pass `EXE=`). Then:

   ```sh
   tools/switch/stage_sd.sh "/path/to/Fallout 3 goty" "mtp:/DBI MTP Responder/1: Cartão SD/switch/megaton"
   ```

   That copies the patched `Fallout3.exe`, the INI presets and the whole `Data/` folder to `sdmc:/switch/megaton/` and
   verifies every file byte by byte (the card is known to truncate large writes silently). With the card mounted on the
   PC, pass its path instead of the MTP location. The script also copies the NRO, so hbmenu can start it too.

   The folder then looks like this:

   ```
   sdmc:/switch/megaton/
     Fallout3.exe              the patched 1.7.0.3 (sha256 03cf5ada…ad29107)
     Fallout_default.ini  Low.ini  Medium.ini  High.ini  VeryHigh.ini
     Data/                     Fallout3.esm, the .bsa archives, Shaders/, Video/, Music/
     megaton.nro               optional, for hbmenu
   ```

3. **Start Megaton from the home menu.** The first start writes `megaton.ini` and `megaton.log` next to the game files.
   A 10 GB SD card is enough (the game data is about 8.7 GB).

The setup only has to be done once. New releases of the NSP do not touch the game files.

## Current state

What works today, tested on hardware:

| Area | State |
| --- | --- |
| Boot and startup | ✅ main menu in ~23 s at 1280×720 (Vulkan/NVK, audio 48 kHz) |
| Gameplay | ✅ new game, character creation, Vault 101, the Capital Wasteland, quests, combat and dialogue |
| Saves | ✅ saves made on the PC (1.7.0.3) and saves made in the port; the port writes them the safe way (temp file + `.bak`) |
| Dying | ✅ death and reload of the last save, as long as the save's plugins are installed (see the note below) |
| Performance, handheld clocks (1020/384/1331 MHz) | ✅ **30 fps with 33 ms frames** in the open world and its towns |
| Performance, maximum clocks (1785/921/1600 MHz) | 60 fps in interiors and light scenes, 30–50 in heavy ones |
| Rendering | ✅ D3D9 → Vulkan: shaders translated with vkd3d-shader, textures, movies, FXAA antialiasing |
| Game data | ✅ all six retail archives plus the DLC ones open and decode entries correctly |
| In-game menu | ✅ frame limit, antialiasing, graphics preset, screenshot, telemetry, exit (L + R + D-pad up) |
| **Not verified yet** | the whole map: the far corners of the wasteland and the DLC areas (Point Lookout, The Pitt, Anchorage, Broken Steel, Zeta) have not each been played end to end, so a crash out there is still possible |

The 30 fps figure is the target the port is tuned for: the recompiled x86 runs on one Cortex-A57 at 1020 MHz and the
renderer spends 80–90 % of the frame waiting for it, so the frame limit keeps the frame time flat at 33 ms instead of
letting it swing between 25 and 60. Raising the clocks to the maximum buys 60 fps in interiors and in light exterior
scenes, and costs battery.

### Saves and mods

A save remembers the plugins it was made with. Loading one whose plugins are not in `Data/` leaves thousands of
references unresolved — the game still runs, but badly (slower, and dying in such a save can send the script engine into
a loop). So:

- Saves made **in the port** always match what is installed.
- Saves from a PC install with mods (`Unofficial Fallout 3 Patch.esm`, `IMPACT.esp`, …) need those files copied into
  `sdmc:/switch/megaton/Data/` too. The port scans `Data/` on every start and adds any `.esm`/`.esp` it finds to
  `plugins.txt` (masters first, in the GOTY order), so copying the files is enough.

Known limitations:

- It needs the **exact** 1.7.0.3 patched executable (the recompiled code is bound to that binary); the setup script
  verifies its SHA-256 and refuses anything else.
- The Switch 1 gets ~3.2 GB for the process: a 2.1 GB guest window plus a ~1 GB fixed host heap. Texture memory and the
  game's own allocator are the tightest resources, which is why the default preset is `medium`.
- Boot is CPU bound (the game's startup code is a lot of x86 straight-line code recompiled to AArch64), and the opening
  slides are the loading screen — there is nothing to skip there, only time to win back.
- `RendererInfo.txt` is written with `w+b` and fails on the SD card (the file is diagnostic only).
- If a freeze ever spirals into a runaway allocation, the port now says so in the log and leaves cleanly after a minute
  instead of locking the console.

## Next steps

1. **Play the rest of the map**: the DLC areas and the far corners, looking for crashes (that is the largest unknown).
2. Performance: the frame time is flat at 30; the next gain is the recompiled code itself (flag liveness in the
   recompiler, or native replacements for the hottest functions).
3. Shorter boot: measure what the ~23 s is spent on and cut it.
4. Texture-memory tuning in the Vulkan renderer (avoid the "out of video memory for a <w>x<h> texture" path).
5. Save/load hardening: a warning when a save's plugins are missing, instead of a slow, unstable load.

## The in-game menu (the launcher)

Press **L + R + D-pad up** while the game runs. The game keeps running behind it; the menu takes the pad until you close
it with **B** or the same combo.

- **Resume game**
- **Update NSP** — the launcher checks the latest GitHub release when the game starts. If there is a newer tag than
  the one this build was compiled with (`VERSION_TAG` in `port/switch/fo3/Makefile`), a banner appears at the top of
  the launcher; select **Update NSP** and press **A** to download `fo3.nsp`, install it over the current title and
  restart. With no update available the item re-checks on demand. Requires internet and the NSP installed on the SD card
  (with Atmosphère + sigpatches, as for any NSP install)
- **FPS counter** — on/off, saved to `megaton.ini`
- **Stats overlay** — frame time, the worst frame of the last two seconds, GPU time, draws, memory, clocks, shader cache
- **Frame limit** — off / 30 / 60 (30 is what keeps the frame time flat)
- **Antialiasing** — off / FXAA / FXAA + sharpening
- **Skip intro** — on by default; the intro movie is disabled and the load goes straight to the menu
- **Graphics preset** — low / medium / high / ultra (saved; applies on the next start)
- **Take screenshot** — `sdmc:/switch/megaton/screenshots/shot_NNNN.png`
- **Save telemetry** — one folder per press under `sdmc:/switch/megaton/telemetry/<date-time>/` with the log, the
  settings, a memory/firmware report and the hang log
- **Quit to home menu** — asks for a second press (unsaved progress is lost)

Megaton antialiases the picture with FXAA (the game's Direct3D 9 settings have no AA of their own); the in-game menu
switches it between off, FXAA and FXAA + sharpening.

The first boot after installing a build **compiles the game's shaders and pipelines** (the stats panel says
`COMPILING SHADER` / `FIRST RUN`). They are cached in `sdmc:/switch/megaton/mesa-cache/`, so later boots reuse them and
the hitches go away. Deleting that folder forces a full recompile.

Telemetry stays on your SD card; nothing is uploaded by Megaton. When something goes wrong, send the newest
`telemetry/<date-time>/` folder (or just `megaton.log`) with a short description — that is what makes the fixes possible.

## Building from source

The recompiled code is generated from the executable; you need the same 1.7.0.3 patched `Fallout3.exe` and the Switch 1
toolchain image (`ghcr.io/danfromtico/switch-dev`).

```sh
python3 tools/recomp.py --exe /path/to/Fallout3_1703.exe --shards 64   # out/recomp/recomp_NN.cpp
python3 tools/gen_import_table.py --exe /path/to/Fallout3_1703.exe
python3 tools/gen_com_tables.py
python3 tools/gen_d3d9_caps.py
sh tools/switch/build_vkd3d.sh                    # the D3D9 shader translator
sh tools/switch/build.sh port/switch/fo3 make -j6 # -> port/switch/fo3/fo3.nro
sh tools/switch/build.sh port/switch/fo3 make fo3.nso
sh tools/switch/build_hacbrewpack.sh              # once: hacBrewPack into local/tools/
sh tools/switch/make_nsp.sh                       # -> dist/fo3.nsp
```

The first build compiles 64 shards plus the platform layer and takes a while; keep `-j6` and 1–2 GB of RAM per job free.
Details of the target are in `port/switch/fo3/Makefile`.

## How it works

- The x86 executable is lifted function by function (`tools/recomp.py`) and compiled to AArch64; there is no emulator and
  no JIT.
- `port/recomp/pal_*.cpp` stands in for Windows: the kernel, file system, DirectSound, DirectInput, COM; `pal_d3d9.cpp`
  turns D3D9 calls into a command ring that `renderer_vk.cpp` replays on Vulkan with the game's own shaders.
- `port/recomp/host_posix.cpp` (Switch form) owns the guest address space: a 2 GB window carved out of the libnx heap at
  startup, with the exe at its original addresses.
- `port/recomp/host_window_switch.cpp` is the console: display window (`VK_NN_vi_surface`), audout, controller, CPU clock,
  `megaton.ini`, and the menu's actions.
- `port/recomp/megaton_ui.cpp` draws the menu; the renderer blits it over the swapchain.

## Project notes

The port's working memory — memory model, clocks, settings, build/install workflow, measurement playbook, performance
numbers, bug history and next steps — is in [`docs/PORT_STATE.md`](docs/PORT_STATE.md).

## Credits

Megaton is built on [fo3Ounce](https://github.com/Bugel/fo3Ounce) (the Switch 2 port) and
[fnvOunce](https://github.com/Bugel/fnvOunce), which build on
[f3_decomp](https://github.com/momusdigital/f3_decomp), the community decompilation of Fallout 3, and
[fnv_decomp](https://github.com/momusdigital/fnv_decomp). Vulkan translation uses
[vkd3d-shader](https://gitlab.winehq.org/wine/vkd3d); packaging uses
[hacBrewPack](https://github.com/rlaphoenix/hacBrewPack).

No game code or data is distributed here. Fallout 3 is a trademark of Bethesda Softworks; this project is not affiliated
with or endorsed by Bethesda. You need your own legal copy of the game.

License: see [LICENSE](LICENSE) and [NOTICE](NOTICE).

---

## Português (instalação rápida)

1. Instale `fo3.nsp` da [última release](https://github.com/jose-guilherme93/megaton/releases/latest) com o DBI (precisa de Atmosphère + sigpatches).
2. Copie **o seu** Fallout 3 GOTY 1.7.0.3 (patcheado com o Fallout Anniversary Patcher) para o cartão:

   ```sh
   tools/switch/stage_sd.sh "/caminho/Fallout 3 goty" "mtp:/DBI MTP Responder/1: Cartão SD/switch/megaton"
   ```

   O script valida o executável, copia o `Data/` inteiro e confere cada arquivo byte a byte.
3. Abra **Megaton** no menu inicial do console. Dentro do jogo, **L + R + direcional para cima** abre o menu do launcher
   (FPS, preset gráfico, screenshot, telemetria, **Update NSP** e sair). Quando sair uma release mais nova no GitHub, um
   banner de atualização aparece no topo do launcher; selecione **Update NSP** e aperte **A** para baixar, instalar e
   reiniciar. O NSP precisa estar instalado no cartão SD e o console com internet.

A pasta `sdmc:/switch/megaton/` é criada pelo script; o NSP não contém arquivos do jogo. Para reportar problemas, envie a
pasta mais recente de `sdmc:/switch/megaton/telemetry/`.

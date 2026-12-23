# Megaton — Fallout 3 for the Nintendo Switch 1

[![Listed on PlayPorted](https://playported.com/badge.svg)](https://playported.com/ports/3692-fallout-3/)

A native port of **Fallout 3** (PC 1.7.0.3, the Steam/GOG GOTY executable) to the **Nintendo Switch 1**, with **all five
DLCs**. The x86 executable is recompiled to ARM64, Direct3D 9 is translated to Vulkan (Mesa NVK), and the game's data is
streamed from the SD card. It runs as an installable homebrew application (NSP).

**This project ships no game files.** Releases contain only the installer (`fo3.nsp`). You need your own legal copy of
Fallout 3 GOTY (PC 1.7.0.3, patched with the Fallout Anniversary Patcher) on the SD card.

> **Status: playable.** At stock clocks the game runs with minimal stuttering. For better results a CPU
> overclock to **1581 MHz** is recommended at `graphics=low`; the CPU's maximum overclock is for `medium` or
> `ultra`. The default is `graphics=low` with LOD distance MINIMAL and no frame limit. Heavy areas can still
> drop frames or, at the memory ceiling, close the game.

## Performance by graphics preset

Measured on Switch 1 hardware at stock clocks (1020 MHz CPU, 384 MHz GPU, 1331 MHz memory handheld), uncapped and with
the game's threaded AI/particles on. FPS depends heavily on the area, so these are ranges from real sessions, not
benchmarks.

| Preset | What you get | Measured fps (uncapped) |
| --- | --- | --- |
| **low** (default) | The game's Low preset, minus its texture and filtering cuts; shadows off, short view distance | **26–50** (median ~27 in a heavy town house, 47–50 in the open world) |
| **medium** | The game's Medium preset | **18–60** (median ~31, 10% of the time below 20) |
| **high** | The game's High defaults | **15–42** (median ~22) |
| **ultra** | The game's Very High preset (no MSAA, no water displacement) | **~15–30** |

No frame limit is set by default (`fps_limit=0`): the display paces the frames. A limit (30 to 60) still caps the
rate when the game runs faster than it - it is a ceiling, never a floor, so a heavy scene is not slowed further by it.

The GPU is often the ceiling: in measured sessions `present` waits ~19 ms per frame for the GPU, while translating
draws costs ~5 µs each (~4 ms per frame). The port is tuned to trade detail for a steady frame time.

## Improvements in this port

- **Native ARM64**: the executable is lifted function by function and recompiled; there is no emulator or JIT.
- **Vulkan renderer** (Mesa NVK) with the game's own shaders translated by vkd3d-shader.
- **Gyro aim** using the console's or controller's motion sensor, active while aiming (ZL) or shooting (ZR), with a
  1–10 sensitivity slider.
- **Button remapping**: each Switch face button can send any of A/B/X/Y (for example `X = Y` and `Y = X`, the Skyrim-like
  jump/reload layout).
- **Large saves load and save much faster**: the real save handle is buffered in RAM and written in the background
  instead of blocking the game on the SD card.
- **Pip-Boy zoom** for the handheld screen.
- **In-game launcher** (open with L + R + D-pad up): graphics preset, frame limit, antialiasing, controls, per-effect
  reductions, stats overlay, screenshots, telemetry and a self-updater.
- **Self-updater** with resumable downloads and no console reboot: it relaunches Megaton.
- **Session logs** kept in `logs/` (3 files / 40 MB by default), with an optional upload.
- **HDR always off** (the Switch has no HDR display; it also saves memory), and a frame limiter built for flat 30 fps.
- **All five DLCs** load (Anchorage, The Pitt, Broken Steel, Point Lookout, Zeta); their areas are not verified end to
  end.

## What you need

- A Nintendo Switch 1 with **Atmosphère + sigpatches** (homebrew NSPs need sigpatches to install and run).
- An NSP installer such as **DBI** (Goldleaf or another installer also works).
- A **microSD card of 10 GB or more** (the game data is about 8.7 GB).
- A PC with the **Fallout 3 GOTY 1.7.0.3** install patched by the **Fallout Anniversary Patcher** (the port is bound to
  that exact executable; `stage_sd.sh` checks its SHA-256).
- Internet on the Switch only for the launcher's **Update NSP** (optional; you can update manually from GitHub).

## Install and run

1. **Install the app**: download `fo3.nsp` from the
   [latest release](https://github.com/jose-guilherme93/megaton/releases/latest) and install it with DBI (MTP or SD
   card), Goldleaf or any NSP installer. Title ID `0100000000ff3000`. The NSP does not contain the game files.

2. **Copy your own game files to the SD card.** On the PC, clone this repository and run the staging script:

   ```sh
   tools/switch/stage_sd.sh "/path/to/Fallout 3 goty" "mtp:/DBI MTP Responder/1: Cartão SD/switch/megaton"
   ```

   With the SD card mounted on the PC, pass its folder instead of the MTP path. If your patched executable lives
   elsewhere, set `EXE=/path/to/Fallout3.exe`. The script copies the patched `Fallout3.exe`, the INI presets
   (`Fallout_default.ini`, `Low.ini`, `Medium.ini`, `High.ini`, `VeryHigh.ini`) and the whole `Data/` folder, verifying
   every file byte by byte. `sdmc:/switch/megaton/` must end up with:

   ```
   Fallout3.exe
   Fallout_default.ini  Low.ini  Medium.ini  High.ini  VeryHigh.ini
   Data/                     Fallout3.esm, the .bsa archives, Shaders/, Video/, Music/, DLC files...
   megaton.nro               optional, for hbmenu
   ```

   Copying only `Fallout3.exe` does not work: `Data/` is required.

3. **Start Megaton from the home menu.** The first start creates `megaton.ini` and `megaton.log`, and the first boot
   compiles shaders/pipelines (slower). Later boots reuse `mesa-cache/`.

4. **Launcher**: press **L + R + D-pad Up** in game. Move with **Up/Down**, switch tabs with **L/R**, change a value
   with **Left/Right**, confirm with **A**, close with **B**. It has five tabs: GAME, GRAPHICS, CONTROLS, PERF and
   TELEMETRY.

5. **Manual update (fallback)**: download the new `fo3.nsp` from the
   [latest release](https://github.com/jose-guilherme93/megaton/releases/latest) and install it over the old one with
   DBI. Saves and `sdmc:/switch/megaton/` are kept.

## Saves, mods and DLC

- Saves made in the port match the installed files.
- PC saves with mods need the same `.esm`/`.esp` files in `Data/`. The port builds `plugins.txt` from `Data/` at
  startup; a save loaded without its plugins can run badly or loop on death.
- GOTY DLC files (`.esm`, `.bsa`, `Data/DLC...`) must be in `Data/` too.

## Troubleshooting

| Problem | What to do |
| --- | --- |
| Game does not start / black screen | Check `sdmc:/switch/megaton/Fallout3.exe`, `Fallout_default.ini` and the whole `Data/` folder (re-run `stage_sd.sh`). |
| "wrong executable" during setup | Use the exact 1.7.0.3 `Fallout3.exe` patched with the Fallout Anniversary Patcher. |
| Update shows `no internet connection` | Connect the Switch to Wi-Fi, open the launcher and press **A** on **Update NSP** again. |
| Still slow | Keep **Frame limit = 30** and **Graphics preset = low**; let the shader cache warm up; a slow SD card causes streaming hitches. |
| Bug report | Use **Save telemetry** in the launcher, or the DBI MTP workflow below. |

## Report a bug quickly (DBI MTP + AI)

1. On the Switch open **DBI**, enter **MTP responder** mode, connect USB and keep the console awake.
2. Ask your AI assistant, with access to this repository and the mounted MTP drive:

   > Connect to my Switch in DBI MTP mode, collect the newest `sdmc:/switch/megaton/megaton.log` (and the latest
   > `sdmc:/switch/megaton/telemetry/<date-time>/` bundle, if present), then open an issue at
   > `jose-guilherme93/megaton` using `.github/ISSUE_TEMPLATE/bug_report.md`.
   >
   > Read and synthesize the logs before posting: trim the noise and keep only the relevant crash, error and warning
   > lines. Quote them verbatim, never invent versions, measurements or tests, and report what is missing instead of
   > guessing.

3. Attach any telemetry report you want to share. Never upload game files, keys or saves (`Fallout3.exe`, `Data/`,
   `prod.keys`).

## Current state

| Area | State |
| --- | --- |
| Gameplay | ✅ new game, character creation, Vault 101, Capital Wasteland, quests, combat, dialogue |
| Performance | ✅ 30 fps target (`fps_limit=30`); `low` + LOD MINIMAL is the default and the steadiest |
| Saves | ✅ PC (1.7.0.3) and port saves; safe writes and `.bak` recovery |
| Menu / updater | ✅ launcher with GAME, GRAPHICS, CONTROLS, PERF and TELEMETRY tabs; self-update from GitHub |
| Rendering | ✅ D3D9 → Vulkan via vkd3d-shader, textures, movies, FXAA |
| Game data | ✅ all six retail archives plus the DLC archives open and decode |
| Not verified yet | every corner of the map and all DLC areas played end to end |

Known limits:

- The exact 1.7.0.3 patched executable is required (the recompiled code is bound to that binary).
- The Switch 1 process budget is ~3.2 GB (2176 MB guest window + ~1 GB host heap); texture memory and the host heap are
  the tightest resources, and heavy areas can hit the ceiling.
- Very slow SD cards and large save writes can still cause brief hitches.

## Building from source

You need the same patched 1.7.0.3 `Fallout3.exe` and the Switch 1 toolchain image (`ghcr.io/danfromtico/switch-dev`).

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

For a release, bump `VERSION_TAG` in `port/switch/fo3/Makefile` (it is compared with the GitHub release tag by the
self-update check) and attach `dist/fo3.nsp` to the new GitHub release.

## How it works

- The x86 executable is lifted function by function (`tools/recomp.py`) and compiled to AArch64; there is no emulator
  or JIT.
- `port/recomp/pal_*.cpp` stands in for Windows: kernel, file system, DirectSound, DirectInput, COM; `pal_d3d9.cpp`
  turns D3D9 calls into a command ring that `renderer_vk.cpp` replays on Vulkan with the game's own shaders.
- `port/recomp/host_posix.cpp` owns the guest address space (a 2176 MB window carved out of the libnx heap).
- `port/recomp/host_window_switch.cpp` is the console layer: display window, audio, controller, clocks, settings,
  telemetry. `megaton_ui.cpp` draws the launcher; `megaton_updater.cpp` does the GitHub check/download/NCM install.

Working notes, hardware measurements and history are in [`docs/PORT_STATE.md`](docs/PORT_STATE.md).

## Credits

Megaton is built on [fo3Ounce](https://github.com/Bugel/fo3Ounce) and [fnvOunce](https://github.com/Bugel/fnvOunce),
which build on [f3_decomp](https://github.com/momusdigital/f3_decomp) and
[fnv_decomp](https://github.com/momusdigital/fnv_decomp). Vulkan shader translation uses
[vkd3d-shader](https://gitlab.winehq.org/wine/vkd3d); packaging uses
[hacBrewPack](https://github.com/rlaphoenix/hacBrewPack).

No game code or data is distributed here. Fallout 3 is a trademark of Bethesda Softworks; this project is not
affiliated with or endorsed by Bethesda. You need your own legal copy of the game.

License: see [LICENSE](LICENSE) and [NOTICE](NOTICE).

---

# Português

Um port nativo de **Fallout 3** (PC 1.7.0.3, executável GOTY da Steam/GOG) para o **Nintendo Switch 1**, com **todas as
cinco DLCs**. O executável x86 é recompilado para ARM64, o Direct3D 9 é traduzido para Vulkan (Mesa NVK) e os dados vêm
do cartão SD. Roda como NSP homebrew.

**O projeto não distribui arquivos do jogo.** Cada release tem só o instalador (`fo3.nsp`). Você precisa da sua cópia
legal do Fallout 3 GOTY (PC 1.7.0.3, patcheado com o Fallout Anniversary Patcher) no cartão.

## Desempenho por preset

Medido em Switch 1 real, clocks de fábrica, sem limite de fps. O fps depende muito da área, então são faixas reais, não
benchmarks.

| Preset | O que muda | fps medido |
| --- | --- | --- |
| **low** (padrão) | preset Low do jogo, sem os cortes de textura/filtragem; sombras off, visão curta | **26–50** (mediana ~27 numa casa movimentada, 47–50 no mundo aberto) |
| **medium** | preset Medium do jogo | **18–60** (mediana ~31; 10% do tempo abaixo de 20) |
| **high** | padrões do jogo | **15–42** (mediana ~22) |
| **ultra** | preset Very High (sem MSAA e sem deslocamento da água) | **~15–30** |

Nos clocks de fábrica o jogo roda com **travamentos mínimos**; para melhores resultados recomenda-se **CPU a
1581 MHz** no preset `low`, e o **overclock máximo da CPU** para `medium` ou `ultra`.

Por padrão não há limite de fps (`fps_limit=0`): a tela ritma os frames. Um limite (30 a 60) ainda capa a taxa quando
o jogo roda mais rápido do que ele - é um teto, nunca um piso, então uma área pesada não fica mais lenta por causa dele.

## Melhorias deste port

- **ARM64 nativo**: o executável é recompilado função a função; não há emulador nem JIT.
- **Renderer Vulkan** (Mesa NVK) com os shaders do próprio jogo traduzidos pelo vkd3d-shader.
- **Mira por giroscópio**, ativa ao mirar (ZL) ou atirar (ZR), com sensibilidade de 1 a 10.
- **Remapeamento dos botões**: cada botão do Switch pode enviar A/B/X/Y (ex.: `X = Y` e `Y = X`, o layout de pular/recarregar estilo Skyrim).
- **Saves grandes carregam e salvam muito mais rápido**: o handle real do save é bufferizado em RAM e escrito em segundo plano, sem travar o jogo no cartão.
- **Zoom do Pip-Boy** para a tela portátil.
- **Launcher dentro do jogo** (L + R + direcional cima): preset gráfico, limite de frames, antialiasing, controles, reduções por efeito, stats overlay, screenshot, telemetria e updater.
- **Self-update** com download retomável e **sem reiniciar o console** (ele relança só o Megaton).
- **Logs por sessão** em `logs/` (3 arquivos / 40 MB por padrão), com upload opcional.
- **HDR sempre desligado** e limitador de frames pensado para 30 fps estáveis.
- **Todas as cinco DLCs** carregam (Anchorage, The Pitt, Broken Steel, Point Lookout, Zeta); as áreas ainda não foram verificadas de ponta a ponta.

## Instalação

1. Baixe o `fo3.nsp` da [última release](https://github.com/jose-guilherme93/megaton/releases/latest) e instale pelo DBI
   (MTP ou cartão SD), Goldleaf ou outro instalador. Title ID: `0100000000ff3000`.
2. Copie os arquivos do jogo para `sdmc:/switch/megaton/` com:

   ```sh
   tools/switch/stage_sd.sh "/caminho/Fallout 3 goty" "mtp:/DBI MTP Responder/1: Cartão SD/switch/megaton"
   ```

   O script copia o `Fallout3.exe` patcheado, os INIs e a pasta `Data/`, conferindo tudo byte a byte.
3. Abra o Megaton no menu inicial. O primeiro boot compila shaders/pipelines; depois ele usa `mesa-cache/`.
4. No jogo, **L + R + direcional cima** abre o launcher (abas GAME, GRAPHICS, CONTROLS, PERF e TELEMETRY).

## Saves, mods e DLCs

- Saves feitos no port funcionam direto; saves de PC com mods precisam dos mesmos `.esm`/`.esp` em `Data/`.
- Os arquivos das DLCs do GOTY também precisam estar em `Data/`.

## Problemas comuns

| Problema | Solução |
| --- | --- |
| Não abre / tela preta | Confira `Fallout3.exe`, `Fallout_default.ini` e a pasta `Data/` completa; rode o `stage_sd.sh` de novo. |
| Script recusa o executável | Use o `Fallout3.exe` 1.7.0.3 exato, patcheado com o Fallout Anniversary Patcher. |
| Update diz `no internet connection` | Conecte o Wi-Fi e aperte **A** em **Update NSP** de novo. |
| Ainda com engasgos | Mantenha **Frame limit = 30** e **Graphics preset = low**; cartões SD lentos causam engasgos ao carregar. |
| Reportar bug | Use **Save telemetry** no launcher e anexe o relatório, ou o fluxo DBI MTP descrito na seção em inglês. |

O estado detalhado por região, limites conhecidos e o processo de build estão na seção em inglês acima e em
[`docs/PORT_STATE.md`](docs/PORT_STATE.md).

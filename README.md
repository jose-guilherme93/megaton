# Megaton — Fallout 3 for the Nintendo Switch 1

[![Listed on PlayPorted](https://playported.com/badge.svg)](https://playported.com/ports/3692-fallout-3/)

Fallout 3 (PC 1.7.0.3) recompiled to native ARM64 and running on the **Nintendo Switch 1** as an installable homebrew
application (NSP), with Direct3D 9 translated to Vulkan (Mesa NVK) and the game's data read from the SD card.

> **Status: playable at a locked 30 fps.** Boot, main menu, character creation, Vault 101, the Capital Wasteland, quests,
> combat, dialogue, death/reload, PC and port saves all work on hardware. The port is tuned for **30 fps (33 ms frames)**
> at stock clocks; the fresh-install default is `graphics=low` with `fps_limit=30`. Short hitches can still happen
> while the SD card streams a new cell or writes a save, and the far corners of the map and the DLC areas are not yet
> verified end to end.

**This project ships no game files.** The releases contain only the installer (`fo3.nsp`). You need your own legal copy
of Fallout 3 GOTY (PC 1.7.0.3, patched with the Fallout Anniversary Patcher) on the SD card.

## What you need

- A Nintendo Switch 1 with **Atmosphère + sigpatches** (homebrew NSPs need sigpatches to install and run).
- An NSP installer such as **DBI** (Goldleaf or another installer also works).
- A **microSD card of 10 GB or more** (the game data is about 8.7 GB).
- A PC with the **Fallout 3 GOTY 1.7.0.3** install patched by the **Fallout Anniversary Patcher** (the port is bound to
  that exact executable; `stage_sd.sh` checks its SHA-256 and refuses anything else).
- Internet on the Switch only for the in-launcher **Update NSP** feature (optional; you can always update manually from
  GitHub).

## Install and run (step by step)

1. **Install the app on the Switch.** Download `fo3.nsp` from the
   [latest release](https://github.com/jose-guilherme93/megaton/releases/latest), put the Switch in DBI's MTP mode (or
   copy the NSP to the SD card) and install `fo3.nsp` with DBI, Goldleaf or any NSP installer. Title ID
   `0100000000ff3000`. Installing the NSP does **not** include the game files.

2. **Copy your own game files to the SD card.** On the PC, clone this repository and run the staging script. It copies
   your patched `Fallout3.exe`, the INI presets (`Fallout_default.ini`, `Low.ini`, `Medium.ini`, `High.ini`,
   `VeryHigh.ini`) and the whole `Data/` folder to `sdmc:/switch/megaton/`, verifying every file byte by byte.

   With the Switch in DBI MTP mode:

   ```sh
   tools/switch/stage_sd.sh "/path/to/Fallout 3 goty" "mtp:/DBI MTP Responder/1: Cartão SD/switch/megaton"
   ```

   With the SD card mounted on the PC, pass the folder path instead:

   ```sh
   tools/switch/stage_sd.sh "/path/to/Fallout 3 goty" /media/$USER/SDCARD/switch/megaton
   ```

   If your patched executable is in a different place, pass `EXE=/path/to/Fallout3.exe` before the script. The script
   also copies the NRO for hbmenu users. The folder must end up like this:

   ```
   sdmc:/switch/megaton/
     Fallout3.exe              the patched 1.7.0.3
     Fallout_default.ini  Low.ini  Medium.ini  High.ini  VeryHigh.ini
     Data/                     Fallout3.esm, the .bsa archives, Shaders/, Video/, Music/, DLC files...
     megaton.nro               optional, for hbmenu
   ```

   Do **not** copy only `Fallout3.exe`: the `Data/` folder with your `.bsa` and `.esm` files is required.

3. **Start Megaton from the Switch home menu.** The first start creates `megaton.ini` and `megaton.log` in
   `sdmc:/switch/megaton/`, and the first boot compiles shaders/pipelines (the game may take a while before the main
   menu). Later boots reuse `sdmc:/switch/megaton/mesa-cache/` and are faster.

4. **Use the in-game menu / launcher.** While the game is running, press **L + R + D-pad Up** to open it. Press **B** or
   the same combo to close it. The launcher has three Pip-Boy-style tabs: switch with **L / R**, move with **Up / Down**,
   change a value with **Left / Right**, confirm with **A**, close with **B**.

   - **GAME** — **Resume game**, **Update NSP**, **Quit to home menu** (press **A** twice to confirm).
   - **GRAPHICS** — **Graphics preset**, **Frame limit**, **Antialiasing**.
   - **TELEMETRY** — **Stats overlay**, **Take screenshot**, **Save telemetry**, **Log size** (the running log and
     the archived sessions; past logs are kept in `logs/`, 3 sessions and 40 MB by default).
   - **Update NSP** — checks the latest GitHub release at boot. When a newer release exists, a banner appears at the top
     of the launcher; select **Update NSP** and press **A** to download `fo3.nsp`, install it over the current title and
     restart. With no update it shows **UP TO DATE**; **A** re-checks on demand. This needs the console connected to
     Wi-Fi/internet and the NSP installed on the **SD card**. If Wi-Fi is off, connect it and press **A** again; the
     banner shows the error reason.
   - **Stats overlay** — press **A** or **Left / Right** to switch it on or off. While it is on, it expands into nested
     toggles for **FPS**, **Frame time**, **GPU time**, **Memory**, **Clocks**, **Shaders**, and **Display**; turn each
     field on or off independently. The overlay appears in the top-left corner while playing.
   - **Frame limit** — off / **30** / 60. **30 is the default and recommended setting** for a flat 30 fps.
   - **Antialiasing** — off / FXAA / FXAA + sharpening.
   - **Graphics preset** — **low** / medium / high / ultra. Applies at the next start. Default is **low** (the frame
     rate holds there); **medium**, **high** and **ultra** look better but do more CPU work. The preset also sets the clocks:
     low/medium stock, high/ultra GPU/EMC boost (the CPU always stays at 1020 MHz).
   - **Take screenshot**, **Save telemetry**, **Quit to home menu**.
   - The launcher borrows a Pip-Boy/CRT look: rounded green bezel with corner screws, glass border, scanlines, a light
     phosphor grille and vignette. The retired **Skip intro** switch is no longer in the menu (the legacy `intro` key is
     still accepted in `megaton.ini`).
   - **Text fields:** when the game asks you to type (your character's name at the start, renames), the Switch
     software keyboard opens automatically. If you close it, press **Minus** to open it again. Accented letters are
     typed without the accent (the game's keyboard has no dead keys).

5. **Updating manually (fallback).** If the console is offline or you prefer DBI: download the new `fo3.nsp` from the
   [latest release](https://github.com/jose-guilherme93/megaton/releases/latest) and install it over the old one. Your
   saves and `sdmc:/switch/megaton/` game files are kept.

## Saves, mods and DLC

- Saves made in the port always match the installed files.
- Saves from a PC install with mods need the same `.esm`/`.esp` files copied to `sdmc:/switch/megaton/Data/`. The port
  scans `Data/` at startup and builds `plugins.txt` automatically; a save loaded without its plugins can run badly or
  loop on death.
- DLC files (`.esm`, `.bsa`, `Data/DLC...`) from GOTY must also be present in `Data/`.

## Troubleshooting

| Problem | What to do |
| --- | --- |
| Game does not start / black screen | Check that `sdmc:/switch/megaton/Fallout3.exe`, `Fallout_default.ini` and the full `Data/` folder exist (run `tools/switch/stage_sd.sh` again). |
| "wrong executable" during setup | Use the exact 1.7.0.3 `Fallout3.exe` patched with the Fallout Anniversary Patcher. |
| Update shows `no internet connection` | Connect the Switch to Wi-Fi, open the launcher and press **A** on **Update NSP** again. The boot check also waits a few seconds for Wi-Fi. |
| Still slow after the first walk | Let the shader cache compile once; keep **Graphics preset = medium** and **Frame limit = 30**; a slow SD card can cause streaming hitches. |
| Bug report | In the launcher use **Save telemetry**, or use the DBI MTP + AI workflow in [Report a bug quickly](#report-a-bug-quickly-dbi-mtp--ai). |

## Report a bug quickly (DBI MTP + AI)

You do not need to dig through logs by hand:

1. On the Switch, open **DBI**, enter **MTP responder** mode, connect the USB cable to the PC, and leave the console
   awake (home menu or launcher).
2. Ask your AI assistant, with access to this repository and the mounted MTP drive:

   > Connect to my Switch in DBI MTP mode, collect the newest `sdmc:/switch/megaton/megaton.log` (and the latest
   > `sdmc:/switch/megaton/telemetry/<date-time>/` bundle, if present), then open an issue at
   > `jose-guilherme93/megaton` using `.github/ISSUE_TEMPLATE/bug_report.md`.
   >
   > Read and synthesize the logs before posting: trim out noise and keep only relevant crash, error and warning lines
   > (the exception dump, `[vk]` errors, `[memmgr]`/`std::bad_alloc` failures, `[stall]`/hang lines and the final lines
   > around the failure). Ignore normal boot noise, routine `[perf]`/`[fs]` chatter and long repeated lines. Quote the
   > relevant lines verbatim, never invent versions, measurements or tests, and report what information is missing
   > instead of guessing.
3. Attach any telemetry report you want to share. Never upload game files, keys or saves (`Fallout3.exe`, `Data/`,
   `prod.keys`).

## Current state

Tested on Switch 1 hardware:

| Area | State |
| --- | --- |
| Boot and startup | ✅ main menu in ~23 s at 1280×720 (Vulkan/NVK, audio 48 kHz) |
| Gameplay | ✅ new game, character creation, Vault 101, Capital Wasteland, quests, combat, dialogue |
| Performance | ✅ **locked 30 fps (33 ms frames), default `fps_limit=30`**, `graphics=low` at stock clocks; `medium`/`high`/`ultra` run at more CPU cost. Uncapped: ~35–60 fps depending on the area |
| Saves | ✅ PC (1.7.0.3) and port saves; safe writes and `.bak` recovery |
| Menu / updater | ✅ in-game launcher (Game, Graphics, Perf, Telemetry tabs), self-update from GitHub releases |
| Rendering | ✅ D3D9 → Vulkan via vkd3d-shader, textures, movies, FXAA |
| Game data | ✅ all six retail archives plus DLC archives open and decode |
| Not verified yet | every corner of the map and all DLC areas played end to end; crash-free completion is still being confirmed |

### Where it runs today, region by region

| Region / area | State | What to expect |
| --- | --- | --- |
| Main menu, launcher | ✅ playable | ~23 s to the menu |
| Vault 101 (start, interiors) | ✅ playable | 30 fps locked, interiors reach 60 uncapped |
| Capital Wasteland (open world) | ✅ playable | 30 locked at `medium`; ~47–50 at `low`; short hitches while a cell streams |
| Megaton and its interiors | ✅ playable, heavy | the saloon with many NPCs runs ~25–30 fps |
| Rivet City | ⚠️ heavy | low fps under load; a pipeline-cache bug once drove it to 2 fps (bounded in the 2026-12-16 builds, not yet confirmed by a full session) |
| Downtown DC (Dupont, Farragut, Georgetown) | ⚠️ heavy | the most loaded exterior cells; watch `[perf]` and the pipeline counters |
| Death / reload with a heavy save | ❌ known bug | can freeze: script processing during the death save/load creates millions of blocks and exhausts the guest heap (guarded clean exit after 60 s) |
| Saves from a modded PC install | ⚠️ caution | they need the same `.esm`/`.esp` in `Data/`, or the game runs badly and can loop on death |
| DLC areas (Anchorage, The Pitt, Broken Steel, Point Lookout, Zeta) | ❓ not verified | the archives open and decode; the areas were not played end to end |
| Far corners of the map | ❓ not verified | |

The 30 fps figure is the tuning target: the recompiled x86 runs on one Cortex-A57 at 1020 MHz and the GPU usually waits
on the CPU, so the frame limiter keeps the frame time flat at 33 ms. The default clocks are the console's stock ones
(1020 MHz CPU, 384 MHz GPU, 1331 MHz memory handheld); raising them buys 60 fps indoors and in light scenes but costs
battery, and the GPU can be pushed to 921 MHz in `megaton.ini` if a scene is GPU-bound.

A development checkout can keep saves for every area in `savegames/` (not shipped): copy the matching `.fos` to
`sdmc:/switch/megaton/docs/My Games/Fallout3/Saves/` to be dropped straight into that region instead of playing there.

Known limits:

- The exact 1.7.0.3 patched executable is required (the recompiled code is bound to that binary).
- The Switch 1 process budget is ~3.2 GB (2.1 GB guest window + ~1 GB host heap); texture memory and the guest
  allocator are the tightest resources.
- Very slow SD cards and large save writes can still cause brief hitches; BSA read-ahead and a smoother limiter reduce
  them.

## Building from source

The recompiled code is generated from the executable; you need the same patched 1.7.0.3 `Fallout3.exe` and the Switch 1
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

For a release, bump `VERSION_TAG` in `port/switch/fo3/Makefile` (it is compared with the GitHub release tag by the
self-update check) and attach `dist/fo3.nsp` to the new GitHub release.

## How it works

- The x86 executable is lifted function by function (`tools/recomp.py`) and compiled to AArch64; there is no emulator or
  JIT.
- `port/recomp/pal_*.cpp` stands in for Windows: kernel, file system, DirectSound, DirectInput, COM; `pal_d3d9.cpp` turns
  D3D9 calls into a command ring that `renderer_vk.cpp` replays on Vulkan with the game's own shaders.
- `port/recomp/host_posix.cpp` owns the guest address space (a 2176 MB window carved out of the libnx heap).
- `port/recomp/host_window_switch.cpp` is the console layer: display window, audio, controller, clocks, settings,
  telemetry. `megaton_ui.cpp` draws the launcher; `megaton_updater.cpp` does the GitHub check/download/NCM install.
- Working notes, hardware measurements and history are in [`docs/PORT_STATE.md`](docs/PORT_STATE.md).

## Credits

Megaton is built on [fo3Ounce](https://github.com/Bugel/fo3Ounce) and [fnvOunce](https://github.com/Bugel/fnvOunce),
which build on [f3_decomp](https://github.com/momusdigital/f3_decomp) and
[fnv_decomp](https://github.com/momusdigital/fnv_decomp). Vulkan shader translation uses
[vkd3d-shader](https://gitlab.winehq.org/wine/vkd3d); packaging uses
[hacBrewPack](https://github.com/rlaphoenix/hacBrewPack).

No game code or data is distributed here. Fallout 3 is a trademark of Bethesda Softworks; this project is not affiliated
with or endorsed by Bethesda. You need your own legal copy of the game.

License: see [LICENSE](LICENSE) and [NOTICE](NOTICE).

---

## Português — como jogar (passo a passo)

**Estado: jogável a 30 fps travados.** O jogo roda no Nintendo Switch 1 como NSP homebrew, com os arquivos do seu
Fallout 3 no cartão SD. A instalação nova já vem com `graphics=low`, `fps_limit=30` e os **clocks de fábrica**
(1020 MHz CPU, 384 MHz GPU, 1331 MHz memória no portátil); o menu do launcher permite mudar o preset, o limite e reduzir
efeitos na aba PERF. Pode haver engasgos curtos quando o SD carrega uma célula nova ou grava um save, e o mapa
inteiro/DLCs ainda não foram testados de ponta a ponta. O estado por região está na tabela em inglês
("Where it runs today, region by region"): Vault 101, Capital Wasteland e Megaton jogáveis; Rivet City e o centro de DC
mais pesados; morte/recarregar com save pesado ainda pode travar; DLCs não verificados de ponta a ponta.

### O que você precisa

- Switch 1 com **Atmosphère + sigpatches**.
- Um instalador de NSP, como o **DBI** (ou Goldleaf).
- **Cartão microSD de 10 GB ou mais** (os dados do jogo ocupam cerca de 8,7 GB).
- Seu **Fallout 3 GOTY 1.7.0.3** (Steam/GOG) **patcheado com o Fallout Anniversary Patcher**. O port exige exatamente
  esse executável; o script confere o SHA-256 e recusa qualquer outro.
- Internet no Switch apenas para o **Update NSP** pelo launcher (opcional; dá para atualizar manualmente pelo GitHub).

### Instalação

1. **Instale o NSP:** baixe `fo3.nsp` da [última release](https://github.com/jose-guilherme93/megaton/releases/latest)
   e instale pelo DBI (MTP ou cartão SD), Goldleaf ou outro instalador. Title ID: `0100000000ff3000`. O NSP contém só o
   aplicativo — não contém os arquivos do Fallout 3.

2. **Copie os arquivos do jogo para o cartão SD.** No PC, clone este repositório e rode:

   ```sh
   tools/switch/stage_sd.sh "/caminho/Fallout 3 goty" "mtp:/DBI MTP Responder/1: Cartão SD/switch/megaton"
   ```

   Se o cartão estiver montado no PC, troque o segundo argumento pelo caminho da pasta (ex.:
   `/media/$USER/SDCARD/switch/megaton`). Se o `Fallout3.exe` patcheado estiver em outro lugar, passe
   `EXE=/caminho/Fallout3.exe`. O script copia o executável, os INIs (`Fallout_default.ini`, `Low.ini`, `Medium.ini`,
   `High.ini`, `VeryHigh.ini`) e a pasta `Data/` inteira, conferindo cada arquivo byte a byte.

   No cartão precisa existir:

   ```
   sdmc:/switch/megaton/
     Fallout3.exe
     Fallout_default.ini  Low.ini  Medium.ini  High.ini  VeryHigh.ini
     Data/                     Fallout3.esm, os .bsa, Shaders/, Video/, Music/, DLCs...
     megaton.nro               opcional, para abrir pelo hbmenu
   ```

   Copiar só o `Fallout3.exe` não funciona: a pasta `Data/` com os `.bsa` e `.esm` do seu jogo é obrigatória.

3. **Abra o Megaton no menu inicial do Switch.** Na primeira vez ele cria `megaton.ini` e `megaton.log` em
   `sdmc:/switch/megaton/` e compila shaders/pipelines (a primeira carga demora mais). Depois usa o cache em
   `sdmc:/switch/megaton/mesa-cache/`.

4. **Menu do launcher:** dentro do jogo, aperte **L + R + direcional para cima**. Feche com **B** ou o mesmo combo.
   O launcher tem três abas estilo Pip-Boy: troque com **L / R**, ande com **Cima / Baixo**, mude um valor com
   **Esquerda / Direita**, confirme com **A**, feche com **B**.

   - **GAME** — **Resume game**, **Update NSP**, **Quit to home menu** (aperte **A** duas vezes para confirmar).
   - **GRAPHICS** — **Graphics preset**, **Frame limit**, **Antialiasing**.
   - **TELEMETRY** — **Stats overlay**, **Take screenshot**, **Save telemetry**, **Log size** (o log atual e as
     sessões arquivadas; os logs antigos ficam em `logs/`, 3 sessões e 40 MB por padrão).
   - **Update NSP** — verifica a última release do GitHub ao iniciar o jogo. Se houver uma release mais nova, aparece um
     banner no topo do launcher; selecione **Update NSP** e aperte **A** para baixar o `fo3.nsp`, instalar por cima e
     reiniciar. Se estiver em dia, mostra **UP TO DATE**; **A** força uma nova checagem. Precisa de Wi-Fi/internet no
     console e do NSP instalado no **cartão SD** (Atmosphère + sigpatches). Se estiver sem internet, conecte o Wi-Fi e
     aperte **A** de novo — o banner mostra o motivo do erro.
   - **Stats overlay** — aperte **A** ou **Esquerda / Direita** para ligar ou desligar. Enquanto está ligado, abre
     opções aninhadas para **FPS**, **Frame time**, **GPU time**, **Memory**, **Clocks**, **Shaders** e **Display**;
     cada campo pode ser ligado/desligado separadamente. O overlay aparece no canto superior esquerdo durante o jogo.
   - **Frame limit** — off / **30** / 60. **30 é o padrão e o recomendado** para 30 fps estáveis.
   - **Antialiasing** — off / FXAA / FXAA + sharpening.
   - **Graphics preset** — **low** / medium / high / ultra. Aplica na próxima inicialização. O padrão é **low** (é onde
     o frame rate segura); **medium**, **high** e **ultra** ficam mais bonitos, mas exigem mais da CPU. O preset também define os
     clocks: low/medium de fábrica, high/ultra com boost de GPU/EMC (a CPU fica sempre em 1020 MHz).
   - **Take screenshot**, **Save telemetry**, **Quit to home menu**.
   - O visual do launcher imita um Pip-Boy/CRT: moldura verde arredondada com parafusos nos cantos, borda de vidro,
     scanlines, grade de fósforo suave e vinheta. O antigo **Skip intro** saiu do menu (a chave legada `intro` continua
     aceita no `megaton.ini`).
   - **Campos de texto:** quando o jogo pedir para digitar (o nome do personagem no começo, renomear), o teclado do
     Switch abre sozinho. Se você fechar, aperte **Minus** para abrir de novo. Letras acentuadas entram sem o acento
     (o teclado do jogo não tem teclas mortas).

5. **Atualização manual (se preferir ou estiver sem internet):** baixe o `fo3.nsp` novo da
   [última release](https://github.com/jose-guilherme93/megaton/releases/latest) e instale por cima pelo DBI. Seus saves e
   a pasta `sdmc:/switch/megaton/` são preservados.

### Saves, mods e DLCs

- Saves feitos no port funcionam direto.
- Saves de PC com mods precisam dos mesmos `.esm`/`.esp` copiados para `sdmc:/switch/megaton/Data/`; o port monta o
  `plugins.txt` sozinho. Carregar um save sem os plugins pode deixar o jogo lento ou travar na morte.
- Os arquivos de DLC do GOTY (`.esm`, `.bsa`, `Data/DLC...`) também precisam estar em `Data/`.

### Problemas comuns

| Problema | Solução |
| --- | --- |
| Não abre / tela preta | Confira `sdmc:/switch/megaton/Fallout3.exe`, `Fallout_default.ini` e a pasta `Data/` completa; rode o `stage_sd.sh` de novo. |
| Script recusa o executável | Use o `Fallout3.exe` 1.7.0.3 exato, patcheado com o Fallout Anniversary Patcher. |
| Update diz `no internet connection` | Conecte o Switch no Wi-Fi, abra o launcher e aperte **A** em **Update NSP** de novo. |
| Ainda com engasgos | Deixe o cache de shaders compilar na primeira vez; mantenha **Frame limit = 30** e **Graphics preset = medium**; cartões SD lentos podem causar engasgos ao carregar células. |
| Reportar bug | Use **Save telemetry** no launcher, ou siga o fluxo DBI MTP + IA em “Reportar um bug rapidamente” abaixo. |

### Reportar um bug rapidamente (DBI MTP + IA)

Você não precisa garimpar logs na mão:

1. No Switch, abra o **DBI**, entre no modo **MTP responder**, conecte o cabo USB ao PC e deixe o console desperto
   (menu inicial ou launcher).
2. Peça para sua IA, com acesso a este repositório e à unidade MTP montada:

   > Conecte no meu Switch pelo modo MTP do DBI, colete o `megaton.log` mais recente em `sdmc:/switch/megaton/` (e o
   > último pacote em `sdmc:/switch/megaton/telemetry/<data-hora>/`, se existir) e abra uma issue em
   > `jose-guilherme93/megaton` usando `.github/ISSUE_TEMPLATE/bug_report.md`.
   >
   > Leia e sintetize os logs antes de publicar: remova o ruído e mantenha só as linhas relevantes de crash, erro e
   > aviso (dump da exceção, erros `[vk]`, falhas de `[memmgr]`/`std::bad_alloc`, linhas de `[stall]`/travamento e as
   > últimas linhas em volta da falha). Ignore o ruído normal de boot, linhas rotineiras de `[perf]`/`[fs]` e
   > repetições longas. Cite as linhas relevantes literalmente, nunca invente versões, medições ou testes, e informe o
   > que estiver faltando em vez de adivinhar.
3. Anexe o relatório de telemetria que quiser compartilhar. Nunca envie arquivos do jogo, chaves ou saves
   (`Fallout3.exe`, `Data/`, `prod.keys`).

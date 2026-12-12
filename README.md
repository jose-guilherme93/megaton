> **This repository is the Nintendo Switch 1 port.** It is based on [Bugel/fo3Ounce](https://github.com/Bugel/fo3Ounce),
> the Switch 2 port, and the text below describes that base port and its build steps, which the Switch 1 build shares.
> The Switch 1 target lives in [`port/switch/`](port/switch/) (details in [`port/switch/README.md`](port/switch/README.md)):
> a 2 GB guest window, a 1280x720 window, Vulkan through Mesa NVK, and an installable NSP titled `0100000000ff3000`
> that reads the game files from `sdmc:/switch/fo3/`.

# Fallout 3 for Switch 2

Fallout 3 running natively on the Nintendo Switch 2 as homebrew.

The original PC `Fallout3.exe` is statically recompiled to native ARM64 code: no emulator, no JIT. A platform layer
stands in for Windows, Direct3D 9 (rendered through Vulkan) and DirectSound. It is the same recompiler and platform
layer as [fnvOunce](https://github.com/Bugel/fnvOunce), the Fallout: New Vegas port.

**Status:** version 1.11.

You need your own PC copy of the game preferably from GOG. This project contains no game files.

## Setup

### What you need

- A Switch 2 that can run homebrew (hbmenu through kaiHEN).
- An SD card with about 10 GB free (FAT32 or exFAT).
- Your own PC copy of Fallout 3, version 1.7.0.3 (the GOG release works as installed; a
  Steam copy must be downgraded first, see below).
- `fo3.nro` from a release, or one you built (see below).

### Install

1. On the SD card, make the folder `switch/fo3/`.
2. Copy these into it:
   - `fo3.nro`
   - `Fallout3.exe` from your game folder
   - `Fallout_default.ini` from your game folder (the game does not start without it)
   - the whole `Data` folder from your game folder
3. You should end up with:

   ```
   sdmc:/switch/fo3/fo3.nro
   sdmc:/switch/fo3/Fallout3.exe
   sdmc:/switch/fo3/Fallout_default.ini
   sdmc:/switch/fo3/Data/
   ```

A card reader is much faster than FTP for the 9 GB of game data.

### Run

Start hbmenu through kaiHEN (hold R while starting a game), then pick **Fallout 3 (native port)**. The screen stays
dark for a few seconds while it loads. Close it from the HOME menu.

### Settings

`sdmc:/switch/fo3/fo3_settings.ini` is created on first start. Edit it and restart the game:

| Option | Meaning |
| --- | --- |
| `graphics=high` | `low`, `medium`, `high` (default) or `ultra` |
| `show_fps=0` | `1` shows an fps counter in the corner |
| `threads=1` | runs AI, particles and animation on extra cores (`0` turns it off) |
| `profile=1` | writes performance info to `fo3.log` (`0` turns it off) |

Saves are in `sdmc:/switch/fo3/docs/My Games/Fallout3/`. To update, replace only `fo3.nro`; your saves and data stay.

If something goes wrong, `sdmc:/switch/fo3/fo3.log` has the log of the last run. If the game freezes,
`sdmc:/switch/fo3/fo3_hang.log` says where each game thread was stuck.

## Building from source

Needs Linux with Python 3, git, podman, LLVM (for `llvm-objdump`) and mingw-w64 (for the Windows headers). On
Debian or Ubuntu: `sudo apt install python3 git podman llvm mingw-w64`.

You also need your own `Fallout3.exe`, version 1.7.0.3: the GOG file works as installed; the Steam file (1.7.0.4)
must be downgraded first (see f3_decomp's README). `python3 tools/exe_check.py /path/to/Fallout3.exe` must print
`probes matched: 16/16`.

The recompiler reads the game's function list from [f3_decomp](https://github.com/momusdigital/f3_decomp), cloned
next to this folder:

```bash
git clone https://github.com/Bugel/fo3Ounce
git clone https://github.com/momusdigital/f3_decomp      # must sit next to fo3Ounce (or set FNV_DECOMP=/path)
cd fo3Ounce
python3 tools/exe_check.py /path/to/Fallout3.exe                         # must say: probes matched: 16/16
podman build -t fnv-ounce -f tools/switch2/Containerfile tools/switch2   # once: the Switch toolchain
sh tools/switch2/build_vkd3d.sh                                           # once: the shader translator, for Switch
python3 tools/recomp.py --exe /path/to/Fallout3.exe                       # recompile the game code (out/recomp)
python3 tools/gen_import_table.py --exe /path/to/Fallout3.exe             # tables the platform layer includes
python3 tools/gen_com_tables.py
python3 tools/gen_d3d9_caps.py
sh tools/switch2/build.sh port/switch2/fo3 make -j8                      # port/switch2/fo3/fo3.nro
```

The first build compiles everything and takes a while; the compiler needs 1–2 GB of RAM per job.
`sh tools/switch2/build.sh port/switch2/fo3 make TSO=0 -j8` builds without the x86 store order (see fnvOunce's
changelog; run `make clean` the same way first when switching, since make does not notice the change).

## Fallout 3 for the Nintendo Switch 1

A native port for the **Nintendo Switch 1** lives in [`port/switch/`](port/switch/): the same recompiled game and
platform layer, but the console host is the Switch 1 one (guest window of 2 GB, `-D__SWITCH__`, Cortex-A57, 1280x720
window, Vulkan via Mesa NVK on `VK_NN_vi_surface`, CPU clock 1785 MHz).

```bash
python3 tools/recomp.py --exe /path/to/Fallout3_1703.exe --shards 64
python3 tools/gen_import_table.py --exe /path/to/Fallout3_1703.exe
python3 tools/gen_com_tables.py
python3 tools/gen_d3d9_caps.py
sh tools/switch/build.sh port/switch/fo3 make -j6          # -> port/switch/fo3/fo3.nro
sh tools/switch/build_vkd3d.sh                             # the vkd3d-shader translator
sh tools/switch/build_hacbrewpack.sh                       # hacBrewPack -> local/tools/hacbrewpack
sh tools/switch/make_nsp.sh                                # -> dist/fo3.nsp (title 0x0100000000ff3000)
sh tools/switch/stage_sd.sh /mnt/sd/switch/fo3            # the game files on the SD card
```

The installable NSP (`dist/fo3.nsp`) holds the application only; the game files stay on the SD card at
`sdmc:/switch/fo3/`: the patched `Fallout3.exe` (1.7.0.3, not part of this repository), `Fallout_default.ini` and the
`Data/` folder of your own retail copy. See [`port/switch/README.md`](port/switch/README.md) for the details.

## Credits

Built on [f3_decomp](https://github.com/momusdigital/f3_decomp), the community decompilation of the game, coordinated
on [f3decomp.com](https://f3decomp.com); its contributors are listed in its CREDITS.md. The recompiler and platform
layer come from [fnvOunce](https://github.com/Bugel/fnvOunce), which builds on
[fnv_decomp](https://github.com/momusdigital/fnv_decomp).

Fallout 3 belongs to its owners: Bethesda Game Studios developed it and Bethesda Softworks published it. This project
is not affiliated with or endorsed by them.

## License

[GPL-3.0](LICENSE), for this project's own code only. It grants nothing in the game or its files.

# AGENTS.md — Working on Megaton

This repository contains **Megaton**, a native recompilation of Fallout 3 (PC 1.7.0.3) for the **Nintendo Switch 1**
(installable NSP, Direct3D 9 translated to Vulkan through NVK). This file is for AI agents — and humans — who modify,
triage, or manage the project.

The first priority is **stability of the Switch 1 port**. Performance, features, and convenience never justify an
unverified build. When a request conflicts with the rules below, stop and flag the conflict before changing code.

## 1. Read first

- [`README.md`](README.md) — what works, install steps, build steps, user-facing behavior.
- [`docs/PORT_STATE.md`](docs/PORT_STATE.md) — working memory: measured numbers, hardware budget, fragile subsystems,
  root causes already found, and levers already rejected. Read it before touching memory, threads, rendering, the
  updater, or the allocator.
- [`CONTRIBUTING.md`](CONTRIBUTING.md) — issue and pull-request expectations.
- [`.github/ISSUE_TEMPLATE/bug_report.md`](.github/ISSUE_TEMPLATE/bug_report.md) — required structure when filing or
  asking for a bug report.

## 2. Non-negotiable stability rules

1. **Never deliver a release without multiple hardware test passes.** A build that compiles, or that booted once on
   someone's console, is not deliverable. Follow section 3 and the release checklist in section 4. If any required
   test did not run on final-build hardware, the build is **unverified**: do not tag it, do not publish it, do not call
   it stable, and tell the maintainer exactly what is missing.
2. **Real Switch 1 hardware is the only proof.** Emulators, unit-level checks, compilation success, and code reading
   do not establish stability. Every claim of "fixed", "stable", "locked 30 fps", or "tested" needs the tested
   commit, configuration, and log/telemetry or measurement that backs it.
3. **Change one variable per build.** Isolate changes (preset, clamps, heap split, flags, GPU options). Keep the
   previous known-good NSP on the SD card for rollback. Do not bundle an unrelated change into a validation run.
4. **Defaults are part of the contract.** Current defaults must stay unless a change is explicitly requested,
   justified, and tested as a release-level change:
   - `graphics=medium`, `fps_limit=30`, `aa=fxaa`, `intro=1`, `frames_ahead=2`, `threads=1`
   - `barriers=all`, `layouts=general`, `mem_guard=0`, `profile=0`
   - `cpu_mhz=1020`, `gpu_mhz=0` (mode maximum: 384 handheld / 768 docked), `emc_mhz=1600`
   - build flags: `TSO=0`, `OPT=-O3`, `PGO=off`, `WINDOW_MB=2176`, `HOST_MB=992`
   - The fresh install must remain tuned for a steady 30 fps at stock clocks.
5. **Respect the fixed memory budget.** The Switch 1 process budget is about **3285 MB**. The current split is
   `2176 MB` guest window + `992 MB` host heap = `3168 MB`, leaving roughly `105 MB` for NVK/nvmap/loader. Measured
   peaks already reached the host heap ceiling in long sessions; finished thread stacks are freed and pipelines are
   evicted at 900/850 MB. Do not enlarge a heap, stack, or texture cache without measuring a long session and proving
   the total still fits. Do not weaken the guest allocator's four-way block identity check or remove guards to gain
   performance.
6. **Do not re-try rejected levers without new evidence.** PGO on device, `barriers=fine` / `layouts=optimal` as
   defaults, 1785 MHz CPU as default, shrinking the host heap below ~1 GB, and the other failures recorded in
   `docs/PORT_STATE.md` all have known failure modes. Revisiting one requires an isolated experiment, serial log, and
   a documented reason it is different this time.
7. **Never publish game data, keys, or generated artifacts.** Never commit, attach, or upload `Fallout3.exe`,
   `Data/`, `*.esm`, `*.bsa`, console keys, `local/`, generated `out/recomp`, `dist/` NSPs, or `port/switch/fo3` build
   outputs. The repository is GPL-3.0 for original work only; see `LICENSE` and `NOTICE`. Release assets contain only
   the installer `fo3.nsp`, built by the maintainer from tested sources.
8. **Version and updater integrity.** `VERSION_TAG` in `port/switch/fo3/Makefile` (currently `v0.2-alpha`) is
   compiled into `megaton_updater.cpp` and compared with the GitHub release tag by the self-update check. Bump it only
   as part of a completed release, rebuild `megaton_updater.o`, and tag only after the release checklist passes.
   Do not create tags, releases, or update banners on an unverified build.
9. **Evidence, not adjectives.** Do not fabricate tests, logs, or measurements, and do not summarize a log with words
   that hide the exact error. Record the console, firmware/Atmosphère, config, build, and conditions next to results.
   If something was not tested, write "not tested on hardware" and list the pending checks.
10. **Preserve the user's work.** Inspect `git status` and `git diff` before editing. Do not revert, overwrite, or
    rewrite history, and do not run destructive cleanup on files you did not create. Keep changes consistent with the
    surrounding code and update `docs/PORT_STATE.md` for new findings and measurements.

This repository targets **Switch 1** (`port/switch/fo3`, `port/recomp`). `port/switch2/` and `tools/switch2/` are
inherited from the upstream Switch 2 base and are not the target of this project; do not build or release from them.

## 3. Hardware test matrix (multiple passes)

A "pass" means an independent build install, boot, and play session on a real Switch 1 using the final commit and
final configuration. Before delivering a build, run **at least two complete passes on the final build**, with
**at least one cold shader-cache boot and one warm-cache boot**, and include a longer session. If the change affects
intermittent behavior, memory, or the updater, or if this is a public release, add more passes until the evidence is
repeatable. The same commit and configuration must be used for the build that ships.

Minimum checks on every pass:

| Area | Required checks |
| --- | --- |
| Build | Clean build from source succeeds; no generated/game/key files staged; build log shows no new warnings/errors in touched code |
| Boot | Cold cache (fresh install or cache moved aside) reaches the main menu; warm boot uses `mesa-cache/` and is faster; no unexpected `crash_log` or hang log |
| Gameplay | New game → character creation → Vault 101 → exit to Capital Wasteland; walk/traverse; enter and leave interiors; save and reload a port save; load a PC 1.7.0.3 save; die and reload; fast travel |
| Heavy cells | Megaton, Rivet City, and downtown cells (Dupont Circle, Farragut West) — watch fps/frame time and `[memmgr]` heap lines; include any area related to the issue or change |
| Presets/display | Default `graphics=medium` + `fps_limit=30`; at least `low` and `high` (add `ultra` if memory, textures, shaders, or renderer are touched); `aa=off/fxaa/fxaa+`; FPS counter and Stats overlay |
| Launcher | `L + R + D-pad Up` opens/closes the menu; settings persist after restart; Save telemetry; screenshot; quit; update check/banner |
| Stability/memory | Session of at least 30 minutes or multiple cell loads/deaths/saves; no `std::bad_alloc`, no `[memmgr]` host heap at ~99 %, no hang; telemetry bundle written at exit |
| Audio | Music and radio transitions work without multi-second stalls; audio has no dropouts/glitches introduced by the change |
| Crash path | If touched: `megaton.log` contains the fault report, `megaton_hang.log` is written on a hang, telemetry bundle contains logs and settings |

Targeted rows when the corresponding subsystem is touched:

- **Updater/network/install:** boot online and offline, manual check/retry, update banner, download `fo3.nsp` + NCM/NS
  install + reboot, preserves saves/game files, and the SD NSP/or previous NSP rollback path.
- **Filesystem/SD/BSA:** `stage_sd.sh` byte-for-byte verification, read-ahead cache correctness and
  `FNV_BSA_READAHEAD_KB` edge cases, save write/reload, path/case handling, `[fs] slow read`/`[stall]` behavior with a
  slower card if available.
- **Renderer/D3D9/Vulkan/shaders:** cold and warm pipeline/shader caches, all graphics presets (including ultra if
  applicable), FXAA modes, movies/video, textures, overlays/menu surfaces, and visual screenshots compared against the
  previous NSP.
- **Recompiler/generated shards:** regenerate with `tools/recomp.py`, verify affected routines, and run the full
  gameplay matrix; compile-only changes are not validated.
- **Threads/allocator/memory:** long session, death/menu reloads, DLC/master loads if data is present, `mem_guard=1`
  as a separate diagnostic run (not the default), and host/guest heap logs.
- **Input/platform layer:** launcher combo, in-game controls, audio device, HOME/dock clock re-application, and
  shutdown/reboot behavior.

Record for each pass: date, commit, build config, Switch model, firmware/Atmosphère, SD card, graphics preset/AA/fps
limit, duration, areas played, result (pass/fail), and paths/links to logs and telemetry. If a test fails or data is
inconclusive, fix and restart the affected pass; do not average a failure away.

## 4. Release checklist

A release is a maintainer action after all of the following are true:

- [ ] Scope is isolated and reviewed; one variable per build; previous known-good NSP kept for rollback.
- [ ] Clean source build succeeds from the release commit; `git status`/diff contain no generated, game, key, or
      local files.
- [ ] Defaults match section 2, or the default change was explicitly requested, justified, and tested.
- [ ] At least **two complete hardware passes of the final build** (cold + warm shader cache) plus the long-session
      check passed; every required row for touched subsystems passed multiple times.
- [ ] Evidence is recorded: exact commit, config, firmware/Atmosphère, logs/telemetry, before/after fps/frame-time and
      heap numbers where relevant, and any known failures.
- [ ] If releasing: `VERSION_TAG` (and `APP_VERSION` if applicable) in `port/switch/fo3/Makefile` bumped and consistent
      with the GitHub tag, release built from the same commit; manual install over the old NSP and the self-update
      path tested when applicable; saves and `sdmc:/switch/megaton/` game files survive.
- [ ] `README.md`, `docs/PORT_STATE.md`, and user-facing notes updated when behavior, defaults, installation, or known
      limits changed.
- [ ] Release notes state unverified areas honestly (for example far map corners and DLC areas not played end to end);
      do not claim crash-free completion beyond evidence.
- [ ] Release assets contain only `dist/fo3.nsp` (no game files, no keys). Tag and publish only after the build and
      checks above.

If any item is missing, the build stays unverified: stop, do not tag or publish, and tell the maintainer what remains.

## 5. Managing issues and pull requests

- Use [`.github/ISSUE_TEMPLATE/bug_report.md`](.github/ISSUE_TEMPLATE/bug_report.md) for every bug/crash/performance
  report. AI agents filing an issue must fill the template with verified facts, write `not provided` for unknowns,
  quote logs verbatim, remove markdown artifacts, and never invent versions or measurements.
- A useful report needs version, configuration, location, steps, and the log/telemetry tail. If any are missing, ask
  for them before speculating about a cause. Check `docs/PORT_STATE.md` for already-known issues and rejected levers
  before proposing a fix.
- Reproduce and verify on hardware. Close an issue only after the fix is confirmed on the tested build; link the
  commit and evidence. Do not close based on a compile, an emulator, or "cannot reproduce".
- Keep pull requests focused, small, and reversible. Include the test matrix results and evidence; unverified changes
  stay draft and must not be merged as release-ready. Do not add unrelated refactors or formatting churn.
- New findings, root causes, measurements, and rejected experiments go into `docs/PORT_STATE.md` with their
  conditions and numbers.

## 6. Build, deploy, and diagnostics

The recompiled shards are generated from the user's own patched executable and are git-ignored.

```sh
# From README "Building from source"; run from the repository root.
python3 tools/recomp.py --exe /path/to/Fallout3_1703.exe --shards 64
python3 tools/gen_import_table.py --exe /path/to/Fallout3_1703.exe
python3 tools/gen_com_tables.py
python3 tools/gen_d3d9_caps.py
sh tools/switch/build_vkd3d.sh
sh tools/switch/build.sh port/switch/fo3 make -j6      # containerized toolchain
sh tools/switch/build.sh port/switch/fo3 make fo3.nso
sh tools/switch/build_hacbrewpack.sh                   # once, into local/tools/
sh tools/switch/make_nsp.sh                            # -> dist/fo3.nsp
```

- The Switch 1 toolchain runs through `tools/switch/build.sh` (podman image `fo3-switch-dev`). The Switch 2 files
  under `tools/switch2/` and `port/switch2/` are not the target.
- Install the NSP over DBI's MTP or manually; `tools/switch/stage_sd.sh` copies game files and verifies every file
  byte for byte. **Never trust an SD write:** DBI MTP refuses to overwrite existing files (delete first) and large
  writes can truncate silently, so read back and compare. Always verify the installed NSP/file before testing.
- On the console, files live in `sdmc:/switch/megaton/`: `megaton.ini` (settings), `megaton.log` (flushed every frame
  with `crash_log=on`), `megaton_hang.log` (watchdog stack dump on a hang), `telemetry/<date-time>/` (full bundle at
  exit; the launcher's Save telemetry writes the small report), `screenshots/`, `mesa-cache/` (Mesa Fossilize and
  `megaton.pcache` pipeline caches), and the save folder. Game files (`Fallout3.exe`, INIs, `Data/`) must be present
  and legal; never commit them.
- Diagnostics: enable `stats=1` for the on-screen stats panel, `profile=1` for periodic per-function profiling, and
  inspect `[perf]`, `[memmgr]`, `[fs]`, `[stall]`, `[vk]` lines in `megaton.log`. Use `FNV_BSADBG=1`,
  `FNV_MEM_GUARD=1`, or `mem_guard=1` only as isolated diagnostic runs, never as new defaults. Remove temporary
  debug logging before proposing a change unless it is genuinely useful and low-cost.
- Allocator changes must preserve the slab/size-class invariants and four-way block identity check described in
  `docs/PORT_STATE.md`; memory, thread, and renderer changes need the long-session memory checks.

If your agent environment cannot build, deploy to a Switch, or run the hardware matrix, you may still make a scoped
code or documentation change when asked, but mark it clearly as **not hardware-tested**, do not bump `VERSION_TAG`
or create tags/releases, and report the exact pending tests to the maintainer. Never claim a release is ready from a
compile-only environment.

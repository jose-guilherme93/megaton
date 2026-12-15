# Contributing to Megaton

Megaton is a Fallout 3 (PC 1.7.0.3) recompilation for the Nintendo Switch 1. The port runs inside a tight hardware and
memory budget, so **stability comes before performance and features**. Everyone contributing — humans and AI agents —
must read [`AGENTS.md`](AGENTS.md) and follow its stability and testing rules.

## Before you start

- Read [`README.md`](README.md), [`docs/PORT_STATE.md`](docs/PORT_STATE.md), and [`AGENTS.md`](AGENTS.md).
  `docs/PORT_STATE.md` is the project's working memory: measured numbers, fragile subsystems, fixes, and experiments
  that were rejected. Do not re-try a rejected lever without new evidence and an isolated test plan.
- License: the original code, tools, and documentation are GPL-3.0 (see [`LICENSE`](LICENSE) and [`NOTICE`](NOTICE)).
  Fallout 3, its executable, and its data belong to their owners and are not part of this repository.
- Never commit, upload, or attach to an issue/PR: `Fallout3.exe`, `Data/`, `*.esm`, `*.bsa`, console keys or
  `prod.keys`, built NSP/NRO binaries, or generated lifted sources from `out/`. `out/`, `dist/`, `local/`, and the
  build outputs are git-ignored for a reason. Releases contain only the installer `fo3.nsp` and are published by the
  maintainer after the release checklist in `AGENTS.md` is complete.

## Reporting bugs (humans and AI agents)

Use the issue template at
[`.github/ISSUE_TEMPLATE/bug_report.md`](.github/ISSUE_TEMPLATE/bug_report.md). On GitHub it is pre-selected when you
open a new issue; fill in every section and keep the headings.

What makes a report useful:

- **Megaton version / release tag**, Switch firmware and Atmosphère version, handheld/docked, and the relevant
  `megaton.ini` settings (`graphics`, `fps_limit`, `aa`, etc.).
- **Exact steps and location**, including whether the save came from a PC install or the port, and whether mods or
  DLCs are involved.
- **Logs and telemetry**: `megaton.log` (at least the last 100 lines around the problem), `megaton_hang.log` if it
  hung, and the `telemetry/<date-time>/` folder. In the game, press **L + R + D-pad Up**, use **Save telemetry**,
  and exit normally so the full bundle is written. Drag files into the issue, or paste the relevant log tail in a
  code block if upload is unavailable.
- **Exact error lines and measurements** (`[memmgr]`, `[vk]`, `[perf]`, `[stall]`, crash registers), copied verbatim.

For AI agents specifically:

- Read `.github/ISSUE_TEMPLATE/bug_report.md` and reproduce its structure in the issue body. Use only verified
  facts; write `not provided` for unknown fields. Never invent versions, settings, reproduction steps, or logs.
- Keep log excerpts exact. Do not add generic AI commentary, apologies, or unlabelled speculation; put hypotheses in
  the dedicated section and label them as hypotheses.
- Remove copied markdown artifacts such as `[span_3](start_span)`.
- Search existing issues first and mention duplicates instead of opening another one. One problem per issue.
- English, Portuguese, or Spanish are all fine.
- Do not include game files or console keys.

Triage: an issue is not "fixed" because a patch compiles or a developer cannot reproduce it. Close it only after the
fix has been verified on Switch 1 hardware with the reporter's configuration or an equivalent one, and reference the
tested commit.

## Contributing code

1. **Discuss or open an issue first** for anything that changes behavior, defaults, memory layout, rendering, the
   updater, or the build.
2. **Keep the change small and isolated.** One logical change per PR; do not mix refactors, formatting, and behavior
   changes. Test one variable per build and keep the previous known-good NSP on the SD card for rollback.
3. **Build from source** using the instructions in the README "Building from source" section. You need your own
   patched `Fallout3.exe`, the Switch 1 toolchain container, and local keys for packaging. Generated files
   (`out/recomp`, NSP/NRO, `local/`) stay out of git.
4. **Test on real Switch 1 hardware.** Compiling and an emulator are not validation. At minimum follow the hardware
   test matrix in `AGENTS.md` (multiple passes: cold and warm shader cache, gameplay, saves, deaths, heavy cells,
   presets, launcher, and a longer session), plus the specific checks for any subsystem you touched.
5. **Provide evidence in the PR:** the exact commit/build, what was tested, firmware/Atmosphère, configuration,
   before/after numbers (fps, frame times, heap use, stall lengths), log/telemetry excerpts, and any known failures.
   If you could not test on hardware, say so explicitly and keep the PR as a draft; do not claim it is ready to
   release.
6. **Update `docs/PORT_STATE.md`** when you add a measurement, find a root cause, change a default or memory split,
   or reject an experiment. Record the conditions next to the numbers.
7. **Do not bump `VERSION_TAG` or create tags/releases** unless you are coordinating a release with the maintainer.
   The tag must match the GitHub release tag and the self-update check in `megaton_updater.cpp`.

## Feature requests and questions

Open an issue using the same template, describing the use case and why it matters for the Switch 1 port. Remember the
memory and CPU budget: features that add allocations, threads, or per-frame work need a concrete measurement plan and
may be rejected to protect stability at 30 fps.

## Credits and upstream

Megaton builds on upstream work by the fo3Ounce, fnvOunce, f3_decomp, fnv_decomp, vkd3d-shader, and hacBrewPack
projects. Please preserve attribution and license notices.

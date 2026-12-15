---
name: Bug report
about: Report a crash, freeze, FPS drop, visual bug, or other problem in Megaton
title: "[Bug] "
labels: "bug"
assignees: ""
---

<!--
INSTRUCTIONS FOR AI AGENTS AND HUMANS
- Fill in every section below and keep the headings exactly as they are.
- Use only facts you can verify. Write "not provided" for anything you do not know; never invent a version, setting, log line, or step.
- Copy log lines and error messages verbatim. Do not paraphrase or summarize them.
- Do not add generic AI commentary, apologies, or speculative fixes. If you have a concrete hypothesis, put it under "Notes / hypothesis" and label it as a hypothesis.
- Remove markdown artifacts (for example `[span_3](start_span)`) before posting.
- You can write in English, Portuguese, or Spanish.
- If file upload is not available, paste the relevant log tail in a fenced code block.
- One problem per issue: a crash, a separate FPS drop, and a visual glitch should be separate issues when they happen in different places or situations.
- Do not attach game files (Fallout3.exe, Data/, *.bsa, *.esm) or console keys.
-->

## Summary

<!-- One or two sentences: what goes wrong, where, and how often. -->

## What happened

<!-- What you saw, including exact on-screen error text and game location. -->

## What you expected

<!-- What should have happened instead. -->

## Steps to reproduce

1.
2.
3.

<!-- Include the location/quest, how the save was made (PC or port), and how long the game had been running. -->

## Environment

- **Megaton version / release tag:** <!-- e.g. v0.2-alpha; include the NSP filename if you renamed it -->
- **Switch model / firmware / Atmosphère + sigpatches:**
- **Handheld or docked / clocks:** <!-- cpu_mhz / gpu_mhz / emc_mhz if changed from defaults -->
- **megaton.ini settings:** <!-- graphics, fps_limit, aa, threads, frames_ahead, barriers, layouts, intro (include everything that differs from defaults) -->
- **Game files:** <!-- GOTY 1.7.0.3 patched with Fallout Anniversary Patcher? DLCs installed? Mods/plugins in Data/? -->
- **Where in the game:** <!-- location/cell, quest, DLC, save from PC or port -->
- **Installation / SD card:** <!-- DBI or manual, SD card, anything unusual -->

## Logs and telemetry

<!--
Attach files by dragging them into the issue, or paste the relevant tail in a fenced code block.
Useful files on the Switch:
- sdmc:/switch/megaton/megaton.log - last 100+ lines around the problem (full log if possible)
- sdmc:/switch/megaton/megaton_hang.log - if the game froze or hung
- sdmc:/switch/megaton/telemetry/<date-time>/ - "Save telemetry" writes the small report; the full bundle with logs is written automatically at exit
- sdmc:/switch/megaton/megaton.ini
- sdmc:/switch/megaton/screenshots/ - for visual issues

Include the exact crash lines, heap warnings, `[perf]` lines, or `[stall]` lines that show the problem. If no log exists, say so.
-->

## Frequency and workaround

<!-- Always / sometimes / once? How long does it take? Does anything avoid or trigger it? -->

## Notes / hypothesis

<!-- Optional: extra context or a clearly labelled hypothesis. Leave empty if you have none. -->

## Checklist

- [ ] I searched existing issues and this is not a duplicate.
- [ ] I am using my own legal copy of Fallout 3 GOTY 1.7.0.3 patched with the Fallout Anniversary Patcher.
- [ ] I attached or pasted the relevant log/telemetry, or stated that no log exists.
- [ ] I filled every field above or marked it "not provided".
- [ ] I removed placeholder text and markdown artifacts.
- [ ] I did not attach game files, *.bsa/*.esm files, or console keys.

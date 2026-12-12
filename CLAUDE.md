# ACVD-Port: working rules

Armored Core: Verdict Day (PS3, BLUS31194), static recompilation for Windows.

## General
- Answer the user in Ukrainian.
- One change at a time; build after each one (`tools\build.ps1`) and compare the run log
  (`local\runs\<date>\acvd.log`).
- Keep notes in `notes\findings.md`; remove diagnostics afterwards. Patches of dropped changes go
  to `local\diag`.
- Test on the test profile (`local\testuser`, `tools\ctl.ps1`; crawl helpers in
  `local\diag\perf_tools\crawl.ps1`).
- Stop only processes you started.
- Commits end with `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`. Author email:
  `356904601+Mskfreddy67@users.noreply.github.com`. Never push without the user's permission.

## FPS work
Goal: a steady 30 fps in combat. The plan and the results table are in
[`notes/perf-roadmap.md`](notes/perf-roadmap.md).

- Do the steps one at a time and in the roadmap's order. Do not skip a step and do not merge two
  steps into one change.
- Measure in pairs (baseline / change), at least 3 pairs, in the test arena, alternating the two
  builds (`local\diag\perf_tools\measure_ab.ps1`).
  - Background CPU load below 5%: ask the user to close other programs first.
  - The computer runs on mains power, not the battery.
- Keep a change only if it gains at least 3% and 2 sigma (small changes) or at least 8% (large ones). Below
  that, revert it and keep its patch in `local\diag`.
- After each step check sound, the menus and loading a mission.
- Each step is its own commit (with Co-Authored-By). No push without the user's permission.
- After each step update the table in `notes/perf-roadmap.md`: what was done, FPS before/after,
  the conclusion.

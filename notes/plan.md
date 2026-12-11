# Plan (state on 2026-12-11)

The earlier plan (the hang after the tutorial question, the first 3D scene) is done: the game
reaches the World Menu, Workshop and Sortie, plays missions and the AC test and returns from them.
How each step was solved: notes/findings.md.

## Rules
One change at a time; build with tools\build.ps1 after each one and compare the log; notes in
notes\findings.md; tests on the local\testuser profile (tools\ctl.ps1, crawl helpers in
local\diag\perf_tools); FPS measured in the same sortie spot, mean of at least 3 alternating
runs; revert anything within noise and keep its patch in local\diag; remove diagnostics.

## Next, by priority (details: "Remaining problems" in notes/findings.md)
1. Combat speed (~8-9 fps in the arena, target 30): the SPU pipeline. Candidates: SPURS kernel
   threads on separate P-cores, cheaper waiting in kernel 0's lock-line spin, PGO for the
   generated SPU code, liveness-based SPU codegen.
2. The AC is black in combat: static DXT1 cube maps (0x86) at 0x3c87280 / 0x6ea6580; check the
   DXT cube conversion and the cube sample in fp 0x03b33f01 in the arena.
3. Textures or objects that vanish in the arena: needs a screenshot and the place from the user.
4. Launcher / Prepare files: import flashMP3.pic next to flashATRAC.pic.
5. Recheck the Assembly view on the integrated Intel GPU.

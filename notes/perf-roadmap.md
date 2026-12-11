# Performance roadmap: 30 FPS in combat

Goal: a steady 30 fps in combat. Now: ~8.7 fps in the AC test arena (2026-12-11), ~115-130 ms
per frame, all of it the SPU pipeline (notes/findings.md, "Remaining problems").

The steps come from the comparison with OveredV (shameless-vibecoder/OveredV, the Armored Core V
port on the same engine, native 30 fps). Its frame has the same shape as ours: SPU0 (the
HighGraphics dispatcher) hands out batches of EdgeGeometry jobs and spins on the job queue's
line, SPU1-3 run the jobs, the RSX waits on their command blocks. OveredV runs on another
runtime (ps3recomp), so only ideas and algorithms carry over, not code (MIT, with credit).

Rules: CLAUDE.md, "FPS work". One step at a time, in this order; none skipped, none merged.

## Steps

1. **ZPASS reports with the 0x520 label deferred** (visual bug, not FPS). `zpass_report`
   (src/runtime/gpu/renderer.cpp) answers at once with the last count for the address, 0 for a
   new one; the real count arrives at the frame end. The game polls label 0x520 and reads the
   report, so an object whose query is new is culled for a frame (every ~8 frames, staggered):
   the vanishing objects. Fix: hold back the label release that follows a ZPASS report until the
   count is written, for that label only (OveredV 0042/0045: deferring every label stalled
   combat for ~150 ms).
2. **SPU0: read instead of a modifying spin.** Kernel 0 sets/clears the byte at +0x16 of line
   0x36f1a080 about every 1 us while it waits for the 43-job batch; every such PUTLLC changes the
   line on which SPU1-3 count finished jobs, so their reservations fail and they retry. Make the
   wait read-only with a pause (OveredV: acv_hook_jq_trysync / acv_hook_jq_push).
3. **Measure what the ~200 us per job are**: job code versus overhead (JobQueue policy module,
   channels, DMA, lock-line traffic). OveredV measured ~36 us per job, half of it overhead.
   Decides whether step 6 is worth it.
4. **SIMD fast path for SPU floats**: 4-lane SSE/FMA paths with the SPU's extended-range
   semantics instead of the per-lane scalar slow path (xf_slow ~6% of SPU time). Not the same as
   the dropped C (AVX2 slow path).
5. **`-mprefer-vector-width=128` and DAZ/FTZ** for the generated SPU code (OveredV: 256-bit stores
   caused store-forwarding stalls; we build with -march=haswell).
6. **Native hooks for Edge functions** (edgeGeomNormalizeUniformTable,
   TransformVertexesForCull, SkinVertexes, DecompressIndexes), found in Verdict Day's job binaries
   by code signature. Only if step 3 shows the job code is the cost.
7. **Native JobQueue runner**: Edge jobs run on host threads, bypassing the policy module. The
   largest step; only if steps 1-6 are not enough.

## Results

| # | Step | State | FPS before | FPS after | Change | Commit / patch | Conclusion |
|---|------|-------|-----------:|----------:|-------:|----------------|------------|
| 1 | ZPASS, label 0x520 deferred | done | 6.94 | 7.29 | within noise | step 1 commit; local/diag/step1_zpass_hold_label.patch | Objects no longer vanish (user checked). Same-load pairs +0.4%, +2.4%. Kept: a bug fix, criterion "FPS not down more than ~3-5%" |
| 2 | SPU0 read-only wait | not started | | | | | |
| 3 | Measure the job cost | not started | | | | | |
| 4 | SIMD SPU float fast path | not started | | | | | |
| 5 | Vector width 128, DAZ/FTZ | not started | | | | | |
| 6 | Native Edge hooks | not started | | | | | |
| 7 | Native JobQueue runner | not started | | | | | |

Baseline: arena ~8.7 fps (2026-12-11, before step 1).

Step 1 is a bug fix, not an optimization: the user's criterion for it was "commit if FPS is not
down by more than ~3-5% against the base", not the >=5% gain.

Step 1 measurements (2026-12-11, measure_ab.ps1, fps over 40 s from 75 s into the sortie). Other
programs used 6-34% CPU (the rule says under 5%), so single runs vary by ~+-20%:
- The first variant flushed the recorder after every held label: base 7.63 / 7.71 / 7.88, change
  6.99 / 6.78 / 7.70 (-8%, but the change's runs had ~9% more background load). Dropped for the
  second variant: the submission thread polls the reports anyway.
- The kept variant (no flush per label): base 7.55 / 5.78 / 6.70 / 6.26 / 8.43 (mean 6.94),
  change 7.58 / 2.59 / 6.86 / 6.93 / 8.74 / 6.34 (mean 7.29 without 2.59). The 2.59 run slowed
  everything on the FIFO thread ~1.5x (draw calls 8.1 ms instead of 1.2, textures 6.8 instead of
  4.1), not the label waits; a base run hung at 32 s in the menus and was not counted.
  Pairs with the same background load: 7.55 -> 7.58 (+0.4%), 6.70 -> 6.86 (+2.4%).
- Labels are held 7-8 ms on average (max ~18 ms), ~950 per second in the arena; none reached the
  200 ms limit in those runs (one did in the first test run, during the arena's loading).
- The measure script once copied the build while the previous game still held acvd.exe, so a
  whole round ran the base build twice; it now waits and checks the copy's hash.

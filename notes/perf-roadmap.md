# Performance roadmap: 30 FPS in combat

Goal: a steady 30 fps in combat. Now: ~8.7 fps in the AC test arena (2026-12-11), ~115-130 ms
per frame, all of it the SPU pipeline (notes/findings.md, "Remaining problems").

The steps come from the comparison with OveredV (shameless-vibecoder/OveredV, the Armored Core V
port on the same engine, native 30 fps). Its frame has the same shape as ours: SPU0 (the
HighGraphics dispatcher) hands out batches of EdgeGeometry jobs and spins on the job queue's
line, SPU1-3 run the jobs, the RSX waits on their command blocks. OveredV runs on another
runtime (ps3recomp), so only ideas and algorithms carry over, not code (MIT, with credit).

Rules: CLAUDE.md, "FPS work". One step at a time, in this order; none skipped, none merged.
Keep criterion (the user's, 2026-12-12): small changes at least +3% and 2 sigma; large ones at least +8%.
FPS measurements run without the frame cap (the user's, 2026-12-25): the game at 60 steps/s
(ACVD_VSYNC_FORCE=1) and the frame rate limit Uncapped (--fps uncapped), in the diagnostic run only,
never in the defaults; check that the scene stays above 30 fps and the log's "game speed" is 1.000.
At the 30 fps cap a faster frame does not show (v0.3-6, v0.3-7). Example:
local/diag/perf_tools/m3330_run.ps1 -Extra '--fps','uncapped' -Env @{ ACVD_VSYNC_FORCE = '1'; ... }
Step 7 waits: it is taken only if the cheaper steps found by the profile before it (findings.md,
"profile before roadmap step 7") do not reach 30 fps.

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
| 2 | SPU0 read-only wait | done | 8.16 | 8.74 | +7.1% raw, +4.4% ± 1.4% load-adjusted | step 2 commit; local/diag/step2_trysync_wait.patch | TrySync calls 600k/s -> ~500/s. Load-adjusted below the 5% bar; kept by the user's decision |
| 3 | Measure the job cost | done (measurement) | | | | local/diag/step3_spu_time_profiler.patch | Per job ~204 us on a worker: job code ~135 (66%), overhead ~27 (13%: JQ module 4.5, channels 11, dispatcher 12), idle waiting for work ~41 (20%). Job code dominates: step 6 is justified |
| 4 | SIMD SPU float fast path | dropped | 16.38 | 16.36 | -0.1% (noise) | local/diag/step4_vector_xf_slow.patch | Vector (AVX2, 4 lanes in double) xf_slow, bit-exact (self-test: 12M ops, 0 differ). 3 clean pairs 16.01/16.61/16.53 vs 16.05/16.50/16.53, other programs 2.9-7.5% CPU, mains. Extended-range lanes are too rare to matter after step 6: reverted |
| 5 | Vector width 128, DAZ/FTZ | dropped | 8.44 | 8.34 | -1.2% (noise) | local/diag/step5_vector_width_128.patch | DAZ/FTZ were already set (interpret() sets MXCSR 0xE040). -mprefer-vector-width=128 on the SPU code: no gain, reverted |
| 6 | Native Edge hooks | done | 9.21 | 16.28 | +76.8% | 257e83c, a01b129, a420221 | 3 pairs (9.26/9.23/9.14 vs 16.21/16.34/16.29), other programs 3.0-5.5% CPU. Sound (0 underruns), menus, Assembly, sortie OK. normalize: native, bit-exact, ~32 -> 5.5 us per job. transform: native (AVX), bit-exact, busy time per job 136 -> 111 us. skin: native (AVX), bit-exact, 111 -> 96 us. Process for step 6 (the user's): per function a short arena run (us per job), a self-test, 1-2 screenshots; one FPS A/B after the trio |
| C | MFC channel cost (before 1a/1b) | dropped | 15.78 | 15.64 | -0.9% (noise) | local/diag/C_wake_only_sleepers.patch | Measured per op (local/diag/C_channel_cost_diag.patch): channel wrapper ~15 cycles; kernel 0: GET 94, PUT 74, GETLLAR 249, PUTLLC 517 cycles, of it res::notify 282 (WakeByAddressAll ~1000 while any SPU waits). Change: wake only when a thread sleeps in WaitOnAddress. 3 pairs 16.28/15.01/16.05 vs 14.95/16.14/15.84; the clean (<5% load) runs 16.28/16.05 vs 16.14/15.84. No gain: reverted. Patch A (dispatcher bookkeeping) was already in, b20af97 |
| K0 | Kernel 0 on its own P-core (ACVD_K0_PIN=1) | done (default on hybrid CPUs, 2026-12-13) | 16.30 | 17.41 | +6.8% (pairs +1.60/+0.30/+1.42, mean +1.11, 2 sigma 0.81) | this commit | Kernel 0 gets one logical processor of the last P-core and THREAD_PRIORITY_HIGHEST; the process's other threads default to the other 10 CPU sets, so its HT sibling stays free. 3 pairs 16.31/16.63/15.98 vs 17.91/16.93/17.40, other programs 3.0-5.0%, mains. Min 5-s fps 16.2/16.4/13.8 vs 17.8/16.7/17.0; 1% low 14.1/14.4/(7.3: one 599 ms hitch) vs 15.6/14.3/14.5. Sound 0 underruns / 0 missed blocks, no errors. Off by default (other CPUs) |
| L | Core layout: kernel 0 on P6, FMOD mix on P4, HT siblings free | dropped | 17.72 | 13.74 | -22.5% (clean pairs 17.89/17.55 vs 14.21/13.26; pair 1 had 42%/21% other load) | local/diag/core_layout_k0_fmod.patch | Taking a second P-core from the workers and PPU threads costs the arena a fifth of its frames; criterion was no more than -3%. FMOD on P-cores without its own core (no arena A/B yet) stays a diagnostic. |
| T | FMOD throttle spin skipped (acv_hook_fmod_throttle) | done (f58cb54) | 17.21 | 17.55 | +2.0% (noise; clean pairs 17.69/17.46/16.48 vs 17.55/17.65/17.44) | f58cb54 | Audio fix, not an FPS step: removes ~1.7 ms of decrementer spin per combat block. Min fps and 1% low not lower. Heavy-combat blocks are still missed (notes/findings.md) |
| M | Native FMOD 8x8 mix loop (acv_hook_fmod_mix8) | done (97c6313) | 17.06 | 17.09 | +0.2% (noise; 17.00/17.13/17.05 vs 16.94/17.05/17.28) | 97c6313 | Bit-exact self-test (5 M samples). Removes 0x04938 (16-17% of FMOD's SPU time in moderate combat); heavy combat still saturates FMOD's SPU thread (240-520 of ~980 blocks missed per 5 s). Min 5-s fps 15.97 vs 15.03, 1% low 12.68 vs 12.11: within the pair spread |
| R | Native render ring iteration on kernel 0 (GETLLAR / PUTLLC skipped when a command is pending) | done, FPS check by the user in play | 13.x (unclean, run 20261214-193947) | 14.7-15.1 (unclean: other load 58-62% machine CPU) | not measured A/B (the user checks it in a mission) | ring_native.cpp commit | ACVD_RING_CHECK=1: 4.06M iterations, 0 differ. Sound 0 underruns, no errors. ACVD_RING_NATIVE=0 turns it off |
| 7 | Native JobQueue runner | first version, on by default; A/B with it off still to be played | ~16 (mission m3330) | ~21 (same mission) | about +30% (one run each, not paired) | jq_native.cpp commit | The user playing: combat mean 20.9 fps against 15.9 / 16.3 in two earlier runs that carried probes. 5 min, up to 46k jobs/s, no failed jobs, stall or error; the picture as before (the user). Audio: 333 missed blocks in the last 100 s, not yet attributed. ACVD_JQ_NATIVE=0 turns it off (local/run_jq_off.bat) |
| Z | Native zero fill (+0x6768, 17% of the runner's job code time in combat) | done (kept by the user's decision, 1 pair) | 21.23 | 23.09 | +8.8% mean, +8.3% median (1 pair: 18 vs 14 five-second samples, sd ~4: about 1.4 standard errors, not 2 sigma) | this commit | Bit-exact (--edge-selftest: 4000 calls per slot, whole LS and all 128 registers). 2.1M calls and 14.1 GB zeroed in 270 s. Runs 20261218-125502 (on) / -125943 (ACVD_EDGE_FILL=0). The user kept it below the 3-pair rule |
| D | Native DecompressVertexes 16 bit position setup+loop (+0x7580) | dropped | 22.76 | 20.15 | no gain (one pair, within noise; the hook fired 2.1M times) | - | Patch in local/diag/decomp_loop_native.patch. Self-test: 3000 calls per slot, 0 differ |
| v0.2-1 | rsx-fifo from PR #2 (53b3664): SIMD indices, texture-unit/state/shader memos, bulk program+constant writes (one switch) | dropped | 24.34 | 24.70 | +1.5% pooled, +5.0% paired (4 pairs, 1.1 sigma) | local/diag/fifo_step1_memos_simd_bulk.patch (was ed9e27e) | Combat run in the user's mission, 8 on / 8 off windows (16 of 74 busy), bg <5%. Below +3% and 2 sigma, so reverted. FIFO thread idles 14-16 ms of a ~50 ms combat frame, so a faster FIFO does not shorten the frame by itself. The stream/index arena was not ported (our streams are separate buffers; combat: 8 cached, 1357 uploaded per frame). |
| v0.2-2 | Native edgeGeomDecompressVertexes 0xFE, whole function (PR #2, 40a65d9) | dropped | 25.04 | 25.81 | +3.1% pooled, +4.2% paired (8 pairs, 1.0 sigma) | local/diag/edge_step2_decompress_vertexes.patch (was 093b0a6) | Correct (selftest 380k vertexes/slot 0 differ; VERIFY 2.24M jobs, 6 differ with the known signature). Combat in the user's mission: 33 combat windows (20 on, 13 off), bg <5%. Below 2 sigma, so reverted per the keep criterion. |
| v0.2-1+2 | rsx-fifo (PR #2 53b3664: SIMD indices, texture/state/shader memos, bulk constants) + native DecompressVertexes together, one switch (ACVD_AB_SCOPE=combined, ACVD_V02_OPT=0) | kept (branch perf/v0.2-combined, not merged) | 23.95 | 26.18 | +9.3% pooled, +9.8% paired (6 pairs, 3.3 sigma) | perf/v0.2-combined: d081336, 17fa474, 2a8ed7d | User's ~10 min combat session, 31 combat windows (12 on, 19 off), 0 errors. Each part alone was +4-5% at ~1 sigma; together they pass 3% and 2 sigma. p99 frame 51 / 57 ms. Five of six pairs positive, one -0.4 fps. Contributions not separated. |
| v0.2-4 | K0 profile in combat (sampler, 82 windows): K0 blocked 4%; PushJob2 0x13110 33%, TrySync 10%, ring loop ~25%; kernels 1-3 98% blocked on channel 0; FMOD is CellSpursKernel0. Push timing: wake 0.1% of K0, lock 0.7%, full-spin 28%, trysync_busy 14% | diagnosis only | - | - | - | local/diag/k0_sampler_v2_all_kernels_and_fmod.patch, k0_push_timing_diag.patch | Workers idle 32% because there is no job pushed, not because of the window |
| v0.2-5 | wider job start window (4 per thread vs 2) | dropped | 25.91 | 25.48 | -1.7% (4 pairs, -0.6 sigma) | local/diag/jqwin_window_setting.patch | combat |
| v0.2-6 | job queue depth 256 vs 40 | dropped | - | - | full answers unchanged (~13/s both), arena 22.3 vs 23.1 (1 pair) | local/diag/depth_and_idle_sleep_switches.patch | depth does not bind; no mechanism |
| v0.2-7 | idle SPURS kernels 1-3 sleep (line-write wake) | dropped | 28.03 | 28.48 | +0.4% paired (3 pairs, 0.1 sigma) | same patch | 54 combat windows |
| v0.2-8 | 4 vs 6 native job threads (ACVD_JQ_NATIVE) + ring command histogram (arena, 2+2 clean runs) | dropped | 22.05 | 21.8 | 6 threads: no gain, minimum fps 12-21 (very noisy) | local/diag/ring_command_hist_diag.patch | K0 command 35 = 60% of K0 time, mostly waiting for jobs; 34 = 1.7%; the ring fetch loop = 16-18%; so no native handlers, K0-ring would give ~2-4% at best |
| v0.2-9 | job-code chunk profile (arena, 59 combat windows): skin 35.5%, cull 13.4%, +0x69F0 11.8% (only large non-native), transform 10.9%, decompress 8.2%, normalize 5%; step time = 57% of runner thread time | decision: native +0x69F0 not written | - | - | ceiling test (skip the function) crashes the game (wrong output), so no measured ceiling; by analogy with DecompressVertexes (8.5% of job code: +3-4%, 1 sigma) expect <=3% | local/diag/jq_chunk_profile_and_ceiling_diag.patch | ~520 SPU instructions of pipelined bit-stream decoding: hours of work for a gain below the bar
| v0.3-1 | the 4 native job threads on the P-cores only (3 cores, not kernel 0's), no power throttling | dropped | 27.96 | 22.82 | -18.9% paired (43 pairs, -5.39 +- 1.40 fps, -3.8 sigma) | local/diag/jq_threads_pcore_placement.patch | User's 23 min session (20261223-150133, runs of >= 5000 jobs/s, other programs ~6% CPU). Placed by Windows the job threads do 39% of their jobs on E-cores and it does not hurt (correlation of fps with that share -0.09). Forced onto P0-P2 they crowd out the rest: FIFO on E-cores 27% -> 54% of the time, FMOD's SPU thread twice as busy. Same lesson as step L: leave the P-cores shared. The FIFO's own share does not correlate with fps when Windows places everything (-0.06), so pinning it is not promising either; submit -0.31, weak |
| v0.3-2 | why the job queue is full (arena, 20-23 fps) | diagnosis only | - | - | - | local/diag/jq_k0wait_diag.patch | Kernel 0 waits 41-42% of the wall time for room in the queue (~35-40 us at a time) and 2-5% in TrySync, nearly always with 8 or more jobs left, so batch tails do not matter. Meanwhile only 2.1-2.4 of the 4 job threads compute; 1.6-1.8 spin for their turn at the output ring (27-31% of the threads' time) |
| v0.3-3 | jobs set aside while they wait for their ring turn (ACVD_JQ_PARK, on by default) | kept | 21.3 | 25.9 | +21.5% paired (18 disjoint on/off pairs in 3 arena runs, +4.58 +- 0.35 fps, 13 sigma; every pair faster) | this commit | Runs 20261223-153837 (other programs 19% CPU), -155823 (5%), -160527 (4%): +19 / +24 / +22%. Switched every 10 s, headless. The user's 7 min session (-155029), a lighter mission with a third of the windows at the 30 fps cap: +6.5% (1.9 sigma, >= 5000 jobs/s), +4.0% (2.4 sigma, >= 20000 jobs/s); picture normal. The two earlier ideas for the same wait (sleeping instead of spinning; 6 threads) gave nothing: the thread must have other work |
| v0.3-4 | profile after v0.3-3 (arena, 28 windows, ~24 fps with the probes, other programs 16-19% CPU) | diagnosis only | - | - | - | local/diag/jq_profile_after_park_diag.patch | Kernel 0 waits for room in the queue 26-29% of the time (42% before), TrySync 1-3%; ~70% is now its own work: the next limit. Job threads: job code 67-69%, short turn wait 6.7%, asleep 17-20%, staging 1.2%. Job code: skin 33.4%, cull 13.7%, +0x69F0 12.1%, transform 10.1%, DecompressVertexes 8.4%, the rest spread thin. The idle SPURS kernels 1-3 still use ~50% of a core each. Re-try v0.2-7 (they sleep) in the arena: it was measured at ~28 fps, near the cap |
| v0.3-5 | idle SPURS kernels 1-3 sleep until their own reserved line is written (ACVD_IDLE_SLEEP, on by default) | kept | 24.9 | 27.0 | +8.6% paired (19 pairs in 3 arena runs, +2.14 +- 0.31 fps, 6.9 sigma) | this commit | Runs 20261223-170618 / -171339 / -172044 (other programs 10 / 10 / 24% CPU): +6.8 / +6.8 / +12.7%. Kernels 1-3 use 12% of a core instead of ~130%, the game 55% of the machine instead of 62%. ~5000 wakes/s by the line, ~130/s by time. v0.2-7 did not work because any line write woke them, and every write of kernel 0 then made a wake system call; now writers compare the address with 4 slots |
| v0.3-6 | shorter overflow checks in the native SkinVertexes (3 results instead of 12 values per vertex pair) and normalize8 (d2 instead of 8 values); bit-exact (--edge-selftest 0 differ) | dropped | 28.16 | 28.68 | +1.8% paired (18 pairs in 3 arena runs, +0.51 +- 0.35 fps, 1.4 sigma) | local/diag/skin_shorter_overflow_checks_ab.patch | Skin 8-10% faster on the two real calls (43.0k -> 38.6k, 11.75k -> 10.76k ticks, best of 20000, pinned P-core). Runs 20261225-091800 / -092510 / -093212, other programs 5-8% CPU: -1.2 / +2.6 / +3.5%. Below 3% + 2 sigma: reverted. The arena now runs at 28-29 fps, near the 30 fps cap, so it hides small gains; heavy maps (m3200, m3330: ~23 fps) are limited by kernel 0 (notes/findings.md, 2026-12-25) |
| v0.3-7 | m3330 (Story 02 "Trickster"): skin checks A/B again + K0 command histogram with waits split off | skin dropped for good; diagnosis | 27.86 | 28.86 | skin +3.6%, 0.6 sigma (5 pairs; the scripted scene sits at the 30 fps cap most of the time) | local/diag/k0_cmd_own_wait_hist_diag.patch | Run 20261225-103319, other programs 8%. Kernel 0: ring fetch (iterate) 9.7%, commands 53% of which waiting for the queue / TrySync 33.4%; own work by command: c35 (job batches) 8.1% (~4 us each, ~20k/s), c21 2.6%, c19 2.1%, c34 1.6%, c12 1.5%, the rest < 1%. No single handler holds a large reserve: a native c35 would save at most ~6% of kernel 0 time; the K0-ring (iterate) ~10% |
| v0.3-8 | m3330 without the frame cap (60 steps/s + uncapped): skin checks A/B a third time | dropped for good | 37.38 | 44.20 | +18.2% paired but 1.8 sigma (5 pairs, 22% other programs; the scene runs 58 -> 23 fps over the run and "on" always leads each pair, so the trend favours it) | local/diag/skin_shorter_overflow_checks_ab.patch | Run 20261225-110214: uncapped works (20-58 fps, median 36), game speed 1.000 in combat (0.81-0.99 only before the sortie, at single 270-610 ms loading frames; see findings 2026-12-25 "game speed"). Needed regenerated PPU code: local/gen/ppu dated 2026-12-09 lacked the vsync_set / frame_dt hooks, so ACVD_VSYNC_FORCE did nothing in this local build. FPS stage closed |
| v0.3-9 | shorter overflow checks in the native SkinVertexes, on by default (ACVD_SKIN_FASTCHECK=0: the full checks) | kept (the user's decision, 2026-12-25) | - | - | accepted as a safe change without 2 sigma: bit-exact (--edge-selftest, 0 differ with and without the switch), the function 8-10% faster on the real snapshots, all three A/Bs positive (+1.8% / 1.4 sigma, +3.6% / 0.6, +18.2% / 1.8; v0.3-6..8) | - | No new measurement |
| v0.3-10 | m3200 uncapped profile; GPU skinning analysis; FIFO idle and skin reserve by code | diagnosis only; FPS work paused (the user, 2026-12-26) | ~21 (fight, >= 1900 draws) | - | - | local/diag/m3200_profile_diag.patch | Job threads 70-75% computing, kernel 0 waits for them 35-39%, FIFO idle 10-15 ms waiting for its producers. 6 job threads: no gain. GPU skinning only as a hybrid (1-2 weeks, ~24-27 fps expected): not done. No cheap bit-exact change left (fused skin normalize was slower, checks already short). findings.md 2026-12-26 |
| v0.3-11 | native edgeGeomDecompressIndexes (+0x69F0, ACVD_EDGE_IDX=0 turns it off), bit-exact with all its junk writes | kept as a safe change (the user's decision, 2026-12-26, like skin; merged into main) | - | - | one uncapped m3200 run with ACVD_AB_SCOPE=idx (20261226-141621): 3 on/off blocks, the fight's load varies 30% in 10 s, no figure | this commit | --edge-selftest 0 differ (6000 random calls per slot, 150 real snapshots, whole LS); ACVD_JQ_VERIFY 64,255 jobs 0 differ (run 20261226-135928); 2.7x faster than the recompiled SPU code (~12 -> ~4.5 us per 1000 indexes), the function was 12-14% of the job code |
| v0.3-12 | SkinVertexes for the positions only (ACVD_SKIN_POSONLY=0 turns it off): normals and tangents are left for later and computed only if the job leaves the index-only path | kept as a safe change (the user's decision, 2026-12-26: output-exact, merged into main) | m3200 headless pair: off 22.7 | on 25.8 (one pair, a hint) | user's session 20261226-170355: m3330 25.4 / min 22.5 / low10% 23.5, m3530 27.7 / 20.4 / 21.1 (before 26.3 / 17.5 / 20.8); limit now kernel 0 (dispatcher) by elimination; normals + tangents + both normalizations were ~75-80% of skin time, skin ~33-35% of the job code | this commit | --edge-selftest all equal (1619 cases positions only + finished, whole LS); ACVD_JQ_VERIFY garage 847k, AC Test 1.22M, m3200 151k, m3330 124k jobs: 0 / 4 / 0 / 0 + 4 differ, all the old cull signature (the same scenes with ACVD_SKIN_POSONLY=0: 1 and 6); 100% of skin calls positions only, none finished later |
| v0.3-13 | code checks of the native hooks kept across code_gen changes by line write sequence (ACVD_CODE_SEQ=0 turns it off): no re-hash every job | kept as a safe change (no output change; merged into main) | m3200 pair: 24.5 | 28.2 (one pair, a hint) | min 20.8 -> 24.2, low 10% 20.9 -> 24.2 | this commit | --edge-selftest all equal; ACVD_JQ_VERIFY garage 861k 4, m3200 182k 1 (old cull signature); skin 37% -> 11% of step time; no other dead work found in the jobs |
| v0.3-14 | NV3089 copy of a rendered surface (512x256, every frame) on the GPU instead of a readback (ACVD_GPU_BLIT=0 turns it off; 300-copy trial under page protection per address) | kept as a safe change | m3200 pair: 27.4 | 28.1 (one pair, a hint) | min 23.8 -> 24.4, low 10% 24.1 -> 25.4 | this commit | ACVD_GPU_BLIT=2 compare 1024+ / 0 differ; screenshots same; FIFO methods 13-15 -> 5-7 ms, FIFO idle 8 -> 12 ms: limit now kernel 0 / jobs |
| v0.3-15 | recompiler: chunks of >= 64 instructions keep their SPU registers in a local array (copied in, written back at every exit) | dropped (patch local\diag\spurecomp_local_regs.patch) | m3200 pair: 26.6 (old) | 23.8 (new) | min 20.7 -> 14.7 | - | generator with it off byte-identical (9360 chunks); VERIFY garage 809k / 4, m3200 180k / 2 (old cull signature); the pair ran with 25-40% background load, not repeated: the second minus after B' (2026-12-17), dropped by the user's decision |
| v0.3-16 | native body of kernel 0's draw command (ring command 35, 0xbd00..0xc378: vertex attribute formats/offsets, index array, DRAW_INDEX_ARRAY runs) | dropped (patch local\diag\draw_native_c35.patch) | m3200 pairs unusable (one run desynced in the menus; background 20-40%) | - | - | reverted | ACVD_DRAW_CHECK: 0 differ over 330k calls; but the body costs only ~2400 TSC cycles a call in the SPU code against ~1000 native (~0.45 us saved x ~20k/s, ~1% of kernel 0): the ~6 us of 'c35 own' is not in the body (0x6178 and the rest) |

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
- Step 2 (2026-12-12), 6 pairs, base / change (other programs' CPU):
  8.25 (16.0%) / 8.18 (15.5%), 8.40 (8.5%) / 9.04 (7.3%), 8.40 (7.0%) / 9.33 (4.7%),
  8.10 (11.9%) / 9.31 (4.8%), 7.16 (22.0%) / 8.49 (11.4%), 8.63 (5.9%) / 8.06 (14.6%).
  Means 8.16 / 8.74 (+7.1%). The change's runs had less background load: a least-squares fit
  (fps = a + k * load + d * change) gives k = -0.092 fps per %, d = +0.38 +- 0.12 fps, +4.4% at
  7% load. Below the 5% bar; the user chose to keep it.
- Step 5 (2026-12-12), done before step 6 (the user's order; step 4 postponed until after 6):
  base 8.75 / 8.35 / 8.21, change 8.40 / 8.38 / 8.25, other programs 2-7%.
- The measure script once copied the build while the previous game still held acvd.exe, so a
  whole round ran the base build twice; it now waits and checks the copy's hash.

## Candidate for v0.2.0: the native SkinVertexes (analysis only, 2026-12-19, nothing run or changed)

Skin is 35.5% of the Edge job-code time in combat (~20% of the runner threads' time; see v0.2-9).
It is already AVX2/FMA: two vertexes per step in 256-bit lanes (`run2` in `edge_native.cpp`), a
bone matrix table `d[256]` built once per call, then `normalize_table` on the tangent and normal
tables (8 vertexes per step, exact `1/sqrt`, as the SPU code's arithmetic needs).

Where the time goes on the host (from reading the code, not measured):
- The exponent-255 check (`chk`) after every one of the nine FMAs per two vertexes: ~25 of ~70
  micro-ops of the skin loop. Operand magnitude bounds checked once per call (matrices) and per
  step (p, n, g) would exclude any overflow to exponent 255 and remove most of it, bit-exactly.
  Estimated 20-25% of the skin loop.
- The normal and tangent tables go through memory twice (skin: load, byte-swap, FMA, byte-swap,
  store; then `normalize_table`: the same again). Normalizing the 8 skinned vertexes straight from
  registers saves one load/swap/store round trip per vertex of two of the three tables. The
  tables do not overlap (checked), so the order does not matter. Estimated 10-15% of the skin time.
- `note_ls_write` over five ranges is a loop over 128-byte lines per call: ~1-2%.
- Not changeable bit-exactly: the `vdivps`/`vsqrtps` in the normalization (the SPU result is
  1/sqrt with its own rounding), the byte swaps of the big-endian local store.
Reserve: about 30% of the skin time = ~10% of the step time = ~6% of the runner threads' time;
an FPS gain of 1-3% in combat, probably below the 3% + 2 sigma bar alone. Low risk: the existing
`--edge-selftest` (random cases and the real-call snapshots) and `ACVD_JQ_VERIFY` guard it.
Do it only together with other small changes, or when a better FPS measurement is available.

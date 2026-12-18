# Plan (state on 2026-12-17)

Order set by the user on 2026-12-17: FPS first, then the black AC, then the other bugs.
Start: FPS section 1, step 1, when the user says so; the user checks every step personally
by playing. Details
of past work: notes/findings.md; FPS steps and their results table: notes/perf-roadmap.md;
bug descriptions: notes/backlog.md.

## Rules
- One change at a time, each behind an environment variable (on by default in a diagnostic
  build: the user starts the game only through run.bat).
- My part: code, bit-exact self-tests, micro-benchmarks, runs of at most 1-2 minutes. The user
  checks by playing; I read the run's log afterwards (fps, min, 1% low, hitches, missed sound
  blocks, errors) and draw the conclusion.
- Work on test/unconfirmed; nothing goes to main before the user says the game plays fine.
- Notes in notes/findings.md, patches of dropped changes in local/diag, diagnostics removed.

## Release blockers (release announced for Friday 2026-12-18)
A player's PC regenerates everything through the launcher; these break that path:
1. DONE (2026-12-18): the trophy-check bypass in f_0091f410 (dialog 30004) is a recompiler patch rule,
   `word 0x0091f434 0x419e0030 0x60000000` in data/ppu_patches.txt (acvd-recomp emit --patches; the
   launcher passes it and its hash is part of the recompile stamp). A fresh emit of all modules gives the
   same f_0091f410 as the hand edit (the branch is gone); local/gen/ppu was regenerated clean on 2026-12-18 with the launcher's emit arguments (old files in local/diag/gen_ppu_old); a 60 s run: 0 errors, no dialog 30004.
2. DONE (2026-12-18): data/spu_manifest.txt, 5041 records (positions and file hashes only), made by the
   rewritten acvd-recomp/gen_spu_manifest.py from local/spu_cache; `--verify acvd-prep.exe` rebuilt every
   record byte for byte. 264 records hold code built at run time and are not in it (those chunks are
   still collected by --spu-collect). Not yet run: the launcher's kSpu step on a clean data dir.
3. No data/shader_manifest.txt: shaders compile while playing (hitches the first time). Status of all blockers: notes/release-checklist.md. tools/release/export.py exists since 2026-12-18; SPU code made at run time is collected and translated after the first session.
4. The launcher's window and a full import were never run end to end.
5. test/unconfirmed (keys.txt reading, cull loop) is not in main yet.

## After the beta (improvements, not blockers)
- Launcher design: the next update after 0.1.0-beta (clearer steps, a check for keys.txt, game version
  check already warns; layout and look to be decided).
- Shader manifest (`data/shader_manifest.txt`): a tool that finds the recorded shader programs
  (`--shader-collect`, `.shrec`) inside the game's archives (they are compressed there, not among
  the plain disc files) and writes positions only, so the launcher can warm the shader cache
  (`--warm-shaders`) before the first run. Until then shaders compile while playing (README: micro-stalls of
  0.1-0.3 s at the first use of a shader). `acvd-recomp/gen_shader_manifest.py` is only a placeholder.

## 1. FPS (goal: a steady 30 fps in combat; now ~26 mean, 15-20 in heavy fights)
The frame is the SPU job pipeline: kernels 1-3 (the workers) are the bottleneck, kernel 0 waits
for them 63% of the time (findings 2026-12-15).
1. Profile the workers again with the native cull loop in (local/diag/k0_sampler_diag.patch, on
   by default, one mission by the user). Expected top: SkinVertexes (native, ~13%),
   +0x69F0/+0x6A08 (~6%), DecompressVertexes (~4.6%), +0x6768 (~3.9%).
2. Native code for the largest remaining Edge function, one per step, the same way as the cull
   loop: disassemble, write it, self-test bit for bit against the SPU code, the user plays one
   mission. Candidates in order: +0x69F0, DecompressVertexes, +0x6768.
3. Faster SkinVertexes (already native; check where its 13% goes: matrix blend, AVX use).
4. If heavy fights are still under 30: roadmap step 7, the native JobQueue runner (Edge jobs on
   host threads without the SPURS policy module). The largest step.
FPS steps also free CPU for FMOD (sound, section 3).

Step 4 chosen by the user on 2026-12-17 (the steps before it gave little: +0x69F0 is integer
only, fused skinning was slower). First, before any code:
- measure the workers in combat split into SPURS/JobQueue system code, job code and waiting
  (sampler with region totals, one mission by the user). A runner can remove at most the system
  code and part of the DMA cost, not the waiting for kernel 0.
- then read the JobQueue module's protocol (queue line, job descriptors, DMA lists, completion)
  from the LS, and write it down before replacing it.

## 2. Black AC (Workshop and combat)
Known: the cube maps and light buffers it samples are correct now (findings 2026-12-14); t3, the
zero 1x1 texture, is also used by the terrain, so it is not the cause.
1. Diagnostic build (on by default, trigger: the file local/testuser/dumpframe, which I create
   when the user is in the garage): dump the AC draw's fragment program (HLSL), its constants
   (paint colours) and its textures for one frame. Base: local/diag/frame_dump_textures.patch.
2. Find which input makes the diffuse colour near zero: a constant (paint colour not uploaded,
   wrong byte order), the 0x88 texture t0 (1024x512) decoded wrong, or an fp16 clamp / NaN in
   the program.
3. Fix it; the user checks the Workshop, Assembly and a mission (screenshots).

## 3. Other bugs (by severity)
1. **The game stops after 35-50 minutes** (FMOD panic: its callback heap 4133 is fragmented).
   Diagnostic: count FMOD heap allocations and frees by size over a long session; check whether
   the game ever calls sys_spu_image_close for its ~13k DIRECT imports.
2. **Sound drops out in heavy fights**: FMOD's SPU kernel saturates (95-99%). Profile it in
   combat, then native code for the next FMOD piece (candidates: tasks 0x0bff0, 0x0bdcc, the
   msmp3 decoder, 0x12cb8). Until then: close other programs while playing.
3. **D3D11 device removed (DEVICE_HUNG) in a sortie**: seen 3 times, all with the native render
   ring on. Watch the logs of the long runs; if it returns, a session with ACVD_RING_NATIVE=0.
4. **Garage crash in f_01172f4c** (null object while parts load): guard in 299ca66, never fired
   since. Watch.
5. **Effects seen through objects**: check the pixel-count reports (~90 per combat frame) that
   hide glows behind objects: what our counts return.
6. **Black blocky smoke after explosions**: the depth-as-colour copies and the low-resolution
   effect target and its composite.
7. **Emblems drawn wrong; the team emblem does not stick offline**: screenshots first.
8. **Mouse**: the chase-reticle aim mode and the mouse in menus (from OveredV, MIT, with credit);
   `[mouse] mode = camera` does nothing yet.
9. **Log noise**: the watchdog's "5s BLACK SCREEN DUMP" fires every 5 s (hundreds of lines per
   run); remove it, and the FileMan connect backtraces.

# Backlog: bugs to fix and future changes

Written 2026-12-14 from the user's list, in their order of priority. Details of past work are in
`findings.md`; the FPS plan and its results table are in `perf-roadmap.md`.

## 1. FPS (first)

Goal: a steady 30 fps in combat. Now: ~17 fps in the test arena, 13-17 fps in heavy combat.
The steps follow the roadmap's order, one at a time, each measured with A/B pairs.

- **Measure the native lowpass_simple in a battle** (commit 154d792, `acvd_lps.exe`, installed as
  `acvd.exe`; the user runs it). Expected: less load on FMOD's SPU thread in heavy combat (the DSP
  was 12% of it), fewer missed audio blocks. FPS is not expected to change much.
- **Re-measure the audio thread priorities** (d60b25b): the A/B was taken with 11-26% background
  load. Needs 3 clean pairs.
- **Next roadmap step** (`perf-roadmap.md`, row 7 onward). The frame is the SPU pipeline: SPURS
  kernel 0 hands out the work and writes the RSX PUT, kernels 1-3 run the command-block jobs.
- **FMOD in heavy combat**, if sound needs more headroom later (it is mostly fine now, per the
  user):
  - fix the module classifier in `local/diag/fmod_diag_v3.patch`: compare whole chunk ranges,
    not the first 16-byte window (it mislabelled lowpass_simple as highpass_simple);
  - next native candidates by cost: task 0x0bff0 (8.7%), 0x0bdcc (7.5%), the msmp3 decoder
    (`flashMP3.pic`, 18% in all), 0x12cb8 (4.6%), 0x06f38 (3.5%);
  - fallback: cap FMOD's simultaneous voices in heavy combat. Quiet and distant sounds would drop
    out, and voices would swap in and out.

## 2. AC4 modal windows left in the runtime

The system dialogs that the runtime draws itself (`src/runtime/sysdialog.cpp` over
`runtime/ui/overlay`) came over from the Armored Core 4 port. Remove the ones Verdict Day does not
need, and make the rest look like the game's own UI or skip them. To do first: list which windows
the user still sees, and where (save, messages, OSK, others).

## 3. Black AC

The AC is drawn black, with only the edges and highlights lit (user screenshot 2026-12-14,
Workshop, 1920x1200 borderless).

- 6bc523d fixed the garage: cube maps that the game renders itself are now assembled from their
  face surfaces. Before the fix, a 2D view in a cube slot read zeros, and `cube / cube.alpha`
  gave NaN, which became -65504 under the fp16 clamp.
- The AC was still black in the test arena and mission 01 after that fix. Those scenes sample
  128x128 DXT1 cubes (format 0x86, e.g. 0x3c87280 / 0x6ea6580) that are uploaded from guest
  memory, not rendered.
- Now also black in the Workshop.
- Next steps:
  - Probe fragment program 0x03b33f01 again in the Workshop and arena (shader probe patch:
    `local/diag/fp_probe_cube_log_frame_dump.patch`). Check whether the cube sample's alpha is 0.
  - Check the DXT cube conversion: 6 faces, block alignment of the small mip levels.
- Places to look in OveredV (same engine, D3D12): `patches/0071-rsx-d3d12-texture-override-and-mips.patch`,
  `0036-rsx-clip-range-zq-overflow-and-host-rt-label-flush.patch`,
  `0043-rsx-c2d-sync-parallel-prebake-and-vp-fetch-mask.patch`,
  `0044-rsx-srv-window-cache-state-dedup-and-spu-mfc-fastpath.patch`. Credit OveredV (MIT) if code
  is taken over.

## 4. Visuals: emblems

Emblems are drawn wrong. Gather screenshots first, from the pilot emblem, the AC decals and the
menus.

- Emblem textures are baked by the game into render targets on the host. OveredV notes host-DMA
  paint/decal baking, and a decal-apply freeze fix (`acv_decal_fix`, the `cellGcmGetTileInfo` ABI).
- Compare with how OveredV handles those surfaces.

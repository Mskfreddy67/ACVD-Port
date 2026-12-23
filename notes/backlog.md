# Backlog: bugs to fix and future changes

Written 2026-12-14 from the user's list, in their order of priority. Details of past work are in
`findings.md`; the FPS plan and its results table are in `perf-roadmap.md`.

## 1. FPS (first)

Goal: a steady 30 fps in combat. Now: ~17 fps in the test arena, 13-17 fps in heavy combat.
The steps follow the roadmap's order, one at a time, each measured with A/B pairs.

- **Measure the native lowpass_simple in a battle** (commit 154d792, `acvd_lps.exe`, installed as
  `acvd.exe`; the user runs it). Expected: less load on FMOD's SPU thread in heavy combat (the DSP
  was 12% of it), fewer missed audio blocks. FPS is not expected to change much.
  First user run (20261214-151116): maps m3210 (30 fps steady) and m3620 (15-24 fps, mostly
  16-18), no audio underruns or missed blocks in either. The native lowpass never ran (no log
  line), so those maps do not call that DSP path. It needs the heavy story fight where it was 12%,
  or diag v3, to show it is used at all.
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

## 2. AC4 modal windows left in the runtime: done (2026-12-15)

24b7e1d removed the first-save question and progress window; 718e578 draws the text entry (the
only runtime window the game reaches) and the unused save windows in the game's CAUTION / CONFIRM
style. See findings 2026-12-15. Open: the Team Menu's team emblem does not stick offline.

## 2a. Mouse

Done: curve and dead-zone floor (d5f46d9). Still from OveredV (MIT): the chase
reticle aim mode. In the menus the mouse now moves the cursor step by step (2026-12-23); pointing
at a menu line would still need VD's menu widget layout in guest memory. The pause menu inside a
mission keeps the mission controls (nothing tells the two apart yet).
Our `[mouse] mode = camera` does nothing yet.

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
- Strongest lead (from GrayRats' X360 port, see below): the game may build those DXT cubes
  itself from surfaces it rendered, reading them back from video memory on the SPU or PPU and
  compressing them. Our D3D11 renderer never writes render targets back to guest memory (the
  only readbacks in `renderer.cpp` are debug dumps), so such a texture would be built from stale
  memory, or zeros, and come out black. Their port showed exactly this: black mech parts with
  delayed readback, fixed with full readback.
  Check: who writes 0x3c87280 / 0x6ea6580 (a write watch: RSX transfer, SPU DMA or PPU), and
  whether the source is a surface the game rendered just before.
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
- Same suspicion as for the black AC: the game reading back a surface it rendered (the emblem
  baked into a render target, then copied or compressed by the CPU or SPU) gets nothing, because
  we never write surfaces back to guest memory. Check this before anything else.

## 5. Visuals: black smoke, AC effects seen through objects (user, 2026-12-15)

Two bugs in combat, both there before the native render ring (user's screenshots 2026-12-15):

- **Black smoke.** After explosions, large black shapes with blocky, stair-stepped edges (a smoke
  or shock-wave effect drawn black, apparently at a reduced resolution).
- **AC effects through objects: fixed 2026-12-23** (notes/findings.md). The AC's effects (booster glow, lights) are visible through
  objects that should hide them.

Checked so far (notes/findings.md, 2026-12-15):

- Not a stale depth buffer read by an RSX transfer. Transfers read only four small colour
  surfaces (256/128/64 at 0xc2ff0000, 512x256 at 0xc389de00), never a depth buffer.
- For the black smoke: the depth-as-colour copies (kDepthCopiesPerFrame = 8), and the low-
  resolution effect target and its composite.

Parked by the user: FPS first.

## Other ports to learn from

- **OveredV** (Armored Core V, PS3, same engine; MIT): code can be reused with credit.
  Inventory in `overedv-inventory.md`.
- **GrayRats/ArmoredcoreV-Port** (https://github.com/GrayRats/ArmoredcoreV-Port; Armored Core V
  **Xbox 360** via the ReXGlue SDK, Linux/Vulkan, **GPL-3.0**): ideas only. Their code cannot
  be copied into this MIT project, and their GPU (Xenos) and CPU (Xenon, no SPU) differ from ours.
  Read 2026-12-14 from a shallow clone. Useful:
  - Black mech parts: the game builds textures from surfaces it rendered and reads back (their
    `readback_resolve`). The delayed `fast` mode gave black mech parts and terrain. `full` fixed
    them, but ran ~16-17 fps against 26-27 fps on their title scene, not a controlled A/B.
    Release 2.2 notes, `docs/NATIVE_REXGLUE_LINUX.md` ("Black material input traced", "Texture
    rendering fix confirmed").
  - A second black-texture cause there was X360-specific: the texture fetch exponent bias was read
    from the wrong descriptor word. Not relevant to RSX.
  - FPS: their limits are on the GPU side (Vulkan readback, resolve batching, state dedup). Their
    performance is the same order as ours (~17-30 swaps/s). Nothing to take over for our SPU-bound
    frame.
  - Asset tools (BHD5/BDT, BND3, TPF, FLVER) for the same engine's formats: handy for inspecting
    game data if needed.

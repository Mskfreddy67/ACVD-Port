# Linux / Wine branch: 60 Hz decoupling, SPU throughput, renderer and tooling

Curated branch based on upstream `main` (`d60b25b` at curation time). It carries the Linux/Wine
development work that upstream did not already have; overlapping upstream work (native Edge
geometry hooks, `fmod_native`, K0 pinning, job-queue TrySync wait, SPU xfloat, cube-map gather
fixes, SDAT decryption, audio notify queue, HLSL constant-buffer bounds) is kept from upstream and
the duplicate development copies were dropped. It is not a release and contains no game data or
generated code.

## 60 Hz decoupling

The simulation already steps on measured time. The 30 Hz lock is the display controller's
`SetVSync(2)` (flip every 2nd vblank), called from each scene's render setup.
`runtime/game/frame_hooks.cpp` hooks it (`hook_vsync_set`, addresses in `data/ppu_hooks.txt`):
mode 2 becomes 1 when the display fps setting is not 30; the emulated vblank stays 60 Hz.
`ACVD_VSYNC_FORCE=0/1` overrides for tests. `hook_frame_dt` logs `sim]` from the game's own frame
step (`base * elapsed 60 Hz frames`, measured and clamped): steps/s, mean step and game speed
`sum(dt)/wall`. `frame_dt` changes that hid stalls were dropped. On the development branch the
full route ran at game speed 1.000 with 60 steps/s wherever the frame rate reached 60.

## SPU throughput

- Dual AOT library support: baseline `-march=haswell` (x86-64-v3) and AVX-512 `-march=znver4` in
  a namespaced `spu_gen_avx512`, selected at runtime by CPUID/XGETBV; `ACVD_SPU_AVX512` A/B and one
  `SPU AOT:` log line. CMake `ACVD_SPU_LIB` links a prebuilt AOT library and defines
  `ACVD_SPU_DUAL=1`; `-frounding-math` for `acvd_spu_gen`.
- `SPU_CHUNK_CC` = clang `preserve_none` on chunk functions; chunk-to-chunk `chain_next` with a
  128-entry fast chunk cache; per-line code invalidation using a byte map (`code_map`), line user
  lists and chunk code ranges; own LS writes only drop affected chunks, other-thread writes drop all.
- `spurecomp`: vector forms of looped ALU/shift/conversion ops, 9-op `shufb`, VBMI `shufb` for the
  AVX-512 variant, result-checked float ops with an xclean analysis, write-back base and `SPU_WB`
  per-exit write-back; entry-load liveness.
- Runtime diagnostics are gated: `ACVD_SPU_PROF` enables channel/atomic/event-wait counters and
  `g_writer_diag`, `ACVD_SPU_CODECHECK`/`ACVD_SPU_PROBE` disable chaining, `ACVD_SPU_NANDIAG` and
  `ACVD_SPU_EDIAG` are opt-in. `ACVD_WAITPROF` samples blocked SPU threads.
- Upstream's native Edge geometry (`edge_native.cpp`) and FMOD (`fmod_native.cpp`) fast paths, K0
  pin (`ACVD_K0_PIN`), TrySync wait, FMOD throttle skip and extended-range xfloat helpers are kept.
  `ACVD_DL_SPUS=4..8` gives the game's display-list SPURS instance more SPUs through
  `HleImport::lle_pre` around `_cellSpursAttributeInitialize`.

## Renderer

- Vertex and index stream arena caching (`g_varena`, write-tracked static streams, `kIndexCacheMin`);
  the development branch measured the AC Test spawn view's vertex ring upload drop from 10.6 MB/frame
  to 67 KiB/frame with draws unchanged.
- Color surface re-bound as Z24S8 depth keeps its texels as depth (`color_to_depth`).
- HLSL: `[branch]` on conditional writes, KIL/BRK/RET and on gradient-free IFE/LOOP bodies;
  conditional writes test a CC snapshot (fp and vp); upstream `kFpConstSlots` and register bounds kept.
- Cube-map gather uses the texture layout for face/level offsets and trims unused gathered cubes.
- Screenshots are served on the presenting thread (`d3d11_device.cpp`) so other threads never touch
  the D3D11 immediate context (DXVK crash fix); the `gpu]` line identifies DXVK by its d3d11 image.
- Diagnostics: frame reports (`rtlog`), surface dumps (`rtdump`), fragment probes (`fpprobe`),
  `ACVD_STALLDUMP`, `ACVD_ZPASS_APPROX=1` (RPCS3 "Accurate ZCULL stats: false").

## Runtime / HLE fixes

- `cellGameDataCheck` install flow (real install path, `_GDATA_<n>` rename, PARAM.SFO),
  `cellSysmodule` public high-id whitelist (NP trophy), `_sys_panic` and unnamed `0x9fb6228e`
  (guest panic), `cellFiberPpuWaitSignal`.
- SDAT cache path hash (FNV-1a of the guest path), full `cellFsSdataOpenByFd`, `vfs::replace`
  shared-mutex lock, PS3 HDD read timing for `/dev_hdd0`/`/dev_hdd1` (RPCS3 #19593 analogue,
  `ACVD_HDD_TIMING=0`, `ACVD_HDD_SCALE`), slow-read log.
- `--control` additions: `pad`, `stick`, `key`, `shot`, `quit`, memory dev aids (`memscan`,
  `memnext`, `memset`, `memw`, `memfind`, `memdump`), `lsdump`, `sdatfd`; upstream `ACVD_CTRL`
  driver retained.
- Invariant-TSC PPU timebase with QPC fallback/`ACVD_TB_QPC`/`ACVD_TB_CHECK`.

## Tools

- `tools/bootstrap.sh`, `tools/build.sh`, `cmake/llvm-mingw-linux.cmake`: Linux cross-build with the
  pinned llvm-mingw 20260908 and CMake/Ninja.
- `acvd-prep` / `src/prep` / `tools/pkg`: player input check and import, SPU record rebuilding,
  settings defaults, report; setup scripts (`tools/acvd-setup.sh`, `tools/acvd-setup.ps1`) use the
  tester's own RPCS3 for decryption and pass `data/ppu_hooks.txt`; `tools/pkg_check.py`,
  `tools/spu_manifest.py`, `tools/make_package.py`, `data/acvd_spu_manifest.txt`.

## Verification

Compiled with llvm-mingw 20260908 via the cross toolchain: `acvd-recomp`, `acvd-spurecomp` and
`acvd-prep` link; all `acvd` runtime translation units compile with `ACVD_SPU_DUAL=1`. A full
`acvd.exe` link and runtime test need the game-derived PPU/SPU generated code, which is not in the
repository. On the development branch the route World Menu -> Workshop -> AC Test -> mission 01 was
played under Wine + DXVK at 60 steps/s; the open bottleneck there was the AC Test spawn view
(~310k SPU chunks/frame), where upstream's native Edge geometry hooks are the next lever now in
`main`.

## Credits

Port runtime from SulphurS16/AC4-Port and this repository; ideas from shameless-vibecoder/OveredV
(MIT); MIT.

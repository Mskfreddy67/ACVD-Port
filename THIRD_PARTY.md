# Third-party components

## This repository's license

The port's own code is under the MIT license (`LICENSE`). Most of the runtime comes from the
ARMORED CORE 4 / For Answer native ports by SulphurS16 and contributors, under the same license;
the Verdict Day changes are under it too. The license covers the source code in this repository
only. It grants nothing for ARMORED CORE: VERDICT DAY or any other game data, keys or system
software, which users must supply themselves.

## Origin of the runtime

| Project | What is used | License |
| --- | --- | --- |
| AC4-Port (github.com/SulphurS16/AC4-Port, the ARMORED CORE 4 native port) and ACFA-Port (github.com/SulphurS16/ACFA-Port, the ARMORED CORE: For Answer native port), by SulphurS16 and contributors | The static recompilation runtime this port grew from: the PPU/SPU recompilers, the PS3 kernel and HLE layer, the RSX to Direct3D 11 renderer, the launcher. Included as source, adapted for Verdict Day (`LICENSE` carries their copyright line) | MIT: "Copyright (c) 2026 SulphurS16 and the Armored Core 4 native port contributors" (this repository's `LICENSE`); ACFA-Port: "Copyright (c) 2026 SulphurS16 and the ACFA native port contributors" (`licenses/ACFA-Port-LICENSE.txt`, checked against the repository's LICENSE file on 2026-12-18) |

## In this repository

| Component | Use | License |
| --- | --- | --- |
| zlib 1.3.1 (Jean-loup Gailly, Mark Adler), `third_party/zlib`, unmodified | decompression of the game's containers | zlib license (`third_party/zlib/LICENSE`) |

## Ideas and reverse-engineering results from other projects

| Project | What is used | License |
| --- | --- | --- |
| OveredV, the ARMORED CORE V native port (github.com/shameless-vibecoder/OveredV), by shameless-vibecoder and contributors | Approaches and findings on the shared engine, re-implemented here (no code copied): native Edge geometry functions and their offsets (`src/runtime/spu/edge_native.cpp`), the decoding of Edge's compressed triangle lists (edgeGeomDecompressIndexes: delta lanes, the 1-bit and 2-bit streams; `port/acv_edge_hooks.c` section 6; `src/runtime/spu/edge_native.cpp`), skipping the render ring's producer reads in kernel 0 (`acv_hook_ring_fetch`; `src/runtime/spu/ring_native.cpp`), the read-only wait before the job queue's TrySync (`src/runtime/spu/spu_interp.cpp`), RSX label timing (`src/runtime/gpu/renderer.cpp`), the BGM playback status of `cellSysutilGetBgmPlaybackStatus`, compiling FMOD's SPU code ahead of time against combat audio gaps, skipping FMOD's bus-throttle spin on the decrementer (`acv_hook_fmod_throttle`; `src/runtime/spu/spu_channels.cpp`), a native 8x8 output mix loop for FMOD's SPU mixer (`acv_hook_fmod_mix8`; `src/runtime/spu/fmod_native.cpp`), running the Edge geometry JobQueue jobs on host threads (`port/acv_jq_native.c`; `src/runtime/spu/jq_native.cpp`) | MIT: "Copyright (c) 2026 OveredV Contributors"; the full notice is in `licenses/OveredV-LICENSE.txt` and stays with any copy or derived part of that work |

## Build tools (downloaded by `tools\bootstrap.ps1`, not included)

`tools\bootstrap.ps1` downloads these from their official release pages and checks each archive
against the SHA-256 listed in `data/toolchain.txt`:

| Tool | Version | License |
| --- | --- | --- |
| llvm-mingw (github.com/mstorsjo/llvm-mingw): LLVM clang, lld, libc++, libunwind, compiler-rt; mingw-w64 headers and runtime | 20260908, UCRT, x86_64 | LLVM: Apache-2.0 WITH LLVM-exception (`licenses/LLVM-LICENSE.txt`); mingw-w64 runtime: its notices in `licenses/COPYING.MinGW-w64-runtime.txt` (from the toolchain) |
| CMake (github.com/Kitware/CMake) | 4.4.3 | BSD-3-Clause |
| Ninja (github.com/ninja-build/ninja) | 1.13.2 | Apache-2.0 |

## In the programs built from this repository

The game executable built on your PC (`acvd.exe`) is linked statically. It contains parts of LLVM's libc++, libunwind and compiler-rt (Apache-2.0 WITH
LLVM-exception, `licenses/LLVM-LICENSE.txt`), the mingw-w64 runtime, among it gdtoa by David M. Gay
(its copyright and license notices, which binary distributions must carry, are in
`licenses/COPYING.MinGW-w64-runtime.txt`; a binary distribution must carry them), and zlib
(above). There is no release of this port yet.

## Used from Windows at run time (not redistributed)

Direct3D 11, DXGI, the HLSL compiler (d3dcompiler_47), Direct2D, DirectWrite and the system fonts
(Times New Roman, Bahnschrift or Segoe UI), XInput, WASAPI, Windows CNG and the Universal
C Runtime.

## The game

ARMORED CORE: VERDICT DAY is © FromSoftware, Inc. The port contains none of its data or code;
each player provides their own copy, which is prepared and built on their PC.

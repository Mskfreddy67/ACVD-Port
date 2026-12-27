# ARMORED CORE: VERDICT DAY: unofficial native PC port

A native 64-bit Windows port of **ARMORED CORE: VERDICT DAY** (PlayStation 3). It is not an
emulator: the game's PowerPC (PPU) and SPU code is translated ahead of time into C++ (static
recompilation) and compiled on your PC together with a runtime that replaces the console's
system. The aim is to make the game playable on PCs where an emulator such as RPCS3 is too slow,
for example weak laptops.

> [!WARNING]
> **Early version: playable, but not stable yet. Freezes and crashes are still possible. The first
> setup has not been tested on other PCs yet; please report problems in Issues.**

## Important

- **Unofficial fan project.** Not affiliated with, endorsed or sponsored by FromSoftware,
  Bandai Namco Entertainment, Sony Interactive Entertainment or any other rights holder.
  ARMORED CORE is a trademark of its owners.
- **You need your own legal copy of the game.**
- **This repository contains no game data, no game code, no system software and no keys.**
  Everything taken from the game is made on your PC from your own files.
- **No online play.** Network and PSN functions are offline stubs.
- Please do not ask for game files, keys or pre-built generated code: they will not be provided.

In this document, **confirmed** means: checked in the game by the author. Anything else is marked
**not confirmed** or **not tested**.

## Status

### What works (confirmed)

- The menus.
- Missions: they have been played (this does not mean the game has been played through).
- Sound.
- The Workshop.
- The Mission Report.
- Keyboard and mouse controls in missions: W / A / S / D, Space, Q, Shift, E, F, V, Tab / Escape,
  Enter, I / J / K / L, the mouse buttons for the arm units, and the mouse turning the camera.
- Keyboard control of the menus (Enter / Space, Escape / Backspace) and choosing a mission with
  the keys.

**Expected to work, awaiting author confirmation:**

- Saving (Setup and after a restart).
- Entering the pilot name.
- Window modes: windowed, borderless fullscreen, fullscreen; F11 / Alt+Enter.
- Window resolution.

**Limited:** the mouse in the menus does not point at a line: the wheel steps up and down, the
buttons choose and go back; on the mission select map moving the mouse moves the cursor.

**Not tested:** the gamepad; any game version other than the one in the table below.
Everything not listed here is **not confirmed**.

### Performance: what to expect

Measured with v0.1.7 in one of the heaviest fights (Story mission 06-5, map m3200), scripted, on the
development PC (Intel Core 5 210H: 4 performance cores with Hyper-Threading and 4 efficient cores,
12 threads; GeForce RTX 4050 Laptop; mains power), once per setting, so take them as a guide (±2 fps):

| CPU available to the game | Heavy fight, average | lowest 5 s |
| --- | --- | --- |
| all 12 threads | **27-28 fps** | 23 fps |
| 6 cores (6 threads) | 26.7 fps | 20.6 fps |
| all threads at 70 % of the clock | 25.7 fps | 13 fps |
| 4 cores (4 or 8 threads) | **11-15 fps** | 7-11 fps |
| 4 cores at 70 % of the clock | 14-16 fps | 11-12 fps |

Weaker PCs were imitated by limiting the game to some of the cores and lowering the CPU's maximum
state in Windows' power plan. The number of cores matters far more than their speed: the game keeps
about six threads busy at once (the SPU job workers, the SPU kernels, the renderer, the game's main
threads). The menus, the Workshop and calm parts of missions reach 30 fps on all of these.

**Minimum:** a 64-bit CPU with AVX2, FMA3 and BMI2 (Intel Core 4th generation "Haswell" 2013 or
newer, AMD Ryzen or newer); the launcher and the game check it and say so instead of crashing.
**For about 30 fps in heavy fights:** 6 or more cores. On a 4-core CPU the game runs, but heavy
fights drop to about 11-15 fps. How much the graphics card matters has not been measured (the game draws
with Direct3D 11; 1280x720 and the menus are light).

**Please tell us your numbers:** when you open an Issue, give your CPU, graphics card, the fps you see
(the game's log `runs\<date>\acvd.log` writes `frames/s` every 5 s) and where in the game.

- The game's engine runs natively at 30 fps, so a higher frame-rate limit in the launcher alone does not
  make the game faster. **30 is the recommended setting.**
- Experimental, **60 fps**: More > Game steps at 60 per second makes the game's simulation step 60 times a
  second; set Frame rate to 60 too. The menus, the Workshop and calm scenes then run at up to 60 fps;
  missions go above 30 where the scene allows (a scripted fight in Story mission 02 on the development
  PC: 23-58 fps, median 36), heavy fights stay heavy. The game's speed does not change. Off by default
  (after turning it on, Rebuild the game once: it adds a hook).

## Supported game versions

| Version | State |
| --- | --- |
| USA `BLUS31194`, decrypted dump of your own disc | **tested** (the only tested version) |
| USA, PSN (digital) version | not tested |
| EUR `BLES01898` | not tested |
| Other regions and versions | not supported |

The code patches (`data/ppu_patches.txt`) and the SPU code manifest (`data/spu_manifest.txt`) are
tied to one exact build of the game's `EBOOT`. On other versions they may not apply, which can
cause crashes or slow running. The launcher compares your `EBOOT.elf` with the tested one and
warns you if it differs, but lets you continue.

## What you need

- Windows 10 or 11, 64-bit, and a graphics card with Direct3D 11.
- A CPU with AVX2, FMA3 and BMI2 (Intel Haswell 2013 / AMD Ryzen or newer); 6 or more cores for
  about 30 fps in heavy fights (see [Performance](#performance-what-to-expect)).
- Free disk space: the launcher shows how much it needs and how much is free, and does not start
  Set up if there is not enough.
- An internet connection for the first Set up: the build tools are downloaded and each archive is
  checked against a SHA-256 stored in `data/toolchain.txt`.
- Your own legal copy of the game: the disc as a folder (with `PS3_GAME` inside) and its decrypted
  `EBOOT.elf`.
- Files of the PS3 system software (version 4.93) from your own console: the system modules and
  `flashATRAC.pic` and `flashMP3.pic` (from `dev_flash/sys/external`). `flashMP3.pic` is needed
  for sound: without it the game stops before the tutorial question, and the log names the
  missing file. The launcher accepts these files only if their SHA-256 matches known values.
- A `keys.txt` with the keys for the game's script files, from your own copy of the game (the
  format is described under [Keys](#keys-for-the-games-script-files)). The launcher checks its
  format and copies it into place (More > Choose keys.txt..., also offered when you press Play
  without it). The project does not provide keys.

## What is not in this repository

Source code only: no game files, no system software, no generated code (`local\gen`), no keys,
and nothing recorded from the game (`spu_cache`, `spu_collected`, `spu_jobs`, the shader cache, frame
captures). All of that is made on your PC and stays there. The files in `data\` hold only
positions, hashes and patch rules.

## How to run it (launcher not tested on a clean installation)

1. Download the launcher (`ACVD-Launcher.exe`) from the [Releases page](https://github.com/Mskfreddy67/ACVD-Port/releases) (its SHA-256 is in the release notes) and run it.
   The launcher goes in three steps; only the current step's button is active, a finished step gets
   a tick.
2. **Step 1, Game:** the launcher looks for the game (`BLUS31194`) in the usual places and in RPCS3's
   game list; **Use it** takes the folder it found, or **Browse...** chooses it (a folder inside the
   game, such as `PS3_GAME` or `USRDIR`, is fine: the launcher uses the folder holding `PS3_GAME`).
   **Step 2, Prepare files:** makes the decrypted files with your RPCS3 and the 4.93 system software
   update file. Files you decrypted yourself go under **Advanced**.
3. **Step 3:** press **Set up**. It imports your files, translates the code, builds the game and compiles what
   it can ahead of time. How long this takes on a clean PC has not been measured.
   At its end Set up starts the game once without a window, for about a minute and at most two
   (**Preparing game
   code**): the game builds some of its SPU code while running (it is in no file of the game), and
   this records it so it is translated before you play. On the development PC this added about
   4 minutes and covered 263 of the 266 pieces a first session met. **Skip** leaves it for the
   first session; without `keys.txt` the step is skipped.
4. Press **Play**. At its first start the game copies its data from the disc into the data folder
   (5.5 GB, with its own progress bar; less than a minute on an SSD), as it does on the console.
   While you play, the game records the SPU code that is still not translated (it
   runs slowly the first time). When you quit, the launcher offers to translate it (one more
   rebuild); you can decline and use More > Rebuild the game later.
5. **Set up** also compiles the game's shaders and keeps them in a cache. If some are missing, the game
   compiles them in the background while the logos and menus run.

Settings in the launcher (stored in `settings.ini`):

| Setting | Values | Recommended |
| --- | --- | --- |
| Window mode | Windowed, Borderless fullscreen, Fullscreen (F11 / Alt+Enter switch) | expected to work, awaiting author confirmation |
| Resolution (windowed) | 1280x720 up to 3840x2160 | expected to work, awaiting author confirmation |
| Frame rate | 30, 60, 120, 144, display refresh rate, uncapped | 30 |
| More > Render scale | 50 % to 200 % of the output resolution | 100 % (higher is sharper and costs GPU time) |
| More > Anisotropic filtering | Off, 2x, 4x, 8x, 16x (the game's mipmapped textures only) | Off (as on the console); checked in scripted runs only |
| More > Anti-aliasing (FXAA) | Off, On (a smoothing pass over the finished frame; softens the HUD text a little) | Off (as on the console); checked in scripted runs only |

## Controls

Default bindings from `settings.ini` (all can be changed there). All keyboard and mouse
controls below are confirmed, except the mouse in the menus (checked in scripted runs only). The gamepad is
**not tested**.

| Action | Default input | State |
| --- | --- | --- |
| Move; menu cursor in the mission-selection menu | W / A / S / D | confirmed |
| Turn and look | mouse; or I / J / K / L | confirmed |
| Left arm unit / right arm unit | left / right mouse button | confirmed |
| Shoulder unit | E | confirmed |
| Jump / boost drive | Space | confirmed |
| Boost on/off, high boost | Q, Shift | confirmed |
| Recon unit, scan mode | F, V | confirmed |
| Pause, select | Tab or Escape, Enter | confirmed |
| Menus: confirm, back; choose a mission | Enter / Space, Escape / Backspace; keys | confirmed |
| Menus with the mouse: up / down, confirm, back | the wheel; left button; right button (a click). Moving the mouse moves the cursor on the mission select map only (PC SETTINGS: MOUSE MOVES MENU CURSOR, off; MOUSE MOVES MAP CURSOR, on) | scripted runs only |
| Workshop / Garage: turn the camera around the AC | hold the right or the middle mouse button and move the mouse; or I / J / K / L (Num 8 / 4 / 5 / 6) | right button: scripted runs only |
| Gamepad | | not tested |

## Known problems

| Problem | Details |
| --- | --- |
| Rare freezes: fps drops to 0 for a few seconds or longer, sometimes in the Workshop and while parts are loading; seen 1-8 times per session | known, cause not found (the log says `STALL`). A guard against a crash while parts load was added. If the game does not recover, restart it |
| The AC can turn white or pink in the Workshop after a while | a fix is in; not confirmed over long sessions |
| The game could stop after 35-50 minutes of play (0.1.0-beta) | FMOD's memory ran out; v0.1.1 serves such allocations from outside the heap. A 45-minute play was clean; long sessions still to be confirmed |
| "Graphics device removed" (DEVICE_HUNG) in long missions | seen three times in test runs; the game shows a message and quits; v0.1.1 logs the last draws to find the cause |
| Mouse | in the menus it does not point at a line (the wheel steps); the pause menu inside a mission needs the keyboard; turning the camera in missions works (confirmed); there is no mouse aiming reticle |
| Heavy fights run a little below 30 fps; much lower on 4-core CPUs | 27-28 fps on the development PC with v0.1.7 (6 cores and more), 11-15 fps with 4 cores; see Performance |
| Not tested | other game versions, the gamepad, a clean launcher installation |

More detail: [`notes/findings.md`](notes/findings.md) and
[`notes/release-checklist.md`](notes/release-checklist.md).

## Roadmap

In order of priority, with no promised dates:

1. **Stability:** find and fix the rare freezes (fps 0), DEVICE_HUNG, and FMOD running out of
   memory after 35-50 minutes.
2. **Graphics bugs:** the white or pink AC in the Workshop.
3. **Performance:** raise fps in heavy fights to a steady 30.
4. **Mouse and controls:** mouse aiming (reticle), the mouse in the pause menu of a mission, entering
   the pilot name from the keyboard, gamepad support.
5. **Convenience:** the launcher has steps, finds the game and checks the game version and `keys.txt`
   (since 0.1.1 and 0.1.4); a check on a clean installation is still to do.
6. **Other game versions:** testing the PSN version and EUR `BLES01898`.
7. **Linux:** to be investigated; this is research, not a promise. The renderer uses Direct3D 11
   and runs on Windows only. Options: running under Wine/Proton (not tested) or a separate Vulkan
   renderer (a large amount of work).

## How it works

- **PPU code.** `acvd-recomp` reads the decrypted `EBOOT.elf`, finds every function (95,176 of
  them) and translates each one into C++. The runtime and the generated code are compiled
  together into `acvd.exe` with `llvm-mingw`.
- **SPU code.** `acvd-spurecomp` translates the game's SPU programs ahead of time. The ones listed
  in `data/spu_manifest.txt` (positions and hashes, no code) are found in your game files during
  Set up; the code the game builds at run time is recorded by a short run at the end of Set up and
  while you play (`--spu-collect`), and translated afterwards (in units of its own, so adding to it
  compiles only those). SPU code
  that is not translated runs in an interpreter, which is slow.
- **Graphics.** The RSX command stream is drawn with Direct3D 11. The game's vertex and fragment
  programs are converted to HLSL.
- **System.** Files, saves, audio, input, threads and synchronisation are reimplemented in C++.
  Some firmware libraries (SPURS, the SPURS job queue, video decoding) run as recompiled code
  taken from your own system software files.

## Building from source

Needs the files listed above and the toolchain in [`data/toolchain.txt`](data/toolchain.txt)
(llvm-mingw, CMake, Ninja); `tools\bootstrap.ps1` downloads it and checks every archive's SHA-256.

```powershell
.\tools\build.ps1 -Target acvd-recomp
.\tools\build.ps1 -Target acvd-spurecomp
.\tools\build.ps1
```

Output: generated code in `local\gen`, the build in `local\build`, a log of every run in
`local\runs`. A release launcher carries these sources inside it (`tools\release\export.py` packs
them).

### Keys for the game's script files

The game's Lua scripts (`bind/script.bhd.sdat`, `script.bdt.sdat`) are SDATA files. The port
decrypts them once and keeps the result, but the keys are not in this repository. Put them into
`keys.txt` in the `config` folder of the data folder (`local\config\keys.txt` in a development
setup) or next to `acvd.exe`:

```text
SDAT_KEY   = <32 hex digits>
EDAT_KEY_0 = <32 hex digits>
EDAT_KEY_1 = <32 hex digits>
```

Without them the log names the file that could not be decrypted and where `keys.txt` is expected.

## Credits and licenses

This port is built on the static recompilation runtime of the ARMORED CORE 4 and ARMORED CORE:
For Answer native ports by SulphurS16 and contributors
([AC4-Port](https://github.com/SulphurS16/AC4-Port), [ACFA-Port](https://github.com/SulphurS16/ACFA-Port),
both MIT). Verdict Day runs on a newer FromSoftware engine, so much of that runtime had to be
adapted; some parts are still the AC4 port's code and have not been checked with this game.

Several speed-ups (native Edge geometry functions, FMOD's SPU mixer, the native job queue) follow
the approaches of OveredV, the ARMORED CORE V native port by shameless-vibecoder and contributors
([OveredV](https://github.com/shameless-vibecoder/OveredV), MIT); the native decoding of the 3D
models' triangle lists uses its algorithm.

Thanks to WhoseverPainter for PR #2: the source of the `-frounding-math` change, of the 60 Hz hooks
and of earlier graphics fixes.

The source code is under the MIT license ([`LICENSE`](LICENSE)); third-party components and their
notices are listed in [`THIRD_PARTY.md`](THIRD_PARTY.md).

ARMORED CORE: VERDICT DAY is © FromSoftware, Inc. This is an unofficial project with no
connection to FromSoftware or Bandai Namco; ARMORED CORE is a trademark of its owners.

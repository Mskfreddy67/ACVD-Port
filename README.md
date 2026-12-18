# ARMORED CORE: VERDICT DAY: unofficial native PC port

> [!IMPORTANT]
> - **Unofficial fan project.** Not affiliated with, endorsed or sponsored by FromSoftware,
>   Bandai Namco Entertainment, Sony Interactive Entertainment or any other rights holder.
>   ARMORED CORE is a trademark of its owners.
> - **You need your own copy of the game.** This repository contains no game data, no game code
>   and no keys. Everything taken from the game is generated on your PC from your own dump.
> - **Work in progress.** Expect bugs, low frame rates in heavy fights and crashes in long
>   sessions (see Known problems).
> - **No online play.** Network and PSN functions are offline stubs.
> - Do not ask for game files, keys or pre-built game code: they will not be provided.

## What you get

- A native 64-bit Windows version of **ARMORED CORE: VERDICT DAY** (PS3), made by static
  recompilation: the game's PowerPC (PPU) and SPU code is translated ahead of time into C++ and
  compiled on your PC. Nothing is emulated at run time except SPU code not translated yet.
- The whole game offline: Setup, World Menu, Workshop, Sortie, missions and the AC test.
- The game's own sound (FMOD), saves, the on-screen keyboard.
- Keyboard, mouse and gamepad with Verdict Day's control layout; the mouse turns and looks, the
  mouse buttons fire the arm units.
- Window or borderless fullscreen (F11 / Alt+Enter), any resolution.

| Region | Disc | State |
| --- | --- | --- |
| USA | `BLUS31194` | the version this port is developed with |
| Europe | `BLES01898` | not tested |

## What is not in this repository

Source code only. There is no game data, no game code, no keys, no PS3 system software and no
file made from them: the generated C++ (`local\gen`), the recorded SPU code (`spu_cache`,
`spu_collected`), the shader cache, the translated or prepared game files and screenshots of game
scenes made for analysis are all made on your PC and stay there. The two manifests in `data\`
(`spu_manifest.txt`, `ppu_hooks.txt`/`ppu_patches.txt`) hold only positions, hashes and patch rules.

## What you need to play

1. **Your own copy of the game** (disc dump of `BLUS31194`), as a folder: `PS3_GAME` with
   `EBOOT.BIN`, and its `EBOOT.elf` decrypted.
2. **PS3 system software files** from your own console or RPCS3: the 11 system modules (version
   4.93) and `dev_flash/sys/external/flashATRAC.pic` and `flashMP3.pic`. The launcher accepts the
   files only if their SHA-256 matches, and can prepare them from an installed RPCS3 in one step.
3. **Keys** for the game's script files in a `keys.txt` (see below); they are not provided.
4. A 64-bit Windows 10/11 PC with a Direct3D 11 graphics card, free disk space for the build
   (the launcher checks it before it starts and says how much it needs) and an internet connection
   for the first setup: it downloads the build tools and checks each archive against a known
   SHA-256.

The launcher (`ACVD-Launcher.exe`) does the rest: it imports your files, generates and builds the
game on your PC (this takes a while the first time) and starts it. Nothing is uploaded.

## Status (December 2026)

### What works

- Boot, the Setup screen (with the on-screen keyboard for the pilot name), save data.
- World Menu, Workshop (the garage is drawn at 30 fps), Sortie.
- Missions and the AC test: they start, can be played and can be left again.
- Sound through the game's FMOD.
- Keyboard, mouse and gamepad, with Verdict Day's control layout. The mouse turns and looks,
  and the mouse buttons fire the arm units.

### Known problems

| Problem | Details |
| --- | --- |
| Combat runs at about 25 fps (target 30); heavy fights drop to 15-20 | the game's SPU work is the bottleneck |
| The AC can turn pink or white in the Workshop after a while | a fix is in; not yet confirmed over long sessions |
| The game can freeze for a few seconds (the log says `STALL`), rarely longer | the native geometry job queue sometimes waits for a job; recorded, cause not found. If the game then stops for good, restart it |
| The Team Menu's team emblem may not stay set; emblem previews can stay empty | offline saves; recorded |
| The game can end with "graphics device removed" (DEVICE_HUNG) in long sorties | seen three times in test runs; the game now shows a message box and quits cleanly |
| The mouse works only in missions (it turns the camera); it does nothing in the menus | `[mouse] mode` is stored but not used yet |
| Black blocky smoke after explosions; booster glow seen through objects | recorded, not investigated yet |
| The game can stop after 35-50 minutes of play | FMOD's memory runs out (the game's own error message); being investigated |
| Sound can drop out in heavy fights | FMOD's SPU mixer is overloaded |
| Short stalls (0.1-0.3 s) the first time a shader is used | shaders are compiled while you play and kept in a cache on your PC; each one stalls once, so the first missions hitch more than later ones |
| No online play | network and PSN functions are offline stubs |

The full list with technical details is in [`notes/findings.md`](notes/findings.md); the next
steps are in [`notes/plan.md`](notes/plan.md).

## How it works

- **PPU code.** `acvd-recomp` reads the decrypted `EBOOT.elf`, finds every function (95,176 of
  them, with no unresolved indirect branches) and translates each one into C++. The runtime and
  the generated code are compiled together into `acvd.exe` with `llvm-mingw`.
- **SPU code.** `acvd-spurecomp` translates the game's SPU programs ahead of time. The code is
  collected from test runs (`--spu-collect`, then `tools\spu_aot.ps1`); anything not collected yet
  runs in an SPU interpreter.
  - **For players:** the setup translates the SPU code whose place in your game files is listed in
    `data/spu_manifest.txt` (positions only, no game code). A few hundred pieces of SPU code are made
    while the game runs and cannot be listed that way. The launcher starts the game with
    `--spu-collect`, which writes those pieces to `<install folder>\spu_collected` on your PC; they
    run slowly (interpreted) in that first session. When you quit, the launcher offers to translate
    them: it rebuilds the game once (a few minutes) and they run at full speed from then on. You can
    say no and use More > Rebuild the game later. Nothing leaves your PC, and the recorded files hold
    your game's code, so they are never part of the repository or a release.
- **Graphics.** The RSX command stream is drawn with Direct3D 11. The game's vertex and fragment
  programs are converted to HLSL.
- **System.** Files, saves, audio output, input, threads and synchronisation are reimplemented
  in C++ (HLE). Some firmware libraries (SPURS, the SPURS job queue, video decoding) run as
  recompiled code taken from your own PS3 system software files.

## Building

### What you need

- A decrypted `EBOOT.elf` and the game files from your own copy of the game.
- PS3 system software files, including both
  `dev_flash/sys/external/flashATRAC.pic` and `dev_flash/sys/external/flashMP3.pic`.
  `flashMP3.pic` is FMOD's MP3 decoder: without it the game has no sound system and stops before
  the tutorial question. The log names the missing file.
- The toolchain listed in [`data/toolchain.txt`](data/toolchain.txt) (llvm-mingw, CMake, Ninja).
  `tools\bootstrap.ps1` downloads it and checks every archive's SHA-256.

### Keys for the game's script files

The game's Lua scripts (`bind/script.bhd.sdat`, `script.bdt.sdat`) are SDATA files. The port
decrypts them once and keeps the result, but the keys are not in this repository. Put them into
`keys.txt` in the data folder's `config` folder (`local\config\keys.txt` in a development
setup) or next to `acvd.exe`:

```text
SDAT_KEY   = <32 hex digits>
EDAT_KEY_0 = <32 hex digits>
EDAT_KEY_1 = <32 hex digits>
```

Without them the log names the file that could not be decrypted and where `keys.txt` is expected.

### Build

```powershell
.\tools\build.ps1 -Target acvd-recomp
.\tools\build.ps1 -Target acvd-spurecomp
.\tools\build.ps1
```

| Folder | Contents |
| --- | --- |
| `local\gen` | the generated C++ code |
| `local\build` | the build, including `acvd.exe` |
| `local\runs` | a log for every run |

### Testing and analysis

- `tools\ctl.ps1` starts the game on the test profile (`local\testuser`) and drives it through a
  control file: `press` (pad buttons), `shot` (save a screenshot), `quit`.
- Analysis scripts are in `acvd-recomp\`, for example:

```powershell
.\acvd-recomp\diag.ps1 -Elf D:\ACVD_dec\EBOOT.elf
```

## Credits

This port is built on the static recompilation runtime of the ARMORED CORE 4 and ARMORED CORE:
For Answer native ports by SulphurS16 and contributors
([SulphurS16/AC4-Port](https://github.com/SulphurS16/AC4-Port)). Verdict Day runs on a newer
FromSoftware engine (Dantelion2, FMOD sound, SPURS job queues), so much of that runtime had to be
adapted. Some parts are still the AC4 port's code and have not been checked with this game.

Several speed-ups (native Edge geometry functions, FMOD's SPU mixer) follow the approaches of
OveredV, the ARMORED CORE V native port by shameless-vibecoder and contributors
([shameless-vibecoder/OveredV](https://github.com/shameless-vibecoder/OveredV), MIT); the details
are in [`THIRD_PARTY.md`](THIRD_PARTY.md).

## License

The source code is under the MIT license ([`LICENSE`](LICENSE)); third-party components are listed
in [`THIRD_PARTY.md`](THIRD_PARTY.md).

## Release

**The first release comes out on Friday, 18 December 2026.** Until then this repository is for
developers and testers.

![The Workshop in the port (1920x1200)](docs/workshop.webp)

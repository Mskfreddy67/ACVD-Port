# ARMORED CORE: VERDICT DAY — unofficial PC port (work in progress)

An unofficial native Windows version of **ARMORED CORE: VERDICT DAY** (PS3, USA `BLUS31194`;
EUR `BLES01898` is not tested). The game's PS3 PowerPC (PPU) and SPU code is translated ahead of
time into C++ and built into a native 64-bit Windows program on your PC, from your own copy of the
game.

It is built on the static recompilation runtime of the ARMORED CORE 4 / For Answer native ports
by SulphurS16 and contributors ([SulphurS16/AC4-Port](https://github.com/SulphurS16/AC4-Port)).
Verdict Day runs on a newer FromSoftware engine (Dantelion2, FMOD sound, SPURS job queues), so
much of that runtime had to be adapted; parts of it are still the AC4 port's and not yet checked
with this game.

This repository contains no game data, no game code and no keys.

Not affiliated with, endorsed or sponsored by FromSoftware, Bandai Namco Entertainment, Sony
Interactive Entertainment or any other rights holder. ARMORED CORE is a trademark of its owners.

## Status (2026-12-11)

**Not playable yet.** For developers and testers.

Works:
- Boot, the Setup screen (pilot name with the on-screen keyboard), saves, the World Menu.
- Workshop, with the garage drawn (~30 fps).
- Sortie: missions and the AC test start and can be left again.
- Sound (FMOD).
- Keyboard, mouse and pad, with Verdict Day's controls (the mouse buttons fire the arm units).

Open problems (details by priority in [`notes/findings.md`](notes/findings.md), next steps in
[`notes/plan.md`](notes/plan.md)):
- Combat runs at ~8-9 fps (target 30): the SPU work is the bottleneck.
- In combat the AC is drawn black (some cube maps are not converted right).
- Parts of the scene or whole objects sometimes vanish (reported, not reproduced yet).
- There is no launcher and no release: the game is prepared and built by hand (below).
- Online play (PSN) is not supported: the network and PSN functions are offline stubs.

## How it works

- **PPU:** `acvd-recomp` reads the decrypted `EBOOT.elf`, finds its functions and translates each
  into C++ (95,176 functions, 0 unresolved indirect branches). `llvm-mingw` compiles them with the
  runtime into `acvd.exe`.
- **SPU:** SPU programs are translated ahead of time as well (`acvd-spurecomp`, code collected from
  runs with `--spu-collect` and `tools\spu_aot.ps1`); code not collected yet runs in an
  interpreter.
- **Graphics:** the RSX command stream is drawn with Direct3D 11; the game's vertex and fragment
  programs are converted to HLSL.
- **System:** files, saves, sound output, input, threads and synchronisation are reimplemented in
  C++ (HLE). Some firmware libraries (SPURS, the SPURS job queue, video decoding) run as recompiled
  code from your own PS3 system software files.

## Building (developers)

Needs: your decrypted `EBOOT.elf` and game files, PS3 system software files including
`dev_flash/sys/external/flashATRAC.pic` **and** `flashMP3.pic` (FMOD's MP3 decoder: without it the
game has no sound system and stops before the tutorial question; the log names the file), and the
toolchain from `data/toolchain.txt` (`tools\bootstrap.ps1` downloads it).

```powershell
.\tools\build.ps1 -Target acvd-recomp
.\tools\build.ps1 -Target acvd-spurecomp
.\tools\build.ps1
```

The generated code goes to `local\gen`, the build to `local\build`, run logs to `local\runs`.

Test runs: `tools\ctl.ps1` starts the game on the test profile (`local\testuser`) and drives it
through a control file (`press`, `shot`, `quit`). Analysis scripts are in `acvd-recomp\`:

```powershell
.\acvd-recomp\diag.ps1 -Elf D:\ACVD_dec\EBOOT.elf
```

## Inherited from the AC4 / For Answer ports

These exist in the code but are not checked with Verdict Day yet: render scale, the frame rate
setting, the in-game PC SETTINGS screen, key bindings, community mods (files in
`Saved Games\ARMORED CORE VERDICT DAY\mods` replace the game's) and `--regulation` files.

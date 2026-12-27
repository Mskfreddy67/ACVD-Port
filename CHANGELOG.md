# Changelog

## 0.1.7 (2026-12-27)

After the update press Set up once: it rebuilds what changed.

Heavy fights are faster: in story mission 06-5 (map m3200) about 27-28 fps on the development PC,
before about 21 (the four changes under Game below). On 4-core CPUs heavy fights stay at about
11-15 fps (README, Performance).

Fixed
- A new install could not get past the first start: the game stopped at "Could not detect system
  storage" (and, with its folder made by hand, at "An error occurred while saving game data"). At
  its first start the game copies its data from the disc to its install folder (5.5 GB, a progress
  bar, less than a minute on an SSD); the port did not make that folder the way the PS3 does, and
  the copy found no folder to write into. Installs that already had the copy (made earlier, as on
  the author's PC) were not affected. Checked from a clean Set up: the game installs its data, starts
  offline and reaches the new pilot's Setup. The launcher's disk space check counts those 5.5 GB
  too, until the copy is there.

Launcher
- 100 more pieces of mission code are translated during Set up (story mission 06-5, met later in
  the fight than the headless run reached; SPURS kernels 1-2, found in EBOOT.elf, libsre and
  libspurs_jq).
- 12 more pieces of the system library that plays the game's movies (libdmuxpamf) are translated
  during Set up: met when a movie played in the author's session.
- Set up also finds the game's SPU job programs that no recorded piece covers (10 of the 29 in
  EBOOT.elf) and translates them, without the game having to run them first. Set up takes about
  1-1.5 minutes longer the first time.
- The game's own icon: Set up makes it from your game folder's PS3_GAME\ICON0.PNG
  (<data>\icon\game.ico, 16-256 px) and puts it into the game it builds, the game window, the
  desktop and Start menu shortcuts and the launcher's window. Without ICON0.PNG the neutral icon
  stays. The picture never leaves your PC: the release launcher file keeps the neutral icon.
- Two boxes in the launcher window, under Frame rate: "Desktop shortcut" and "Start menu shortcut".
  Ticking one makes the shortcut at once (with the game's icon when Set up has made it, else the
  launcher's), unticking deletes it. They show the shortcuts that are really there, also ones you
  deleted or made yourself, and stay greyed out until Set up has built the game ("Available after
  Set up"). The question about shortcuts after the first Set up and the More menu's shortcut item
  are gone.
- The CPU is checked when the launcher opens: on a CPU without AVX2 / FMA3 / BMI2 (older than Intel
  Haswell 2013 or AMD Ryzen / Excavator) the status line says so and Set up and PLAY stay off.
  Before, only Set up checked it.
- New SPU code recorded in play changes only the source files its pieces fall into (each piece goes
  to a fixed file chosen by its hash), so translating it after a session compiles fewer files.

Game
- acvd.exe checks the CPU before any of its own code runs: on a CPU that is too old it shows a
  message and quits instead of crashing.
- In the game's menu lists moving the mouse no longer moves the selection: the wheel steps up and
  down, the left button chooses, the right one goes back, so a mouse moved while you choose changes
  nothing. On the mission select map the mouse still moves the cursor. Two settings in SYSTEM > PC
  SETTINGS (settings.ini [mouse]): MOUSE MOVES MENU CURSOR (menu_move, off) and MOUSE MOVES MAP
  CURSOR (map_move, on). Missions are as before.
- The job code that unpacks the 3D models' triangle lists runs as native code (about 2.7 times
  faster, the same result to the bit, checked against the original code). ACVD_EDGE_IDX=0 turns it
  off. The decoding algorithm comes from OveredV, the Armored Core V port (MIT; see
  THIRD_PARTY.md).
- The skinning of the animated models on the job threads computes only the positions (all the
  culling needs): the game skins its models on the GPU itself, and the normals and tangents the
  job computed never left it. Any job that goes another way still gets them in full. What the
  jobs send to the GPU is unchanged (checked against the original code on four scenes).
  ACVD_SKIN_POSONLY=0 turns it off.
- The checks that the job code is the expected one no longer run again for every job (each job
  wrote a few header bytes next to the code, which made every check start over). Heavy fights
  gain several frames per second. ACVD_CODE_SEQ=0 turns it off.
- A screen copy the game makes every frame in fights and in the garage is now made on the graphics
  card instead of being read back to memory first (the renderer no longer waits 4-10 ms per frame
  for the graphics card). ACVD_GPU_BLIT=0 turns it off.

## 0.1.6 (2026-12-26)

After the update press Set up once: it rebuilds what changed.

Fixed
- A mission could hang on NOW LOADING while the game recorded SPU code (the launcher always plays
  with that on, so most likely in the first session). The mission jobs' code, loaded again and
  again, was analysed anew at every load before the game checked whether it was already recorded,
  and the load never finished (seen with story mission 06-5). A piece already recorded is now
  recognised at once. Checked on a copy of the author's save: hung before; after, six story
  missions (one per open area) load and play with recording on.

Launcher
- 235 more pieces of the game's mission code are translated during Set up: 178 found in EBOOT.elf
  and 57 in the system library libsre (SPURS kernels 1-3; found by playing six story missions, one
  per open area). Fights in these missions no longer slow down in the first session (before: 17-23
  fps until the translation after the session). With the 63 pieces found earlier (also new in this
  version), 298 in all.
- The question after a session ("translate the SPU code met in play?") counts only new pieces, not
  yet translated; before it gave the total of all recorded pieces.

Controls
- Workshop / Garage: hold the right mouse button and move the mouse to turn the camera around the
  AC (as with the middle button or I / J / K / L; see README, Controls). A right click without
  movement is still "back", sent when the button is let go.

## 0.1.5 (2026-12-25)

After the update press Set up once: it rebuilds what changed and runs the new step.

Launcher
- Set up now records and translates the game's FMOD sound code itself (new last step, Preparing
  game code). Before, this code was met only in the first session: there the sound dropped out and
  the game froze for seconds until you pressed "Yes" after quitting. FMOD builds it in memory while
  the game runs, so it is in no file of the game; Set up starts the game once without a window to
  record it.
- The step takes about a minute, at most two, and Skip leaves it for the first session. It ends once
  no new code came for 20 s (a slower PC gets the time it needs). When it is skipped, stops at its
  time limit, fails or keys.txt is missing, Set up still finishes and the question after the first
  session stays.
- On the development PC: 263 of the 266 pieces a first session met, about 4 minutes more for the
  whole step with the rebuild; the first session after it had no dropped sound and no stalls.
- Recorded SPU code is translated into files of its own: translating more of it compiles only those
  (about 3 minutes instead of about 12).

## 0.1.4 (2026-12-25)

After the update press Set up once: it rebuilds what changed.

Launcher
- Steps: 1 Game, 2 Prepare files, 3 Set up, then PLAY. Only the current step's button is active;
  a finished step has a tick.
- Choosing a folder inside the game (PS3_GAME, USRDIR or deeper) uses the folder holding PS3_GAME,
  and says so.
- Looks for the game (BLUS31194) in the usual places and in RPCS3's game list; "Use it" takes the
  folder it found.
- The decrypted files' folder moved under Advanced (Prepare files makes those files).
- Each line under a field says what to do, with the button beside it; Prepare files no longer opens
  message boxes that repeat those lines.

## 0.1.3 (2026-12-25)

After the update press Set up once: it rebuilds what changed.

Launcher
- A new look after the game's own menus: dark navy, a header band, cyan for what is selected and
  orange for hints (colours and shapes only, no game assets).

Graphics (all off by default: the picture is as before until you turn them on)
- More > Anisotropic filtering: Off / 2x / 4x / 8x / 16x on the game's mipmapped textures
  (`anisotropy` in settings.ini). Rendered surfaces and point-sampled textures are left as they are.
- More > Anti-aliasing (FXAA): a smoothing pass over the finished frame (`antialiasing = fxaa`). It
  also softens the HUD text a little.
- Render scale (More > Render scale, 50-200 %) checked again at 50, 150 and 200 %.

Performance
- Skinning (the native SkinVertexes) checks for values out of the PC's float range on its three
  results instead of all twelve intermediate values: the same output (bit-exact in the self-test),
  the function 8-10% faster. `ACVD_SKIN_FASTCHECK=0` brings back the full checks.

Fixes
- The frame rate settings above 60 (120, 144, Uncapped, a faster display's refresh) work in missions
  again: the port did not notice that a mission had started, so the game stayed at 60 there too.
- The game's SPU code is compiled without constant folding under the PC's default rounding (the SPU
  rounds toward zero): `-frounding-math`, from PR #2 by WhoseverPainter. Self-tests unchanged.
- More > Game steps at 60 per second: its description said combat stays at 22-28 fps. Measured in a
  mission (Story 02, scripted fight): 23-58 fps depending on the scene, the game's speed unchanged.

## 0.1.2 (2026-12-24)

After the update press Set up once: it rebuilds what changed.

Performance
- SPU job threads no longer wait idle for their turn at the output ring: a job that is not next is set
  aside, the thread starts another one, and the job is finished when its turn comes (the order of the
  output is unchanged). Heavy arena test: 21.3 -> 25.9 fps (+21.5% in 18 on/off pairs, every pair faster);
  less in calm scenes near the 30 fps limit. `ACVD_JQ_PARK=0` turns it off.
- The idle SPURS kernels 1-3 sleep until the line they wait for is written instead of spinning (1.3
  processor cores less): +8.6% more in the arena (24.9 -> 27.0 fps, 19 on/off pairs). Sleeping idle
  kernels: idea from PR #2 by WhoseverPainter. `ACVD_IDLE_SLEEP=0` turns it off.
- Almost no stalls the first time a shader is used: the game's shaders are compiled from your own game files
  before the first run (a step of the launcher's Set up, about half a minute on the test PC), and what is
  missing is compiled in the background while the logos and menus run. Test arena with an empty cache:
  28.3 s of compiling during the game before, 0.2 s after. `ACVD_SHADER_WARM=0` turns the background part off.

Sound
- Mission m3500: the sound no longer breaks up. FMOD's SFX reverb effect had no compiled version and ran
  in the SPU interpreter; it is now in data/spu_manifest.txt (56% of the sound blocks lost before, 0% after).

Graphics
- Effects drawn at half size (smoke, dust, booster glow) no longer show through walls and the AC, and the
  sun shadows of mountains and buildings appear in missions (they were missing). No change in fps.
  From PR #2 by WhoseverPainter. `ACVD_COLOR_DEPTH=0` turns it off.

Controls
- The mouse works in the menus: moving it or turning the wheel moves the cursor step by step, the left
  button confirms, the right one goes back, the middle one held turns the view. It does not point at a
  line, and the pause menu inside a mission still needs the keyboard. `ACVD_MENU_MOUSE=0` turns it off.

## 0.1.1 (2026-12-19)

Stability
- FMOD memory: a sample-data release was swallowed by a sign bug (every free of a block that was not
  served outside the heap counted as ours), so the sample heap never got blocks back; fixed.
  When the pool heap (id 4133) or a stream heap cannot allocate, the block is served from the
  runtime's own memory instead of ending the game with FMOD's out-of-memory panic
  (`ACVD_FMOD_SPILL=0` turns it off). The panic was reproduced with an injected failure
  (`ACVD_FMOD_FAIL_EVERY`) and is gone with the fallback. A 45-minute play with `ACVD_FMOD_LOG=1`
  showed no growth of live blocks.
- STALL: the log gets a passive snapshot (queue counters, each runner thread, all SPU threads, the
  render ring) after 3 s and after 20 s without a finished job, to find the cause.
- DEVICE_HUNG: the log lists the last 64 replayed draws and clears with the device-removed reason.
- The "5s BLACK SCREEN DUMP" log noise is only written with `ACVD_DIAG_BLACK=1`.

Launcher
- Prepare files looks for `rpcs3.exe` and `PS3UPDAT.PUP` itself (and says when a PUP has the wrong version).
- keys.txt: More > Choose keys.txt... checks the format and copies it to the data folder; Play offers
  it when the keys are missing. The launcher never shows or logs the values.
- Experimental option More > Game steps at 60 per second (off by default): menus, Workshop and calm
  scenes up to 60 fps; combat stays at about 22-28 fps. From PR #2 by WhoseverPainter. Needs one
  Rebuild the game after the update.

Performance (combat, measured in a heavy mission by switching each change on and off every 30 s;

Performance (combat, measured in a heavy mission by switching each change on and off every 30 s;
plan and results in `notes/perf-roadmap.md`)
- rsx-fifo: texture-unit, render-state and pixel-shader memos, SIMD index conversion, bulk writes
  of vertex programs and constants. Ideas from PR #2 by WhoseverPainter, rewritten for this tree.
- SPU: native `edgeGeomDecompressVertexes` (format 0xFE), bit-exact, with a self-test
  (`acvd.exe --edge-selftest`) and the `ACVD_JQ_VERIFY` check. Idea from PR #2 by WhoseverPainter.
- Together: mean 24.0 -> 26.2 fps in combat (+9.8% in paired blocks, 3.3 sigma), minimum 19 -> 22.
  `ACVD_V02_OPT=0` turns both off (`ACVD_FIFO_OPT=0`, `ACVD_EDGE_DECOMP=0` one at a time);
  `ACVD_AB=1 ACVD_AB_SCOPE=combined` switches them on and off during a run.
- Tried and dropped (patches kept locally, results in the roadmap): each of the two alone (below
  the bar), a wider job start window, queue depth 256, idle SPURS kernels sleeping.

Thanks to WhoseverPainter for PR #2, the source of the ideas above and of the 60 steps option.

## 0.1.0-beta (2026-12-18, pre-release)

Changes up to 2026-12-11 are listed here; later work (native job queue, game version check,
launcher SPU collection, fixes) is described in `notes/findings.md`.

The game now gets past Setup into the World Menu, Workshop and Sortie, plays missions and the AC
test, and returns from them. Not playable yet: combat runs at ~8-9 fps.

Boot and menus
- Sound: cellAudioCreateNotifyEventQueue creates a real event queue; FMOD starts (it needs
  `dev_flash/sys/external/flashMP3.pic`, a missing file is reported once in the log).
- On-screen keyboard: the result parameter is 12 bytes as in the SDK; the pilot name is accepted
  and FINISH on the Setup screen works.
- libspurs_jq runs natively; guest setjmp hooks; the first 3D scene no longer hangs.
- SDATA files are decrypted for cellFsSdataOpen (the Workshop no longer crashes on entry).
- Leaving a sortie (mission end, quitting the AC test) no longer ends in an FMOD heap panic: a
  scene's first sound-bank allocation waits for the previous scene's banks to be released.

SPU
- No Inf/NaN in single precision (the SPU has none): scene objects culled by mistake are drawn.
- Conditional indirect branches apply E/D only when taken; cached chunks are revalidated per
  written LS line; the float conversion scale is folded; no clock read or locked add per chunk.
- AOT coverage of the sortie's SPU code: garage ~30 fps, sortie from ~0.2 to ~8-9 fps.

Graphics
- The D3D11 device is created on the high-performance GPU.
- Only one of a color target and a depth buffer sharing an address is bound.
- Up to 1024 inline fragment constants.
- The RSX waits on a jump to itself instead of spinning.
- Cube maps the game renders are assembled from their face surfaces (the AC is lit in the garage).

Input
- Verdict Day's controls for the keyboard defaults (old For Answer defaults are migrated);
  cellPadSetPortSetting is honoured, so L2/R2 pressure reaches the game: the mouse buttons fire
  the arm units.
- The mouse turns and looks as the right stick; keys bound to a stick direction move the stick,
  also in menus (the Sortie map cursor and W/A/S/D in missions).

Tools
- ACVD_CTRL control file and `tools/ctl.ps1` for scripted test runs; HLE/LLE call logs only with
  `--trace-hle`.

## First bring-up (2026-11-15, before 0.1.0-beta)

First static recompilation and native run of **ARMORED CORE: VERDICT DAY** (PS3, BLUS31194) on
64-bit Windows with Direct3D 11, on the runtime of the ARMORED CORE 4 port (0.7.0). The
game reached its title and system screens; it was not playable.

- PPU: the whole `EBOOT.elf` is analysed and translated (today's analysis: 95,176 functions,
  7.2 million reachable instructions, 0 unresolved indirect branches).
- SPU: ahead-of-time SPU compiler (`acvd-spurecomp`, library `acvd_spu_gen`) with the SPU
  interpreter for code not compiled.
- Targets renamed to `acvd`, `acvd-recomp` and `acvd-spurecomp` (`ac4-*` names kept as aliases).
- HLE for the game's system calls: cellGame (boot, game data, parameters), cellSaveData (auto and
  list load/save), cellSysutil callbacks, cellNetCtl / sys_net and sceNp / sceNp2 / sceNpTrophy as
  offline stubs, cellPadGetInfo2.
- RSX: `NV4097_GET_REPORT` type 5 (ZCULL stats); `--shot <path>` frame captures.

---

The runtime started from the ARMORED CORE 4 / For Answer native port
([SulphurS16/AC4-Port](https://github.com/SulphurS16/AC4-Port), version 0.7.0); its own release
history is in that repository.

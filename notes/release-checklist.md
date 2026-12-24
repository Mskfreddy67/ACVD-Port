# Release checklist (status 2026-12-18)

| # | Item | Status |
|---|------|--------|
| 1 | Trophy check bypass as a recompiler patch rule (`data/ppu_patches.txt`) | DONE, fresh emit matches, 60 s run clean |
| 2 | SPU manifest (`data/spu_manifest.txt`, 5041 records, positions only) | DONE, verified byte for byte with acvd-prep |
| 3 | SPU code made at run time (264 records): collected on the player's first sessions, translated after (launcher asks) | DONE in code; full cycle NOT run (needs a clean install) |
| 4 | `tools/release/export.py` (source zip for the launcher) | DONE (2026-12-18): 251 tracked files + SOURCE.txt; the launcher built with `-DAC4_SOURCE_ZIP` (4.2 MB, zip inside); the unpacked tree configures and builds acvd-prep, acvd-recomp, acvd-spurecomp and the launcher. The unpack by the launcher itself (GUI) and the full game build from it are not run |
| 5 | `data/shader_manifest.txt` | NOT NEEDED since 2026-12-24 (shaders are compiled from the game archives); before: MOVED TO AFTER THE BETA (user decision 2026-12-18; `notes/plan.md`; README describes the first-use stalls). Reason: without it shaders compile while playing (first-use hitches 0.1-0.3 s each). `--shader-collect` has only 8 records; the recorded code is not in the 56 plain disc files (it is inside the game's archives, compressed), so a tool must read those archives to find positions. `acvd-recomp/gen_shader_manifest.py` is a placeholder. Not a crash risk. |
| 6 | Launcher end to end from a clean folder (import, firmware, generate, build, run) | NOT RUN: `notes/launcher-e2e-test.md` is the instruction for another PC |
| 7 | `test/unconfirmed` into `main` | PREPARED: branch `release/merge-prep` = main + test/unconfirmed (only README conflicted; both sides kept; tree identical to test/unconfirmed). Merging is waiting for the user's word |
| 8 | Push / release upload | WAITING for the user's permission |

## Repository audit (2026-12-18)
- Tracked files: sources, scripts, notes, `data/` (positions, hashes, patch rules), zlib, licenses. No `.elf/.self/.sprx/.pic/.bdt/.bhd/.rap/.spurec/.shrec/.dxbc/.key`, no `local/`, `spu_cache`, `spu_collected`, `gen/` in any commit of any branch (295 paths ever added checked); largest blob `data/spu_manifest.txt` 1.1 MB. No secrets patterns in history.
- FOUND: `acvd-recomp/diag-out/*.png` (11 images: render targets and display buffers captured from the game) are tracked and are on `origin/main`; `docs/workshop.webp` (README picture) is a game screenshot. Decision needed from the user (remove from the tree; removing from history needs a rewrite and a force push).
- FOUND: 6 commits on the remote branch `origin/perf/spu-gpr-locals` (and 23 on local `backup/main-before-author-rewrite`, 4 on `backup-before-acfa-cleanup`) carry personal e-mail addresses as author; `main`, `origin/main` and `test/unconfirmed` do not.

## Known issues for the beta (also in README)
- STALL: the native job queue sometimes sees no finished job for 3 s (1-8 times per session in about 20 of the logs); the game recovers or freezes. Seen without the self-check, so unrelated to it. Cause not found.
- Garage: one freeze (0 fps) in a test run with `ACVD_JQ_VERIFY=1` (the self-check's reference run hung, since guarded); not reproduced without it. The garage is drawn at 30 fps.
- Emblems: the Team Menu emblem does not stick offline; previews can stay empty (the load-time emblem images work since the surface store).
- Smoke: black blocky smoke after explosions; booster glow through objects. Not investigated.
- FMOD memory: the game can stop after 35-50 minutes (FMOD's own out-of-memory message).
- DEVICE_HUNG: three device removals in test runs (all with the native render ring on); the game now ends with a message box.
- Mouse: turns the camera in missions (`[mouse] mode = stick|camera`, both read) and fires; in menus it points and clicks (checked in settings_file.cpp and bindings.cpp 2026-12-18; the 2026-12-15 note saying otherwise was stale); no aim reticle. Little tested.
- keys.txt: the launcher checks its format and copies it (More > Choose keys.txt..., since v0.1.1).
- Shaders: 0.1-0.3 s stalls at the first use of each shader.
- Native self-check (`ACVD_JQ_VERIFY`) reports ~2-4 differing jobs per million that come from the check itself or timing, not from the native hooks.

## Game version check (2026-12-18)
The launcher compares the game folder and EBOOT.elf with the tested USA BLUS31194 disc 01.00 (EBOOT.elf SHA-256 58242fdd...57b3d, in `src/common/known_inputs.cpp`). Another disc version, the EUR disc or another EBOOT.elf gives an amber warning and a question at Set up; the tools then warn instead of stopping (`ACVD_ALLOW_UNVERIFIED`). Another title, a missing file or a non-ELF file stays an error. NOT run through the GUI; the disc check was tested with a console harness (tested, different and non-ELF files).

# Release checklist (status 2026-12-18)

| # | Item | Status |
|---|------|--------|
| 1 | Trophy check bypass as a recompiler patch rule (`data/ppu_patches.txt`) | DONE, fresh emit matches, 60 s run clean |
| 2 | SPU manifest (`data/spu_manifest.txt`, 5041 records, positions only) | DONE, verified byte for byte with acvd-prep |
| 3 | SPU code made at run time (264 records): collected on the player's first sessions, translated after (launcher asks) | DONE in code; full cycle NOT run (needs a clean install) |
| 4 | `tools/release/export.py` (source zip for the launcher) | DONE: 251 tracked files + SOURCE.txt, unpacks with Windows tar; launcher build with `-DAC4_SOURCE_ZIP` not run |
| 5 | `data/shader_manifest.txt` | NOT DONE: without it shaders compile while playing (first-use hitches 0.1-0.3 s each). `--shader-collect` has only 8 records; the recorded code is not in the 56 plain disc files (it is inside the game's archives, compressed), so a tool must read those archives to find positions. `acvd-recomp/gen_shader_manifest.py` is a placeholder. Not a crash risk. |
| 6 | Launcher end to end from a clean folder (import, firmware, generate, build, run) | NOT RUN: `notes/launcher-e2e-test.md` is the instruction for another PC |
| 7 | `test/unconfirmed` into `main` | WAITING for the user's OK after playing |
| 8 | Push / release upload | WAITING for the user's permission |

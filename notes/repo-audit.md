# Repository audit (2026-12-18)

Scope: the current tree and every blob reachable from every local and remote branch
(`git rev-list --all --objects`: 962 distinct blobs, 22 MB; 296 paths ever added). Script: a local
helper (regex scan of all text blobs, path and size scan). Nothing was rewritten or pushed.

## Not found (safe)
- Keys and secrets: no private keys (`-----BEGIN`), tokens (`ghp_`, `AKIA`), passwords, no
  32-hex-digit key next to "key", no `SDAT_KEY`/`EDAT_KEY` values (README shows only the
  placeholder `<32 hex digits>`), no klicensee/rap/rif/idps/disc key values. The words
  klicensee/NPDRM appear only as API parameter names (`sceNp.cpp`) and in HLE name lists.
- Game and firmware files: no `.elf .self .sprx .prx .pic .bdt .bhd .rap .edat .sdat .sfo .pkg .iso
  .pup`, no `flashMP3.pic`, no `local\`, `gen\`, `spu_cache`, `spu_collected`, `.spurec`,
  `.shrec`, `.dxbc`, shaders, textures, sounds, models or fonts, no ICON0/PIC1/SND0, in any commit.
- Large binaries: the only blobs over 0.5 MB are `data/spu_manifest.txt` (1.15 MB text) and zlib's
  `crc32.h`. No byte arrays (64+ hex constants in a row) in `src`/`third_party`; no hex dumps or
  disassembly listings in notes (a few lines in `notes/findings.md` mention instruction names in prose).
- `data/spu_manifest.txt`: 4 comment lines, 12 `source` lines (relative path + SHA-256) and 5041
  `record` lines (hash, local-store addresses, address ranges and file offsets). No code bytes.
  `data/ppu_patches.txt`: one rule, `word 0x0091f434 0x419e0030 0x60000000` (two instruction words).
  `data/ppu_hooks.txt`: addresses and names.
- RPCS3 (GPLv2): no RPCS3 identifiers (`lv2_obj`, `ppu_module`, `vm::ptr`, `named_thread`, ...) and no
  copyright or licence headers of other projects in `src`. RPCS3 is only named as a program the
  player runs (launcher "Prepare files", `known_inputs`); nothing of it is included. A search cannot
  prove that nothing was paraphrased, so this is "no evidence", not a guarantee. GrayRats (GPL-3.0):
  mentioned in notes as "ideas only"; no code from it.
- Licences: runtime from AC4-Port/ACFA-Port (MIT, notices in `LICENSE`, `THIRD_PARTY.md`,
  `licenses/`), OveredV (MIT, `licenses/OveredV-LICENSE.txt`), zlib, LLVM/mingw notices.

## Found
| What | Where | Risk | Recommendation |
|------|-------|------|----------------|
| 11 PNG: render targets and display buffers captured from the game | `acvd-recomp/diag-out/` in the first commits; was on `origin/main`; removed from the tree on 2026-12-18 (`9fbf690`) | game imagery, medium | tree: done. history: remove only if you accept a rewrite and force push (not done) |
| `docs/workshop.webp`: a screenshot of the game (Workshop) | tracked; the new README does not use it | game imagery, medium | `git rm` it from the tree; history as above |
| `data/ac4.ico`: the AC4 port's icon | history only (added by the upstream commit, later removed) | low (another game's icon, upstream's asset) | leave, or rewrite together with the images |
| Personal e-mail addresses as commit authors/committers | 6 commits on the pushed `origin/perf/spu-gpr-locals`, 23 on local `backup/main-before-author-rewrite`, 4 on `backup-before-acfa-cleanup`; none on `main`, `origin/main`, `test/unconfirmed` | privacy, medium for the remote branch | delete the remote branch `origin/perf/spu-gpr-locals` (needs your OK) and the local backup branches before publishing; no rewrite needed |
| Game facts in notes (function addresses, thread names, file paths, dialog ids) | `notes/`, `CHANGELOG.md`, `acvd-recomp/diag-out/*.txt` | low: facts, no code | fine; `notes/` is left out of the release zip |

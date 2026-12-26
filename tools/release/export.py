#!/usr/bin/env python3
"""Pack the port's sources for the release launcher.

  python tools/release/export.py [--out local/release/source.zip] [--ref HEAD] [--allow-dirty]

Takes the files Git tracks at --ref (no local/, no game data: nothing untracked is ever included),
leaves out developer-only material, adds SOURCE.txt (the commit and VERSION; the launcher's build
stamp reads it, so a newer release builds the game again) and writes a zip whose root is the
repository root (CMakeLists.txt at the top; the launcher unpacks it with Windows' tar).

Then build the launcher with the zip inside it:
  cmake -S . -B local/build/release -DAC4_SOURCE_ZIP=<the zip> ; cmake --build local/build/release --target acvd-launcher
"""
import argparse
import io
import subprocess
import sys
import tarfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# Developer-only: analysis dumps, screenshots, internal notes, the README's picture.
EXCLUDE_PREFIXES = ("acvd-recomp/diag-out/", "notes/", "docs/", ".claude/")
# Game-derived or secret things must never be tracked; refuse to pack them if they are.
FORBIDDEN_SUFFIXES = (".elf", ".self", ".sprx", ".bdt", ".bhd", ".rap", ".spurec", ".shrec", ".dxbc", ".key",
                      # pictures: the game's icon (ICON0.PNG, game.ico) is made on the player's PC only
                      ".ico", ".png")


def git(*args: str) -> bytes:
    return subprocess.run(["git", *args], cwd=ROOT, check=True, stdout=subprocess.PIPE).stdout


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=str(ROOT / "local" / "release" / "source.zip"))
    ap.add_argument("--ref", default="HEAD")
    ap.add_argument("--allow-dirty", action="store_true", help="pack the commit even if tracked files have uncommitted changes")
    a = ap.parse_args()

    dirty = git("status", "--porcelain", "--untracked-files=no").decode().strip()
    if dirty and not a.allow_dirty:
        print("Tracked files have uncommitted changes (the zip holds the commit, not them):\n" + dirty, file=sys.stderr)
        print("Commit them or pass --allow-dirty.", file=sys.stderr)
        return 1
    commit = git("rev-parse", a.ref).decode().strip()
    version = (ROOT / "VERSION").read_text().strip() if (ROOT / "VERSION").exists() else "unknown"

    tar = tarfile.open(fileobj=io.BytesIO(git("archive", "--format=tar", a.ref)))
    out = Path(a.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    n = 0
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        for m in tar.getmembers():
            if not m.isfile() or m.name.startswith(EXCLUDE_PREFIXES):
                continue
            if m.name.lower().endswith(FORBIDDEN_SUFFIXES):
                print("Refusing: tracked file that looks game-derived: " + m.name, file=sys.stderr)
                return 1
            zi = zipfile.ZipInfo(m.name, (1980, 1, 1, 0, 0, 0))  # fixed time: the same commit gives the same zip
            zi.compress_type = zipfile.ZIP_DEFLATED
            zi.external_attr = 0o644 << 16
            z.writestr(zi, tar.extractfile(m).read())
            n += 1
        z.writestr(zipfile.ZipInfo("SOURCE.txt", (1980, 1, 1, 0, 0, 0)), f"commit {commit}\nversion {version}\n")
    print(f"{out}: {n} files, commit {commit[:10]}, version {version}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

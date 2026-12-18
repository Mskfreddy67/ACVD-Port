#!/usr/bin/env python3
"""
acvd-recomp/gen_spu_manifest.py
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
Write data/spu_manifest.txt (positions only, no code) from the SPU code records the runtime saved
with --spu-collect (local/spu_cache/*.spurec).

    python -I acvd-recomp/gen_spu_manifest.py --spu-cache local/spu_cache \
        --prepared local/game/BLUS31194 --out data/spu_manifest.txt

A record (*.spurec, "SPUREC1\\0") is: n_entries u32, n_ranges u32, the entry points (u32 each),
the local-store ranges (start u32, end u32 each), then the code bytes of all ranges one after
another. The manifest keeps, per record, its entry points and for every range where the same
bytes lie in the prepared files (eboot.elf, lle/*.elf): "start:end:source:offset" (hex, source =
index of a "source <idx> <path> <sha256>" line). acvd-prep spu-records reads the code back from
the user's own files, so the repository holds no game code.

A record whose code is not found in any prepared file (code the game built at run time) is
skipped and counted. With --verify the manifest is run through acvd-prep and every rebuilt record
must equal the saved one byte for byte.
"""
import argparse
import hashlib
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

MAGIC = b"SPUREC1\0"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_spurec(data: bytes):
    """Return (entries, ranges [(start, end, code bytes)])."""
    if data[:8] != MAGIC:
        raise ValueError("bad magic")
    n_entries, n_ranges = struct.unpack_from("<II", data, 8)
    off = 16
    entries = list(struct.unpack_from("<%dI" % n_entries, data, off))
    off += 4 * n_entries
    se = struct.unpack_from("<%dI" % (2 * n_ranges), data, off)
    off += 8 * n_ranges
    ranges = []
    for i in range(n_ranges):
        s, e = se[2 * i], se[2 * i + 1]
        if e <= s or off + (e - s) > len(data):
            raise ValueError("bad range")
        ranges.append((s, e, data[off:off + (e - s)]))
        off += e - s
    if off != len(data):
        raise ValueError("trailing bytes")
    return entries, ranges


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--spu-cache", required=True, type=Path)
    ap.add_argument("--prepared", required=True, type=Path)
    ap.add_argument("--out", type=Path, default=Path("data/spu_manifest.txt"))
    ap.add_argument("--verify", type=Path, metavar="ACVD_PREP_EXE", help="rebuild with acvd-prep and compare")
    args = ap.parse_args()

    names = ["eboot.elf"] + ["lle/" + p.name for p in sorted((args.prepared / "lle").glob("*.elf"))]
    sources = []
    for rel in names:
        p = args.prepared / rel
        if p.is_file():
            sources.append((rel, sha256_file(p), p.read_bytes()))
    if not sources or sources[0][0] != "eboot.elf":
        sys.exit("error: no eboot.elf in %s" % args.prepared)

    cache = {}  # code bytes -> (source index, offset) or None

    def locate(code: bytes):
        if code in cache:
            return cache[code]
        hit = None
        for si, (_, _, blob) in enumerate(sources):
            o = blob.find(code)
            if o >= 0:
                hit = (si, o)
                break
        cache[code] = hit
        return hit

    files = sorted(args.spu_cache.glob("*.spurec"))
    if not files:
        sys.exit("error: no *.spurec in %s" % args.spu_cache)
    lines, skipped, bad = [], 0, 0
    for n, f in enumerate(files):
        try:
            entries, ranges = parse_spurec(f.read_bytes())
        except ValueError as ex:
            print("warning: %s: %s" % (f.name, ex), file=sys.stderr)
            bad += 1
            continue
        parts = []
        for s, e, code in ranges:
            hit = locate(code)
            if hit is None:
                parts = None
                break
            parts.append("%x:%x:%d:%x" % (s, e, hit[0], hit[1]))
        if parts is None:
            skipped += 1
            continue
        lines.append("record %s %s %s" % (f.stem, ",".join("%x" % x for x in entries), " ".join(parts)))
        if n % 500 == 0:
            print("%d/%d" % (n, len(files)), file=sys.stderr)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    with open(args.out, "w", newline="\n") as out:
        out.write("# ACVD native port: SPU code manifest v1 (acvd-recomp/gen_spu_manifest.py).\n")
        out.write("# Positions only, no code: each record lists SPU entry points and, per local-store range,\n")
        out.write("# 'start:end:source:offset' (hex): where the same bytes lie in the user's prepared files.\n")
        out.write("# acvd-prep spu-records rebuilds the code records from those files.\n")
        for i, (rel, sha, _) in enumerate(sources):
            out.write("source %d %s %s\n" % (i, rel, sha))
        for line in lines:
            out.write(line + "\n")
    print("wrote %d records (%d not found in the prepared files, %d unreadable) to %s" % (len(lines), skipped, bad, args.out))

    if args.verify:
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([str(args.verify), "spu-records", "--manifest", str(args.out), "--out", tmp, str(args.prepared)], check=True)
            same = diff = missing = 0
            for f in files:
                g = Path(tmp) / f.name
                if not g.exists():
                    missing += 1
                elif g.read_bytes() == f.read_bytes():
                    same += 1
                else:
                    diff += 1
            print("verify: %d equal, %d differ, %d not rebuilt (skipped records: %d)" % (same, diff, missing, skipped))
            if diff:
                sys.exit(1)


if __name__ == "__main__":
    main()

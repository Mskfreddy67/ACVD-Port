#!/usr/bin/env python3
"""Checks a tester package zip for anything that must not ship (developer tool).

    python3 -I tools/pkg_check.py <package.zip> [--hash-dir <dir>]...

Fails (exit 1) when a file in the zip
  - has the SHA-256 of a known game / system software file (the list in src/common/known_inputs.cpp
    plus the relocated modules' hashes in data/acvd_spu_manifest.txt), or of any file below a
    --hash-dir (for example the prepared game folder or a spu_cache, on the developer machine);
  - contains a PS3 format signature anywhere: SCE\\0 (SELF/SPRX), SCEUF (PUP), \\0PSF (PARAM.SFO),
    NPD\\0 (EDAT/SDAT), BND3, BHD5, DCX\\0, TPF\\0, SPUREC1, or an ELF header for the PowerPC
    (machine 0x15) or the SPU (0x17);
  - is binary (NUL bytes or mostly non-text) - this package is text only - or is larger than 2 MB;
  - is the SPU manifest and has a line outside its grammar (only addresses, ranges, offsets, hashes);
  - holds personal data of the machine it was made on (account name, host name, git identity),
    which are read at run time and never written into this script.
Prints one line per finding and a summary.
"""
import argparse
import getpass
import hashlib
import os
import re
import socket
import subprocess
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MAGICS = [b"SCE\x00", b"SCEUF", b"\x00PSF", b"NPD\x00", b"BND3", b"BHD5", b"DCX\x00", b"TPF\x00", b"SPUREC1"]
ELF = re.compile(rb"\x7fELF\x02\x02\x01.{9}..\x00(\x15|\x17)", re.S)
MAX_SIZE = 2 << 20


def known_hashes():
    h = {}
    src = open(os.path.join(ROOT, "src", "common", "known_inputs.cpp"), encoding="utf-8").read()
    for name, sha in re.findall(r'\{"([^"]+)",\s*"([0-9a-f]{64})"', src):
        h[sha] = name
    man = os.path.join(ROOT, "data", "acvd_spu_manifest.txt")
    if os.path.exists(man):
        for line in open(man):
            if line.startswith("source "):
                _, _, rel, sha = line.split()
                h[sha] = "prepared " + rel
    return h


def identity_words():
    words = set()
    for w in (getpass.getuser(), os.path.basename(os.path.expanduser("~")), socket.gethostname().split(".")[0]):
        if w and len(w) >= 4:
            words.add(w)
    for key in ("user.email", "user.name"):
        try:
            v = subprocess.check_output(["git", "config", "--get", key], text=True, stderr=subprocess.DEVNULL).strip()
            if v:
                words.add(v)
                if "@" in v:
                    words.add(v.split("@")[0])
        except Exception:
            pass
    return {w for w in words if len(w) >= 4 and w.lower() not in ("root", "user", "localhost")}


MANIFEST_LINE = re.compile(r"^(#.*|source \d+ [\w/.]+ [0-9a-f]{64}|record [0-9a-f]{16}p? [0-9a-f]{1,5}(,[0-9a-f]{1,5})*( [0-9a-f]{1,5}:[0-9a-f]{1,5}:\d{1,2}:[0-9a-f]{1,8})+)$")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("zip")
    ap.add_argument("--hash-dir", action="append", default=[])
    a = ap.parse_args()
    hashes = known_hashes()
    for d in a.hash_dir:
        for root, _, fs in os.walk(d):
            for f in fs:
                p = os.path.join(root, f)
                if os.path.isfile(p):
                    hashes[hashlib.sha256(open(p, "rb").read()).hexdigest()] = "file below --hash-dir: " + os.path.relpath(p, d)
    ident = identity_words()
    findings = []
    n = total = 0
    with zipfile.ZipFile(a.zip) as z:
        for info in z.infolist():
            if info.is_dir():
                continue
            n += 1
            b = z.read(info)
            total += len(b)
            name = info.filename
            sha = hashlib.sha256(b).hexdigest()
            if sha in hashes:
                findings.append("%s: SHA-256 of a known game/firmware file (%s)" % (name, hashes[sha]))
            for m in MAGICS:
                # Our sources name some of these formats ("BND3", "SPUREC1") in text; a real header is
                # followed by binary bytes, so an occurrence counts when non-text bytes follow it.
                k = b.find(m)
                while k >= 0:
                    after = b[k + len(m):k + len(m) + 12]
                    if b"\x00" in m or any(c < 9 or c > 126 for c in after):
                        findings.append("%s: PS3 signature %r at offset %d" % (name, m, k))
                        break
                    k = b.find(m, k + 1)
            mm = ELF.search(b)
            if mm:
                findings.append("%s: PS3 ELF header (machine 0x%02x) at offset %d" % (name, mm.group(1)[0], mm.start()))
            if len(b) > MAX_SIZE:
                findings.append("%s: %d bytes, larger than %d" % (name, len(b), MAX_SIZE))
            if b"\x00" in b:
                findings.append("%s: binary content (NUL bytes); the package is text only" % name)
            else:
                try:
                    text = b.decode("utf-8")
                except UnicodeDecodeError:
                    findings.append("%s: not UTF-8 text" % name)
                    text = b.decode("latin-1")
                ctrl = sum(1 for c in text if ord(c) < 32 and c not in "\r\n\t\f")
                if ctrl:
                    findings.append("%s: %d control characters (binary?)" % (name, ctrl))
                low = text.lower()
                for w in ident:
                    if w.lower() in low:
                        findings.append("%s: contains personal data of the build machine (%d-character identity string)" % (name, len(w)))
                if name.endswith("data/acvd_spu_manifest.txt"):
                    bad = [l for l in text.splitlines() if l and not MANIFEST_LINE.match(l)]
                    if bad:
                        findings.append("%s: %d lines outside the manifest grammar, first: %.80s" % (name, len(bad), bad[0]))
    for f in findings:
        print("FAIL " + f)
    print("pkg_check: %d files, %d bytes uncompressed, %d known hashes, %d identity strings checked: %s" %
          (n, total, len(hashes), len(ident), "FAILED (%d findings)" % len(findings) if findings else "OK"))
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())

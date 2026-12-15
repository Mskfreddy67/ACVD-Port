#!/usr/bin/env python3
"""Builds the tester package zip from this repository's committed state (developer tool).

    python3 -I tools/make_package.py --out-dir <dir> [--stage <dir>]

Layout of the zip (one top folder ACVD-Port-Tester-<version>/):
  README-TESTER.txt, ACVD-Setup.bat, Make-Report.bat, acvd-setup.sh, make-report.sh, LICENSE.txt,
  PACKAGE-FILES.txt (every file, its size and why it is safe to ship), port/ (git archive of HEAD
  minus EXCLUDE, plus SOURCE_ID). Text files get CRLF where Windows tools read them (.bat, .txt at
  the top). Timestamps are fixed, so the same commit gives the same zip.
Then runs tools/pkg_check.py on the zip; a failed check fails the build.
"""
import argparse
import io
import os
import subprocess
import sys
import tarfile
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXCLUDE_PREFIXES = (
    "acvd-recomp/diag-out/",  # render-target dumps and analysis output of a game run: game-derived
    "local/",
)
TOP = ["README-TESTER.txt", "ACVD-Setup.bat", "Make-Report.bat", "acvd-setup.sh", "make-report.sh"]


def why(path):
    p = path.split("/", 1)[1] if "/" in path else path
    if p == "README-TESTER.txt":
        return "our tester instructions (text) + the gdtoa notice the license asks binary distributions to carry"
    if p in ("ACVD-Setup.bat", "Make-Report.bat", "acvd-setup.sh", "make-report.sh"):
        return "our launcher script (text): starts port/tools/acvd-setup.* or acvd-prep report"
    if p == "LICENSE.txt":
        return "the port's MIT license (copy of port/LICENSE)"
    if p == "PACKAGE-FILES.txt":
        return "this list"
    p = p[len("port/"):] if p.startswith("port/") else p
    if p == "SOURCE_ID":
        return "git commit the package was made from (text)"
    if p == "data/acvd_spu_manifest.txt":
        return "SPU manifest: entry points, LS ranges, file offsets and SHA-256 of the player's files; no code bytes (pkg_check grammar check)"
    if p == "data/ppu_hooks.txt":
        return "7 guest addresses of setjmp/longjmp and 60 fps (vsync/frame_dt) hook call targets (numbers + names), no code"
    if p == "data/toolchain.txt":
        return "pinned toolchain URLs and SHA-256 values"
    if p.startswith("third_party/zlib/"):
        return "zlib 1.3.1 source, unmodified (zlib license)"
    if p.startswith("licenses/") or p in ("LICENSE", "THIRD_PARTY.md"):
        return "license text"
    if p.startswith("src/common/known_inputs"):
        return "our source: SHA-256 values and sizes of the accepted inputs (hashes only, no content)"
    if p.startswith("src/"):
        return "our source code (C++), MIT; generated game code is never in the tree"
    if p.startswith("tools/") or p.startswith("acvd-recomp/") or p.endswith((".bat", ".ps1", ".sh", ".py")):
        return "our script / developer tool (text)"
    if p.startswith("cmake/") or p == "CMakeLists.txt":
        return "build description (text)"
    if p in ("README.md", "CHANGELOG.md", "VERSION", ".gitignore"):
        return "project text file"
    return "UNCLASSIFIED - review"


def crlf(b):
    return b.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-dir", required=True)
    a = ap.parse_args()
    version = open(os.path.join(ROOT, "VERSION")).read().split()[0]
    commit = subprocess.check_output(["git", "-C", ROOT, "rev-parse", "--short=12", "HEAD"], text=True).strip()
    top = "ACVD-Port-Tester-%s" % version
    files = {}  # name -> bytes
    tar = subprocess.check_output(["git", "-C", ROOT, "archive", "--format=tar", "HEAD"])
    with tarfile.open(fileobj=io.BytesIO(tar)) as t:
        for m in t.getmembers():
            if not m.isfile() or m.name.startswith(EXCLUDE_PREFIXES) or m.name.startswith("tools/pkg/"):
                continue
            files["%s/port/%s" % (top, m.name)] = t.extractfile(m).read()
    files["%s/port/SOURCE_ID" % top] = (commit + "\n").encode()
    pkg = os.path.join(ROOT, "tools", "pkg")
    for n in TOP:
        b = open(os.path.join(pkg, n), "rb").read()
        if n == "README-TESTER.txt":
            lic = open(os.path.join(ROOT, "licenses", "COPYING.MinGW-w64-runtime.txt"), "rb").read().decode()
            k = lic.index("gdtoa: Converting between IEEE")
            k = lic.rindex("\n", 0, k - 2) + 1
            b += ("\n\n8. NOTICE: gdtoa (in the mingw-w64 runtime linked into the programs the setup builds)\n"
                  "-------------------------------------------------------------------------------------\n" + lic[k:]).encode()
        files["%s/%s" % (top, n)] = crlf(b) if n.endswith((".bat", ".txt")) else b
    files["%s/LICENSE.txt" % top] = crlf(open(os.path.join(ROOT, "LICENSE"), "rb").read())
    listing = ["Every file in this package, its size in bytes and why it is safe to ship (no game or",
               "PS3 system software bytes; checked by tools/pkg_check.py: known input hashes, PS3 magic",
               "headers, binary content). Made from commit %s." % commit, ""]
    for n in sorted(files):
        listing.append("%9d  %s  -- %s" % (len(files[n]), n.split("/", 1)[1], why(n)))
    files["%s/PACKAGE-FILES.txt" % top] = crlf(("\n".join(listing) + "\n").encode())
    unclassified = [l for l in listing if "UNCLASSIFIED" in l]
    os.makedirs(a.out_dir, exist_ok=True)
    out = os.path.join(a.out_dir, "%s.zip" % top)
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for n in sorted(files):
            zi = zipfile.ZipInfo(n, date_time=(2026, 1, 1, 0, 0, 0))
            zi.compress_type = zipfile.ZIP_DEFLATED
            zi.external_attr = (0o755 if n.endswith(".sh") else 0o644) << 16
            z.writestr(zi, files[n])
    with open(os.path.join(a.out_dir, "PACKAGE-FILES.txt"), "w") as f:
        f.write("\n".join(listing) + "\n")
    print("wrote %s (%d files, %d bytes)" % (out, len(files), os.path.getsize(out)))
    if unclassified:
        print("unclassified files:\n  " + "\n  ".join(unclassified))
        return 1
    return subprocess.call([sys.executable, "-I", os.path.join(ROOT, "tools", "pkg_check.py"), out])


if __name__ == "__main__":
    sys.exit(main())

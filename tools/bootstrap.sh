#!/usr/bin/env bash
# Linux counterpart of tools/bootstrap.ps1: downloads the Linux build of the pinned llvm-mingw
# release (same version as data/toolchain.txt), checks its SHA-256 and unpacks it into local/tools.
# cmake (>= 3.25) and ninja come from the system.
#   tools/bootstrap.sh
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
dl="$root/local/downloads"
tools="$root/local/tools"
mkdir -p "$dl" "$tools"

name=llvm-mingw-20260908-ucrt-ubuntu-22.04-x86_64
sha=2258c745e3155870c80793f3e8c80b28fbde11b9ff73c4c78783635b3440b092
url=https://github.com/mstorsjo/llvm-mingw/releases/download/20260908/$name.tar.xz

file="$dl/$name.tar.xz"
if [ ! -f "$file" ]; then
  echo "downloading $url"
  curl -fL --retry 3 -o "$file.part" "$url"
  mv "$file.part" "$file"
fi
echo "$sha  $file" | sha256sum -c --quiet || { echo "hash mismatch for $file" >&2; exit 1; }
if [ -d "$tools/$name" ]; then
  echo "ok $name"
else
  tar -xf "$file" -C "$tools"
  echo "unpacked $name"
fi

for t in cmake ninja; do
  command -v "$t" >/dev/null || { echo "missing $t (install it from your distro)" >&2; exit 1; }
done

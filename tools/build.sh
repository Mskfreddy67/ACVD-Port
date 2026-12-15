#!/usr/bin/env bash
# Linux counterpart of tools/build.ps1: configure (first time) and cross-build with llvm-mingw.
#   tools/build.sh [-c Release|RelWithDebInfo|Debug] [-t <target>] [--clean]
# Extra cmake cache settings go in CMAKE_ARGS, e.g. CMAKE_ARGS="-DACVD_GEN_DIR=/path/to/gen/ppu".
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
config=Release target="" clean=0
while [ $# -gt 0 ]; do
  case "$1" in
    -c) config="$2"; shift 2 ;;
    -t) target="$2"; shift 2 ;;
    --clean) clean=1; shift ;;
    *) echo "usage: $0 [-c Config] [-t target] [--clean]" >&2; exit 2 ;;
  esac
done
bdir="$root/local/build/${config,,}"
[ "$clean" = 1 ] && rm -rf "$bdir"
if [ ! -f "$bdir/build.ninja" ]; then
  # shellcheck disable=SC2086
  cmake -S "$root" -B "$bdir" -G Ninja "-DCMAKE_BUILD_TYPE=$config" \
    "-DCMAKE_TOOLCHAIN_FILE=$root/cmake/llvm-mingw-linux.cmake" ${CMAKE_ARGS:-}
fi
if [ -n "$target" ]; then cmake --build "$bdir" --target "$target"; else cmake --build "$bdir"; fi

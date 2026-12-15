#!/usr/bin/env bash
# acvd-setup.sh: builds the ACVD native port on Linux from the player's own disc and PS3 system
# software, then runs it under Wine. The Linux counterpart of ACVD-Setup.bat (tools/acvd-setup.ps1):
# same steps, same checks, same layout. Run it from the unzipped package folder:
#   ./acvd-setup.sh [--disc <folder or .iso>] [--rpcs3 flatpak|<rpcs3 binary or AppImage>]
#                   [--decrypted <folder>] [--pup <PS3UPDAT.PUP>] [--jobs N]
#   --disc       the game: a folder holding PS3_GAME (disc dump, or the folder RPCS3 lists) or a
#                decrypted .iso (extracted into local/disc, ~6 GB). Default: RPCS3's games.yml
#                entry for BLUS31194.
#   --rpcs3      your RPCS3 (default: the flatpak net.rpcs3.RPCS3, else `rpcs3` on PATH). It
#                decrypts copies of EBOOT.BIN and 11 system modules (`rpcs3 --decrypt`); the modules
#                and flashATRAC.pic/flashMP3.pic come from its dev_flash (system software 4.93).
#   --pup        PS3UPDAT.PUP 4.93: only needed when RPCS3 has no system software installed; RPCS3
#                then installs it (its own window asks; answer it), or it is only hash-checked
#   --decrypted  a folder with files you decrypted yourself instead (EBOOT.elf, the 11
#                <module>.prx, flashATRAC.pic, flashMP3.pic)
# Needs: wine (9 or newer), cmake 3.25+, ninja, curl, tar, xz, sha256sum; ~15 GB free here.
# Every step records what it was made from (local/state/<step>.txt) and is skipped when that
# matches, so an interrupted setup resumes. Output: setup.log. Nothing leaves this machine except
# the toolchain downloads (data/toolchain.txt, checked by SHA-256).
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"   # the package folder (port/tools/../..)
port="$here/port"
data="$here/local"
user="$here/user"
disc="" dec="" rpcs3="" pup="" jobs="${JOBS:-}"
while [ $# -gt 0 ]; do
  case "$1" in
    --disc) disc="$2"; shift 2 ;;
    --decrypted) dec="$2"; shift 2 ;;
    --rpcs3) rpcs3="$2"; shift 2 ;;
    --pup) pup="$2"; shift 2 ;;
    --jobs) jobs="$2"; shift 2 ;;
    -h|--help) sed -n '2,23p' "$0"; exit 0 ;;
    *) echo "unknown option $1 (see --help)" >&2; exit 2 ;;
  esac
done
[ -n "$dec" ] && dec="$(cd "$dec" && pwd)"
[ -z "$jobs" ] && jobs=$(nproc)
mkdir -p "$data/state" "$user"
exec > >(tee -a "$here/setup.log") 2>&1
echo "== ACVD setup $(cat "$port/VERSION") $(date -u '+%Y-%m-%d %H:%M UTC')"

for t in wine cmake ninja curl tar xz sha256sum; do
  command -v "$t" >/dev/null || { echo "missing program: $t (install it with your package manager)" >&2; exit 1; }
done
free_gb=$(df -Pk "$here" | awk 'NR==2 {print int($4/1048576)}')
[ "$free_gb" -ge 15 ] || echo "WARNING: only $free_gb GB free here; the setup and the game's install need about 15 GB"

export WINEPREFIX="$data/wineprefix" WINEDEBUG=-all
export TMPDIR="$data/tmp"
mkdir -p "$TMPDIR"
winpath() { winepath -w "$1" 2>/dev/null; }
LLE_MODULES="libsre libsail libpamf libdmux libdmuxpamf libadec libvpost libatrac3plus libatxdec libat3dec libspurs_jq"
step_t0=0
step() { step_t0=$(date +%s); echo; echo "== [$(date -u +%H:%M:%S)] $1"; }
done_step() { echo "   ($1: $(( $(date +%s) - step_t0 )) s)"; }
stamp_ok() { [ -f "$data/state/$1.txt" ] && [ "$(cat "$data/state/$1.txt")" = "$2" ]; }
stamp_set() { printf '%s' "$2" >"$data/state/$1.txt"; }
src_id="$(cat "$port/VERSION")-$(cat "$port/SOURCE_ID" 2>/dev/null || echo dev)"

# 1. toolchain (Linux build of the pinned llvm-mingw; cmake/ninja from the system)
step "1/8 toolchain"
bash "$port/tools/bootstrap.sh"
LLVM_MINGW="$(ls -d "$port/local/tools/llvm-mingw-"*-ucrt-ubuntu-*-x86_64 | head -1)"
export LLVM_MINGW
done_step toolchain

bdir="$data/build"
configure() {
  cmake -S "$port" -B "$bdir" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    "-DCMAKE_TOOLCHAIN_FILE=$port/cmake/llvm-mingw-linux.cmake" "-DLLVM_MINGW=$LLVM_MINGW" \
    "-DACVD_GEN_DIR=$data/gen/ppu" "-DACVD_SPU_GEN_DIR=$data/gen/spu" "-DACVD_SPU_LIB=" >/dev/null
}

# 2. the preparation tools and the CPU check
step "2/8 preparation tools (acvd-prep, acvd-recomp, acvd-spurecomp)"
mkdir -p "$data/gen/ppu" "$data/gen/spu"
configure
cmake --build "$bdir" -j "$jobs" --target acvd-prep acvd-recomp acvd-spurecomp
prep() { wine "$bdir/acvd-prep.exe" "$@"; }
prep cpu || { echo "this CPU cannot run the port (see above)"; exit 1; }
done_step tools

# 3. the game and the decrypted files: the player's RPCS3 decrypts copies (it is not changed)
step "3/8 game and decrypted files (your RPCS3)"
if [ -z "$rpcs3" ]; then
  if command -v flatpak >/dev/null && flatpak info net.rpcs3.RPCS3 >/dev/null 2>&1; then rpcs3=flatpak
  elif command -v rpcs3 >/dev/null; then rpcs3=rpcs3
  fi
fi
work="$data/rpcs3-work"
if [ "$rpcs3" = flatpak ]; then
  cfg="$HOME/.var/app/net.rpcs3.RPCS3/config/rpcs3"
  # the flatpak's sandbox: it may write only where --filesystem allows (the work folder)
  run_rpcs3() { flatpak run --filesystem="$work" --env=QT_QPA_PLATFORM=offscreen net.rpcs3.RPCS3 --decrypt "$1" >/dev/null 2>&1 || true; }
  install_fw() { flatpak run --filesystem="$(dirname "$1")":ro net.rpcs3.RPCS3 --installfw "$1" || true; }
elif [ -n "$rpcs3" ]; then
  cfg="${XDG_CONFIG_HOME:-$HOME/.config}/rpcs3"
  run_rpcs3() { QT_QPA_PLATFORM=offscreen "$rpcs3" --decrypt "$1" >/dev/null 2>&1 || true; }
  install_fw() { "$rpcs3" --installfw "$1" || true; }
else
  cfg=""
fi
[ -n "$rpcs3" ] && echo "   RPCS3: $rpcs3 (settings and dev_flash in $cfg)"
# The game: --disc (folder or decrypted .iso), else RPCS3's games.yml entry for BLUS31194.
if [ -z "$disc" ] && [ -n "$cfg" ] && [ -f "$cfg/games.yml" ]; then
  disc=$(sed -n 's/^BLUS31194: *//p' "$cfg/games.yml" | head -1 | sed 's:/*$::')
  [ -n "$disc" ] && echo "   game from RPCS3's game list: $disc"
fi
[ -n "$disc" ] || { echo "the game was not found: give --disc <folder with PS3_GAME or decrypted .iso>" >&2; exit 2; }
if [ -f "$disc" ] && [[ "${disc,,}" == *.iso ]]; then
  iso="$disc"
  disc="$data/disc"
  if [ -f "$disc/PS3_GAME/PARAM.SFO" ] && stamp_ok iso "$iso|$(stat -c %s "$iso")"; then echo "   ISO extracted already: $disc"; else
    echo "   extracting the ISO into $disc (~6 GB)"
    mkdir -p "$disc"
    if command -v 7z >/dev/null; then 7z x -y -bd -o"$disc" "$iso" >/dev/null || true   # 7z reports "Headers Error" on PS3 ISOs but extracts everything
    elif command -v bsdtar >/dev/null; then bsdtar -xf "$iso" -C "$disc"
    else echo "extracting an ISO needs 7z (p7zip) or bsdtar" >&2; exit 1; fi
    stamp_set iso "$iso|$(stat -c %s "$iso")"
  fi
fi
[ -d "$disc" ] && [ ! -d "$disc/PS3_GAME" ] && [ -d "$(ls -d "$disc"/*/PS3_GAME 2>/dev/null | head -1)" ] && disc="$(dirname "$(ls -d "$disc"/*/PS3_GAME | head -1)")"
disc="$(cd "$disc" && pwd)"
if ! prep check-disc --disc "$(winpath "$disc")"; then
  echo "this is not the supported game (BLUS31194, disc version 01.00, decrypted); nothing was built (README-TESTER.txt, 'What you need')" >&2
  exit 1
fi
if [ -z "$dec" ]; then
  dec="$data/decrypted"
  if prep check --disc "$(winpath "$disc")" --files "$(winpath "$dec")" >/dev/null 2>&1; then
    echo "   decrypted files present and checked: $dec"
  else
    [ -n "$rpcs3" ] || { echo "no RPCS3 found: give --rpcs3 <rpcs3 binary or AppImage> (or --decrypted <folder>)" >&2; exit 1; }
    flash="$cfg/dev_flash"
    ver=$(sed -n 's/^release:\([0-9.]*\):.*/\1/p' "$flash/vsh/etc/version.txt" 2>/dev/null || true)
    if [ -z "$ver" ] && [ -n "$pup" ]; then
      echo "   RPCS3 has no system software: it installs $pup now (answer its window)"
      install_fw "$pup"
      ver=$(sed -n 's/^release:\([0-9.]*\):.*/\1/p' "$flash/vsh/etc/version.txt" 2>/dev/null || true)
    fi
    if [ "$ver" != "04.9300" ]; then
      echo "RPCS3's system software is '${ver:-not installed}' ($flash); the port needs 4.93: RPCS3 > File > Install Firmware > PS3UPDAT.PUP (or pass --pup)" >&2
      exit 1
    fi
    mkdir -p "$work" "$dec"
    cp "$disc/PS3_GAME/USRDIR/EBOOT.BIN" "$work/"
    for m in $LLE_MODULES; do cp "$flash/sys/external/$m.sprx" "$work/"; done
    cp "$flash/sys/external/flashATRAC.pic" "$flash/sys/external/flashMP3.pic" "$dec/"
    echo "   RPCS3 decrypts copies of EBOOT.BIN and 11 system modules of 4.93 in $work"
    run_rpcs3 "$work/EBOOT.BIN"
    for m in $LLE_MODULES; do run_rpcs3 "$work/$m.sprx"; done
    [ -f "$work/EBOOT.elf" ] && mv "$work/EBOOT.elf" "$dec/"
    for m in $LLE_MODULES; do [ -f "$work/$m.prx" ] && mv "$work/$m.prx" "$dec/"; done
    rm -f "$work/"*.BIN "$work/"*.sprx
    rmdir "$work" 2>/dev/null || true
  fi
fi
if [ -n "$pup" ] && [ -f "$pup" ]; then prep check --disc "$(winpath "$disc")" --files "$(winpath "$dec")" --pup "$(winpath "$pup")" | head -1; fi
if ! prep check --disc "$(winpath "$disc")" --files "$(winpath "$dec")"; then
  echo "the decrypted files above are not right; nothing was built (see README-TESTER.txt, 'What you need')" >&2
  exit 1
fi
done_step inputs


# 4. import: eboot.elf, relocated modules, dev_flash files, disc_root.txt
step "4/8 import (verify by SHA-256, relocate the system modules)"
key="$src_id|$disc"
if stamp_ok import "$key" && [ -f "$data/game/BLUS31194/lle/libspurs_jq.elf" ]; then echo "   up to date"; else
  prep import --disc "$(winpath "$disc")" --files "$(winpath "$dec")" --data "$(winpath "$data")" | grep -c . | sed 's/^/   manifest lines: /'
  stamp_set import "$key"
fi
done_step import

# 5. PPU recompilation
step "5/8 recompile the game's PowerPC code (acvd-recomp emit)"
if stamp_ok emit "$src_id" && [ -f "$data/gen/ppu/ppu_functab.cpp" ]; then echo "   up to date"; else
  mods=()
  for m in $LLE_MODULES; do mods+=(--module "$(winpath "$data/game/BLUS31194/lle/$m.elf")"); done
  rm -f "$data/gen/ppu/"*.cpp "$data/gen/ppu/gen_info.txt"
  wine "$bdir/acvd-recomp.exe" emit "$(winpath "$data/game/BLUS31194/eboot.elf")" "$(winpath "$data/gen/ppu")" \
    --hooks "$(winpath "$port/data/ppu_hooks.txt")" "${mods[@]}" | tail -3
  stamp_set emit "$src_id"
fi
done_step emit

# 6. SPU: code records from the shipped manifest (positions only) + any the player collected, then C++
step "6/8 recompile the game's SPU code (manifest -> records -> acvd-spurecomp)"
if stamp_ok spu "$src_id|$(ls "$data/spu_cache" 2>/dev/null | wc -l)" && ls "$data/gen/spu/"*.cpp >/dev/null 2>&1; then echo "   up to date"; else
  prep spu-records --manifest "$(winpath "$port/data/acvd_spu_manifest.txt")" --out "$(winpath "$data/spu_cache")" \
    "$(winpath "$data/game/BLUS31194")" | tail -2
  rm -f "$data/gen/spu/"*.cpp
  wine "$bdir/acvd-spurecomp.exe" "$(winpath "$data/gen/spu")" "$(winpath "$data/spu_cache")" | tail -2
  stamp_set spu "$src_id|$(ls "$data/spu_cache" | wc -l)"
fi
done_step spu

# 7. build the game
step "7/8 build acvd.exe (-j $jobs; the longest step)"
configure
cmake --build "$bdir" -j "$jobs" --target acvd | grep -v '^\[' || true
[ -f "$bdir/acvd.exe" ] || { echo "the build failed (see above)" >&2; exit 1; }
cp "$bdir/acvd.exe" "$here/acvd.exe"
done_step build

# 8. settings and the play script
step "8/8 settings and play script"
prep settings --file "$(winpath "$user/settings.ini")"
cat >"$here/play.sh" <<'EOF'
#!/usr/bin/env bash
# Starts the port under Wine (its own prefix in local/wineprefix). Extra options go to the game.
# For DXVK (recommended): put DXVK's x64 d3d11.dll and dxgi.dll next to acvd.exe.
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$here"
export WINEPREFIX="$here/local/wineprefix" WINEDEBUG=-all
[ -f d3d11.dll ] && export WINEDLLOVERRIDES="d3d11,dxgi=n,b"
exec wine ./acvd.exe --data local --user user "$@"
EOF
chmod +x "$here/play.sh"
echo "   ready: ./play.sh   (feedback: ./make-report.sh)"
done_step settings
du -sh "$here" | sed 's/^/   disk used by this folder: /'

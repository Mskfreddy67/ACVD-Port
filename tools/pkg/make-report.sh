#!/usr/bin/env bash
# Makes a feedback zip (no saves, no personal data; README-TESTER.txt lists what is in it).
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
[ -f "$here/local/build/acvd-prep.exe" ] || { echo "run ./acvd-setup.sh first: the report tool is built by the setup" >&2; exit 1; }
export WINEPREFIX="$here/local/wineprefix" WINEDEBUG=-all
out="acvd-report-$(date -u +%Y%m%d-%H%M).zip"
cd "$here"
wine local/build/acvd-prep.exe report --install "$(winepath -w "$here")" --out "$(winepath -w "$here/$out")"
echo "Send $here/$out with a few words on what you did and what went wrong."

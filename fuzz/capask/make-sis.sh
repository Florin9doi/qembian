#!/usr/bin/env bash
# Build capask.exe and package it as an (unsigned) SIS.  Sign the result with
# signsis/makekeys for a physical phone; QEMU can run the pushed EXE directly.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
OUT="$ROOT/fuzz/out"
MAKESIS="${MAKESIS:-$HOME/work/gnupoc-package/tools/makesis-4/src/makesis}"
"$HERE/build.sh"
[ -x "$MAKESIS" ] || { echo "makesis not found: $MAKESIS" >&2; exit 1; }
cd "$HERE"
"$MAKESIS" capask.pkg "$OUT/capask.sis"
ls -la "$OUT/capask.sis"

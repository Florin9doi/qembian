#!/usr/bin/env bash
# Assemble the N8 boot-ROM USB stand-in (tools/cmt/n8usbrom.S) into build/n8-cmt/n8usbrom.bin (flat, linked at
# 0xfffd1000; the machine's map line "usbrom CHARDEV FILE" copies it into the boot ROM window).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
OUT="$ROOT/build/n8-cmt"; mkdir -p "$OUT"
"$GCC-gcc" -nostdlib -nostartfiles -Wl,-Ttext=0xfffd1000 -Wl,-e,_start -o "$OUT/n8usbrom.elf" "$ROOT/tools/cmt/n8usbrom.S"
"$GCC-objcopy" -O binary "$OUT/n8usbrom.elf" "$OUT/n8usbrom.bin"
t=$("$GCC-nm" "$OUT/n8usbrom.elf" | awk '$3 == "table" { print $1 }')
[ "$t" = fffd1208 ] || { echo "table at 0x$t, the ROM's entries are at 0xfffd1209.." >&2; exit 1; }

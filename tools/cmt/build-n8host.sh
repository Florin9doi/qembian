#!/usr/bin/env bash
# Assemble the N8 partner-OS host (tools/cmt/n8host.S) into build/n8-cmt/n8host.bin (flat, linked at 0x1fd00000)
# and print the offset of its vector table (the machine copies 0x40 bytes from there to 0xffff0000).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
OUT="$ROOT/build/n8-cmt"; mkdir -p "$OUT"
"$GCC-gcc" -march=armv6 -marm -nostdlib -nostartfiles -Wl,-Ttext=0x1fd00000 -Wl,-e,_start \
  -o "$OUT/n8host.elf" "$ROOT/tools/cmt/n8host.S"
"$GCC-objcopy" -O binary "$OUT/n8host.elf" "$OUT/n8host.bin"
v=$("$GCC-nm" "$OUT/n8host.elf" | awk '$3 == "vectors" { print $1 }')
[ "$v" = 1fd00400 ] || { echo "vectors at 0x$v, the machine expects 0x1fd00400 (HOST_VECTORS)" >&2; exit 1; }

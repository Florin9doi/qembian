#!/usr/bin/env bash
# Snapshot the N8's modem-side memory at the moment its loader RAP3NAND jumps into the system ("Start SOS",
# PC 0x10900000): ISASW at 0x10480000, DSP0 at 0x10200000, the TOC at 0x101ff000, hw_conf records at 0x1ffff000,
# PDRAM/MDI set up. tools/cmt/n8-isasw.map loads these files to start ISASW on its own (docs/research/n8-cmt-emulation.md).
#   tools/cmt/n8snap.sh [DIR [MAP]]    (needs tools/cmt/n8img.py output in DIR, default build/n8-cmt, and build/qemu-modern)
# DIR = another phone's images laid out by n8img.py --device ID --out DIR (same RAPUYAMA boot chain, the N8's maps)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DIR="${1:-build/n8-cmt}"; MAP="${2:-n8-cmt.map}"
OUT="$ROOT/$DIR/snap"; mkdir -p "$OUT"
G=$(mktemp)
cat > "$G" <<GDB
hbreak *0x10900000
continue
dump binary memory $OUT/sdram_10000000.bin 0x10000000 0x10900000
dump binary memory $OUT/sdram_11400000.bin 0x11400000 0x11410000
dump binary memory $OUT/sdram_1fff0000.bin 0x1fff0000 0x20000000
dump binary memory $OUT/sram_30000000.bin 0x30000000 0x30040000
GDB
python3 "$ROOT/tools/cmt/probe.py" --cpu arm1176 --boot map --entry 0x300003d0 --map "$ROOT/tools/cmt/$MAP" \
  --map-dir "build/n8-cmt=$DIR" --out "$ROOT/$DIR/probe-snap" --secs 90 --gdb 1259 --gdb-cmds "$G" --gdb-from-start > /dev/null
rm -f "$G"
python3 - "$OUT" <<'PY'
import os, sys
s = open(os.path.join(sys.argv[1], 'sdram_10000000.bin'), 'rb').read()
ok = s[0x480140 + 0x18:0x480140 + 0x1e] == b'CMCU0*'
print(f'snapshot in {sys.argv[1]}: ISASW record at 0x10480000 {"found" if ok else "MISSING"}')
sys.exit(0 if ok else 1)
PY

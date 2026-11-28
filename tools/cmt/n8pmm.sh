#!/usr/bin/env bash
# The modem's PMM drive with the stand-in stored time, for a RAPUYAMA phone's ISASW (N8, 701, 808): ISASW formats
# its empty PMM drive (the SBIF RAM drive at 0x1e000000, hw_conf record 0x1a) on a first run; this saves that drive
# and puts the time records in (tools/cmt/pmmram.py time), so later runs keep the modem time (ISI 19 0B time status
# 1, not 2: the 808 no longer asks for date and time at every start). The ISASW maps take it as the seed of their
# "keep" line: a phone's first modem start; from then on its own copy (<session>/drives/modem-pmm.bin, probe.py --state).
#   tools/cmt/n8pmm.sh [DIR [ISAMAP]]    (after tools/cmt/n8snap.sh DIR; default build/n8-cmt n8-isasw.map;
#                                         701: build/cmt-nokia-701-rm774 701-isasw.map, 808: ... 808-isasw.map)
# Docs: docs/research/n8-cmt-emulation.md 5g, docs/hacks.md H-cmt-n8-time.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DIR="${1:-build/n8-cmt}"; MAP="${2:-n8-isasw.map}"
OUT="$ROOT/$DIR/snap/pmm_1e000000.bin"
rm -f "$OUT"                    # formatted afresh by this firmware, never another run's drive
cd "$ROOT"
python3 tools/cmt/probe.py --cpu arm1176 --boot map --map "tools/cmt/$MAP" --map-dir "build/n8-cmt=$DIR" \
  --out "$DIR/probe-pmm" --secs 15 --dump "0x1e000000:0x200000:$OUT.new" > /dev/null
python3 tools/cmt/pmmram.py "$OUT.new" time
mv "$OUT.new" "$OUT"
python3 tools/cmt/pmmram.py "$OUT" list 8 | grep -E 'index +[12] ' | sed "s#^#$OUT: #"

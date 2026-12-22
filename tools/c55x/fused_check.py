#!/usr/bin/env python3
"""Oracle for the fused pairs: for every fused (88h-8Fh) line of a dis55 listing, the two instructions the core
rebuilds (c55x_oracle -u) must equal masm55's encoding of dis55's two half texts. Needs TI's CGT ($C55X_CGT).
Usage: fused_check.py LISTING.dis ORACLE_BINARY"""
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from fused_gen import amov_xar, assemble  # noqa: E402

listing, oracle = sys.argv[1], sys.argv[2]
rows = [l.split("\t") for l in subprocess.run([oracle, listing, "-u"], capture_output=True, text=True).stdout.splitlines()]
rows = [r for r in rows if len(r) == 3 and "||" in r[1]]
halves = sorted({h.strip() for r in rows for h in r[1].split("||")})
enc = {h: amov_xar(h) for h in halves}
rest = [h for h in halves if enc[h] is None]
for i, b in assemble(rest).items():
    enc[rest[i]] = b
bad = unk = 0
for hx, text, mine in rows:
    a, b = (h.strip() for h in text.split("||"))
    m1, m2 = mine.split(" ")
    if enc.get(a) is None or enc.get(b) is None:
        unk += 1
        print("not assembled: %s  %s" % (hx, text))
        continue
    if enc[a].hex() != m1 or enc[b].hex() != m2:
        bad += 1
        print("DIFFER %s  %s  mine %s %s  masm55 %s %s" % (hx, text, m1, m2, enc[a].hex(), enc[b].hex()))
print("fused oracle: %d lines, %d differ, %d halves masm55 could not assemble" % (len(rows), bad, unk))
sys.exit(1 if bad else 0)

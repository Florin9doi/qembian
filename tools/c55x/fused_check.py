#!/usr/bin/env python3
"""The fused parallel pairs (first bytes 88h-8Fh, src/c55x/c55x_fused.c) against TI's tools: dis55's text of a fused
word must be the texts of the two instructions the core rebuilds from it.

The words are random ones, so the check does not depend on which phones' programs were read, and those of the dis55
listings given.  Needs TI's C5500 code generation tools (not in the repo; $C55X_CGT, default
~/ti/c5500_4.4.1/c5500_4.4.1/bin).

dis55 itself is wrong in one thing: it leaves the second half's "uns" / "U" out when the first half's bits say so too.
masm55 makes 8D418FDF2535 from MOV uns(*AR2),AC2 || MOV uns(*AR3),AC3 and 8D418FA325 without the second uns, and dis55
shows both without it.  Such words are counted apart, not as errors.

Usage: fused_check.py C55X_ROWID [--words N] [LISTING.dis ...]      (make -C tests/c55x oracle)
"""
import argparse
import os
import random
import re
import subprocess
import sys
import tempfile
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

CGT = Path(os.environ.get("C55X_CGT", str(Path.home() / "ti/c5500_4.4.1/c5500_4.4.1/bin")))
WORD = re.compile(r"^[0-9a-f]{6}:\s+(8[89a-f][0-9a-f]{6,12})\s+(.*\|\|.*)$")
# their text depends on the address, or dis55 shows them otherwise when they stand alone
PLACED = re.compile(r"\b(BCC|B|CALL|CALLCC|RPT\w*|RET\w*|XCC\w*|INTR|TRAP|IDLE|SWITCH)\b")
NAMED = re.compile(r"@(?!#)")           # "@TRN1": dis55 names a direct address after a register at times


def dis55(blobs):
    """{index: (hex, text)}: each byte string at its own 16-byte slot, followed by NOPs"""
    with tempfile.TemporaryDirectory() as w:
        w = Path(w)
        src = ["\t.mmregs", "\t.cpl_on", "\t.arms_on", "\t.c54cm_off", "\t.sect \".text\""]
        src += ["\t.byte " + ",".join("0x%02x" % x for x in b + b"\x20" * (16 - len(b))) for b in blobs]
        (w / "v.asm").write_text("\n".join(src) + "\n")
        (w / "v.cmd").write_text("MEMORY { CODE (RX) : origin = 0x10000, length = 0x01000000 }\n"
                                 "SECTIONS { .text : {} > CODE }\n")
        subprocess.run([str(CGT / "asm55"), "v.asm", "v.obj"], cwd=w, capture_output=True)
        subprocess.run([str(CGT / "lnk55"), "-q", "v.obj", "v.cmd", "-o", "v.out"], cwd=w, capture_output=True)
        txt = subprocess.run([str(CGT / "dis55"), "-qq", "v.out"], cwd=w, capture_output=True, text=True,
                             errors="replace").stdout
    out = {}
    for line in txt.splitlines():
        m = re.match(r"^([0-9a-f]{6}):\s+([0-9a-f_]+)\s+(.*)$", line.strip())
        if m and (int(m[1], 16) - 0x10000) % 16 == 0:
            out[(int(m[1], 16) - 0x10000) // 16] = (m[2], m[3])
    return out


def in_parts(fn, items, size=2000):
    """fn (list -> {index: value}) over slices of items in parallel: TI's tools are slow on one big file"""
    parts = range(0, len(items), size)
    with ThreadPoolExecutor(os.cpu_count()) as ex:
        out = {}
        for at, r in zip(parts, ex.map(lambda i: fn(items[i:i + size]), parts)):
            out.update({at + i: v for i, v in r.items()})
        return out


def bare(text):
    return re.sub(r"\s+", "", text)


def no_uns(text):
    return text.replace("uns(", "").replace(")", "").replace("MPYMRU", "MPYMR").replace("MPYMU", "MPYM")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("rowid", help="the c55x_rowid program")
    ap.add_argument("listings", nargs="*")
    ap.add_argument("--words", type=int, default=60000)
    a = ap.parse_args()
    rnd = random.Random(77)
    words = [bytes([rnd.randrange(0x88, 0x90)]) + rnd.getrandbits(48).to_bytes(6, "big") for _ in range(a.words)]
    pairs = {}
    for h, t in in_parts(dis55, words).values():
        m = WORD.match("000000: %s %s" % (h, t))
        if m:
            pairs[m[1]] = m[2]
    real = set()
    for name in a.listings:
        for line in open(name, errors="replace"):
            m = WORD.match(line.strip())
            if m:
                pairs[m[1]] = m[2].strip()
                real.add(m[1])
    r = subprocess.run([a.rowid, "-u"], input="\n".join(pairs), capture_output=True, text=True, check=True).stdout
    halves = {w: hs for w, *hs in (line.split() for line in r.splitlines())}
    todo = sorted({h for hs in halves.values() for h in hs if h != "-"})
    shown = in_parts(dis55, [bytes.fromhex(h) for h in todo])
    text = {h: shown.get(i, ("", ""))[1] for i, h in enumerate(todo)}
    count, bad = Counter(), 0
    for w, (h1, h2) in halves.items():
        want = pairs[w]
        if h1 == "-":
            kind = "refused"
        elif PLACED.search(want) or NAMED.search(want):
            kind = "not compared"
        else:
            got = text[h1] + "||" + text[h2]
            kind = "same" if bare(got) == bare(want) else "same but uns" if no_uns(bare(got)) == no_uns(bare(want)) else "DIFFER"
        count[kind] += 1
        if kind == "DIFFER" or kind == "refused" and w in real:
            bad += 1
            if bad <= 20:
                print("%s %s  %s  mine %s %s" % (kind, w, want, h1, h2))
    print("fused pairs: %d words, %d of them from listings: %s" % (
        len(halves), len(real), ", ".join("%d %s" % (n, k) for k, n in count.most_common())))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Derive the C55x fused parallel-pair encodings (first bytes 88h-8Fh) with TI's assembler, and write
src/c55x/c55x_fused_tab.h.

These one-opcode encodings of common parallel pairs are in no TI opcode table (SPRU374G, SWPU067E Table 6-1),
but masm55 emits them for a pair and dis55 shows them as pairs. This script needs TI's C5500 code generation
tools (not in the repo; $C55X_CGT, default ~/ti/c5500_4.4.1/c5500_4.4.1/bin) and a dis55 listing of a program
that uses them (pair templates). It keeps no TI output: only the derived bit mapping is written.

  1. templates: the "A || B" texts of 88h-8Fh lines of the listing, plus operand mutations of them
  2. masm55 assembles each pair and each half alone (the halves give the ordinary encodings)
  3. per group (fused first byte + the halves' table rows), each bit of half1+half2 is mapped to the one fused
     bit that equals it in every sample, or to a constant; the fused bits constant in the group form its match

Usage: fused_gen.py LISTING.dis OUT.h [--seed N] [--mutations N]
"""
import os
import random
import re
import subprocess
import sys
import tempfile
from collections import defaultdict
from pathlib import Path

CGT = Path(os.environ.get("C55X_CGT", str(Path.home() / "ti/c5500_4.4.1/c5500_4.4.1/bin")))
LINE = re.compile(r"^([0-9a-f]{6}):\s+(8[89a-f][0-9a-f]{6,12})\s+(.*\|\|.*)$")


def templates(listing):
    out = []
    for line in open(listing, errors="replace"):
        m = LINE.match(line.strip())
        if m:
            out.append((m[2], m[3].strip()))
    return out


MODES = ["*AR{n}", "*AR{n}+", "*AR{n}-", "*(AR{n}+T0)", "*(AR{n}+T1)", "*(AR{n}-T0)", "*(AR{n}-T1)", "*AR{n}(T0)",
         "*AR{n}(T1)", "*(AR{n}+AR0)", "*(AR{n}-AR0)", "*AR{n}(AR0)", "*+AR{n}", "*-AR{n}", "*(AR{n}+AR0B)",
         "*(AR{n}-AR0B)", "*(AR{n}+T0B)", "*(AR{n}-T0B)"]
MODE_RE = re.compile(r"\*(?:\(AR\d[+-](?:T[01]B?|AR0B?)\)|AR\d\((?:T[01]|AR0)\)|[+-]AR\d|AR\d[+-]?)(?![(\w])")


def mutate(text, rnd):
    if rnd.random() < 0.5:
        text = MODE_RE.sub(lambda m: rnd.choice(MODES).format(n=rnd.randrange(8)), text)

    def ar(m):
        return m[1] + str(rnd.randrange(8))
    t = re.sub(r"\b(X?AR)[0-7](?!B)", ar, text)
    t = re.sub(r"\bT[0-3]\b", lambda m: "T%d" % rnd.randrange(4), t)
    t = re.sub(r"\bAC[0-3]\b", lambda m: "AC%d" % rnd.randrange(4), t)
    t = re.sub(r"#(-?)(\d+)\b", lambda m: "#%s%d" % (m[1], rnd.randrange(1, 16 if int(m[2]) < 16 else 128)), t)
    t = re.sub(r"@#([0-9a-f]+)h", lambda m: "@#%02xh" % rnd.randrange(0x80), t)
    return t


def solve_lut(fbits, vals, varying):
    """the smallest set (<= 4) of varying fused bits that determines vals in every sample: (bits, table, known)"""
    from itertools import combinations
    for n in range(1, 5):
        for bits in combinations(varying, n):
            tab, seen, good = 0, 0, True
            for f, v in zip(fbits, vals):
                k = 0
                for b in bits:
                    k = (k << 1) | f[b]
                if seen >> k & 1:
                    if (tab >> k & 1) != v:
                        good = False
                        break
                else:
                    seen |= 1 << k
                    tab |= v << k
            if good:
                return (bits, tab, seen)
    return None


def dis55_variants(blobs):
    """dis55 each byte string at its own 16-byte slot (NOP padded): {index: (hex, text)} for slots dis55 shows as
    one fused unit (first byte 88h-8Fh, '||' in the text)"""
    with tempfile.TemporaryDirectory() as w:
        w = Path(w)
        src = ["\t.mmregs", "\t.cpl_on", "\t.arms_on", "\t.c54cm_off", "\t.sect \".text\""]
        for b in blobs:
            pad = list(b) + [0x20] * (16 - len(b))
            src.append("\t.byte " + ",".join("0x%02x" % x for x in pad))
        (w / "v.asm").write_text("\n".join(src) + "\n")
        (w / "v.cmd").write_text("MEMORY { CODE (RX) : origin = 0x10000, length = 0x01000000 }\n"
                                 "SECTIONS { .text : {} > CODE }\n")
        subprocess.run([str(CGT / "asm55"), "v.asm", "v.obj"], cwd=w, capture_output=True)
        subprocess.run([str(CGT / "lnk55"), "-q", "v.obj", "v.cmd", "-o", "v.out"], cwd=w, capture_output=True)
        txt = subprocess.run([str(CGT / "dis55"), "-qq", "v.out"], cwd=w, capture_output=True, text=True,
                             errors="replace").stdout
    out = {}
    for line in txt.splitlines():
        m = re.match(r"^([0-9a-f]{6}):\s+(8[89a-f][0-9a-f]{6,12})\s+(.*\|\|.*)$", line.strip())
        if m and (int(m[1], 16) - 0x10000) % 16 == 0:
            out[(int(m[1], 16) - 0x10000) // 16] = (m[2], m[3].strip())
    return out


def amov_xar(text):
    """AMOV / AADD XARa,XARb (masm55 refuses the syntax): 0001010E 1aaa0001 1bbb000k, k = 1 AMOV, 0 AADD [Table 6-1
    AMOV XACsrc,XACdst; dis55]"""
    m = re.match(r"^(AMOV|AADD) XAR([0-7]),XAR([0-7])$", text)
    if m:
        return bytes([0x14, 0x81 | int(m[2]) << 4, 0x80 | (m[1] == "AMOV") | int(m[3]) << 4])
    return None


def assemble(lines):
    """masm55 each line alone; returns {index: bytes} for lines that assembled (errors dropped, retried)."""
    todo = dict(enumerate(lines))
    for _ in range(6):
        with tempfile.TemporaryDirectory() as w:
            w = Path(w)
            keys = list(todo)
            src = ['\t.sect ".text"'] + ["\t" + todo[k] for k in keys]
            (w / "a.asm").write_text("\n".join(src) + "\n")
            subprocess.run([str(CGT / "masm55"), "a.asm", "a.obj", "-l"], cwd=w, capture_output=True)
            lst = (w / "a.lst").read_text(errors="replace")
        bad, got, cur = set(), defaultdict(str), None
        for l in lst.splitlines():
            if "ERROR!" in l:
                m = re.search(r"at line (\d+)", l)
                if m:
                    bad.add(int(m[1]) - 2)
                continue
            m = re.match(r"^\s*(\d+)\s+([0-9a-f]{6})\s+([0-9A-F]{2,4})\b", l)
            if m:
                cur = int(m[1]) - 2
                got[cur] += m[3]
                continue
            m = re.match(r"^\s+([0-9a-f]{6})\s+([0-9A-F]{2,4})\s*$", l)
            if m and cur is not None:
                got[cur] += m[2]
                continue
            if re.match(r"^\s*\d+\s", l):
                cur = None
        if not bad:
            return {keys[i]: bytes.fromhex(h) for i, h in got.items() if 0 <= i < len(keys)}
        for i in bad:
            if 0 <= i < len(keys):
                todo.pop(keys[i], None)
    return {}


def main():
    listing, out = sys.argv[1], sys.argv[2]
    seed = int(sys.argv[sys.argv.index("--seed") + 1]) if "--seed" in sys.argv else 1
    nmut = int(sys.argv[sys.argv.index("--mutations") + 1]) if "--mutations" in sys.argv else 12
    rnd = random.Random(seed)
    tps = templates(listing)
    pairs = sorted({t for _, t in tps} | {mutate(t, rnd) for _, t in tps for _ in range(nmut)})
    halves = None
    enc_p = assemble(pairs)
    # pairs masm55 refuses (illegal pair, AMOV XAR syntax): variants of the listing's bytes through dis55
    # or encodes in another way than the program has it (AMR-WB's MACMR with a MOV: 86h, a dual-operand opcode)
    enc_t = {pairs[i]: b.hex() for i, b in enc_p.items()}
    refused = [(h, t) for h, t in tps if enc_t.get(t) != h]
    blobs = []
    orig_hex = set()
    for h, t in refused:
        b = bytes.fromhex(h)
        blobs.append(b)
        orig_hex.add(h)
        for k in range(8, len(b) * 8):
            blobs.append(bytes(x ^ ((0x80 >> (k % 8)) if j == k // 8 else 0) for j, x in enumerate(b)))
        for _ in range(nmut * 4):
            v = bytearray(b)
            for _ in range(3):
                k = rnd.randrange(8, len(b) * 8)
                v[k // 8] ^= 0x80 >> (k % 8)
            blobs.append(bytes(v))
    dv = dis55_variants(blobs)
    # branches and repeats in a variant have PC-relative or address-dependent fields: none is in the image, skip them
    flow = re.compile(r"\b(BCC|B|CALL|CALLCC|RPT\w*|RET\w*|XCC\w*|INTR|TRAP|IDLE)\b")
    extra = sorted({(hx, tx) for hx, tx in dv.values() if not flow.search(tx)})
    print("%d refused templates, %d dis55 variants" % (len(refused), len(extra)), file=sys.stderr)
    base = len(pairs)
    is_variant = set(range(base, base + len(extra)))
    variant_orig = {base + j for j, (hx, _) in enumerate(extra) if hx in orig_hex}
    pairs = pairs + [tx for _, tx in extra]
    for j, (hx, tx) in enumerate(extra):
        enc_p[base + j] = bytes.fromhex(hx)
    halves = sorted({h.strip() for p in pairs for h in p.split("||")})
    enc_h = {h: amov_xar(h) for h in halves}
    rest = [h for h in halves if enc_h[h] is None]
    for i, b in assemble(rest).items():
        enc_h[rest[i]] = b
    rowid = os.environ.get("C55X_ROWID", "c55x_rowid")
    hexes = sorted({b.hex() for b in enc_h.values() if b})
    r = subprocess.run([rowid], input="\n".join(hexes) + "\n", capture_output=True, text=True).stdout.split("\n")
    row = {h: tuple(map(int, r[i].split())) for i, h in enumerate(hexes) if r[i].strip()}
    samples = defaultdict(list)                # (fused byte0, len, h1 len, h2 len, h1 row, h2 row) -> samples
    pending = []
    for i, fb in enc_p.items():
        if not (0x88 <= fb[0] <= 0x8F):
            continue
        a, b = (h.strip() for h in pairs[i].split("||"))
        ha, hb = enc_h.get(a), enc_h.get(b)
        if not ha or not hb:
            continue
        ra, rb = row.get(ha.hex(), (-1, 0))[0], row.get(hb.hex(), (-1, 0))[0]
        key = (fb[0], len(fb), len(ha), len(hb), ra, rb)
        if i in is_variant and i not in variant_orig:
            pending.append((key, (fb, ha, hb, pairs[i])))
            continue
        samples[key].append((fb, ha, hb, pairs[i]))
    # a dis55 variant counts only in the group of a listing instruction: other bit patterns that dis55 shows as
    # some pair are not used by the image and made forms whose masks overlapped real ones
    for key, smp in pending:
        if key in samples:
            samples[key].append(smp)
    forms = []
    luts = []
    for key, ss in sorted(samples.items()):
        flen, l1, l2 = key[1], key[2], key[3]
        nb = flen * 8
        fbits = [[(s[0][k // 8] >> (7 - k % 8)) & 1 for k in range(nb)] for s in ss]
        mask = [all(f[k] == fbits[0][k] for f in fbits) for k in range(nb)]
        src = []
        ok = True
        for h, hl in ((1, l1), (2, l2)):
            for k in range(hl * 8):
                vals = [(s[h][k // 8] >> (7 - k % 8)) & 1 for s in ss]
                if all(v == vals[0] for v in vals) and len(ss) > 1:
                    # constant, unless a varying fused bit always matches it (then it may vary too)
                    cand = [j for j in range(nb) if not mask[j] and all(f[j] == v for f, v in zip(fbits, vals))]
                    src.append(cand[0] if cand else (-2 if vals[0] else -1))
                    continue
                cand = [j for j in range(nb) if all(f[j] == v for f, v in zip(fbits, vals))]
                if cand:
                    src.append(cand[0])
                    continue
                lut = solve_lut(fbits, vals, [j for j in range(nb) if not mask[j]])
                if lut is None:
                    ok = False
                    src.append(-1)
                else:
                    luts.append(lut)
                    src.append(-3 - (len(luts) - 1))
        forms.append((key, len(ss), mask, fbits[0], src, ok, ss[0][3]))
    conflicts = 0
    for key, ss in samples.items():
        for smp in ss:
            fb = smp[0]
            best, bb = None, -1
            for (k2, n2, mask2, f02, *_r) in forms:
                if k2[1] != len(fb) or k2[0] != fb[0]:
                    continue
                nb2 = len(fb) * 8
                if all(not mask2[j] or ((fb[j // 8] >> (7 - j % 8)) & 1) == f02[j] for j in range(nb2)):
                    c = sum(mask2)
                    if c > bb:
                        best, bb = k2, c
            if best != key:
                conflicts += 1
                if conflicts <= 5:
                    print("conflict: %s taken by %s (%s)" % (fb.hex(), best, smp[3]), file=sys.stderr)
    print("%d samples matched by another form" % conflicts, file=sys.stderr)
    with open(out, "w") as f:
        f.write("/* generated by tools/c55x/fused_gen.py: fused parallel pairs 88h-8Fh [verified: masm55/dis55 4.4.1,\n"
                " * derived bit mapping only]. One row: fused length, match mask/value, half lengths, and for every bit of\n"
                " * half1 then half2 (MSB first) the fused bit it comes from, or -1 / -2 for a constant 0 / 1. */\n")
        f.write("#ifdef C55X_FUSED_LUTS\n/* lookups: {count, bits (fused bit numbers, first = most significant), table, known} */\n")
        for bits, tab, seen in luts:
            f.write("{ %d, {%s}, 0x%04x, 0x%04x },\n" % (len(bits), ",".join(map(str, list(bits) + [0] * (4 - len(bits)))),
                                                    tab, seen))
        f.write("#else\n")
        for (key, n, mask, f0, src, ok, ex) in forms:
            flen, l1, l2 = key[1], key[2], key[3]
            mk = [0] * flen
            vl = [0] * flen
            for k in range(flen * 8):
                if mask[k]:
                    mk[k // 8] |= 0x80 >> (k % 8)
                    vl[k // 8] |= f0[k] << (7 - k % 8)
            f.write("/* %d samples%s, e.g. %s */\n" % (n, "" if ok else ", UNSOLVED BITS", ex.replace("*/", "* /")))
            f.write("{ %d, {%s}, {%s}, %d, %d, {%s} },\n" % (
                flen, ",".join("0x%02x" % x for x in mk), ",".join("0x%02x" % x for x in vl), l1, l2,
                ",".join(str(x) for x in src)))
        f.write("#endif\n")
        f.write("#define C55X_FUSED_MAXHALVES %d\n" % max(k[2] + k[3] for k, *_ in forms))
    print("%d luts, " % len(luts), file=sys.stderr, end="")
    print("%d templates, %d pairs assembled, %d forms, %d unsolved" %
          (len(tps), len(enc_p), len(forms), sum(1 for f in forms if not f[5])), file=sys.stderr)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Runs the before/after examples of TI's SPRU374G (C55x mnemonic instruction set) on our core.

  spru374_check.py SPRU374G.txt C55X_VEC [-v]     (text from: pdftotext -layout spru374g.pdf)

Each "Before / After" table is read with the instruction above it, assembled with TI's masm55 ($C55X_CGT), and run by
tools/c55x/c55x_vec.c. Neither the manual nor the vectors go into the repo. A difference is a lead, not a verdict: some
of the manual's examples contradict its own text (KNOWN below, each with the reason).
"""
import concurrent.futures, os, re, subprocess, sys, tempfile

CGT = os.environ.get("C55X_CGT", os.path.expanduser("~/ti/c5500_4.4.1/c5500_4.4.1/bin"))
KNOWN = {    # line of the "Before After" heading in pdftotext's output: why the example is wrong
    5532: "CARRY from an A-unit ADD; SPRU371 2.10.1.2: only the D-unit changes it",
    5799: "CARRY set without a carry out of bit 31",
    11545: "FIRSADD: SXMD = 0 but the result is that of sign-extended operands",
    11651: "FIRSSUB: SXMD = 0 but the result is that of sign-extended operands",
    14545: "MAX with M40 = 0 compares 32 bits signed: 85000000h is negative",
    14954: "CARRY from a MIN into a T register; SPRU374's text: only for an accumulator",
    15839: "dbl(*AR3+) moves the pointer by 2",
    16845: "MOV #248 shown as F800h",
    19152: "MPY AC1, AC0 writes AC0 by its own syntax line, the table shows AC1",
}

REG = r"(AC[0-3]|T[0-3]|X?AR[0-7]|SP|SSP|DP|CDP|BK03|BK47|BKC|BRC[01]|BRS1|CSR|RPTC|TRN[01]|CARRY|TC[12]|ACOV[0-3]|M40|SXMD|SATD|FRCT|C54CM|RDM|SMUL|SATA|[0-9A-F]{2,6}h?)"
CELL = re.compile(r"^\s*(\*?" + REG.replace("(", "(?:", 1) + r")\s+((?:[0-9A-F]{2} )?(?:[0-9A-F]{4} )?[0-9A-F]{1,4})(?=\s|$)")


def cells(line):
    """the (name, value) pairs of one table row: left = before, right = after"""
    out = []
    while True:
        m = CELL.match(line)
        if not m:
            return out
        out.append((m.group(1).rstrip("h"), m.group(2).replace(" ", "")))
        line = line[m.end():]


def examples(path):
    lines = open(path, encoding="utf-8").read().replace("\f", "").replace("–", "-").split("\n")
    end = next(i for i, l in enumerate(lines) if "Instruction Opcodes in Sequential Order" in l and i > 20000)
    for i, l in enumerate(lines[:end]):
        if not re.match(r"\s*Before\s+After\s*$", l):
            continue
        j = i - 1
        while j > i - 45 and not re.match(r"\s*Syntax\s+Description", lines[j]):
            j -= 1
        col = lines[j].index("Description") if "Description" in lines[j] else 30
        text = []
        for s in lines[j + 1:i]:
            left = s[:col].rstrip() if len(s) > col and s[col - 1:col] in (" ", "") else re.split(r"\s{2,}", s.strip())[0]
            if left.strip():
                text.append(left.strip())
        before, after, k, miss = {}, {}, i + 1, 0
        while miss < 3:
            c = cells(lines[k])
            if len(c) == 2 and c[0][0][:2] == c[1][0][:2]:      # a pointer named differently after: a misprint
                before[c[0][0]], after[c[0][0]] = c[0][1], c[1][1]
                miss = 0
            else:
                miss += 1
                if lines[k].strip().startswith(("Example", "SPRU374G")):
                    break
            k += 1
        # "*AR0 3400" is the word AR0 points to; give the pointer an address when the table has none
        for n, name in enumerate([x for x in before if x.startswith("*")]):
            ptr = before.setdefault(name[1:], f"{0x1000 + 0x100 * n:x}")
            before[ptr], after[ptr] = before.pop(name), after.pop(name)
        yield i + 1, text, before, after


def assemble(text):
    src = "\t.mmregs\n\t.text\n\t.noremark\n\t.dp 0\n" + "\t" + re.sub(r"\s*:: *", " :: ", " ".join(text)) + "\n"
    with tempfile.TemporaryDirectory() as d:
        open(d + "/a.asm", "w").write(src)
        subprocess.run([CGT + "/masm55", "a.asm", "a.obj"], cwd=d, capture_output=True)
        if not os.path.exists(d + "/a.obj"):
            return None
        dis = subprocess.run([CGT + "/dis55", "a.obj"], cwd=d, capture_output=True, text=True).stdout
    return "".join(m.group(1).replace("_", "") for m in re.finditer(r"^[0-9a-f]{6}: ([0-9a-f_]+)\s", dis, re.M))


def main():
    ex = [e for e in examples(sys.argv[1]) if e[3]]
    with concurrent.futures.ThreadPoolExecutor(8) as p:
        codes = list(p.map(lambda e: assemble(e[1]), ex))
    vec, skipped = [], []
    for (ln, text, b, a), code in zip(ex, codes):
        name = f"{ln}: {' '.join(text)}".replace("|", "/")
        if not code:
            skipped.append(name)
            continue
        vec.append("|".join([name, code, " ".join(f"{k}={v}" for k, v in b.items()),
                             " ".join(f"{k}={v}" for k, v in a.items())]) + "|")
    r = subprocess.run([sys.argv[2]], input="\n".join(vec) + "\n", capture_output=True, text=True)
    new = [l for l in r.stdout.splitlines() if l.startswith("DIFF") and int(l.split()[1][:-1]) not in KNOWN]
    print("\n".join(new))
    print(r.stdout.splitlines()[-1] + f", {len(KNOWN)} known; {len(skipped)} not assembled")
    if "-v" in sys.argv:
        print("\n".join(vec))
        print("\n".join("skipped " + s for s in skipped))
    return bool(new)


sys.exit(main())

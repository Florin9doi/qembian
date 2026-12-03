#!/usr/bin/env python3
"""hwperf_report: the SGX's work per render target from tools/hosted/n9/hwperf.c's event log (HWP lines).
A render is one scene's 3D work on a target: the 3D runs that follow each other on the same render target data
(RTDATA) with no TA run on that target between them (the microkernel reports a scene's 3D in several back-to-back
runs, ~4 for a full-screen target on the N9's SGX530 [inferred: per-region runs of one scene; user space ends one
scene per kick with bLastInScene, kickcount.c]). Times: the entry's clock field counts SGX clocks / 16 at the SGX's
real clock [verified 2026-12-03: 8133 per ms at 130.1 MHz]; the rate is taken from hwperf.c's HWT lines (the host
clock next to the newest entry at each read), so it is right whatever the clock (Linux's rate and the driver's
"SGX clock" field were both wrong once: patch 0006). Without HWT lines: --mhz MHZ, else 130.13.

    python3 tools/hosted/n9/hwperf_report.py [--mhz MHZ] HWP_FILE [PRESENTS]
PRESENTS: divide by this (a replay's present count); without it, totals.
"""
import collections, sys

MS = 130.13e6 / 16 / 1000


def units_per_ms(lines):
    """the SGX counter's rate from HWT lines (host us, counter): the slope between the first and last read"""
    t = [(int(l[1]), int(l[2])) for l in lines if l[0] == 'HWT' and len(l) >= 3]
    if len(t) >= 2 and t[-1][0] > t[0][0] and t[-1][1] > t[0][1]:
        return (t[-1][1] - t[0][1]) / ((t[-1][0] - t[0][0]) / 1000.0)
    return None


def main():
    global MS
    args = sys.argv[1:]
    mhz = None
    if args[:1] == ['--mhz']:
        mhz, args = float(args[1]), args[2:]
    if not args:
        print(__doc__)
        return 2
    per = float(args[1]) if len(args) > 1 else 1.0
    lines = [l.split() for l in open(args[0], errors='replace')]
    rate = units_per_ms(lines)
    MS = rate or (mhz * 1e6 / 16 / 1000 if mhz else MS)
    print('hwperf_report: SGX clock %.1f MHz (%s)' % (MS * 16 / 1000, 'measured' if rate else 'given'))
    ev = [l for l in lines if l and l[0] == 'HWP']
    start = {}
    runs = []                           # (op, rt, t0, t1)
    for e in ev:
        t, se, op, rt = int(e[1]), e[2], e[3], e[6]
        if op not in ('TA', '3D', 'TRANSFER', 'SPM'):
            continue
        if se == 'start':
            start[op] = (t, rt)
        elif op in start:
            runs.append((op, rt, start[op][0], t))
            del start[op]
    runs.sort(key=lambda r: r[2])
    renders = collections.defaultdict(list)     # rt -> [chunks, ms] per render
    open_r = {}
    for op, rt, a, b in runs:
        if op == 'TA':
            open_r.pop(rt, None)
        elif op in ('3D', 'SPM'):
            if rt in open_r:
                open_r[rt][0] += 1
                open_r[rt][1] += (b - a) / MS
            else:
                r = [1, (b - a) / MS]
                open_r[rt] = r
                renders[rt].append(r)
    tot3d = sum(r[1] for v in renders.values() for r in v)
    ta = sum((b - a) / MS for op, rt, a, b in runs if op == 'TA')
    tr = sum((b - a) / MS for op, rt, a, b in runs if op == 'TRANSFER')
    span = (runs[-1][3] - runs[0][2]) / MS if runs else 0
    print('hwperf_report: %d runs over %.0f ms; per %s: 3D %.1f ms in %.1f renders, TA %.1f ms, transfer %.1f ms; '
          'GPU busy %.0f%%' % (len(runs), span, 'present' if per != 1 else 'total', tot3d / per,
                               sum(len(v) for v in renders.values()) / per, ta / per, tr / per,
                               100 * (tot3d + ta + tr) / span if span else 0))
    print('%-10s %9s %9s %9s %9s' % ('rtdata', 'renders', 'chunks', 'ms/rend', 'ms'))
    for rt, v in sorted(renders.items(), key=lambda x: -sum(r[1] for r in x[1]))[:12]:
        n = len(v)
        print('%-10s %9.2f %9.2f %9.2f %9.2f' % (rt, n / per, sum(r[0] for r in v) / n, sum(r[1] for r in v) / n,
                                               sum(r[1] for r in v) / per))
    return 0


if __name__ == '__main__':
    sys.exit(main())

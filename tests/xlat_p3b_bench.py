#!/usr/bin/env python3
"""hosted-arm64 P3b: before/after numbers of the translator's switches on the PC (qemu-aarch64 user mode; relative
numbers only). Each program runs in the runtime's test harness (src/hosted/xlat/rt/tests/xr_harness.c) at two
iteration counts; the differences give, per guest instruction executed: dispatcher passes and host (arm64) instructions
(QEMU's insn plugin counts every host instruction of the harness process, so set-up and translation cancel out).
  python3 tests/xlat_p3b_bench.py            (XR_BENCH_REPORT=1 prints the table)
"""
import os
import subprocess
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xlat_rt_test as T  # noqa: E402

PLUGIN = os.path.join(T.ROOT, 'build', 'hosted', 'qemu', 'build-user64', 'tests', 'tcg', 'plugins', 'libinsn.so')

# (name, source, guest instructions per iteration, harness keys)
THUMB808 = r'''
_start:
    ldr r5, =tstart
    bx r5
    .ltorg
.thumb
.thumb_func
tstart:
    movs r0, #0
    ldr r4, =ITER
1:  bl ta
    bl tb
    subs r4, #1
    bne 1b
    svc #1
    svc #0
.thumb_func
ta: push {r4, lr}
    movs r1, #5
    bl leaf
    adds r0, r1
    pop {r4, pc}
.thumb_func
tb: push {lr}
    ldr r2, =0x30000100
    ldr r3, [r2]
    adds r3, #1
    str r3, [r2]
    bl leaf
    cmp r3, #0
    beq 2f
    adds r0, #1
2:  pop {pc}
.thumb_func
leaf:
    lsls r1, r1, #1
    adds r0, r0, r1
    bx lr
    .ltorg
'''

# speed round 2: a leaf called from eight sites in turn (a getter or descriptor method of Symbian code: its return's
# inline cache misses almost always; the shadow return stack's case)
THUMBPOLY = r'''
_start:
    ldr r5, =tstart
    bx r5
    .ltorg
.thumb
.thumb_func
tstart:
    movs r0, #0
    ldr r4, =ITER
1:  bl get
    bl get
    bl get
    bl get
    bl get
    bl get
    bl get
    bl get
    subs r4, #1
    bne 1b
    svc #1
    svc #0
.thumb_func
get:
    adds r0, #3
    bx lr
    .ltorg
'''

# speed round 3: exec calls in a loop and in a callee (the svc fast path's case: one svc per 4 guest instructions)
THUMBSVC = r'''
_start:
    ldr r5, =tstart
    bx r5
    .ltorg
.thumb
.thumb_func
tstart:
    movs r0, #0
    ldr r4, =ITER
1:  bl ta
    svc #2
    subs r4, #1
    bne 1b
    svc #1
    svc #0
.thumb_func
ta: push {r4, lr}
    adds r0, #1
    svc #2
    pop {r4, pc}
    .ltorg
'''

# speed round 3: the 808 shape with one exec call per iteration in a callee (the Pixel's ratio: ~21% of the dispatcher
# passes were svc exits, 2026-12-02)
THUMB808SVC = THUMB808.replace('''    bl leaf
    cmp r3, #0''', '''    bl leaf
    svc #2
    cmp r3, #0''')

# speed round 3: data-dependent conditional instructions (ARM: the csel case; the branch pattern changes every iteration)
ARMCOND = r'''
_start:
    mov r0, #0
    mov r1, #0
    ldr r4, =ITER
    ldr r5, =0x9e3779b1
1:  mul r6, r4, r5
    tst r6, #0x100
    addne r0, r0, #3
    moveq r1, r4
    cmp r0, r1
    movgt r2, r0
    eorle r2, r2, r1
    subs r4, r4, #1
    bne 1b
    svc #1
    svc #0
    .ltorg
'''

PROGRAMS = [
    ('arm-calls', T.LOOP, 8),
    ('arm-helper-interwork', T.PARK, 11),
    ('thumb-808-shape', THUMB808, 25),
    ('thumb-poly-return', THUMBPOLY, 26),
    ('thumb-svc-loop', THUMBSVC, 8),
    ('thumb-808-svc', THUMB808SVC, 26),
    ('arm-cond', ARMCOND, 9),
]
SVC_PROGRAMS = ('thumb-svc-loop', 'thumb-808-svc')
# (runtime XR_OPT_*, label, extra harness keys); speed round 2: 'gbase' = guest-base addressing (the guest view)
CONFIGS = [(0, 'plain (P3a)', ''), (1, 'EPOCH', ''), (3, 'EPOCH+LOCKFREE', ''), (5, 'EPOCH+CHAIN', ''),
           (9, 'EPOCH+IC', ''), (0xd, 'EPOCH+CHAIN+IC', ''), (0xf, 'P3b', ''), (0x10, 'COMPACT', ''), (0x20, 'FLAGS', ''),
           (0x40, 'LITERAL', ''), (0x80, 'CHECKS', ''), (0xff, 'all (no view)', ''), (0, 'GBASE', 'gbase=1'),
           (0x2ff, 'round 2: 1+2', 'gbase=1'), (0x6ff, 'round 2: 1-3', 'gbase=1'), (0xeff, 'all', 'gbase=1'),
           (0x2eff, 'r3: +svcfast', 'gbase=1'), (0x6eff, 'r3: +ctrace', 'gbase=1'), (0xeeff, 'r3: +csel', 'gbase=1')]
if os.environ.get('XR_BENCH_QUICK'):    # the rows a speed step compares (plain, the round before, every switch)
    CONFIGS = [c for c in CONFIGS if c[1] in ('plain (P3a)', 'all (no view)', 'round 2: 1+2', 'round 2: 1-3', 'all',
                                              'r3: +svcfast', 'r3: +ctrace', 'r3: +csel')]
if os.environ.get('XR_BENCH_ONLY'):    # comma-separated labels: just these rows (a step's before/after)
    CONFIGS = [c for c in CONFIGS if c[1] in os.environ['XR_BENCH_ONLY'].split(',')]
if os.environ.get('XR_BENCH_PROGRAMS'):
    PROGRAMS = [p for p in PROGRAMS if p[0] in os.environ['XR_BENCH_PROGRAMS'].split(',')]
N1, N2 = 2000, 12000


def measure(name, src, opts, iters, extra=''):
    ram, rom, syms = T.assemble('%s_%x_%d' % (name, opts, iters), src.replace('ITER', str(iters)))
    args = [T.QEMU64, '-plugin', PLUGIN, '-d', 'plugin', T.harness(), 'run', ram, rom, 'opts=%x' % opts] + \
        ([extra] if extra else [])
    p = subprocess.run(args, capture_output=True, text=True, timeout=600)
    if p.returncode != 0:
        raise AssertionError(p.stderr[-500:])
    insns = passes = None
    for ln in (p.stdout + p.stderr).splitlines():
        if ln.startswith('total insns:'):
            insns = int(ln.split()[-1])
        if ln.startswith('st_passes '):
            passes = int(ln.split()[1])
    return insns, passes


def table():
    rows = []
    for name, src, per in PROGRAMS:
        for opts, label, extra in CONFIGS:
            i1, p1 = measure(name, src, opts, N1, extra)
            i2, p2 = measure(name, src, opts, N2, extra)
            g = per * (N2 - N1)
            rows.append((name, label, label, (p2 - p1) / g, (i2 - i1) / g))
    return rows


@unittest.skipUnless(T.HAVE and os.path.exists(PLUGIN), 'needs qemu-aarch64 with the insn plugin, llvm-mc')
class Bench(unittest.TestCase):
    def test_numbers(self):
        rows = table()
        if os.environ.get('XR_BENCH_REPORT'):
            print('\n%-22s %-16s %14s %14s' % ('program', 'switches', 'passes/insn', 'host insn/insn'))
            for name, opts, label, pp, hp in rows:
                print('%-22s %-16s %14.4f %14.2f' % (name, label, pp, hp))
        by = {(n, o): (pp, hp) for n, o, _, pp, hp in rows}
        for name, _, _ in PROGRAMS:
            for a in ('P3b', 'all (no view)', 'all', 'r3: +svcfast'):
                if (name, a) not in by:
                    continue
                if name in SVC_PROGRAMS and a != 'r3: +svcfast':
                    continue    # before speed round 3 every svc was a dispatcher pass
                self.assertLess(by[(name, a)][0], by[(name, 'plain (P3a)')][0] / 10, name)  # an order of magnitude
                self.assertLess(by[(name, a)][1], by[(name, 'plain (P3a)')][1], name)
            # the code-size switches must not cost executed instructions on the hot path (+3%: inline caches' stop exit
            # moved, nothing else on a hit path changed) [inferred]
            if (name, 'P3b') in by and name != 'thumb-poly-return':
                # (not for the polymorphic return: the code-size round's shared miss stub made an inline-cache miss
                # dearer, 8.23 -> 9.04 there [measured 2026-12-01, speed round 2]; the shadow stack takes it to 5.12)
                self.assertLess(by[(name, 'all (no view)')][1], by[(name, 'P3b')][1] * 1.03, name)
            # speed round 2: the guest view (and lazy metadata) never execute more than without them; the shadow
            # return stack costs at most one instruction per call/return pair where the inline cache always hit
            # (arm-calls: +0.12 per guest instruction, the landing's `b`), and wins where returns are polymorphic
            if (name, 'round 2: 1+2') in by:
                self.assertLessEqual(by[(name, 'round 2: 1+2')][1], by[(name, 'all (no view)')][1] * 1.001, name)
                # the shadow return stack: at most ~2 host instructions per call more where the inline cache of the
                # return always hit (arm-calls: one call per 8 guest instructions)
                self.assertLess(by[(name, 'round 2: 1-3')][1], by[(name, 'round 2: 1+2')][1] * 1.12, name)
                # traces never execute more than without them
                self.assertLessEqual(by[(name, 'all')][1], by[(name, 'round 2: 1-3')][1] * 1.001, name)
            # speed round 3: the exec fast path never executes more, and much less where exec calls are frequent
            if (name, 'r3: +svcfast') in by and (name, 'all') in by:
                self.assertLessEqual(by[(name, 'r3: +svcfast')][1], by[(name, 'all')][1] * 1.001, name)
                if name in SVC_PROGRAMS:
                    self.assertLess(by[(name, 'r3: +svcfast')][1], by[(name, 'all')][1] * 0.8, name)
            # speed round 3: traces across calls never execute more (short callees inline, their returns a compare)
            if (name, 'r3: +ctrace') in by and (name, 'r3: +svcfast') in by:
                self.assertLessEqual(by[(name, 'r3: +ctrace')][1], by[(name, 'r3: +svcfast')][1] * 1.001, name)
        if ('thumb-poly-return', 'all') in by:     # ... and much less where it misses (a leaf called from 8 sites)
            self.assertLess(by[('thumb-poly-return', 'round 2: 1-3')][1], by[('thumb-poly-return', 'round 2: 1+2')][1] * 0.7)


if __name__ == '__main__':
    unittest.main()

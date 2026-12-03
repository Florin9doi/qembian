#!/usr/bin/env python3
"""hosted-arm64 P3a step 2: the arm64 back end (src/hosted/xlat/a64: encoder, emitter, fault table) against the IR
evaluator. The harness src/hosted/xlat/a64/tests/xj_harness.c (static LP64 arm64, run under qemu-aarch64 from
build/hosted/qemu/build-user64: an arm64 runner only, no QEMU code used) runs every case record both through the IR
evaluator and through the JIT (emitted code + xb_a64_run, SIGSEGV mapped through the fault table) and both end states
are compared exactly: registers, NZCVQ/GE/T, FPSCR (all bits), TPIDR, d0-d15, the scratch memory, how and where the run
ended, the exclusive reservation. The case records are tests/xlat_insn_test.py's (census of the 808's reached
encodings, the decoder's enumerated forms, fault boundary at every access, blocks, kept regressions, VFP corners).
  python3 tests/xlat_a64_emit_test.py   XT_PER_CLASS / XT_STATES as in xlat_insn_test.py; XJ_VERBOSE=1 lists
  mismatches; XJ_KEEP=1 keeps new mismatches in a64/tests/xj_regress.txt; XJ_REPORT=1 prints the expansion report
  (XJ_FULL=1: over every reached 808 encoding)
"""
import atexit
import collections
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import xlat_insn_test as xt  # noqa: E402  (case generation, census, blocks: the same records as the IR test)

X = os.path.join(ROOT, 'src', 'hosted', 'xlat')
A64 = os.path.join(X, 'a64')
QEMU64 = os.path.join(ROOT, 'build', 'hosted', 'qemu', 'build-user64', 'qemu-aarch64')
GCC = shutil.which('aarch64-suse-linux-gcc')
LLVM_MC = shutil.which('llvm-mc')
HAVE = bool(GCC and os.path.exists(QEMU64))
REGRESS = os.path.join(A64, 'tests', 'xj_regress.txt')
MODULE = [os.path.join(A64, f) for f in ('xb_a64_emit.c', 'xb_a64_helpers.c')]
FRONT = [os.path.join(X, 'decode', 'xd_decode.c'), os.path.join(X, 'ir', 'xi.c'), os.path.join(X, 'ir', 'xi_lift.c'),
         os.path.join(X, 'helpers', 'xh_int.c'), os.path.join(X, 'helpers', 'xh_vfp.c')]
INC = ['-I', A64, '-I', os.path.join(X, 'ir'), '-I', os.path.join(X, 'decode'), '-I', os.path.join(X, 'helpers'),
       '-I', os.path.join(ROOT, 'src', 'hosted', 'guest')]
CFLAGS = ['-std=c11', '-ffreestanding', '-Wall', '-Wextra', '-Werror']
EXTRA = struct.Struct('<10I')  # xj_extra: reservation (3), status, blocks, signal faults, host/guest insns, rechecks,
#                                         blocks begun in the scratch page
_tmp = tempfile.mkdtemp(prefix='xj_test_')
atexit.register(shutil.rmtree, _tmp, True)     # the suites filled the tmpfs once (2026-12-02)
_state = {}


def harness():
    if 'exe' not in _state:
        exe = os.path.join(_tmp, 'xj_harness')
        subprocess.run([GCC, '-std=c11', '-O2', '-static', '-Wall', '-Wextra', '-Werror',
                        '-Wl,-Ttext-segment=0x7000000000'] + INC +
                       ['-I', os.path.join(X, 'eval'), '-I', os.path.join(X, 'tests'), '-o', exe,
                        os.path.join(A64, 'tests', 'xj_harness.c'), os.path.join(A64, 'xb_a64_stubs.S'),
                        os.path.join(X, 'eval', 'xe_eval.c')] + MODULE + FRONT, check=True)
        _state['exe'] = exe
    return _state['exe']


def run_pairs(cases, opts=0, env_extra=None):
    """[(Case, decoded)] -> [(eval res, jit res, eval extra, jit extra)]; opts: the emitter's XB_OPT_* (P3b)"""
    raw = b''.join(c.pack() for c, _ in cases)
    env = dict(os.environ, XJ_OPTS='%x' % opts, **(env_extra or {}))
    p = subprocess.run([QEMU64, harness()], input=raw, capture_output=True, timeout=1800, env=env)
    _state['last_stderr'] = p.stderr.decode(errors='replace')
    if p.returncode != 0:
        raise AssertionError('xj_harness exit %d: %s' % (p.returncode, p.stderr[-800:]))
    rec = 2 * xt.RES.size + 2 * EXTRA.size
    out = p.stdout
    assert len(out) == len(cases) * rec, (len(out), len(cases))
    res = []
    for i in range(len(cases)):
        o = i * rec
        ev = xt.RES.unpack_from(out, o)
        jt = xt.RES.unpack_from(out, o + xt.RES.size)
        xe = EXTRA.unpack_from(out, o + 2 * xt.RES.size)
        xj = EXTRA.unpack_from(out, o + 2 * xt.RES.size + EXTRA.size)
        res.append((ev, jt, xe, xj))
    return res


def strict_differences(ev, jt, xe, xj):
    a, b = xt.res_dict(ev), xt.res_dict(jt)
    diffs = []
    if xj[3] != xe[3]:      # 1 emit failed, 2 read_state disagreed (3 = lift failed: the same front end on both sides)
        diffs.append(('jit-status', xe[3], xj[3]))
    for k in ('kind', 'pc', 'cpsr', 'tpidrurw', 'tpidruro', 'fpscr', 'fault'):
        if a[k] != b[k]:
            diffs.append((k, a[k], b[k]))
    for i in range(15):
        if a['r'][i] != b['r'][i]:
            diffs.append(('r%d' % i, a['r'][i], b['r'][i]))
    for i in range(16):
        if a['d'][i] != b['d'][i]:
            diffs.append(('d%d' % i, a['d'][i], b['d'][i]))
    if a['mem'] != b['mem']:
        off = next(i for i in range(len(a['mem'])) if a['mem'][i] != b['mem'][i])
        diffs.append(('mem+%#x' % off, a['mem'][off:off + 8].hex(), b['mem'][off:off + 8].hex()))
    if xe[:3] != xj[:3]:
        diffs.append(('excl', xe[:3], xj[:3]))
    return diffs


def describe(c, d, df):
    return '%s %s @%08x (%s) %s' % (d.get('op'), c.code[:-4].hex(), c.code_addr, d.get('form'),
                                    ', '.join('%s ev=%s jit=%s' % (k, hex(x) if isinstance(x, int) else x,
                                                                   hex(y) if isinstance(y, int) else y)
                                              for k, x, y in df[:6]))


def check(tc, cases, label, keep=True, opts=0, env_extra=None):
    res = run_pairs(cases, opts, env_extra)
    fails, ops, sig = [], collections.Counter(), 0
    for (c, d), r in zip(cases, res):
        ops[d.get('op')] += 1
        sig += r[3][5]
        df = strict_differences(*r)
        if df:
            fails.append((c, d, df))
    if os.environ.get('XJ_VERBOSE'):
        print('\n%s: %d cases, %d ops, %d faults through the signal path, %d mismatches' %
              (label, len(cases), len(ops), sig, len(fails)))
        for f in fails[:60]:
            print('  ' + describe(*f))
    if keep and fails and os.environ.get('XJ_KEEP'):
        have = set()
        if os.path.exists(REGRESS):
            with open(REGRESS) as fh:
                have = {ln.split()[0] for ln in fh if ln.strip() and not ln.startswith('#')}
        with open(REGRESS, 'a') as fh:
            for c, d, df in fails[:40]:
                name = 'jit-%s-%s' % (d.get('form'), c.code[:-4].hex())
                if name not in have:
                    have.add(name)
                    fh.write('%s %s\n' % (name, c.pack().hex()))
    tc.assertEqual([describe(*f) for f in fails[:20]], [], '%d mismatches of %d %s cases' % (len(fails), len(cases), label))
    return res


@unittest.skipUnless(shutil.which('cc') and LLVM_MC, 'needs cc and llvm-mc')
class EncoderTest(unittest.TestCase):
    """every encoder form (xb_a64_enc.h) against llvm-mc's assembler; the bitmask-immediate encoder round-trips"""

    def test_encodings_match_llvm_mc(self):
        exe = os.path.join(_tmp, 'enc')
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', A64, '-o', exe,
                        os.path.join(A64, 'tests', 'xb_enc_test.c')], check=True)
        p = subprocess.run([exe], capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stderr)
        lines = [ln.split('\t', 1) for ln in p.stdout.splitlines()]
        src = os.path.join(_tmp, 'enc.s')
        with open(src, 'w') as fh:
            fh.write('\n'.join(t for _, t in lines) + '\n')
        m = subprocess.run([LLVM_MC, '--triple=aarch64', '-show-encoding', src], capture_output=True, text=True)
        self.assertEqual(m.stderr.strip(), '')
        encs = [''.join(reversed([x.strip()[2:] for x in g.split(',')]))
                for g in re.findall(r'encoding: \[([^\]]*)\]', m.stdout)]
        self.assertEqual(len(encs), len(lines))
        bad = ['%s: ours %s llvm %s' % (t, w, e) for (w, t), e in zip(lines, encs) if w != e]
        self.assertEqual(bad, [])
        self.assertGreater(len(lines), 400)


class Build(unittest.TestCase):
    @unittest.skipUnless(GCC, 'needs aarch64-suse-linux-gcc')
    def test_module_builds_lp64_freestanding(self):
        for f in MODULE:
            subprocess.run([GCC] + CFLAGS + ['-O2'] + INC + ['-c', f, '-o', os.path.join(_tmp, 'm.o')], check=True)

    def test_include_graph(self):
        """plan 5.8: a64 includes ir (xi.h, which includes xd.h), helpers (xh.h), guest.h and its own headers"""
        ok = {'<stdint.h>', '"xi.h"', '"xh.h"', '"xb_a64.h"', '"xb_a64_abi.h"', '"xb_a64_enc.h"',
              '"../../guest/guest.h"'}
        for n in os.listdir(A64):
            if n.endswith(('.c', '.h', '.S')):
                with open(os.path.join(A64, n)) as fh:
                    for inc in re.findall(r'#\s*include\s*([<"][^>"]+[>"])', fh.read()):
                        self.assertIn(inc, ok, n)


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc and qemu-aarch64')
class SelfTest(unittest.TestCase):
    def test_selftest(self):
        """full code buffer / fault table / work arena are error returns; nothing but case memory below 4 GB"""
        p = subprocess.run([QEMU64, harness(), '--selftest'], capture_output=True, text=True, timeout=120)
        self.assertIn("selftest failures 0", p.stdout)
        p = subprocess.run([QEMU64, harness(), "--selftest"], capture_output=True, text=True, timeout=120,
                           env=dict(os.environ, XJ_OPTS="7"))
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn('selftest failures 0', p.stdout)


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc and qemu-aarch64')
class Preempt(unittest.TestCase):
    def test_regression_atomics_survive_preemption_at_every_host_instruction(self):
        """review 2026-12-02: swp was a host load + store and strex a reservation check + plain store, so a thread parked
        between them (the scheduler parks at any host instruction) let another thread take the same lock or lose an
        increment. xj_harness --preempt stops thread A at each host instruction of swp, swpb, ldrex/strex and
        ldrexd/strexd, runs thread B's whole atomic, resumes A: only the two serial outcomes may come out"""
        for opts in (0, 0x80, 0x1ff, 0x17f):
            p = subprocess.run([QEMU64, harness(), '--preempt'], capture_output=True, text=True, timeout=300,
                               env=dict(os.environ, XJ_OPTS='%x' % opts))
            self.assertIn('preempt failures 0', p.stdout, 'opts %x: %s %s' % (opts, p.stdout[-1500:], p.stderr[-500:]))
            stops = [int(n) for n in re.findall(r'(\d+) stopped at', p.stdout)]
            self.assertEqual(len(stops), 4, p.stdout)
            self.assertTrue(all(n >= 3 for n in stops), p.stdout)

    def test_random_atomics_survive_preemption(self):
        """--preempt-random (the fuzzer's atomic mode): random kinds, registers, increments, values and addresses on two
        threads, A stopped at every host instruction while B runs its whole atomic: a serial order every time"""
        for opts in (0, 0x80, 0x1ff, 0x17f):
            p = subprocess.run([QEMU64, harness(), '--preempt-random', '11', '40'], capture_output=True, text=True,
                               timeout=300, env=dict(os.environ, XJ_OPTS='%x' % opts))
            self.assertIn('preempt-random failures 0 cases 40', p.stdout, 'opts %x: %s' % (opts, p.stdout[-1500:]))
            self.assertGreater(int(p.stdout.split()[-1]), 400)      # preemption points actually hit


HAVE_CENSUS = HAVE and os.path.exists(xt.census_path())
# every emitter switch (XB_OPT_*: CHAIN 1, IC 2, SVC_EXIT 4, COMPACT 8, FLAGS 0x10, LITERAL 0x20, CHECKS 0x40; speed round
# 2: GBASE 0x80), each alone. OPTS_NOVIEW: every switch but the guest view (the phone without the mirror)
OPTS_ALL = 0x1ff      # + RSTACK 0x100
OPTS_NOVIEW = 0x17f
SWITCHES = (1, 2, 4, 8, 0x10, 0x20, 0x40, 0x80, 0x100, 0x200)


@unittest.skipUnless(HAVE_CENSUS, 'needs the 808 census')
class CensusDifferential(unittest.TestCase):
    """every op the 808 reaches (the IR test's sample: XT_PER_CLASS encodings per class x XT_STATES states)"""

    def test_census_jit_equals_eval(self):
        per = int(os.environ.get('XT_PER_CLASS', '60'))
        states = int(os.environ.get('XT_STATES', '2'))
        rnd = random.Random(808)
        encs = []
        for cls, lst in xt.census_pool().items():
            encs += rnd.sample(lst, min(per, len(lst)))
        cases = xt.build_cases(encs, states, 1)
        check(self, cases, 'census')


@unittest.skipUnless(HAVE, 'needs qemu-aarch64')
class EnumeratedDifferential(unittest.TestCase):
    def test_enumerated_jit_equals_eval(self):
        res, _ = xt.gd.enumerate_all(xt.gd.parse())
        encs = [(e['isa'], bytes.fromhex(e['bytes'])) for e in res if e['opts'] == 0]
        cases = xt.build_cases(encs, int(os.environ.get('XT_ENUM_STATES', '1')), 2)
        check(self, cases, 'enumerated')


@unittest.skipUnless(HAVE_CENSUS, 'needs the 808 census')
class FaultBoundary(unittest.TestCase):
    """plan 5.5: every multi-access lowering aborting at each access in turn (the JIT's fault table and its signal path
    must give the evaluator's state, fault address and memory)"""

    def test_abort_at_each_access(self):
        pool = xt.census_pool()
        rnd = random.Random(55)
        encs = []
        for cls in ('arm.ldm', 'arm.stm', 'thumb.push', 'thumb.pop', 'thumb.ldmia', 'thumb.stmia', 'vfp.vldm',
                    'vfp.vstm', 'arm.ldrd.imm', 'arm.strd.imm', 'vfp.vldr', 'vfp.vstr', 'arm.ldr.imm',
                    'arm.str.imm', 'thumb.ldr.imm', 'arm.swp'):
            lst = pool.get(cls, [])
            encs += rnd.sample(lst, min(40, len(lst)))
        cases = []
        for (c, d) in xt.build_cases(encs, 1, 9):
            lay = xt.multi_layout(d) or ((0, 1) if d['mem.base'] not in (15, 255) else None)
            if not lay:
                continue
            start, n = lay
            for k in range(0, n):
                c2 = xt.Case.unpack(c.pack())
                c2.regs[d['mem.base']] = (xt.PAGE_END - 4 * k - start) & 0xffffffff
                cases.append((c2, d))
        self.assertGreater(len(cases), 100)
        for opts in (0, OPTS_NOVIEW, 0x80, OPTS_ALL):
            res = check(self, cases, 'fault boundary opts %x' % opts, opts=opts)
            sig = sum(r[3][5] for r in res)
            self.assertGreater(sig, len(cases) // 3, 'faults must come through the signal path')

    def test_kernel_boundary(self):
        """plan 3.4: an access at or above 0xC0000000 is a data abort at that instruction (the emitted check)"""
        rnd = random.Random(31)
        cases = []
        for asm in ('ldr r0, [r1]', 'str r0, [r1]', 'ldrb r0, [r1, #3]', 'strh r0, [r1, #-2]', 'ldm r1, {r2-r5}',
                    'push {r4, lr}', 'ldrd r2, r3, [r1]', 'swp r0, r2, [r1]', 'ldrex r0, [r1]', 'vldr d0, [r1]'):
            code = xt.assemble('A', asm)
            for base in (0xc0000000, 0xbffffff8, 0xfffffffc, 0xdeadbee0, 0xc0001000):
                fake = {'flags': set(), 'op': 'KB', 'mem.base': 15, 'form': asm}
                c = xt.fill_state(rnd, 'A', fake, xt.ARM_REGION + 0x1000, code)
                c.regs[1] = base
                c.regs[13] = base
                cases.append((c, fake))
        for opts in (0, OPTS_NOVIEW, 0x40, 0x80, OPTS_ALL):
            res = check(self, cases, 'kernel boundary opts %x' % opts, opts=opts)
            # the page below 0xC0000000 is guest memory now (the harness's BELOW: accesses that cross the boundary), so
            # negative offsets from 0xC0000000 and 0xbffffff8 itself may succeed; the rest must be aborts
            self.assertGreater(sum(xt.res_dict(r[1])['kind'] in ('SIGSEGV', 'SIGBUS') for r in res), 35)
            if opts & 0xc0 == 0x40:     # XB_OPT_CHECKS: ldm/push/ldrd across 0xC0000000 left through a recheck first
                self.assertGreater(sum(r[3][8] for r in res), 5)

    def test_misaligned_multiple_access(self):
        """XB_OPT_COMPACT checks the alignment of a multiple transfer once (its first access): a misaligned base must
        still be an alignment abort before any access, a later access of a transfer must still be checked against the
        kernel boundary, Thumb and ARM, at every switch"""
        rnd = random.Random(32)
        cases = []
        for isa, asm in (('A', 'ldm r1, {r2-r5}'), ('A', 'stmdb r1!, {r2-r5}'), ('A', 'ldrd r2, r3, [r1]'),
                         ('A', 'strd r2, r3, [r1, #8]'), ('T', 'push {r4-r7, lr}'), ('T', 'pop {r4, r5}'),
                         ('T', 'ldmia r1!, {r2, r3, r4}'), ('T', 'stmia r1!, {r2, r3}'), ('A', 'vldmia r1, {d0-d2}')):
            code = xt.assemble(isa, asm)
            base0 = (xt.THUMB_REGION if isa == 'T' else xt.ARM_REGION) + 0x1000
            for addr in (xt.SCRATCH + 2, xt.SCRATCH + 1, xt.SCRATCH + 0x40, xt.PAGE_END - 8, xt.PAGE_END - 6,
                         0xbffffff8, 0xbffffffc, 0xbffffff4, 0xc0000002):
                fake = {'flags': set(), 'op': 'MA', 'mem.base': 15, 'form': asm}
                c = xt.fill_state(rnd, isa, fake, base0, code)
                c.regs[1] = addr
                c.regs[13] = addr
                cases.append((c, fake))
        for opts in (0,) + SWITCHES + (OPTS_NOVIEW, OPTS_ALL):
            check(self, cases, 'misaligned/boundary multiples opts %x' % opts, opts=opts)


@unittest.skipUnless(HAVE and shutil.which('llvm-mc') and shutil.which('llvm-objcopy'), 'needs llvm-mc')
class Blocks(unittest.TestCase):
    def test_blocks(self):
        check(self, block_cases(), 'blocks')

    def test_regression_ldrex_into_its_base_register(self):
        """bug 2026-12-01: ldrex r0, [r0] computed the result straight into r0's host register, which was also the
        address register, so the reservation recorded the loaded value as its address"""
        rnd = random.Random(12)
        cases = []
        for asm in ('ldrex r0, [r0]\nstrex r1, r2, [r0]', 'ldrexb r3, [r3]', 'ldrexh lr, [lr]', 'ldrexd r4, r5, [r4]'):
            code = xt.assemble('A', asm)
            for k in range(8):
                fake = {'flags': set(), 'op': 'LDREX-BASE', 'mem.base': 15, 'form': asm}
                c = xt.fill_state(rnd, 'A', fake, xt.ARM_REGION + 0x1000, code)
                for r in (0, 3, 14, 4):
                    c.regs[r] = xt.SCRATCH + 0x100 + 8 * k
                cases.append((c, fake))
        check(self, cases, 'ldrex into its base', keep=False)

    def test_regression_unaligned_access_across_kernel_boundary_faults(self):
        """bug (found by tools/xlat/fuzz/xfuzz.py, 2026-12-03): without guest-base addressing the kernel-boundary check
        tested the first byte only, so ldr r6, [r9] at 0xbffffffe read 2 bytes above 0xC0000000 instead of faulting
        there. Every option set without XB_OPT_GBASE: per access, constant address, a group check (XB_OPT_CHECKS)"""
        rnd = random.Random(13)
        cases = []
        progs = (('A', 'ldr r6, [r9]'), ('A', 'str r6, [r9]'), ('A', 'ldrh r6, [r9]'), ('A', 'ldr r6, [r9, #1]'),
                 ('A', 'ldr r6, [r9]\nldr r7, [r9, #-4]\nldr r8, [r9, #-8]'),      # a group (XB_OPT_CHECKS)
                 ('A', 'ldr r9, =0xbffffffd\nldr r6, [r9]\nudf #0\n.ltorg'),        # a constant address
                 ('T', 'ldr r6, [r1]\nstrh r6, [r1, #2]'))
        for isa, asm in progs:
            code = xt.assemble(isa, asm)
            for addr in (0xbffffffe, 0xbffffffd, 0xbfffffff, 0xbffffffc, 0xbffffff9):
                fake = {'flags': set(), 'op': 'KERNEL-EDGE', 'mem.base': 15, 'form': asm}
                c = xt.fill_state(rnd, isa, fake, (xt.ARM_REGION if isa == 'A' else xt.THUMB_REGION) + 0x1000, code)
                c.regs[9] = c.regs[1] = addr
                cases.append((c, fake))
        for opts in (0x0, 0x1, 0x8, 0x40, 0x48, 0x7f, 0x17f, 0x1ff & ~0x80):
            res = check(self, cases, 'kernel edge, opts %x' % opts, keep=False, opts=opts)
            # and the evaluator says what the hardware does: a fault at the first byte at or above 0xC0000000
            for (c, _), r in zip(cases, res):
                ev = xt.res_dict(r[0])
                if c.regs[9] + 3 >= 0xC0000000 and ev['kind'] == 'SIGSEGV':
                    self.assertGreaterEqual(ev['fault'], 0xC0000000 if c.regs[9] < 0xC0000000 else 0)


def block_cases():
        rnd = random.Random(7)
        cases = []
        extra = [('svc-middle', 'A', 'add r0, r0, #1\nsvc #0x42\nadd r1, r0, #0'),
                 ('svc-thumb-flags', 'T', 'adds r0, #1\nsvc #7\nadcs r1, r2\nbeq 1f\nmovs r3, #4\n1: udf #1'),
                 ('helper-across', 'A', 'ldr r4, =0x31000e00\nldr r5, [r4]\nqadd r0, r1, r2\nsmlabb r3, r0, r5, r3\n'
                                        'ssat r6, #8, r6\nsel r7, r0, r1\nadd r8, r5, r0\nudf #0\n.ltorg'),
                 ('ldm-all-spill', 'A', 'ldr r0, =0x31000d00\nldm r0, {r0-r12, lr}\nudf #0\n.ltorg'),
                 # XB_OPT_FLAGS: logical flag-setters computed into the host flags (constant and register values,
                 # shifter carries, 32 and 64-bit results) and read by the next one, adc, a condition or mrs
                 ('logicf-thumb', 'T', 'movs r0, #0\nlsls r1, r2, #3\nands r3, r4\nmvns r5, r6\nadcs r7, r1\n'
                                       'lsrs r2, r2, #1\nbcs 1f\nmovs r4, #200\n1: tst r0, r4\nbne 2f\nmovs r6, #0\n2: udf #2'),
                 ('logicf-arm', 'A', 'movs r0, #0x80000000\nmovs r1, r2, ror #5\neors r3, r3, r4, asr r5\n'
                                     'umulls r6, r7, r8, r9\nadcs r10, r10, r11\nmrs r12, apsr\nmuls r2, r3, r4\n'
                                     'teq r2, #0\nmovne r0, #1\nmrs r11, apsr'),
                 ('logicf-before-access', 'T', 'ldr r4, =0x31000e00\nmovs r0, #0\nlsls r1, r2, #31\nldr r3, [r4]\n'
                                               'orrs r3, r1\nstr r3, [r4, #4]\nudf #3\n.ltorg'),
                 ('cond-flags-chain', 'A', 'cmp r0, r1\naddseq r2, r2, r3\nsubsne r4, r4, #1\nmovsmi r5, r6, lsl r7\n'
                                           'adcsvs r8, r8, r9\nrrxs r10, r10\nmovcc r11, #1\nmrs r12, apsr'),
                 ('shift-by-reg', 'A', 'movs r0, r1, lsl r2\nmovs r3, r4, lsr r5\nmovs r6, r7, asr r8\n'
                                       'movs r9, r10, ror r11\nadd r12, r0, r3, lsl r2'),
                 ('vfp-vector', 'A', 'vadd.f32 s8, s16, s24\nvmul.f64 d4, d8, d1\nvmov r0, s9\nvneg.f32 s0, s1'),
                 # speed round 2, traces (XB_OPT_TRACE): if/else diamonds, a forward target past the block's end, more
                 # pending targets than the lifter keeps, conditional calls, returns and svc inside a trace, a branch
                 # into the middle of an instruction's bytes, a backward side exit
                 ('trace-diamond', 'T', 'cmp r0, r1\nbeq 1f\nadds r2, #1\nb 2f\n1: subs r2, #1\n2: lsls r3, r2, #1\n'
                                        'cmp r3, #8\nbhi 3f\nadds r4, r3\n3: tst r4, r5\nbne 4f\nmovs r6, #1\n4: udf #4'),
                 ('trace-far-target', 'A', 'cmp r0, #3\nbne 1f\n' + 'add r1, r1, #1\n' * 70 + '1: udf #5'),
                 ('trace-many-pending', 'T', ''.join('tst r%d, #%d\nbne 9f\n' % (k % 8, 1 << (k % 7)) for k in range(20))
                                             .replace('tst', 'cmp') + 'adds r0, #1\n9: udf #6'),
                 ('trace-cond-exits', 'A', 'cmp r0, r1\nblgt 1f\nbxeq lr\nsvcvs #3\nadd r2, r2, #1\nldrne pc, [r3]\n'
                                           'sub r4, r4, #1\n1: udf #7'),
                 ('trace-backward', 'T', '1: adds r0, #1\ncmp r0, r7\nblt 1b\nmovs r1, #2\nudf #8'),
                 # speed round 3, traces across calls (XB_OPT_CTRACE): the callee inline, its return a compare (a moved
                 # lr misses it), faults/svc/loops/nested calls/conditional returns inside the callee, ARM <-> Thumb
                 ('call-arm', 'A', 'ldr r0, =0x31000f00\nmov sp, r0\nmov r0, #1\nbl 1f\nadd r0, r0, #2\nudf #10\n'
                                   '1: push {r4, lr}\nadd r0, r0, #5\npop {r4, pc}\n.ltorg'),
                 ('call-thumb', 'T', 'ldr r0, =0x31000f00\nmov sp, r0\nmovs r0, #1\nbl 1f\nadds r0, #2\nudf #11\n'
                                     '1: push {r4, lr}\nadds r0, #5\npop {r4, pc}\n.align 2\n.ltorg'),
                 ('call-lr-moved', 'A', 'mov r0, #1\nbl 1f\nadd r0, r0, #2\nadd r0, r0, #3\nudf #12\n'
                                        '1: add lr, lr, #4\nbx lr'),
                 ('call-fault-callee', 'T', 'movs r0, #1\nbl 1f\nadds r0, #2\nudf #13\n1: adds r0, #5\nldr r1, [r2]\nbx lr'),
                 ('call-loop-callee', 'A', 'mov r0, #0\nand r3, r3, #7\nbl 1f\nadd r0, r0, #2\nudf #14\n'
                                           '1: add r0, r0, r3\nsubs r3, r3, #1\nbgt 1b\nbx lr'),
                 ('call-cond-ret', 'T', 'movs r0, #1\nbl 1f\nadds r0, #2\nudf #15\n1: cmp r1, r2\nbeq 2f\nadds r0, #7\n'
                                        '2: bx lr'),
                 ('call-cond-ret-arm', 'A', 'mov r0, #1\nbl 1f\nadd r0, r0, #2\nudf #15\n1: cmp r1, r2\nbxeq lr\n'
                                            'add r0, r0, #7\nbx lr'),
                 ('call-nested', 'A', 'ldr r0, =0x31000f00\nmov sp, r0\nmov r0, #1\nbl 1f\nadd r0, r0, #2\nudf #16\n'
                                      '1: push {lr}\nbl 2f\nadd r0, r0, #8\npop {pc}\n2: add r0, r0, #3\nbx lr\n.ltorg'),
                 ('call-svc-callee', 'A', 'mov r0, #1\nbl 1f\nadd r0, r0, #2\nudf #17\n1: svc #5\nbx lr'),
                 ('call-arm-to-thumb', 'A', 'mov r0, #1\nblx 1f\nadd r0, r0, #2\nudf #18\n.thumb\n1: adds r0, #5\n'
                                            'bx lr\n.arm'),
                 ('call-never-returns', 'T', 'movs r0, #1\nbl 1f\nadds r0, #2\nudf #20\n1: adds r0, #5\nb 2f\nnop\n'
                                             '2: adds r0, #1\nudf #21'),
                 ('call-back-callee', 'T', 'b 2f\n1: adds r0, #5\nbx lr\n2: movs r0, #1\nbl 1b\nadds r0, #2\n'
                                           'bl 1b\nadds r0, #3\nudf #22'),
                 ('call-mov-pc-lr', 'A', 'mov r0, #1\nbl 1f\nadd r0, r0, #2\nudf #23\n1: add r0, r0, #5\nmov pc, lr'),
                 # speed round 3, branchless conditionals (XB_OPT_CSEL): a trace's short forward branches over one
                 # instruction that computes a register (ARM, Thumb hi-register moves, Thumb flag-setters whose flags die)
                 ('csel-trace-arm', 'A', 'cmp r0, r1\nbeq 1f\nadd r2, r2, #1\n1: cmp r3, r4\nblt 2f\nmov r5, r6\n'
                                         '2: tst r7, #1\nbne 3f\nmvn r8, r9\n3: cmp r10, #5\nbhi 4f\nsub r11, r11, r10\n'
                                         '4: udf #30'),
                 ('csel-trace-thumb', 'T', 'cmp r0, r1\nbeq 1f\nmov r8, r2\n1: cmp r3, r4\nbge 2f\nmov r9, r5\n'
                                           '2: cmp r6, #3\nbls 3f\nadds r7, #1\n3: cmp r0, r7\nbne 4f\nsubs r1, r1, r2\n'
                                           '4: cmp r1, #0\nudf #31')]
        for name, isa, asm in xt.BLOCKS + extra:
            code = xt.assemble(isa, asm)
            base = (xt.THUMB_REGION if isa == 'T' else xt.ARM_REGION) + 0x1000
            for k in range(30):
                fake = {'flags': set(), 'op': 'BLOCK', 'mem.base': 15, 'form': name}
                c = xt.fill_state(rnd, isa, fake, base, code)
                c.regs[8] &= ~0x200
                if name in ('shift-by-reg',):
                    for r in (2, 5, 8, 11):
                        c.regs[r] = rnd.choice([0, 1, 31, 32, 33, 63, 64, 65, 255, 256, rnd.getrandbits(32)])
                if name == 'vfp-vector':
                    c.fpscr = (c.fpscr & ~0x370000) | (rnd.randrange(4) << 16)
                cases.append((c, fake))
        return cases


@unittest.skipUnless(HAVE_CENSUS and shutil.which('llvm-mc') and shutil.which('llvm-objcopy'), 'needs the census, llvm-mc')
class OptimisedDifferential(unittest.TestCase):
    """P3b: the same differentials with the emitter's switches (XB_OPT_CHAIN 1, IC 2, SVC_EXIT 4) on together and each
    alone: unlinked link stubs, empty inline caches and the svc exit must leave the evaluator's state exactly"""

    def _cases(self):
        if 'opt_cases' not in _state:
            rnd = random.Random(808)
            encs = []
            for cls, lst in xt.census_pool().items():
                encs += rnd.sample(lst, min(15, len(lst)))
            _state['opt_cases'] = xt.build_cases(encs, 2, 1) + block_cases()
        return _state['opt_cases']

    def test_all_switches(self):
        check(self, self._cases(), 'census+blocks, opts %x' % OPTS_ALL, keep=False, opts=OPTS_ALL)
        check(self, self._cases(), 'census+blocks, opts %x' % OPTS_NOVIEW, keep=False, opts=OPTS_NOVIEW)

    def test_census_all_switches(self):
        """the census sample of CensusDifferential (XT_PER_CLASS x XT_STATES) with every switch"""
        per = int(os.environ.get('XT_PER_CLASS', '60'))
        states = int(os.environ.get('XT_STATES', '2'))
        rnd = random.Random(808)
        encs = []
        for cls, lst in xt.census_pool().items():
            encs += rnd.sample(lst, min(per, len(lst)))
        check(self, xt.build_cases(encs, states, 1), 'census opts %x' % OPTS_ALL, keep=False, opts=OPTS_ALL)

    def test_traces(self):
        """speed round 2 (XB_OPT_TRACE 0x200): the JIT side runs traces, the reference (the evaluator) plain blocks; alone,
        with every switch, without the guest view"""
        for o in (0x200, OPTS_ALL | 0x200, OPTS_NOVIEW | 0x200):
            check(self, self._cases(), 'census+blocks, opts %x' % o, keep=False, opts=o)

    def test_call_traces(self):
        """speed round 3 (XB_OPT_CTRACE 0x1000): the JIT side inlines callees (traces across calls), the reference (the
        evaluator) runs plain blocks; alone, with traces, with every switch, without the guest view"""
        for o in (0x1000, 0x1200, OPTS_ALL | 0x1a00, OPTS_NOVIEW | 0x1a00):
            check(self, self._cases(), 'census+blocks, opts %x' % o, keep=False, opts=o)
            m = re.search(r'inlined (\d+)', _state['last_stderr'])
            self.assertTrue(m and int(m.group(1)) >= 150, (hex(o), _state['last_stderr'][-200:]))

    def test_csel(self):
        """speed round 3 (XB_OPT_CSEL 0x2000): conditional instructions that only compute a register become a csel; alone,
        with traces and call traces, with every switch, without the view"""
        for o in (0x2000, 0x2200, OPTS_ALL | 0x3a00, OPTS_NOVIEW | 0x3a00):
            check(self, self._cases(), 'census+blocks, opts %x' % o, keep=False, opts=o)
            m = re.search(r'csels (\d+)', _state['last_stderr'])
            self.assertTrue(m and int(m.group(1)) >= 300, (hex(o), _state['last_stderr'][-200:]))

    def test_svc_fast(self):
        """speed round 3 (XB_OPT_SVC_FAST 0x800, with SVC_EXIT 4): the svc stub returns into the block (its constant exit)
        when the epoch did not move; XJ_EPOCH_BUMP moves it on every other exec call (the slow path, to the dispatcher).
        Alone (+ SVC_EXIT), with every switch, without the guest view; both paths must give the evaluator's state"""
        for o in (0x804, 0x805, OPTS_ALL | 0x800, OPTS_NOVIEW | 0xa00, OPTS_ALL | 0xa00):
            for bump in ('', '1'):
                env = {'XJ_EPOCH_BUMP': '1'} if bump else {}
                check(self, self._cases(), 'census+blocks, opts %x bump %s' % (o, bump or '0'), keep=False, opts=o,
                      env_extra=env)
                m = re.search(r'svc_fasts (\d+) exec_calls (\d+)', _state['last_stderr'])
                self.assertTrue(m, _state['last_stderr'][-300:])
                fast, calls = int(m.group(1)), int(m.group(2))
                self.assertGreater(calls, 20)
                if bump:        # every other call moved the epoch: about half went to the dispatcher
                    self.assertTrue(0 < fast < calls, (o, fast, calls))
                else:           # nothing moved it: every exec call went on in the block
                    self.assertEqual(fast, calls, o)

    def test_each_switch_alone(self):
        for o in SWITCHES:
            check(self, self._cases(), 'census+blocks, opts %d' % o, keep=False, opts=o)

    def test_kept_regressions_all_switches(self):
        rc = xt.regress_cases()
        if os.path.exists(REGRESS):
            with open(REGRESS) as fh:
                for ln in fh:
                    if ln.strip() and not ln.startswith('#'):
                        name, hx = ln.split()
                        rc.append((name, xt.Case.unpack(bytes.fromhex(hx))))
        if rc:
            check(self, [(c, {'op': name, 'form': name}) for name, c in rc], 'regressions opts %x' % OPTS_ALL, keep=False,
                  opts=OPTS_ALL)


@unittest.skipUnless(HAVE, 'needs qemu-aarch64')
class Regressions(unittest.TestCase):
    def test_kept_cases(self):
        """the IR test's kept cases and the JIT's own (a64/tests/xj_regress.txt)"""
        rc = xt.regress_cases()
        if os.path.exists(REGRESS):
            with open(REGRESS) as fh:
                for ln in fh:
                    if ln.strip() and not ln.startswith('#'):
                        name, hx = ln.split()
                        rc.append((name, xt.Case.unpack(bytes.fromhex(hx))))
        if not rc:
            self.skipTest('no kept cases')
        check(self, [(c, {'op': name, 'form': name}) for name, c in rc], 'regressions', keep=False)

    @unittest.skipUnless(shutil.which('llvm-mc') and shutil.which('llvm-objcopy'), 'needs llvm-mc')
    def test_vfp_corners(self):
        rnd = random.Random(21)
        cases = [xt.corner_case(rnd, asm, fp, regs) for _, asm, fp, regs in xt.VFP_CORNERS]
        check(self, cases, 'vfp corners', keep=False)


# bug 2026-12-02 (Pixel, the 808's SettingsUtility.dll, XR_OPT_P3B 0x6eff): a Thumb block ending in a call (a
# shadow-stack push, XB_OPT_RSTACK) emitted into a code window too small for it returned XB_BAD instead of XB_FULL (the
# full buffer froze the write position, then rs_landing's layout check failed); rt stops the guest on XB_BAD. A synthetic
# block of the same shape (big frame, pc-relative load, sp-relative stores, a call at the end): every smaller window must
# be XB_FULL. Emitter options: the phone's (0x1bff: guest view, epoch, chain, IC, compact, flags, literal, checks, rstack,
# trace, svc fast, call traces) and the same for a relocatable unit (0x1fdf)
SMALL_WINDOW_BLOCK = (
    'b5f0',         # push {r4-r7, lr}
    'b0ff',         # sub sp, #0x1fc
    'b094',         # sub sp, #0x50
    '0004',         # movs r4, r0
    '4903',         # ldr r1, [pc, #12]
    'ab40',         # add r3, sp, #0x100
    '6498',         # str r0, [r3, #0x48]
    '9101',         # str r1, [sp, #4]
    '0030',         # movs r0, r6
    'f000 f804',    # bl +8 (outside the bytes given: not inlined)
    'bf00 bf00',    # nop; nop (padding)
    '1234 5678',    # the literal
)


def run_blocks(code, base, leaders, opts, env_extra=None):
    """xj_harness --blocks over `code` at `base`: {key: value}, stderr"""
    path = os.path.join(_tmp, 'blocks_%x.code' % base)
    with open(path, 'wb') as fh:
        fh.write(code)
    inp = 'M %x %d %s 0\n' % (base, len(code), path) + ''.join('L %x %d\n' % (a, t) for a, t in leaders)
    env = dict(os.environ, XJ_OPTS='%x' % opts, XJ_VERBOSE='1', **(env_extra or {}))
    p = subprocess.run([QEMU64, harness(), '--blocks'], input=inp, capture_output=True, text=True, timeout=600, env=env)
    if p.returncode != 0:
        raise AssertionError('xj_harness --blocks exit %d: %s' % (p.returncode, p.stderr[-500:]))
    return {k: int(v) for k, v in (ln.split() for ln in p.stdout.splitlines())}, p.stderr


@unittest.skipUnless(HAVE, 'needs qemu-aarch64')
class FullWindows(unittest.TestCase):
    def test_regression_small_window_is_full_not_bad(self):
        code = bytes.fromhex(''.join(h[2:] + h[:2] for w in SMALL_WINDOW_BLOCK for h in w.split()))
        base = 0x732df3d0
        for opts in (0x1bff, 0x1fdf, 0x1bff & ~0x100, 0x3ff):
            r, err = run_blocks(code, base, [(base, 1)], opts, {'XJ_SWEEP': '1', 'XJ_RTAVAIL': '1'})
            self.assertEqual((r['blocks'], r['emit_failed'], r['window_bad']), (1, 0, 0), (hex(opts), err))
            self.assertGreaterEqual(r['guest_insns'], 10, hex(opts))

    def test_synthetic_mix_every_window(self):
        """the size test's synthetic Thumb mix (calls, returns, pc/sp-relative accesses) under the phone's options: no
        refusal in any window"""
        import xlat_a64_size_test as S
        (base, path, lead), = S.workload_synth()
        with open(path, 'rb') as fh:
            code = fh.read()
        for opts in (0x1bff, 0x1fdf, 0x3bff):
            r, err = run_blocks(code, base, lead, opts, {'XJ_SWEEP': '1'})
            self.assertEqual((r['emit_failed'], r['window_bad']), (0, 0), (hex(opts), err))
            self.assertEqual(r['blocks'], len(lead), hex(opts))


@unittest.skipUnless(HAVE_CENSUS, 'needs the 808 census')
class Expansion(unittest.TestCase):
    """host instructions per guest instruction over the 808's reached encodings (one instruction per block; the
    block's own fall-through exit is subtracted); every lifted encoding must emit"""

    def test_expansion(self):
        pool = xt.census_pool()
        rnd = random.Random(4)
        full = bool(os.environ.get('XJ_FULL'))
        encs = [e for lst in pool.values() for e in (lst if full else rnd.sample(lst, min(150, len(lst))))]
        inp = ''.join('%s %s\n' % (i, b.hex()) for i, b in encs)
        p = subprocess.run([QEMU64, harness(), '--expansion'], input=inp, capture_output=True, text=True, timeout=3600)
        self.assertEqual(p.returncode, 0, p.stderr[-500:])
        rows = [ln.split() for ln in p.stdout.splitlines()]
        self.assertEqual(len(rows), len(encs))
        # the cost of a block's constant fall-through exit (movz/movk w1 + stop check + dispatch); measured on a nop
        q = subprocess.run([QEMU64, harness(), '--expansion'], input='A 00f020e3\n', capture_output=True, text=True)
        exit_cost = int(q.stdout.split()[2])
        bad = [r for r in rows if r[4] == '1' and r[1] != '1']
        self.assertEqual(bad[:10], [], '%d lifted encodings did not emit' % len(bad))
        per_op = collections.defaultdict(list)
        for r in rows:
            if r[1] == '1':
                per_op[r[0]].append(int(r[2]))
        n = sum(len(v) for v in per_op.values())
        # an instruction that ends the block itself (branch, svc, fault) owns its exit; others carry the fall-through
        tot = sum(sum(v) for v in per_op.values())
        avg = tot / n - exit_cost
        _state['expansion'] = (avg, n, exit_cost)
        if os.environ.get('XJ_REPORT'):
            print('\nexpansion over %d encodings: %.2f host instructions per guest instruction (exit %d subtracted)' %
                  (n, avg, exit_cost))
            for op, v in sorted(per_op.items(), key=lambda kv: -sum(kv[1]) / len(kv[1]))[:40]:
                print('  %-10s %5d enc  %.1f' % (op, len(v), sum(v) / len(v) - exit_cost))


if __name__ == '__main__':
    unittest.main()

#!/usr/bin/env python3
"""tools/xlat/fuzz/xfuzz.py, the translator fuzzer's machinery: deterministic generation from a seed, the block
generator's NOP rules, deduplication and the per-signature limit, the output cap and the time limit (the driver stops,
writes its summary, the workers stop), a restarted worker keeping its counts, the runtime mode's configurations being
ones the runtime accepts, the atomic mode passing on the current translator, the store mode's damage mutations."""
import collections
import json
import os
import random
import shutil
import signal
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'xlat', 'fuzz'))
import xfuzz as X  # noqa: E402

XFUZZ = os.path.join(ROOT, 'tools', 'xlat', 'fuzz', 'xfuzz.py')
HAVE_CENSUS = os.path.exists(X.xt.census_path())
HAVE_RUNNERS = X.xt.HAVE_ORACLE and X.xj.HAVE and X.rt.HAVE
_tmp = tempfile.mkdtemp(prefix='xfuzz_test_', dir=os.path.join(ROOT, 'build'))


def tearDownModule():
    shutil.rmtree(_tmp, True)


def run_fuzzer(name, *extra, timeout=600):
    out = os.path.join(_tmp, name)
    shutil.rmtree(out, True)
    p = subprocess.run([sys.executable, XFUZZ, 'run', '--out', out, '--seed', '5'] + list(extra),
                       capture_output=True, text=True, timeout=timeout)
    return out, p


class Generation(unittest.TestCase):
    def test_regression_exclusive_size_paired_in_order(self):
        """night3 oracle-8b5dd2359f4f: LDREXD, STREXB, LDREXB in one block. qemu failed the STREXB (another size than
        the LDREXD's), our model stored; the excuse compared the block's size sets ({8, 1} covers {1}) and missed it.
        Each STREX is now paired with the nearest LDREX before it"""
        sz = {'LDREX': 4, 'LDREXB': 1, 'LDREXH': 2, 'LDREXD': 8, 'STREX': 4, 'STREXB': 1, 'STREXH': 2, 'STREXD': 8}
        ops = lambda *o: [{'op': x} for x in o]
        self.assertTrue(X.exclusive_size_mismatch(ops('LDREXD', 'STREXB', 'LDREXB', 'SHASX'), sz))
        self.assertTrue(X.exclusive_size_mismatch(ops('LDREXD', 'STREXB'), sz))
        self.assertFalse(X.exclusive_size_mismatch(ops('LDREXB', 'STREXB', 'LDREXD', 'STREXD'), sz))
        self.assertFalse(X.exclusive_size_mismatch(ops('STREXB', 'LDREX'), sz))     # no load before it
        self.assertTrue(X.exclusive_size_mismatch(ops('LDREXB', 'LDREXH', 'STREXB'), sz))  # the nearest load counts

    @unittest.skipUnless(HAVE_CENSUS, 'needs the 808 census')
    def test_generators_deterministic(self):
        """a seed gives the same cases (a finding's seed replays its batch)"""
        pools = X.Pools()
        for gen in (X.gen_insn, X.gen_block):
            a = [it.case.pack() for it in gen(pools, random.Random(77), 40)]
            b = [it.case.pack() for it in gen(pools, random.Random(77), 40)]
            c = [it.case.pack() for it in gen(pools, random.Random(78), 40)]
            self.assertTrue(a)
            self.assertEqual(a, b, gen.__name__)
            self.assertNotEqual(a, c, gen.__name__)

    def test_block_unsafe(self):
        """what a block turns into a NOP: stores with base pc, data ops reading pc, state-switching branches"""
        def dec(isa, asm):
            return X.xt.decode([(isa, X.xt.assemble(isa, asm)[:4 if isa == 'A' else 2], 0x30001000)])[0]
        self.assertTrue(X.block_unsafe(dec('A', 'str r0, [pc, #4]')))
        self.assertTrue(X.block_unsafe(dec('A', 'add r0, pc, #4')))
        self.assertTrue(X.block_unsafe(dec('T', 'bx pc')))
        self.assertTrue(X.block_unsafe(dec('A', 'stmia pc, {r0, r1}')))
        self.assertFalse(X.block_unsafe(dec('A', 'ldr r0, [pc, #4]')))       # a literal load stays
        self.assertFalse(X.block_unsafe(dec('A', 'bx r1')))                  # its register gets a landing
        self.assertFalse(X.block_unsafe(dec('A', 'add r0, r1, r2')))
        self.assertFalse(X.block_unsafe(dec('A', 'beq 0x30001010')))

    def test_rt_configs_accepted(self):
        """every random runtime configuration is one the runtime accepts (a refused one compares nothing)"""
        if not X.rt.HAVE:
            self.skipTest('needs the rt toolchain')
        rnd = random.Random(9)
        for _ in range(25):
            cfg = X.rt_cfg(rnd)
            rc, res, tail = X.rt_run('BASIC', cfg)
            self.assertEqual(rc, 0, '%s: %s' % (cfg, tail[-300:]))
            self.assertEqual(len(res['out']), 6, cfg)


class Store(unittest.TestCase):
    def test_regression_findings_in_one_millisecond_not_overwritten(self):
        """at most --keep examples per signature; every byte written counted (the output cap). Broke: two findings in one
        millisecond got one file name, the second overwrote the first, the keep limit never held"""
        d = os.path.join(_tmp, 'store')
        shutil.rmtree(d, True)
        st = X.Store(d, 2, 0)
        written = [st.add('sig-a', {'n': i}) for i in range(5)] + [st.add('sig-b', {'n': 9})]
        self.assertEqual(written, [True, True, False, False, False, True])
        self.assertEqual(len(os.listdir(os.path.join(d, 'findings', 'sig-a'))), 2)
        self.assertEqual(st.sigs['sig-a'], 5)
        on_disk = sum(os.path.getsize(os.path.join(dp, f)) for dp, _, fs in os.walk(d) for f in fs)
        self.assertEqual(st.bytes, on_disk)

    def test_regression_forged_records_not_a_finding(self):
        """mode store damages units only: a forged record (header changed, checksum valid) is out of scope (plan.md 6
        "Trust"), its first finding was a well-formed forgery the runtime trusted by design"""
        self.assertNotIn('forge', X.MUTATIONS)
        self.assertEqual(set(X.MUTATIONS), {'flip', 'trunc', 'garbage', 'dup', 'swap', 'zero'})

    @unittest.skipUnless(X.rt.HAVE, 'needs the rt toolchain')
    def test_damage_mutations_change_the_files(self):
        """every damage mutation changes the unit files (a mutation that changed nothing would compare nothing). Broke:
        swap with one unit file changed nothing"""
        d = os.path.join(_tmp, 'damage')
        rnd = random.Random(4)
        kinds = collections.Counter()
        for _ in range(30):
            shutil.rmtree(d, True)
            os.makedirs(d)
            rc, _, tail = X.rt_run('BASIC', {'rocode': 1}, d)
            self.assertEqual(rc, 0, tail)
            files = X.unit_files(d)
            before = {f: open(f, 'rb').read() for f in files}
            kind, desc, loose = X.mutate(rnd, files)
            kinds[kind] += 1
            self.assertFalse(loose)
            after = {f: open(f, 'rb').read() for f in files}
            if before == after:
                # dup / zero may land on bytes that already match (rare); every other kind must change the files
                self.assertIn(kind, ('dup', 'zero'), desc)
                kinds['unchanged'] += 1
        self.assertGreaterEqual(len(kinds), 5, kinds)
        self.assertLessEqual(kinds['unchanged'], 3, kinds)


@unittest.skipUnless(HAVE_RUNNERS and HAVE_CENSUS, 'needs the runners and the 808 census')
class Native(unittest.TestCase):
    """xfz.c, the native core of modes insn and block"""

    @classmethod
    def setUpClass(cls):
        d = os.path.join(_tmp, 'native')
        cls.tools = X.build_tools(os.path.join(d, 'bin'))
        cls.pools = os.path.join(d, 'pools.bin')
        X.write_pools(cls.pools, X.Pools())
        X.use_tools(cls.tools)

    def xfz(self, **env):
        old = {k: os.environ.get(k) for k in env}
        os.environ.update(env)
        try:
            z = X.Xfz(self.tools, self.pools)
            z.start()
        finally:
            for k, v in old.items():
                if v is None:
                    os.environ.pop(k, None)
                else:
                    os.environ[k] = v
        self.addCleanup(z.stop)
        return z

    def test_deterministic(self):
        """a (mode, seed, n) always gives the same cases: a finding's batch can be generated again"""
        z = self.xfz()
        for mode in ('insn', 'block'):
            a, b, c = z.gen(mode, 41, 80), z.gen(mode, 41, 80), z.gen(mode, 42, 80)
            self.assertTrue(a)
            self.assertEqual(a, b)
            self.assertNotEqual(a, c)

    def test_follows_the_generator_rules(self):
        """the C generator keeps xfuzz.py's rules: what runs natively, what a block turns into NOPs, the oracle flag"""
        z = self.xfz()
        seen = collections.Counter()
        for seed in range(6):
            for it in X.items_from_cases(z.gen('insn', seed, 300), 'insn'):
                self.assertEqual(len(it.decs), 1)
                d = it.decs[0]
                self.assertEqual(d['status'], 'OK')
                self.assertNotEqual(d['op'], 'SVC')
                self.assertNotEqual(d['form'], 'thumb.blx_suffix_odd')
                self.assertEqual(it.oracle, not X.fpa_space(d) and not X.semihosting(d))
                if d['op'] in ('BL_SUFFIX', 'BLX_SUFFIX'):
                    # regression: the branch lands on a landing address in the filler, never on the case's own code
                    t = (it.case.regs[14] + d['imm']) & 0xffffffff
                    t = t & ~3 if d['op'] == 'BLX_SUFFIX' else t
                    base = 0x30100000 if d['op'] == 'BL_SUFFIX' else 0x30000000
                    self.assertTrue(base + 0x400 <= t < base + 0x1000, hex(t))
                    seen['suffix'] += 1
                self.assertTrue(0x30001000 <= it.case.code_addr < 0x30003000 or
                                0x30101000 <= it.case.code_addr < 0x30103000, hex(it.case.code_addr))
                seen[d['op']] += 1
            for it in X.items_from_cases(z.gen('block', seed, 300), 'block'):
                self.assertTrue(it.decs)
                self.assertLessEqual(len(it.case.code), 64)
                svc = False
                for d in it.decs:
                    svc |= d['op'] == 'SVC'
                    self.assertFalse(X.block_unsafe(d), d)
                    self.assertTrue(d['op'] == 'SVC' or X.oracle_safe(d, 0, d['size']), d)
                self.assertEqual(it.oracle, not svc)
        self.assertGreater(len(seen), 100)        # the census classes, not a few ops
        self.assertGreater(seen['suffix'], 0)

    def test_matches_the_python_path(self):
        """the same cases through xfz (persistent runners, C comparisons) and through the one-shot runners with
        Python's comparisons give the same findings, the same counts, and Python agrees with every candidate"""
        z = self.xfz()
        for mode, seed, opts in (('insn', 11, 0x1ff), ('block', 12, 0x17f), ('block', 13, 0x80)):
            c, cands, crashes, err = z.batch(mode, seed, 200, opts, False)
            self.assertIsNone(err)
            self.assertEqual(crashes, [])
            items = X.items_from_cases(z.gen(mode, seed, 200), mode)
            found, st = X.check_items(items, opts, False)
            st_c = collections.Counter()
            found_c = X.xfz_check(cands, mode, st_c, lambda *a: self.fail('xfz and Python disagree: %s' % (a[:2],)))
            self.assertEqual(sorted((p, i) for p, i, _, _ in found), sorted((p, i) for p, i, _, _ in found_c))
            self.assertEqual(st['jit_runaway'], c['jit_runaway'])
            self.assertEqual(st['oracle_compared'], c['oracle_compared'])
            self.assertEqual(st['evalhost_excused'], c['evalhost_excused'])
            self.assertEqual(st['excused'], c['excused'] + st_c['excused'])

    def test_runner_crash_located_and_batch_goes_on(self):
        """a runner that dies on a case: xfz names that case, starts the runner again and compares the rest of the
        batch (before: the whole batch thrown away, the case found by bisecting with a dozen fresh runs)"""
        for who, code in (('jit', 2), ('oracle', 7)):
            z = self.xfz(XFZ_TEST_CRASH='%s:5' % who)
            for seed in (21, 22):
                c, cands, crashes, err = z.batch('insn', seed, 100, 0x1ff, False)
                self.assertIsNone(err)
                self.assertEqual(crashes, [(who, code, 5)])
                n_orc = sum(1 for _, f in z.gen('insn', seed, 100) if f)
                if who == 'jit':
                    self.assertEqual(c['jit_compared'], c['cases'] - 1)
                    self.assertEqual(c['oracle_compared'], n_orc)
                else:
                    self.assertEqual(c['jit_compared'], c['cases'])
                    self.assertEqual(c['oracle_compared'], n_orc - 1)

    def test_regression_qemu_abort_message_kept(self):
        """a runner's stderr keeps its start: qemu-arm says "qemu: unhandled CPU exception" there and dumps registers
        and maps after it; only the end was kept, so its own aborts (a jump to its fake vector page) were recorded as
        oracle crashes"""
        big = b'qemu: unhandled CPU exception 0x9 - aborting\n' + b'R00=00000000\n' * 200 + b'31000000-31001000 rwxp\n'
        t = X.err_text(big)
        self.assertTrue(t.startswith('qemu: unhandled CPU exception'))
        self.assertIn('31000000-31001000', t)
        self.assertLess(len(t), 900)
        self.assertEqual(X.err_text(b'short'), 'short')

    def test_regression_oracle_environment_not_compared(self):
        """qemu-arm is no ARM1176 for the FPA space (it emulates the FPA with per-process state: one case's FPA load
        changed whether a later case trapped) nor for HLT #0x3c / #0xf000 (semihosting: it aborts); such cases are
        compared jit vs eval only, such block instructions become NOPs"""
        def dec(isa, w):
            return X.xt.decode([(isa, w.to_bytes(4 if isa == 'A' else 2, 'little'), 0x30001000)])[0]
        self.assertTrue(X.fpa_space(dec('A', 0xec717261)))       # LFM (cp2)
        self.assertTrue(X.fpa_space(dec('A', 0x4c89b182)))       # conditional LDC cp1
        self.assertFalse(X.fpa_space(dec('A', 0xeeb00a40)))      # VFP (cp10)
        self.assertFalse(X.fpa_space(dec('A', 0xefaa51d6)))      # SVC: cp field 1 by chance, never traps
        self.assertTrue(X.semihosting(dec('T', 0xbabc)))
        self.assertFalse(X.semihosting(dec('T', 0xbabd)))
        self.assertTrue(X.semihosting(dec('A', 0xe10f0070)))
        self.assertFalse(X.semihosting(dec('A', 0xe10f0071)))
        z = self.xfz()
        for seed in range(8):
            for it in X.items_from_cases(z.gen('block', seed, 300), 'block'):
                self.assertFalse(any(X.fpa_space(d) or X.semihosting(d) for d in it.decs))

    def test_regression_oracle_exit_0_is_its_environment(self):
        """night3 crash-oracle-0320e77c96e3: a conditional UNDEFINED (CDP p11, GT false) qemu skips and the evaluator
        traps, then BXJ sp (0xffff) into the oracle's own image, which exited 0 mid-batch: oracle environment, like exit
        9, never a finding"""
        regs = [0x6f, 0x9, 0x31000f64, 0x31000fbc, 0x31000ea4, 0x64, 0x8f, 0x31000d68, 0x31000c20, 0x5317bb8d,
                0x31000ffe, 0x31000e62, 0x31000d10, 0xffff, 0xffff]
        code = bytes.fromhex('0000a0e16cbbb1ce2dff2fe1b0c091e10000a0e1f000f0e7')
        case = X.xt.Case('A', code, 0x3000164c, regs, 0x48050000, 0, (0, 0), [0] * 16, bytes(1024))
        with self.assertRaises(X.RunError) as e:
            X.run_oracle([case])
        self.assertEqual(e.exception.code, 9)     # 0 before the in-case state (xt_oracle.c g_state): still excused

        class NoStore:
            def add(self, sig, rec):
                raise AssertionError('stored ' + sig)
        it = X.items_from_cases([(case.pack(), True)], 'block')[0]
        for code in (0, 9):
            stats = collections.Counter()
            X.crash_record(NoStore(), stats, 'oracle', X.RunError('oracle', code, ''), it, 'alone', 0, False, 1,
                           'block')
            self.assertEqual(stats['oracle_env_crash'], 1)

    def test_regression_case_fork_does_not_desync_the_oracle(self):
        """night3 worker 2: a block case's STRB turned the Thumb filler's 0xdede into svc, r7 = 2: fork. The child read
        the next cases from the oracle's stdin and both wrote results: ~800 garbage oracle mismatches over the next
        batches. The oracle now kills a case's children and dies 9 (its environment), a forked child never writes, and
        every result carries its sequence number (checked by xfz and run_oracle)"""
        regs = [0x31000d48, 0x3010086b, 0xcb753fa5, 0x20000000, 0x9a6ac442, 0x31000df4, 0x31000ffe, 0x2, 0x8000,
                0x31000db0, 0x31000cdf, 0xfe, 0x27, 0xe9, 0xca660ff3]
        code = bytes.fromhex('5767e0e34b195bcb52800ec187170cd15722e8e64ca5e1e5158588e7cb0bf7ee11ff2fd10c9617e2f000f0e7')
        fork = X.xt.Case('A', code, 0x3000190c, regs, 0xd8010000, 0, (0, 0), [0] * 16, bytes(1024))
        with self.assertRaises(X.RunError) as e:
            X.run_oracle([fork])
        self.assertEqual(e.exception.code, 9)
        z = self.xfz()
        cnt, cands, crashes, err = z.batch('block', 5490720888504, 200, 0x1ff, False)
        self.assertIn(('oracle', 9, 136), crashes)
        cnt, cands, crashes, err = z.batch('insn', 5490721412149, 200, 0x17f, False)
        self.assertLess(sum(1 for c in cands if c[0] == 'oracle'), 20)     # 5 alone; 150+ after the fork
        ok = X.run_oracle([X.xt.Case('A', bytes.fromhex('0000a0e1f000f0e7'), 0x30001000, [0] * 15, 0, 0, (0, 0),
                                     [0] * 16, bytes(1024))] * 3)
        self.assertEqual([r[X.ORACLE_SEQ] for r in ok], [0, 1, 2])
        z.stop()
        # no fork outlives its oracle (night5 left two spinning for an hour: the oracle leads its process group,
        # xfz kills the group, die() sends the forks SIGUSR1)
        oracle = self.tools['oracle']
        left = []
        for pid in os.listdir('/proc'):
            if pid.isdigit():
                try:
                    with open('/proc/%s/cmdline' % pid, 'rb') as fh:
                        if oracle.encode() in fh.read():
                            left.append(pid)
                except OSError:
                    pass
        self.assertEqual(left, [])

    def test_regression_case_in_oracle_setup_is_environment(self):
        """night4 crash-oracle-918d008cac6c: a block's computed branch reached the oracle's start-up code, whose mapfix
        died 3 (a harness failure code, filed as a finding). Any die() while a case runs is now 9, the environment"""
        regs = [0x5b37ca9f, 0x4e, 0x2f, 0xbe618a70, 0x31000e5f, 0x0, 0xe2, 0x31000e80, 0x56, 0x31000fcc, 0x30000928,
                0x31000dd0, 0x7eb5a0b8, 0x31000f20, 0xe4384b62]
        code = bytes.fromhex('0000a0e1078a2fee800a82ee070226e0a726d2e0840463e101005411b66b7f3040f686e01ffeffeadc12d0e1'
                             '0100c011700f50e611b365e02aff2f41f000f0e7')
        case = X.xt.Case('A', code, 0x30001668, regs, 0x70060000, 0, (0, 0), [0] * 16, bytes(1024))
        with self.assertRaises(X.RunError) as e:
            X.run_oracle([case])
        self.assertEqual(e.exception.code, 9)

    def test_regression_store_into_own_code_excused(self):
        """night4 oracle-681c0f58c024: str r5, [pc, #-4] stores over the trap word after it; qemu ran the new word, our
        lifted block the old one (no IMB: either may run). Excused as a store into the case's own instruction stream;
        a pc-relative store elsewhere still compared"""
        def item(word, addr=0x30001ce8):
            case = X.xt.Case('A', bytes.fromhex(word) + bytes.fromhex('f000f0e7'), addr, [0] * 5 + [0x12345678] +
                             [0] * 9, 0, 0, (0, 0), [0] * 16, bytes(1024))
            return X.items_from_cases([(case.pack(), True)], 'insn')[0]
        it = item('04500fe5')
        self.assertTrue(X.stores_own_code(it.decs[0], it.case))
        self.assertTrue(X.stores_own_code(item('08500fe5').decs[0], item('08500fe5').case))   # [pc, #-8]: itself
        self.assertFalse(X.stores_own_code(item('00500fe5').decs[0], item('00500fe5').case))  # [pc, #-0]: past the trap
        self.assertFalse(X.stores_own_code(item('10500fe5').decs[0], item('10500fe5').case))  # [pc, #-16]: before
        found, st = X.check_items([it], 2, False)
        self.assertFalse([f for f in found if f[0] == 'oracle' and f[3] is None])

    def test_regression_recheck_covers_crash_findings(self):
        """recheck skipped every crash finding (night4: 4 of them, all oracle environment on current code, were never
        rechecked). An environment crash on current code counts as excused"""
        regs = [0x5b37ca9f, 0x4e, 0x2f, 0xbe618a70, 0x31000e5f, 0x0, 0xe2, 0x31000e80, 0x56, 0x31000fcc, 0x30000928,
                0x31000dd0, 0x7eb5a0b8, 0x31000f20, 0xe4384b62]
        code = bytes.fromhex('0000a0e1078a2fee800a82ee070226e0a726d2e0840463e101005411b66b7f3040f686e01ffeffeadc12d0e1'
                             '0100c011700f50e611b365e02aff2f41f000f0e7')
        case = X.xt.Case('A', code, 0x30001668, regs, 0x70060000, 0, (0, 0), [0] * 16, bytes(1024))
        d = os.path.join(_tmp, 'recheck')
        os.makedirs(os.path.join(d, 'findings', 'crash-oracle-x'), exist_ok=True)
        with open(os.path.join(d, 'findings', 'crash-oracle-x', 'a.json'), 'w') as fh:
            json.dump({'kind': 'crash', 'pair': 'crash-oracle', 'mode': 'block', 'opts': '3ff', 'bump': False,
                       'ops': ['B'], 'exit': '3', 'case': case.pack().hex()}, fh)
        p = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'xlat', 'fuzz', 'xfuzz.py'), 'recheck', d],
                           capture_output=True, text=True, timeout=600)
        self.assertIn('0 still failing, 1 fixed or now excused', p.stdout, p.stdout + p.stderr)

    def test_regression_lone_vmsr_of_computed_value_excused(self):
        """night5 oracle-30fd23393570: a block holding only vmsr fpscr, sp (0x31000f60): qemu keeps 0x31000000 (no
        reserved or trap-enable bits), our model the written word. The excuse needed two instructions or more"""
        regs = [0] * 13 + [0x31000f60, 0]
        case = X.xt.Case('A', bytes.fromhex('10dae1eef000f0e7'), 0x30001810, regs, 0, 0, (0, 0), [0] * 16,
                         bytes(1024))
        it = X.items_from_cases([(case.pack(), True)], 'block')[0]
        n, e = X.run_oracle([case])[0], X.run_eval_pc([case])[0]
        df = X.xt.differences(n, e)
        self.assertEqual([k for k, *_ in df], ['fpscr'])
        self.assertTrue(X.block_excuse(it.decs, case, df, n, e, True))
        self.assertFalse(X.block_excuse(it.decs, case, df, n, e, False))     # insn mode stays compared

    def test_regression_case_jump_into_die_is_environment(self):
        """night5 crash-oracle-cfb6783df16d: a Thumb block's computed branch landed in the middle of the oracle's die(),
        past its in-case check: "die 3" written from the case's stack (on another run: exit 86, straight onto the exit
        call). Any oracle exit located at one case is the environment; exit 7 (bad case magic) stays a crash"""
        it = X.items_from_cases([(X.xt.Case('A', bytes.fromhex('0000a0e1f000f0e7'), 0x30001000, [0] * 15, 0, 0,
                                             (0, 0), [0] * 16, bytes(1024)).pack(), True)], 'insn')[0]
        for code in (3, 86, 0, 9, 'desync'):
            self.assertTrue(X.crash_env('oracle', X.RunError('oracle', code, ''), it), code)
        for code in (7, -11, -6, 'timeout'):
            self.assertFalse(X.crash_env('oracle', X.RunError('oracle', code, ''), it), code)
        self.assertFalse(X.crash_env('jit', X.RunError('jit', 3, ''), it))

    def test_regression_case_sp_inside_oracle_signal_stack(self):
        """night5, 26 "uncaught target signal 11" signatures: a case whose sp ended inside the oracle's sigaltstack
        (pkhbt sp, r9, r7, lsl #9 -> 0x11367) made qemu put the signal frame just below it, in the read-only image near
        the stack's bottom: frame set-up failed, the oracle died. sp swept over the oracle's data: every case traps
        normally (the stack has a writable pad below it)"""
        sps = [base + off for base in range(0x10000, 0x23000, 0x1000) for off in (0, 0x10, 0x40, 0x367, 0x800)]
        cases = [X.xt.Case('A', bytes.fromhex('f000f0e7'), 0x30001000, [0] * 13 + [sp, 0], 0, 0, (0, 0), [0] * 16,
                           bytes(1024)) for sp in sps]
        res = X.run_oracle(cases)
        self.assertEqual([X.xt.res_dict(r)['kind'] for r in res], ['SIGILL'] * len(sps))
        self.assertEqual([X.xt.res_dict(r)['r'][13] for r in res], sps)
        regs = [0x511af68d, 0x930140b8, 0x838e11b7, 0x81abfd22, 0x31000d7c, 0x5, 0x50b21b95, 0x80, 0x89, 0x5c741367,
                0xe3487561, 0xeb, 0x2, 0x31000f08, 0x78]
        night5 = X.xt.Case('A', bytes.fromhex('a726d2e097d489e6b8dbffecf000f0e7'), 0x30001598, regs, 0xd00c0000,
                           0x51800002, (0, 0), [0] * 16, bytes(1024))
        self.assertEqual(X.xt.res_dict(X.run_oracle([night5])[0])['r'][13], 0x11367)

    def test_regression_lone_bl_suffix_odd_lr_any_distance(self):
        """night7 oracle-9b9b3bafe119: BL +0 (LR = next | 1), two NOPs, a lone BL suffix (f801): qemu took LR's odd
        bit to ARM state and faulted 4 bytes away, our model stays in Thumb (PC = LR + offset). The excuse allowed only
        2 bytes"""
        case = X.xt.Case('T', bytes.fromhex('00f000f8c046c04601f8c046dede'), 0x30101aee, [0] * 15, 0x40030000, 0,
                         (0, 0), [0] * 16, bytes(1024))
        it = X.items_from_cases([(case.pack(), True)], 'block')[0]
        n, e = X.run_oracle([case])[0], X.run_eval_pc([case])[0]
        df = X.xt.differences(n, e)
        self.assertTrue(df)
        self.assertEqual(X.block_excuse(it.decs, case, df, n, e, True), 'lone BL suffix run with an odd LR')

    def test_regression_trace_runs_stale_data_code(self):
        """night2 jit-751c80d7f3ea: a computed branch into the scratch page's data, whose STMIB wrote over the next
        words. With XB_OPT_TRACE the trace had lifted the old words (a BL out, then SIGSEGV), the evaluator's next block
        read the new ones (SIGILL in the scratch page): self-modifying code without an IMB, either may run. Not a
        jit finding when one side ended in the scratch page and the case wrote its memory"""
        regs = [0, 0, 0, 0x20000000, 0x67, 0x31000c1c, 0x31000f3c, 0xa09f5a93, 0x8e8c510a, 0x1a, 0xffff, 0xa6,
                0xcdfbc576, 0x31000f40, 0x1d5c21e6]
        mem = bytearray(1024)
        mem[0x1c:0x20] = bytes.fromhex('31183a98')
        mem[0x340:0x368] = bytes.fromhex('77041030350410304ebb86b962722f084b05103079526de4456af0bb733cb132'
                                         '75091030e1b313d2')
        code = bytes.fromhex('0000a0e10000a0e10000a0e10530d7e00000a0e14bf68de0f000f0e7')
        case = X.xt.Case('A', code, 0x300017ec, regs, 0x680b0000, 0x90c0009c, (0, 0), [0] * 16, bytes(mem))
        r = X.run_jit([case], 0x200, False)[0]       # XB_OPT_TRACE
        self.assertTrue(X.jit_diffs(r))               # the runs differ (stale vs new code)
        self.assertIsNone(X.jit_diffs(r, case))
        self.assertTrue(r[2][9] and r[3][9])          # both ran blocks from the scratch page (xj_extra data_blocks)
        r = X.run_jit([case], 0, False)[0]            # without the trace both read the new words
        self.assertFalse(X.jit_diffs(r))

    def test_regression_trace_runs_stale_data_code_leaving_the_page(self):
        """night2 jit-79a78ff6e24d: BLX sp into the scratch page's data as ARM, whose STRD wrote over the next two
        words; the trace ran the old ones, the evaluator the new ones (an SMLA, a STRH into the case memory), then both
        left through the same BL: no side ended in the scratch page, the harness's data_blocks count tells"""
        regs = [0x31000f84, 0x31000fb4, 0, 0, 0, 0, 0, 0, 0x76794e99, 0x31000fb4, 0x31000cbc, 0x31000cdc, 0x31000cac,
                0x31000f70, 0x20]
        mem = bytearray(1024)
        mem[0x370:0x3a0] = bytes.fromhex('19d21dc6dad99eabf40900304a566ae41b07103027602a7bcfbc7f708504103016ebe161'
                                         'e26f799b66d78a60b1509560')
        case = X.xt.Case('T', bytes.fromhex('c046e847dededede'), 0x30101986, regs, 0x18050000, 0xd380001a, (0, 0),
                         [0] * 16, bytes(mem))
        r = X.run_jit([case], 0x200, False)[0]       # XB_OPT_TRACE
        self.assertTrue(X.jit_diffs(r))
        self.assertFalse(X.in_scratch(X.xt.res_dict(r[0])['pc']) or X.in_scratch(X.xt.res_dict(r[1])['pc']))
        self.assertIsNone(X.jit_diffs(r, case))


@unittest.skipUnless(HAVE_RUNNERS, 'needs the oracle, the arm64 harness and the rt harness')
class Driver(unittest.TestCase):
    def test_output_cap_stops_the_run(self):
        """--max-out: the driver stops when the workers have written that much, writes its summary, the workers stop"""
        out, p = run_fuzzer('cap', '--modes', 'canary=1', '-j', '2', '--max-out', '60K', '--time', '240s',
                            '--batch', '1')
        self.assertEqual(p.returncode, 0, p.stdout[-1500:] + p.stderr[-1500:])
        summ = json.load(open(os.path.join(out, 'summary.json')))
        self.assertTrue(summ['reason'].startswith('output cap'), summ['reason'])
        self.assertGreaterEqual(summ['bytes_written'], 60 * 1024)
        self.assertEqual(set(summ['workers'].values()), {'stopped'})
        self.assertIn('stopped (output cap', open(os.path.join(out, 'summary.txt')).read())

    def test_time_limit_and_real_modes(self):
        """--time with every real mode: it stops on time, every mode ran, no internal error"""
        out, p = run_fuzzer('time', '--modes', 'insn=1,block=1,atomic=1,rt=1,store=1', '-j', '3', '--time', '45s',
                            '--batch', '60')
        self.assertEqual(p.returncode, 0, p.stdout[-1500:] + p.stderr[-1500:])
        summ = json.load(open(os.path.join(out, 'summary.json')))
        self.assertEqual(summ['reason'], 'time limit')
        st = summ['stats']
        self.assertEqual(st.get('internal_errors', 0), 0, st)
        for m in ('insn', 'block', 'atomic', 'rt', 'store'):
            self.assertGreater(st.get('cases_' + m, 0), 0, (m, st))

    def test_restarted_worker_keeps_counts(self):
        """a worker started again on the same output directory goes on from the counts it left (the cap counts every
        byte written, not only the last incarnation's)"""
        out = os.path.join(_tmp, 'restart')
        shutil.rmtree(out, True)
        os.makedirs(os.path.join(out, 'workers'))
        tools = X.build_tools(os.path.join(out, 'bin'))
        json.dump(tools, open(os.path.join(out, 'tools.json'), 'w'))
        json.dump({'modes': {'canary': 1.0}}, open(os.path.join(out, 'run.json'), 'w'))
        json.dump({'state': 'stopped', 'batch': 7, 'stats': {'cases': 7}, 'bytes': 12345, 'sigs': {'canary-1': 3},
                   'time': 0}, open(os.path.join(out, 'workers', '0.json'), 'w'))
        w = subprocess.Popen([sys.executable, XFUZZ, 'worker', '--out', out, '--worker', '0', '--seed', '1',
                              '--batch', '1'])
        import time
        time.sleep(15)
        w.terminate()
        w.wait(timeout=60)
        rec = json.load(open(os.path.join(out, 'workers', '0.json')))
        self.assertGreater(rec['bytes'], 12345)
        self.assertGreater(rec['stats']['cases'], 7)
        self.assertEqual(rec['stats']['restarts'], 1)
        self.assertGreaterEqual(rec['sigs']['canary-1'], 3)


if __name__ == '__main__':
    unittest.main()

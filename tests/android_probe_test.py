#!/usr/bin/env python3
"""android-app M0: the M1 probe's line parser and the end-of-process explanation (tools/hosted/android/probe.py; the
lines come from src/hosted/nucleus/nu_probe.c and tests/kn_efile.cpp). The app's Kotlin copy is checked against the
same cases by tests/android_hosted_app_test.py.
  python3 tests/android_probe_test.py
"""
import os
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'hosted', 'android'))
import probe  # noqa: E402

# a real preflight + boot (htest VM, 2026-12-02), shortened
SAMPLE = """\
PROBE 1 start ok pagesz=4096 hwcap=0x119ffb hwcap2=0x0 uid=0 release=6.18.63 machine=aarch64 min_addr=4096
PROBE 1 host ok
PROBE 2 lowmap info line=00008000-00009000_r--p_00000000_00:00_0
PROBE 2 maps info lines=6 below_4g=1
PROBE 2 reserve ok lo=0x1000 view=0xfffe00000000
PROBE 3 memfd ok addr=0x3e000000 view=0xfffe3e000000
PROBE 4 thread ok tid=49
PROBE 4 affinity ok cpu=0
PROBE 4 futex ok
PROBE 5 fault-signal ok addr=0x3e100000
PROBE 5 thread-signal ok
PROBE 6 jit-run ok
PROBE 6 unit-store ok via=memfd
PROBE 6 jit-chain ok
PROBE 7 image ok lo=0xd0000000 hi=0xd0a4d000 entry=0xd00ae17c
PROBE 7 boot ok ms=0
PROBE 7 process info name=efile.exe[100039e3]0001 ms=161
HOSTED: some serial log line in between
PROBE 7 process info name=EwSrv.exe[10003b20]0001 ms=10583
PROBE 7 wserv ok ms=10583
""".splitlines()


class Lines(unittest.TestCase):
    def test_parse(self):
        p = probe.parse_line('PROBE 2 reserve ok lo=0x1000 view=0xfffe00000000')
        self.assertEqual((p['step'], p['check'], p['status']), (2, 'reserve', 'ok'))
        self.assertEqual(p['kv'], {'lo': '0x1000', 'view': '0xfffe00000000'})

    def test_no_values(self):
        self.assertEqual(probe.parse_line('PROBE 1 host ok')['kv'], {})

    def test_value_with_equals_sign(self):
        self.assertEqual(probe.parse_line('PROBE 2 lowmap info line=a=b')['kv'], {'line': 'a=b'})

    def test_not_probe_lines(self):
        for s in ('', 'HOSTED: x', 'PROBE', 'PROBE x host ok', 'PROBE 1 host maybe', 'PROBE 1 host ok novalue',
                  'XPROBE 1 host ok', 'PROBE 1 host ok =v'):
            self.assertIsNone(probe.parse_line(s), s)

    def test_trailing_newline_and_cr(self):
        self.assertEqual(probe.parse_line('PROBE 4 futex ok\r\n')['check'], 'futex')


class Summary(unittest.TestCase):
    def test_full_boot(self):
        s = probe.summary(SAMPLE)
        self.assertIsNone(s['failure'])
        self.assertEqual(s['last_step'], 7)
        self.assertEqual(s['milestones']['wserv'], 10583)
        self.assertEqual(s['milestones']['efile.exe[100039e3]0001'], 161)
        self.assertEqual(s['lowmaps'], ['00008000-00009000_r--p_00000000_00:00_0'])
        self.assertEqual(s['start']['pagesz'], '4096')

    def test_first_failure_kept(self):
        s = probe.summary(['PROBE 1 start ok pagesz=16384', 'PROBE 1 host fail code=pagesize pagesz=0x4000',
                           'PROBE 6 probe fail code=jit'])
        self.assertEqual(s['failure'], (1, 'host', 'pagesize'))

    def test_failure_without_code(self):
        self.assertEqual(probe.summary(['PROBE 3 memfd fail'])['failure'], (3, 'memfd', '?'))

    def test_truncated_output(self):
        # the child died between steps: the last step tells where
        s = probe.summary(SAMPLE[:8])
        self.assertEqual((s['last_step'], s['failure']), (4, None))


class End(unittest.TestCase):
    def test_check_codes(self):
        base, codes, names = probe.check_codes()
        self.assertEqual(probe.explain_end(base + 1), ('nucleus-check', 'pagesize'))
        self.assertEqual(probe.explain_end(base + 8), ('nucleus-check', 'execmem'))
        self.assertEqual(probe.explain_end(base + len(names) - 1)[0], 'nucleus-check')
        self.assertEqual(probe.explain_end(base + len(names))[0], 'exit')	# past the table: a plain exit code

    def test_sigsys_names_the_sandbox(self):
        kind, text = probe.explain_end(signal=31)
        self.assertEqual(kind, 'signal')
        self.assertIn('seccomp', text)

    def test_other_ends(self):
        self.assertEqual(probe.explain_end(0)[0], 'ok')
        self.assertEqual(probe.explain_end(127)[0], 'nucleus')
        self.assertEqual(probe.explain_end(77)[0], 'no-rom')
        # S23 cold boot 2026-12-02 ended "exit code 3" after WSERV: hmodem.cpp's reset, said in words
        self.assertEqual(probe.explain_end(3)[0], 'reset')
        self.assertIn('killed', probe.explain_end(signal=9)[1])
        self.assertEqual(probe.explain_end(signal=11)[1], 'SIGSEGV')
        self.assertEqual(probe.explain_end(signal=64)[1], 'signal 64')


if __name__ == '__main__':
    unittest.main()

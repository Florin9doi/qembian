#!/usr/bin/env python3
"""android-app M0: the nucleus's host checks (src/hosted/nucleus/nu_check.c) and the probe/preflight mode
(nu_probe.c, nucleus.c --preflight, PROBE_FD).
  - nu_check.c alone, built for the PC through src/hosted/nucleus/tests/nu_check_harness.c: page size, CPU, auxv
  - the a64 kn_efile under qemu-aarch64 (built by tools/hosted/htest.py --arch a64 --rom nokia-808-rm807 --build-only
    kn_efile): --preflight passes every step and exits 0; a 16 KB page size (NUCLEUS_FAKE_PAGESZ) is refused with exit
    101, the message and the probe line; the nucleus without its image is refused with "image"
  python3 tests/nu_check_test.py
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'hosted', 'android'))
import probe  # noqa: E402

NUC = os.path.join(ROOT, 'src', 'hosted', 'nucleus')
QEMU64 = os.path.join(ROOT, 'build', 'hosted', 'qemu', 'build-user64', 'qemu-aarch64')
A64 = os.path.join(ROOT, 'build', 'hosted', 'htest', 'a64', 'nokia-808-rm807')
KN = os.path.join(A64, 't', 'kn_efile')
CC = shutil.which('cc') or shutil.which('gcc')
TMP = tempfile.mkdtemp(prefix='nu_check_test_')
HARNESS = os.path.join(TMP, 'nu_check_harness')


def setUpModule():
    subprocess.run([CC, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-I', NUC, '-o', HARNESS,
                    os.path.join(NUC, 'tests', 'nu_check_harness.c'), os.path.join(NUC, 'nu_check.c')], check=True)


def tearDownModule():
    shutil.rmtree(TMP, True)


def check(**aux):
    keys = {'pagesz': 6, 'uid': 11, 'hwcap': 16, 'hwcap2': 26}
    out = subprocess.run([HARNESS] + ['%d=%s' % (keys[k], v) for k, v in aux.items()], capture_output=True,
                         text=True, check=True).stdout
    return dict(x.split('=') for x in out.split())


FPSIMD = '0x3'


class HostCheck(unittest.TestCase):
    def test_4k_pages_pass(self):
        self.assertEqual(check(pagesz=4096, hwcap=FPSIMD)['name'], 'ok')

    def test_16k_pages_refused(self):
        r = check(pagesz=16384, hwcap=FPSIMD)
        self.assertEqual((r['name'], r['code']), ('pagesize', '1'))

    def test_64k_pages_refused(self):
        self.assertEqual(check(pagesz=65536, hwcap=FPSIMD)['name'], 'pagesize')

    def test_8k_pages_refused(self):
        # any size but 4096, not only the usual 16/64 KB
        self.assertEqual(check(pagesz=8192, hwcap=FPSIMD)['name'], 'pagesize')

    def test_no_pagesz_refused(self):
        self.assertEqual(check(hwcap=FPSIMD)['name'], 'no-pagesz')

    def test_no_simd_refused(self):
        self.assertEqual(check(pagesz=4096, hwcap='0x1')['name'], 'no-fp')
        self.assertEqual(check(pagesz=4096, hwcap='0x0')['name'], 'no-fp')

    def test_page_size_checked_before_cpu(self):
        # a 16 KB kernel without SIMD reports the page size (the first refusal, the more likely one on a phone)
        self.assertEqual(check(pagesz=16384, hwcap='0x0')['name'], 'pagesize')

    def test_auxv_fields(self):
        r = check(pagesz=4096, hwcap='0xb01feffffffb', uid=10234)
        self.assertEqual((r['pagesz'], r['hwcap'], r['uid']), ('4096', 'b01feffffffb', '10234'))

    def test_uid_absent(self):
        self.assertEqual(check(pagesz=4096, hwcap=FPSIMD)['uid'], '-1')

    def test_names_match_the_parser(self):
        out = subprocess.run([HARNESS, 'names'], capture_output=True, text=True, check=True).stdout.splitlines()
        base, codes, names = probe.check_codes()
        self.assertEqual(base, 100)
        self.assertEqual([ln.split(' ')[1] for ln in out[:-1]], names)
        self.assertEqual(out[-1].split(' ')[1], 'unknown')	# NU_CHECK_COUNT itself is out of range
        self.assertEqual(sorted(codes), list(range(len(names))))	# every code has a name, in order


@unittest.skipUnless(os.path.exists(QEMU64) and os.path.exists(KN), 'needs qemu-aarch64 and the a64 kn_efile')
class Preflight(unittest.TestCase):
    def run_kn(self, args, env=None, exe=KN):
        pr = os.path.join(TMP, 'probe.txt')
        with open(pr, 'w') as f:
            e = {'PATH': '/usr/bin:/bin', 'PROBE_FD': str(f.fileno())}	# an inherited fd, as the app passes its pipe
            e.update(env or {})
            r = subprocess.run([QEMU64, exe] + args, env=e, pass_fds=(f.fileno(),), capture_output=True, text=True,
                               timeout=60)
        with open(pr) as f:
            return r, f.read().splitlines()

    def test_preflight_passes_every_step(self):
        store = os.path.join(TMP, 'store')
        os.makedirs(store, exist_ok=True)
        r, lines = self.run_kn(['--preflight'], {'XLAT_STORE': store})
        self.assertEqual(r.returncode, 0, r.stderr)
        s = probe.summary(lines)
        self.assertIsNone(s['failure'])
        for c in ('start', 'host', 'reserve', 'memfd', 'thread', 'futex', 'fault-signal', 'thread-signal', 'jit-run',
                  'unit-store', 'jit-chain', 'image', 'preflight'):
            self.assertIn(c, s['passed'])
        self.assertEqual(s['start']['pagesz'], '4096')
        self.assertEqual(os.listdir(store), [])		# the probe's unit file is removed again
        self.assertTrue(any(probe.parse_line(x)['kv'].get('via') == 'store' for x in lines if 'unit-store' in x))

    def test_preflight_without_store_uses_memfd(self):
        r, lines = self.run_kn(['--preflight'])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('PROBE 6 unit-store ok via=memfd', lines)

    def test_unwritable_store_is_refused(self):
        r, lines = self.run_kn(['--preflight'], {'XLAT_STORE': os.path.join(TMP, 'no', 'such', 'dir')})
        self.assertEqual(r.returncode, 100 + 12)
        self.assertEqual(probe.summary(lines)['failure'][2], 'store')

    def test_16k_pages_refused_end_to_end(self):
        r, lines = self.run_kn(['--preflight'], {'NUCLEUS_FAKE_PAGESZ': '16384'})
        self.assertEqual(r.returncode, 101)
        self.assertIn('NUCLEUS: ERROR pagesize: the host kernel does not use 4 KB memory pages', r.stderr)
        self.assertIn('PROBE 1 host fail code=pagesize pagesz=0x4000', lines)
        self.assertEqual(probe.explain_end(r.returncode), ('nucleus-check', 'pagesize'))
        # refused before anything was reserved
        self.assertFalse([x for x in lines if ' reserve ' in x])

    def test_fake_pagesz_cannot_pass_the_check(self):
        # the test hook only refuses: 4096 is ignored (the real auxv value stays)
        r, lines = self.run_kn(['--preflight'], {'NUCLEUS_FAKE_PAGESZ': '4096'})
        self.assertEqual(r.returncode, 0)

    def test_16k_refused_without_probe_too(self):
        # the normal boot (no PROBE_FD, no --preflight) refuses as well, with the message on stderr
        r = subprocess.run([QEMU64, KN], env={'NUCLEUS_FAKE_PAGESZ': '16384'}, capture_output=True, text=True,
                           timeout=60)
        self.assertEqual(r.returncode, 101)
        self.assertIn('NUCLEUS: ERROR pagesize', r.stderr)

    def test_missing_image_refused(self):
        bare = os.path.join(A64, 'nucleus')
        if not os.path.exists(bare):
            self.skipTest('no bare nucleus')
        r, lines = self.run_kn(['--preflight'], exe=bare)
        self.assertEqual(r.returncode, 107, r.stderr)
        self.assertEqual(probe.summary(lines)['failure'][2], 'image')

    def test_lowmaps_reported_before_reservation(self):
        r, lines = self.run_kn(['--preflight'])
        maps = [probe.parse_line(x) for x in lines if ' maps ' in x]
        self.assertEqual(len(maps), 1)
        self.assertEqual(int(maps[0]['kv']['below_4g']), len(probe.summary(lines)['lowmaps']))


if __name__ == '__main__':
    unittest.main()

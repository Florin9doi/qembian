#!/usr/bin/env python3
"""The resting levels of the S60 3rd Edition phones' contacts, read from a paused machine (nothing boots, ~1 s each).

Bug (2026-12-25, Nokia N73): the lens cover's "closed" level was set before QEMU's MPUIO reset, which cleared it; the
cover read "open" and the phone started its camera by itself at every boot. Also: a low lid line on the N71 / N92 leaves
only the cover display on, a low line 32 on the N91 locks its keys, a high line 9 on the E70 is the folded phone.
"""
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'eka1/tools'))
import ngage_run  # noqa: E402

QEMU = ROOT / 'build/qemu-ngage/build/qemu-system-arm'
MPUIO, GPIO = 0xfffb5000, (0xfffbe42c, 0xfffbec2c, 0xfffbb42c, 0xfffbbc2c)
WANT = {'nokian73': (MPUIO, 1, 1), 'nokian80': (MPUIO, 1, 0), 'nokian92': (GPIO[1], 15, 1), 'nokian71': (GPIO[0], 10, 1),
        'nokian91': (GPIO[2], 0, 1), 'nokiae70': (GPIO[0], 9, 1), 'nokiae65': (GPIO[1], 15, 1)}


class Inputs(unittest.TestCase):
    def test_resting_levels(self):
        for m, (reg, bit, level) in WANT.items():
            M = ngage_run.MODELS[m]
            if not QEMU.exists() or not M['rom'].exists():
                continue
            with self.subTest(m):
                r = subprocess.run([str(QEMU), '-M', '%s,ppm=%s' % (m, M['ppm']), '-bios', str(M['rom']), '-S', '-display', 'none',
                                    '-serial', 'none', '-monitor', 'stdio'], input='xp /1hx %#x\nquit\n' % reg,
                                   capture_output=True, text=True, timeout=40)
                v = [ln for ln in r.stdout.splitlines() if ln.startswith('%016x:' % reg) or ln.startswith('%08x:' % reg)]
                self.assertTrue(v, r.stdout[-300:] + r.stderr[-600:])
                self.assertEqual(int(v[-1].split()[-1], 16) >> bit & 1, level, m)

    def monitor(self, model, *cmds):
        M = ngage_run.MODELS[model]
        if not QEMU.exists() or not M['rom'].exists():
            self.skipTest('no build or ROM')
        r = subprocess.run([str(QEMU), '-M', '%s,ppm=%s' % (model, M['ppm']), '-bios', str(M['rom']), '-S', '-display', 'none',
                            '-serial', 'none', '-monitor', 'stdio'], input='\n'.join(cmds) + '\nquit\n',
                           capture_output=True, text=True, timeout=40)
        return r.stdout

    def test_e70_unfolds(self):
        out = self.monitor('nokiae70', 'qom-set /machine unfolded true', 'xp /1hx %#x' % GPIO[0])
        v = [ln for ln in out.splitlines() if ln.startswith(('%016x:' % GPIO[0], '%08x:' % GPIO[0]))]
        self.assertEqual(int(v[-1].split()[-1], 16) >> 9 & 1, 0, out[-300:])

    def test_cover_displays(self):
        """Bug: the N92's and N71's cover display could not be seen (no console for it)."""
        import tempfile
        for m, size in (('nokian92', b'128 36'), ('nokian71', b'98 70')):
            with self.subTest(m), tempfile.TemporaryDirectory() as d:
                self.monitor(m, 'screendump %s/c.ppm cover' % d)
                self.assertEqual(Path(d, 'c.ppm').read_bytes().split(b'\n')[1], size)


if __name__ == '__main__':
    unittest.main()

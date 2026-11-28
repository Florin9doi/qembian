#!/usr/bin/env python3
"""Builds and runs tests/touch_mt_test.c: the hosted glserver's multitouch reader (src/hosted/glserver/touch_mt.h)
fed evdev protocol-B sequences (tap, two fingers, lift-and-touch in one report, palm, key strip, SYN_DROPPED)."""
import os, subprocess, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class TouchMt(unittest.TestCase):
    def test_sequences(self):
        exe = os.path.join(tempfile.mkdtemp(), 't')
        r = subprocess.run(['cc', '-O1', '-g', '-o', exe, os.path.join(ROOT, 'tests/touch_mt_test.c')],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        r = subprocess.run([exe], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == '__main__':
    unittest.main()

#!/usr/bin/env python3
"""Every device profile's board config string (tools/device.py qemu-args syborg-platform.config) fits where it goes:
QEMU's syborg-platform window (0x400..0x800, NUL-terminated: 1023 chars, src/qemu-syborg/hw/arm/syborg.c), the hosted
board's copy (hboard.cpp: 0x3ff chars) and the hosted test loader's buffer (src/hosted/tests/romload.h iBoardConfig).
Bug 2026-12-01 (test_hosted_808_board_config_not_cut): romload.h kept 510 chars, the 808's string is 537: its
d_display.rows=640 was lost on hosted (320 panel rows), found while bringing up the idle clock band.
  python3 tests/boardconfig_fits_test.py"""
import os, re, subprocess, sys, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIMIT = 0x3ff


def config(dev):
    env = dict(os.environ, SYBORG_DEVICE=dev)
    out = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'qemu-args'], env=env,
                         capture_output=True, text=True).stdout.split()
    return next((x.split('=', 1)[1] for x in out if x.startswith('syborg-platform.config=')), '')


class BoardConfigFits(unittest.TestCase):
    def test_hosted_808_board_config_not_cut(self):
        src = open(os.path.join(ROOT, 'src/hosted/tests/romload.h')).read()
        size = int(re.search(r'char iBoardConfig\[(\d+)\]', src).group(1))
        self.assertGreaterEqual(size - 1, LIMIT, 'romload.h keeps fewer chars than the board takes')
        self.assertIn('sizeof(a.iBoardConfig) - 1', src)
        c = config('nokia-808-rm807')
        self.assertIn('d_display.rows=640', c)
        self.assertLessEqual(len(c), size - 1)

    def test_every_profile_fits(self):
        models = sorted(d for d in os.listdir(os.path.join(ROOT, 'models'))
                        if os.path.exists(os.path.join(ROOT, 'models', d, 'model.toml')))
        for m in models:
            c = config(m)
            self.assertLessEqual(len(c), LIMIT, '%s: board config %d chars > %d' % (m, len(c), LIMIT))


if __name__ == '__main__':
    unittest.main()

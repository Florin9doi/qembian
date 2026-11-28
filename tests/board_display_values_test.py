#!/usr/bin/env python3
"""Display values a real phone reports, declared per device (2026-11-26).

ngprobe on a real Nokia 603 (Belle FP2, 360x640 3.5" panel; docs/research/ngage-701-black-ui.md) differed from the
emulated 701 in two values that are ours, not the firmware's:
- HAL DisplayX/YTwips: 2449x4354 on the phone, 9638x7370 (a landscape-shaped Syborg default) on every qembian phone.
  Now [board.display] twips -> board config lcd.twips_w/_h -> our LCD HAL (baseport patch 0029,
  SYBORG_FB_BOARD_CONFIG in the src/standins/lcd builds) -> the composition backend's display control.
- MDisplayControl resolution rotation flags: 0x1 on the phone (landscape is the window server's virtual rotation),
  0xf from gcebe. Now [composition] rotations -> src/gcebe/build.sh -DGCEBE_ROTATIONS.
The screen count (2 on the 701 Delight, 1 on the 603) is the firmware's own hal.dll constant (the 808 image declares
TV-out as screen 1): not ours, not changed.
  python3 tests/board_display_values_test.py"""
import re
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import device  # noqa: E402

BASEPORT = ROOT / 'build/epocroot/sf/adapt/qemu'


class Twips(unittest.TestCase):
    def test_701_reports_the_real_phones_twips(self):
        cfg = device.board_config(device.load('nokia-701-rm774-delight')).split(';')
        self.assertIn('lcd.twips_w=2449', cfg)
        self.assertIn('lcd.twips_h=4354', cfg)

    def test_no_twips_no_keys(self):
        """A profile without twips keeps the LCD HAL's default (no lcd.* keys)."""
        self.assertNotIn('lcd.twips', device.board_config({'_id': 'x', 'board': {'display': {}}}))

    def test_bad_twips_rejected(self):
        for bad in ([1, 'a'], [0, 10], [10], '2449x4354', [10, 20, 30]):
            with self.assertRaises(device.DeviceError, msg=repr(bad)):
                device.board_config({'_id': 'x', 'board': {'display': {'twips': bad}}})

    def test_lcd_builds_read_the_board(self):
        """Every LCD HAL build compiles the board-config path, with boardconfig.h on its include path."""
        for mmp in (ROOT / 'src/standins/lcd').glob('*.mmp'):
            s = mmp.read_text()
            self.assertIn('SYBORG_FB_BOARD_CONFIG', s, mmp.name)
            self.assertRegex(s, r'USERINCLUDE\s+\.\./_shared', mmp.name)

    def test_patch_reads_the_keys(self):
        p = (ROOT / 'patches/qemu-baseport/0029-fb-board-twips.patch').read_text()
        for k in ('lcd.twips_w', 'lcd.twips_h', '#include "boardconfig.h"', 'iScreen == 0'):
            self.assertIn(k, p)

    def test_baseport_copies_patched_alike(self):
        """The baseport variants are copies of syborg/ (CLAUDE skill trap): all carry the change, byte for byte."""
        src = BASEPORT / 'baseport/syborg/fb/syborg_fb.cpp'
        if not src.exists():
            self.skipTest('no composed baseport tree on this machine')
        ref = src.read_bytes()
        self.assertIn(b'lcd.twips_w', ref)
        for v in ('syborgfx', 'syborgmv', 'syborg6k'):
            f = BASEPORT / 'baseport' / v / 'fb/syborg_fb.cpp'
            if f.exists():
                self.assertEqual(f.read_bytes(), ref, v)
        self.assertIn('0029-fb-board-twips.patch', (BASEPORT / '.patches-applied').read_text())


class Rotations(unittest.TestCase):
    src = (ROOT / 'src/gcebe/gcebe.c').read_text()

    def test_701_declares_rotation_0_only(self):
        self.assertEqual(int(device.get(device.load('nokia-701-rm774-delight'), 'composition.rotations')), 1)

    def test_gcebe_reports_and_answers_the_declared_set(self):
        """Resolution flags, SupportsRotation and SetConfiguration all follow GCEBE_ROTATIONS (default 0xf)."""
        self.assertRegex(self.src, r'#define GCEBE_ROTATIONS 0xf')
        self.assertRegex(self.src, r'TResolution r = \{[^}]*\}, \{[^}]*\}, GCEBE_ROTATIONS, 0 \}')
        self.assertIn('(GCEBE_ROTATIONS >> r & 1)', self.src)
        self.assertIn('!SupportsRotation(b, c->iRotation)', self.src)

    def test_builds_pass_the_profile_value(self):
        for b in ('build.sh', 'build-clang.sh'):
            s = (ROOT / 'src/gcebe' / b).read_text()
            self.assertIn('get composition.rotations', s, b)
            self.assertIn('-DGCEBE_ROTATIONS=$ROTV', s, b)
            self.assertRegex(s, r'\$ROT -o "\$GEN/gcebe\.o"', b)


if __name__ == '__main__':
    unittest.main()

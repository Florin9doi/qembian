#!/usr/bin/env python3
"""Regression test for bug clock-not-opened-on-pixel (2026-12-01): the 808 on the Pixel showed 19:16 while Linux said
08:46 UTC, and the host bridge's `clock` service never saw a channel open. Cause: our first boot of the 808 seed
(2026-11-12) left clockserver's persisted repository 0x101f8876 with key 1 (automatic time update) = 0, so clockserver
never created its time-source plug-ins and our clocknitzplugin.dll (H-clock-hostbridge) never ran; the Pixel bundle's
seed is a copy of that seed. Fix: the profile's [[board.seed_resets]] removes the persisted file from seed copies
(tools/device.py seed_reset, applied by tools/hosted/device-bundle.py), so the ROM default (key 1 = 1) applies.

  python3 tests/clock_not_opened_on_pixel_test.py
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import device as D

DEV = 'nokia-808-rm807'
CRE = 'private/10202be9/persists/101f8876.cre'


def cre_auto_time(data):
    """key 1 of a persisted 101f8876.cre (the settings array: u32 count, then key u32, meta u32, type u8, value; int =
    type 0, i32) or None. Found by its known shape: keys 0, 1, 2 as ints in a row [I: the header before it is skipped,
    not parsed]"""
    for off in range(0, len(data) - 4 - 3 * 13 + 1):
        n = struct.unpack_from('<I', data, off)[0]
        if not 3 <= n <= 8:
            continue
        p, vals = off + 4, {}
        for want in (0, 1, 2):
            k, _meta, t = struct.unpack_from('<IIB', data, p)
            if k != want or t != 0:
                break
            vals[k] = struct.unpack_from('<i', data, p + 9)[0]
            p += 13
        if len(vals) == 3:
            return vals[1]
    return None


def mtools():
    return all(shutil.which(t) for t in ('mformat', 'mcopy', 'mmd', 'mdir', 'mdel'))


class ClockNotOpenedOnPixel(unittest.TestCase):
    def test_profile_resets_clockserver_repository(self):
        """the 808 profile declares the reset of clockserver's persisted repository on C:"""
        resets = D.get(D.load(DEV), 'board.seed_resets', [])
        self.assertIn(('C', CRE), [(r.get('letter', 'C'), r['path']) for r in resets])

    def test_seed_reset_removes_only_declared_files(self):
        """seed_reset deletes the declared file from a FAT image, keeps the rest, and a second run removes nothing"""
        if not mtools():
            self.skipTest('mtools not installed')
        prof = D.load(DEV)
        with tempfile.TemporaryDirectory() as t:
            img = os.path.join(t, 'nvmemory.img')
            with open(img, 'wb') as f:
                f.truncate(8 << 20)
            subprocess.run(['mformat', '-i', img, '::'], check=True, capture_output=True)
            for d in ('private', 'private/10202be9', 'private/10202be9/persists'):
                subprocess.run(['mmd', '-i', img, '::/' + d], check=True, capture_output=True)
            src = os.path.join(t, 'x.cre')
            open(src, 'wb').write(b'cre')
            for name in ('101f8876.cre', '101f8762.cre'):
                subprocess.run(['mcopy', '-i', img, src, '::/private/10202be9/persists/' + name], check=True,
                               capture_output=True)
            self.assertEqual(D.seed_reset(prof, 'C', img), [CRE])
            ls = subprocess.run(['mdir', '-b', '-i', img, '::/private/10202be9/persists'], capture_output=True,
                                text=True).stdout.lower()
            self.assertNotIn('101f8876.cre', ls)
            self.assertIn('101f8762.cre', ls)
            self.assertEqual(D.seed_reset(prof, 'C', img), [])          # idempotent: nothing left to remove
            self.assertEqual(D.seed_reset(prof, 'E', img), [])          # another drive letter: untouched
            # by seed directory: the image named as the profile's C: drive
            self.assertEqual(D.seed_reset_dir(prof, t), {'nvmemory.img': []})

    def test_cre_reader_on_the_bug_bytes(self):
        """the settings array as the seed had it: key 1 = 0 (automatic time off); with 1 it reads 1"""
        def cre(v):
            body = struct.pack('<I', 4)
            body += struct.pack('<IIBi', 0, 0xc1000000, 0, 1)
            body += struct.pack('<IIBi', 1, 0x01000000, 0, v)
            body += struct.pack('<IIBi', 2, 0xc1000000, 0, 540)
            return b'\x37\x00\x00\x10' + b'\0' * 9 + body
        self.assertEqual(cre_auto_time(cre(0)), 0)
        self.assertEqual(cre_auto_time(cre(1)), 1)

    def test_bundle_applies_the_resets(self):
        """tools/hosted/device-bundle.py runs the profile's seed resets on the bundle's seed copy"""
        src = open(os.path.join(ROOT, 'tools', 'hosted', 'device-bundle.py')).read()
        self.assertIn('seed_reset_dir(', src)

    def test_local_seed_has_automatic_time(self):
        """the seed in build/seeds (QEMU --seed sessions, hosted tests, the bundle) has no persisted key 1 = 0"""
        img = os.path.join(ROOT, 'build', 'seeds', DEV, 'nvmemory.img')
        if not os.path.exists(img) or not mtools():
            self.skipTest('no local seed / mtools')
        with tempfile.TemporaryDirectory() as t:
            out = os.path.join(t, 'a.cre')
            r = subprocess.run(['mcopy', '-n', '-i', img, '::/' + CRE, out], capture_output=True)
            if r.returncode:
                return                                  # no persisted file: the ROM default (1) applies
            self.assertNotEqual(cre_auto_time(open(out, 'rb').read()), 0)


if __name__ == '__main__':
    unittest.main()

#!/usr/bin/env python3
"""The Nokia N91's disk image (eka1/tools/n91_hdd.py): a clean FAT32 volume, sparse, never overwritten."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'eka1/tools'))
import n91_hdd  # noqa: E402


class Disk(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.d)

    def test_full_size_volume(self):
        p = n91_hdd.beside(os.path.join(self.d, 'x.flash'))
        self.assertEqual(p, os.path.join(self.d, 'x.hdd'))
        st = os.stat(p)
        self.assertEqual(st.st_size, 8000000000)
        self.assertLess(st.st_blocks * 512, 1 << 20)
        with open(p, 'rb') as f:
            self.assertEqual(f.read(512)[82:90], b'FAT32   ')
        fsck = shutil.which('fsck.vfat') or '/usr/sbin/fsck.vfat'
        if os.path.exists(fsck):
            r = subprocess.run([fsck, '-n', p], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout)

    def test_existing_disk_is_kept(self):
        p = Path(self.d, 'y.hdd')
        p.write_bytes(b'music')
        n91_hdd.beside(os.path.join(self.d, 'y.flash'))
        self.assertEqual(p.read_bytes(), b'music')

    def test_fat_covers_the_clusters(self):
        for n in (4300000, 8000000, n91_hdd.SECTORS):
            fat, clusters = n91_hdd.layout(n)
            self.assertGreaterEqual(fat * 128, clusters + 2)
            self.assertLessEqual(32 + 2 * fat + clusters * 64, n)

    def test_too_small(self):
        with self.assertRaises(ValueError):
            n91_hdd.make(os.path.join(self.d, 'z'), 100000)


if __name__ == '__main__':
    unittest.main()

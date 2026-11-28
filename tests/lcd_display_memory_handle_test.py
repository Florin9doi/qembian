#!/usr/bin/env python3
"""LCD HAL EDisplayMemoryHandle (2026-11-27).

Bug: our LCD HAL answered KErrNotSupported to EDisplayHalGetDisplayMemoryHandle. Belle FP2's scdv opens its screen
device through it, so the window server could not make a DSA screen device for any mode and every
CDirectScreenAccess::NewL failed with -5 (ONE 1.25 on the 701 Delight: ngibackbuffer then crashed in its error
path, KERN-EXEC 3). Baseport patch 0032 serves a handle to the video RAM as a shared chunk.
  python3 tests/lcd_display_memory_handle_test.py"""
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / 'patches/qemu-baseport/0032-fb-display-memory-handle.patch'
BASEPORT = ROOT / 'build/epocroot/sf/adapt/qemu/baseport'


class DisplayMemoryHandle(unittest.TestCase):
    def test_patch_serves_the_handle_from_the_video_ram(self):
        p = PATCH.read_text()
        self.assertIn('+\tcase EDisplayHalGetDisplayMemoryHandle:', p)
        self.assertIn('Kern::ChunkCommitPhysical(iMemoryChunk, 0, vSize, ivRamPhys)', p)
        self.assertIn('Kern::MakeHandleAndOpen(NULL, iMemoryChunk)', p)
        self.assertIn('TChunkCreateInfo::ESharedKernelMultiple', p)

    def test_every_baseport_copy_has_it(self):
        src = BASEPORT / 'syborg/fb/syborg_fb.cpp'
        if not src.exists():
            self.skipTest('no composed epocroot')
        self.assertIn('EDisplayHalGetDisplayMemoryHandle', src.read_text(errors='replace'))
        for v in ('syborgfx', 'syborgmv', 'syborg6k'):
            for f in ('syborg_fb.cpp', 'syborg_fb.h'):
                self.assertEqual((BASEPORT / v / 'fb' / f).read_bytes(), (BASEPORT / 'syborg/fb' / f).read_bytes(),
                                 v + '/' + f)
        self.assertIn('0032-fb-display-memory-handle.patch',
                      (ROOT / 'build/epocroot/sf/adapt/qemu/.patches-applied').read_text())


if __name__ == '__main__':
    unittest.main()

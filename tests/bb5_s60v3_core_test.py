#!/usr/bin/env python3
"""eka1/tools/bb5_s60v3_core.py and the rm227_nand.py layouts of the S60 3rd Edition BB5 phones, on synthetic images.

- The ROFS behind the deflated core sits at a 0x10000-aligned FLASH address: aligned inside the part it is not found.
- A chip of the wrong page size leaves the NOKIA logo for ever (E60, E70: the driver knows only the large-page one).
"""
import struct
import sys
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'eka1/tools'))
import bb5_s60v3_core as C  # noqa: E402
import rm227_nand as N  # noqa: E402


def part(core, base, rofs=b''):
    z = zlib.compressobj(9, zlib.DEFLATED, -15)
    d = b'\x11' * 0x3d0 + z.compress(b'L' * 0x30 + core) + z.flush()
    if rofs:
        d += b'\xff' * (-(base + len(d)) % 0x10000) + rofs
    return d[:0x400], d[0x400:]


class Core(unittest.TestCase):
    def test_rom_and_rofs(self):
        core, rofs = bytes(range(256)) * 64, b'ROFS' + b'x' * 100
        rom, r = C.unpack(*part(core, 0x120400, rofs), 0x120400)
        self.assertEqual(len(rom), C.ROM_SIZE)
        self.assertEqual(rom[:len(core)], core)
        self.assertEqual(r[0] % 0x10000, 0)
        self.assertEqual(r[1], rofs)

    def test_no_rofs(self):
        self.assertIsNone(C.unpack(*part(b'abc' * 1000, 0x20000), 0x20000)[1])

    def test_truncated(self):
        h, d = part(bytes(i * i & 0xff for i in range(100000)), 0)
        with self.assertRaises(ValueError):
            C.unpack(h, d[:len(d) // 2], 0)


class Nand(unittest.TestCase):
    def test_chips(self):
        self.assertEqual({p for p in N.CHIP if N.CHIP[p] is N.LARGE}, {'e60', 'e61', 'e70'})

    def test_every_layout_builds(self):
        for p in ('n80', 'n71', 'e70', 'e61', 'e65', 'n77'):
            at, rofx, user = N.LAYOUT[p]
            rofs = b'ROFS' + bytes(0x28) + struct.pack('<I', rofx - at) + b'data'
            img = N.build(rofs, b'ROFx' + bytes(60), hdr=0, layout=N.LAYOUT[p], chip=N.CHIP[p])
            c = N.CHIP[p]
            page = c['spp'] * (N.PAGE + N.OOB)
            self.assertEqual(len(img), c['blocks'] * c['spb'] // c['spp'] * page)
            self.assertEqual(img[at // (c['spp'] * N.PAGE) * page:][:4], b'ROFS')
            self.assertEqual(img[rofx // (c['spp'] * N.PAGE) * page:][:4], b'ROFx')
        self.assertTrue(all(a < b < c for a, b, c in N.LAYOUT.values()))


if __name__ == '__main__':
    unittest.main()

"""Tests for eka1/tools/nos_descramble.py (6600 NOS descrambling, docs/research/dct4-nos-descrambling.md)."""
import os
import sys
import unittest

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'eka1', 'tools'))
import nos_descramble as nd  # noqa: E402

ROM = os.path.join(ROOT, 'eka1', 'nhl10', 'output', 'rom', 'ROM.bin')


def word(z):
    """Cipher word z (after address mask and BASE) -> plaintext halfword."""
    return int(nd._decode_table()[z])


class Matrix(unittest.TestCase):
    def test_decode_table_is_a_bijection(self):
        self.assertEqual(len(np.unique(nd._decode_table())), 65536)

    def test_rows_have_weight_two_but_one(self):
        # the chip's inverse matrix: every row weight 2 except one of weight 1 (bit 11), the structure of the
        # DCT4 6610 tables as well
        w = sorted(bin(r).count('1') for r in nd.ROWS)
        self.assertEqual(w, [1] + [2] * 15)
        self.assertEqual(bin(nd.ROWS[11]).count('1'), 1)

    def test_pointer_columns(self):
        # literal-pool pointers: RAM 0x8000/0x8001/0x800c and NOS data 0x52ab..0x52af (exact known plaintext)
        for z, p in ((0xa080, 0x8000), (0xa1d4, 0x8001), (0x1e22, 0x800c), (0x8996, 0x52ab), (0x8ce0, 0x52ac),
                     (0x9fb4, 0x52af), (0x3242, 0x52a0)):
            self.assertEqual(word(z), p, hex(z))

    def test_arm_instruction_high_halves(self):
        # mov (E1A0), mov imm (E3A0), ldr [pc]/[sp] and str [sp] (E59F/E59D/E58D): the identified groups
        for z, p in ((0x3b27, 0xe1a0), (0x2925, 0xe3a0), (0x2685, 0xe59f), (0x3485, 0xe59d), (0x2485, 0xe58d)):
            self.assertEqual(word(z), p, hex(z))

    def test_zero_word(self):
        self.assertEqual(word(0), 0)


class RoundTrip(unittest.TestCase):
    def test_scramble_descramble_inverse(self):
        rng = np.random.default_rng(1)
        data = bytearray(rng.integers(0, 256, 0x40000, dtype=np.uint8).tobytes())
        for start, end in ((0, 0x40000), (0x2000, 0x3f000), (0xA000, 0x20000)):
            back = nd.descramble(nd.scramble(data, start, end), start, end)
            self.assertEqual(bytes(back), bytes(data))

    def test_outside_range_untouched(self):
        data = bytearray(range(256)) * 512
        out = nd.descramble(data, 0x1000, 0x2000)
        self.assertEqual(out[:0x1000], data[:0x1000])
        self.assertEqual(out[0x2000:], data[0x2000:])

    def test_address_mask_pair_terms(self):
        # a pair term applies only when both address bits are set
        a = (1 << 2) | (1 << 5)
        only = nd.ADDR_MASK[2] ^ nd.ADDR_MASK[5]
        self.assertEqual(int(nd.address_mask(a)), only ^ nd.PAIR_MASK[(2, 5)])
        self.assertEqual(int(nd.address_mask(1 << 2)), nd.ADDR_MASK[2])


@unittest.skipUnless(os.path.exists(ROM), 'needs the 6600 ROM.bin (git-ignored)')
class Nhl10Image(unittest.TestCase):
    def test_bootstrap_digest_matches(self):
        img = open(ROM, 'rb').read()
        self.assertFalse(any(ok for *_, ok in nd.digest_status(img)), 'raw image should not match')
        out = nd.descramble(img, *nd.NHL10_RANGE)
        st = nd.digest_status(out)
        self.assertTrue(st and all(ok for *_, ok in st))

    def test_entry_is_arm_code(self):
        out = nd.descramble(open(ROM, 'rb').read(), *nd.NHL10_RANGE)
        # nosstarter's entry 0x52882024 = ROM 0x82024: b ...; ...; stmfd sp!, {r4-r7, lr}
        words = np.frombuffer(bytes(out[0x82024:0x82054]), '<u4')
        self.assertEqual(int(words[0]) >> 24, 0xea)
        self.assertEqual(int(words[11]), 0xe92d40f0)


NGAGE_ROM = os.path.join(ROOT, 'eka1', 'output', 'rom', 'ROM.bin')


@unittest.skipUnless(os.path.exists(NGAGE_ROM), 'needs the N-Gage QD ROM.bin (git-ignored)')
class Rh29Image(unittest.TestCase):
    def test_same_constants_own_range(self):
        img = open(NGAGE_ROM, 'rb').read()
        out = nd.descramble(img, *nd.RH29_RANGE)
        st = nd.digest_status(out)
        self.assertTrue(st and all(ok for *_, ok in st))

    def test_wrong_end_does_not_verify(self):
        # bug: a first try with end 0x2AC000 (one 4 KB page short) looked like "another key"
        out = nd.descramble(open(NGAGE_ROM, 'rb').read(), 0xA000, 0x2AC000)
        self.assertFalse(any(ok for *_, ok in nd.digest_status(out)))

    def test_entry_is_arm_code(self):
        out = nd.descramble(open(NGAGE_ROM, 'rb').read(), *nd.RH29_RANGE)
        # nosstarter's entry 0x5149E4C4 = ROM 0x9E4C4, the same code as the 6600's
        words = np.frombuffer(bytes(out[0x9E4C4:0x9E4F4]), '<u4')
        self.assertEqual(int(words[11]), 0xe92d40f0)


if __name__ == '__main__':
    unittest.main()

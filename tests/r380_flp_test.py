"""Tests for eka1/tools/r380_flp.py (Ericsson R380 .flp: LCG-XOR encryption + LZO1X -> EKA1 ROM)."""
import glob
import os
import struct
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'eka1', 'tools'))
import r380_flp_decrypt as R  # noqa: E402

R380_DIR = os.path.join(os.path.dirname(ROOT), 'roms', 'R380')
END = b'\x11\x00\x00'


def lit_run(data):
    """A state-0 literal run instruction (not the first instruction of a stream) for 4..18 bytes."""
    assert 4 <= len(data) <= 18
    return bytes([len(data) - 3]) + data


def long_lit_run(data):
    """A state-0 literal run with the zero-byte length extension (any length >= 19)."""
    t = len(data) - 3 - 15
    ext = b''
    while t > 255:
        ext += b'\0'
        t -= 255
    return b'\0' + ext + bytes([t]) + data


def flp_file(stream, size_field, prefix=b'\x93' + bytes(range(20)), tail=0x00800000):
    plain = prefix + stream
    enc = R.xor(plain, R.keystream(len(plain)))
    return struct.pack('<II8sII', R.MAGIC, 1, R.NAME, size_field, len(stream)) + enc + struct.pack('<I', tail)


class Keystream(unittest.TestCase):
    def test_first_bytes_match_the_real_files(self):
        # R380s CXC125111 R4A09: cipher 01 bb 69 a0 9a a4 2a eb decrypts to the 0x93 byte and the first
        # per-file bytes 9c ad 8b 4c 89 ca b4; the key is the same in every file
        self.assertEqual(R.keystream(8).hex(), '9227c42bd62de05f')
        self.assertEqual(R.xor(bytes.fromhex('01bb69a09aa42aeb'), R.keystream(8)).hex(), '939cad8b4c89cab4')

    def test_low_byte_is_the_lcg_low_byte_negated_when_bit31_set(self):
        x = R.LCG_X0
        for k in R.keystream(600):
            want = x & 0xFF
            if x & 0x80000000:
                want = -want & 0xFF
            self.assertEqual(k, want)
            x = (x * 0x08088405 + 1) & 0xFFFFFFFF

    def test_period_256_up_to_sign(self):
        ks = R.keystream(4096)
        for i in range(4096 - 256):
            self.assertIn(ks[i + 256], (ks[i], -ks[i] & 0xFF))

    def test_xor_is_its_own_inverse(self):
        data = bytes(range(256)) * 3
        self.assertEqual(R.xor(R.xor(data, R.keystream(len(data))), R.keystream(len(data))), data)


class Lzo1x(unittest.TestCase):
    def dec(self, stream):
        out, end = R.lzo1x_decompress(stream)
        self.assertEqual(end, len(stream))
        return out

    def test_first_literal_run_then_end(self):
        self.assertEqual(self.dec(bytes([17 + 5]) + b'hello' + END), b'hello')

    def test_first_literal_run_of_one_then_m1(self):
        # first run of 1 literal leaves state 1, so the next t < 16 is a 2-byte M1 (distance 1)
        self.assertEqual(self.dec(bytes([18]) + b'z' + b'\x00\x00' + END), b'zzz')

    def test_state0_literal_run_and_m2(self):
        # M2: len 3, distance 5 -> t = 0x40 | (4 & 7) << 2, next byte 4 >> 3
        self.assertEqual(self.dec(lit_run(b'abcde') + b'\x50\x00' + END), b'abcdeabc')

    def test_m2_trailing_literals(self):
        self.assertEqual(self.dec(lit_run(b'abcd') + b'\x4e\x00' + b'XY' + END), b'abcdabcXY')

    def test_long_literal_run_with_zero_extension(self):
        data = bytes(i & 0xFF for i in range(600))
        self.assertEqual(self.dec(long_lit_run(data) + END), data)

    def test_m3_overlapping_copy_and_m1_after_trailing_literals(self):
        # M3 len 10 distance 1 (a run), 2 trailing literals, then M1 (state 2) len 2 distance 3
        s = lit_run(b'abcd') + bytes([0x20 | 8]) + b'\x02\x00' + b'xy' + bytes([2 << 2]) + b'\x00' + END
        self.assertEqual(self.dec(s), b'abcd' + b'd' * 10 + b'xy' + b'dx')

    def test_m3_length_extension(self):
        # the R380 table case: 00 4f = 97 literals, 38 7c 00 = M3 len 26 distance 32
        data = bytes(range(97))
        s = long_lit_run(data) + b'\x38\x7c\x00' + END
        self.assertEqual(self.dec(s), data + data[97 - 32:97 - 32 + 26])
        s = lit_run(b'abcd') + b'\x20\x00\x05' + b'\x00\x00' + END    # len 31+255+5+2, distance 1
        self.assertEqual(self.dec(s), b'abcd' + b'd' * 293)

    def test_m1_after_literal_run_is_far(self):
        data = bytes(i * 7 & 0xFF for i in range(2100))
        s = long_lit_run(data) + b'\x00\x00' + END     # state 4: len 3, distance 2049
        self.assertEqual(self.dec(s), data + data[-2049:-2049 + 3])

    def test_m4(self):
        data = bytes(i * 13 & 0xFF for i in range(16500))
        s = long_lit_run(data) + b'\x11\x04\x00' + END   # len 3, distance 16385
        self.assertEqual(self.dec(s), data + data[-16385:-16385 + 3])

    def test_end_marker_position_is_returned(self):
        out, end = R.lzo1x_decompress(bytes([17 + 4]) + b'abcd' + END + b'junk')
        self.assertEqual((out, end), (b'abcd', 8))

    def test_distance_before_start_refused(self):
        with self.assertRaises(R.FlpError):
            R.lzo1x_decompress(lit_run(b'abcd') + b'\x50\x00' + END)    # distance 5 > 4 bytes out

    def test_truncated_stream_refused(self):
        for s in (lit_run(b'abcd'), lit_run(b'abcd')[:-1], bytes([17 + 4]) + b'abcd' + b'\x20\x00',
                  long_lit_run(bytes(30))[:1]):
            with self.assertRaises(R.FlpError, msg=s.hex()):
                R.lzo1x_decompress(s)


class Container(unittest.TestCase):
    def small_rom(self):
        rom = bytearray(0x100)
        rom[0:4] = bytes.fromhex('3e0000ea')
        struct.pack_into('<3I', rom, R.ROM_HEADER, 0x80800000, 0xFF, 0x80800040)
        return bytes(rom)

    def stream_of(self, rom):
        return long_lit_run(rom) + END

    def test_round_trip(self):
        rom = self.small_rom()
        info, out = R.unpack(flp_file(self.stream_of(rom), len(rom)))
        self.assertEqual(out, rom)
        self.assertEqual(info['prefix'], b'\x93' + bytes(range(20)))
        self.assertEqual((info['rom_base'], info['root_dir']), (0x80800000, 0x80800040))

    def test_bad_magic_refused(self):
        f = bytearray(flp_file(self.stream_of(self.small_rom()), 0x100))
        f[0] ^= 1
        with self.assertRaises(R.FlpError):
            R.unpack(bytes(f))

    def test_length_field_mismatch_refused(self):
        f = bytearray(flp_file(self.stream_of(self.small_rom()), 0x100))
        struct.pack_into('<I', f, 0x14, struct.unpack_from('<I', f, 0x14)[0] + 1)
        with self.assertRaises(R.FlpError):
            R.unpack(bytes(f))

    def test_size_field_mismatch_refused(self):
        with self.assertRaises(R.FlpError):
            R.unpack(flp_file(self.stream_of(self.small_rom()), 0x200))

    def test_data_after_end_marker_refused(self):
        rom = self.small_rom()
        with self.assertRaises(R.FlpError):
            R.unpack(flp_file(self.stream_of(rom) + b'\0', len(rom)))

    def test_no_rom_header_refused(self):
        rom = bytes(0x100)
        with self.assertRaises(R.FlpError):
            R.unpack(flp_file(self.stream_of(rom), len(rom)))

    def test_too_short_refused(self):
        with self.assertRaises(R.FlpError):
            R.unpack(b'\0' * 20)


@unittest.skipUnless(glob.glob(os.path.join(R380_DIR, '*.flp')), 'no R380 firmware in roms/R380')
class RealFiles(unittest.TestCase):
    def test_every_file_unpacks_to_a_rom_with_files(self):
        for f in sorted(glob.glob(os.path.join(R380_DIR, '*.flp'))):
            with self.subTest(f=os.path.basename(f)):
                with open(f, 'rb') as fh:
                    info, rom = R.unpack(fh.read())
                self.assertEqual(len(rom), 0x800000)
                self.assertEqual(info['prefix'][0], 0x93)
                self.assertEqual(info['rom_base'], 0x80800000)
                self.assertEqual(rom[:4], bytes.fromhex('3e0000ea'))
                files = R.rom_files(rom)
                self.assertGreater(len(files), 250)
                self.assertTrue(any(p.lower().endswith('.app') for p, _, _ in files))


if __name__ == '__main__':
    unittest.main()

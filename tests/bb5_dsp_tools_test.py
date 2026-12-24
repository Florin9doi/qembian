"""The host tools behind --dsp c55x on the BB5 phones, on made-up data (no firmware): tests/bb5_dsp_tools_test.py

tools/c55x/doff2coff.py, tools/c55x/dsp_rom.py, the EKA1 header in tools/e32load.py, the modem's audio replies."""
import os, pathlib, re, struct, sys, tempfile, time, unittest
from unittest import mock
ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'tools'), str(ROOT / 'tools/c55x')]
import doff2coff
import dsp_rom
import e32load


def doff(sections, symbols, name=b'prog.dof'):
    """sections: (name, address, code?, [(data, [reloc offsets])]); symbols: (name, value, section from 1)"""
    strs = bytearray(name + b'\0')

    def st(n):
        strs.extend(n + b'\0')
        return len(strs) - len(n) - 1
    recs = [(st(n), a, code, pk) for n, a, code, pk in sections]
    syms = [(st(n), v, s) for n, v, s in symbols]
    strs += bytes(-len(strs) % 4)
    at = 0x38 + len(strs) + 28 * len(recs) + 12 * len(syms)
    heads, data = b'', b''
    for n, a, code, pk in recs:
        first, size = at + len(data), sum(len(d) for d, _ in pk)
        for d, rel in pk:
            data += struct.pack('<III', len(rel), len(d), 0) + d + bytes(-len(d) % 4)
            data += b''.join(struct.pack('<III', r, 0, 0) for r in rel)
        heads += struct.pack('<7I', n, a, a, size, 0 if code else 1 << 16, first, len(pk))
    head = struct.pack('<II', len(strs), 0) + doff2coff.MARK + struct.pack('<HHIHH', len(syms), 0, 0, len(recs), 0)
    return head.ljust(0x38, b'\0') + bytes(strs) + heads + b''.join(struct.pack('<IIhH', *s, 0) for s in syms) + data


class Doff(unittest.TestCase):
    def setUp(self):
        self.file = doff([(b'.text', 0x100, True, [(b'\x01\x02\x03', [1]), (b'\x04\x05', [0])]),
                          (b'a_long_section', 0x102, True, [(b'\x06\x07', [])]),
                          (b'.data', 0x800, False, [(b'\x08\x09', [])])],
                         [(b'_start', 0x101, 1), (b'_a_long_symbol', 0x103, 2), (b'_undefined', 0, 0)])

    def test_found_inside_an_image(self):
        (at, p), = doff2coff.find(b'\xff' * 100 + self.file + b'\xff' * 100)
        self.assertEqual(at, 100)
        self.assertEqual(p['name'], 'prog.dof')
        self.assertEqual([s['data'] for s in p['sections']], [b'\1\2\3\4\5', b'\6\7', b'\x08\x09'])
        self.assertEqual(p['sections'][0]['relocs'], [1, 3])            # the second packet's count from its start
        self.assertEqual(p['symbols'], [('_start', 0x101, 0), ('_a_long_symbol', 0x103, 1)])

    def test_not_a_program(self):
        self.assertEqual(list(doff2coff.find(doff2coff.MARK * 40)), [])
        self.assertEqual(list(doff2coff.find(self.file[:-20])), [])     # cut off

    def test_coff(self):
        sections, table = dsp_rom.coff(doff2coff.coff(doff2coff.parse(self.file, 0)))
        # no data section, and the second code section moved away from the first
        self.assertEqual(sections, [('.text', 0x100, b'\1\2\3\4\5'), ('a_long_section', 0x110, b'\6\7')])
        self.assertEqual(table['_start'], (0, 1))
        self.assertEqual(table['_a_long_symbol'], (1, 1))


class AmrEncoderTables(unittest.TestCase):
    """amr_encoder_tables_missing: without them recorded sound was almost silent"""
    def setUp(self):
        def be(w):
            return struct.pack('>%dh' % len(w), *w)
        n = dsp_rom.ENC_END - dsp_rom.ENC_AT
        block = [7] * n
        block[:6] = dsp_rom.ENC_LAG
        i = dsp_rom.ENC_LSP_AT - dsp_rom.ENC_AT
        block[i:i + 10] = dsp_rom.ENC_LSP
        self.win = [list(range(k, k + 240)) for k in (1000, 2000, 3000)]
        self.corr = list(dsp_rom.CORR_START) + [9] * (dsp_rom.CORR_LEN - 5)
        self.a1000 = b'\xee' * 31 + be(block) + b'\xee' * 9
        self.n6708 = b'\xee' * 11 + b''.join(map(be, self.win)) + b'\xee' * 5 + be(self.corr) + b'\xee' * 9
        self.rom = bytearray(0x10000)
        struct.pack_into('<240h', self.rom, 2 * dsp_rom.W200, *self.win[0])

    def at(self, rom, a, n):
        return list(struct.unpack_from('<%dh' % n, rom, 2 * a))

    def test_places(self):
        r = dsp_rom.encoder(self.rom, self.a1000, self.n6708)
        self.assertEqual(self.at(r, 0x72ba, 6), list(dsp_rom.ENC_LAG))
        self.assertEqual(self.at(r, 0x735b, 10), list(dsp_rom.ENC_LSP))
        self.assertEqual(self.at(r, 0x6de0, 240), self.win[1])          # 160_80 before 232_8, not the ROM's order
        self.assertEqual(self.at(r, 0x6cf0, 240), self.win[2])
        self.assertEqual(self.at(r, 0x6ed0, 252), self.corr + [0])
        self.assertEqual(self.at(r, 0x739e, 1), [0])

    def test_never_changes_a_known_word(self):
        struct.pack_into('<h', self.rom, 2 * 0x7300, 5)
        with self.assertRaisesRegex(ValueError, '7300'):
            dsp_rom.encoder(self.rom, self.a1000, self.n6708)

    def test_needs_its_sources(self):
        for args in ((self.rom, b'', self.n6708), (self.rom, self.a1000, b''), (bytes(0x10000), self.a1000, self.n6708)):
            with self.assertRaises(ValueError):
                dsp_rom.encoder(*args)


class RomCache(unittest.TestCase):
    """dsp_rom_cache_never_renewed: a ROM made before the tool knew a table was used for ever"""
    def test_stale(self):
        with tempfile.TemporaryDirectory() as d:
            out, src = pathlib.Path(d) / 'rom.bin', pathlib.Path(d) / 'src'
            self.assertTrue(dsp_rom.stale(out, src))
            dsp_rom.write(out, b'x')
            self.assertEqual([p.name for p in pathlib.Path(d).iterdir()], ['rom.bin'])
            src.write_bytes(b'')
            self.assertFalse(dsp_rom.stale(out, src))
            os.utime(out, (1, 1))
            self.assertTrue(dsp_rom.stale(out, src))
            src.unlink()
            self.assertFalse(dsp_rom.stale(out, src))                   # old, but nothing to make it from

    def test_bb5_wants_the_7710s_programs(self):
        with self.assertRaisesRegex(ValueError, 'without aac_noderom'):
            dsp_rom.bb5(b'')

    def test_tables_in_order(self):
        at = [int(a, 16) for a in re.findall(r'=(\w+)', dsp_rom.TABLES)]
        self.assertEqual(at, sorted(set(at)))
        spans = sorted((t, t + e - f) for v in dsp_rom.TWINS.values() for f, e, t in v)
        self.assertLessEqual(spans[-1][1], dsp_rom.END)


class Eka1Deflate(unittest.TestCase):
    def test_stream_starts_behind_the_size_word(self):
        """e32load_eka1_deflate: an EKA1 header is 7Ch long, and the size word there was read as deflate bits"""
        for codeoff, start in ((0x7c, 0x80), (0x9c, 0x9c)):
            raw = bytearray(0xa0)
            raw[16:20] = b'EPOC'
            struct.pack_into('<I', raw, 4 * e32load.HDR.index('comp'), e32load.KUidCompressionDeflate)
            struct.pack_into('<I', raw, 4 * e32load.HDR.index('codeoff'), codeoff)
            struct.pack_into('<I', raw, 124, 5)
            with mock.patch.object(e32load, 'inflate', return_value=b'12345') as f:
                _, img = e32load.parse_bytes(bytes(raw))
            self.assertEqual(f.call_args.args[1:], (start, 5))
            self.assertEqual(img, bytes(raw[:codeoff]) + b'12345')


class AudioReplies(unittest.TestCase):
    def test_audio_routing_is_answered(self):
        """bb5_ring_tone_silent: with these three unanswered the DMS sent the DSP nothing"""
        for f in ('isi-replies-rm1.txt', 'isi-replies-rm84.txt'):
            t = (ROOT / 'src/qemu-ngage' / f).read_text()
            for request, reply in (('0B 14', '15 00 00'), ('77 01', '09 00 00'), ('77 07', '09 00 00')):
                self.assertRegex(t, r'(?m)^reply %s %s(\s|$)' % (request, reply), f)


if __name__ == '__main__':
    unittest.main()

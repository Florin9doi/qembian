"""ngage_run's kernel-object readers on the R380's EPOC Release 5 kernel layout (no emulator: a fake memory).

Regressions:
- r380_objects_garbage: `ngage_sess.py objects` on the R380 printed "container ... looks wrong (count 3816816851)"
  for every kind: its DObjectCon keeps the count at +0x14 and the array at +0x18 (not +8 / +16), and the table
  address was unknown (containers=0).
- r380_names_in_ram: every object name read "?": read_name accepted only HBufC pointers below 0x81000000, the
  R380's kernel heap is at 0x8125xxxx.
- r380_nocatch: the R380 had nocatch (no crash catches) and fatal=0 on a wrong reason ("the kernel runs in UND
  mode"); the vectors are at 0 and quiet, and Kern::Fault is in EKern's RAM copy.
- x_hex_count: `ngage_sess.py x VA 0x40` died with "invalid literal for int() with base 10".
Run: python3 -m unittest -v tests/ngage_r380_objects_test.py
"""
import contextlib
import io
import struct
import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / 'eka1/tools'))
import ngage_run as nr  # noqa: E402


class FakeMem:
    def __init__(self):
        self.w = {}

    def put(self, a, *words):
        for i, v in enumerate(words):
            self.w[a + 4 * i] = v & 0xffffffff

    def name(self, a, s):
        """an HBufC: length word, then UTF-16"""
        b = s.encode('utf-16-le') + b'\0\0'
        b += b'\0' * (-len(b) % 4)
        self.put(a, len(s), *struct.unpack('<%dI' % (len(b) // 4), b))

    def read_words(self, mon, addr, n):
        return [self.w.get(addr + 4 * i, 0) for i in range(n)]


def r380_kernel():
    """Two processes, two threads, laid out as the R380's kernel (offsets from ngage_run.MODELS['r380'])."""
    m = FakeMem()
    M = nr.MODELS['r380']
    table = M['containers']
    pcon, tcon = 0x812580a8, 0x812580dc
    m.put(table, pcon, tcon)
    # DObjectCon {vtable, id, &max, granularity, max, count, array}
    m.put(pcon, 0x8105b50c, 1, pcon + 0x10, 0x10, 0x10, 2, 0x81188000)
    m.put(tcon, 0x8105b50c, 2, tcon + 0x10, 0x10, 0x18, 2, 0x81189000)
    procs, threads = (0x81259000, 0x8125a000), (0x8125b000, 0x8125c000)
    m.put(0x81188000, *procs)
    m.put(0x81189000, *threads)
    for o, nm in zip(procs, ('ehwserv', 'apprun')):
        m.put(o, 0x8102600c, 1, 0, 0, o + 0x100)          # DObject: +16 the name
        m.name(o + 0x100, nm)
    for o, nm, proc in ((threads[0], 'Main', procs[0]), (threads[1], 'tele', procs[1])):
        m.put(o, 0x81025f38, 1, 0, 0, o + 0x100)          # owner (+8) 0, as most R380 threads
        m.name(o + 0x100, nm)
        m.put(o + M['thread_process'], proc)
    return m


class R380Objects(unittest.TestCase):
    def setUp(self):
        self.old = nr.M if hasattr(nr, 'M') else None
        nr.use_model('r380')
        self.mem = r380_kernel()
        self._rw = nr.read_words
        nr.read_words = self.mem.read_words

    def tearDown(self):
        nr.read_words = self._rw

    def run_out(self, f):
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            f(None)
        return buf.getvalue()

    def test_r380_objects_garbage(self):
        out = self.run_out(nr.print_objects)
        self.assertNotIn('looks wrong', out.split('chunks')[0])
        self.assertIn('processes (2)', out)
        self.assertIn('threads (2)', out)

    def test_r380_names_in_ram(self):
        out = self.run_out(nr.print_objects)
        self.assertIn('ehwserv', out)
        self.assertRegex(out, r'tele\s+owner apprun')     # the thread's process from +0x18, not the owner word

    def test_default_container_offsets_unchanged(self):
        """kernels without con_count / con_array still read +8 / +16"""
        nr.use_model('ngageqd')
        m = FakeMem()
        m.put(0x1000, 0, 0, 7, 0, 0x2000)
        nr.read_words = m.read_words
        self.assertEqual(nr.con_header(None, 0x1000), (7, 0x2000))


class R380Catches(unittest.TestCase):
    def test_r380_nocatch(self):
        M = nr.MODELS['r380']
        self.assertNotIn('nocatch', M)
        self.assertNotEqual(M['fatal'], 0)
        rom = REPO / 'eka1/r380/ROM.bin'
        if not rom.exists():
            self.skipTest('no R380 ROM.bin (not in git)')
        # the RAM copy at 0x81000000 is ROM.bin shifted by 0x7FC8B0; Kern::Fault = add r1,r1,#0x10000; b +0; then the body
        off = M['fatal'] - 0x7fc8b0 - 0x80800000
        words = struct.unpack_from('<3I', rom.read_bytes(), off - 8)
        self.assertEqual(words[:2], (0xe2811801, 0xeaffffff))
        self.assertEqual(words[2], 0xe92d4070)                    # push {r4-r6,lr}


class XHexCount(unittest.TestCase):
    def test_x_hex_count(self):
        src = (REPO / 'eka1/tools/ngage_sess.py').read_text()
        self.assertIn("int(a.args[1], 0)", src)


if __name__ == '__main__':
    unittest.main()

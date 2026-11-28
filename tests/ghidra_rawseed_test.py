"""tools/ghidra/rawdec.sh / RawSeed.java: entry points given in thumb mode decode as Thumb.

Slow (headless Ghidra, about a minute); skipped without Ghidra.
"""
import glob
import os
import subprocess
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GHIDRA = glob.glob(os.path.expanduser('~/ghidra_*/support/analyzeHeadless'))


@unittest.skipUnless(GHIDRA, 'headless Ghidra needed')
class RawSeedThumbEntry(unittest.TestCase):
    def test_thumb_entry_without_push_decodes_as_thumb(self):
        # bug: RawSeed disassembled the given entries before setting TMode, so an entry with no push {.., lr}
        # (the 6600 NOS's 0x5289d3bc) came out as ARM ("bad instruction data") and the function was lost
        d = tempfile.mkdtemp(prefix='rawseed-')
        blob = os.path.join(d, 't.bin')
        # 0x1000: movs r0, #1; bx lr; then padding
        open(blob, 'wb').write(b'\x00' * 0x1000 + bytes.fromhex('01207047') + b'\x00' * 0xffc)
        out = os.path.join(d, 't.c')
        subprocess.run([os.path.join(ROOT, 'tools/ghidra/rawdec.sh'), blob, '0x50000000', out, 'thumb',
                        '0x50001000'], env=dict(os.environ, LISTING='1'), check=True, capture_output=True,
                       timeout=600)
        lst = open(out + '.lst').read()
        self.assertRegex(lst, r'50001000\s+2001\s+mov')
        self.assertRegex(lst, r'50001002\s+4770\s+bx lr')


if __name__ == '__main__':
    unittest.main()

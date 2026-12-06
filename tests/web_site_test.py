#!/usr/bin/env python3
"""Checks of the browser build's page (docs/web.md) that need no browser:
- every button and host key of js/models.js has a Linux key code in js/keys.js;
- the Linux codes are the kernel's (spot checks) and unique;
- every model names a QEMU binary that scripts/build-qemu-wasm.sh can make, and a machine our boards register;
- the site holds no file a ROM could hide in (CI publishes only html/js/wasm/css).
Run: python3 tests/web_site_test.py"""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SITE = ROOT / 'src/qemu-ngage/web/site'


def keys():
    body = (SITE / 'js/keys.js').read_text()
    return {k: int(v) for k, v in re.findall(r'(\w+): (\d+)', body)}


def models():
    body = (SITE / 'js/models.js').read_text()
    out = {}
    for m in re.finditer(r"^  (\w+): \{(.*?)^  \},", body, re.S | re.M):
        out[m.group(1)] = m.group(2)
    return out, body


class WebSite(unittest.TestCase):
    def test_button_codes_have_linux_keys(self):
        k = keys()
        _, body = models()
        codes = re.findall(r"\['[^']*', '(\w+)'\]", body)
        self.assertTrue(codes)
        for c in codes:
            self.assertIn(c, k, 'button code %s has no Linux key in keys.js' % c)

    def test_linux_codes(self):
        k = keys()
        for code, lnx in {'Escape': 1, 'Enter': 28, 'KeyA': 30, 'Space': 57, 'F1': 59, 'F11': 87, 'F12': 88,
                          'PageUp': 104, 'Insert': 110, 'NumpadEqual': 117}.items():
            self.assertEqual(k[code], lnx, code)
        self.assertEqual(len(set(k.values())), len(k), 'two codes share a Linux key')

    def test_models_point_at_built_binaries_and_machines(self):
        ms, _ = models()
        self.assertIn('nokia9000', ms)
        script = (ROOT / 'scripts/build-qemu-wasm.sh').read_text()
        targets = set(re.findall(r'^\s+(\w+)\)\s+extra=', script, re.M))
        boards = ''.join(p.read_text() for p in (ROOT / 'src/qemu-ngage/hw').rglob('*.c'))
        for name, m in ms.items():
            qemu = re.search(r"qemu: 'qemu-system-(\w+)'", m).group(1)
            self.assertIn(qemu, targets, name)
            machine = re.search(r"machine: '(\w+)'", m).group(1)
            self.assertIn('MACHINE_TYPE_NAME("%s")' % machine, boards, name)

    def test_drawn_9110_keys_reach_the_board_matrix(self):
        """Every key of the drawn 9110 (js/keyboards.js) gives a scan code the 9110 BIOS table has (nokia9110.c
        e9_matrix), after the board's own remap in e9_key_event: a drawn key that does nothing is a layout bug."""
        k = keys()
        body = (SITE / 'js/keyboards.js').read_text()
        dev = body[body.index('nokia9110: {'):]
        codes = set(re.findall(r"code: '(\w+)'\s*[,}]", dev)) | {'Digit%d' % i for i in range(10)} | \
            {'Key' + c for c in 'QWERTYUIOPASDFGHJKLZXCVBNM'}
        c_src = (ROOT / 'src/qemu-ngage/hw/i386/nokia9110.c').read_text()
        table = c_src[c_src.index('e9_matrix[10][8] = {'):]
        table = table[:table.index('};')]
        matrix = {int(v, 16) for v in re.findall(r'0x([0-9a-f]{2})', table)} - {0}
        # Linux key code -> PC set 1 (QEMU's qnum): equal below 0x59 except the E0 keys
        e0 = {103: 0xc8, 108: 0xd0, 105: 0xcb, 106: 0xcd, 104: 0xc9, 109: 0xd1, 117: 0x59, 110: 0xd2,
              111: 0xd3, 97: 0x9d, 100: 0xb8, 96: 0x9c}
        remap = {0x0e: 0x0d, 0x0c: 0x0e, 0x0d: 0x0e, 0x4a: 0x0e, 0x4e: 0x0e, 0x56: 0x29, 0x36: 0x2a, 0x9d: 0x1d,
                 0xb8: 0x38, 0x9c: 0x1c}
        for c in sorted(codes):
            self.assertIn(c, k, c)
            q = e0.get(k[c], k[c])
            q = remap.get(q, q)
            self.assertIn(q, matrix, '%s (scan %02x) is not a 9110 key' % (c, q))

    def test_model_files_exist(self):
        """Every 'data/NAME' a model fetches is one of our files in src/qemu-ngage/ (the build copies it there)."""
        _, body = models()
        names = re.findall(r"'data/([A-Za-z0-9._-]+)'", body)
        self.assertIn('r380-ose-replies.txt', names)
        for n in names:
            self.assertTrue((ROOT / 'src/qemu-ngage' / n).is_file(), n)

    def test_r380_flip_keys_inside_the_flip(self):
        """The R380's flip keys press points under the flip (left of its window), inside the 360 x 120 screen."""
        body = (SITE / 'js/keyboards.js').read_text()
        r380 = body[body.index('r380: {'):]
        window = int(re.search(r'window: \[(\d+)\]', r380).group(1))
        pts = [(int(x), int(y)) for x, y in re.findall(r'at: \[(\d+), (\d+)\]', r380)]
        self.assertEqual(len(pts), 20)
        for x, y in pts:
            self.assertTrue(0 < x < window and 0 < y < 120, (x, y))

    def test_site_has_only_page_files(self):
        for p in SITE.rglob('*'):
            if p.is_file():
                self.assertIn(p.suffix, ('.html', '.js', '.css'), p)


if __name__ == '__main__':
    unittest.main()

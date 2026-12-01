"""Regressions for the PR #3 review fixes that live in QEMU code (no emulator; the sources are read).

Each test names the bug it guards. The emulator-level checks are the boot checks (tests/ngage-boot-check.py) and
the C unit tests (tests/ngage_sir_test.c, tests/nokia9500_ir_test.c).
Run: python3 tests/ngage_pr3_review_test.py
"""
import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
HW = REPO / 'src/qemu-ngage/hw/arm'
PATCHES = REPO / 'patches/qemu-ngage'


def func(src, name):
    return src.split(name, 1)[1].split('\n}\n', 1)[0]


class IrLink(unittest.TestCase):
    src = (HW / 'ngage_irlink.c').read_text()

    def test_irlink_binds_every_interface(self):
        """an empty LHOST (udp:HOST:PORT@:LPORT) bound 0.0.0.0 (AI_PASSIVE, NULL host): the loopback now"""
        r = func(self.src, 'static struct addrinfo *irlink_resolve(')
        self.assertIn('*host ? host : "127.0.0.1"', r)
        self.assertNotIn('passive ? NULL', r)

    def test_irlink_accepts_any_sender(self):
        """datagrams from any host reached the phone's SIR UART: only the configured peer's host now"""
        r = func(self.src, 'static void irlink_readable(void *opaque)\n{')
        self.assertIn('recvfrom(', r)
        self.assertRegex(r, r'if \(!irlink_from_peer\(l, &from\)\) \{\s*continue;')
        self.assertNotRegex(r, r'\brecv\(')

    def test_bracketed_ipv6(self):
        self.assertIn("host[0] == '['", func(self.src, 'static struct addrinfo *irlink_resolve('))


class Rae5Flash(unittest.TestCase):
    def test_rae5_flash_wiped(self):
        """-M nokia9210i truncated a flash= file of the wrong size to 0 (e.g. the 9210's 4 MB DataFlash image)"""
        r = func((HW / 'nokia9210.c').read_text(), 'static void rae5_doc_init(')
        self.assertNotIn('ftruncate(rae5_blk.fd, 0)', r)
        self.assertRegex(r, r'st\.st_size != 0 && st\.st_size != RAE5_DOC_BYTES\) \{[^}]*exit\(1\);')


class Rm1Camera(unittest.TestCase):
    def test_rm1_cam_dma_len_unbounded(self):
        """the camera sized a g_realloc from the guest's DMA counts (up to 65535 * 65535 * 8, 32-bit overflow)"""
        r = func((HW / 'nokia6630_cam.c').read_text(), 'static uint32_t rm1_cam_dma_len(')
        self.assertIn('uint64_t n = (uint64_t)cen * cfn', r)
        self.assertIn('n > RM1_CAM_DMA_MAX ? RM1_CAM_DMA_MAX', r)

    def test_jpeg_word_packing_bound(self):
        """an odd JPEG length wrote 2 bytes past dst when bytes == 2 * n"""
        self.assertIn('((n + 1) & ~1u) * 2 > bytes', (HW / 'ngage_cam.c').read_text())


class OmapDmaPatches(unittest.TestCase):
    def test_count_registers_only_with_a_counting_board(self):
        """patch 0030 made +0x34/+0x36 answer on every OMAP board (9500, 7710, 6630, N70): only with the hook now"""
        p = (PATCHES / '0030-omap1710-dma-camera.patch').read_text()
        case = p.split('case 0x34:', 1)[1]
        self.assertLess(case.index('if (!omap_dma_count_hook)'), case.index('omap_dma_count_hook(ch->addr[0]'))

    def test_cpc_last_shift_bounded(self):
        p = (PATCHES / '0031-omap-dma-cpc-per-element.patch').read_text()
        self.assertNotIn('+    s->cpc_last |= 1ULL << sync;', p)
        self.assertIn('sync < 64', p)
        self.assertNotIn('patch 0030', p)

    def test_hunk_counts(self):
        """hand-edited patches: every hunk's line counts match its body"""
        for f in sorted(PATCHES.glob('00[23]*.patch')):
            lines = f.read_text().split('\n')
            i = 0
            while i < len(lines):
                m = re.match(r'@@ -\d+(?:,(\d+))? \+\d+(?:,(\d+))? @@', lines[i])
                if not m:
                    i += 1
                    continue
                old, new = int(m.group(1) or 1), int(m.group(2) or 1)
                i += 1
                while old or new:
                    tag = lines[i][:1] if lines[i] else ' '
                    old -= tag in ' -'
                    new -= tag in ' +'
                    i += 1
                self.assertEqual((old, new), (0, 0), f.name)


if __name__ == '__main__':
    unittest.main()

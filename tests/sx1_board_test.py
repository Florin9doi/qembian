"""Checks on the Siemens SX1 board (src/qemu-ngage/hw/arm/siemens_sx1*.c) and the QEMU patches it needs.

Run: python3 tests/sx1_board_test.py
The boot test needs the flash dump (eka1/sx1_rom/, git-ignored) and the built QEMU; it is skipped
without them and takes about 40 s.
"""
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BOARD = REPO / 'src/qemu-ngage/hw/arm/siemens_sx1.c'
PATCHES = REPO / 'patches/qemu-ngage'
QEMU = REPO / 'build/qemu-ngage/build/qemu-system-arm'
FLASH = REPO / 'eka1/sx1/flash.rom'
REPLIES = REPO / 'src/qemu-ngage/sx1-ipc-replies.txt'


def patch(name):
    return next(PATCHES.glob('*-%s.patch' % name)).read_text()


class QemuPatches(unittest.TestCase):
    def test_mpuio_32bit_keypad_read(self):
        """Regression mpuio_32bit_reads_all_keys_held: the bootstrap reads KBR_LATCH with LDR; QEMU
        returned 0 for 32-bit reads (every key held) and the bootstrap took the flash-mode path."""
        p = patch('omap1-mpuio-clkm-32bit-access')
        self.assertIn('+    if (size == 4) {            /* qembian: a 32-bit read of a 16-bit register', p)
        self.assertIn('service-mode keys', p)

    def test_i2c_transmit_underflow(self):
        """Regression i2c_no_xudf: epower.dll waits for XUDF after two bytes of a longer write."""
        self.assertIn('s->stat |= 1 << 10;', patch('omap-i2c-xudf'))

    def test_rtc_fields_follow_writes(self):
        """Regression rtc_year_2104: the kernel sets the RTC (2004) and reads it back at once; the old
        year (26) then 04 on the next tick moved its century to 2104 and its seconds loop never ended."""
        p = patch('omap-rtc-coherent-fields')
        self.assertGreaterEqual(p.count('+        omap_rtc_fields(s);'), 6)
        self.assertIn('from_bcd(value) - 1', p)
        self.assertIn('gmtime_r', p)

    def test_uart_thr_interrupt_is_a_level(self):
        """Regression uart_thre_lost_to_dispatcher_iir_read: the kernel's IRQ dispatcher reads IIR
        before the PDD's ISR; QEMU cleared THRE on that read and no UART2 write ever completed."""
        p = patch('omap-uart-mode')
        self.assertIn('== UART_IIR_THRI && !s->omap_mode', p)

    def test_uart_configuration_mode_b(self):
        """Regression uart_efr_read_as_iir: euart2.pdd reads/writes EFR with LCR = 0xBF."""
        p = patch('omap-uart-mode')
        self.assertIn('s->lcr == 0xbf && addr >= 2 && addr != 3', p)

    def test_flash_wide_access_split(self):
        """Regression flash_e8_lost: medflash.pdd writes 0x50 and 0xE8 with one 32-bit store."""
        p = patch('pflash-cfi01-split-wide-access')
        self.assertIn('len > pfl->bank_width', p)

    def test_flash_query_any_block(self):
        """Regression flash_cfi_query_at_block: the buffer size was read at 0x10A0054 and came back 0."""
        self.assertIn('boff &= 0xff;', patch('pflash-cfi01-query-any-block'))

    def test_flash_write_buffer_property(self):
        self.assertIn('"write-buffer-log2"', patch('pflash-cfi01-write-buffer-size'))

    def test_board_uart_chardev(self):
        self.assertIn('omap1_uart_chr[1] ? omap1_uart_chr[1]', patch('omap1-board-uart-chardev'))


class Board(unittest.TestCase):
    def test_board_uses_the_fixes(self):
        """The board turns on what the patches leave opt-in."""
        src = BOARD.read_text()
        self.assertIn('omap1_uart_omap_mode = 1u << 1;', src)
        self.assertIn('qdev_prop_set_uint8(fl, "write-buffer-log2", 6);', src)
        self.assertIn('"partition-size", SX1_FLASH_PARTITION', src)
        self.assertIn('omap1_uart_chr[1] = sx1_modem_new();', src)

    def test_reply_table_parses(self):
        """Every reply line has a group, a function and hex data (the board exits on a bad line)."""
        for n, line in enumerate(REPLIES.read_text().splitlines(), 1):
            if line.startswith('reply'):
                self.assertRegex(line, r'^reply [0-9a-f]{2} [0-9a-f]{2}( [0-9a-f]{2})?( : (time|([0-9a-f]{2} ?)+))?\s*(#.*)?$',
                                 'line %d' % n)


@unittest.skipUnless(FLASH.exists() and QEMU.exists(), 'flash dump or QEMU build missing')
class Boot(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        log = Path(cls.dir.name) / 'q.log'
        cmd = [str(QEMU), '-M', 'siemens-sx1,isi=%s' % REPLIES, '-bios', str(FLASH), '-rtc', 'base=localtime',
               '-display', 'none', '-serial', 'null', '-monitor', 'none', '-d', 'unimp', '-D', str(log),
               '-trace', 'pflash_write_block_start']
        try:
            subprocess.run(cmd, timeout=float(os.environ.get('SX1_BOOT_SECS', '40')),
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except subprocess.TimeoutExpired:
            pass
        cls.log = log.read_text(errors='replace')

    def test_mux_opens_the_dsy_channels(self):
        """UART2 works both ways: the phone opens DLCI 0, 5 and 4 and gets UAs back."""
        for sabm in ('sx1-mux < 03 3f', 'sx1-mux < 17 3f', 'sx1-mux < 13 3f'):
            self.assertIn(sabm, self.log)
        self.assertIn('sx1-mux > f9 13 73 01 5d f9', self.log)

    def test_dsy_ipc_gets_past_start_up(self):
        """With the reply table the DSY gets to request 09 08 (Starter starts after it)."""
        self.assertIn('sx1-ipc: request 09 08', self.log)

    def test_no_kernel_crash_notice(self):
        """The kernel's crash path sends a 02 0F frame naming the dead process."""
        self.assertNotIn('13 ef 2d 00 02 0f ff 10 00', self.log)

    def test_flash_commands_accepted(self):
        """No command to the C: area is rejected, and buffered writes are at most 64 bytes."""
        bad = [l for l in self.log.splitlines()
               if 'Unimplemented flash cmd' in l and int(re.search(r'offset ([0-9a-f]+)', l).group(1), 16) >= 0x1000000]
        self.assertEqual(bad, [])
        for n in re.findall(r'block write start: bytes:(0x[0-9a-f]+)', self.log):
            self.assertLessEqual(int(n, 16), 0x40)


if __name__ == '__main__':
    unittest.main()

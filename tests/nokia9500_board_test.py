"""Checks on the Nokia 9500 board (src/qemu-ngage/hw/arm/nokia9500*.c) that need no emulator run.

Run: python3 tests/nokia9500_board_test.py
The ROM checks are skipped when the (git-ignored) core ROM is not extracted.
"""
import re
import struct
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BOARD = REPO / 'src/qemu-ngage/hw/arm/nokia9500.c'
KBD = REPO / 'src/qemu-ngage/hw/arm/nokia9500_kbd.c'
ROM = REPO / 'eka1/ra2/core/ROM.bin'


def func(path, name):
    text = path.read_text()
    return text.split(name, 1)[1].split('\n}\n', 1)[0]


class Kbc(unittest.TestCase):
    def test_nothing_sent_at_power_on(self):
        """Regression kbc_lid_byte_at_boot: the controller queued the lid state (0xE0) at reset; the
        lid-open event during start-up stalled EFile's start-up thread (2 processes instead of 9)."""
        body = func(KBD, 'static void kbc_reset(DeviceState *dev)')
        self.assertNotIn('fifo[', body)
        self.assertNotIn('timer_mod', body)
        self.assertIn('cover_open = false', body)


class KeyMap(unittest.TestCase):
    """nokia9500_kbd.c RA2_KEYS: host key -> index into EKeyb's scan-code table ([0x5009E8FC])."""

    def keys(self):
        return {k: int(i) for k, i in re.findall(r'\{ KEY_(\w+), (\d+) \}', KBD.read_text())}

    def test_no_index_twice(self):
        idx = [i for k, i in self.keys().items() if k not in ('MENU',)]   # COMPOSE and MENU share 16
        self.assertEqual(len(idx), len(set(idx)))

    @unittest.skipUnless(ROM.exists(), 'core ROM not extracted')
    def test_letters_and_digits_match_the_rom_table(self):
        rom = ROM.read_bytes()
        table = struct.unpack_from('<I', rom, 0x9E8FC)[0] - 0x50000000
        for key, i in self.keys().items():
            if len(key) == 1 and key.isalnum():
                scan = struct.unpack_from('<H', rom, table + 6 * i)[0]
                self.assertEqual(scan, ord(key), 'KEY_%s -> index %d = scan code %#x' % (key, i, scan))

    def test_release_sets_bit_0(self):
        """byte = index << 1, | 1 on release (EKeyb's key-up path at 0x5009E8A0)."""
        self.assertIn('RA2_KEYS[i].index << 1 | !down', KBD.read_text())


class DspBoot(unittest.TestCase):
    def test_patch_checks_old_word(self):
        body = func(BOARD, 'static void ra2_dsp_boot_patch(void)')
        self.assertIn('0x507f60d4', body)
        self.assertIn('0x1afffffb', body)
        self.assertIn('0xe1a00000', body)

    @unittest.skipUnless(ROM.exists(), 'core ROM not extracted')
    def test_rom_has_the_dsp_boot_wait(self):
        """The patched word is the backward branch of the DSP boot wait (bne 0x507f60c8)."""
        w = struct.unpack_from('<I', ROM.read_bytes(), 0x7f60d4)[0]
        self.assertEqual(w, 0x1afffffb)
        target = 0x507f60d4 + 8 + ((w & 0xffffff) - 0x1000000) * 4
        self.assertEqual(target, 0x507f60c8)


class BalStandin(unittest.TestCase):
    def slots(self):
        body = func(BOARD, 'static void ra2_bal_standin(void)')
        return [(int(o), int(old, 16), sym) for o, old, sym in
                re.findall(r'\{ (\d+), (0x[0-9a-f]+), NGAGE_RA2_BAL_NOS_SYM_(\w+) \}', body)]

    def test_blob_does_not_cover_kept_exports(self):
        """The blob overwrites code at 0x50925ECC: no export left real may start inside it."""
        hdr = (REPO / 'src/qemu-ngage/hw/arm/ngage_ra2_bal_stub.h').read_text()
        size = int(re.search(r'ngage_ra2_bal_nos_stub\[(\d+)\]', hdr).group(1))
        patched = {o for o, _, _ in self.slots()}
        if ROM.exists():
            rom = ROM.read_bytes()
            for o in range(1, 29):
                a = struct.unpack_from('<I', rom, 0x926bc0 + 4 * (o - 1))[0]
                if o not in patched:
                    self.assertFalse(0x50925ecc <= a < 0x50925ecc + size, 'export %d' % o)

    @unittest.skipUnless(ROM.exists(), 'core ROM not extracted')
    def test_old_slot_values_match_rom(self):
        rom = ROM.read_bytes()
        for o, old, _ in self.slots():
            self.assertEqual(struct.unpack_from('<I', rom, 0x926bc0 + 4 * (o - 1))[0], old, 'export %d' % o)


class Partitions(unittest.TestCase):
    def test_c_drive_is_partition_0(self):
        """Regression c_drive_partition: C: was on partition 2; EFile mounts partition 0 (blank ->
        KErrCorrupt -> EStart's format query waiting for a key)."""
        text = BOARD.read_text()
        table = text.split('static Ra2Part ra2_parts_9500[] = {', 1)[1].split('};', 1)[0]
        rows = [r for r in table.splitlines() if r.strip().startswith('{')]
        self.assertIn('RA2n6270.u18', rows[0])


NEED_ROM = unittest.skipUnless(ROM.exists(), 'eka1/ra2/core/ROM.bin not extracted')


def rom_word(rom, va):
    return struct.unpack_from('<I', rom, va - 0x50000000)[0]


class Ra2Irda(unittest.TestCase):
    """IrDA (docs/research/ra2-irda.md): Euart3.pdd drives OMAP UART3 in SIR mode; nokia9500_ir.h (unit test
    tests/nokia9500_ir_test.c) + the glue in nokia9500.c + QEMU patch 0030 (CPC per element)."""

    def test_board_wires_it(self):
        self.assertIn('ra2_ir_port_init(', func(BOARD, 'static void ra2_devices_9500('))
        init = func(BOARD, 'static void ra2_ir_port_init(')
        self.assertIn('mpu->ih[0], OMAP_INT_UART3', init)
        self.assertIn('mpu->drq[RA2_IR_DRQ_TX]', init)
        self.assertIn('mpu->drq[RA2_IR_DRQ_RX]', init)
        self.assertIn('omap_dma_cpc_last(mpu->dma, RA2_IR_DRQ_RX)', init)
        self.assertIn('object_class_property_add_str(oc, "irda"', BOARD.read_text())
        h = (REPO / 'src/qemu-ngage/hw/arm/nokia9500_ir.h').read_text()
        self.assertIn('#define RA2_IR_DRQ_TX    18', h)
        self.assertIn('#define RA2_IR_DRQ_RX    19', h)

    def test_ir_link_rx_reentry(self):
        """Regression ir_link_rx_reentry: a frame from the link raised the RX DMA request, QEMU's DMA read RHR at
        once, and the MMIO handler kicked the link, which fed the same datagram again: every frame reached the
        phone twice (the 9500 connected to ngage_irsend.py, then sent DISC). No kick while the link hands over."""
        self.assertIn('!p->in_link_rx &&', func(BOARD, 'static void ra2_ir_after('))
        rx = func(BOARD, 'static void ra2_ir_link_rx(')
        self.assertLess(rx.index('p->in_link_rx = true'), rx.index('ra2_ir_line_rx('))
        self.assertLess(rx.index('ra2_ir_line_rx('), rx.index('p->in_link_rx = false'))

    def test_ir_tx_at_wire_end(self):
        """Regression ir_tx_at_wire_end: frames went to the link at once while the phone's echo (and so its
        9600 -> 115200 switch after UA) came after the wire time; ngage_irsend.py answered at 115200 into a
        phone still at 9600 and the link stalled. The frame goes out at the echo."""
        self.assertNotIn('ngage_irlink_tx', func(BOARD, 'static void ra2_ir_cb_send('))
        ex = func(BOARD, 'static void ra2_ir_echo_expire(')
        self.assertLess(ex.index('ngage_irlink_tx'), ex.index('ra2_ir_echo('))

    def test_dma_extra_element_after_drq_drop(self):
        """Regression dma_extra_element_after_drq_drop: QEMU's element-synced DMA ran one more element after the
        element that emptied the UART's FIFO (setup deactivated the channel, the transfer still ran): the RX
        buffer got frame + 1 byte, Euart3.pdd's count came out one high, and a 2052-byte frame (the first full
        OBEX packet from ngage_irsend.py) exceeded its 0x802 limit and was delivered empty ("the other device
        cancelled the transfer"). Patch 0031: an opt-in channel whose request has dropped moves nothing."""
        pt = (REPO / 'patches/qemu-ngage/0031-omap-dma-cpc-per-element.patch').read_text()
        self.assertIn('+    if (omap_dma_cpc_elem(s, ch) && !(s->dma->drqbmp & (1ULL << ch->sync))) {', pt)
        self.assertIn('+        dma->bytes = 0;', pt)
        self.assertIn('+    if (!bytes) {', pt)          # the do-while in transfer_generic would move one

    def test_patch_0031_is_opt_in(self):
        """CPC per element only for the requests the board names: the XBUS poller (UART2 RX) keeps patch 0010"""
        pt = (REPO / 'patches/qemu-ngage/0031-omap-dma-cpc-per-element.patch').read_text()
        self.assertIn('void omap_dma_cpc_last(struct soc_dma_s *dma, int sync)', pt)
        self.assertIn('if (cpc_elem) {', pt)
        self.assertNotIn('OMAP_DMA_UART2', BOARD.read_text().split('omap_dma_cpc_last(mpu->dma', 1)[1][:40])

    @NEED_ROM
    def test_rom_tx_length_is_buffer_minus_one(self):
        """StartTx: TXFL = descriptor length - 1 (byte 0 is the XBOF count), the DMA gets the same count"""
        rom = ROM.read_bytes()
        self.assertEqual(rom_word(rom, 0x5011BBD4), 0xE2488001)     # sub r8, r8, #1
        self.assertEqual(rom_word(rom, 0x5011BCE4), 0xE1A01008)     # mov r1, r8 -> TX DMA count
        self.assertEqual(rom_word(rom, 0x5011C450), 0xE2801001)     # add r1, r0, #1: source = buffer + 1

    @NEED_ROM
    def test_rom_rx_count_from_cpc(self):
        """RX handler: bytes stored by DMA = (channel +0x18 & 0xFFF) + 1, i.e. CPC = the last element's address"""
        rom = ROM.read_bytes()
        self.assertEqual(rom_word(rom, 0x5011BEDC), 0xE3800018)     # orr r0, r0, #0x18 (CPC)
        self.assertEqual(rom_word(rom, 0x5011BEEC), 0xE2844001)     # add r4, r4, #1

    @NEED_ROM
    def test_rom_echo_path(self):
        """IIR bit 2 with the TX busy flag set sends the next frame (0x5011BE74 -> 0x5011BB08); ACREG's per-baud
        values never set DIS_IR_RX (bit 5), so the receiver hears the phone's own frames"""
        rom = ROM.read_bytes()
        self.assertEqual(rom_word(rom, 0x5011BE74), 0xE5963008)     # ldr r3, [r6, #8] (TX busy)
        self.assertEqual(rom_word(rom, 0x5011BE84), 0xEBFFFF1F)     # bl 0x5011BB08
        for va in range(0x5011CF10, 0x5011CF48, 4):
            self.assertEqual(rom_word(rom, va) & 0x20, 0, hex(va))

    @NEED_ROM
    def test_rom_baud_divisors(self):
        """divisor = 115200 / baud: TBps 9600 (index 14) -> 12, 115200 (index 18) -> 1"""
        rom = ROM.read_bytes()
        self.assertEqual(rom_word(rom, 0x5011CE9C + 14 * 4), 12)
        self.assertEqual(rom_word(rom, 0x5011CE9C + 18 * 4), 1)


class RtcUtc(unittest.TestCase):
    """Regression rtc_local_time_plus_host_offset (H-ra2-rtc-utc): QEMU's OMAP1 RTC registers read local time + the
    host offset (-rtc base=localtime, then localtime_r()); the 9500 / 9300 add the Home city's offset to the RTC,
    and the Desk showed local + 4 h on a UTC+2 host (Monday 02:20 at Sunday 22:20). The board, not QEMU: the
    process time zone is UTC on these phones, set at init (the phone reads the RTC before its first tick)."""

    def test_utc_time_zone_on_9500_family(self):
        f = func(BOARD, 'static void ra2_rtc_utc_init(void)')
        self.assertIn('setenv("TZ", "UTC0", 1);', f)
        self.assertIn('tzset();', f)
        self.assertIn('ra2_rtc_utc_init();', func(BOARD, 'static void ra2_devices_9500('))
        self.assertNotIn('ra2_rtc_utc_init', func(BOARD, 'static void ra2_devices_7710('))

    def test_no_qemu_rtc_patch(self):
        for p in (REPO / 'patches/qemu-ngage').glob('*.patch'):
            self.assertNotIn('omap_rtc', p.read_text(errors='replace'), p.name)


if __name__ == '__main__':
    unittest.main()

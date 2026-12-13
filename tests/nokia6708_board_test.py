"""Checks on the Nokia 6708 board (src/qemu-ngage/hw/arm/nokia6708.c), its modem peer (nokia6708_modem.c,
nokia6708_mux.c: tests/n6708_modem_test.c), its flash builder (eka1/tools/n6708_flash.py) and the QEMU patches it
needs.

Run: python3 tests/nokia6708_board_test.py
The boot test needs the firmware's flash image (eka1/n6708/flash.img, git-ignored: eka1/README.md) and the
built QEMU; it is skipped without them and takes about 30 s.
"""
import importlib.util
import socket
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BOARD = REPO / 'src/qemu-ngage/hw/arm/nokia6708.c'
MODEM = REPO / 'src/qemu-ngage/hw/arm/nokia6708_modem.c'
PATCHES = REPO / 'patches/qemu-ngage'
QEMU = REPO / 'build/qemu-ngage/build/qemu-system-arm'
IMAGES = REPO / 'eka1/n6708'

spec = importlib.util.spec_from_file_location('n6708_flash', REPO / 'eka1/tools/n6708_flash.py')
nf = importlib.util.module_from_spec(spec)
spec.loader.exec_module(nf)


def patch(name):
    return next(PATCHES.glob('*-%s.patch' % name)).read_text()


def fake_set(d, version='KONBTEST', rom_size=0x200000, rom_base=0x50000000):
    """A synthetic flash set: a ROM with a TRomHeader, two LFFS halves, an IPL; each file with the 5-byte trailer."""
    rom = bytearray(b'\x11' * rom_size)
    rom[0:4] = struct.pack('<I', 0xEA000086)
    struct.pack_into('<2I', rom, 0x8C, rom_base, rom_size)
    tr = b'\xff\x01\x02\x03\x04'
    (d / f'{version}.img').write_bytes(bytes(rom) + tr)
    (d / f'{version}.cb1').write_bytes(b'\x22' * nf.CB_SIZE + tr)
    (d / f'{version}.cb2').write_bytes(b'\x33' * nf.CB_SIZE + tr)
    (d / f'{version}.ipl').write_bytes(b'\x44' * 0x7000)
    return version


class FlashBuilder(unittest.TestCase):
    def test_layout(self):
        """ROM at 1 MB (the bootstrap's memory table), LFFS halves at 32 MB and 48 MB (CS1), trailers dropped."""
        with tempfile.TemporaryDirectory() as t:
            t = Path(t)
            v = fake_set(t)
            nf.build(t, t / 'out', v)
            fl = (t / 'out/flash.img').read_bytes()
            self.assertEqual(len(fl), 64 << 20)
            self.assertEqual(fl[0:0x7000], b'\x44' * 0x7000)
            self.assertEqual(fl[0x7000:nf.ROM_AT], b'\xff' * (nf.ROM_AT - 0x7000))
            self.assertEqual(fl[nf.ROM_AT:nf.ROM_AT + 4], struct.pack('<I', 0xEA000086))
            self.assertEqual(fl[nf.ROM_AT + 0x200000 - 1], 0x11)          # last ROM byte, not the trailer
            self.assertEqual(fl[nf.ROM_AT + 0x200000], 0xff)
            self.assertEqual(fl[0x02000000], 0x22)
            self.assertEqual(fl[0x02000000 + nf.CB_SIZE - 1], 0x22)
            self.assertEqual(fl[0x02000000 + nf.CB_SIZE], 0x33)
            self.assertEqual(fl[-1], 0x33)
            self.assertEqual((t / 'out/ROM.bin').stat().st_size, 0x200000)

    def test_rejects_a_rom_that_is_not_eka1_at_0x50000000(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t)
            v = fake_set(t, rom_base=0x80000000)
            with self.assertRaises(SystemExit):
                nf.build(t, t / 'out', v)

    def test_rejects_a_short_lffs_half(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t)
            v = fake_set(t)
            (t / f'{v}.cb2').write_bytes(b'\x33' * 100)
            with self.assertRaises(SystemExit):
                nf.build(t, t / 'out', v)


class QemuPatches(unittest.TestCase):
    def test_flash_id_byte_lanes(self):
        """Regression medlffs_id_read_0d0d: medlffs.pdd reads the device code as bytes at offsets 2 and 3; QEMU gave
        the low byte for both (0x0D0D for 0x880D), medlffs refused the chip (KErrNotSupported) and its clean-up
        unbound a never-bound interrupt: Kern::Fault PLAT 19."""
        p = patch('pflash-cfi01-byte-lane-reads')
        self.assertIn('extract32(ret, 8 * (offset & (pfl->bank_width - 1)), 8 * width)', p)
        self.assertIn('"byte-lane-reads"', p)
        self.assertIn('pfl->byte_lane_reads &&', p)          # opt-in: other boards unchanged

    def test_1610_lcdc_opt_in(self):
        """The 6708's display is the OMAP LCD controller, which the 1610 path dropped for the 6630 (0023)."""
        p = patch('omap1610-lcdc-opt-in')
        self.assertIn('if (!is_1610 || omap1610_lcdc) {', p)

    def test_setarm_idle_rmw_halts(self):
        """Regression setarm_idle_rmw_halts: QEMU kept ARM_IDLECT1's SETARM_IDLE (bit 11) after the idle loop set it, so
        the kernel's delay loop (a read-modify-write of IDLECT1, 100 calls per I2C byte from poweric.dll) halted the
        CPU until the next interrupt each time, with the kernel locked: no DFC ran, the keypad was dead and start-up
        stalled behind the splash."""
        p = patch('omap-clkm-setarm-idle-once')
        self.assertIn('s->clkm.arm_idlect1 = value & (omap_clkm_setarm_idle_once ? 0x07ff : 0x0fff);', p)
        self.assertIn('extern bool omap_clkm_setarm_idle_once;', p)     # opt-in: other boards unchanged

    def test_uart1_board_chardev(self):
        """The modem peer sits on UART1; unset, UART1 keeps serial_hd(0) (other boards unchanged)."""
        p = patch('omap1-uart1-board-chardev')
        self.assertIn('omap1_uart_chr[0] ? omap1_uart_chr[0] : serial_hd(0)', p)


class Board(unittest.TestCase):
    def test_board_uses_the_fixes(self):
        src = BOARD.read_text()
        self.assertIn('qdev_prop_set_bit(fl, "byte-lane-reads", true);', src)
        self.assertIn('omap1610_lcdc = true;', src)
        self.assertIn('qdev_prop_set_uint16(fl, "id1", 0x880d);', src)
        self.assertIn('omap_clkm_setarm_idle_once = true;', src)

    def test_keys_seen_on_screen(self):
        """The keypad as found on the home screen and in the dialer (2026-12-14): rows 1-4 x columns 0-2 = 1..9, *,
        0, # (host digits, * and F10); the arrows and Enter on 2 / 8 / 4 / 6 / 5 (UIQ's four-way); the side keys
        (A5 / A6, the language list's up / down) on PgUp / PgDn; Send = F3; the power key (MPUIO input 1, not in
        the matrix) = F12. The keypad handler is registered."""
        src = BOARD.read_text()
        for line in ('{ KEY_1, 1, 0 }', '{ KEY_5, 2, 1 }', '{ KEY_9, 3, 2 }', '{ KEY_0, 4, 1 }',
                     '{ KEY_KPASTERISK, 4, 0 }', '{ KEY_F10, 4, 2 }',
                     '{ KEY_UP, 1, 1 }', '{ KEY_DOWN, 3, 1 }', '{ KEY_LEFT, 2, 0 }', '{ KEY_RIGHT, 2, 2 }',
                     '{ KEY_ENTER, 2, 1 }', '{ KEY_PAGEUP, 0, 2 }', '{ KEY_PAGEDOWN, 0, 3 }', '{ KEY_F3, 1, 3 }'):
            self.assertIn(line, src)
        self.assertIn('if (evt->key.key == KEY_F12) {', src)
        self.assertIn('qemu_set_irq(omap_mpuio_in_get(n6708_mpu->mpuio)[1], evt->key.down);', src)
        self.assertIn('qemu_input_handler_register(NULL, &n6708_key_handler)', src)
        self.assertIn('omap_mpuio_key(n6708_mpu->mpuio', src)

    def test_i2c_queue_pool_null(self):
        """Regression i2c_queue_pool_null: ei2c.dll drives a byte-register I2C master at 0xFFFB3800; QEMU's 16-bit
        OMAP1510 I2C ignored its accesses, so queued transfers never got the Lv2_I2C interrupt, ei2c's request pool
        ran out and it wrote through NULL (kernel fault 0x10000009, ~240 s after power-on). The board maps its own
        model over it, on IH2 line 4."""
        src = BOARD.read_text()
        self.assertIn('memory_region_add_subregion_overlap(sys, 0xfffb3800, i2c, 1);', src)
        self.assertIn('qdev_get_gpio_in(mpu->ih[1], OMAP_INT_I2C)', src)

    def test_dpll_locked_at_reset(self):
        """Regression bootstrap_dpll_lock_spin: the core's bootstrap waits for DPLL1 LOCK before reprogramming it
        (0x00100330); QEMU resets the DPLL unlocked, the skipped boot loader would have locked it."""
        src = BOARD.read_text()
        self.assertIn('address_space_stw_le(&address_space_memory, 0xfffecf00, 0x2a30', src)
        self.assertIn('qemu_register_reset(n6708_reset, NULL);', src)


class Modem(unittest.TestCase):
    def test_host_unit_test(self):
        """tests/n6708_modem_test.c: FCS and frames as the phone builds them, escapes, the AT table."""
        with tempfile.TemporaryDirectory() as t:
            exe = Path(t) / 'n6708_modem_test'
            glib = subprocess.run(['pkg-config', '--cflags', '--libs', 'glib-2.0'], capture_output=True,
                                  text=True, check=True).stdout.split()
            subprocess.run(['cc', '-std=gnu11', '-Wall', '-Werror', '-I', str(REPO / 'tests/ngage_shim'), '-o', str(exe),
                            str(REPO / 'tests/n6708_modem_test.c'),
                            str(REPO / 'src/qemu-ngage/hw/arm/nokia6708_mux.c')] + glib, check=True)
            out = subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout
            self.assertIn('OK', out)

    def test_i2c_host_unit_test(self):
        """tests/n6708_i2c_test.c: polled and queued transfers of the I2C master, its interrupt, bounds."""
        with tempfile.TemporaryDirectory() as t:
            exe = Path(t) / 'n6708_i2c_test'
            glib = subprocess.run(['pkg-config', '--cflags', '--libs', 'glib-2.0'], capture_output=True,
                                  text=True, check=True).stdout.split()
            subprocess.run(['cc', '-std=gnu11', '-Wall', '-Werror', '-I', str(REPO / 'tests/ngage_shim'), '-o', str(exe),
                            str(REPO / 'tests/n6708_i2c_test.c'),
                            str(REPO / 'src/qemu-ngage/hw/arm/nokia6708_i2c.c')] + glib, check=True)
            out = subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout
            self.assertIn('OK', out)

    def test_tsc_host_unit_test(self):
        """tests/n6708_tsc_test.c: the TSC2301's commands, pen scan, pen-up read-back, port scan (regression
        port_scan_aux_no_dav), stop / reset, the calibration inverse."""
        with tempfile.TemporaryDirectory() as t:
            exe = Path(t) / 'n6708_tsc_test'
            subprocess.run(['cc', '-std=gnu11', '-Wall', '-Werror', '-o', str(exe),
                            str(REPO / 'tests/n6708_tsc_test.c'),
                            str(REPO / 'src/qemu-ngage/hw/arm/nokia6708_tsc.c')], check=True)
            out = subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout
            self.assertIn('OK', out)

    def test_board_wires_the_modem(self):
        src = BOARD.read_text()
        self.assertIn('omap1_uart_chr[0] = n6708_modem_new();', src)
        self.assertIn('n6708_modem_set_power(omap1_uart_chr[0], true);', src)

    def test_uart1_thr_edge_write_stall(self):
        """Regression uart1_thr_edge_write_stall: Ecmux's second write (ATE0Q0V1) never left the UART: its driver
        treats the THR interrupt as a level (OMAP UART), QEMU's 16550 cleared it on the IIR read. The board turns
        the OMAP behaviour (patch 0036) on for UART1 too."""
        self.assertIn('omap1_uart_omap_mode = 1u << 0 | 1u << 1;', BOARD.read_text())

    def test_m32_failure_no_ready_line(self):
        """Regression m32_failure_no_ready_line: after the language choice the phone showed M32Failure.jpg: the
        modem power-on (GPIO 9 pulse) waits for MPUIO input 2 ("Armio_Bit2"), which nothing raised."""
        src = BOARD.read_text()
        self.assertIn('qdev_connect_gpio_out(mpu->gpio, 9, qemu_allocate_irq(n6708_m32_pwrkey, NULL, 0));', src)
        self.assertIn('qemu_irq_raise(omap_mpuio_in_get(n6708_mpu->mpuio)[2]);', src)

    def test_modem_answers_while_off(self):
        """Regression modem_answers_while_off: the peer answered Ecmux's "already running?" probe before the
        power-on, so the phone sent AT$POWEROFF to a modem it had not started. Off, the modem hears nothing."""
        src = MODEM.read_text()
        self.assertIn('if (!m->on) {', src)
        self.assertIn('m->on = false;', src)

    def test_tsy_first_read_30_bytes(self):
        """Regression tsy_first_read_30_bytes: QG2.TSY reads 30 bytes from each MUXCOMM port before it sends
        anything; a 6-byte "OK" left it waiting forever. The modem's first words are exactly 30 bytes."""
        hello = '\r\nOK\r\n' * 5
        self.assertEqual(len(hello), 30)
        self.assertIn('#define N6708_HELLO "' + hello.replace('\r', '\\r').replace('\n', '\\n') + '"',
                      MODEM.read_text())

    def test_tele_start_step_race_reply_delay(self):
        """Regression tele_start_step_race: with answers ~1 ms after each command, Tele.app's start-up step
        (the etelqext request 0x232B completed by QG2.TSY) was lost in about half the boots and QStart waited on
        TELE_1_SEM forever (once QG2.TSY even completed a null handle: Etel Fault 11). Answers leave 20 ms
        after the command by default (N6708_REPLY_MS)."""
        src = MODEM.read_text()
        self.assertIn('return e ? atoi(e) : 20;', src)
        self.assertIn('+ MAX(1, modem_reply_ms())', src)

    def test_registration_reported_after_cops(self):
        """After AT+COPS=0 the modem reports its registration in the long form QG2.TSY asked for (+CREG=2),
        on the channel that asked; N6708_URC= (empty) turns it off."""
        src = MODEM.read_text()
        self.assertIn('#define N6708_REG_URC "+CREG: 1,\\"0001\\",\\"0001\\""', src)
        self.assertIn('strstr(cmd, "+COPS=0")', src)
        self.assertIn('!urc[0]', src)


def monitor(path, cmd):
    s = socket.socket(socket.AF_UNIX)
    s.connect(str(path))
    s.settimeout(5)
    time.sleep(0.2)
    s.recv(65536)
    s.sendall(cmd.encode() + b'\n')
    time.sleep(0.5)
    out = s.recv(65536).decode(errors='replace')
    s.close()
    return out


@unittest.skipUnless(QEMU.exists() and (IMAGES / 'flash.img').exists(), 'needs the built QEMU and eka1/n6708/flash.img')
class Boot(unittest.TestCase):
    def test_boots_past_medlffs_to_the_splash(self):
        """Regression medlffs_id_read_0d0d and bootstrap_dpll_lock_spin, end to end: the kernel starts, medlffs
        accepts the flash (no crash report on UART3: "Dump info to ram"), and the LCD controller is programmed
        for 208x320."""
        with tempfile.TemporaryDirectory() as t:
            t = Path(t)
            mon = t / 'mon'
            p = subprocess.Popen([str(QEMU), '-M', 'nokia6708,ppm=%s' % IMAGES, '-display', 'none',
                                  '-serial', 'null', '-serial', 'null', '-serial', 'file:%s' % (t / 'u3'),
                                  '-monitor', 'unix:%s,server,nowait' % mon],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                time.sleep(25)
                lcd = monitor(mon, 'xp /3wx 0xfffec004')
            finally:
                p.kill()
                p.wait()
            self.assertNotIn('Dump info', (t / 'u3').read_text(errors='replace'))
            words = [int(w, 16) for w in lcd.split(':', 1)[1].split()[:3]]
            self.assertEqual((words[0] & 0x3ff) + 1, 208)     # timing0 PPL
            self.assertEqual((words[1] & 0x3ff) + 1, 320)     # timing1 LPP

    def test_keypad_moves_the_language_list(self):
        """Regression setarm_idle_rmw_halts, end to end: on a fresh C: the language list shows (about 70 s) and Down
        moves its selection (ekeyb's scan runs in a DFC, so this fails when DFCs are held back)."""
        with tempfile.TemporaryDirectory() as t:
            t = Path(t)
            mon = t / 'mon'
            p = subprocess.Popen([str(QEMU), '-M', 'nokia6708,ppm=%s' % IMAGES, '-display', 'none',
                                  '-serial', 'null', '-serial', 'null', '-serial', 'null',
                                  '-monitor', 'unix:%s,server,nowait' % mon],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                time.sleep(80)
                monitor(mon, 'screendump %s' % (t / 'a.ppm'))
                monitor(mon, 'sendkey down 400')
                time.sleep(3)
                monitor(mon, 'screendump %s' % (t / 'b.ppm'))
            finally:
                p.kill()
                p.wait()
            a, b = (t / 'a.ppm').read_bytes(), (t / 'b.ppm').read_bytes()
            self.assertEqual(len(a), len(b))
            self.assertGreater(sum(x != y for x, y in zip(a, b)), 1000)

    def test_modem_link_comes_up(self):
        """Regressions m32_failure_no_ready_line, uart1_thr_edge_write_stall, tsy_first_read_30_bytes, end to end:
        after the language choice the phone powers the modem on, starts the 07.10 mux and QG2.TSY sends its AT
        start-up on DLCI 1 (AT+CGMI). Then regressions bare_cr_unanswered and cops_chain_unanswered: QG2.TSY's
        network selection (+COPS=0, a bare CR) completes and it asks the operator in all three formats. About
        200 s."""
        with tempfile.TemporaryDirectory() as t:
            t = Path(t)
            mon = t / 'mon'
            log = t / 'qemu.log'
            p = subprocess.Popen([str(QEMU), '-M', 'nokia6708,ppm=%s' % IMAGES, '-display', 'none',
                                  '-serial', 'null', '-serial', 'null', '-serial', 'null', '-d', 'unimp', '-D', str(log),
                                  '-monitor', 'unix:%s,server,nowait' % mon],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                time.sleep(80)
                monitor(mon, 'sendkey ret 400')
                time.sleep(3)
                monitor(mon, 'sendkey ret 400')
                deadline = time.time() + 150
                while time.time() < deadline and '+COPS: 0,2,"00101"' not in log.read_text(errors='replace'):
                    time.sleep(3)
            finally:
                p.kill()
                p.wait()
            text = log.read_text(errors='replace')
            self.assertIn('n6708-m32: modem running', text)
            self.assertIn('n6708-at 0< AT+CMUX=1,0,5,512', text)
            self.assertIn('n6708-at 1< AT+CGMI', text)
            self.assertIn('n6708-at 1< \n', text)                        # the bare CR, answered
            self.assertIn('n6708-at 1< AT+COPS=3,2;+COPS?', text)
            self.assertIn('+COPS: 0,2,"00101"', text)


if __name__ == '__main__':
    unittest.main()

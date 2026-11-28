"""The 6600's own NOS on -M nokia6600,nos=real (descrambled ROM, docs/research/dct4-nos-descrambling.md).

Slow (a 75 s boot); run with NOSREAL=1. Needs the 6600 ROM.bin (git-ignored) and build/qemu-ngage.
One boot; each test is the regression test for one bug found on the way (docs/hacks.md H-nos-*).
"""
import os
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'eka1', 'tools'))
ROM = os.path.join(ROOT, 'eka1', 'nhl10', 'output', 'rom', 'ROM.bin')
QEMU = os.path.join(ROOT, 'build', 'qemu-ngage', 'build', 'qemu-system-arm')


@unittest.skipUnless(os.environ.get('NOSREAL') and os.path.exists(ROM) and os.path.exists(QEMU),
                     'NOSREAL=1, the 6600 ROM.bin and build/qemu-ngage needed')
class NosReal(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        import nos_descramble as nd
        cls.tmp = tempfile.mkdtemp(prefix='nosreal-')
        cls.rom = os.path.join(cls.tmp, 'ROM.bin')
        open(cls.rom, 'wb').write(nd.descramble(open(ROM, 'rb').read(), *nd.NHL10_RANGE))
        cls.name = 'nosreal-test'
        subprocess.run([sys.executable, os.path.join(ROOT, 'eka1/tools/ngage_run.py'), '--model', 'nokia6600',
                        '--rom', cls.rom, '--nos', 'real', '--secs', '75', '--name', cls.name],
                       cwd=ROOT, capture_output=True, timeout=300)
        cls.serial = open(os.path.join(ROOT, 'build/ngage', cls.name + '.serial'), errors='replace').read()
        cls.log = open(os.path.join(ROOT, 'build/ngage', cls.name + '.log'), errors='replace').read()

    def test_clock_status_bit25_nos_passes_its_poll(self):
        # bug: 0x0C120020 answered without bit 25; the NOS (0x52889e84) polled it for ever before its PMM set-up
        self.assertIn('PMM memory mapping end', self.serial)

    def test_sleep_clock_calibration_no_divide_by_zero(self):
        # bug: 0x0C150112/0x0C150114 read 0; the NOS's clock calibration (0x5289d3bc) divided 0/0 and EUser
        # panicked the Supervisor (USER-EXEC 3) right after the PMM set-up
        self.assertIn('ngage: R 0c150114 2 00001000', self.log)
        self.assertIn('MTC:SU:main()', self.serial)

    def test_pll_lock_bit(self):
        # bug: the NOS's PLL 0x0C148000 had no lock bit; 0x52a566a2 polled bit 0 for ever (Hw_pll.c)
        self.assertIn('ngage: R 0c148000 2 00002491', self.log)

    def test_ppm_boot_segment_keeps_descrambled_nos_head(self):
        # bug: the PPM boot-block segment (flash 0x164..0xFFFF) was copied over the descrambled image and put the
        # scrambled NOS head back at 0xA000; the DSP image header there failed Hw_conf.c:1053
        self.assertNotIn('DSP_RESET_VECTOR_MAX_SIZE', self.serial)

    def test_armv5_bx_pc_at_halfword_address(self):
        # bug: QEMU raised a PC alignment fault for the NOS's Thumb "bx pc" at 0x52964416 (ARM at 0x52964418 on a
        # v5 core, patches/qemu-ngage/0028); the kernel faulted in abort mode before MTC:SU:ANOTHER_ID_DEF
        self.assertIn('MTC:SU:ANOTHER_ID_DEF', self.serial)

    def test_internal_rom_routine_returns(self):
        # bug: nothing at 0x0C000000 (the UPP's internal ROM); the NOS's call to 0x580003DF ran zeros from the
        # catch-all into an undefined instruction (H-nos-irom)
        self.assertIn('Monitor:/ Trace activation control data is initialized!', self.serial)

    def test_fbus_transmit_buffer_empty(self):
        # bug: FBUS status 0x0C150504 without bit 8; Fbus_drv.c:502 asserted (HW_FBUS_TX_BUFF_EMPTY)
        self.assertNotIn('HW_FBUS_TX_BUFF_EMPTY', self.serial)

    def test_fbus_tx_interrupt_served(self):
        # bug: the FBUS "word sent" interrupt (0x0C1500BA bit 0x2, CTSI FIQ group, intc source 26) was unmodelled;
        # the NOS's first FBUS frame never finished (0x800C26F8 stayed 1) and its FBUS sleep voter vetoed sleep for
        # ever (H-nos-fbus-tx). The second word is written from that interrupt.
        self.assertIn('FBUS TX interrupt served', self.log)

    def test_fiq_status_does_not_hide_source_26(self):
        # bug: 0x0C120050 (the kernel FIQ handler's write-1-to-clear status) kept its init value 7 in the catch-all;
        # every FIQ took the timer-3 branch and source 26 stormed: the boot froze after MTC:SU:ANOTHER_ID_DEF
        # (H-nos-fiq-status)
        self.assertIn('TRtcQueue::Add: 4', self.serial)
        self.assertIn('FBUS TX interrupt served', self.log)

    def test_sim_atr_reported_through_fiq_deferral(self):
        # bug: the SIM driver reads the ATR in FIQ context and defers "ATR complete" (0x52900abd) through
        # 0x52ab0050, which raises CTSI status-1 bit 13; without that source the call never ran, the L2 timed out,
        # deactivated and retried 4 times with a good card (H-nos-softirq, H-nos-sim)
        self.assertIn('ngage-sim: > A0A4000002 7F20', self.log)

    def test_sim_card_supply_kept_after_atr(self):
        # bug: the card was switched off when UEM reg 0x08 bit 0x01 cleared; after a good ATR the NOS writes 0x08 there
        # (supply bit 0x08 kept), so the card stopped answering before the first SELECT (H-nos-sim)
        self.assertNotIn('ngage-sim: card off (UEM 08 = 0008)', self.log)
        self.assertIn('A0B0000009 < 080910101032547698', self.log)      # EF IMSI read

    def test_sim_tx_ignored_without_card_power(self):
        # bug: the UART init writes 0x7C to the data register before the card is powered; it left "transmitting"
        # set for ever and every card byte waited behind it (H-nos-sim)
        self.assertIn('ngage-sim: reset -> ATR', self.log)
        self.assertLessEqual(self.log.count('ngage-sim: reset -> ATR'), 2)     # the stuck case retried 4 times

    def test_sim_long_reply_read_whole(self):
        # bug: an empty RX FIFO read returned 0xFF; the NOS reads replies checked for a procedure byte as 2 bytes, then
        # batches of 16 with the threshold left at 1, so a 176-byte READ RECORD (EF SMS) ended after 43 real bytes and
        # the rest ran into the next commands, which the card refused (6E00) (H-nos-sim)
        self.assertNotIn('< 6E00', self.log)

    def test_system_type_kept_in_0c150002(self):
        # bug: 0x5289cd4c's plain 0x0002 store wiped the system type in 0x0C150002 bits 3-6;
        # hw_mbus_bitrate_set asserted "Illegal system type"
        self.assertNotIn('Illegal system type', self.serial)

    def test_mbus_strobe_self_clears(self):
        # bug: 0x0C15021C bit 15 (in the joystick port model) stayed set; the NOS polled it at 0x529899a0 for ever
        self.assertRegex(self.log, r'ngage-nostrace: \[ch60\] EKIFTask_Init')

    def test_timer_count_zero_expires(self):
        # bug: timer 1 loaded with 0 in one-shot mode was treated as stopped; the kernel's 0-tick busy wait
        # (0x5031b950) at the end of the NOS init never returned and the kernel start-up stopped there
        self.assertIn('TRtcQueue::Add: 4', self.serial)

    def test_os_timer_compare_raises_ctsi_bit7(self):
        # bug: the up-counter 0x0C150116 / compare 0x0C150118 had no interrupt; the NOS's tick (0x528921d0) and every
        # NOS timer never ran (the MTC start-up supervision never even timed out)
        self.assertIn('ngage-ostimer: compare', self.log)

    def test_ctsi_enable_register_reads_enabled_bits(self):
        # bug: 0x0C150012 read back the last write (0x1000), not the enabled bits; the NOS's CTSI ISR (status & enable)
        # never found the OS-timer bit, so the tick never acknowledged it (an interrupt storm)
        self.assertIn('ngage-ctsi: OS timer acknowledged', self.log)

    def test_dsp_device_present_no_supervision_reset(self):
        # bug: nothing answered as the DSP (device 0x7C); the MTC server's start-up supervision reset the phone at
        # ~7 s (hw_reset_generate, reason 0x18). The DSP stand-in's boot frame makes the router mark it present
        self.assertIn('ngage-dsp: D2M 00 00 7c', self.log)
        self.assertNotIn('hw_reset_generate', self.serial)

    def test_dsp_mailbox_word_byte_order(self):
        # bug: frames packed low byte first; the NOS read the length bytes 00 07 as 0x700 and waited for the rest of
        # the frame for ever (the MTC start-up never got its MTC_STATE_INFO_IND out)
        self.assertIn('EKIFTask_RecvMessage: MTC_STATE_INFO_IND', self.log)

    def test_dsp_frames_wait_for_mdi_channel(self):
        # bug: the boot frame went out when the DSP was started, before the NOS set up its MDI channel (which zeroes
        # the indexes), and was lost; frames now wait for the D2M interrupt enable
        self.assertIn('ngage-dsp: DSP started', self.log)
        self.assertLess(self.log.index('ngage-dsp: DSP started'), self.log.index('ngage-dsp: D2M'))

    def test_trace_windows_per_task(self):
        # bug: only the EKIF task's trace window (0x0D600000) was mapped; the MTC start-up's prints (task 0x2C,
        # window 0x0D6C0000) were lost, so SELFTEST_FAIL was invisible
        self.assertRegex(self.log, r'ngage-nostrace: \[ch6c\] MTC:SU:RUN_SELFTESTS')

    def test_selftests_pass(self):
        # bug: seven start-up self-tests failed (UPP version 0x0C14B000, the ear data / TX IDP / SIM clock / SIM IO GPIO
        # loops, the MBUS loop 0x0C15021E, backup battery UEM 0x1F): MTC:SU:SELFTEST_FAIL:FATAL (H-nos-selftest)
        self.assertIn('MTC:SU:RUN_SELFTESTS', self.log)
        self.assertNotIn('SELFTEST_FAIL', self.log)

    def test_warm_start_normal_mode(self):
        # bug: a cold start gave ecust mode 4 (CHARGING) or 9 and NOS_EPOC_STARTUP_CONFLICT; the board starts as the
        # second boot of a power-on (SW reset bit, SRAM mode byte 1) and the NOS starts NORMAL (H-nos-warmstart)
        self.assertRegex(self.log, r'\[ch6c\] MTC:SU:NORMAL')
        self.assertNotIn('NOS_EPOC_STARTUP_CONFLICT', self.log)

    def test_softirq_runs_epoc_calls(self):
        # bug: CTSI status 1 bit 12 (the NOS's software interrupt) never fired; Symbian's requests queued through
        # enosdriver were never run, EStart's ISA channel open failed with -5 and the kernel faulted (H-nos-softirq)
        self.assertIn('EKIF_READ_EPOC_KERNEL_DATA_REQ', self.log)

    def test_dsp_polls_m2d(self):
        # bug: the stand-in only looked at M2D on a doorbell; the NOS writes mailbox frames without ringing it (the
        # doorbell is for command words), so its DSP requests were never seen
        self.assertIn('ngage-dsp: M2D', self.log)

    def test_dsp_rtc_calibration_accepted(self):
        # bug: the RTC calibration reply (resource 0xF2 message 0x04 to EKIF's object 0x36) had no or a wrong value;
        # EKIF logged "Invalid RTC calibration value" (needs 13 MHz x 65536 / 32768 = 26000000 +-150 ppm)
        self.assertIn('EKIF: RTC calibration value updated', self.log)
        self.assertNotIn('Invalid RTC calibration value', self.log)


@unittest.skipUnless(os.environ.get('NOSREAL') and os.path.exists(ROM) and os.path.exists(QEMU),
                     'NOSREAL=1, the 6600 ROM.bin and build/qemu-ngage needed')
class NosRealColdStart(unittest.TestCase):
    def test_reset_generate_restarts_the_machine(self):
        # bug: the NOS's hw_reset_generate wrote 4 to 0x0C150000 and spun for ever; the machine now resets, keeps the
        # bit as the reset source and the next boot reports SW_RESET (H-nos-reset)
        import nos_descramble as nd
        d = tempfile.mkdtemp(prefix='noscold-')
        rom = os.path.join(d, 'ROM.bin')
        open(rom, 'wb').write(nd.descramble(open(ROM, 'rb').read(), *nd.NHL10_RANGE))
        subprocess.run([sys.executable, os.path.join(ROOT, 'eka1/tools/ngage_run.py'), '--model', 'nokia6600',
                        '--rom', rom, '--nos', 'real', '--secs', '25', '--name', 'noscold-test'], cwd=ROOT,
                       capture_output=True, timeout=300, env=dict(os.environ, NGAGE_NOS_COLD='1', NGAGE_POWERON='0x0008'))
        log = open(os.path.join(ROOT, 'build/ngage/noscold-test.log'), errors='replace').read()
        self.assertIn('nos=real: reset generate', log)
        after = log[log.index('nos=real: reset generate'):]
        self.assertIn('MTC:SU:SW_RESET', after)


FACTORY = os.path.join(ROOT, 'build', 'ngage', 'phones', 'nokia6600-factory.flash')


@unittest.skipUnless(os.environ.get('NOSREAL') and os.path.exists(ROM) and os.path.exists(QEMU) and
                     os.path.exists(FACTORY), 'NOSREAL=1, the 6600 ROM.bin, build/qemu-ngage and the factory flash '
                     '(python3 eka1/tools/ngage_factory_flash.py) needed')
class NosRealFirstBoot(unittest.TestCase):
    def test_first_boot_from_factory_flash_starts_the_full_list(self):
        # bug: a blank flash with the real NOS: EStart got start-up reason 100 (no PMM record for 105), did not format
        # C:, fell back to a RAM C: and Starter failed ("Phone start-up failed. Contact the retailer."); a factory-state
        # flash (C: formatted) starts Starter's normal list: Phone, ScreenSaver, ... (H-nos-firstboot)
        import nos_descramble as nd
        import shutil
        d = tempfile.mkdtemp(prefix='nosfirst-')
        rom = os.path.join(d, 'ROM.bin')
        open(rom, 'wb').write(nd.descramble(open(ROM, 'rb').read(), *nd.NHL10_RANGE))
        fl = os.path.join(d, 'phone.flash')
        shutil.copy(FACTORY, fl)
        r = subprocess.run([sys.executable, os.path.join(ROOT, 'eka1/tools/ngage_run.py'), '--model', 'nokia6600',
                            '--rom', rom, '--nos', 'real', '--secs', '110', '--name', 'nosfirst-test', '--flash', fl,
                            '--objects'], cwd=ROOT, capture_output=True, text=True, timeout=400)
        self.assertIn(' Phone', r.stdout)
        self.assertIn('ScreenSaver', r.stdout)


    def test_idle_lets_the_host_cpu_rest(self):
        # bug: at "Insert SIM card" the board used 100% of a host core: the NOS's sleep routine (0x528933d8)
        # busy-polled because the MBUS voter saw bit 5 "unmasked" (the clear register read the enables, H-nos-ctsi-en)
        # and the FBUS voter a frame still in progress (no TX interrupt, H-nos-fbus-tx), and its light sleep's
        # clock stop (0x0C120014 bit 25) did not halt the CPU (H-nos-sleep)
        import nos_descramble as nd
        import shutil
        d = tempfile.mkdtemp(prefix='nosidle-')
        rom = os.path.join(d, 'ROM.bin')
        open(rom, 'wb').write(nd.descramble(open(ROM, 'rb').read(), *nd.NHL10_RANGE))
        fl = os.path.join(d, 'phone.flash')
        shutil.copy(FACTORY, fl)
        sess = [sys.executable, os.path.join(ROOT, 'eka1/tools/ngage_sess.py'), '-s', 'nosidle-test']
        subprocess.run(sess + ['--model', 'nokia6600', '--rom', rom, '--nos', 'real', '--flash', fl, 'start'],
                       cwd=ROOT, check=True, capture_output=True, timeout=60)
        try:
            time.sleep(160)                         # boot with the test SIM to the first-boot time query
            out = subprocess.run(sess + ['cpu', '10'], cwd=ROOT, capture_output=True, text=True, timeout=60).stdout
            used = float(out.split('%')[0]) / 100
            qlog = os.path.join(ROOT, 'build/ngage/sess-nosidle-test/qemu.log')
            for k in ('right 400', 'f1 1000', 'f1 1000'):   # wake the screen saver, OK (time), OK (date)
                subprocess.run(sess + ['mon', 'sendkey ' + k], cwd=ROOT, capture_output=True, timeout=30)
                time.sleep(6)
            for _ in range(30):                     # the home screen: the NOS uses the MBUS by now
                time.sleep(1)
                if 'ngage-mbus: first byte sent' in open(qlog, errors='replace').read():
                    break
            else:                                   # a prompt's OK can be lost (seen once): press it again
                subprocess.run(sess + ['mon', 'sendkey f1 1000'], cwd=ROOT, capture_output=True, timeout=30)
            time.sleep(30)
            out = subprocess.run(sess + ['cpu', '10'], cwd=ROOT, capture_output=True, text=True, timeout=60).stdout
            home = float(out.split('%')[0]) / 100
            with open(qlog, errors='replace') as f:
                log = f.read()
        finally:
            subprocess.run(sess + ['stop'], cwd=ROOT, capture_output=True, timeout=60)
        self.assertLess(used, 0.5, 'host CPU at idle: %.0f%%' % (used * 100))
        # bug: the MBUS line read "busy" in UART mode; the NOS's first MBUS frame never went out and its MBUS sleep
        # voter held the CPU at 100% on the home screen (H-nos-mbus-uart)
        self.assertIn('ngage-mbus: first byte sent', log)
        # bug: signals posted from FIQ context (CTSI status-1 bit 14, 0x528897fc) were never delivered: the MBUS task
        # never heard "frame sent" (frame queued for ever, 0x8000A989 = 1), the FBUS task never its wake-up, and both
        # sleep voters held the CPU at 100% on the home screen (H-nos-softirq)
        self.assertLess(home, 0.5, 'host CPU on the home screen: %.0f%%' % (home * 100))


@unittest.skipUnless(os.path.exists(QEMU) and os.path.exists(ROM), 'build/qemu-ngage and the 6600 ROM.bin needed')
class DspTable(unittest.TestCase):
    def run_qemu(self, table):
        """start the board with a DSP table (frozen at reset); returns (process, QEMU log path)"""
        d = tempfile.mkdtemp(prefix='dsptab-')
        path = os.path.join(d, 't.txt')
        open(path, 'w').write(table)
        log = os.path.join(d, 'q.log')
        p = subprocess.Popen([QEMU, '-M', 'nokia6600,nos=real,dsp=%s' % path, '-bios', ROM, '-display', 'none', '-S',
                              '-monitor', 'none', '-serial', 'none', '-d', 'unimp', '-D', log],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        return p, log

    def test_bad_table_line_is_rejected(self):
        # a typo in the DSP table must stop the board with the line number, not be ignored
        p, _ = self.run_qemu('boot 00 7c dc 00 00\nbogus line\n')
        out, _ = p.communicate(timeout=20)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn(':2:', out)

    def test_good_table_loads(self):
        p, log = self.run_qemu('# comment\nboot 00 7c dc 00 00  00 01 7c 00 00\non 7c 00 .. 00 00 : 00 7c dc 00 00 TT\n')
        try:
            for _ in range(50):
                if os.path.exists(log) and 'ngage-dsp: stand-in on' in open(log, errors='replace').read():
                    break
                if p.poll() is not None:
                    break
                time.sleep(0.1)
            self.assertIn('1 boot frame(s), 1 rule(s)', open(log, errors='replace').read())
        finally:
            p.kill()
            p.wait()


if __name__ == '__main__':
    unittest.main()

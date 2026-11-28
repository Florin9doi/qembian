#!/usr/bin/env python3
"""The N8 (RM-596) modem side on the n95-cmt probe (docs/research/n8-cmt-emulation.md).

Fast tests: the BML reservoir tools/cmt/bml.py writes against the checks RAP3NAND's BML open makes; the OneNAND
image layout (tools/cmt/n8img.py, needs the N8 core .fpsx in the ROM store); the host program
(tools/cmt/n8host.S) builds with its vector table where the machine copies it from.
Slow tests (N8CMT_SLOW=1, need build/qemu-modern): the real boot chain ADA -> RAP3NAND runs to its jump into the
system ("Total bootup time"), and ISASW under the partner-OS host runs MTC's start-up.
Each regression test names the bug it guards.
"""
import os, re, shutil, struct, subprocess, sys, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import bml  # noqa: E402

QEMU = os.path.join(ROOT, 'build', 'qemu-modern', 'install', 'bin', 'qemu-system-arm')
N8 = os.path.join(ROOT, 'build', 'n8-cmt')
SLOW = os.environ.get('N8CMT_SLOW') == '1'
GCC = os.path.join(os.environ.get('GCC14', os.path.expanduser('~/gcc-builds/gcc-14.2.0')), 'bin',
                   'arm-none-symbianelf-gcc')


def _unit_ok(main, spare, sector):
    """FUN_1001cb94's test of a metadata unit: two equal sectors, markers at spare offset 2 (+3, +0x13), bytes
    6 and 0x16 nonzero"""
    a = main[sector * 512:sector * 512 + 512]
    b = main[sector * 512 + 512:sector * 512 + 1024]
    sp = spare[sector * 16:sector * 16 + 32]
    return a == b and sp[bml.SPARE_OFF + 3] == 0xfe and sp[bml.SPARE_OFF + 0x13] == 0xfe and sp[6] and sp[0x16]


class Reservoir(unittest.TestCase):
    """tools/cmt/bml.py: an empty XSR BML format RAP3NAND's BML open accepts"""

    @classmethod
    def setUpClass(cls):
        cls.main = bytearray(b'\xff') * (bml.BLOCKS * bml.PPB * bml.PAGE)
        cls.spare = bytearray(b'\xff') * (bml.BLOCKS * bml.PPB * bml.SPARE_PER_PAGE)
        bml.format_reservoir(cls.main, cls.spare)

    def test_pool_headers_where_the_scans_look(self):
        # FUN_1001cdac scans up from reservoir start + 2 for ULOCKPCH and down from the last block for LOCKPCHD
        for blk, sig in ((bml.RSV_START + 2, b'ULOCKPCH'), (bml.BLOCKS - 1, b'LOCKPCHD')):
            s = blk * bml.SECTORS_PER_BLOCK
            self.assertEqual(bytes(self.main[s * 512:s * 512 + 8]), sig)
            self.assertTrue(_unit_ok(self.main, self.spare, s))
            age, alt, z1, z2 = struct.unpack_from('<HHII', self.main, s * 512 + 8)
            self.assertEqual((alt, z1, z2), (blk, 0, 0))
            self.assertGreater(age, 0)

    def test_regression_spare_markers_at_offset_2(self):
        # bug: markers at spare bytes 3 / 0x13 (offset byte assumed 0); the device record's +0x2e is 2, so the
        # pools were never found and BML open failed with 0x801a0000
        self.assertEqual(bml.SPARE_OFF, 2)
        s = (bml.RSV_START + 2) * bml.SECTORS_PER_BLOCK
        self.assertEqual(self.spare[s * 16 + 5], 0xfe)
        self.assertEqual(self.spare[s * 16 + 0x15], 0xfe)

    def test_regression_units_are_sectors_not_pages(self):
        # bug: metadata laid out per 2 KB page; the BML addresses 512-byte sectors (device +0x22 = 256 per block):
        # the probes at +0xe / +0xa / +6 are sectors 14 / 10 / 6
        self.assertEqual(bml.SECTORS_PER_BLOCK, 256)
        s = (bml.RSV_START + 2) * bml.SECTORS_PER_BLOCK
        self.assertTrue(_unit_ok(self.main, self.spare, s + 6))

    def test_block_map_slot_empty_then_erased(self):
        # FUN_1001cf1c: slot 0 at sectors 4 and 6 with a signature, (0xffff, 0xffff) ends the map; slot 1 erased
        s = (bml.RSV_START + 2) * bml.SECTORS_PER_BLOCK
        for k in (4, 6):
            sig, age, b0, r0 = struct.unpack_from('<HHHH', self.main, (s + k) * 512)
            self.assertIn(sig, (0xfcfe, 0xfdfe, 0xfefe, 0xfafe))
            self.assertEqual((b0, r0), (0xffff, 0xffff))
        self.assertEqual(set(self.main[(s + 8) * 512:(s + 12) * 512]), {0xff})

    def test_partition_info_in_the_locked_pool(self):
        s = (bml.BLOCKS - 1) * bml.SECTORS_PER_BLOCK
        self.assertTrue(_unit_ok(self.main, self.spare, s + 2))
        self.assertEqual(bytes(self.main[(s + 2) * 512:(s + 2) * 512 + 8]), b'XSRPARTI')


FPSX = None
try:
    import n8img
    FPSX = n8img.device_fpsx('nokia-n8-rm596')
except Exception:
    pass


@unittest.skipUnless(FPSX, 'no N8 core .fpsx in the ROM store')
class ImageLayout(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.img, cls.span = n8img.build(FPSX)

    def test_boot_stages_at_their_locations(self):
        # the TOC at block 10 (0x140000) lists them; ADA's record at 0x140800, RAP3NAND's at 0x148000 (011.012)
        self.assertIn(b'RAP3NAND', bytes(self.img[0x140000:0x140100]))
        for part in ('ADA', 'RAP3NAND'):
            lo, hi = self.span[part]
            self.assertEqual(struct.unpack_from('<I', self.img, lo + 0x148)[0] in (0x3d0, 0x400, 0x1000), True)

    def test_regression_loader_runs_at_record_plus_0x3d0(self):
        # bug: the loader cut at record +0x3d0 and loaded at 0x10010000 faulted in its scatter-load (UNDEF at
        # 0x10010580): it is linked to run at 0x100103d0, the whole record at 0x10010000
        lo, hi = self.span['RAP3NAND']
        self.assertEqual(struct.unpack_from('<I', self.img, lo + 0x148)[0], 0x3d0)

    def test_isasw_loads_at_0x10480000(self):
        lo, hi = self.span['SOS*ISASW']
        self.assertEqual(bytes(self.img[lo + 0x158:lo + 0x15e]), b'CMCU0*')
        self.assertEqual(struct.unpack_from('<I', self.img, lo + 0x3dc)[0], 0x10480000)


@unittest.skipUnless(os.path.exists(GCC), 'needs the GCC 14 symbianelf toolchain')
class HostProgram(unittest.TestCase):
    def test_regression_vectors_at_fixed_offset(self):
        # bug: the vector table moved when the host code grew (0x180 -> 0x1a0) while the machine copied from
        # 0x180: the first interrupt ran the undefined-instruction loop at 0xffff0004
        r = subprocess.run([os.path.join(ROOT, 'tools', 'cmt', 'build-n8host.sh')], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        with open(os.path.join(N8, 'n8host.bin'), 'rb') as f:
            b = f.read()
        self.assertEqual(struct.unpack_from('<I', b, 0x400)[0], 0xe59ff018)    # ldr pc, [pc, #0x18]


class PmmDrive(unittest.TestCase):
    """tools/cmt/pmmram.py on a synthetic drive in the directory form ISASW writes, and probe.py's loadopt line"""

    @staticmethod
    def drive():
        import pmmram
        img = bytearray(0x100000)
        img[0:16] = bytes.fromhex('3203cdab010000000000100000000000')
        img[0x20:0x30] = struct.pack('<HHHBB', 8, 0, 2, 0, 0xd1) + bytes.fromhex('0400b04aefefefef')
        for n, (index, off) in enumerate(((1, 0xffee0), (2, 0xffef0))):
            img[0x30 + n * 16:0x40 + n * 16] = struct.pack('<HHHBBII', 8, index, 16, 0, 0x11, 0x01ffffff, off)
            img[off:off + 16] = struct.pack('<IIII', 0, 0, 0x0064003f, 2)
        img[0x50:0x60] = struct.pack('<HHHBB', 8, 8, 8, 0, 0xd1) + struct.pack('<II', 0x1a5e0, 0)
        return pmmram, img

    def test_lists_inline_and_pointer_records(self):
        pmmram, img = self.drive()
        got = {(g, i): (size, kind, off) for _, g, i, size, kind, off in pmmram.records(img)}
        self.assertEqual(got[(8, 0)], (2, 0xd1, 0x28))
        self.assertEqual(got[(8, 1)], (16, 0x11, 0xffee0))
        self.assertEqual(got[(8, 8)], (8, 0xd1, 0x58))

    def test_time_sets_both_records_type_3(self):
        pmmram, img = self.drive()
        pmmram.set_time(img)
        for off in (0xffee0, 0xffef0):
            self.assertEqual(struct.unpack_from('<IIII', img, off), (0x6b021aa0, 0, 0x0064003f, 3))
        self.assertEqual(struct.unpack_from('<I', img, 0x58)[0], 0x1a5e0)     # ISASW's own fingerprint untouched

    def test_set_refuses_missing_or_other_size(self):
        pmmram, img = self.drive()
        with self.assertRaises(SystemExit):
            pmmram.set_record(img, 8, 5, b'\0' * 16)
        with self.assertRaises(SystemExit):
            pmmram.set_record(img, 8, 1, b'\0' * 12)

    def test_regression_loadopt_skips_a_missing_file(self):
        # a phone whose drive tools/cmt/n8pmm.sh has not made yet starts with the empty drive, as before
        import probe
        d = tempfile.mkdtemp()
        try:
            have = os.path.join(d, 'pmm.bin')
            open(have, 'wb').close()
            out = probe.loadopt('ram 0x10000000 0x1000\nloadopt 0x1e000000 %s\nloadopt 0x1e000000 %s/none.bin\n' % (have, d))
            self.assertIn('load 0x1e000000 %s' % have, out)
            self.assertNotIn('none.bin', out)
            self.assertIn('ram 0x10000000 0x1000', out)
        finally:
            shutil.rmtree(d, ignore_errors=True)


def _probe(mapname, secs, extra=()):
    out = tempfile.mkdtemp()
    subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--cpu', 'arm1176', '--boot',
                    'map', '--map', os.path.join(ROOT, 'tools', 'cmt', mapname), '--out', out, '--secs',
                    str(secs), *extra], capture_output=True, text=True, timeout=secs * 4 + 120)
    xti = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'xti.py'),
                          os.path.join(out, 'access.log.stream')], capture_output=True, text=True).stdout
    with open(os.path.join(out, 'access.log'), errors='replace') as f:
        log = f.read()
    shutil.rmtree(out, ignore_errors=True)
    return xti, log


@unittest.skipUnless(SLOW and os.path.exists(QEMU) and os.path.exists(os.path.join(N8, 'onenand.img')),
                     'N8CMT_SLOW=1, build/qemu-modern and tools/cmt/n8img.py output needed')
class BootChain(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.xti, cls.log = _probe('n8-cmt.map', 60, ('--entry', '0x300003d0'))

    def test_ramset_configures_ddr_and_onenand(self):
        self.assertIn('DDR 256 MB (32bit) configured', self.xti)
        self.assertIn('MuxOneNAND (CS0) configured', self.xti)

    def test_loader_identifies_the_chip(self):
        self.assertIn('HW : RAPUYAMAv1.10 PA', self.xti)
        self.assertIn('Gazoo : v2.0', self.xti)

    def test_regression_bml_opens(self):
        self.assertNotIn('BML Open error', self.xti)
        self.assertIn('Build TOC in SDRAM', self.xti)

    def test_regression_compressed_images_inflate(self):
        # bug: the OneNAND Cache Read (0x0e/0x0c) delivered pages in the wrong DataRAM: "Zlib error : -3"
        self.assertNotIn('Zlib error', self.xti)

    def test_regression_startup_reason_power_key_not_usb_charger(self):
        # bug: ADC channel 0x13 (VBUS) at 0x200 made the loader report "USB Host Charger detected" and start-up
        # reason 0x4404; ISASW's MTC then chose CHARGING instead of NORMAL
        self.assertIn('Startup Reason: 00000400', self.xti)
        self.assertNotIn('USB Host Charger detected', self.xti)

    def test_regression_hash_and_timer_let_the_loader_jump(self):
        # bugs: the hash accelerator never finished a whole-message hash; the 32 kHz counter stood still, so
        # elapsed = 0 and the loader skipped its jump and fell into address 4
        self.assertIn('Total bootup time', self.xti)
        self.assertIn('Start SOS at 108FF000', self.xti)


@unittest.skipUnless(SLOW and os.path.exists(QEMU) and os.path.exists(os.path.join(N8, 'snap', 'sdram_10000000.bin')),
                     'N8CMT_SLOW=1, build/qemu-modern and the boot-chain snapshot (tools/cmt/n8snap.sh) needed')
class IsaswHost(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        subprocess.run([os.path.join(ROOT, 'tools', 'cmt', 'build-n8host.sh')], capture_output=True, check=True)
        # the shipped map plus one phone request queued at start: MTC_STATE_QUERY_REQ (resource 0x15, id 0x02)
        cls.mapdir = tempfile.mkdtemp()
        with open(os.path.join(cls.mapdir, 'held.map'), 'w') as f:
            f.write('include %s\nisisend 15006c15 0600 0007 0702 0000\nisisend 15006cf3 0600 0024 0130 0000\nisisend 15006c08 0600 0007 0767 0000\n'
                    'isisend 15006cf3 1000 0024 4334 0000 0000 6900 0005 0001 0200\n'
                    # PN_SECURITY 08 07 security code verify: the factory code, then a wrong one
                    'isisend 15006c08 1b00 0007 0907 0631 3233 3435 0000 0000 0000 0000 0000 0000 0000 0000 00\n'
                    'isisend 15006c08 1b00 0007 0a07 0635 3433 3231 0000 0000 0000 0000 0000 0000 0000 0000 00\n'
                    # PN_EM 17 0A battery bars
                    'isisend 15006c17 0600 0007 0b0a 0200\n'
                    # PN_TIME 19 0A RTC read
                    'isisend 15006c19 0600 0023 0c0a 0000\n'
                    % os.path.join(ROOT, 'tools', 'cmt', 'n8-isasw.map'))
        cls.xti, cls.log = _probe(os.path.join(cls.mapdir, 'held.map'), 12)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.mapdir, ignore_errors=True)

    def test_entry_returns_to_its_host(self):
        self.assertIn('HOST partner OS returned to its host', self.log)

    def test_binds_its_os_timer(self):
        self.assertIn('irq bind(000000f6', self.log)

    def test_regression_rampage_record(self):
        # bug: without hw_conf record 0x1a ISASW asserted sbif_ramdrive.c:456 "rampage_config != 0" (reset 0x0d)
        self.assertNotIn('reset generate', self.log)

    def test_mtc_start_up_runs(self):
        self.assertIn('MTC:SU:main()', self.xti)
        self.assertIn('MTC:SU:mtc_sisa_idle_loop()', self.xti)

    def test_regression_wd_check_timer_in_time(self):
        # bug: the free-running counter (0x20033350) at the loader's 32.768 kHz: os_timer.c (ticks / 32.768 / 5)
        # measured 208 ms per 1.04 s, MTC_WD_TASK's 800 ms check came after the 2 s HI ASIC timer:
        # "MTC:ASIC WD reset is about to happen" and a wait for reset. At 163.84 kHz the watchdog runs and kicks
        # the power chip's watchdog (CBUS dev 1 reg 0x17 = 0x20)
        self.assertNotIn('ASIC WD reset is about to happen', self.xti)
        self.assertIn('CBUS W dev=1 reg=0x17 v=0020', self.log)

    def test_regression_i2c_interrupt_lines_as_bound(self):
        # bug: the charger bus (0x20032500) raised line 0x8a, ISASW binds 0xd3 (bus 3) and 0x99 (bus 2): its
        # first charger read never completed and MTC_CTRL_TASK waited forever in em_boot_primary_init
        self.assertIn('irq bind(000000d3', self.log)
        self.assertIn('HOST irq 211 ->', self.log)
        self.assertIn('MTC:SU:em_boot_primary_init()', self.xti)

    def test_regression_i2c_fifo_and_stt(self):
        # bugs in the I2C model for ISASW's OMAP3-style FIFO driver: STT never cleared (a repeated-start read
        # polled CON forever), BUFSTAT read 0 (it drained 8 bytes for 1), RDR came back at every acknowledge,
        # and a NACK raised at once lost the retry's ARDY (the probe for a second charger at 0x6a hung)
        self.assertIn('Resume original MTC_CTRL_TASK priority', self.xti)
        self.assertIn('no device at 0x6a (NACK)', self.log)

    def test_regression_hal_timer_declared_and_masked(self):
        # bugs: the hal_timer.c microsecond timer (0x20040180, line 0x24) was not modelled (the charger set-up's
        # delay never ended), then ISASW's masking at the RAPU controller (0x20060000 +0x10) went nowhere and a
        # cancelled I2C timeout still fired: "assertion failed: hal_timer.c, 867 func_to_call"
        self.assertIn('HOST irq 36 ->', self.log)
        self.assertNotIn('func_to_call', self.xti)

    def test_regression_os_timer_not_gated_by_os_lock(self):
        # bug: with the controller's lock gating (the N95's semantics) ISASW's OS left its +0x88 lock held over
        # its idle and the OS timer (line 0xf6) stopped after one tick
        runs = [int(n) for n in re.findall(r'HOST irq 246 -> \S+ \((\d+) times', self.log)]
        self.assertTrue(runs and max(runs) >= 8)

    def test_regression_sim_clock_self_test_loop(self):
        # bug: nothing looped 0x200319d4 bit 16 back to 0x20033508 bit 5: HW_ST_NO_SIGNAL, SELFTEST_FAIL:FATAL,
        # MTC start-up reason 8
        self.assertIn('hal_st_sim_clk_loop_test: HW_ST_OK', self.xti)
        self.assertNotIn('SELFTEST_FAIL', self.xti)

    def test_starts_normal_and_resumes_core_tasks(self):
        self.assertIn("mtc_startup_reason = 0x1 ('MTC_NORMAL')", self.xti)
        self.assertIn('MTC:SU:Resume Core tasks', self.xti)

    def test_sos_media_activate_sent_with_its_own_byte_0(self):
        # "isisend raw": the router media control keeps byte 0 = 2 (the SOS media task takes nothing else)
        self.assertIn('ISI APE->CMT res=d7 tid=01 id=03 robj=00 sobj=00 len=12: 02 00 6c d7', self.log)

    def test_regression_crypto_block_ready_bits(self):
        # bug: the reset/ready handshakes at 0x2002434c / 0x20024034 / 0x20024464 were unanswered: CORE_HI_TASK
        # spun at 0xc6361920 (random-pool seeding) and MTC's start-up stopped in group BASIC_SERVERS_1
        self.assertIn('BASIC_SERVERS_2', self.xti)

    def test_regression_dsp_boot_interrupt_repeated(self):
        # bug: the DSP's first "boot done" (line 0x17) came at reset and ISASW's MDI start-up cleared it before
        # binding its handler: "Device 0x7c synchronization failed", reset 24
        self.assertIn('HOST irq 23 -> c63cb747', self.log)
        self.assertNotIn('synchronization failed', self.xti)

    def test_regression_dsp_mailboxes_at_n8_addresses(self):
        # bug: the N95's mailboxes (0x30003800/0x30003c00); the N8's are 0x30003ce0/0x30003df0
        self.assertIn('DSP config 000bf000', self.log)
        self.assertIn('PNS Dev Connected 0x7c', self.xti)

    def test_regression_dsp_long_message_n8_form(self):
        # bugs: flags 0x06 asserted "hal_mdi.c, 2570"; a frame copy as the buffer tag made the buffer returns
        # look equal: "MCU MDI ERROR! func: hal_mdi_send_deallocated_blocks"
        self.assertNotIn('hal_mdi.c', self.xti)
        self.assertNotIn('MCU MDI ERROR', self.xti)

    def test_start_up_groups_end_and_state_reaches_the_phone(self):
        self.assertIn('MTC CTRL: ... GROUP_OK', self.xti)
        # MTC_STATE_INFO_IND (resource 0x15, message 0xc0, state 0x0a) leaves through sos 0x14 to the phone
        self.assertIn('ISI CMT->APE res=15 tid=00 id=c0', self.log)
        self.assertNotIn('reset generate', self.log)

    def test_regression_phone_requests_held_until_mtc_is_up(self):
        # bug: the phone's start-up requests reached ISASW before its servers existed and the router answered
        # each with f0 14 (entity not reachable); "isihold" keeps them until MTC_STATE_INFO_IND went out
        self.assertIn('ISILINK partner OS up (MTC_STATE_INFO_IND): 8 held messages go in', self.log)
        self.assertIn('ISI CMT->APE res=15 tid=07 id=65', self.log)        # its answer (state 0a, 0a)
        self.assertNotIn('id=f0', self.log)

    def test_regression_dsp_answers_inline_f3_30(self):
        # bug: ISASW forwards the phone's F3 30 (audio DSP control) to the DSP as an inline mailbox entry; the
        # fake DSP matched dspreply lines for long messages only and the linked N8 stayed on its logo
        self.assertIn('ISI CMT->APE res=f3 tid=01 id=31 robj=24 sobj=00 len=68', self.log)

    def test_regression_pa_sl3_lock_info_answered(self):
        # bug: the boot-ROM stand-in answered the PA call (PA_SL3 command 0x16, lock info) OK but left its output
        # buffer 0: PN_SECURITY 08 68 came back with byte 10 = 0, NOKIATSY failed GetLockInfo and the linked
        # N8 shut down (system state 117)
        self.assertIn('PA command 0x16 (PA_SL3 lock info): OK, unlocked', self.log)
        self.assertIn('ISI CMT->APE res=08 tid=07 id=68 robj=07 sobj=2a len=28: 15 6c 00 08 16 00 07 2a 07 68 01', self.log)

    def test_regression_security_code_12345_verified(self):
        # bug: the boot-ROM stand-in answered PA_SL3 command 0x17 (verify the security code) with PA status 0 for
        # every code: the phone's own check of the factory code got 08 09 (cause 6) and the linked N8 asked for the
        # lock code at every start (H-cmt-n8-pa-code)
        self.assertIn('PA command 0x17 (PA_SL3 code verify): 12345, OK', self.log)
        self.assertIn('ISI CMT->APE res=08 tid=09 id=08', self.log)

    def test_wrong_security_code_refused(self):
        self.assertIn('PA command 0x17 (PA_SL3 code verify): wrong code', self.log)
        self.assertIn('ISI CMT->APE res=08 tid=0a id=09', self.log)

    def test_regression_battery_full_with_normal_bsi(self):
        # bug: the loader's BSI reading (channel 3 at 0x200) calibrated to 0x1bb, just below a normal battery's
        # range: battery type 0xff, em_batmon4 parameter error, PN_EM 17 0B reported 1 bar of 7 and the linked N8
        # asked "Battery low. Activate power saving mode?" (H-cmt-n8-bsi)
        self.assertRegex(self.log, r'ISI CMT->APE res=17 tid=0b id=0b .*: 15 6c 00 17 0a 00 07 .. 0b 0b 01 01 16 04 07 07')

    def test_regression_dsp_echoes_f3_34(self):
        # the start-up tone's "data written" (F3 34) gets F3 35 with the stream type and position echoed, as the
        # stand-in modem answers; unanswered, the linked N8 held at system state 104
        self.assertIn('ISI CMT->APE res=f3 tid=43 id=35 robj=24 sobj=00 len=16: 15 6c 7c f3 0a 00 24 00 43 35 00 00 00 00 69 00',
                      self.log)

    @unittest.skipUnless(os.path.exists(os.path.join(N8, 'snap', 'pmm_1e000000.bin')), 'tools/cmt/n8pmm.sh not run')
    def test_regression_modem_time_kept(self):
        # bug: ISASW formatted its empty PMM drive at every start, the stored time (group 8 index 1/2) had type 2 and
        # the RTC read 19 0A answered time status 2 (invalid); with the drive from tools/cmt/n8pmm.sh and the power
        # chip's RTC marker (H-cmt-n8-time) the status is 1
        m = re.search(r'ISI CMT->APE res=19 tid=0c id=0b .*', self.log)
        self.assertTrue(m)
        self.assertTrue(m.group(0).endswith(' 04 04 01 00'), m.group(0))

    def test_regression_timer_acknowledged(self):
        # bug: the OS timer's ack (+0xa0) was not modelled: the line stayed high (262144 handler calls in 0.5 s)
        # (an idle ISASW lets -icount sleep=off warp virtual time: compare the rate, not the count)
        runs = [(int(n), float(t)) for n, t in re.findall(r'HOST irq 246 -> \S+ \((\d+) times, ([0-9.]+) s\)', self.log)]
        self.assertTrue(runs)
        n, t = runs[-1]
        self.assertLess(n / max(t, 1e-3), 200)       # the storm was 500000 per second


def _belle_dir(device):
    return os.path.join(ROOT, 'build', 'cmt-' + device)


@unittest.skipUnless(SLOW and os.path.exists(QEMU) and os.path.exists(os.path.join(_belle_dir('nokia-701-rm774'), 'onenand.img')),
                     'N8CMT_SLOW=1, build/qemu-modern and tools/cmt/n8img.py --device nokia-701-rm774 output needed')
class BelleBootChain(unittest.TestCase):
    """the 701's own boot chain under the N8's maps (belle-cmt.map)"""
    @classmethod
    def setUpClass(cls):
        d = os.path.relpath(_belle_dir('nokia-701-rm774'), ROOT)
        cls.xti, cls.log = _probe('belle-cmt.map', 25, ('--entry', '0x300003d0', '--map-dir', 'build/n8-cmt=' + d))

    def test_regression_ada_authenticate_not_taken_for_a_pa_call(self):
        # bug: the 701's ADA calls the ROM's authenticate (fn 0x1f) with more words; the stand-in took a non-zero 5th
        # word for the PA form, answered "PA command: not modelled" and NLoader never loaded
        self.assertIn('(authenticate image: OK)', self.log)
        self.assertIn('NLoader copied to SDRAM', self.xti)

    def test_regression_nloader_sees_rapuyama_v2_1(self):
        # bug: with the N8's chip id 0x1107 the Belle NLoader halted "HW / SW version mismatch (1.1 <-> 2.1)";
        # with 0x2107 for everyone ADA took its TrustZone path (SMC) and stalled. valpc: NLoader alone sees 0x2107
        self.assertNotIn('version mismatch', self.xti)
        self.assertIn('HW : RAPUYamav2.1', self.xti)


class _BelleIsasw:
    device = mapname = None

    @classmethod
    def setUpClass(cls):
        subprocess.run([os.path.join(ROOT, 'tools', 'cmt', 'build-n8host.sh')], capture_output=True, check=True)
        d = os.path.relpath(_belle_dir(cls.device), ROOT)
        cls.mapdir = tempfile.mkdtemp()
        with open(os.path.join(cls.mapdir, 'held.map'), 'w') as f:     # the phone's RTC read (PN_TIME 19 0A)
            f.write('include %s\nisisend 15006c19 0600 0023 050a 0000\nisihold\n'
                    % os.path.join(ROOT, 'tools', 'cmt', cls.mapname))
        cls.xti, cls.log = _probe(os.path.join(cls.mapdir, 'held.map'), 15, ('--map-dir', 'build/n8-cmt=' + d))
        shutil.rmtree(cls.mapdir, ignore_errors=True)

    def test_regression_runs_under_its_own_layout(self):
        # bug: under the N8's page table (image at 0xc6300000) the Belle ISASW (linked at 0xc6200400) took a data abort
        # at once; with its data block where the N8's is, a write to the unmapped 0xc6702020
        self.assertNotIn('HOST fault', self.log)

    def test_regression_rom_services_without_secure_monitor(self):
        # bug: the Belle ISASW reaches the boot ROM through SMC #0 (undefined instruction here); its gate call is
        # redirected to the stand-in's non-secure entry (H-cmt-belle-smc)
        self.assertIn('BOOTROM fffd120d fn=0x1f', self.log)

    def test_regression_startup_dsp_selftest_answered(self):
        # bug: the Belle ISASW runs the DSP self-test at start (E6 03, EB 00): unanswered, assertion st_data.c 3621 /
        # 1191 and a power-off
        self.assertNotIn('assertion failed', self.xti)
        self.assertNotIn('reset generate', self.log)

    def test_start_up_groups_end_and_state_reaches_the_phone(self):
        self.assertIn('MTC CTRL: ... GROUP_OK', self.xti)
        self.assertIn('ISI CMT->APE res=15 tid=00 id=c0', self.log)

    def test_regression_modem_time_kept(self):
        # bug: the 808 asked for date and time at every start: ISASW formatted its empty PMM drive, the stored time
        # had type 2 and 19 0A answered time status 2; the drive from tools/cmt/n8pmm.sh (time records type 3) plus
        # the power chip's RTC marker make it 1 (H-cmt-n8-time)
        if not os.path.exists(os.path.join(_belle_dir(self.device), 'snap', 'pmm_1e000000.bin')):
            self.skipTest('tools/cmt/n8pmm.sh build/cmt-%s %s not run' % (self.device, self.mapname))
        m = re.search(r'ISI CMT->APE res=19 tid=05 id=0b .*', self.log)
        self.assertTrue(m)
        self.assertTrue(m.group(0).endswith(' 04 04 01 00'), m.group(0))


@unittest.skipUnless(SLOW and os.path.exists(QEMU) and os.path.exists(os.path.join(_belle_dir('nokia-701-rm774'), 'snap', 'sdram_10000000.bin')),
                     'N8CMT_SLOW=1, build/qemu-modern and the 701 snapshot (tools/cmt/n8snap.sh build/cmt-nokia-701-rm774 belle-cmt.map)')
class Isasw701(_BelleIsasw, unittest.TestCase):
    device, mapname = 'nokia-701-rm774', '701-isasw.map'


@unittest.skipUnless(SLOW and os.path.exists(QEMU) and os.path.exists(os.path.join(_belle_dir('nokia-808-rm807'), 'snap', 'sdram_10000000.bin')),
                     'N8CMT_SLOW=1, build/qemu-modern and the 808 snapshot (tools/cmt/n8snap.sh build/cmt-nokia-808-rm807 belle-cmt.map)')
class Isasw808(_BelleIsasw, unittest.TestCase):
    device, mapname = 'nokia-808-rm807', '808-isasw.map'


if __name__ == '__main__':
    unittest.main()

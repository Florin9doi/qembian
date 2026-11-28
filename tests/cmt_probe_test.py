#!/usr/bin/env python3
"""n95-cmt probe (tools/cmt/probe.py, -M n95-cmt): image layout and the boot stops fixed so far.

Needs the extracted modem partitions in build/n95-cmt/ (docs/research/modem-firmware-in-flash-files.md) and
the modern QEMU build; skips otherwise. Docs: docs/research/n95-cmt-emulation.md.
"""
import hashlib, os, re, shutil, struct, subprocess, sys, tempfile, time, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
import probe  # noqa: E402

_TMP = []


def _mkdtemp(**kw):
    """a temp dir removed when the tests end. Bug (2026-11-26): the probe outputs (access.log, up to 60 MB each) were
    never removed and filled /tmp until builds failed with "Disk quota exceeded" (TempDirsLeaked)"""
    d = tempfile.mkdtemp(**kw)
    _TMP.append(d)
    return d


def _cleanup():
    for d in _TMP:
        shutil.rmtree(d, True)


import atexit  # noqa: E402
atexit.register(_cleanup)

HAVE_FW = os.path.exists(os.path.join(probe.CMT, 'MCUSW@003e0000.hdr'))
HAVE_QEMU = os.path.exists(probe.QEMU)


def _toc_entry(off, name, size=0x100):
    e = bytearray(b'\0' * 0x20)
    struct.pack_into('<iI', e, 0, off, size)
    e[0x14:0x14 + len(name)] = name.encode()
    return bytes(e)


def _two_bank_nor(bank1=True, bank2=True, nolo1=True, nolo2=True):
    """a NOR laid out as the N95's: root TOC at 0x1000 listing sub-TOCs at 0x80000 and 0x120000, each SWBL + NOLO
    (+0x20000, code at +0x400)"""
    img = bytearray(b'\xff' * 0x200000)
    img[0x1000:0x1040] = _toc_entry(0, 'RAP3') + _toc_entry(0x80, 'TOC')
    struct.pack_into('<ii', img, 0x1080, 0x80000 - 0x1080, 0x120000 - 0x1080)
    for sub, valid, code in ((0x80000, bank1, nolo1), (0x120000, bank2, nolo2)):
        if valid:
            img[sub:sub + 0x40] = _toc_entry(-0x20000 if sub == 0x80000 else 0, 'SWBL') + _toc_entry(0x20000, 'NOLO')
        if code:
            img[sub + 0x20400:sub + 0x20404] = b'\x00\x00\xa0\xe1'
    return img


class TocBoot(unittest.TestCase):
    """The boot ROM stand-in's choice of software bank (map "tocboot", nor.tocboot_entry; 2026-11-25). Bug: the board
    always started NOLO at bank 1's 0xa0400, so after a flash (bank 2 written, bank 1's sub-TOC erased by the switch)
    the modem ran erased flash after its reboot."""

    def setUp(self):
        sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
        import nor
        self.nor = nor

    def test_bank1_when_both_valid(self):
        self.assertEqual(self.nor.tocboot_entry(_two_bank_nor()), (1, 0xa0400))

    def test_bank2_after_the_switch(self):
        self.assertEqual(self.nor.tocboot_entry(_two_bank_nor(bank1=False)), (2, 0x140400))

    def test_bank2_when_bank1_nolo_erased(self):
        self.assertEqual(self.nor.tocboot_entry(_two_bank_nor(nolo1=False)), (2, 0x140400))

    def test_nothing_bootable(self):
        self.assertIsNone(self.nor.tocboot_entry(_two_bank_nor(bank1=False, nolo2=False)))
        self.assertIsNone(self.nor.tocboot_entry(_two_bank_nor(bank1=False, bank2=False)))

    def test_no_root_toc(self):
        img = _two_bank_nor()
        img[0x1000:0x1040] = b'\xff' * 0x40
        self.assertFalse(self.nor.has_root_toc(img))
        self.assertIsNone(self.nor.tocboot_entry(img))

    def test_probe_map_gets_tocboot_for_a_rap3_nor(self):
        self.assertTrue(self.nor.has_root_toc(_two_bank_nor()))

    def test_board_walks_the_toc_as_nor_py(self):
        # the C walk (syborg_cmtprobe.c cmt_tocboot_entry) and nor.tocboot_entry must agree: the same rules in both
        src = open(os.path.join(ROOT, 'src', 'qemu-syborg', 'hw', 'arm', 'syborg_cmtprobe.c')).read()
        self.assertIn('memcmp(nor + sub + 0x14, "SWBL", 4)', src)
        self.assertIn('toc_find(nor, size, sub, "NOLO")', src)
        self.assertIn('toc_find(nor, size, root, "TOC")', src)


def _rsa_key(bits=1024, seed=1):
    """a small deterministic RSA key with e = 3 (test only): (n, d)"""
    import random
    rnd = random.Random(seed)

    def prime(b):
        while True:
            p = rnd.getrandbits(b) | (1 << (b - 1)) | 1
            if p % 3 == 1:
                continue
            if all(pow(a, p - 1, p) == 1 for a in (2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37)):
                return p
    while True:
        p, q = prime(bits // 2), prime(bits // 2)
        n = p * q
        if n.bit_length() == bits:
            return n, pow(3, -1, (p - 1) * (q - 1))


def _sign(key, data):
    import hashlib
    sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
    import bb5sign
    n, d = key
    m = int.from_bytes(bb5sign.PKCS1_PREFIX + hashlib.sha1(bytes(data)).digest(), 'big')
    return pow(m, d, n).to_bytes(128, 'big')


def _signed_nor():
    """a synthetic NOR with one bank whose chain is signed by test keys: (image, rkh, sub-TOC offset)"""
    import hashlib
    k0, k1, k2 = _rsa_key(seed=1), _rsa_key(seed=2), _rsa_key(seed=3)
    img = _two_bank_nor(bank2=False)
    sub = 0x80000
    img[sub + 0x40:sub + 0xa0] = _toc_entry(0x2c000, 'KEYS', 0x580) + _toc_entry(0x60000, 'UPDAPP') + _toc_entry(0x40000, 'MCUSW')
    keys = bytearray(b'\0' * 0x580)
    for i, (n, _) in enumerate((k0, k1, k2)):
        o = 4 + 0x108 * i
        keys[o:o + 8] = b'\x03\x00\x00\x00\x00\x00\x40\x00'
        keys[o + 8:o + 136] = n.to_bytes(128, 'little')
    keys[0x400:0x480] = _sign(k0, keys[:0x400])
    img[sub + 0x2c000:sub + 0x2c580] = keys
    rkh = hashlib.sha1(bytes(keys[4:140])).digest()[:16]

    def image(h, code):
        hdr = bytearray(b'\0' * 0x400)
        struct.pack_into('<II', hdr, 0, 0x809795a3, 2)
        struct.pack_into('<III', hdr, 0x18, 0x168, 0x400, 0x400 + len(code) - 1)
        hdr[0x24:0x38] = hashlib.sha1(code).digest()
        hdr[0x350:0x3d0] = _sign(k2, hdr[:0x168])
        img[h:h + 0x400] = hdr
        img[h + 0x400:h + 0x400 + len(code)] = code
    image(sub + 0x20000, b'\x00\x00\xa0\xe1' * 0x100)        # NOLO
    image(sub + 0x60000, bytes(range(256)) * 4)                 # UPDAPP
    image(sub + 0x40000, b'MCUSW' * 100)                        # MCUSW
    return img, rkh, sub


class Bb5Chain(unittest.TestCase):
    """The BB5 signature chain checker (tools/cmt/bb5sign.py; the boot ROM stand-in "otp-rkh" in
    syborg_cmtprobe.c has the same rules), on a synthetic NOR signed with test keys: RKH -> KEYS (self-signed by
    key 0) -> BB5 headers (key at +4, signature at +0x350) -> image hash (+0x24) (2026-11-26)."""

    def setUp(self):
        sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
        import bb5sign
        self.b = bb5sign
        self.img, self.rkh, self.sub = _signed_nor()

    def test_good_chain(self):
        res = self.b.verify_bank(self.img, self.sub, self.rkh)
        self.assertEqual(res['KEYS'], (True, 'ok'))
        self.assertEqual(res['NOLO'], (True, 'ok'))
        self.assertEqual(res['UPDAPP'], (True, 'ok'))
        self.assertEqual(res['MCUSW'], (True, 'ok'))

    def test_wrong_rkh(self):
        res = self.b.verify_bank(self.img, self.sub, b'\x11' * 16)
        self.assertFalse(res['KEYS'][0])
        self.assertIn('OTP', res['KEYS'][1])

    def test_flipped_code_byte(self):
        self.img[self.sub + 0x40000 + 0x500] ^= 1
        self.assertEqual(self.b.verify_bank(self.img, self.sub, self.rkh)['MCUSW'], (False, 'image hash'))

    def test_flipped_header_byte(self):
        self.img[self.sub + 0x60000 + 0x30] ^= 1       # inside the image hash: the header signature breaks first
        self.assertEqual(self.b.verify_bank(self.img, self.sub, self.rkh)['UPDAPP'], (False, 'header signature'))

    def test_wrong_key_index(self):
        struct.pack_into('<I', self.img, self.sub + 0x20000 + 4, 1)
        self.assertEqual(self.b.verify_bank(self.img, self.sub, self.rkh)['NOLO'], (False, 'header signature'))

    def test_keys_tampered(self):
        self.img[self.sub + 0x2c000 + 0x200] ^= 1      # key 1's modulus: the self-signature no longer holds
        self.assertEqual(self.b.verify_bank(self.img, self.sub, self.rkh)['KEYS'], (False, 'self-signature'))

    def test_keys_erased(self):
        self.img[self.sub + 0x2c000:self.sub + 0x2c580] = b'\xff' * 0x580
        self.assertFalse(self.b.verify_bank(self.img, self.sub, self.rkh)['KEYS'][0])

    def test_half_written_image(self):
        # an interrupted flash: the header is there, the end of the code is still erased
        h = self.sub + 0x40000
        self.img[h + 0x400 + 200:h + 0x400 + 500] = b'\xff' * 300
        self.assertEqual(self.b.verify_bank(self.img, self.sub, self.rkh)['MCUSW'], (False, 'image hash'))

    def test_image_without_range_checks_the_header_only(self):
        # the application side's SOS+CORE header has +0x20 = 0 (its image is hashed some other way [I]); the header
        # signature still has to hold
        h = self.sub + 0x40000
        struct.pack_into('<I', self.img, h + 0x20, 0)
        ok, why = self.b.check_image(self.img, h, self.b.keys_moduli(self.img[self.sub + 0x2c000:self.sub + 0x2c580]))
        self.assertFalse(ok)                               # +0x20 is inside the signed header: now it fails
        self.assertEqual(why, 'header signature')

    def test_rsa_rejects_garbage(self):
        n, _ = _rsa_key(seed=4)
        self.assertIsNone(self.b.rsa_digest(b'\x01' * 128, n.to_bytes(128, 'little')))


@unittest.skipUnless(HAVE_QEMU, 'needs build/qemu-modern')
class BootRomChecks(unittest.TestCase):
    """The board's boot ROM stand-in checks the same chain in C (map "otp-rkh", syborg_cmtprobe.c keys_check /
    image_check, its own RSA): the synthetic test-key NOR is bootable, every tampered variant is not."""

    def boot(self, img, rkh):
        d = _mkdtemp(prefix='bootrom-')
        self.addCleanup(shutil.rmtree, d, True)
        path = os.path.join(d, 'nor.bin')
        with open(path, 'wb') as f:
            f.write(bytes(img) + b'\xff' * (0x1000000 - len(img)))     # the board's NOR is 16 MB
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', '1',
                        '--nor-image', path, '--rkh', rkh.hex(), '--out', os.path.join(d, 'o')],
                       capture_output=True, timeout=120, cwd=ROOT)
        with open(os.path.join(d, 'o', 'access.log'), errors='replace') as f:
            return [ln for ln in f.read().splitlines() if ln.startswith('BOOT ')]

    def test_test_signed_chain_boots(self):
        img, rkh, _ = _signed_nor()
        self.assertEqual(self.boot(img, rkh), ['BOOT sub-TOC 1: NOLO at 0xa0400'])

    def test_wrong_otp_refuses(self):
        img, rkh, _ = _signed_nor()
        self.assertEqual(self.boot(img, b'\x22' * 16)[0], 'BOOT sub-TOC 1: KEYS do not hash to the OTP root key hash')

    def test_tampered_nolo_refused(self):
        img, rkh, sub = _signed_nor()
        img[sub + 0x20400 + 8] ^= 0x80
        self.assertEqual(self.boot(img, rkh), ['BOOT sub-TOC 1: authenticate image: FAIL (image hash)',
                                               'BOOT no valid sub-TOC with a NOLO: nothing to start, the modem stays dead'])

    def test_tampered_keys_refused(self):
        img, rkh, sub = _signed_nor()
        img[sub + 0x2c000 + 0x300] ^= 1
        self.assertEqual(self.boot(img, rkh)[0], 'BOOT sub-TOC 1: KEYS self-signature')


@unittest.skipUnless(os.path.exists(os.path.join(ROOT, 'roms', 'RM-320')), 'needs the RM-320 flash file')
class NorFromC0r(unittest.TestCase):
    """nor.build with the phone's root key hash (2026-11-26). Bugs: it took the first of the four signed variants of
    each partition (one per root key), so NOLO/UPDAPP and the rest came from different keys; KEYS (a record with no
    data chunks) and PAPUBKEYS (no location) were never written; the result had no verifiable chain."""

    @classmethod
    def setUpClass(cls):
        sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
        import nor, bb5sign
        cls.nor, cls.b = nor, bb5sign
        cls.rkh = nor.device_rkh('nokia-n95-8gb-rm320')
        cls.img, _ = nor.build(nor.device_c0r('nokia-n95-8gb-rm320'), rkh=cls.rkh)

    def test_profile_has_the_rkh(self):
        self.assertEqual(len(self.rkh), 16)

    def test_bank1_chain_verifies(self):
        res = self.b.verify_bank(self.img, 0x80000, self.rkh)
        self.assertTrue(all(r[0] for r in res.values()), res)
        self.assertEqual(set(res), {'KEYS', 'NOLO', 'UPDAPP', 'DSP0', 'MCUSW', 'PAPUBKEYS'})

    def test_papub_id_is_the_fused_hash_of_the_root_list(self):
        res = self.b.verify_bank(self.img, 0x80000, self.rkh)
        self.assertIn('9c5ea53a1f6dbd7df955715e780159991b4b6ea4', res['PAPUBKEYS'][1])

    def test_no_application_side_records(self):
        # the C0R also holds the APE's signed partitions (X-LOADER, KEYS at 0x800, ...): descriptor byte 32 = 1
        self.assertEqual(bytes(self.img[0x800:0x1000]), b'\xff' * 0x800)
        self.assertEqual(bytes(self.img[0x2000:0x2400]), b'\xff' * 0x400)

    def test_pa_directory_left_to_the_stand_in(self):
        self.assertEqual(bytes(self.img[0xb0000:0xb0400]), b'\xff' * 0x400)


@unittest.skipUnless(HAVE_FW, 'no extracted MCUSW in build/n95-cmt')
class Image(unittest.TestCase):
    def setUp(self):
        self.dir = _mkdtemp()
        self.img = open(probe.build_image(self.dir), 'rb').read()

    def test_header_then_code(self):
        self.assertEqual(len(self.img), probe.MCUSW_END - probe.MCUSW_NOR)
        self.assertEqual(struct.unpack_from('<I', self.img, 0x1c)[0], 0x3d0)     # entry offset
        self.assertEqual(struct.unpack_from('<I', self.img, 0x148)[0], 0x3d0)

    def test_entry_is_arm_sub_r4_pc(self):
        # 0xf01003d0: sub r4, pc, #8 (r4 = the image base) -- the entry the machine resets to
        self.assertEqual(struct.unpack_from('<I', self.img, 0x3d0)[0], 0xe24f4008)


@unittest.skipUnless(HAVE_FW and HAVE_QEMU, 'needs build/n95-cmt and build/qemu-modern')
class Boot(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.out = _mkdtemp()
        r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--boot', 'mcusw', '--secs', '1.5',
                            '--out', cls.out], capture_output=True, text=True, timeout=60)
        cls.report = r.stdout
        cls.access = open(os.path.join(cls.out, 'access.log')).read()

    def test_l2_clean_by_way_poll_no_longer_spins(self):
        # bug: without an L2 controller at 0x50000000 the clean+invalidate-by-way poll (write 0xff to
        # +0x7fc, wait for 0) at 0xf0107756 spun forever; the map's "dev l2x0" completes it
        self.assertNotRegex(self.report, r'R15=f0107756')
        self.assertNotIn('a=500007fc', self.access)

    def test_reaches_bse_pre_init_trace(self):
        # the trace port gets the bse_pre_init format string ("BSE:" = 0x3a455342 little-endian)
        self.assertIn('a=401ef008 s=4 v=3a455342', self.access)

    def test_stays_in_mcusw_no_exception(self):
        self.assertRegex(self.report, r'R15=f01')     # still in MCUSW, no exception vector


@unittest.skipUnless(HAVE_FW and HAVE_QEMU and os.path.exists(probe.os.path.join(ROOT, 'roms', 'RM-320')),
                     'needs the RM-320 flash file, build/n95-cmt and build/qemu-modern')
class NoloBoot(unittest.TestCase):
    """The real chain: NOLO (modem loader) from the NOR image, then MCUSW (tools/cmt/probe.py --boot nolo)."""

    @classmethod
    def setUpClass(cls):
        cls.out = _mkdtemp()
        r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', '3',
                            '--out', cls.out], capture_output=True, text=True, timeout=120)
        cls.report = r.stdout
        cls.access = open(os.path.join(cls.out, 'access.log')).read()
        sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
        import xti
        cls.trace = '\n'.join(xti.render(d) for _, d in
                              xti.messages(open(os.path.join(cls.out, 'access.log.stream'))))

    def test_nolo_version_line(self):
        self.assertIn('SW : loader_2006_wk41', self.trace)

    def test_asic_type_known(self):
        # bug: with the id register unanswered NOLO printed "Unknown ASIC type" and MCUSW later took the
        # unknown-chip path (a call into the boot ROM's dispatcher + 4); the map's "val 0x20030300"
        self.assertNotIn('Unknown ASIC type', self.trace)
        self.assertIn('HW : RAP3Gv1.10 PA', self.trace)

    def test_pll_lock_bits(self):
        # bug: NOLO spun in FUN_080a11b8 waiting for PLL lock (bit 4 of 0x20032d2c); the map's "orbits"
        self.assertIn('Set MCU and DSP speed', self.trace)
        self.assertIn('hw_conf: MCU speed: 332.8 MHz', self.trace)
        self.assertIn('hw_conf: DSP speed: 235.2 MHz', self.trace)

    def test_sdram_found(self):
        # bug: with the NOR at 0x08000000 (a wrong guess) NOLO's SDRAM probe there failed: "No SDRAM found"
        self.assertNotIn('No SDRAM found', self.trace)
        self.assertIn('hw_conf: SDRAM: 32 MB at 08000000', self.trace)

    def test_nor_flash_detected(self):
        # bug: a plain ROM does not answer the Intel read-id command: "NOR Flash 0 not found", and MCUSW
        # failed 'running_in_sdram || ... HW_CONF_NOR_FLASH_ID' (bse_mmu_init.c#1917); now pflash_cfi01 with
        # device-width 2 (without it word 0 read 0x8988 = id0 << 8 | id1, not 0x89)
        self.assertIn('NOR Flash 0 detected (Mfr: 0089, Dev: 8809', self.trace)
        self.assertNotIn('HW_CONF_NOR_FLASH_ID', self.trace)

    def test_mcusw_authenticated_through_bootrom_stub(self):
        self.assertIn('BOOTROM ffff1209 fn=0x14', self.access)
        self.assertIn('Authenticate MCUSW', self.trace)

    def test_mmu_on_survives_prefetch(self):
        # bug: MCUSW enables its MMU at its physical address and relies on the prefetched "nop; bx lr";
        # QEMU ended the TB at the SCTLR write and faulted at 0x3e6b28 (patch 0011, x-sctlr-prefetch)
        self.assertIn('BSE: MMU switched on, R/O offset 0xEFD20000', self.trace)

    def test_tcm_etm_registers_and_delay_calibration(self):
        # bugs: UNDEF on "mrc p15, 0, r1, c9, c1, 0" (DTCM region) at 0xf0107148, then a spin on ETMSR bit 1
        # at 0xf0107570 (patch 0011, x-arm1136-tcm-etm), then a spin on a stopped counter at 0x20040490
        # (map "counter"): MCUSW now gets past its delay calibration to the chip-id read
        self.assertNotIn('Stack dump from address', self.trace)
        self.assertRegex(self.access, r'W pc=f0[0-9a-f]+ a=20030300 s=4 v=0000000a')   # (PCs approximate: TB chaining)

    def test_secure_call_gate_round_trip(self):
        # bug: MCUSW's first secure (PA) call jumped to the boot ROM's ARM gate 0xffff7be4 (zeros) and fell
        # into the high vectors; the map's "bootrom-pa" stub answers and returns through the resume address
        self.assertIn('PACALL fn=0x18', self.access)
        self.assertIn('MTC_Prod_RatSet', self.trace)          # MCUSW went on to start MTC

    def test_dsp_image_authenticated(self):
        # bug: "Illegal DSP code record" (hal_mdi.c#692): the gate answered 0 to function 0x14
        # (authenticate image) for the DSP0 header at 0x200000; it now answers 1 as NOLO's dispatcher does
        self.assertRegex(self.access, r'PACALL fn=0x14 .*a2=00200000.*-> 1 \(authenticate image: OK\)')

    def test_power_on_reason_and_battery(self):
        # bugs: the power task (FUN_f01793ca) switched the modem off: no start-up reason (Retu 0x16 read 0),
        # then a battery under 3400 mV (Retu ADC unanswered); now Retu 0x16 = 0x2520 (0x0500 + power key released,
        # see test_power_key_released, + SIM card switch, test_sim_no_card), ADC ch 1/8 = 0x200
        self.assertIn('CBUS R dev=1 reg=0x16 v=2520', self.access)
        self.assertNotIn('BSI out of range', self.trace)
        self.assertNotRegex(self.report, r'R15=f010c36c')      # the power-off loop (FUN_f010c354)

    def test_cbus_semaphore_read_to_take(self):
        # bug: a write-stores semaphore at 0x20040204 read back 0xffffffff after a release and the CBUS
        # access spun in FUN_f010dd88; "hwsem" reads 1 (and takes it) when free, any write frees it
        self.assertRegex(self.access, r'CBUS [RW] dev=1 ')

    def test_pmm_one_word_buffered_write(self):
        # bug: QEMU's pflash_cfi01 dropped a one-word buffered write (count 0) as a programming error, the
        # PMM record header write failed and MCUSW asserted (pmm_record_background.c#1768) -> patch 0012
        self.assertNotIn('hw_reset_generate(13)', self.trace)   # 13 = assertion (24, the APE sync timeout, is expected)

    def test_interrupts_and_os_timer(self):
        # missing: no interrupt controller or OS timer, MCUSW idled in WFI forever; now "intc" (0x20400000)
        # and "oneshot" (0x20040100, 32.768 kHz, interrupt 0x2c) let the scheduler run (dozens of IRQs in 3 s)
        irqs = open(os.path.join(self.out, 'int.log')).read().count('Taking exception 5')
        self.assertGreater(irqs, 10)

    def test_ssi_link_comes_up(self):
        # the SSI model + APE peer (map "ssi"): the peer sends the link start 0x00000000, the modem's handler
        # reads it from SSR+0x80 (interrupt 0x3c; bug: the controller acknowledged on a +0x08 read, which the
        # idle code polls, so the interrupt was lost); it used to answer 0x10000ffe once its wake-test timer
        # (hal_timer.c, 0x20040180 at 9.6 MHz, interrupt 0x24; bug: not modelled, the timeout never came)
        # expired; now the peer plays the wake test (see test_wake_test_passes)
        self.assertIn('CMT read ctrl 00000000', self.access)
        self.assertRegex(self.access, r'ctrl <- CMT 10000ff[ef]')

    def test_wake_test_passes(self):
        # bug (2026-11-21): the peer held ACWake high, so the cold-boot wake test failed (0x10000ffe) and the
        # modem's ST_CMT_APE_WAKEUP_TEST (0x3a) reported a failure to the phone. Now ACWake follows CAWake during
        # the test; it took the GenIO pending-pin register (bank 0 +0x3c: learned memory read 0, the dispatcher
        # never saw pin 29) and a fast answer (the modem's timeout is about 1 ms)
        self.assertIn('ACWake low', self.access)
        self.assertIn('ctrl <- CMT 10000fff', self.access)
        self.assertNotIn('ctrl <- CMT 10000ffe', self.access)

    def test_fake_dsp_registers_device_7c(self):
        # bug: MTC's device sync waited for PhoNet device 0x7c (the DSP) and reset with reason 24; the fake DSP
        # (map "dsp") completes the MDI boot handshake and announces 0x7c with a media-0x12 / resource-0xDA message
        self.assertIn('DSP config 00080000 01020304 18010000 00140000', self.access)
        self.assertNotIn('hw_reset_generate(24)', self.trace)

    def test_no_reset_with_power_chip_ids_and_i2c(self):
        # bugs after the sync: hal_light_phy.c#302 (CBUS device 2 type must be 0x0b/0x0d: ids 0x0220/0x0350),
        # hw_audio_tpa6130.c#788 (I2C transfers: the OMAP2-style "i2c" model), a divide by zero in a tick
        # calibration under free-running TCG (probe default -icount shift=2)
        self.assertNotIn('hw_reset_generate', self.trace)

    def test_sos_proxy_registers_itself(self):
        # bugs fixed on the way (2026-11-21): the interrupt controller gated the CPU line on +0x88 (a set/clear
        # pair the OS writes around critical sections, not an IRQ mask), so SSI interrupt 0x3c was never
        # dispatched; the I2C model (16-bit DATA, next byte after the acknowledge, STP clearing) stalled the
        # TPA6130 driver, and with it MTC's start-up. Now MTC broadcasts MTC_STATE_INFO_IND (state 8, action 0x0c)
        # and the SOS proxy registers with the SSI driver by itself
        self.assertNotIn('hw_reset_generate', self.trace)

    def test_modem_answers_mtc_state_query(self):
        # the whole chain (2026-11-21): the APE peer activates the SOS media (router media control 0xD7: 03, then
        # 09 with byte 11 = 3; bug: without it MTC's reply could not leave and MTC asserted mtc_srv.c#3689
        # "!status"), messages carry the SOS media id 0x1b (bug: with 0 they took the proxy's control path and
        # the sender device 0x6c was never learned); then MTC_STATE_QUERY_REQ is answered by the modem itself.
        # Since the self-test loopbacks and the hash accelerator the answer is state 0x0a (RF_INACTIVE, offline):
        # bug (2026-11-21): without the "sham" device the PRNG seeding in the WCDMA core appl 0x3e's init waited
        # forever for the hash's output-ready bit, so MTC stalled creating group 10 and never sent
        # MTC_STATE_INFO_IND, and the SOS proxy never registered
        out = _mkdtemp()
        m = os.path.join(out, 'q.map')
        with open(m, 'w') as f:
            f.write(open(os.path.join(ROOT, 'tools', 'cmt', 'n95-cmt.map')).read())
            f.write('\nssisendat 2000 00006c1506000020010200 00\n')
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', '8', '--map', m,
                        '--out', out], capture_output=True, text=True, timeout=120)
        with open(os.path.join(out, 'access.log')) as f:
            access = f.read()
        self.assertRegex(access, r'ISI CMT->APE res=15 tid=01 id=65 robj=20 sobj=30 len=12: 1b 6c 00 15 06 00 20 30 '
                                 r'01 65 0a 0a')

    def test_phone_selftest_run_results(self):
        # the phone's DosServer asks the modem's ST server for the start-up test list (35/02 {01 00}) and runs
        # them (35/00 {02 00}); the run response lists the failed tests. Bugs fixed (2026-11-21): power key
        # stuck (0x5a, Retu 0x16 bit 5), sleep clock (0x38: the DSP's E6/0D reply, map "dspreply"), CMT-APE
        # wake-up (0x3a, the peer's wake test), security (0x5d: the PA_ESN entry of the stand-in PA directory,
        # map "pa", nor.pa_stub). Nothing fails any more.
        out = _mkdtemp()
        m = os.path.join(out, 'st.map')
        with open(m, 'w') as f:
            f.write(open(os.path.join(ROOT, 'tools', 'cmt', 'n95-cmt.map')).read())
            f.write('\nssisendat 3000 00006c350600001800020100\nssisendat 3500 00006c350600001800000200\n')
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', '8', '--map', m,
                        '--out', out], capture_output=True, text=True, timeout=120)
        with open(os.path.join(out, 'access.log')) as f:
            access = f.read()
        run = re.search(r'ISI CMT->APE res=35 tid=00 id=01 .*?: ((?:[0-9a-f]{2} ?)+)', access)
        self.assertIsNotNone(run)
        data = bytes.fromhex(run.group(1).replace(' ', ''))[10:]
        failed = {data[i + 2] for i in range(2, len(data) - 3, 4) if data[i] == 1 and data[i + 1] == 4}
        self.assertEqual(data[:2], b'\x00\x00')     # status OK, no failed-test sub-blocks
        self.assertEqual(failed, set())

    def test_selftest_loopbacks_give_normal_startup(self):
        # bug (2026-11-21): nothing looped the self-test outputs back (ear data, SIM clock/IO, MBUS: map "setclr"
        # and "loop" lines), four start-up self-tests failed, MTC reported startup reason 8 and state 8
        # (SELFTEST_FAIL), and the linked N95's Starter took startup reason 7 and went to its fatal state 0xFA
        self.assertIn('mtc_startup_reason: 1,', self.trace)
        self.assertNotIn('mtc_startup_reason: 8,', self.trace)

    def test_power_key_released(self):
        # bug (2026-11-21): Retu 0x16 bit 5 (power key line, 1 = released) read 0, so ST_PWR_KEY_TEST (0x5a)
        # reported a stuck key and the phone's DosServer declared the modem's self-test failed
        v = int(re.search(r'CBUS R dev=1 reg=0x16 v=([0-9a-f]{4})', self.access).group(1), 16)
        self.assertTrue(v & 0x20)

    def test_pa_stub_directory(self):
        # nor.pa_stub: entry 0 = {offset, name "PA_ESN" at +0x14}, the next entry erased (ends the directory)
        sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
        import nor
        img = nor.pa_stub(bytearray(b'\xff' * 0x100000), ['PA_ESN'])
        e = nor.PA_DIR
        self.assertEqual(int.from_bytes(img[e:e + 4], 'little'), nor.PA_STUB_OFFSET)
        self.assertEqual(bytes(img[e + 0x14:e + 0x1b]), b'PA_ESN\0')
        self.assertEqual(img[e + 32 + 0x14], 0xff)

    def test_pmm_records_format(self):
        # nor.pmm_records: page headers (active small page 0xe8000 = cc) and a record header
        # {ff, 30, group, index, ffff, len32, total32} at page + 12
        sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
        import nor
        img = nor.pmm_records(bytearray(b'\xff' * 0x1000000), small=[(0x139, 0, bytes(0x267))])
        p = nor.PMM + 0xe8000
        self.assertEqual(bytes(img[p:p + 12]), b'\xf0\xf0\x03\x00\xff\xff\xff\xcc\0\0\0\0')
        self.assertEqual(bytes(img[p + 12:p + 28]),
                         struct.pack('<BBHHHII', 0xff, 0x30, 0x139, 0, 0xffff, 0x267, (16 + 0x267 + 1) & ~1))

    def test_wlan_permanent_data_read(self):
        # bug (2026-11-21): the PMM area was erased, so WlanServer's PN_PERMANENT_DATA read of group 0x139
        # (615 bytes) got status 11 (no such record), WlanServer exited -5 and IPWServer / the Telephone app
        # panicked; the map's "pmm 0x139 0 0x267" stand-in record answers it with status 00
        out = _mkdtemp()
        m = os.path.join(out, 'p.map')
        with open(m, 'w') as f:
            f.write(open(os.path.join(ROOT, 'tools', 'cmt', 'n95-cmt.map')).read())
            f.write('\nssisendat 3000 00006c231200001801040139000000000000000000000267\n')
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', '6', '--map', m,
                        '--out', out], capture_output=True, text=True, timeout=120)
        with open(os.path.join(out, 'access.log')) as f:
            access = f.read()
        self.assertRegex(access, r'ISI CMT->APE res=23 tid=01 id=05 \S+ \S+ len=640: 1b 6c 00 23 7a 02 18 2a 01 05 00')

    def test_sim_no_card(self):
        # bug (2026-11-21): with Retu 0x16 bit 13 clear the SIM driver only told the APDU server "no card", the SIM
        # server waited in state 4 for card news and 09/C0 answered 4B (not ready) forever, so the phone's start-up
        # waited for the SIM state. Now the driver powers the card, the Retu SIM timer (map "retuirq") expires with
        # no answer-to-reset and the SIM server concludes "no card": C1 {00 06}
        out = _mkdtemp()
        m = os.path.join(out, 's.map')
        with open(m, 'w') as f:
            f.write(open(os.path.join(ROOT, 'tools', 'cmt', 'n95-cmt.map')).read())
            f.write('\nssisendat 6000 00006c090600000707c00000\n')
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', '8', '--map', m,
                        '--out', out], capture_output=True, text=True, timeout=120)
        with open(os.path.join(out, 'access.log')) as f:
            access = f.read()
        self.assertIn('SIM timer expired: event 5', access)
        self.assertRegex(access, r'ISI CMT->APE res=09 tid=07 id=c1 .*: 1b 6c 00 09 0a 00 07 36 07 c1 00 06')

    def _probe_with(self, extra, secs=8, cut=None):
        out = _mkdtemp()
        m = os.path.join(out, 'x.map')
        text = open(os.path.join(ROOT, 'tools', 'cmt', 'n95-cmt.map')).read()
        if cut:
            text = '\n'.join(ln for ln in text.splitlines() if not ln.startswith(cut))
        with open(m, 'w') as f:
            f.write(text + '\n' + extra + '\n')
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', str(secs), '--map', m,
                        '--out', out], capture_output=True, text=True, timeout=120)
        with open(os.path.join(out, 'access.log')) as f:
            return f.read()

    TIME_QUERY = 'ssisendat 9000 00006c1906000018180a0000'
    TIME_ANSWER = r'ISI CMT->APE res=19 tid=18 id=0b .*: 1b 6c 00 19 16 00 18 29 18 0b .* 04 04 (\w\w) 00'

    def test_modem_time_kept(self):
        # bug (2026-11-22): the modem reported its time invalid (19/0B sub-block 04 = 2), so the phone asked for the
        # date and time at every start and its start-up then stalled (state 14). The time appl keeps the stored time
        # only with a charged backup battery (ADC request 0x13 = Retu channel 12 >= 1700 mV; it read 0, "RTC
        # lost"), Retu's RTC marker (reg 5 = 0x007d) and the PMM group 8 records 0, 1 (equal) and 7 (fingerprint)
        import re
        m = re.search(self.TIME_ANSWER, self._probe_with(self.TIME_QUERY, secs=12))
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), '01')

    def test_modem_time_lost_without_backup_battery(self):
        # the same with the backup battery channel at 0: the time counts as lost (as a phone whose RTC battery ran
        # down), sub-block 04 = 2
        import re
        m = re.search(self.TIME_ANSWER, self._probe_with(self.TIME_QUERY, secs=12, cut='retuadc 12 '))
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), '02')

    def test_power_off_request_expires_retu_watchdog(self):
        # bug (2026-11-22): Switch off on the linked N95 never ended: the modem answered MTC_POWER_OFF_REQ (15/03 ->
        # 66) and set Retu's watchdog (reg 0x17) to 0, which on the real phone cuts the power, but nothing modelled
        # that. Now the probe stops on it (and syborg-modem powers the phone off when the link closes)
        access = self._probe_with('ssisendat 9000 00006c150600002002030000', secs=20)
        self.assertRegex(access, r'ISI CMT->APE res=15 tid=02 id=66 ')
        self.assertIn('Retu watchdog expired (reg 0x17 = 0): power off', access)

    def test_bad_loop_term_is_refused(self):
        out = _mkdtemp()
        m = os.path.join(out, 'bad.map')
        with open(m, 'w') as f:
            f.write('loop 0x20031dc8 0x10000 x:0x19:0x2000\n')
        r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', '0.1', '--map',
                            m, '--out', out], capture_output=True, text=True, timeout=60)
        err = os.path.join(out, 'qemu.err')
        said = r.stdout + r.stderr + (open(err).read() if os.path.exists(err) else '')
        self.assertIn("bad loop term 'x:0x19:0x2000'", said)

    def test_reaches_os_idle(self):
        # ACCPLL latch (0x20032d8c bit 4 follows 0x20032c88/84), I2C buses 1/2 (rev 0x36, reset done), the
        # SSI sub-block resets (0x2002434c, 0x20024034, 0x20024464): MCUSW ends its start-up in the OS idle
        # loop (WFI in FUN_f049be40, called from FUN_f010c372)
        # (with interrupts the OS goes on: the idle loop is one of the places the 3 s run may stop in)
        # (0x20024464, once taken for an SSI reset bit, is the hash accelerator's reset-done: map "sham")
        self.assertIn('MTC_Prod_RatSet', self.trace)


@unittest.skipUnless(shutil.which('gcc'), 'needs gcc')
class ShamModel(unittest.TestCase):
    """The modem's SHA-1/MD5 accelerator model (syborg_cmt_sham.h) driven as the firmware's driver does, against
    hashlib: full blocks, then a close block with the 0..64 byte remainder (padding into one or two blocks)."""

    @classmethod
    def setUpClass(cls):
        cls.exe = os.path.join(_mkdtemp(), 'sham')
        subprocess.run(['gcc', '-std=gnu11', '-O1', '-Wall', '-Wno-unused-function', '-o', cls.exe,
                        os.path.join(ROOT, 'tests', 'cmt_sham_harness.c')], check=True)

    def digest(self, alg, m):
        return subprocess.run([self.exe, alg, m.hex()], capture_output=True, text=True, check=True).stdout.strip()

    def test_edge_lengths_match_hashlib(self):
        for n in (0, 1, 3, 4, 55, 56, 57, 63, 64, 65, 119, 120, 127, 128, 129, 300):
            m = bytes((i * 7 + n) & 0xff for i in range(n))
            for alg in ('sha1', 'md5'):
                with self.subTest(alg=alg, n=n):
                    self.assertEqual(self.digest(alg, m), hashlib.new(alg, m).hexdigest())

    def test_known_vector(self):
        self.assertEqual(self.digest('sha1', b'abc'), 'a9993e364706816aba3e25717850c26c9cd0d89d')

    def test_streaming_whole_message_control(self):
        # regression (N8 RAP3NAND "Check hash"): one control write carries the whole length (> 64) and the
        # blocks follow without further control writes; the model took the length as 7 bits and never set
        # output ready, so the loader waited for ever at 0x10016dde
        for n in (65, 127, 128, 129, 640, 4096, 64 * 1000 + 17):
            m = bytes((i * 13 + n) & 0xff for i in range(n))
            for alg in ('sha1', 'md5'):
                with self.subTest(alg=alg, n=n):
                    self.assertEqual(self.digest(alg + 's', m), hashlib.new(alg, m).hexdigest())



class KeptMemory(unittest.TestCase):
    """map "keep BASE SIZE NAME [SEED]" (probe.py keeps / serve_link): modem memory a phone keeps in flash (the
    RAPUYAMA PMM drive) loaded from the session's copy, else the seed, and saved back when the modem powers off or
    the probe is stopped (sydb --modem real)"""

    def setUp(self):
        self.d = _mkdtemp()
        self.seed = os.path.join(self.d, 'seed.bin')
        with open(self.seed, 'wb') as f:
            f.write(bytes(range(256)) * 16)
        self.state = os.path.join(self.d, 'st')
        os.makedirs(self.state)

    def line(self, name='kept.bin', seed=True):
        return 'ram 0x10000000 0x200000\nkeep 0x10100000 0x1000 %s%s\n' % (name, ' ' + self.seed if seed else '')

    def test_seed_without_a_saved_copy(self):
        out, save = probe.keeps(self.line(), self.state)
        self.assertIn('load 0x10100000 %s' % self.seed, out)
        self.assertEqual(save, [(0x10100000, 0x1000, os.path.join(self.state, 'kept.bin'))])
        self.assertIn('ram 0x10000000 0x200000', out)
        self.assertNotIn('keep ', out)

    def test_saved_copy_wins_over_the_seed(self):
        mine = os.path.join(self.state, 'kept.bin')
        open(mine, 'wb').close()
        out, _ = probe.keeps(self.line(), self.state)
        self.assertIn('load 0x10100000 %s' % mine, out)
        self.assertNotIn(self.seed, out)

    def test_without_state_seed_only_nothing_saved(self):
        # stand-alone runs (tests, tools/cmt/n8pmm.sh) never write a phone's state
        out, save = probe.keeps(self.line(), None)
        self.assertIn('load 0x10100000 %s' % self.seed, out)
        self.assertEqual(save, [])

    def test_nothing_to_load_starts_empty_but_is_saved(self):
        out, save = probe.keeps(self.line(seed=False), self.state)
        self.assertNotIn('load ', out)
        self.assertEqual(len(save), 1)

    def test_keepsync_line_and_stale_copy_removed(self):
        # the board writes STATE/NAME.sync at the phone's MTC_POWER_OFF_REQ; one left by an earlier run is never used
        mine = os.path.join(self.state, 'kept.bin')
        open(mine + '.sync', 'wb').close()
        out, _ = probe.keeps(self.line(), self.state)
        self.assertIn('keepsync 0x10100000 0x1000 %s.sync' % mine, out)
        self.assertFalse(os.path.exists(mine + '.sync'))
        out, _ = probe.keeps(self.line(), None)
        self.assertNotIn('keepsync', out)

    def test_name_must_not_be_a_path(self):
        with self.assertRaises(SystemExit):
            probe.keeps(self.line(name='../x.bin'), self.state)

    def test_map_dir_points_the_seed_at_that_phones_file(self):
        # per-phone state: another phone's seed is never taken, even when that phone has none
        lines = 'keep 0x1e000000 0x200000 modem-pmm.bin build/n8-cmt/snap/pmm_1e000000.bin\n'
        out = probe.map_dir_swap(lines, ['build/n8-cmt=build/cmt-none'])
        self.assertIn('build/cmt-none/snap/pmm_1e000000.bin', out)
        self.assertNotIn('build/n8-cmt/', out)

    PROG = (0xe59f001c, 0xe59f201c, 0xe59f301c, 0xe5823000,       # r0 = CBUS, r2 = kept memory, [r2] = 0xdeadbeef
            0xe3a01000, 0xe5801020, 0xe3a01057, 0xe580101c,       # Retu (CBUS dev 1) reg 0x17 = 0: power off
            0xeafffffe, 0x30000000, 0x10100000, 0xdeadbeef)

    def linked(self, power_off, sync=None):
        prog = list(self.PROG)
        if not power_off:
            prog[4] = 0xeafffffe                                  # loop after the marker, never power off
        with open(os.path.join(self.d, 'prog.bin'), 'wb') as f:
            f.write(struct.pack('<12I', *prog))
        m = os.path.join(self.d, 'k.map')
        with open(m, 'w') as f:
            f.write('ram 0x10000000 0x200000\nload 0x10000000 %s/prog.bin\ncbus 0x30000000\n'
                    'keep 0x10100000 0x1000 kept.bin %s\n' % (self.d, self.seed))
        out = os.path.join(self.d, 'o')
        p = subprocess.Popen([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--boot', 'map',
                              '--entry', '0x10000000', '--map', m, '--out', out, '--secs', '0', '--link',
                              os.path.join(self.d, 'l.sock'), '--state', self.state],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if not power_off:
            for _ in range(100):                                  # running: the marker is written at once
                if os.path.exists(os.path.join(out, 'pwr.sock')):
                    break
                time.sleep(0.05)
            time.sleep(1)
            if sync is not None:                                  # as the board writes it at MTC_POWER_OFF_REQ
                with open(os.path.join(self.state, 'kept.bin.sync'), 'wb') as f:
                    f.write(sync)
            p.terminate()
        said = p.communicate(timeout=60)[0]
        with open(os.path.join(out, 'power.txt')) as f:
            why = f.read().strip()
        return said, why

    def check_saved(self):
        with open(os.path.join(self.state, 'kept.bin'), 'rb') as f:
            kept = f.read()
        with open(self.seed, 'rb') as f:
            seed = f.read()
        self.assertEqual(kept[:4], struct.pack('<I', 0xdeadbeef))     # what the modem wrote
        self.assertEqual(kept[4:], seed[4:])                          # the rest from the seed

    @unittest.skipUnless(HAVE_QEMU, 'needs build/qemu-modern')
    def test_saved_when_the_modem_powers_off(self):
        said, why = self.linked(True)
        self.assertEqual(why, 'off', said)
        self.check_saved()
        self.assertFalse(os.path.exists(os.path.join(self.state, 'kept.bin.new')))

    @unittest.skipUnless(HAVE_QEMU, 'needs build/qemu-modern')
    def test_regression_synced_copy_wins_over_memory(self):
        # bug (2026-11-27): the 808's drive saved as ISASW left it at its power off made the next start reset the modem
        # (self-test server, reset generate 13); the copy taken at the phone's power off request is what is kept
        said, _ = self.linked(False, sync=b'\x5a' * 0x1000)
        with open(os.path.join(self.state, 'kept.bin'), 'rb') as f:
            self.assertEqual(f.read(), b'\x5a' * 0x1000, said)
        self.assertFalse(os.path.exists(os.path.join(self.state, 'kept.bin.sync')))

    @unittest.skipUnless(HAVE_QEMU, 'needs build/qemu-modern')
    def test_saved_when_stopped(self):
        # sydb stop / the window closed without switching off: the drive is kept as it is
        said, why = self.linked(False)
        self.assertEqual(why, 'stop', said)
        self.check_saved()


class TempDirsLeaked(unittest.TestCase):
    """Bug (2026-11-26): this file's probe output dirs were never removed (see _mkdtemp)."""

    def test_temp_dirs_are_removed(self):
        d = _mkdtemp(prefix='leak-')
        open(os.path.join(d, 'access.log'), 'w').close()
        _cleanup()
        self.assertFalse(os.path.exists(d))

if __name__ == '__main__':
    unittest.main()

#!/usr/bin/env python3
"""The N8's (RAPUv11) USB flash route on the emulated boot ROM (docs/research/n8-usb-flash.md, 2026-11-26).

Offline (needs Nokia's .fg files, ~/Documents/nokia_tool/Flash): the per-key variants of the secondary boot and
the flash algorithm for the N8's root key hash verify (KEYS self-signature, SILO and ALG header signatures and image
hashes). Boot (N8USB_BOOT=1, runs the probe): boot ROM -> 2nd -> algorithm, with the ROM's checks on.

Bugs these cover:
- BootMediaX: the 2nd's TOC names its media "BOOT_MEDIAX"; left so, the 2nd read media 0x28 and panicked (media.c
  line 0x101); the ROM sets '1' (USB).
- AlgStartedWithMmuOn: the algorithm rebuilds its page table in place and faulted at 0x10000800 under the 2nd's MMU;
  the ROM starts images with the MMU and caches off.
- AlgArgsInRegisters: the algorithm walked a garbage boot-info list (the ROM passed nothing in r0-r3).
- OneNandNotReadyAtPowerUp: the OneNAND model's INT bit was 0 after reset; the algorithm waited for it forever.
- NoVbarOnArm1176 (QEMU patch 0013), SmcUndefWithoutEl3 (patch 0014 + the board's secure-call answers).
- InDeliveredWithoutData: the ROM model gave every IN to the algorithm's callback at once; with wValue 0 it ended the
  algorithm's receive and the algorithm ran the frame in its buffer again ('P' 3C formatted the OneNAND on every
  answer poll). The ROM now NAKs an IN until the program sends.
- TwoXProgramUnknown: the OneNAND model did not know 2X Program (0x7d/0x7f): an error, the pages left erased.
- DefaultPartitionTable: the bench phone's BML format had one catch-all partition, the algorithm formatted with its
  default table and dropped writes past 0x3c00000; the bench image now has the file's partition table.
Flash (N8USB_FLASH=1, about 2 minutes): core + rofs2 + rofs3 of RM-596 111.040.1511 on the bench phone image, every
data frame checked in the OneNAND afterwards.
"""
import hashlib, os, socket, struct, subprocess, sys, tempfile, time, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
import n8usb  # noqa: E402
import bb5sign  # noqa: E402
import probe  # noqa: E402

RKH = bytes.fromhex('916f75217f32081248b15c38dfc8e81b')     # the N8's root key hash (its flash's KEYS, n8-cmt doc 5d)
HAVE_FG = all(os.path.exists(os.path.join(n8usb.FG_DIR, f)) for f in (n8usb.SECOND, n8usb.ALG))


@unittest.skipUnless(HAVE_FG, "needs Nokia's RAPUv11 .fg files in ~/Documents/nokia_tool/Flash")
class Files(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.d2 = open(os.path.join(n8usb.FG_DIR, n8usb.SECOND), 'rb').read()
        cls.da = open(os.path.join(n8usb.FG_DIR, n8usb.ALG), 'rb').read()

    def test_second_boot_for_the_n8_key_verifies(self):
        img = n8usb.second_image(self.d2, RKH)
        ko, kn = n8usb.toc(img, 'KEYS')
        so, _ = n8usb.toc(img, 'ULO')
        keys = img[ko:ko + kn]
        mods = bb5sign.keys_moduli(keys)
        self.assertEqual(bb5sign.keys_rkh(keys), RKH)
        self.assertIsNotNone(bb5sign.keys_signature(keys, mods))
        self.assertEqual(bb5sign.check_image(img, so, mods), (True, 'ok'))

    def test_phoenix_usb_media_bytes(self):
        # UsbMediaBytesMissing (2026-11-26, a real N8's boot ROM did not start the 2nd, the phone booted normally 25 s
        # later): Phoenix (FUN_1000b4bb) sets BOOT_MEDIAX -> BOOT_MEDIA1 and renames the TOC entry SILO -> ULO for a
        # USB boot; the image went out as in the file
        img = n8usb.second_image(self.d2, RKH)
        self.assertIn(b'BOOT_MEDIA1', img)
        self.assertNotIn(b'BOOT_MEDIAX', img)
        self.assertNotIn(b'SILO', img)
        self.assertEqual(n8usb.toc(img, 'ULO')[0], 0x660)

    def test_keys_area_past_the_record_stays_as_in_the_file(self):
        # KeysRecordOverrun (2026-11-26, a real N8's boot ROM did not start the 2nd): 0x580 bytes were copied from the
        # header's KEYS record (0x544 bytes), the rest the next key's record instead of the file's 0xff
        img = n8usb.second_image(self.d2, RKH)
        ko, kn = n8usb.toc(img, 'KEYS')
        tail = self.d2[n8usb.fg_body(self.d2):]
        self.assertEqual(img[ko + 0x544:ko + kn], tail[ko + 0x544:ko + kn])
        self.assertEqual(set(img[ko + 0x544:ko + kn]), {0xff})

    def test_another_key_has_no_variant(self):
        with self.assertRaises(SystemExit):
            n8usb.second_image(self.d2, bytes(16))

    def test_algorithm_frames_checksums_and_selection(self):
        fr = n8usb.frames(self.da, n8usb.fg_body(self.da))
        # the whole file: 85 frames (all 34 keys) in nokia_tool's; a copy rebuilt from a capture has only the phone's key
        self.assertEqual(len(fr), 17 if os.environ.get('N8USB_FG_DIR') else 85)
        self.assertTrue(all(f[3] for f in fr))
        sel = n8usb.alg_frames(self.da, RKH)
        self.assertEqual(len(sel), 17)                  # TOC, PASUBTOC + ALG header for the key, 14 code blocks
        keyed = [f for f in sel if f[2][0][0] == 0x27]
        self.assertEqual({f[2][0][1][20:23] for f in keyed}, {b'PAS', b'ALG'})

    def test_algorithm_variant_verifies_with_the_n8_keys(self):
        img = n8usb.second_image(self.d2, RKH)
        ko, kn = n8usb.toc(img, 'KEYS')
        mods = bb5sign.keys_moduli(img[ko:ko + kn])
        mem = bytearray(0x40000)
        for f in n8usb.alg_frames(self.da, RKH):
            ad, raw = f[4]
            if 0x1000d000 <= ad < 0x1004d000:
                mem[ad - 0x1000d000:ad - 0x1000d000 + len(raw)] = raw
        self.assertEqual(bb5sign.check_image(mem, 0, mods), (True, 'ok'))

    def test_frame_checksum(self):
        self.assertEqual(n8usb.frame(0x59, [(0x3e, b'')]), bytes([0x59, 1, 0x3e, 0, 0xff - (1 + 0x3e)]))


FW = os.path.join(ROOT, 'roms', 'RM-596', '111.040.1511')
CORE = os.path.join(FW, 'RM-596_111.040.1511_79u_prd.core.fpsx')


@unittest.skipUnless(os.path.exists(CORE), 'needs the RM-596 111.040.1511 flash files in roms/')
class FpsxFrames(unittest.TestCase):
    def test_header_records(self):
        recs = n8usb.header_records(CORE)
        self.assertEqual([(chr(c), [i for i, _ in sbs]) for c, sbs in recs], [('R', [0x2f]), ('O', [0x12, 0x19])])
        er = dict(recs[1][1])[0x12]
        self.assertEqual(er[:3], bytes([0, 3, 0]))
        self.assertEqual(len(er), 3 + 8 * 3)                        # three ranges, up to the end of ROFS

    def test_partition_table(self):
        self.assertEqual(n8usb.partition_table(CORE),
                         [(3, 2, 10, 338), (4, 2, 348, 1520), (8, 1, 1872, 2096), (10, 1, 3968, 32)])

    def test_data_frames_and_key_selection(self):
        fr = n8usb.flash_frames(CORE, RKH)
        self.assertEqual(sum(1 for f in fr if f[2][0][0] == 0x17), 510)
        keyed = [f for f in fr if f[2][0][0] in (0x27, 0x28)]
        self.assertTrue(keyed and all(f[2][0][1][:16] == RKH for f in keyed))
        names = {f[2][0][1][20:32].rstrip(b'\0\xff') for f in keyed}
        self.assertLessEqual({b'KEYS', b'PRIMAPP', b'RAP3NAND', b'SOS+CORE'}, names)

    def test_data_check_is_xor16(self):
        f = n8usb.flash_frames(CORE, RKH)[0]
        self.assertEqual(struct.unpack('>H', f[2][0][1][3:5])[0], n8usb.xor16(f[4][1]))

    def test_split_keeps_check_and_addresses(self):
        f = [f for f in n8usb.flash_frames(CORE, RKH) if f[2][0][0] == 0x17 and len(f[4][1]) == 0x40000][0]
        parts = n8usb.split_data_frame(f[2], f[4])
        self.assertEqual(len(parts), 4)
        for k, (fv, data) in enumerate(parts):
            ln, ad = struct.unpack('>II', fv[10:18])
            self.assertEqual((fv[0], ln, ad), (0x56, 0x10000, f[4][0] + k * 0x10000))
            self.assertEqual(struct.unpack('>H', fv[7:9])[0], n8usb.xor16(data))
            self.assertEqual((0xff - sum(fv[1:-1])) & 0xff, fv[-1])


@unittest.skipUnless(HAVE_FG and os.path.exists(CORE) and os.environ.get('N8USB_FLASH') and os.path.exists(probe.QEMU)
                     and os.path.exists(os.path.join(ROOT, 'build', 'n8-cmt', 'onenand.img')),
                     'set N8USB_FLASH=1 (a whole flash, about 2 minutes)')
class Flash(unittest.TestCase):
    def test_core_rofs2_rofs3_land_in_the_onenand(self):
        files = [CORE, os.path.join(FW, 'RM-596_111.040.1511_01.01_Euro_1_79u_prd.rofs2.fpsx'),
                 os.path.join(FW, 'RM-596_111.040.1511_C00.01_79u_prd.rofs3.fpsx')]
        subprocess.run([os.path.join(ROOT, 'tools', 'cmt', 'build-n8usbrom.sh')], check=True, capture_output=True)
        d = tempfile.mkdtemp(prefix='n8flash-')
        self.addCleanup(__import__('shutil').rmtree, d, True)
        phone, after, sock = (os.path.join(d, n) for n in ('phone.img', 'after.img', 'usb.sock'))
        r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'n8usb.py'),
                            os.path.join(ROOT, 'build', 'n8-cmt', 'onenand.img'), 'image', CORE, phone],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        p = subprocess.Popen([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--cpu', 'arm1176',
                              '--boot', 'map', '--map', os.path.join(ROOT, 'tools', 'cmt', 'n8-usbboot.map'),
                              '--usb', sock, '--rkh', RKH.hex(), '--secs', '0', '--onenand-image', phone,
                              '--onenand-save', after, '--out', os.path.join(d, 'probe')],
                             stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT, cwd=ROOT)
        try:
            for _ in range(100):
                if os.path.exists(sock):
                    break
                time.sleep(0.1)
            dev = n8usb.Dev(sock)
            res = n8usb.boot(dev, n8usb.FG_DIR, log=lambda *_: None)
            self.assertEqual(dev.answer(30), n8usb.ALIVE)
            nf, nb, errors = n8usb.flash(dev, files, res['config'][0x14], log=lambda *_: None)
            self.assertEqual(errors, [])
            self.assertGreater(nb, 0xb000000)
        finally:
            p.terminate()
            p.wait(60)
        for _ in range(60):
            if os.path.exists(after + '.spare'):
                break
            time.sleep(1)
        time.sleep(2)
        same, differ = n8usb.check(after, files, RKH)
        self.assertEqual(differ, [])
        self.assertEqual(same, 757)


@unittest.skipUnless(HAVE_FG and os.environ.get('N8USB_BOOT') and os.path.exists(probe.QEMU) and
                     os.path.exists(os.path.join(ROOT, 'build', 'n8-cmt', 'onenand.img')),
                     'set N8USB_BOOT=1 (needs build/qemu-modern, build/n8-cmt/onenand.img, the .fg files)')
class Boot(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        subprocess.run([os.path.join(ROOT, 'tools', 'cmt', 'build-n8usbrom.sh')], check=True, capture_output=True)
        cls.dir = tempfile.mkdtemp(prefix='n8usb-')
        sock, cls.out = os.path.join(cls.dir, 'usb.sock'), os.path.join(cls.dir, 'probe')
        cls.p = subprocess.Popen([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--cpu', 'arm1176',
                                  '--boot', 'map', '--map', os.path.join(ROOT, 'tools', 'cmt', 'n8-usbboot.map'),
                                  '--usb', sock, '--rkh', RKH.hex(), '--secs', '0', '--out', cls.out],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT, cwd=ROOT)
        for _ in range(100):
            if os.path.exists(sock):
                break
            time.sleep(0.1)
        cls.dev = n8usb.Dev(sock)
        cls.res = n8usb.boot(cls.dev, n8usb.FG_DIR, log=lambda *_: None)
        st, b = None, b''
        for _ in range(20):                             # the algorithm's ALIVE
            st, b = cls.dev.inp(0x61, 0x1000, timeout=3)
            if b:
                break
        cls.alg_alive = b[:4] == n8usb.ALIVE
        cls.dev.out(0x60, n8usb.frame(0x59, [(0x3e, b'')]))
        cls.y = cls.dev.inp(0x61, 0x1000, timeout=5)[1]
        with open(os.path.join(cls.out, 'access.log'), errors='replace') as f:
            cls.log = f.read()

    @classmethod
    def tearDownClass(cls):
        cls.p.terminate()
        cls.p.wait(10)
        import shutil
        shutil.rmtree(cls.dir, True)

    def test_rom_checks_and_starts_the_second_boot(self):
        self.assertTrue(self.res['asic_listed'])
        self.assertEqual(self.res['config'][0x14], RKH)
        self.assertTrue(self.res['config'][0x01].endswith(bytes.fromhex('600c192102031104')))   # a real N8's form
        self.assertIn('secondary boot, 15168 bytes: started, KEYS and SILO verify', self.log)

    def test_second_boot_answers(self):
        self.assertTrue(self.res.get('alive'))          # BootMediaX
        self.assertEqual(self.res['Y'], bytes.fromhex('c300ff'))
        self.assertEqual(self.res['f'][0], 0xc1)

    def test_algorithm_verified_started_and_on_usb(self):
        self.assertIn('security function 6 (verify and start the image at 1000d000): verified, started', self.log)
        # MMU off, r0-r3, INT, VBAR, SMC; the callback's address is per build (nokia_tool 10013f91, Phoenix 10013f59)
        self.assertRegex(self.log, r'usb_init callback 1001[0-9a-f]{4} \(the algorithm\)')
        self.assertTrue(self.alg_alive)

    def test_algorithm_answers_y(self):
        self.assertEqual(self.y[:4], bytes.fromhex('c3014209'))

    def test_pa_swd_called_through_smc(self):
        self.assertIn('PA image 100089e0 command 0x0b', self.log)



CAPTURE = os.path.join(ROOT, 'build', 'evidence', 'n8-phoenix', 'n8_reborn_flash_usb1.pcapng')
TEMPLATES = os.path.expanduser('~/Documents/nokia_tool/Flash')


@unittest.skipUnless(os.path.exists(CAPTURE) and os.path.exists(os.path.join(TEMPLATES, n8usb.ALG)),
                     "needs the owner's Phoenix capture (build/evidence/n8-phoenix) and template .fg files")
class FgFromCapture(unittest.TestCase):
    """Phoenix's .fg files rebuilt from its USB capture of a real N8 (2026-11-26: nokia_tool's 2012 algorithm never
    answered on that phone; Phoenix's newer build answered 1 s after 'S')."""

    @classmethod
    def setUpClass(cls):
        import fg_from_capture as fc
        cls.fc = fc
        cls.xs = fc.control_transfers(CAPTURE)
        cls.img, cls.alg, cls.start, cls.f = fc.phoenix_session(cls.xs)
        cls.dir = tempfile.mkdtemp(prefix='fgcap-')
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'fg_from_capture.py'), CAPTURE, TEMPLATES,
                        cls.dir], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        __import__('shutil').rmtree(cls.dir, True)

    def test_second_boot_gives_the_captured_image_back(self):
        d = open(os.path.join(self.dir, n8usb.SECOND), 'rb').read()
        self.assertEqual(n8usb.second_image(d, RKH), self.img)
        self.assertEqual(len(self.img), 15168)

    def test_algorithm_gives_the_captured_stream_back(self):
        d = open(os.path.join(self.dir, n8usb.ALG), 'rb').read()
        fr = n8usb.alg_frames(d, RKH)
        self.assertEqual(len(fr), 17)
        self.assertEqual(b''.join(f[5] + (f[4][1] if f[4] else b'') for f in fr), self.alg)

    def test_phoenix_f_and_s_are_what_n8usb_sends(self):
        """'f' {31: 00 01 00} and 'S' {3A: FB padded to 18}: what Phoenix sent the real N8"""
        self.assertEqual(self.f, n8usb.frame(0x66, [(0x31, b'\x00\x01\x00')]))
        fb = [v for i, v in n8usb.fg_tlvs(open(os.path.join(self.dir, n8usb.ALG), 'rb').read()) if i == 0xfb][0]
        ours = n8usb.frame(0x53, [(0x3a, fb[:18].ljust(18, b'\0'))])
        # all but the 18th data byte: Phoenix's is d0 (past the file's 17-byte FB record: whatever followed it in
        # memory [I]); the 2nd reads only the address and the name [V: notes-phone 3]
        self.assertEqual(self.start[:4 + 17], ours[:4 + 17])
        self.assertEqual(len(self.start), len(ours))

    def test_media_bytes_undone_in_the_file(self):
        d = open(os.path.join(self.dir, n8usb.SECOND), 'rb').read()
        body = d[n8usb.fg_body(d):]
        self.assertIn(b'BOOT_MEDIAX', body)
        n8usb.toc(body, 'SILO')


NOKIA_FLASH = os.path.expanduser('~/work/nokia_flash/zig-out/bin/nokia_flash')
FW011 = os.path.join(ROOT, 'roms', 'RM-596', '011.012')
CORE011 = os.path.join(FW011, 'RM-596_011.012_79.92_prd.core.fpsx')


@unittest.skipUnless(HAVE_FG and os.path.exists(CORE011) and os.path.exists(NOKIA_FLASH) and os.environ.get('N8USB_FLASH')
                     and os.path.exists(os.path.join(ROOT, 'build', 'n8-cmt', 'onenand.img')),
                     'set N8USB_FLASH=1 (the owner\'s nokia_flash build, RM-596 011.012 files; several minutes)')
class OwnersFlasherN8(unittest.TestCase):
    """The owner's nokia_flash `n8` route (2026-11-26) on the emulated N8: --boot-only leaves the OneNAND untouched;
    a whole 011.012 flash lands byte-exact and the phone then boots its loader chain to "Start SOS" (the power-cycle
    judge). 011.012 because the probe's loader chain runs that firmware (111.040's NLoader stops after "Enable MMU" on
    the probe: an emulation gap, not a flash one)."""

    def run_flasher(self, args, phone):
        d = tempfile.mkdtemp(prefix='n8nf-')
        self.addCleanup(__import__('shutil').rmtree, d, True)
        sock, after = os.path.join(d, 'usb.sock'), os.path.join(d, 'after.img')
        p = subprocess.Popen([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--cpu', 'arm1176',
                              '--boot', 'map', '--map', os.path.join(ROOT, 'tools', 'cmt', 'n8-usbboot.map'),
                              '--usb', sock, '--rkh', RKH.hex(), '--secs', '0', '--onenand-image', phone,
                              '--onenand-save', after, '--out', os.path.join(d, 'probe')],
                             stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT, cwd=ROOT)
        try:
            r = subprocess.run([NOKIA_FLASH, 'n8', '--fg-dir', n8usb.FG_DIR] + args, capture_output=True, text=True,
                               timeout=1500, env=dict(os.environ, NOKIA_FLASH_QEMU_USB=sock))
        finally:
            p.terminate()
            p.wait(60)
        for _ in range(90):
            if os.path.exists(after + '.spare'):
                break
            time.sleep(1)
        time.sleep(2)
        return r, after

    @classmethod
    def setUpClass(cls):
        subprocess.run([os.path.join(ROOT, 'tools', 'cmt', 'build-n8usbrom.sh')], check=True, capture_output=True)
        cls.dir = tempfile.mkdtemp(prefix='n8phone-')
        cls.phone = os.path.join(cls.dir, 'phone.img')
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'n8usb.py'),
                        os.path.join(ROOT, 'build', 'n8-cmt', 'onenand.img'), 'image', CORE011, cls.phone],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        __import__('shutil').rmtree(cls.dir, True)

    def test_boot_only_touches_nothing(self):
        r, after = self.run_flasher(['--boot-only'], self.phone)
        self.assertIn('secondary boot ALIVE', r.stdout, r.stdout + r.stderr)
        self.assertIn('nothing on the phone\'s flash was touched', r.stdout)
        with open(after, 'rb') as a, open(self.phone, 'rb') as b:
            self.assertTrue(a.read() == b.read(), 'the OneNAND changed')

    def test_whole_flash_lands_and_boots(self):
        files = [CORE011, os.path.join(FW011, 'RM-596_011.012_01.01_Euro_1_79.92_prd.rofs2.fpsx'),
                 os.path.join(FW011, 'RM-596_011.012_00.01_79.92_prd.rofs3.fpsx')]
        r, after = self.run_flasher(['--model', 'RM-596'] + files, self.phone)
        self.assertIn('Flash complete', r.stdout, r.stdout[-2000:] + r.stderr[-2000:])
        same, differ = n8usb.check(after, files, RKH)
        self.assertEqual(differ, [])
        v, tail = n8usb.judge(after)
        self.assertTrue(v.startswith('starts'), (v, tail))

    def test_refuses_without_or_with_a_wrong_model(self):
        env = dict(os.environ, NOKIA_FLASH_QEMU_USB='/nonexistent.sock')
        for args, msg in (([CORE011], 'Give the phone\'s model'), (['--model', 'RM-320', CORE011], 'does not carry RM-320')):
            r = subprocess.run([NOKIA_FLASH, 'n8', '--fg-dir', n8usb.FG_DIR] + args, capture_output=True, text=True,
                               timeout=60, env=env)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn(msg, r.stdout)
            self.assertNotIn('Waiting for the boot ROM', r.stdout)        # refused before any USB

    def test_a_file_without_an_erase_record_is_refused(self):
        """the bulk route erases what each file's 0xC8 record names (Phoenix's 'P'); a file without one is refused
        before USB (2026-11-26: UDA is now flashed as Phoenix does it, by its 0xC8 range and 'T' frames)"""
        d = tempfile.mkdtemp(prefix='n8noerase-')
        self.addCleanup(__import__('shutil').rmtree, d, True)
        bad = os.path.join(d, 'RM-596_x.rofs3.fpsx')
        src = open(os.path.join(FW011, 'RM-596_011.012_00.01_79.92_prd.rofs3.fpsx'), 'rb').read()
        o = src.find(b'\xc8', 9)
        while o > 0 and not (src[o + 2:o + 4] == b'\x01\x12'):
            o = src.find(b'\xc8', o + 1)
        self.assertGreater(o, 0)
        open(bad, 'wb').write(src[:o] + b'\xc9' + src[o + 1:])                  # the record's tag changed
        env = dict(os.environ, NOKIA_FLASH_QEMU_USB='/nonexistent.sock')
        r = subprocess.run([NOKIA_FLASH, 'n8', '--fg-dir', n8usb.FG_DIR, '--model', 'RM-596', CORE011, bad],
                           capture_output=True, text=True, timeout=60, env=env)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('no erase record', r.stdout)
        self.assertNotIn('Waiting for the boot ROM', r.stdout)

@unittest.skipUnless(os.environ.get('N8USB_FLASH') and os.path.exists(os.path.join(ROOT, 'build', 'n8-cmt', 'onenand.img')),
                     'set N8USB_FLASH=1')
class Judge(unittest.TestCase):
    def test_a_missing_loader_toc_does_not_boot(self):
        d = tempfile.mkdtemp(prefix='n8judge-')
        self.addCleanup(__import__('shutil').rmtree, d, True)
        img = os.path.join(d, 'broken.img')
        src = os.path.join(ROOT, 'build', 'n8-cmt', 'onenand.img')
        __import__('shutil').copyfile(src, img)
        __import__('shutil').copyfile(src + '.spare', img + '.spare')
        with open(img, 'r+b') as f:
            f.seek(10 * 0x20000)
            f.write(b'\xff' * 0x20000)                 # the SWBL TOC block
        v, tail = n8usb.judge(img)
        self.assertFalse(v.startswith('starts'))
        self.assertTrue(any('NLoader image not found' in l for l in tail), tail)

if __name__ == '__main__':
    unittest.main()

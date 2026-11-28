#!/usr/bin/env python3
"""The flasher test bench, both processors (docs/research/n95-cmt-pc-port.md "Step 6", 2026-11-26).

Regions (always run, needs the nokia_flash captures): tools/cmt/flashbench.py's reading of a capture's application-side
regions. WholeFlash (CMT_IDLE_BOOT-style opt-in: FLASHBENCH_BOOT=1, boots a linked phone from the RM-320 seed in its
own session): the RM-320 capture's whole flash against the phone + its real modem firmware; every answer as the
real phone's, the application flash model holds every region, both signature chains verify, both sides restart.

Bugs these cover:
- ApeFlashModeUnanswered: after REBOOT 21/04 00 the application side's 0x21 frames (2454 DATA blocks) were not
  answered at all (the phone side was only paused).
- SosUserAtAbsoluteZero: SOS-USER regions (addresses from 0) were written at absolute 0, over the low area: they are
  relative to the first FAT partition of the PC's partition table (0x21/10).
- EraseSubBlockBoundsOffByOne: the 0x21/42 erase sub-block (12 bytes) was required to be 14 bytes, so the capture's
  erases were ignored.
"""
import os, re, subprocess, sys, time, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
import flashbench  # noqa: E402
import probe  # noqa: E402

CAP1 = os.path.join(flashbench.CAPTURES, 'capture_packets.jsonl')
CAP2 = os.path.join(flashbench.CAPTURES, 'capture_phase2.jsonl')
DEVICE = 'nokia-n95-8gb-rm320'
SEED = os.path.join(ROOT, 'build', 'seeds', DEVICE)
SESSION = os.path.join(ROOT, 'build', 'sydb-flashbench-test')


@unittest.skipUnless(os.path.exists(CAP2), 'needs the nokia_flash captures')
class Regions(unittest.TestCase):
    def test_application_side_regions(self):
        r = flashbench.regions(CAP2, 0x21)
        self.assertEqual(len(r), 632)
        self.assertEqual(sum(len(x[3]) for x in r), 0x4adca00 + 0x274c200)
        users = [x for x in r if x[2] == 'SOS-USER']
        self.assertEqual(len(users), 210)
        self.assertGreaterEqual(min(x[1] for x in users), 0x6f40000)     # partition 8, not absolute 0

    def test_modem_regions(self):
        r = flashbench.regions(CAP2, 0x6f)
        self.assertEqual(len(r), 44)


@unittest.skipUnless(os.environ.get('FLASHBENCH_BOOT') and os.path.isdir(SEED) and os.path.exists(probe.QEMU)
                     and os.path.exists(CAP1) and os.path.exists(CAP2),
                     'set FLASHBENCH_BOOT=1 (needs the RM-320 seed, build/qemu-modern and the captures)')
class WholeFlash(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.sydb = [sys.executable, os.path.join(ROOT, 'tools', 'sydb', 'sydb.py'), '--session', SESSION]
        cls.env = dict(os.environ, SYBORG_DEVICE=DEVICE)
        subprocess.run(cls.sydb + ['stop'], capture_output=True, cwd=ROOT)
        for f in ('ape-flash.img', 'ape-flash.img.log'):
            if os.path.exists(os.path.join(SESSION, f)):
                os.unlink(os.path.join(SESSION, f))
        r = subprocess.run(cls.sydb + ['start', '--modem', 'real', '--seed', SEED], capture_output=True, text=True,
                           cwd=ROOT, env=cls.env, timeout=180)
        cls.started = 'phone idle' in r.stdout
        cls.r1, cls.r2 = flashbench.run(SESSION, CAP1, CAP2, log=lambda *_: None) if cls.started else ([], [])
        time.sleep(20)                                  # both sides restart

    @classmethod
    def tearDownClass(cls):
        subprocess.run(cls.sydb + ['stop'], capture_output=True, cwd=ROOT)

    def verdicts(self, res):
        out = {}
        for r in res:
            out.setdefault(r['verdict'], []).append(r['frame'])
        return out

    def test_phase2_answers_as_the_phone(self):
        self.assertTrue(self.started)
        v = self.verdicts(self.r2)
        self.assertEqual(set(v), {'same', 'ok-quiet'}, {k: x[:5] for k, x in v.items() if k != 'same'})
        self.assertEqual(v['ok-quiet'], [8999, 9000])                 # the two REBOOTs: no answer
        self.assertEqual(len(v['same']), 3322)

    def test_application_flash_holds_every_region(self):
        res = flashbench.check_ape(os.path.join(SESSION, 'ape-flash.img'), CAP2)
        self.assertEqual((res['same'], res['differ']), (632, []))

    def test_journal_order(self):
        with open(os.path.join(SESSION, 'ape-flash.img.log')) as f:
            notes = [ln[2:].strip() for ln in f if ln.startswith('N ')]
        self.assertEqual(notes[0], 'REBOOT 00: flash mode')
        self.assertEqual(notes[-2:], ['FLASH_END (632 regions, 2454 data blocks, 0 refused)', 'REBOOT 02'])

    def test_both_chains_verify(self):
        r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'bb5sign.py'), 'verify-ape',
                            os.path.join(SESSION, 'ape-flash.img'), '--device', DEVICE, '--extra', '0x5140000'],
                           capture_output=True, text=True, cwd=ROOT)
        self.assertEqual(r.returncode, 0, r.stdout)
        with open(os.path.join(SESSION, 'modem', 'access.log'), errors='replace') as f:
            log = f.read()
        after = log.split('the modem asks for its own reset')[-1]
        self.assertIn('BOOT sub-TOC 2: NOLO at 0x140400', after)         # the new bank, signatures checked
        self.assertIn('r2=003e0000 r3=00000000 -> 1 (authenticate image: OK)', after)

    def test_phone_restarted(self):
        r = subprocess.run(self.sydb + ['log', '--grep', 'BOOTHOOK: agent'], capture_output=True, text=True,
                           cwd=ROOT, env=self.env, timeout=60)
        self.assertGreaterEqual(len(re.findall('BOOTHOOK: agent', r.stdout)), 2, r.stdout)



@unittest.skipUnless(os.environ.get('FLASHBENCH_BOOT') and os.path.isdir(SEED) and os.path.exists(probe.QEMU)
                     and os.path.exists(CAP1) and os.path.exists(CAP2),
                     'set FLASHBENCH_BOOT=1 (needs the RM-320 seed, build/qemu-modern and the captures)')
class InterruptedFlash(unittest.TestCase):
    """Step 7 (owner's request: the RM-320 was bricked by an unfinished flash): a cut after these frames, then power.
    The modem side always comes back (update agent or the new bank); the application side has no loader only while
    Phoenix has erased both loader copies and not yet rewritten the first (frames ~2805-2848)."""

    @classmethod
    def setUpClass(cls):
        import tempfile
        cls.out = tempfile.mkdtemp(prefix='cuts-', dir=os.path.join(ROOT, 'build'))
        cls.res = {r['frame']: r for r in flashbench.interrupt(SESSION + '-cuts', cls.out, (2216, 2822, 2849, 8990, 9000),
                                                                 log=lambda *_: None)}

    @classmethod
    def tearDownClass(cls):
        import shutil
        shutil.rmtree(cls.out, True)

    def test_after_ready_the_modem_starts_its_agent(self):
        self.assertEqual(self.res[2216]['modem'], 'bank 1: update agent (USB reflash possible)')
        self.assertEqual(self.res[2216]['ape']['verdict'], 'boots')

    def test_both_loaders_erased_is_the_brick_window(self):
        a = self.res[2822]['ape']
        self.assertEqual((a['primary'], a['spare']), ('erased', 'erased'))
        self.assertTrue(a['verdict'].startswith('no loader'))
        self.assertEqual(self.res[2822]['modem'], 'bank 1: update agent (USB reflash possible)')

    def test_first_loader_rewritten_usb_reachable_again(self):
        a = self.res[2849]['ape']
        self.assertEqual(a['primary'], 'intact')
        self.assertTrue(a['verdict'].startswith('loader only'))

    def test_all_data_but_no_flash_end(self):
        # the owner's case: everything written, no FLASH_END + REBOOT: the modem keeps its old bank (update agent),
        # the application side has every image
        self.assertEqual(self.res[8990]['modem'], 'bank 1: update agent (USB reflash possible)')
        self.assertEqual(self.res[8990]['ape']['verdict'], 'boots')

    def test_complete_flash_boots_the_new_bank(self):
        self.assertEqual(self.res[9000]['modem'], 'bank 2: normal (MCUSW runs)')


FLASHER = os.path.expanduser('~/work/nokia_flash/zig-out/bin/nokia_flash')
UPS = os.path.expanduser('~/work/symbian-clang/n958gb-flash/RM-320')
FW = os.path.join(ROOT, 'roms', 'RM-320', '35.0.001')


@unittest.skipUnless(os.environ.get('FLASHBENCH_BOOT') and os.path.exists(FLASHER) and os.path.isdir(UPS)
                     and os.path.isdir(FW) and os.path.isdir(SEED),
                     'set FLASHBENCH_BOOT=1 (needs the owner\'s nokia_flash build, the RM-320 update servers and files)')
class OwnersFlasher(unittest.TestCase):
    """The owner's flasher (~/work/nokia_flash) flashes the emulated phone end to end over its qemu
    transport: phases 1-3 (2026-11-26). Bug it found: PostFlashQueryDroppedAtReset (pcport_test)."""

    def test_flash_complete(self):
        sydb = [sys.executable, os.path.join(ROOT, 'tools', 'sydb', 'sydb.py'), '--session', SESSION + '-flasher']
        env = dict(os.environ, SYBORG_DEVICE=DEVICE)
        subprocess.run(sydb + ['stop'], capture_output=True, cwd=ROOT, env=env)
        img = os.path.join(SESSION + '-flasher', 'ape-flash.img')
        for f in (img, img + '.log'):
            if os.path.exists(f):
                os.unlink(f)
        try:
            r = subprocess.run(sydb + ['start', '--modem', 'real', '--seed', SEED], capture_output=True, text=True,
                               cwd=ROOT, env=env, timeout=180)
            self.assertIn('phone idle', r.stdout)
            r = subprocess.run([FLASHER, 'flash', os.path.join(UPS, 'ups_cmt.bin'), os.path.join(UPS, 'ups_ape.bin'),
                                '--c0r', os.path.join(FW, 'RM-320_35.0.001_PR.C0R'),
                                '--v13', os.path.join(FW, 'RM-320_35.0.001_PR.v13'),
                                '--fpsx', os.path.join(FW, 'RM320_31.0.002_025_xxx_U01_uda.fpsx')],
                               capture_output=True, text=True, timeout=900,
                               env=dict(env, NOKIA_FLASH_QEMU=os.path.join(SESSION + '-flasher', 'pc.sock')))
            self.assertIn('Flash complete!', r.stdout, r.stdout[-2000:])
            self.assertIn('Factory set done', r.stdout)
            self.assertEqual(flashbench.check_ape(img, CAP2)['differ'], [])
        finally:
            subprocess.run(sydb + ['stop'], capture_output=True, cwd=ROOT, env=env)


@unittest.skipUnless(os.environ.get('FLASHBENCH_BOOT') and os.path.exists(FLASHER) and os.path.isdir(UPS)
                     and os.path.isdir(SEED),
                     'set FLASHBENCH_BOOT=1 (needs the owner\'s nokia_flash build and the RM-320 update servers)')
class TryCommands(unittest.TestCase):
    """flashbench.py try: a flasher command on a fresh emulated phone, then judged after a power cycle (2026-11-26,
    the owner's question whether nand-read bricked an N95). Bug it found: NandReadPrepareLeavesUpdateMode: nand-read
    sent prepare-for-flashing before NAND_DUMP; the update agent then clears bits of its SUSD boot flag and the phone
    boots the update agent after every power cycle (flash mode, looks bricked). nand-read now sends it only with
    --prepare (nokia_flash)."""

    def try_(self, name, extra):
        import tempfile, shutil
        out = tempfile.mkdtemp(prefix='try-', dir=os.path.join(ROOT, 'build'))
        self.addCleanup(shutil.rmtree, out, True)
        return flashbench.try_commands(SESSION + '-try', out, [
            ['flash', os.path.join(UPS, 'ups_cmt.bin'), os.path.join(UPS, 'ups_ape.bin'), '--noflash'],
            ['PID=0x0105', 'nand-read', os.path.join(out, 'dump.bin'), '--block-count', '1'] + extra], log=lambda *_: None)

    def test_nand_read_leaves_the_phone_bootable(self):
        r = self.try_('plain', [])
        self.assertEqual(r['modem'], 'bank 1: normal (MCUSW runs)')
        self.assertEqual(r['ape']['verdict'], 'boots')
        self.assertEqual({o: y for o, x, y in r['nor_changed']}.get(0x11fc08), 0xf0)     # SUSD boot flag as --noflash

    def test_prepare_leaves_the_update_agent_after_a_power_cycle(self):
        r = self.try_('prepare', ['--prepare'])
        self.assertEqual(r['modem'], 'bank 1: update agent (USB reflash possible)')
        self.assertEqual({o: y for o, x, y in r['nor_changed']}.get(0x11fc08), 0xc0)     # SUSD boot flag bits cleared

if __name__ == '__main__':
    unittest.main()

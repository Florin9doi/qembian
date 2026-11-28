#!/usr/bin/env python3
"""The linked N95 modem (n95-cmt, sydb --modem real) idles like the real one: docs/research/n95-cmt-emulation.md
"Host CPU: the modem never idles".

Bugs these cover:
- ModemNeverIdled_AvPlugReadAsInserted: GenIO pin 23 (the AV connector's plug detect, 0x20031d48 bit 23) read 0 =
  "plug inserted"; every boot ran AV detection with nothing to find, it ended in ACI identification holding a
  modem sleep veto forever, MCUSW's idle loop never reached its wait-for-interrupt: 100% of a host core.
- OneshotReloadKeptExpiry: the hal_timer.c microsecond timer's expiry stayed raised after a +0x48 reload, so
  the next chained software timer (aci_lib.c's 200 ms ACI timeout) fired at once.
- the default -icount for a linked modem is sleep=on (real-time pacing while it sleeps); stand-alone runs keep
  the deterministic sleep=off.

Unit tests need nothing. The boot test (LinkedIdle) starts its own sydb session with the real modem and takes
about 90 s: it runs only with CMT_IDLE_BOOT=1 and needs the RM-320 build, its seed and the modern QEMU.
"""
import os, re, subprocess, sys, time, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
import probe  # noqa: E402

MAP = os.path.join(ROOT, 'tools', 'cmt', 'n95-cmt.map')
DEVICE = 'nokia-n95-8gb-rm320'
SEED = os.path.join(ROOT, 'build', 'seeds', DEVICE)
SESSION = os.path.join(ROOT, 'build', 'sydb-cmtidle-test')


def map_lines(word):
    return [l.split() for l in open(MAP) if l.split()[:1] == [word]]


class DefaultIcount(unittest.TestCase):
    def test_linked_modem_sleeps_in_real_time(self):
        self.assertEqual(probe.default_icount('/tmp/x/cmt.sock'), 'shift=2,sleep=on')

    def test_standalone_probe_stays_deterministic(self):
        self.assertEqual(probe.default_icount(None), 'shift=2,sleep=off')


class AvPlugDetect(unittest.TestCase):
    def test_modem_never_idled_av_plug_read_as_inserted(self):
        # GenIO bank 0 level register: pin 23 must read high (nothing plugged in)
        bits = 0
        for w in map_lines('orbits'):
            if int(w[1], 0) == 0x20031d48:
                bits |= int(w[2], 0)
        self.assertTrue(bits & (1 << 23), 'n95-cmt.map: GenIO pin 23 (AV plug detect) must read high')

    def test_power_key_and_av_plug_bits_not_lost(self):
        # Retu 0x16 stays as it was: bit 6 = 1 made the modem report an accessory ("Select enhancement:")
        v = [int(w[3], 0) for w in map_lines('cbusreg') if int(w[1], 0) == 1 and int(w[2], 0) == 0x16]
        self.assertEqual(v, [0x2520])


class OneshotReload(unittest.TestCase):
    def test_oneshot_reload_kept_expiry(self):
        # the model: a +0x48 write lowers the line before re-arming (raised again only when already due)
        src = open(os.path.join(ROOT, 'src', 'qemu-syborg', 'hw', 'arm', 'syborg_cmtprobe.c')).read()
        m = re.search(r'else if \(addr == 0x48 && t->running\) \{(.*?)\n    \}', src, re.S)
        self.assertIsNotNone(m)
        body = m.group(1)
        self.assertIn('intc_lower(t->irq);', body)
        self.assertLess(body.index('intc_lower(t->irq);'), body.index('oneshot_arm(t);'))


def cpu_ticks(pid):
    f = open('/proc/%d/stat' % pid).read().rsplit(')', 1)[1].split()
    return int(f[11]) + int(f[12])          # utime + stime


@unittest.skipUnless(os.environ.get('CMT_IDLE_BOOT') and os.path.isdir(SEED) and os.path.exists(probe.QEMU),
                     'set CMT_IDLE_BOOT=1 (needs the RM-320 seed and build/qemu-modern)')
class LinkedIdle(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.sydb = [sys.executable, os.path.join(ROOT, 'tools', 'sydb', 'sydb.py'), '--session', SESSION]
        env = dict(os.environ, SYBORG_DEVICE=DEVICE)
        env.pop('SYBORG_CMT_ICOUNT', None)              # the default under test
        subprocess.run(cls.sydb + ['stop'], capture_output=True, cwd=ROOT)
        r = subprocess.run(cls.sydb + ['start', '--modem', 'real', '--seed', SEED], capture_output=True, text=True,
                           cwd=ROOT, env=env, timeout=180)
        cls.started = 'phone idle' in r.stdout
        cls.env = env

    @classmethod
    def tearDownClass(cls):
        subprocess.run(cls.sydb + ['stop'], capture_output=True, cwd=ROOT)

    def run_sydb(self, *args):
        return subprocess.run(self.sydb + list(args), capture_output=True, text=True, cwd=ROOT, env=self.env,
                              timeout=60).stdout

    def test_modem_idles_and_still_answers(self):
        self.assertTrue(self.started, 'the linked phone did not reach idle')
        out = subprocess.run(['pgrep', '-f', 'qemu.*%s/modem/qmp.sock' % SESSION], capture_output=True,
                             text=True).stdout.split()
        self.assertTrue(out, 'no modem QEMU')
        pid = int(out[0])
        time.sleep(5)
        t0, w0 = cpu_ticks(pid), time.time()
        time.sleep(20)
        share = (cpu_ticks(pid) - t0) / os.sysconf('SC_CLK_TCK') / (time.time() - w0)
        self.assertLess(share, 0.2, 'modem QEMU uses %.0f%% of a core at idle' % (share * 100))
        # the phone's accessory request still gets "no accessory" (u32 BE = 1 at [12..15])
        log = open(os.path.join(SESSION, 'modem', 'access.log'), errors='replace').read()
        acc = re.findall(r'ISI CMT->APE res=1c \S+ id=39 .*?: ((?:[0-9a-f]{2} ?)+)', log)
        self.assertTrue(acc, 'no 1C 39 accessory answer')
        b = bytes.fromhex(acc[-1].replace(' ', ''))
        self.assertEqual(b[12:16], b'\x00\x00\x00\x01')
        # Menu opens, no "Select enhancement:" popup; ISI still both ways
        self.run_sydb('unlock')
        n_ape = log.count('ISI APE->CMT res')
        self.run_sydb('key', 'menu')
        time.sleep(3)
        ui = self.run_sydb('ui')
        self.assertNotIn('Select enhancement', ui)
        self.assertIn('title: Menu', ui)
        log2 = open(os.path.join(SESSION, 'modem', 'access.log'), errors='replace').read()
        self.assertIn('ISI CMT->APE', log2)
        self.assertGreaterEqual(log2.count('ISI APE->CMT res'), n_ape)


if __name__ == '__main__':
    unittest.main()

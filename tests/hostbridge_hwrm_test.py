#!/usr/bin/env python3
"""Tests of the HWRM light/vibra/haptics replacement (task pixel-lights-vibra-hostbridge):
- the host-bridge services light.py / haptics.py (fake mode records; real mode on a fake sysfs backlight dir, a fake
  GL channel file and a fake evdev path with an injected ioctl);
- tools/rofs.py add_files (the ROFS directory rewrite that puts our plug-ins into the 808's ROFS3);
- the profile: the plug-ins are added unless the variant hwrm-isi omits them;
- the daemon as a process: open `light` / `haptics` and get the answers the plug-ins rely on.
"""
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'hostbridge'))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'hostbridge', 'services'))
import rofs  # noqa: E402
import hbproto as hb  # noqa: E402
import _hostdev as hd  # noqa: E402
import light  # noqa: E402
import haptics  # noqa: E402


class Ctx:
    def __init__(self, mode='fake', env=None, ioctl=None):
        self.mode, self.env, self.lines = mode, env or {}, []
        if ioctl:
            self.ioctl = ioctl

    def log(self, t):
        self.lines.append(t)


def p(*v):
    return struct.pack('<%di' % len(v), *v)


class LightFake(unittest.TestCase):
    def setUp(self):
        self.c = Ctx()
        self.h = light.create(self.c, None)

    def test_on_off_intensity_recorded(self):
        self.assertEqual(self.h.request(1, 1005, p(1, 40)), (0, b''))
        self.assertEqual(self.h.request(2, 1004, p(1, 0)), (0, b''))
        self.assertEqual(self.h.request(3, 1001, p(1, 0, 0)), (0, b''))
        ops = [(r['op'], r.get('level'), r.get('panel')) for r in self.c.records]
        self.assertEqual(ops, [('intensity', 40, None), ('off', 0, 'off'), ('on', 40, 'on')])

    def test_on_with_intensity_sets_it(self):
        self.h.request(1, 1001, p(1, 70, 1))
        self.h.request(2, 1004, p(1, 0))
        self.h.request(3, 1001, p(1, 0, 0))
        self.assertEqual(self.c.records[-1]['level'], 70)

    def test_intensity_while_off_is_kept_not_lit(self):
        self.h.request(1, 1004, p(1, 0))
        self.h.request(2, 1005, p(1, 20))
        self.assertEqual(self.c.records[-1].get('lit'), 0)
        self.h.request(3, 1001, p(1, 0, 0))
        self.assertEqual(self.c.records[-1]['level'], 20)

    def test_keyboard_target_ignored_ok(self):
        self.assertEqual(self.h.request(1, 1001, p(2, 50, 0)), (0, b''))
        self.assertEqual(self.c.records[-1].get('ignored'), 1)

    def test_errors(self):
        self.assertEqual(self.h.request(1, 1001, p(1, 50))[0], -6)          # short
        self.assertEqual(self.h.request(1, 1001, p(1, 101, 0))[0], -6)      # intensity out of range
        self.assertEqual(self.h.request(1, 1007, p(1, 0, 0))[0], -5)        # colour
        self.assertEqual(self.h.request(1, 999, b'')[0], -5)

    def test_brightness_slider_is_sensor_sensitivity(self):
        # regression (QEMU session 2026-11-29): the 808's Settings > Display > Brightness slider sends only
        # SetSensorSensitivity (1..100) + LightsOnSensor; taking the intensity left the backlight at 50 whatever
        # the slider said
        self.h.request(1, 1002, p(7, 50, 0))
        self.h.request(2, 1006, p(100))
        self.assertEqual(self.c.records[-1]['level'], 100)
        self.h.request(3, 1006, p(1))
        self.assertEqual(self.c.records[-1]['level'], 1)
        self.h.request(4, 1004, p(1, 0))
        self.h.request(5, 1002, p(1, 25, 0))
        self.assertEqual((self.c.records[-1]['level'], self.c.records[-1]['panel']), (1, 'on'))
        self.assertEqual(self.h.request(6, 1006, p(101))[0], -6)

    def test_blink_lit_and_sensor(self):
        self.assertEqual(self.h.request(1, 1003, p(1, 30, 100, 100)), (0, b''))
        self.assertEqual(self.c.records[-1]['level'], 30)
        self.assertEqual(self.h.request(1, 1006, p(5)), (0, b''))
        self.assertEqual(self.h.request(1, 1002, p(1, 5, 0)), (0, b''))


class LightReal(unittest.TestCase):
    def test_sysfs_scaled_and_panel_word(self):
        with tempfile.TemporaryDirectory() as d:
            open(os.path.join(d, 'max_brightness'), 'w').write('1023\n')
            open(os.path.join(d, 'brightness'), 'w').write('0\n')
            chan = os.path.join(d, 'gl.chan')
            open(chan, 'wb').write(b'\0' * 4096)
            c = Ctx('real', {'HOST_BACKLIGHT': d, 'GLCHAN': chan})
            h = light.create(c, None)
            h.request(1, 1005, p(1, 50))
            self.assertEqual(open(os.path.join(d, 'brightness')).read(), '512\n')
            h.request(2, 1004, p(1, 0))
            self.assertEqual(open(os.path.join(d, 'brightness')).read(), '0\n')
            word = lambda w: struct.unpack_from('<I', open(chan, 'rb').read(), w * 4)[0]
            self.assertEqual(word(hd.W_PANEL), hd.PANEL_OFF)
            self.assertEqual(word(hd.W_SRV_BELL), 1)
            h.request(3, 1001, p(1, 1, 0))
            self.assertEqual(open(os.path.join(d, 'brightness')).read(), '10\n')
            self.assertEqual(word(hd.W_PANEL), hd.PANEL_ON)
            h.close()

    def test_low_percent_never_rounds_to_off(self):
        with tempfile.TemporaryDirectory() as d:
            open(os.path.join(d, 'max_brightness'), 'w').write('7\n')
            self.assertEqual(hd.Backlight(d).value(1), 1)
            self.assertEqual(hd.Backlight(d).value(0), 0)
            self.assertEqual(hd.Backlight(d).value(100), 7)

    def test_missing_backlight_only_logged(self):
        c = Ctx('real', {'HOST_BACKLIGHT': '/nonexistent/bl'})
        h = light.create(c, None)
        self.assertEqual(h.request(1, 1001, p(1, 50, 0)), (0, b''))
        self.assertTrue(any('unusable' in l for l in c.lines))


class LightIdleClock(unittest.TestCase):
    """The 808's big-clock screensaver (docs/research/808-idle-screen.md): partial band set (the board's GLCHAN_W_PARTIAL),
    then LightsOff. Bug 2026-12-01: the light service always wrote backlight 0 + panel off, the Pixel 3a went black."""
    def run_off(self, env_extra, partial):
        with tempfile.TemporaryDirectory() as d:
            open(os.path.join(d, 'max_brightness'), 'w').write('1023\n')
            open(os.path.join(d, 'brightness'), 'w').write('0\n')
            chan = os.path.join(d, 'gl.chan')
            b = bytearray(4096)
            struct.pack_into('<I', b, hd.W_PARTIAL * 4, partial)
            open(chan, 'wb').write(b)
            c = Ctx('real', dict({'HOST_BACKLIGHT': d, 'GLCHAN': chan}, **env_extra))
            h = light.create(c, None)
            h.request(1, 1001, p(1, 50, 0))
            h.request(2, 1004, p(1, 0))
            word = struct.unpack_from('<I', open(chan, 'rb').read(), hd.W_PANEL * 4)[0]
            level = open(os.path.join(d, 'brightness')).read()
            h.close()
            return level, word, c.lines[-1]

    def test_808_idle_clock_not_blanked_on_oled_host(self):
        level, word, line = self.run_off({'HOST_PANEL': 'oled'}, 7)
        self.assertEqual(level, '51\n')                 # 5 % of 1023 (default idle_brightness), not 0
        self.assertEqual(word, hd.PANEL_OFF)            # the light is off: the GL server picks idle (band only)
        self.assertIn('panel=idle', line)

    def test_oled_idle_brightness_from_profile(self):
        self.assertEqual(self.run_off({'HOST_PANEL': 'oled', 'HOST_IDLE_BRIGHTNESS': '10'}, 7)[0], '102\n')

    def test_lcd_host_still_blanks(self):
        level, word, line = self.run_off({'HOST_PANEL': 'lcd'}, 7)
        self.assertEqual((level, word), ('0\n', hd.PANEL_OFF))
        self.assertIn('panel=off', line)

    def test_oled_without_partial_blanks(self):
        self.assertEqual(self.run_off({'HOST_PANEL': 'oled'}, 0)[0], '0\n')

    def test_no_panel_key_is_lcd(self):
        self.assertEqual(self.run_off({}, 7)[0], '0\n')

    def test_profile_defaults_and_bad_values(self):
        self.assertEqual((hd.panel_kind({}), hd.idle_percent({})), ('lcd', 5))
        self.assertEqual(hd.panel_kind({'HOST_PANEL': 'OLED'}), 'oled')
        self.assertEqual(hd.panel_kind({'HOST_PANEL': 'plasma'}), 'lcd')
        for bad in ('0', '101', 'x'):
            self.assertEqual(hd.idle_percent({'HOST_IDLE_BRIGHTNESS': bad}), 5)


class FakeIoctl:
    def __init__(self):
        self.calls = []

    def __call__(self, fd, req, buf, mutate=True):
        self.calls.append((req, bytes(buf)))
        if req == hd.EVIOCSFF:
            eid = struct.unpack_from('=h', buf, 2)[0]
            if eid < 0:
                struct.pack_into('=h', buf, 2, 7)
        return 0


class HapticsReal(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dev = os.path.join(self.tmp.name, 'event3')
        open(self.dev, 'wb').close()
        self.io = FakeIoctl()
        self.c = Ctx('real', {'HOST_HAPTICS': self.dev}, self.io)
        self.h = haptics.create(self.c, None)

    def tearDown(self):
        self.h.close()
        self.tmp.cleanup()

    def events(self):
        n = struct.calcsize(hd.EVENT_FMT)
        b = open(self.dev, 'rb').read()
        return [struct.unpack_from(hd.EVENT_FMT, b, i)[2:] for i in range(0, len(b), n)]

    def test_start_stop_rumble(self):
        self.assertEqual(self.h.request(1, 2001, p(-50)), (0, b''))
        req, eff = self.io.calls[-1]
        self.assertEqual(req, hd.EVIOCSFF)
        self.assertEqual(struct.unpack_from('=H', eff, 0)[0], hd.FF_RUMBLE)
        self.assertEqual(struct.unpack_from('=H', eff, 10)[0], hd.UNTIL_STOP_MS)
        self.assertEqual(struct.unpack_from('=H', eff, hd.FF_UNION_OFF)[0], 0x8000)
        self.assertEqual(self.h.request(2, 2003, b''), (0, b''))
        self.assertEqual(self.events(), [(hd.EV_FF, 7, 1), (hd.EV_FF, 7, 0)])

    def test_effect_reuses_its_id(self):
        self.h.request(1, 2004, struct.pack('<Ib3x', 40, 100))
        self.h.request(2, 2004, struct.pack('<Ib3x', 40, 100))
        self.assertEqual(struct.unpack_from('=h', self.io.calls[-1][1], 2)[0], 7)

    def test_named_device_lookup(self):
        d = tempfile.mkdtemp(dir=self.tmp.name)
        for n in ('event0', 'event1'):
            open(os.path.join(d, n), 'wb').close()
        names = {}

        def io(fd, req, buf, mutate=True):
            if req == hd.EVIOCGNAME:
                path = os.readlink('/proc/self/fd/%d' % fd)
                nm = b'drv2624:haptics' if path.endswith('event1') else b'touch'
                buf[:len(nm)] = nm
                names[path] = nm
            return 0
        r = hd.Rumble('drv2624:haptics', d, io)
        self.assertTrue(r.path.endswith('event1'))
        r.close()

    def test_missing_device_only_logged(self):
        c = Ctx('real', {'HOST_HAPTICS': 'no-such-device', 'HOST_INPUT_DIR': self.tmp.name}, self.io)
        h = haptics.create(c, None)
        self.assertEqual(h.request(1, 2002, b''), (0, b''))
        self.assertTrue(any('only logged' in l for l in c.lines))


class HapticsPackets(unittest.TestCase):
    def setUp(self):
        self.c = Ctx()
        self.h = haptics.create(self.c, None)

    def decode(self, pkt):
        """what the packetizer's decoder accepts (docs/research/haptics-isi-808.md 3.2): opcode, status 0, values"""
        op, st = struct.unpack_from('<Hb', pkt)
        self.assertEqual(st, 0)
        if op in (0x04, 0x05, 0x17, 0x1C, 0x1D, 0x12):
            self.assertGreaterEqual(len(pkt), 7)
        if op in (0x09, 0x11):
            kind, n = pkt[7], pkt[8]
            self.assertEqual(len(pkt), 9 + n)
            return kind, pkt[9:]
        return op

    def test_open_handle(self):
        st, pkt = self.h.request(1, 3001, struct.pack('<HI', 0x12, 1))
        self.assertEqual((st, pkt), (0, bytes.fromhex('12000001000000')))

    def test_every_known_op_decodable(self):
        for op in (0x13, 0x07, 0x08, 0x10, 0x16, 0x18, 0x19, 0x1A, 0x20, 0x04, 0x05, 0x17, 0x1B):
            st, pkt = self.h.request(1, 3001, struct.pack('<H', op) + b'\0' * 12)
            self.assertEqual(st, 0, hex(op))
            self.assertEqual(struct.unpack_from('<H', pkt)[0], op)
            self.decode(pkt)

    def test_mag_sweep_plays_and_answers_handle(self):
        pkt = struct.pack('<HIiiB', 0x1C, 1, 250, 5000, 0) + b'\0' * 20
        st, rep = self.h.request(1, 3001, pkt)
        self.assertEqual(st, 0)
        self.assertEqual(len(rep), 7)
        self.assertEqual(self.c.records[-1], {'service': 'haptics', 'op': 'effect-1c', 'strength': 0.5, 'ms': 250})
        st, rep = self.h.request(1, 3001, struct.pack('<HIiiI', 0x1E, 1, 0x7fffffff, 10000, 100) + b'\0' * 21)
        self.assertEqual(rep, bytes.fromhex('1e0000'))
        self.assertEqual(self.c.records[-1]['ms'], 0)

    def test_queries_typed(self):
        for kind, want in ((1, struct.pack('<i', 1)), (2, b'\x01'), (3, b'')):
            st, rep = self.h.request(1, 3001, struct.pack('<HBII', 0x11, kind, 1, 5))
            self.assertEqual(st, 0)
            self.assertEqual(self.decode(rep), (kind, want))

    def test_unknown_opcode_is_an_error_not_an_empty_ok(self):
        # an OK without a decodable packet freezes the client (haptics-isi-808.md 3.3)
        self.assertEqual(self.h.request(1, 3001, struct.pack('<H', 0x55)), (-5, b''))
        self.assertEqual(self.h.request(1, 3001, b'\x12'), (-6, b''))

    def test_ivt_short_full_pulse(self):
        self.h.request(1, 3001, struct.pack('<HHIHB', 0x04, 3, 1, 0, 0) + b'abc')
        self.assertEqual(self.c.records[-1], {'service': 'haptics', 'op': 'ivt-04', 'strength': 1.0, 'ms': 30})

    def test_vibra_errors(self):
        self.assertEqual(self.h.request(1, 2001, p(101))[0], -6)
        self.assertEqual(self.h.request(1, 2001, b'')[0], -6)
        self.assertEqual(self.h.request(1, 2004, struct.pack('<Ib3x', 65536, 50))[0], -6)
        self.assertEqual(self.h.request(1, 2003, b''), (0, b''))         # stop while off: fine
        self.assertEqual(self.h.request(1, 2005, b'')[0], -5)


class RofsAdd(unittest.TestCase):
    R = os.path.join(ROOT, 'build/roms/nokia-808-rm807/RM-807_113.010.1508_04.01+C00.01')

    def empty(self):
        d = bytearray(0x30)
        d[0:4] = b'ROFS'
        d[4] = 0x30
        struct.pack_into('<I', d, 44, 0x10000000)
        root = {'entry': None, 'dirs': [], 'files': []}
        region, tree, files = rofs.serialize_tree(root, 0x30)
        d += region
        struct.pack_into('<IIII', d, 8, 0x30, tree, 0x30 + tree, files)
        struct.pack_into('<I', d, 36, len(d))
        return bytes(d)

    def test_add_to_empty_and_find_like_the_file_server(self):
        names = ['sys/bin/b.dll', 'sys/bin/A.dll', 'sys/bin/_c.dll', 'sys/bin/Zz.dll', 'resource/x.rsc']
        d = rofs.add_files(self.empty(), {n: n.encode() * 3 for n in names})
        for n in names:
            size, addr = rofs.lookup(d, n.upper())
            self.assertEqual(d[addr:addr + size], n.encode() * 3)
        self.assertIsNone(rofs.lookup(d, 'sys/bin/missing.dll'))
        self.assertEqual(sorted(p for _, _, p in rofs.files(d)[1]), sorted(names))

    def test_existing_path_refused(self):
        d = rofs.add_files(self.empty(), {'sys/bin/a.dll': b'x'})
        with self.assertRaises(ValueError):
            rofs.add_files(d, {'SYS/BIN/A.DLL': b'y'})

    def test_grows_past_max_refused(self):
        d = bytearray(self.empty())
        struct.pack_into('<I', d, 44, len(d) + 10)
        with self.assertRaises(ValueError):
            rofs.add_files(bytes(d), {'a': b'x' * 100})

    def test_e32_uids_in_entry(self):
        body = struct.pack('<4I', 0x10000079, 0x10009D8D, 0x10204CE1, 0x1234) + b'EPOC' + b'\0' * 40
        d = rofs.add_files(self.empty(), {'sys/bin/lightsadaptation.dll': body})
        root = rofs.parse_tree(d)
        f = root['dirs'][0]['dirs'][0]['files'][0]
        self.assertEqual(f['uids'], body[:16])

    @unittest.skipUnless(os.path.exists(os.path.join(R, 'rofs3.img')), 'no 808 build')
    def test_808_rofs_rewrite_is_byte_identical_and_keeps_every_file(self):
        for img in ('rofs3.img', 'rofs1.img'):
            d = open(os.path.join(self.R, img), 'rb').read()
            t, ts, fo, fs = struct.unpack_from('<IIII', d, 8)
            region, tree, files = rofs.serialize_tree(rofs.parse_tree(d), t)
            if img == 'rofs3.img':      # rofsbuild's layout, byte for byte (rofs1 places its directories in another
                self.assertEqual(region, d[t:t + ts + fs], img)     # order: equal by lookups below)
            before = rofs.files(d)[1]
            out = rofs.add_files(d, {'sys/bin/hostbridge.dll': b'H' * 33})
            for fa, sz, path in before:
                self.assertEqual(rofs.lookup(out, path), (sz, fa), path)
            self.assertEqual(rofs.lookup(out, 'Sys/Bin/HostBridge.dll')[0], 33)


class Profile(unittest.TestCase):
    def test_hwrm_plugins_added_unless_variant_omits(self):
        import device
        prof = device.load('nokia-808-rm807')
        entries = [r for r in device.get(prof, 'rom.rofs_add', []) if r.get('hack') == 'H-hwrm-hostbridge']
        self.assertEqual(sorted(r['path'] for r in entries),
                         ['sys/bin/hapticsadaptation.dll', 'sys/bin/hostbridge.dll', 'sys/bin/lightsadaptation.dll',
                          'sys/bin/vibraadaptation.dll'])
        var = device.get(prof, 'rom.variants.hwrm-isi')
        self.assertIn('H-hwrm-hostbridge', var['omit_patches'])
        self.assertEqual(device.rofs_add_entries(dict(prof, rom=dict(prof['rom'], rofs_add=[])), ()), [])


class DaemonProcess(unittest.TestCase):
    def test_light_and_haptics_over_the_socket(self):
        with tempfile.TemporaryDirectory() as d:
            sock = os.path.join(d, 'hb.sock')
            log = os.path.join(d, 'hb.log')
            pr = subprocess.Popen([sys.executable, os.path.join(ROOT, 'tools/hostbridge/hostbridged.py'),
                                   '--socket', sock, '--log', log])
            try:
                for _ in range(100):
                    if os.path.exists(sock):
                        break
                    time.sleep(0.05)
                s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
                s.connect(sock)
                s.settimeout(5)

                def ask(t, ch, i, op, payload=b''):
                    s.send(hb.Msg(t, ch, i, op, 0, payload).encode())
                    return hb.decode(s.recv(hb.MAX_MSG), from_guest=False)
                self.assertEqual(ask(hb.OPEN, 1, 1, 0, b'light').status, 0)
                self.assertEqual(ask(hb.OPEN, 2, 2, 0, b'haptics').status, 0)
                self.assertEqual(ask(hb.REQUEST, 1, 3, 1004, p(1, 0)).status, 0)
                r = ask(hb.REQUEST, 2, 4, 3001, struct.pack('<HI', 0x12, 1))
                self.assertEqual((r.status, r.payload), (0, bytes.fromhex('12000001000000')))
                self.assertEqual(ask(hb.REQUEST, 2, 5, 2001, p(80)).status, 0)
                s.close()
            finally:
                pr.terminate()
                pr.wait()
            text = open(log).read()
            self.assertIn('light: op=off target=1 level=0 panel=off', text)
            self.assertIn('haptics: op=vibra-start strength=0.8 ms=0', text)


if __name__ == '__main__':
    unittest.main()

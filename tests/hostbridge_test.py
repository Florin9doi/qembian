#!/usr/bin/env python3
"""Host bridge (docs/hosted-eka2/host-bridge.md): framing on both ends and the daemon.

- the protocol header's two copies are identical (QEMU/hosted syborg_hostbridge.h, the stand-in's hostbridge_proto.h)
  and tools/hostbridge/hbproto.py has the same numbers;
- the C helpers every device model uses (hb_tx_action, hb_rx_reject, hb_ring_check, hb_ring_copy), compiled for the
  host: version mismatch, oversize, truncated, host-only types, ring layouts, wrap-around;
- hbproto.decode (the daemon's side) for the same cases;
- hostbridged.py as a process with a fake device on its socket: echo, clock, unknown service, unknown channel,
  notify order, cancel race (a delayed reply cancelled: none comes), bad packets (connection kept), a raising handler,
  client death (channels closed), daemon restart on the same path.
The device's own handling (ring, IRQ, HOSTUP/HOSTDOWN, RX queueing): src/hosted/tests/kn_hostbridge.cpp.
  python3 tests/hostbridge_test.py"""
import json, os, re, socket, struct, subprocess, sys, tempfile, time, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HDR = os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_hostbridge.h')
COPY = os.path.join(ROOT, 'src/standins/_shared/hostbridge_proto.h')
DAEMON = os.path.join(ROOT, 'tools/hostbridge/hostbridged.py')
sys.path.insert(0, os.path.join(ROOT, 'tools/hostbridge'))
import hbproto as hb  # noqa: E402
sys.path.insert(0, os.path.join(ROOT, 'tools/hostbridge/services'))
from clock import write_fake, unpack_time  # noqa: E402

DRIVER = r'''
#include <stdio.h>
#include <string.h>
#include "syborg_hostbridge.h"
static unsigned char area[0x4000];
static void mem(void *c, unsigned off, void *b, unsigned n, int w) { if (w) memcpy(area + off, b, n); else memcpy(b, area + off, n); }
int main(void) {
    HbHeader h = { 1, HB_REQUEST, 7, 9, 3, -18, 5 }, g;
    unsigned char m[HB_HDR];
    int st;
    hb_encode(m, &h); hb_decode(m, &g);
    printf("roundtrip %d\n", !memcmp(&h, &g, sizeof h) && m[16] == 0xee && m[19] == 0xff);
    /* tx actions: used bytes, connected */
    h.length = 5; st = 0; printf("send %d\n", hb_tx_action(&h, 32, 1, &st));
    st = 0; { int a_ = hb_tx_action(&h, 32, 0, &st); printf("notready %d %d\n", a_, st); }
    h.version = 2; st = 0; { int a_ = hb_tx_action(&h, 32, 1, &st); printf("version %d %d\n", a_, st); } h.version = 1;
    h.length = HB_MAX_PAYLOAD + 1; st = 0; { int a_ = hb_tx_action(&h, HB_MAX_MSG + 8, 1, &st); printf("oversize %d %d\n", a_, st); }
    h.length = 100; printf("truncated %d\n", hb_tx_action(&h, 64, 1, &st));
    printf("short %d\n", hb_tx_action(&h, 16, 1, &st));
    h.length = 0; h.type = HB_REPLY; printf("reply-from-guest %d\n", hb_tx_action(&h, 24, 1, &st));
    h.type = HB_HOSTUP; printf("hostup-from-guest %d\n", hb_tx_action(&h, 24, 1, &st));
    h.type = HB_CANCEL; st = 0; { int a_ = hb_tx_action(&h, 24, 0, &st); printf("cancel-offline %d %d\n", a_, st); }
    h.type = HB_OPEN; h.length = 0; st = 0; { int a_ = hb_tx_action(&h, 24, 1, &st); printf("open-empty %d %d\n", a_, st); }
    h.length = 33; st = 0; { int a_ = hb_tx_action(&h, 64, 1, &st); printf("open-long %d %d\n", a_, st); }
    /* rx rejects */
    HbHeader r = { 1, HB_NOTIFY, 1, 0, 2, 0, 4 };
    unsigned char p[HB_HDR + 4]; hb_encode(p, &r);
    printf("rx-ok %s\n", hb_rx_reject(p, 28, 0) ? hb_rx_reject(p, 28, 0) : "ok");
    printf("rx-short %s\n", hb_rx_reject(p, 10, 0));
    printf("rx-mismatch %s\n", hb_rx_reject(p, 27, 0));
    printf("rx-trunc %s\n", hb_rx_reject(p, 28, 1));
    r.version = 3; hb_encode(p, &r); printf("rx-version %s\n", hb_rx_reject(p, 28, 0));
    r.version = 1; r.type = HB_OPEN; hb_encode(p, &r); printf("rx-type %s\n", hb_rx_reject(p, 28, 0));
    /* ring layouts */
    printf("ring %d %d %d %d %d\n", hb_ring_check(0x3000, HB_RING_MAGIC, 0x1000, 0x1000, 0x2000, 0x1000),
           hb_ring_check(0x3000, 0, 0x1000, 0x1000, 0x2000, 0x1000),
           hb_ring_check(0x3000, HB_RING_MAGIC, 0x1000, 0x2000, 0x2000, 0x1000),
           hb_ring_check(0x3000, HB_RING_MAGIC, 0x1000, 0x1000, 0x2800, 0x1000),
           hb_ring_check(0x3000, HB_RING_MAGIC, 0x1002, 0x1000, 0x2000, 0x1000));
    /* wrap-around copy: 8 bytes at counter 4092 of a 4 KB ring at 0x1000 */
    unsigned char in[8] = {1,2,3,4,5,6,7,8}, out[8];
    hb_ring_copy(mem, 0, 0x1000, 0x1000, 0xfffffffcu, in, 8, 1);
    hb_ring_copy(mem, 0, 0x1000, 0x1000, 0xfffffffcu, out, 8, 0);
    printf("wrap %d %d %d\n", !memcmp(in, out, 8), area[0x1ffc] == 1, area[0x1000] == 5);
    return 0;
}
'''


def c_header_numbers(path):
    text = open(path).read()
    nums = {k: int(v, 0) for k, v in re.findall(r'#define\s+(HB_\w+)\s+\(?(-?(?:0x[0-9a-fA-F]+|\d+))u?\)?', text)}
    for body in re.findall(r'enum\s*\{([^}]*)\}', text):
        for k, v in re.findall(r'(HB_\w+)\s*=\s*(0x[0-9a-fA-F]+|\d+)', body):
            nums[k] = int(v, 0)
    return nums


class Header(unittest.TestCase):
    def test_copies_identical(self):
        self.assertEqual(open(HDR, 'rb').read(), open(COPY, 'rb').read(),
                         'src/standins/_shared/hostbridge_proto.h must be a copy of syborg_hostbridge.h')

    def test_python_numbers(self):
        n = c_header_numbers(HDR)
        self.assertEqual((n['HB_VERSION'], n['HB_HDR'], n['HB_MAX_PAYLOAD'], n['HB_MAX_SERVICE']),
                         (hb.VERSION, hb.HDR_LEN, hb.MAX_PAYLOAD, hb.MAX_SERVICE))
        for name in ('OPEN', 'CLOSE', 'REQUEST', 'REPLY', 'CANCEL', 'NOTIFY', 'HOSTDOWN', 'HOSTUP'):
            self.assertEqual(n['HB_' + name], getattr(hb, name), name)
        self.assertEqual(n['HB_ERR_NOT_READY'], hb.KErrNotReady)
        self.assertEqual(n['HB_ERR_TOO_BIG'], hb.KErrTooBig)

    def test_c_helpers(self):
        with tempfile.TemporaryDirectory() as d:
            src, exe = os.path.join(d, 't.c'), os.path.join(d, 't')
            open(src, 'w').write(DRIVER)
            subprocess.run(['cc', '-Wall', '-Werror', '-I', os.path.dirname(HDR), src, '-o', exe], check=True)
            out = dict(l.split(' ', 1) for l in subprocess.run([exe], capture_output=True, text=True,
                                                               check=True).stdout.splitlines())
        self.assertEqual(out['roundtrip'], '1')
        self.assertEqual(out['send'], '0')                        # HB_ACT_SEND
        self.assertEqual(out['notready'], '1 -18', 'no daemon: answered KErrNotReady')
        self.assertEqual(out['version'], '1 -5', 'version mismatch: KErrNotSupported')
        self.assertEqual(out['oversize'], '1 -40', 'oversize: KErrTooBig')
        self.assertEqual(out['truncated'], '3', 'length past the used bytes: corrupt')
        self.assertEqual(out['short'], '3', 'less than a header: corrupt')
        self.assertEqual(out['reply-from-guest'], '2')
        self.assertEqual(out['hostup-from-guest'], '2')
        self.assertEqual(out['cancel-offline'], '2 -18', 'no daemon: a cancel just vanishes')
        self.assertEqual(out['open-empty'], '1 -6')
        self.assertEqual(out['open-long'], '1 -6')
        self.assertEqual(out['rx-ok'], 'ok')
        self.assertEqual(out['rx-short'], 'truncated header')
        self.assertEqual(out['rx-mismatch'], 'length mismatch')
        self.assertEqual(out['rx-trunc'], 'oversize')
        self.assertEqual(out['rx-version'], 'version mismatch')
        self.assertEqual(out['rx-type'], 'type not allowed from the host')
        self.assertEqual(out['ring'], '0 3 4 4 4', 'ok, bad magic, overlap, past the area, misaligned')
        self.assertEqual(out['wrap'], '1 1 1', 'a copy across the ring end wraps to its start')


class Framing(unittest.TestCase):
    def test_roundtrip(self):
        m = hb.decode(hb.Msg(hb.REQUEST, 3, 4, 5, 0, b'abc').encode())
        self.assertEqual((m.type, m.channel, m.id, m.op, m.payload), (hb.REQUEST, 3, 4, 5, b'abc'))

    def test_version_mismatch(self):
        with self.assertRaises(hb.FrameError) as e:
            hb.decode(hb.Msg(hb.REQUEST, 1, 2, version=2).encode())
        self.assertEqual(e.exception.reply_status, hb.KErrNotSupported)
        with self.assertRaises(hb.FrameError) as e:
            hb.decode(hb.Msg(hb.CLOSE, 1, version=2).encode())
        self.assertIsNone(e.exception.reply_status, 'nothing to answer for a CLOSE')

    def test_oversize(self):
        with self.assertRaises(hb.FrameError) as e:
            hb.decode(hb.Msg(hb.REQUEST, 1, 2, payload=b'x' * (hb.MAX_PAYLOAD + 1)).encode())
        self.assertEqual(e.exception.reply_status, hb.KErrTooBig)

    def test_truncated(self):
        for pkt in (b'', b'\x01\x00\x03', hb.Msg(hb.REQUEST, 1, 2, payload=b'abcd').encode()[:-1]):
            with self.assertRaises(hb.FrameError):
                hb.decode(pkt)

    def test_types_by_direction(self):
        with self.assertRaises(hb.FrameError):
            hb.decode(hb.Msg(hb.REPLY, 1, 2).encode(), from_guest=True)
        with self.assertRaises(hb.FrameError):
            hb.decode(hb.Msg(hb.OPEN, 1, 2, payload=b'x').encode(), from_guest=False)
        hb.decode(hb.Msg(hb.NOTIFY, 1).encode(), from_guest=False)

    def test_open_name(self):
        for name in (b'', b'x' * 33):
            with self.assertRaises(hb.FrameError) as e:
                hb.decode(hb.Msg(hb.OPEN, 1, 2, payload=name).encode())
            self.assertEqual(e.exception.reply_status, hb.KErrArgument)


BAD_SERVICE = '''
def create(ctx, ch):
    class H:
        def request(self, id, op, data):
            raise RuntimeError("boom")
    return H()
'''


class Daemon(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix='hbtest')
        self.path = os.path.join(self.dir, 'hb.sock')
        self.log = os.path.join(self.dir, 'hb.log')
        bad = os.path.join(self.dir, 'bad.py')
        open(bad, 'w').write(BAD_SERVICE)
        self.args = [sys.executable, DAEMON, '--socket', self.path, '--log', self.log, '--service', 'bad=' + bad]
        self.proc = None
        self.start()

    def start(self):
        self.proc = subprocess.Popen(self.args)
        for _ in range(200):
            if os.path.exists(self.path):
                try:
                    self.dev = self.connect()
                    return
                except OSError:
                    pass
            time.sleep(0.01)
        self.fail('daemon did not listen')

    def connect(self):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        s.connect(self.path)
        s.settimeout(2)
        return s

    def tearDown(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            self.proc.wait(5)
        self.dev.close()

    def send(self, m, s=None):
        (s or self.dev).send(m.encode() if isinstance(m, hb.Msg) else m)

    def recv(self, s=None, timeout=2):
        s = s or self.dev
        s.settimeout(timeout)
        return hb.decode(s.recv(hb.MAX_MSG + 1), from_guest=False)

    def none_within(self, secs):
        self.dev.settimeout(secs)
        with self.assertRaises(socket.timeout):
            self.dev.recv(hb.MAX_MSG)

    def open(self, ch, name):
        self.send(hb.Msg(hb.OPEN, ch, 1000 + ch, payload=name))
        r = self.recv()
        self.assertEqual((r.type, r.channel, r.id), (hb.REPLY, ch, 1000 + ch))
        return r.status

    def test_echo_and_unknown(self):
        self.assertEqual(self.open(1, b'echo'), 0)
        self.assertEqual(self.open(2, b'nosuch'), hb.KErrNotFound)
        self.send(hb.Msg(hb.REQUEST, 1, 5, 1, payload=b'ping'))
        r = self.recv()
        self.assertEqual((r.type, r.id, r.op, r.status, r.payload), (hb.REPLY, 5, 1, 0, b'ping'))
        self.send(hb.Msg(hb.REQUEST, 9, 6, 1, payload=b'x'))
        self.assertEqual(self.recv().status, hb.KErrBadHandle, 'a request on a channel never opened')
        self.send(hb.Msg(hb.REQUEST, 1, 7, 99))
        self.assertEqual(self.recv().status, hb.KErrNotSupported)
        big = b'z' * hb.MAX_PAYLOAD
        self.send(hb.Msg(hb.REQUEST, 1, 8, 1, payload=big))
        self.assertEqual(self.recv().payload, big, 'a full 8 KB payload both ways')

    def test_notify_before_reply(self):
        self.open(1, b'echo')
        self.send(hb.Msg(hb.REQUEST, 1, 5, 3, payload=b'note'))
        n, r = self.recv(), self.recv()
        self.assertEqual((n.type, n.channel, n.op, n.payload), (hb.NOTIFY, 1, 3, b'note'))
        self.assertEqual((r.type, r.id, r.status), (hb.REPLY, 5, 0))

    def test_cancel_race(self):
        self.open(1, b'echo')
        self.send(hb.Msg(hb.REQUEST, 1, 5, 2, payload=struct.pack('<I', 150) + b'late'))
        self.send(hb.Msg(hb.CANCEL, 1, 5))
        self.none_within(0.4)                       # the cancelled request is never answered
        self.send(hb.Msg(hb.REQUEST, 1, 6, 2, payload=struct.pack('<I', 20) + b'kept'))
        r = self.recv()
        self.assertEqual((r.id, r.payload), (6, b'kept'))
        self.send(hb.Msg(hb.CANCEL, 1, 6))          # cancel after the reply: nothing happens
        self.send(hb.Msg(hb.REQUEST, 1, 7, 1, payload=b'alive'))
        self.assertEqual(self.recv().payload, b'alive')

    def test_bad_packets_keep_the_connection(self):
        self.open(1, b'echo')
        self.send(b'shrt')
        self.send(hb.Msg(hb.REQUEST, 1, 5, 1, payload=b'abcd').encode(declared=9))
        self.send(hb.Msg(hb.REQUEST, 1, 6, 1, version=7))
        self.assertEqual(self.recv().status, hb.KErrNotSupported, 'version mismatch answered')
        self.send(b'\x01\x00\x03\x00' + b'\x00' * 20 + b'q' * (hb.MAX_PAYLOAD + 10))
        r = self.recv()
        self.assertEqual(r.status, hb.KErrTooBig, 'oversize answered')
        self.send(hb.Msg(hb.REPLY, 1, 6))           # a host-only type from the device: dropped
        self.send(hb.Msg(hb.REQUEST, 1, 8, 1, payload=b'ok'))
        self.assertEqual(self.recv().payload, b'ok')
        self.assertIn('dropped a packet', open(self.log).read())

    def test_raising_handler(self):
        self.assertEqual(self.open(1, b'bad'), 0)
        self.send(hb.Msg(hb.REQUEST, 1, 5, 1))
        self.assertEqual(self.recv().status, hb.KErrGeneral)
        self.assertEqual(self.open(2, b'echo'), 0, 'the daemon survived')

    def test_clock(self):
        """the clock service (tools/hostbridge/services/clock.py) through the daemon: one NOTIFY at the open, op 1's
        first three fields as the old built-in test clock had them, notifications only on a change, none after close"""
        self.open(1, b'clock')
        first = self.recv()
        self.assertEqual((first.type, first.op), (hb.NOTIFY, 1), 'the open subscribes: one TIME at once')
        self.send(hb.Msg(hb.REQUEST, 1, 5, 1))
        r = self.recv()
        real, mono, off = struct.unpack_from('<QQi', r.payload)
        self.assertLess(abs(real / 1e9 - time.time()), 5)
        self.none_within(0.8)                       # nothing changed: no notification (the old clock ticked)
        write_fake(os.path.join(self.dir, 'clock.json'), offset_ns=3600 * 10 ** 9)
        n = self.recv(timeout=3)
        self.assertEqual((n.type, n.op), (hb.NOTIFY, 1), 'a step of the fake clock is announced')
        self.assertGreater(unpack_time(n.payload)['realtime_ns'] / 1e9 - time.time(), 3500)
        self.send(hb.Msg(hb.CLOSE, 1))
        time.sleep(0.05)
        while True:                                 # notifications in flight before the close
            try:
                self.dev.settimeout(0.1)
                self.dev.recv(hb.MAX_MSG)
            except socket.timeout:
                break
        write_fake(os.path.join(self.dir, 'clock.json'), offset_ns=0)
        self.none_within(1.0)                       # the closed channel's poll timer is gone

    def test_client_death_closes_channels(self):
        other = self.connect()
        self.send(hb.Msg(hb.OPEN, 1, 1, payload=b'clock'), other)
        self.assertEqual(self.recv(other).status, 0)
        other.close()
        for _ in range(100):
            if 'close "clock" channel 1' in open(self.log).read():
                break
            time.sleep(0.01)
        self.assertIn('device disconnected', open(self.log).read())
        self.assertIn('close "clock" channel 1', open(self.log).read())

    def test_daemon_restart(self):
        self.open(1, b'echo')
        self.proc.kill()                            # no clean-up: the socket file stays behind
        self.proc.wait()
        self.dev.settimeout(1)
        self.assertEqual(self.dev.recv(100), b'', 'the device sees the daemon go')
        self.dev.close()
        self.start()                                # the new daemon replaces the stale socket
        self.send(hb.Msg(hb.REQUEST, 1, 5, 1, payload=b'x'))
        self.assertEqual(self.recv().status, hb.KErrBadHandle, 'the new daemon knows no channel until re-opened')
        self.assertEqual(self.open(1, b'echo'), 0)
        self.send(hb.Msg(hb.REQUEST, 1, 6, 1, payload=b'y'))
        self.assertEqual(self.recv().payload, b'y')


class FakeTimer:
    cancelled = False


class FakeCtx:
    """an in-process stand-in for the daemon: timers are kept, run by hand (fire)"""
    def __init__(self, mode, d, env=None):
        self.mode, self.path, self.env, self.timers, self.lines = mode, os.path.join(d, 'hb.sock'), env or {}, [], []

    def call_later(self, secs, fn):
        t = FakeTimer()
        t.fn, t.secs = fn, secs
        self.timers.append(t)
        return t

    def log(self, text):
        self.lines.append(text)

    def fire(self, max_secs=60):
        """run the timers due within max_secs (one round; timers they add wait for the next)"""
        due, self.timers = [t for t in self.timers if t.secs <= max_secs], [t for t in self.timers if t.secs > max_secs]
        for t in due:
            if not t.cancelled:
                t.fn()


class FakeChannel:
    def __init__(self):
        self.notes = []

    def notify(self, op, status=0, payload=b''):
        self.notes.append((op, status, payload))


class ClockService(unittest.TestCase):
    """tools/hostbridge/services/clock.py in-process: payload layout, zone mapping, change detection, op 4"""
    def setUp(self):
        import clock
        self.c = clock
        self.dir = tempfile.mkdtemp(prefix='hbclock')
        self.file = os.path.join(self.dir, 'clock.json')

    def handler(self, mode='fake', **fake):
        if fake:
            self.c.write_fake(self.file, **fake)
        ctx, ch = FakeCtx(mode, self.dir), FakeChannel()
        return self.c.create(ctx, ch), ctx, ch

    def test_payload_layout(self):
        p = self.c.pack_time(1, 2, -3, 4, 3, 'Europe/Berlin')
        self.assertEqual(len(p), 8 + 8 + 4 + 4 + 4 + 1 + 13)
        self.assertEqual(struct.unpack_from('<QQiiIB', p), (1, 2, -3, 4, 3, 13))
        self.assertEqual(self.c.unpack_time(p)['zone'], 'Europe/Berlin')
        self.assertEqual(len(self.c.pack_time(0, 0, 0, 0, 0, 'x' * 100)), 29 + 64, 'name cut at 64')

    def test_symbian_zone_mapping(self):
        z = self.c.symbian_zone
        self.assertEqual(z('Europe/Kyiv'), 'Europe/Kiev', 'renamed 2022: the 808 knows the old name')
        self.assertEqual(z('Asia/Calcutta'), 'Asia/Kolkata', 'the 808 has the newer name of this one')
        self.assertEqual(z('Europe/Berlin'), 'Europe/Berlin', 'a name the 808 has is passed as it is')
        self.assertEqual(z('posix/Europe/Kyiv'), 'Europe/Kiev', 'posix/ prefix dropped')
        self.assertEqual(z('UTC'), 'Etc/UTC')
        self.assertEqual(z('Europe/Astrakhan'), 'Europe/Samara', 'zone created after the 808: one of its time')
        self.assertEqual(z(''), '')
        for k, v in self.c.SYMBIAN_ZONE.items():
            self.assertNotIn(v, self.c.SYMBIAN_ZONE, 'alias %s -> %s is itself aliased' % (k, v))

    def test_zone_from_link(self):
        d = tempfile.mkdtemp()
        os.makedirs(os.path.join(d, 'usr/share/zoneinfo/Europe'))
        open(os.path.join(d, 'usr/share/zoneinfo/Europe/Berlin'), 'w').close()
        os.symlink(os.path.join(d, 'usr/share/zoneinfo/Europe/Berlin'), os.path.join(d, 'localtime'))
        self.assertEqual(self.c.zone_from_link(os.path.join(d, 'localtime')), 'Europe/Berlin')
        open(os.path.join(d, 'copy'), 'w').close()
        self.assertEqual(self.c.zone_from_link(os.path.join(d, 'copy')), '', 'a copied file has no name')
        self.assertEqual(self.c.zone_from_link(os.path.join(d, 'missing')), '')

    def test_zone_offsets_dst(self):
        summer = 1782000000 * 10 ** 9            # 2026-06-21 UTC
        winter = 1768000000 * 10 ** 9            # 2026-01-09 UTC
        self.assertEqual(self.c.zone_offsets('Europe/Berlin', summer), (7200, 3600))
        self.assertEqual(self.c.zone_offsets('Europe/Berlin', winter), (3600, 0))
        self.assertEqual(self.c.zone_offsets('Asia/Kolkata', winter), (19800, 0), 'half-hour zone')
        self.assertEqual(self.c.zone_offsets('America/New_York', summer), (-14400, 3600), 'west: negative')
        self.assertIsNone(self.c.zone_offsets('Nowhere/Atlantis', winter))

    def test_fake_state_and_flags(self):
        h, ctx, ch = self.handler(offset_ns=7200 * 10 ** 9, zone='Europe/Kyiv', synced=False)
        t = self.c.unpack_time(h.payload())
        self.assertAlmostEqual(t['realtime_ns'] / 1e9, time.time() + 7200, delta=5)
        self.assertEqual(t['zone'], 'Europe/Kiev', 'the name sent is the 808\'s')
        self.assertIn(t['offset_s'], (7200, 10800))
        self.assertEqual(t['flags'], self.c.FLAG_ZONE, 'not synchronised, zone known')
        h.close()
        h, ctx, ch = self.handler(zone='Nowhere/Atlantis', synced=True)
        t = self.c.unpack_time(h.payload())
        self.assertEqual((t['zone'], t['flags']), ('', self.c.FLAG_SYNCED), 'unknown zone: libc offset, no name')

    def test_notify_once_at_open_then_only_on_change(self):
        h, ctx, ch = self.handler(zone='Europe/Berlin')
        self.assertEqual(ch.notes, [], 'nothing before the open reply')
        ctx.fire(0)
        self.assertEqual(len(ch.notes), 1, 'one TIME after the open')
        h.last_sent -= 10                         # out of the rate limit
        ctx.fire(1)
        self.assertEqual(len(ch.notes), 1, 'no change: no notification')
        self.c.write_fake(self.file, zone='Asia/Tokyo')
        ctx.fire(1)
        self.assertEqual(len(ch.notes), 2, 'zone change announced')
        self.assertEqual(self.c.unpack_time(ch.notes[-1][2])['offset_s'], 9 * 3600)
        h.last_sent -= 10
        self.c.write_fake(self.file, offset_ns=-86400 * 10 ** 9)
        ctx.fire(1)
        self.assertEqual(len(ch.notes), 3, 'a clock step announced')
        h.last_sent -= 10
        self.c.write_fake(self.file, offset_ns=-86400 * 10 ** 9 + 300 * 10 ** 6)
        ctx.fire(1)
        self.assertEqual(len(ch.notes), 3, 'a 0.3 s adjustment is not a step')

    def test_rate_limit_defers(self):
        h, ctx, ch = self.handler(zone='Europe/Berlin')
        ctx.fire(0)
        self.assertEqual(h.request(1, 2, struct.pack('<I', 5000)), (0, b''))
        ctx.fire(0)
        self.assertEqual(len(ch.notes), 2, 'op 2 sends one at once')
        self.c.write_fake(self.file, zone='Asia/Tokyo')
        ctx.fire(1)
        self.assertEqual(len(ch.notes), 2, 'within the interval: deferred')
        self.assertTrue(any(t.secs > 1 and not t.cancelled for t in ctx.timers), 'a deferred send is scheduled')
        ctx.fire(10)
        self.assertEqual(len(ch.notes), 3, 'sent when the interval is over')

    def test_stop_and_close(self):
        h, ctx, ch = self.handler(zone='Europe/Berlin')
        self.assertEqual(h.request(1, 3, b''), (0, b''))
        self.c.write_fake(self.file, zone='Asia/Tokyo')
        ctx.fire(60)
        ctx.fire(60)
        self.assertEqual(ch.notes, [], 'op 3 stopped notifications (also the pending first one)')
        h.close()

    def test_errors(self):
        h, ctx, ch = self.handler()
        self.assertEqual(h.request(1, 2, b'\x01')[0], -6, 'short op 2: KErrArgument')
        self.assertEqual(h.request(1, 4, b'\x01')[0], -6, 'short op 4: KErrArgument')
        self.assertEqual(h.request(1, 99, b'')[0], -5, 'unknown op: KErrNotSupported')

    def test_set_fake_and_real(self):
        h, ctx, ch = self.handler(zone='Europe/Berlin')
        target = (int(time.time()) + 100000) * 10 ** 9
        self.assertEqual(h.request(1, 4, struct.pack('<Q', target)), (0, b''))
        self.assertAlmostEqual(self.c.unpack_time(h.payload())['realtime_ns'] / 1e9, target / 1e9, delta=5)
        r, ctx2, ch2 = self.handler('real')
        self.assertEqual(r.request(1, 4, struct.pack('<Q', target))[0], -5, 'real mode: Linux owns the time')
        r.close()

    def test_real_mode_reads_host(self):
        h, ctx, ch = self.handler('real')
        t = self.c.unpack_time(h.payload())
        self.assertAlmostEqual(t['realtime_ns'] / 1e9, time.time(), delta=5)
        lt = time.localtime()
        if t['zone']:
            self.assertEqual(t['offset_s'], lt.tm_gmtoff)
        h.close()


# ---------------------------------------------------------------- the `audio` service (docs/hostbridge/audio.md)

sys.path.insert(0, os.path.join(ROOT, 'tools', 'hostbridge', 'services'))
import audio as hbaudio  # noqa: E402


class AudioClock:
    def __init__(self):
        self.t = 1000.0

    def __call__(self):
        return self.t


class AudioCtx:
    """a daemon ctx with a manual clock: call_later timers run by run_until"""
    class T:
        cancelled = False

    def __init__(self, mode='fake', env=None, alsa=None):
        self.mode, self.env, self.lines, self.timers = mode, env or {}, [], []
        self.monotonic = AudioClock()
        if alsa:
            self.alsa = alsa

    def log(self, t):
        self.lines.append(t)

    def call_later(self, secs, fn):
        t = AudioCtx.T()
        t.when, t.fn = self.monotonic.t + secs, fn
        self.timers.append(t)
        return t

    def run_until(self, when):
        while True:
            due = [t for t in self.timers if not t.cancelled and t.when <= when]
            if not due:
                break
            t = min(due, key=lambda x: x.when)
            self.timers.remove(t)
            self.monotonic.t = max(self.monotonic.t, t.when)
            t.fn()
        self.monotonic.t = when

    def advance(self, secs):
        self.run_until(self.monotonic.t + secs)


class AudioCh:
    def __init__(self):
        self.replies, self.notes = [], []

    def reply(self, id, status, data=b''):
        self.replies.append((id, status, data))

    def notify(self, op, status=0, data=b''):
        self.notes.append((op, status, data))

    def ids(self):
        return [r[0] for r in self.replies]


def audio_open(d=0, rate=16000, ch=1, fmt=1, period=1280, periods=4, transport=0, chunk=None):
    b = struct.pack('<IIHHIII', d, rate, ch, fmt, period, periods, transport)
    return b if chunk is None else b + struct.pack('<I', chunk)


class AudioServiceFake(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix='hbaudio')
        self.ctx = AudioCtx(env={'HOSTBRIDGE_AUDIO_DIR': self.dir, 'HOSTBRIDGE_AUDIO_BUFFER_MS': '200'})
        self.ch = AudioCh()
        self.h = hbaudio.create(self.ctx, self.ch)

    def tearDown(self):
        self.h.close()

    def wav(self, n=None):
        names = sorted(f for f in os.listdir(self.dir) if f.endswith('.wav'))
        return hbaudio.read_wav(os.path.join(self.dir, names[-1] if n is None else names[n]))

    def test_open_answers_stream_and_host_buffer(self):
        st, data = self.h.request(1, hbaudio.OPEN, audio_open(rate=16000, ch=2))
        self.assertEqual(st, 0)
        stream, host_bytes, ring = struct.unpack('<III', data)
        self.assertEqual((stream, ring), (1, 0), 'message mode: no ring')
        self.assertEqual(host_bytes, 16000 * 200 // 1000 * 4, '200 ms of 16 kHz stereo')

    def test_open_refusals(self):
        self.assertEqual(self.h.request(1, hbaudio.OPEN, b'\0' * 8)[0], hbaudio.KErrArgument, 'short')
        self.assertEqual(self.h.request(1, hbaudio.OPEN, audio_open(rate=9000))[0], hbaudio.KErrNotSupported)
        self.assertEqual(self.h.request(1, hbaudio.OPEN, audio_open(ch=3))[0], hbaudio.KErrNotSupported)
        self.assertEqual(self.h.request(1, hbaudio.OPEN, audio_open(fmt=3))[0], hbaudio.KErrNotSupported)
        self.assertEqual(self.h.request(1, hbaudio.OPEN, audio_open(transport=1))[0], hbaudio.KErrNotSupported,
                         'the ring transport is not there yet')
        self.assertEqual(self.h.request(1, hbaudio.OPEN, audio_open(d=2))[0], hbaudio.KErrNotSupported)
        for op in (hbaudio.WRITE, hbaudio.READ, hbaudio.DRAIN, hbaudio.PAUSE, hbaudio.POSITION, hbaudio.CLOSE):
            self.assertEqual(self.h.request(5, op, b'\0' * 4)[0], hbaudio.KErrNotReady, 'op %d without a stream' % op)

    def test_play_paced_and_wav_exact(self):
        self.h.request(1, hbaudio.OPEN, audio_open(rate=16000, ch=1))
        buf = struct.pack('<h', 1234) * 640               # 40 ms
        for i in range(25):                               # 1 s, written as fast as the host answers
            self.assertIsNone(self.h.request(10 + i, hbaudio.WRITE, buf))
        self.assertEqual(len(self.ch.replies), 5, 'only 200 ms are taken at once (the guest is paced)')
        self.ctx.advance(0.1)
        self.assertEqual(len(self.ch.replies), 7, 'then as the device plays')
        self.assertIsNone(self.h.request(99, hbaudio.DRAIN, b''))
        self.ctx.advance(0.89)
        self.assertNotIn(99, self.ch.ids(), 'drain waits until all is played (1 s from the first write)')
        self.ctx.advance(0.02)
        self.assertEqual(self.ch.replies[-1][:2], (99, 0))
        self.assertEqual(self.ch.ids()[:25], list(range(10, 35)), 'answers in order')
        rate, chans, data = self.wav()
        self.assertEqual((rate, chans, len(data)), (16000, 1, 16000 * 2), 'exactly 1 s of 16 kHz mono')
        self.assertEqual(struct.unpack_from('<I', self.ch.replies[24][2])[0], 16000, 'frames queued so far')

    def test_wav_header_valid_while_open(self):
        self.h.request(1, hbaudio.OPEN, audio_open(rate=8000, ch=2))
        self.h.request(2, hbaudio.WRITE, b'\x01\x00\x02\x00' * 100)
        rate, chans, data = self.wav()
        self.assertEqual((rate, chans, len(data)), (8000, 2, 400), 'readable before close (a session can look)')

    def test_partial_frame_carried_to_next_write(self):
        self.h.request(1, hbaudio.OPEN, audio_open(rate=8000, ch=2))
        self.h.request(2, hbaudio.WRITE, b'\x01\x02\x03\x04\x05\x06')     # 1.5 frames
        self.h.request(3, hbaudio.WRITE, b'\x07\x08')
        self.assertEqual(self.wav()[2], b'\x01\x02\x03\x04\x05\x06\x07\x08')

    def test_no_xrun_counted_after_drain(self):
        # regression (2026-11-30): the fake counted an underrun when the device ran dry after the last buffer
        self.h.request(1, hbaudio.OPEN, audio_open(rate=8000))
        self.h.request(2, hbaudio.WRITE, b'\0\0' * 800)
        self.h.request(3, hbaudio.DRAIN, b'')
        self.ctx.advance(1)
        self.h.request(4, hbaudio.CLOSE, b'')
        close = [r for r in self.ctx.records if r.get('op') == 'close'][-1]
        self.assertEqual(close['xruns'], 0)
        self.assertEqual(close['written'], 800)

    def test_underrun_counted_when_data_resumes(self):
        self.h.request(1, hbaudio.OPEN, audio_open(rate=8000))
        self.h.request(2, hbaudio.WRITE, b'\0\0' * 80)    # 10 ms
        self.ctx.advance(0.05)
        self.h.request(3, hbaudio.WRITE, b'\0\0' * 80)
        st, pos = self.h.request(4, hbaudio.POSITION, b'')
        self.assertEqual(struct.unpack('<QII', pos)[1], 1, 'one xrun')

    def test_pause_holds_and_resume_releases(self):
        self.h.request(1, hbaudio.OPEN, audio_open(rate=8000))
        for i in range(10):
            self.h.request(10 + i, hbaudio.WRITE, b'\0\0' * 320)          # 40 ms each; 200 ms fit
        self.assertEqual(len(self.ch.replies), 5)
        self.assertEqual(self.h.request(50, hbaudio.PAUSE, b''), (0, b''))
        self.ctx.advance(2)
        self.assertEqual(len(self.ch.replies), 5, 'nothing taken while paused')
        self.assertEqual(self.h.request(51, hbaudio.RESUME, b''), (0, b''))
        self.ctx.advance(0.1)
        self.assertGreater(len(self.ch.replies), 6, 'taken again after resume')

    def test_stop_cancels_pending_and_keeps_stream(self):
        self.h.request(1, hbaudio.OPEN, audio_open(rate=8000))
        for i in range(8):
            self.h.request(10 + i, hbaudio.WRITE, b'\0\0' * 320)
        self.assertEqual(self.h.request(30, hbaudio.STOP, b''), (0, b''))
        self.assertEqual([r[1] for r in self.ch.replies[5:]], [hbaudio.KErrCancel] * 3)
        self.assertIsNone(self.h.request(31, hbaudio.WRITE, b'\0\0' * 320))
        self.assertEqual(self.ch.replies[-1][:2], (31, 0), 'the stream takes data again at once')

    def test_cancel_drops_the_request(self):
        self.h.request(1, hbaudio.OPEN, audio_open(rate=8000))
        for i in range(7):
            self.h.request(10 + i, hbaudio.WRITE, b'\0\0' * 320)
        self.h.cancel(16)
        self.ctx.advance(1)
        self.assertNotIn(16, self.ch.ids(), 'a cancelled request is not answered (the LDD already completed it)')
        self.assertEqual(len(self.wav()[2]), 6 * 640)

    def test_channel_close_answers_pending_and_logs_length(self):
        self.h.request(1, hbaudio.OPEN, audio_open(rate=22050, ch=2))
        for i in range(10):
            self.h.request(10 + i, hbaudio.WRITE, b'\0' * 8192)
        self.h.close()
        self.assertIn(hbaudio.KErrCancel, [r[1] for r in self.ch.replies])
        self.assertTrue(any('op=close' in l and 'play-' in l for l in self.ctx.lines), self.ctx.lines)

    def test_reopen_closes_previous_stream(self):
        self.h.request(1, hbaudio.OPEN, audio_open(rate=8000))
        self.h.request(2, hbaudio.WRITE, b'\0\0' * 10)
        self.h.request(3, hbaudio.OPEN, audio_open(rate=48000, ch=2))
        self.h.request(4, hbaudio.WRITE, b'\0\0\0\0' * 10)
        self.assertEqual(self.wav(0)[:2], (8000, 1))
        self.assertEqual(self.wav(1)[:2], (48000, 2))

    def test_record_sine_paced_by_period(self):
        self.h.request(1, hbaudio.OPEN, audio_open(d=1, rate=8000, period=640))
        self.assertIsNone(self.h.request(2, hbaudio.READ, struct.pack('<I', 640)))
        self.ctx.advance(0.039)
        self.assertEqual(self.ch.replies, [], 'one period (40 ms) is not there yet')
        self.ctx.advance(0.002)
        st, data = self.ch.replies[0][1:]
        self.assertEqual((st, len(data)), (0, 640))
        samples = struct.unpack('<320h', data)
        sine = hbaudio.Sine(8000, 1)
        self.assertEqual(list(samples[:16]), [sine.sample(i) for i in range(16)])
        self.assertEqual(max(samples), 8192, '1 kHz at 1/4 full scale')
        self.assertEqual(self.h.request(3, hbaudio.WRITE, b'\0\0')[0], hbaudio.KErrArgument, 'no WRITE on a record stream')
        self.assertEqual(self.h.request(4, hbaudio.DRAIN, b''), (0, b''), 'record drain: at once')

    def test_record_overrun_counted(self):
        self.h.request(1, hbaudio.OPEN, audio_open(d=1, rate=8000, period=640))
        self.ctx.advance(1)                               # 1 s produced, 200 ms kept
        self.h.request(2, hbaudio.READ, struct.pack('<I', 8192))
        st, data = self.ch.replies[0][1:]
        self.assertEqual(len(data), 1600 * 2)
        self.assertEqual(struct.unpack('<QII', self.h.request(3, hbaudio.POSITION, b'')[1])[1], 1)

    def test_record_from_wav_file_converted_and_looped(self):
        src = os.path.join(self.dir, 'src.raw.wav')
        with open(src, 'wb') as f:
            f.write(hbaudio.wav_header(8000, 2, 3) + struct.pack('<6h', 1, -1, 2, -2, 3, -3))
        self.ctx.env['HOSTBRIDGE_AUDIO_RECORD'] = src
        self.h.request(1, hbaudio.OPEN, audio_open(d=1, rate=8000, period=0))
        self.ctx.advance(0.001)
        self.h.request(2, hbaudio.READ, struct.pack('<I', 10))
        self.assertEqual(struct.unpack('<5h', self.ch.replies[0][2]), (1, 2, 3, 1, 2), 'left channel, looped')

    def test_record_pause_holds_read(self):
        self.h.request(1, hbaudio.OPEN, audio_open(d=1, rate=8000, period=640))
        self.h.request(2, hbaudio.PAUSE, b'')
        self.h.request(3, hbaudio.READ, struct.pack('<I', 640))
        self.ctx.advance(1)
        self.assertEqual(len(self.ch.replies), 0)
        self.h.request(4, hbaudio.RESUME, b'')
        self.ctx.advance(0.05)
        self.assertEqual(self.ch.replies[-1][:2], (3, 0))

    def test_planar_s24_play_becomes_s16_interleaved(self):
        # the 808's audio engine writes its 48 kHz stereo device link as 24-bit samples in 32-bit words, in chunks of
        # 240 left then 240 right samples (docs/hostbridge/audio.md "The aamdaif seam")
        self.h.request(1, hbaudio.OPEN, audio_open(rate=48000, ch=2, fmt=2, period=1920 * 4, chunk=240))
        left = [i * 256 for i in range(240)]
        right = [-i * 256 for i in range(240)]
        block = struct.pack('<480i', *(left + right))
        self.h.request(2, hbaudio.WRITE, block + block[:100])            # one block and a piece of the next
        rate, chans, data = self.wav()
        self.assertEqual((rate, chans, len(data)), (48000, 2, 240 * 4), 'whole blocks only; the piece waits')
        v = struct.unpack('<480h', data)
        self.assertEqual(v[:6], (0, 0, 1, -1, 2, -2))
        self.h.request(3, hbaudio.WRITE, block[100:])
        self.assertEqual(len(self.wav()[2]), 2 * 240 * 4)

    def test_planar_s24_record_from_s16(self):
        self.h.request(1, hbaudio.OPEN, audio_open(d=1, rate=48000, ch=2, fmt=2, period=1920, chunk=240))
        self.ctx.advance(0.006)
        self.h.request(2, hbaudio.READ, struct.pack('<I', 1920 + 100))
        st, data = self.ch.replies[0][1:]
        self.assertEqual((st, len(data)), (0, 1920), 'one whole planar block (240 frames)')
        v = struct.unpack('<480i', data)
        sine = hbaudio.Sine(48000, 2)
        self.assertEqual(v[1] >> 8, sine.sample(1), 'left chunk first, 24 bits in 32')
        self.assertEqual(v[241] >> 8, sine.sample(1), 'then the right chunk')

    def test_guest_format_roundtrip(self):
        g = hbaudio.GuestFormat(hbaudio.S24_32, 2, 4)
        s16 = struct.pack('<16h', *range(-8, 8))
        self.assertEqual(g.to_s16(g.from_s16(s16)), s16)
        self.assertEqual(hbaudio.GuestFormat(hbaudio.S16_LE, 2, 0).to_s16(s16), s16, 'S16 interleaved: as is')

    def test_set_route_recorded(self):
        # layout from the audio-route-ads research (src/recovered/audiodevicecontrolplugin/README.md)
        p = struct.pack('<IBB', 7, 1, 0) + b'Speaker'.ljust(30, b'\0')
        self.assertEqual(self.h.request(1, hbaudio.SET_ROUTE, p), (0, b''))
        r = self.ctx.records[-1]
        self.assertEqual((r['device'], r['on'], r['output'], r['name']), (7, 1, 'speaker', 'Speaker'))
        self.assertEqual(self.h.request(1, hbaudio.SET_ROUTE, b'\0')[0], hbaudio.KErrArgument)

    def test_volume_recorded(self):
        self.assertEqual(self.h.request(1, hbaudio.SET_VOLUME, struct.pack('<I', 0x8000)), (0, b''))
        self.assertEqual(self.ctx.records[-1]['value'], 0x8000)
        self.assertEqual(self.h.request(1, hbaudio.SET_VOLUME, b'')[0], hbaudio.KErrArgument)


class FakeAlsa:
    """AlsaLib's interface over a scripted device (tests of real mode without a sound card)"""
    def __init__(self, avail=4000, open_err=0):
        self.open_err, self.avail_v, self.written, self.calls, self.state_v = open_err, avail, b'', [], 2
        self.write_err, self.delay_v = [], 0

    def strerror(self, e):
        return 'err %d' % e

    def open(self, name, capture, rate, ch, latency_us):
        self.calls.append(('open', name, capture, rate, ch, latency_us))
        if self.open_err:
            raise hbaudio.AlsaError(self.open_err, 'snd_pcm_open')
        return 'h'

    def close(self, h):
        self.calls.append(('close',))

    def avail(self, h):
        return self.avail_v

    def delay(self, h):
        return self.delay_v

    def writei(self, h, data, frames):
        if self.write_err:
            return self.write_err.pop(0)
        n = min(frames, self.avail_v)
        self.written += data[:n * 2]
        self.avail_v -= n
        self.delay_v += n
        return n

    def readi(self, h, frames, fsize):
        n = min(frames, self.avail_v)
        self.avail_v -= n
        return n, b'\x11\x22' * n

    def state(self, h):
        return self.state_v

    def call(self, fn, h, *a):
        self.calls.append((fn,) + a)
        if fn == 'start':
            self.state_v = 3
        return 0


class AudioServiceReal(unittest.TestCase):
    def handler(self, alsa, env=None):
        self.ctx = AudioCtx('real', env or {}, alsa)
        self.ch = AudioCh()
        return hbaudio.create(self.ctx, self.ch)

    def test_pcm_name_from_host_profile(self):
        a = FakeAlsa()
        self.handler(a, {'HOST_ALSA_CARD': 'sdm670'}).request(1, hbaudio.OPEN, audio_open())
        self.assertEqual(a.calls[0][1], 'plughw:CARD=sdm670')
        a = FakeAlsa()
        self.handler(a, {'HOST_ALSA_CARD': 'sdm670', 'HOST_ALSA_PCM': 'hw:0,1',
                         'HOST_AUDIO_LATENCY_MS': '50'}).request(1, hbaudio.OPEN, audio_open())
        self.assertEqual((a.calls[0][1], a.calls[0][5]), ('hw:0,1', 50000))
        a = FakeAlsa()
        self.handler(a).request(1, hbaudio.OPEN, audio_open())
        self.assertEqual(a.calls[0][1], 'default')

    def test_open_errors_mapped(self):
        for err, st in ((-16, hbaudio.KErrInUse), (-22, hbaudio.KErrNotSupported), (-19, hbaudio.KErrNotReady)):
            h = self.handler(FakeAlsa(open_err=err))
            self.assertEqual(h.request(1, hbaudio.OPEN, audio_open())[0], st, 'errno %d' % err)

    def test_write_waits_for_room(self):
        a = FakeAlsa(avail=500)
        h = self.handler(a)
        h.request(1, hbaudio.OPEN, audio_open(rate=8000))
        self.assertIsNone(h.request(2, hbaudio.WRITE, b'\1\0' * 800))
        self.assertEqual(self.ch.replies, [], 'only 500 of 800 frames fit: no answer yet')
        self.assertEqual(len(a.written), 1000)
        a.avail_v = 1000
        self.ctx.advance(0.1)
        self.assertEqual(self.ch.replies[0][:2], (2, 0))
        self.assertEqual(len(a.written), 1600)

    def test_xrun_recovered_and_counted(self):
        a = FakeAlsa()
        a.write_err = [-32]
        h = self.handler(a)
        h.request(1, hbaudio.OPEN, audio_open(rate=8000))
        h.request(2, hbaudio.WRITE, b'\0\0' * 100)
        self.assertEqual(self.ch.replies[0][:2], (2, 0))
        self.assertIn(('recover', -32, 1), a.calls)
        self.assertEqual(struct.unpack('<II', self.ch.replies[0][2])[1], 1)

    def test_device_lost_fails_pending_and_notifies(self):
        a = FakeAlsa(avail=0)
        h = self.handler(a)
        h.request(1, hbaudio.OPEN, audio_open(rate=8000))
        h.request(2, hbaudio.WRITE, b'\0\0' * 100)
        a.avail_v = -19                                   # ENODEV
        self.ctx.advance(0.1)
        self.assertEqual(self.ch.replies[-1][:2], (2, hbaudio.KErrDied))
        self.assertEqual(self.ch.notes[0][0], hbaudio.N_LOST)
        self.assertEqual(h.request(3, hbaudio.WRITE, b'\0\0')[0], hbaudio.KErrNotReady, 'the stream is gone')

    def test_drain_starts_short_sound(self):
        a = FakeAlsa()
        h = self.handler(a)
        h.request(1, hbaudio.OPEN, audio_open(rate=8000))
        h.request(2, hbaudio.WRITE, b'\0\0' * 80)        # below the start threshold: still PREPARED
        self.assertIsNone(h.request(3, hbaudio.DRAIN, b''))
        self.assertIn(('start',), a.calls, 'drain starts a PCM that never reached its threshold')
        a.delay_v, a.state_v = 0, 1
        self.ctx.advance(0.1)
        self.assertEqual(self.ch.replies[-1][:2], (3, 0))

    def test_record_reads_available(self):
        a = FakeAlsa(avail=100)
        h = self.handler(a)
        h.request(1, hbaudio.OPEN, audio_open(d=1, rate=8000, period=320))
        self.assertIn(('start',), a.calls, 'capture starts at open')
        h.request(2, hbaudio.READ, struct.pack('<I', 320))
        self.assertEqual(self.ch.replies, [], '100 of 160 frames')
        a.avail_v = 400
        self.ctx.advance(0.05)
        self.assertEqual(len(self.ch.replies[0][2]), 320)


class AudioDaemon(unittest.TestCase):
    """the daemon as a process: the `audio` service in fake mode writes <socket dir>/audio/play-NNN.wav"""
    setUp, tearDown, start, connect = Daemon.setUp, Daemon.tearDown, Daemon.start, Daemon.connect
    send, recv, open = Daemon.send, Daemon.recv, Daemon.open

    def test_play_roundtrip_to_wav(self):
        self.assertEqual(self.open(1, b'audio'), 0)
        self.send(hb.Msg(hb.REQUEST, 1, 5, hbaudio.OPEN, payload=audio_open(rate=8000)))
        self.assertEqual(self.recv().status, 0)
        self.send(hb.Msg(hb.REQUEST, 1, 6, hbaudio.WRITE, payload=b'\x05\x00' * 4000))    # 8000 bytes: 0.5 s
        r = self.recv()
        self.assertEqual((r.id, r.status), (6, 0))
        self.send(hb.Msg(hb.REQUEST, 1, 7, hbaudio.DRAIN))
        r = self.recv(timeout=3)
        self.assertEqual((r.id, r.status), (7, 0))
        self.send(hb.Msg(hb.CLOSE, 1, 0))
        rate, chans, data = hbaudio.read_wav(os.path.join(self.dir, 'audio', 'play-001.wav'))
        self.assertEqual((rate, chans, len(data)), (8000, 1, 8000))


import net as hbnet  # noqa: E402


def net_open(name=b'Int_47'):
    return struct.pack('<H', len(name)) + name


class NetCh:
    def __init__(self):
        self.replies, self.notes = [], []

    def reply(self, id, status, data=b''):
        self.replies.append((id, status, data))

    def notify(self, op, status=0, data=b''):
        self.notes.append((op, status, data))


class NetCtx:
    def __init__(self, mode='fake', d=None, env=None):
        self.mode, self.lines = mode, []
        self.path = os.path.join(d or tempfile.mkdtemp(prefix='hbnet'), 'hb.sock')
        self.env = dict(env or {'HOSTBRIDGE_NET_LOOP': os.path.join(os.path.dirname(self.path), 'loop.sock')})

    def log(self, t):
        self.lines.append(t)


class NetPackets(unittest.TestCase):
    """tools/hostbridge/services/net.py: the packet helpers"""

    def test_echo_reply(self):
        req = hbnet.icmp_echo('10.0.2.15', '10.0.2.2', ident=7, seq=3, data=b'abc')
        r = hbnet.echo_reply(req)
        self.assertEqual(r[12:16], req[16:20], 'source = the request\'s destination')
        self.assertEqual(r[16:20], req[12:16])
        self.assertEqual(hbnet.csum(r[:20]), 0, 'IP header checksum valid')
        self.assertEqual(hbnet.csum(r[20:]), 0, 'ICMP checksum valid')
        self.assertEqual((r[20], r[24:28], r[28:]), (0, req[24:28], b'abc'), 'type 0, same id/seq/data')

    def test_not_answered(self):
        req = hbnet.icmp_echo('10.0.2.15', '10.0.2.2')
        self.assertIsNone(hbnet.echo_reply(hbnet.echo_reply(req)), 'an echo reply is not answered')
        self.assertIsNone(hbnet.echo_reply(hbnet.ip4('10.0.2.15', '1.1.1.1', 17, b'\0' * 12)), 'UDP')
        frag = bytearray(req)
        frag[6] = 0x20                                  # more fragments
        self.assertIsNone(hbnet.echo_reply(bytes(frag)))
        self.assertIsNone(hbnet.echo_reply(b'\x60' + req[1:]), 'IPv6 nibble')
        self.assertIsNone(hbnet.echo_reply(req[:20]), 'runt')

    def test_batch_fits_payload(self):
        q = [bytes([i]) * 1500 for i in range(8)]
        b = hbnet.pack_batch(q)
        self.assertLessEqual(len(b), hbnet.MAX_PAYLOAD)
        got = hbnet.unpack_batch(b)
        self.assertEqual((len(got), len(q)), (5, 3), '5 MTU-sized packets per 8 KB reply, the rest stays queued')
        self.assertEqual(got[4], bytes([4]) * 1500)
        self.assertEqual(len(hbnet.unpack_batch(hbnet.pack_batch([b'x' * 9000]))[0]), 9000, 'one always goes')

    def test_config_layout(self):
        c = hbnet.pack_config('10.0.2.15', '10.0.2.3', '', 1500)
        self.assertEqual(c, bytes([10, 0, 2, 15, 10, 0, 2, 3, 0, 0, 0, 0]) + b'\xdc\x05' + b'\0' * 8)


class NetService(unittest.TestCase):
    """the `net` service in process (fake mode, no selector: the loop socket is not polled)"""

    def setUp(self):
        self.ctx, self.ch = NetCtx(), NetCh()
        self.h = hbnet.create(self.ctx, self.ch)

    def tearDown(self):
        self.h.close()

    def up(self):
        st, data = self.h.request(1, hbnet.OP_OPEN, net_open())
        self.assertEqual((st, data), (0, struct.pack('<H', 1500)))

    def test_before_open_not_ready(self):
        self.assertEqual(self.h.request(2, hbnet.OP_RECV, b'')[0], hb.KErrNotReady)
        self.assertEqual(self.h.request(3, hbnet.OP_TX, b'\x45' * 20)[0], hb.KErrNotReady,
                         'not ready = the BCA opens again (a restarted daemon)')

    def test_icmp_echo(self):
        self.up()
        self.assertIsNone(self.h.request(2, hbnet.OP_RECV, b''), 'RECV waits')
        req = hbnet.icmp_echo('10.0.2.15', '10.0.2.2', seq=9)
        self.assertEqual(self.h.request(3, hbnet.OP_TX, req), (0, b''))
        self.assertEqual(len(self.ch.replies), 1)
        rid, st, data = self.ch.replies[0]
        self.assertEqual((rid, st), (2, 0))
        self.assertEqual(hbnet.unpack_batch(data), [hbnet.echo_reply(req)])
        self.assertEqual(self.h.stats['echo'], 1)

    def test_batching(self):
        self.up()
        reqs = [hbnet.icmp_echo('10.0.2.15', '8.8.8.8', seq=i) for i in range(10)]
        for i, r in enumerate(reqs):
            self.h.request(10 + i, hbnet.OP_TX, r)
        self.assertEqual(self.ch.replies, [], 'nothing pushed without a RECV')
        self.assertIsNone(self.h.request(2, hbnet.OP_RECV, b''))
        self.assertEqual(len(self.ch.replies), 1, 'ten packets, one reply')
        got = hbnet.unpack_batch(self.ch.replies[0][2])
        self.assertEqual(got, [hbnet.echo_reply(r) for r in reqs], 'all ten in order')

    def test_second_recv_in_use(self):
        self.up()
        self.assertIsNone(self.h.request(2, hbnet.OP_RECV, b''))
        self.assertEqual(self.h.request(3, hbnet.OP_RECV, b'')[0], hbnet.KErrInUse)

    def test_queue_drops_oldest(self):
        self.up()
        for i in range(hbnet.QUEUE_MAX + 44):
            self.h.to_guest(hbnet.icmp_echo('8.8.8.8', '10.0.2.15', seq=i, reply=True))
        self.assertEqual((len(self.h.queue), self.h.stats['lost']), (hbnet.QUEUE_MAX, 44))
        self.assertEqual(struct.unpack_from('!H', self.h.queue[0], 26)[0], 44, 'the oldest went')

    def test_down(self):
        self.up()
        self.assertIsNone(self.h.request(2, hbnet.OP_RECV, b''))
        self.h.to_guest(b'')                            # nothing
        self.h.link_down(-36)
        self.assertEqual(self.ch.notes, [(hbnet.NOTE_DOWN, 0, struct.pack('<i', -36))])
        self.assertEqual(self.ch.replies, [(2, hbnet.KErrDisconnected, b'')], 'the pending RECV fails')
        self.assertEqual(self.h.request(3, hbnet.OP_RECV, b'')[0], hbnet.KErrDisconnected)
        self.assertEqual(self.h.request(4, hbnet.OP_TX, b'\x45' * 20)[0], hbnet.KErrDisconnected)
        self.h.link_down(-36)
        self.assertEqual(len(self.ch.notes), 1, 'DOWN once')
        self.up()                                       # a new OPEN brings it back
        self.assertIsNone(self.h.request(5, hbnet.OP_RECV, b''))

    def test_close_and_cancel(self):
        self.up()
        self.assertIsNone(self.h.request(2, hbnet.OP_RECV, b''))
        self.h.cancel(2)
        self.h.request(3, hbnet.OP_TX, hbnet.icmp_echo('10.0.2.15', '10.0.2.2'))
        self.assertEqual(self.ch.replies, [], 'a cancelled RECV is never answered')
        self.assertIsNone(self.h.request(4, hbnet.OP_RECV, b''), 'the queued reply waits for the next RECV...')
        self.assertEqual(self.ch.replies[0][:2], (4, 0), '...and goes at once')
        self.assertIsNone(self.h.request(5, hbnet.OP_RECV, b''))
        self.assertEqual(self.h.request(6, hbnet.OP_CLOSE, b''), (0, b''))
        self.assertEqual(self.ch.replies[1], (5, hbnet.KErrCancel, b''))
        self.assertEqual(self.h.request(7, hbnet.OP_RECV, b'')[0], hb.KErrNotReady, 'closed: open again first')

    def test_oversize_and_empty_tx_dropped_ok(self):
        self.up()
        self.assertEqual(self.h.request(2, hbnet.OP_TX, b'\x45' * 1501), (0, b''))
        self.assertEqual(self.h.request(3, hbnet.OP_TX, b''), (0, b''))
        self.assertEqual(self.h.stats['dropped'], 2)

    def test_config(self):
        st, data = self.h.request(2, hbnet.OP_CONFIG, b'')
        self.assertEqual((st, data[:8], data[12:14]), (0, bytes([10, 0, 2, 15, 10, 0, 2, 3]), b'\xdc\x05'))
        self.assertEqual(self.h.request(3, 99, b'')[0], hb.KErrNotSupported)

    def test_real_without_tun(self):
        h = hbnet.create(NetCtx('real', env={'X': '1'}), NetCh())
        self.assertEqual(h.request(1, hbnet.OP_OPEN, net_open())[0], hb.KErrNotFound)
        h2 = hbnet.create(NetCtx('real', env={'HOSTBRIDGE_NET_TUN': 'nosuch-qtun'}), NetCh())
        self.assertEqual(h2.request(1, hbnet.OP_OPEN, net_open())[0], hb.KErrNotFound, 'no permission / no TUN')


class NetDaemon(unittest.TestCase):
    """the daemon as a process: `net` in fake mode, ping, the loop socket (<socket dir>/net-loop.sock), DOWN, restart"""
    setUp, tearDown, start, connect = Daemon.setUp, Daemon.tearDown, Daemon.start, Daemon.connect
    send, recv, open, none_within = Daemon.send, Daemon.recv, Daemon.open, Daemon.none_within

    def link(self, ch=1, id=10):
        self.send(hb.Msg(hb.REQUEST, ch, id, hbnet.OP_OPEN, payload=net_open()))
        r = self.recv()
        self.assertEqual((r.id, r.status, r.payload), (id, 0, b'\xdc\x05'))

    def peer(self):
        p = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        p.bind(os.path.join(self.dir, 'peer.sock'))
        p.settimeout(2)
        p.sendto(b'HELLO', os.path.join(self.dir, 'net-loop.sock'))
        return p

    def test_ping(self):
        self.assertEqual(self.open(1, b'net'), 0)
        self.link()
        req = hbnet.icmp_echo('10.0.2.15', '10.0.2.2', seq=5)
        self.send(hb.Msg(hb.REQUEST, 1, 11, hbnet.OP_RECV))
        self.send(hb.Msg(hb.REQUEST, 1, 12, hbnet.OP_TX, payload=req))
        a, b = self.recv(), self.recv()
        byid = {a.id: a, b.id: b}
        self.assertEqual(byid[12].status, 0)
        self.assertEqual(hbnet.unpack_batch(byid[11].payload), [hbnet.echo_reply(req)])

    def test_loop_socket_both_ways_and_down(self):
        self.open(1, b'net')
        self.link()
        p = self.peer()
        time.sleep(0.05)
        udp = hbnet.ip4('10.0.2.15', '10.0.2.2', 17, struct.pack('!HHHH', 5000, 7, 12, 0) + b'hiya')
        self.send(hb.Msg(hb.REQUEST, 1, 11, hbnet.OP_TX, payload=udp))
        self.assertEqual(self.recv().status, 0)
        self.assertEqual(p.recv(2000), udp, 'a non-echo packet goes to the loop peer')
        back = hbnet.ip4('10.0.2.2', '10.0.2.15', 17, struct.pack('!HHHH', 7, 5000, 12, 0) + b'back')
        for _ in range(3):
            p.sendto(back, os.path.join(self.dir, 'net-loop.sock'))
        time.sleep(0.1)
        self.send(hb.Msg(hb.REQUEST, 1, 12, hbnet.OP_RECV))
        r = self.recv()
        self.assertEqual(hbnet.unpack_batch(r.payload), [back] * 3, 'the peer\'s packets batched into one reply')
        self.send(hb.Msg(hb.REQUEST, 1, 13, hbnet.OP_RECV))
        p.sendto(b'DOWN' + struct.pack('<i', -36), os.path.join(self.dir, 'net-loop.sock'))
        n, r = self.recv(), self.recv()
        self.assertEqual((n.type, n.op, n.payload), (hb.NOTIFY, hbnet.NOTE_DOWN, struct.pack('<i', -36)))
        self.assertEqual((r.id, r.status), (13, hbnet.KErrDisconnected))
        p.close()

    def test_restart(self):
        self.open(1, b'net')
        self.link()
        self.proc.kill()
        self.proc.wait()
        self.dev.settimeout(1)
        self.assertEqual(self.dev.recv(100), b'')
        self.dev.close()
        self.start()
        self.assertEqual(self.open(1, b'net'), 0, 'the LDD re-opens the channel at HOSTUP')
        self.send(hb.Msg(hb.REQUEST, 1, 11, hbnet.OP_RECV))
        self.assertEqual(self.recv().status, hb.KErrNotReady, 'the new daemon knows no link: the BCA opens again')
        self.link(id=12)
        self.send(hb.Msg(hb.REQUEST, 1, 13, hbnet.OP_TX, payload=hbnet.icmp_echo('10.0.2.15', '10.0.2.2')))
        self.send(hb.Msg(hb.REQUEST, 1, 14, hbnet.OP_RECV))
        got = {m.id: m for m in (self.recv(), self.recv())}
        self.assertEqual(len(hbnet.unpack_batch(got[14].payload)), 1, 'ping works after the restart')


BCAMAP_DRIVER = r"""
#include <stdio.h>
#include "hbbcamap.h"
using namespace HbBca;
int main() {
    unsigned char b[64];
    const u16 name[] = { 'I', 'n', 't', '_', '4', '7', 0x416 };
    int n = PackOpen(b, name, 7);
    printf("open %d %d %c%c %d\n", n, b[0] | (b[1] << 8), b[2], b[7], b[8]);
    const u8 m1[] = { 0xdc, 0x05 }, m2[] = { 0x10, 0x00 }, m3[] = { 5 };
    printf("mtu %d %d %d\n", OpenMtu(m1, 2), OpenMtu(m2, 2), OpenMtu(m3, 1));
    const u8 batch[] = { 3, 0, 2, 0, 0x45, 1, 0, 0, 3, 0, 9, 8, 7 };
    TBatch t; const u8* p = 0;
    int c = BatchStart(t, batch, sizeof batch);
    int l1 = BatchNext(t, &p); int f1 = p[0];
    int l2 = BatchNext(t, &p);
    int l3 = BatchNext(t, &p); int f3 = p[2];
    printf("batch %d %d %x %d %d %d %d\n", c, l1, f1, l2, l3, f3, BatchNext(t, &p));
    printf("bad %d %d %d %d\n", BatchStart(t, batch, sizeof batch - 1), BatchStart(t, batch, 1),
           BatchStart(t, (const u8*)"\x01\x00\x05\x00\x01", 5), BatchStart(t, (const u8*)"\x00\x00\x07", 3));
    printf("empty %d %d\n", BatchStart(t, (const u8*)"\x00\x00", 2), BatchNext(t, &p));
    printf("action %d %d %d %d %d\n", RecvAction(0), RecvAction(-3), RecvAction(-36), RecvAction(-18), RecvAction(-8));
    return 0;
}
"""
HBBCA = os.path.join(ROOT, 'src/adaptation/hbbca')


class NetBca(unittest.TestCase):
    """our bcatoisc.dll (src/adaptation/hbbca): the payload code (hbbcamap.h, compiled for the host) and the built DLL"""

    def test_map(self):
        with tempfile.TemporaryDirectory() as d:
            src, exe = os.path.join(d, 't.cpp'), os.path.join(d, 't')
            open(src, 'w').write(BCAMAP_DRIVER)
            subprocess.run(['c++', '-Wall', '-Werror', '-I', os.path.join(HBBCA, 'inc'), src, '-o', exe], check=True)
            out = dict(l.split(' ', 1) for l in subprocess.run([exe], capture_output=True, text=True,
                                                               check=True).stdout.splitlines())
        self.assertEqual(out['open'], '9 7 I7 63', 'u16 length + bytes; a non-ASCII unit becomes ?')
        self.assertEqual(out['mtu'], '1500 1500 1500', 'the reply\'s MTU; nonsense or short: 1500')
        self.assertEqual(out['batch'], '3 2 45 0 3 7 -1', 'three packets (one empty), then used up')
        self.assertEqual(out['bad'], '-1 -1 -1 -1', 'cut short, no count, a length past the end, bytes left over')
        self.assertEqual(out['empty'], '0 -1')
        self.assertEqual(out['action'], '0 3 2 1 1', 'deliver, ignore a cancel, DOWN, re-open on anything else')

    def test_dll_exports_ordinal_1_and_no_pure_virtual_calls(self):
        """the built DLL: ordinal 1 is NewBcaFactoryL (rawip looks it up by number), no writable data, and no direct
        __cxa_pure_virtual call (the hbclock trap: interface classes in an anonymous namespace)"""
        elf = os.path.join(ROOT, 'build/adaptation/hbbca/obj/bcatoisc.elf')
        gcc = os.path.expanduser(os.environ.get('GCC14', '~/gcc-builds/gcc-14.2.0')) + '/bin/arm-none-symbianelf-'
        if not os.path.exists(gcc + 'objdump'):
            self.skipTest('GCC 14 symbianelf not installed')
        if not os.path.exists(elf) or os.path.getmtime(elf) < os.path.getmtime(os.path.join(HBBCA, 'src/hbbca.cpp')):
            r = subprocess.run([os.path.join(HBBCA, 'build.sh')], capture_output=True, text=True)
            if r.returncode:
                self.skipTest('DLL does not build here: ' + (r.stdout + r.stderr)[-300:])
        dis = subprocess.run([gcc + 'objdump', '-d', elf], capture_output=True, text=True, check=True).stdout
        self.assertNotRegex(dis, r'\bbl\s+\w+ <__cxa_pure_virtual@plt>')
        dso = subprocess.run([gcc + 'nm', '-D', os.path.join(ROOT, 'build/adaptation/hbbca/obj/bcatoisc.dso')],
                             capture_output=True, text=True).stdout
        self.assertIn('_Z14NewBcaFactoryLv', dso)


CLOCKMAP_DRIVER = r"""
#include <stdio.h>
#include <string.h>
#include "hbclockmap.h"
using namespace HbClock;
static void civ(const char* tag, u64 ns) {
    TCivil c = Civil(ns);
    printf("%s %04d-%02d-%02d %02d:%02d:%02d.%06d\n", tag, c.iYear, c.iMonth, c.iDay, c.iHour, c.iMinute, c.iSecond, c.iMicro);
}
int main() {
    civ("epoch", 0);
    civ("leap", 951782400ULL * 1000000000ULL + 123456789ULL);       /* 2000-02-29 00:00:00.123456 */
    civ("now", 1796005104ULL * 1000000000ULL);
    civ("y2100", 4107542399ULL * 1000000000ULL);                    /* 2100-02-28 23:59:59 (not a leap year) */
    unsigned char m[KMaxTime + 8];
    memset(m, 0, sizeof m);
    u64 real = 1796005104905721000ULL; int off = 7200, dst = 3600; unsigned fl = 3;
    for (int i = 0; i < 8; ++i) m[i] = (unsigned char)(real >> (8 * i));
    for (int i = 0; i < 4; ++i) { m[16 + i] = (unsigned char)(off >> (8 * i)); m[20 + i] = (unsigned char)(dst >> (8 * i)); m[24 + i] = (unsigned char)(fl >> (8 * i)); }
    m[28] = 13; memcpy(m + 29, "Europe/Berlin", 13);
    TTimeMsg t;
    int r = Parse(m, 29 + 13, t);
    printf("parse %d %llu %d %d %u %s\n", r, (unsigned long long)t.iRealtimeNs, t.iOffsetS, t.iDstS, t.iFlags, t.iName);
    printf("short %d %d\n", Parse(m, 28, t), Parse(m, 29 + 12, t));
    m[28] = 65; printf("longname %d\n", Parse(m, sizeof m, t)); m[28] = 13;
    Parse(m, 42, t);
    printf("zone %d %d byname %d %d\n", ZoneMinutes(t, false), DstMinutes(t, false), ZoneMinutes(t, true), DstMinutes(t, true));
    t.iOffsetS = -12600; t.iDstS = 0; printf("west %d\n", ZoneMinutes(t, false));     /* Newfoundland standard -3:30 */
    t.iFlags = KFlagZone; printf("usable-unsynced %d\n", (int)Usable(t));
    t.iFlags = KFlagSynced; printf("usable %d\n", (int)Usable(t));
    t.iRealtimeNs = 0; printf("usable-1970 %d\n", (int)Usable(t));
    return 0;
}
"""
HBCLOCK = os.path.join(ROOT, 'src/adaptation/hbclock')


class ClockPlugin(unittest.TestCase):
    """our clocknitzplugin.dll (src/adaptation/hbclock): the payload mapping (hbclockmap.h, compiled for the host)
    and a check of the built plug-in"""

    def test_mapping(self):
        with tempfile.TemporaryDirectory() as d:
            src, exe = os.path.join(d, 't.cpp'), os.path.join(d, 't')
            open(src, 'w').write(CLOCKMAP_DRIVER)
            subprocess.run(['c++', '-Wall', '-Werror', '-I', os.path.join(HBCLOCK, 'inc'), src, '-o', exe], check=True)
            out = dict(l.split(' ', 1) for l in subprocess.run([exe], capture_output=True, text=True,
                                                               check=True).stdout.splitlines())
        self.assertEqual(out['epoch'], '1970-01-01 00:00:00.000000')
        self.assertEqual(out['leap'], '2000-02-29 00:00:00.123456', 'leap day; microseconds kept, ns dropped')
        self.assertEqual(out['now'], '2026-11-30 02:18:24.000000')
        self.assertEqual(out['y2100'], '2100-02-28 23:59:59.000000')
        self.assertEqual(out['parse'], '0 1796005104905721000 7200 3600 3 Europe/Berlin')
        self.assertEqual(out['short'], '-1 -1', 'shorter than the header / than its name')
        self.assertEqual(out['longname'], '-2', 'a name over 64 bytes is refused')
        self.assertEqual(out['zone'], '60 60 byname -1 -1',
                         'zone = standard offset (DST out), as the NITZ plug-in; -1/-1 once the zone was set by name')
        self.assertEqual(out['west'], '-210', 'west of UTC, half-hour zone')
        self.assertEqual(out['usable-unsynced'], '0', 'an unsynchronised host clock is not passed on')
        self.assertEqual(out['usable'], '1')
        self.assertEqual(out['usable-1970'], '0', 'a time before 2000 is not passed on')

    def test_observer_call_not_devirtualised(self):
        """regression (2026-11-30): with the plug-in interface classes in an anonymous namespace GCC replaced the call
        of clockserver's observer by __cxa_pure_virtual: clockserver KERN-EXEC 3 at the first TIME"""
        elf = os.path.join(ROOT, 'build/adaptation/hbclock/obj/clocknitzplugin.elf')
        gcc = os.path.expanduser(os.environ.get('GCC14', '~/gcc-builds/gcc-14.2.0')) + '/bin/arm-none-symbianelf-'
        if not os.path.exists(gcc + 'objdump'):
            self.skipTest('GCC 14 symbianelf not installed')
        if not os.path.exists(elf) or os.path.getmtime(elf) < os.path.getmtime(os.path.join(HBCLOCK, 'src/hbclock.cpp')):
            r = subprocess.run([os.path.join(HBCLOCK, 'build.sh')], capture_output=True, text=True)
            if r.returncode:
                self.skipTest('plug-in does not build here: ' + (r.stdout + r.stderr)[-300:])
        dis = subprocess.run([gcc + 'objdump', '-d', elf], capture_output=True, text=True, check=True).stdout
        self.assertNotRegex(dis, r'\bbl\s+\w+ <__cxa_pure_virtual@plt>', 'a direct call of __cxa_pure_virtual')


class ModemStateService(unittest.TestCase):
    """tools/hostbridge/services/modemstate.py in-process (H-modemstate, docs/hostbridge/modemstate.md): the state file
    format (shared with the modem core's sybmodem_radio_parse), set_fake/clear, the guest ops, the phone's radio requests
    (FILE.phone) applied by start(), ModemManager property mapping"""

    def setUp(self):
        import modemstate
        self.m = modemstate
        self.dir = tempfile.mkdtemp(prefix='hbms')
        self.ctx = FakeCtx('fake', self.dir)
        self.path = os.path.join(self.dir, 'modemstate')
        os.environ.pop('HOSTBRIDGE_MODEMSTATE', None)

    def test_path_next_to_socket(self):
        self.assertEqual(self.m.state_path(self.ctx), self.path)

    def test_parse(self):
        p = self.m.parse('# x\nsim = pin\nairplane=on;pin=2468\npuk=123456789\nbogus\n')
        self.assertEqual(p, {'sim': 2, 'airplane': 1, 'pin': '2468', 'puk': ''}, 'a 9-digit PUK is refused')
        self.assertEqual(self.m.parse('sim=present')['sim'], 1)
        self.assertEqual(self.m.parse('sim=maybe\nairplane=2'), {'sim': -1, 'airplane': -1, 'pin': '', 'puk': ''})

    def test_no_file_is_no_state(self):
        self.assertIsNone(self.m.read_state(self.path))
        h = self.m.create(self.ctx, FakeChannel())
        self.assertEqual(h.request(1, self.m.OP_GET, b''), (0, struct.pack('<bbH', -1, -1, 0)))
        self.m.start(self.ctx)
        self.ctx.fire()
        self.assertFalse(os.path.exists(self.path), 'fake mode never creates the file (the board config SIM stays)')

    def test_set_fake_keeps_other_keys_and_clear(self):
        self.m.set_fake(self.path, sim='pin', pin='2468')
        self.m.set_fake(self.path, airplane='1')
        self.assertEqual(open(self.path).read(), 'sim=pin\nairplane=1\npin=2468\n')
        with self.assertRaises(ValueError):
            self.m.set_fake(self.path, sim='gone')
        self.m.clear(self.path)
        self.assertIsNone(self.m.read_state(self.path))

    def test_notify_on_change(self):
        ch = FakeChannel()
        self.m.create(self.ctx, ch)
        self.ctx.fire()
        self.m.set_fake(self.path, sim='absent')
        self.ctx.fire()
        self.ctx.fire()
        self.assertEqual([n[2] for n in ch.notes], [struct.pack('<bbH', -1, -1, 0), struct.pack('<bbH', 0, -1, 0)],
                         'first state after the open, then once per change')

    def test_verify_pin(self):
        h = self.m.create(self.ctx, FakeChannel())
        self.m.set_fake(self.path, sim='pin', pin='2468')
        self.assertEqual(h.request(1, self.m.OP_VERIFY_PIN, b'1111')[0], self.m.KErrAccessDenied)
        self.assertEqual(h.request(2, self.m.OP_VERIFY_PIN, b'2468')[0], 0)
        self.assertEqual(self.m.read_state(self.path)['sim'], 1, 'verified: present')
        self.assertEqual(h.request(3, self.m.OP_VERIFY_PIN, b'')[0], 0, 'nothing to verify on a ready card')

    def test_guest_airplane(self):
        h = self.m.create(self.ctx, FakeChannel())
        self.assertEqual(h.request(1, self.m.OP_AIRPLANE, b'\x01')[0], 0)
        self.assertEqual(self.m.read_state(self.path)['airplane'], 1)
        self.assertEqual(h.request(2, self.m.OP_AIRPLANE, b'')[0], self.m.KErrArgument)
        self.assertEqual(h.request(3, 99, b'')[0], self.m.KErrNotSupported)

    def test_phone_request_applied(self):
        """the modem core writes FILE.phone on MTC_STATE_REQ (15 01): offline -> airplane=1 in the state file"""
        self.m.set_fake(self.path, sim='present')
        self.m.start(self.ctx)
        self.ctx.fire()
        with open(self.path + '.phone', 'w') as f:
            f.write('airplane=1\n')
        os.utime(self.path + '.phone', ns=(1, 1))     # a new mtime even within the clock's resolution
        self.ctx.fire()
        self.assertEqual(self.m.read_state(self.path), {'sim': 1, 'airplane': 1, 'pin': '', 'puk': ''})
        self.assertTrue(any('the phone asks airplane 1' in ln for ln in self.ctx.lines))

    def test_mm_mapping(self):
        f = self.m.mm_from_props
        self.assertEqual(f({'Sim': '/', 'State': -1, 'StateFailedReason': 2, 'PowerState': 3})['sim'], 0)
        self.assertEqual(f({'Sim': '/org/freedesktop/ModemManager1/SIM/0', 'UnlockRequired': 2, 'State': 2,
                            'PowerState': 3}), {'sim': 2, 'airplane': 0, 'pin': '', 'puk': ''})
        self.assertEqual(f({'Sim': '/s', 'UnlockRequired': 4, 'State': 2, 'PowerState': 3})['sim'], 3)
        self.assertEqual(f({'Sim': '/s', 'UnlockRequired': 1, 'State': 8, 'PowerState': 3}),
                         {'sim': 1, 'airplane': 0, 'pin': '', 'puk': ''}, 'registered')
        self.assertEqual(f({'Sim': '/s', 'UnlockRequired': 1, 'State': 3, 'PowerState': 3})['airplane'], 1, 'disabled')
        self.assertEqual(f({'Sim': '/s', 'UnlockRequired': 1, 'State': 8, 'PowerState': 2})['airplane'], 1, 'low power')

    def test_real_mode_without_mm(self):
        ctx = FakeCtx('real', self.dir)
        old = os.environ.get('PATH')
        os.environ['PATH'] = self.dir                  # no busctl
        try:
            self.m.start(ctx)
            ctx.fire()
        finally:
            os.environ['PATH'] = old
        self.assertFalse(os.path.exists(self.path), 'no ModemManager: the file is left alone')
        self.assertTrue(any('todo' in ln for ln in ctx.lines))


def _test_modemstate_phone_request_without_channel(self):
    """the daemon process calls modemstate.start() (module start hook): the phone's request file is applied with no
    guest channel open"""
    p = os.path.join(self.dir, 'modemstate')
    with open(p + '.phone', 'w') as f:
        f.write('airplane=1\n')
    for _ in range(300):
        if os.path.exists(p):
            with open(p) as f:
                if 'airplane=1' in f.read():
                    break
        time.sleep(0.01)
    with open(p) as f:
        self.assertEqual(f.read(), 'airplane=1\n')
    with open(self.log) as f:
        self.assertIn('modemstate: the phone asks airplane 1', f.read())


Daemon.test_modemstate_phone_request_without_channel = _test_modemstate_phone_request_without_channel


# ---------------------------------------------------------------- location (H-location-hostbridge)

import math  # noqa: E402
import location as hbloc  # noqa: E402

NMEA_SAMPLE = [                     # two epochs of a receiver; checksums computed by nmea_line below
    'GPRMC,123519.00,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W',
    'GPGGA,123519.00,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,',
    'GPGSA,A,3,04,05,,09,12,,,24,,,,,2.5,1.3,2.1',
    'GPGSV,2,1,08,01,40,083,46,02,17,308,41,12,07,344,39,14,22,228,45',
    'GPGSV,2,2,08,04,10,111,30,05,50,200,44,09,60,010,47,24,05,090,20',
    'GPRMC,123520.00,A,4807.040,N,01131.010,E,022.4,084.4,230394,003.1,W',
    'GPGGA,123520.00,4807.040,N,01131.010,E,1,08,0.9,545.6,M,46.9,M,,',
]


def nmea_line(body):
    x = 0
    for c in body:
        x ^= ord(c)
    return '$%s*%02X' % (body, x)


class LocCtx(FakeCtx):
    pass


class LocationNmea(unittest.TestCase):
    """tools/hostbridge/services/location.py: NMEA 0183 to FIX (RMC, GGA, GSA, GSV, GST, GLL), checksums, hemispheres,
    empty fields, epoch grouping"""

    def test_checksum(self):
        self.assertEqual(hbloc.nmea_ok(nmea_line('GPGGA,1,2'))[:3], ['GPGGA', '1', '2'])
        bad = nmea_line('GPGGA,1,2')[:-2] + '00'
        self.assertIsNone(hbloc.nmea_ok(bad), 'a wrong checksum drops the sentence')
        self.assertEqual(hbloc.nmea_ok('$GPGGA,1,2')[0], 'GPGGA', 'no checksum: accepted')
        self.assertIsNone(hbloc.nmea_ok('garbage'))
        self.assertIsNone(hbloc.nmea_ok('$GPGGA*ZZ'), 'checksum not hex')

    def test_coords_hemispheres(self):
        self.assertAlmostEqual(hbloc.nmea_coord('4807.038', 'N'), 48.1173, places=4)
        self.assertAlmostEqual(hbloc.nmea_coord('3352.128', 'S'), -33.8688, places=4)
        self.assertAlmostEqual(hbloc.nmea_coord('15112.558', 'E'), 151.2093, places=4)
        self.assertAlmostEqual(hbloc.nmea_coord('07400.360', 'W'), -74.006, places=3)
        self.assertTrue(hbloc.nmea_coord('', 'N') != hbloc.nmea_coord('', 'N'), 'empty -> NaN')

    def test_time_and_date(self):
        self.assertEqual(hbloc.nmea_time('123519.50', '230394'), (764426119 * 10 ** 9) + 500000000)
        today = 1796005104 * 10 ** 9            # 2026-11-30
        t = hbloc.nmea_time('000001', None, today)
        self.assertEqual(time.gmtime(t // 10 ** 9)[:6], (2026, 11, 30, 0, 0, 1), 'no date: today\'s')
        self.assertIsNone(hbloc.nmea_time('xx'))

    def test_full_epoch(self):
        eps = hbloc.nmea_epochs([nmea_line(s) for s in NMEA_SAMPLE])
        self.assertEqual(len(eps), 2, 'a new RMC time starts the next epoch')
        f = eps[0]
        self.assertEqual(f['fix_type'], 3, 'GSA mode 3')
        self.assertAlmostEqual(f['lat'], 48.1173, places=4)
        self.assertAlmostEqual(f['lon'], 11.5167, places=4)
        self.assertAlmostEqual(f['alt'], 545.4, places=3)
        self.assertAlmostEqual(f['speed'], 22.4 * 0.514444, places=3, msg='knots to m/s')
        self.assertAlmostEqual(f['course'], 84.4, places=3)
        self.assertEqual((f['pdop'], f['hdop'], f['vdop']), (2.5, 1.3, 2.1), 'GSA DOPs win over GGA HDOP')
        self.assertAlmostEqual(f['h_acc'], 1.3 * hbloc.UERE_M, places=4, msg='no GST: HDOP x UERE')
        self.assertEqual(f['n_used'], 5)
        self.assertEqual(len(f['sats']), 8)
        self.assertEqual([s[0] for s in f['sats'] if s[4]], [4, 5, 9, 12, 24], 'used ones first')
        sat9 = [s for s in f['sats'] if s[0] == 9][0]
        self.assertEqual(sat9, (9, 10.0, 60.0, 47, True), 'GSV: azimuth, elevation, C/N0')
        self.assertEqual(time.gmtime(f['utc_ns'] // 10 ** 9)[:6], (1994, 3, 23, 12, 35, 19))
        self.assertGreater(eps[1]['lat'], f['lat'])

    def test_no_fix(self):
        eps = hbloc.nmea_epochs([nmea_line('GPRMC,123519,V,,,,,,,230394,,'), nmea_line('GPGGA,123519,,,,,0,00,,,M,,M,,')])
        self.assertEqual(len(eps), 1)
        self.assertEqual(eps[0]['fix_type'], 0, 'RMC V / GGA quality 0: no fix')

    def test_empty_fields_and_2d(self):
        f = hbloc.nmea_epochs([nmea_line('GPRMC,010203,A,0100.000,S,00200.000,W,,,010120,,'),
                               nmea_line('GPGSA,A,2,01,02,03,,,,,,,,,,3.0,2.0,')])[0]
        self.assertEqual(f['fix_type'], 2)
        self.assertTrue(math.isnan(f['alt']), '2D: no altitude')
        self.assertTrue(math.isnan(f['speed']) and math.isnan(f['course']), 'empty speed/course stay NaN')
        self.assertTrue(math.isnan(f['vdop']))
        self.assertLess(f['lat'], 0)
        self.assertLess(f['lon'], 0)
        self.assertEqual(f['n_used'], 3)

    def test_gst_accuracy_and_gll_gn_talker(self):
        f = hbloc.nmea_epochs([nmea_line('GNGLL,4807.038,N,01131.000,E,123519,A,A'),
                               nmea_line('GNGST,123519,1.0,3.0,2.0,45,3.0,4.0,6.0'),
                               nmea_line('GNGGA,123519,4807.038,N,01131.000,E,1,10,0.8,500.0,M,0,M,,')])[0]
        self.assertEqual(f['fix_type'], 3)
        self.assertAlmostEqual(f['h_acc'], 5.0, msg='GST: hypot of lat/lon sigma')
        self.assertAlmostEqual(f['v_acc'], 6.0)
        self.assertEqual(f['n_used'], 10, 'no GSA: GGA satellite count')

    def test_mm_block_two_times(self):
        """ModemManager's GPS_NMEA keeps the latest sentence of each kind; RMC and GGA may be one second apart"""
        text = '\r\n'.join([nmea_line('GPGGA,123520,4807.040,N,01131.010,E,1,08,0.9,545.6,M,46.9,M,,'),
                            nmea_line('GPRMC,123519,A,4807.038,N,01131.000,E,010.0,090.0,230394,,')])
        f = hbloc.nmea_fix(text)
        self.assertEqual(f['fix_type'], 3)
        self.assertAlmostEqual(f['speed'], 10 * 0.514444, places=3)
        self.assertEqual(time.gmtime(f['utc_ns'] // 10 ** 9)[3:6], (12, 35, 20), 'the newest time')


class LocationService(unittest.TestCase):
    """tools/hostbridge/services/location.py in-process: wire format, START/STOP/POWER, one-shot and tracking, STATUS
    transitions, fake point / off / replay, ModemManager through a fake busctl"""

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix='hbloc')
        self.file = os.path.join(self.dir, 'location.json')

    def handler(self, mode='fake', source=None, **fake):
        if fake:
            hbloc.write_fake(self.file, fake)
        ctx, ch = FakeCtx(mode, self.dir), FakeChannel()
        return hbloc.Handler(ctx, ch, source), ctx, ch

    @staticmethod
    def start(h, interval=0, delay=None):
        p = struct.pack('<IIff', interval, 30, 10.0, 20.0)
        if delay is not None:
            p += struct.pack('<I', delay)
        return h.request(1, hbloc.OP_START, p)

    @staticmethod
    def notes(ch, op):
        return [p for o, s, p in ch.notes if o == op]

    def test_fix_layout(self):
        f = hbloc.point_fix({'lat': -33.5, 'lon': 151.25, 'alt': 5, 'sats': 30}, 123)
        p = hbloc.pack_fix(f)
        self.assertEqual(struct.calcsize(hbloc.FIX_HEAD), 68)
        self.assertEqual(len(p), 68 + 20 * hbloc.MAX_SATS, 'satellites capped at the 20 a TPositionSatelliteInfo holds')
        u = hbloc.unpack_fix(p)
        self.assertEqual((u['utc_ns'], u['lat'], u['lon'], u['fix_type'], u['n_sat']), (123, -33.5, 151.25, 3, 20))
        self.assertEqual(u['n_used'], 20)
        self.assertEqual(len(hbloc.pack_fix(hbloc.empty_fix())), 68)

    def test_open_status_and_info(self):
        h, ctx, ch = self.handler()
        self.assertEqual(ch.notes, [], 'STATUS waits for the open reply')
        ctx.fire(0)
        self.assertEqual(self.notes(ch, hbloc.OP_STATUS), [struct.pack('<II', 1, 2)], 'ready, no fix yet')
        st, info = h.request(1, hbloc.OP_INFO, b'')
        self.assertEqual((st, struct.unpack('<II', info)), (0, (hbloc.SRC_FAKE, 7)))

    def test_errors(self):
        h, ctx, ch = self.handler()
        self.assertEqual(h.request(1, 99, b'')[0], hbloc.KErrNotSupported)
        self.assertEqual(h.request(1, hbloc.OP_START, b'\0' * 8)[0], hbloc.KErrArgument)
        self.assertEqual(h.request(1, hbloc.OP_POWER, b'')[0], hbloc.KErrArgument)

    def test_one_shot_default_point(self):
        h, ctx, ch = self.handler()          # no file: the default point
        ctx.fire(0)
        self.assertEqual(self.start(h), (0, b''))
        ctx.fire(0)
        fixes = self.notes(ch, hbloc.OP_FIX)
        self.assertEqual(len(fixes), 1)
        f = hbloc.unpack_fix(fixes[0])
        self.assertAlmostEqual(f['lat'], hbloc.DEFAULT_POINT['lat'])
        self.assertLess(abs(f['utc_ns'] / 1e9 - time.time()), 5, 'the fix carries the current time')
        self.assertEqual(self.notes(ch, hbloc.OP_STATUS)[-1], struct.pack('<II', 2, 4), 'active, normal')
        self.assertFalse(h.started, 'one fix ends a one-shot request')
        self.assertEqual([t for t in ctx.timers if not t.cancelled], [], 'nothing scheduled after it')

    def test_start_delay_is_target_time(self):
        h, ctx, ch = self.handler(lat=1.0, lon=2.0)
        self.start(h, delay=2500)
        self.assertEqual(ctx.timers[-1].secs, 2.5, 'the first fix not before the target time')
        h2, ctx2, _ = self.handler(lat=1.0, lon=2.0)
        self.start(h2, delay=10 ** 9)
        self.assertEqual(ctx2.timers[-1].secs, 60.0, 'a far target is capped at 60 s')

    def test_tracking_and_stop(self):
        h, ctx, ch = self.handler(lat=10.0, lon=20.0, alt=None)
        self.start(h, interval=1000)
        for _ in range(3):
            ctx.fire()
        fixes = [hbloc.unpack_fix(p) for p in self.notes(ch, hbloc.OP_FIX)]
        self.assertEqual(len(fixes), 3)
        self.assertEqual(fixes[0]['fix_type'], 2, 'no altitude: 2D')
        self.assertTrue(math.isnan(fixes[0]['alt']))
        self.assertEqual(h.request(1, hbloc.OP_STOP, b''), (0, b''))
        self.assertEqual(self.notes(ch, hbloc.OP_STATUS)[-1], struct.pack('<II', 3, 4), 'inactive')
        ctx.fire()
        self.assertEqual(len(self.notes(ch, hbloc.OP_FIX)), 3, 'no fix after STOP')

    def test_repeat_start_replaces(self):
        h, ctx, ch = self.handler(lat=1.0, lon=1.0)
        self.start(h, interval=1000)
        self.start(h, interval=5000)
        live = [t for t in ctx.timers if not t.cancelled and t.fn == h._tick]
        self.assertEqual(len(live), 1, 'the first request\'s timer cancelled')
        ctx.fire()
        self.assertEqual(ctx.timers[-1].secs, 5.0)

    def test_off_no_fix_keeps_trying(self):
        h, ctx, ch = self.handler(off=True)
        ctx.fire(0)
        self.start(h)
        ctx.fire()
        self.assertEqual(self.notes(ch, hbloc.OP_FIX), [], 'one-shot: a no-fix epoch is not sent')
        self.assertEqual(self.notes(ch, hbloc.OP_STATUS)[-1], struct.pack('<II', 2, 2), 'active, loss')
        self.assertTrue(h.started)
        hbloc.write_fake(self.file, {'lat': 5.0, 'lon': 6.0})
        ctx.fire()
        self.assertEqual(len(self.notes(ch, hbloc.OP_FIX)), 1, 'a set point is taken at the next tick')
        self.assertEqual(self.notes(ch, hbloc.OP_STATUS)[-1], struct.pack('<II', 2, 4))

    def test_replay_steps_epochs(self):
        log = os.path.join(self.dir, 'drive.nmea')
        open(log, 'w').write('\n'.join(nmea_line(s) for s in NMEA_SAMPLE) + '\n')
        h, ctx, ch = self.handler(nmea='drive.nmea', loop=True)
        self.start(h, interval=1000)
        for _ in range(3):
            ctx.fire()
        fixes = [hbloc.unpack_fix(p) for p in self.notes(ch, hbloc.OP_FIX)]
        self.assertEqual(len(fixes), 3)
        self.assertGreater(fixes[1]['lat'], fixes[0]['lat'], 'the next epoch')
        self.assertEqual(fixes[2]['lat'], fixes[0]['lat'], 'looped')
        self.assertGreater(fixes[0]['speed'], 11, 'course/speed from RMC')
        self.assertLess(abs(fixes[0]['utc_ns'] / 1e9 - time.time()), 5, 'replayed with today\'s time')

    def test_power_modes(self):
        h, ctx, ch = self.handler(lat=1.0, lon=1.0)
        self.start(h, interval=1000)
        self.assertEqual(h.request(1, hbloc.OP_POWER, struct.pack('<I', 1)), (0, b''))
        self.assertTrue(h.started, 'on: nothing changes')
        self.assertEqual(h.request(1, hbloc.OP_POWER, struct.pack('<I', 4)), (0, b''))
        self.assertFalse(h.started, 'close stops')
        h.close()

    def test_fake_time_offset(self):
        """location.json time_offset_s skews the fake GNSS time (the test case of the stale-fix stall)"""
        h, ctx, ch = self.handler(lat=1.0, lon=2.0, time_offset_s=-30)
        self.start(h)
        ctx.fire()
        f = hbloc.unpack_fix(self.notes(ch, hbloc.OP_FIX)[0])
        self.assertAlmostEqual(f['utc_ns'] / 1e9 - time.time(), -30, delta=5)

    def test_daemon_absent_source(self):
        class Dead:
            def sources(self):
                return 0
        h, ctx, ch = self.handler(source=Dead())
        ctx.fire(0)
        self.assertEqual(self.notes(ch, hbloc.OP_STATUS), [struct.pack('<II', 4, 2)], 'no source: device error')
        self.assertEqual(self.start(h)[0], hbloc.KErrNotReady)
        self.assertEqual(struct.unpack('<II', h.request(1, hbloc.OP_INFO, b'')[1]), (0, 0))


class FakeBus:
    """busctl stand-in: ModemManager with one modem (Location caps GPS raw + NMEA) or none"""
    def __init__(self, modem=True, nmea='', raw=None):
        self.modem, self.nmea, self.raw, self.enabled, self.calls = modem, nmea, raw, 0x1, []

    def __call__(self, *a):
        self.calls.append(a)
        if a[0] == 'call' and a[-1] == 'GetManagedObjects':
            if not self.modem:
                return {'type': 'a{oa{sa{sv}}}', 'data': [{}]}
            return {'data': [{'/org/freedesktop/ModemManager1/Modem/0': {
                hbloc.MM_LOC: {'Capabilities': {'type': 'u', 'data': 0x7}, 'Enabled': {'type': 'u', 'data': 1}},
                hbloc.MM + '.Modem': {}}}]}
        if a[0] == 'get-property':
            return {'type': 'u', 'data': self.enabled}
        if a[0] == 'call' and a[4] == 'Setup':
            self.enabled = int(a[6])
            return {}
        if a[0] == 'call' and a[4] == 'GetLocation':
            d = {}
            if self.nmea:
                d['4'] = {'type': 's', 'data': self.nmea}
            if self.raw:
                d['2'] = {'type': 'a{sv}', 'data': {k: {'type': 'v', 'data': v} for k, v in self.raw.items()}}
            return {'type': 'a{uv}', 'data': [d]}
        return {}


class LocationModemManager(unittest.TestCase):
    """real mode through a fake busctl: Setup on START/STOP keeps other sources, NMEA and raw fixes, no modem"""

    def run_one(self, bus):
        ctx, ch = FakeCtx('real', tempfile.mkdtemp()), FakeChannel()
        h = hbloc.Handler(ctx, ch, hbloc.MMSource(bus))
        ctx.fire(0)
        st = LocationService.start(h, interval=1000)
        ctx.fire()
        return h, ctx, ch, st

    def test_setup_and_nmea(self):
        bus = FakeBus(nmea='\r\n'.join(nmea_line(s) for s in NMEA_SAMPLE[:5]))
        h, ctx, ch, st = self.run_one(bus)
        self.assertEqual(st, (0, b''))
        self.assertEqual(bus.enabled, 0x7, 'GPS raw + NMEA added to the 3GPP source already on')
        f = hbloc.unpack_fix(ch.notes[-1][2] if ch.notes[-1][0] == hbloc.OP_FIX else
                             [p for o, s, p in ch.notes if o == hbloc.OP_FIX][-1])
        self.assertAlmostEqual(f['lat'], 48.1173, places=4)
        self.assertEqual(f['n_sat'], 8)
        self.assertIn(('call', hbloc.MM, '/org/freedesktop/ModemManager1/Modem/0', hbloc.MM_LOC, 'SetGpsRefreshRate',
                       'u', '1'), bus.calls)
        h.request(1, hbloc.OP_STOP, b'')
        self.assertEqual(bus.enabled, 0x1, 'STOP: GNSS off, the 3GPP source kept')

    def test_raw_only(self):
        bus = FakeBus(raw={'latitude': 51.5, 'longitude': -0.12, 'altitude': 20.0, 'utc-time': '101112'})
        h, ctx, ch, st = self.run_one(bus)
        f = hbloc.unpack_fix([p for o, s, p in ch.notes if o == hbloc.OP_FIX][-1])
        self.assertEqual((f['lat'], f['lon'], f['fix_type']), (51.5, -0.12, 3))
        self.assertEqual(time.gmtime(f['utc_ns'] // 10 ** 9)[3:6], (10, 11, 12))

    def test_no_modem(self):
        bus = FakeBus(modem=False)
        ctx, ch = FakeCtx('real', tempfile.mkdtemp()), FakeChannel()
        h = hbloc.Handler(ctx, ch, hbloc.MMSource(bus))
        ctx.fire(0)
        self.assertEqual(ch.notes, [(hbloc.OP_STATUS, 0, struct.pack('<II', 4, 2))])
        self.assertEqual(LocationService.start(h)[0], hbloc.KErrNotReady)


def _test_location(self):
    """the location service through the real daemon: STATUS after the open's reply, INFO, a one-shot FIX, then
    nothing more"""
    hbloc.write_fake(os.path.join(self.dir, 'location.json'), {'lat': 52.52, 'lon': 13.405, 'alt': 34})
    self.assertEqual(self.open(1, b'location'), 0)
    n = self.recv()
    self.assertEqual((n.type, n.op, n.payload), (hb.NOTIFY, 5, struct.pack('<II', 1, 2)))
    self.send(hb.Msg(hb.REQUEST, 1, 5, 1))
    self.assertEqual(struct.unpack('<II', self.recv().payload), (hbloc.SRC_FAKE, 7))
    self.send(hb.Msg(hb.REQUEST, 1, 6, 2, payload=struct.pack('<IIffI', 0, 30, 10.0, 10.0, 0)))
    got = [self.recv(), self.recv(), self.recv()]
    self.assertEqual([m for m in got if m.type == hb.REPLY][0].status, 0)
    fix = [m for m in got if m.type == hb.NOTIFY and m.op == 4][0]
    self.assertAlmostEqual(hbloc.unpack_fix(fix.payload)['lat'], 52.52)
    self.none_within(1.3)


Daemon.test_location = _test_location


LOCMAP_DRIVER = r"""
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "hblocationmap.h"
using namespace HbLocation;
static void put32(unsigned char* p, unsigned v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void putf(unsigned char* p, float f) { unsigned u; memcpy(&u, &f, 4); put32(p, u); }
static void putd(unsigned char* p, double d) { unsigned long long u; memcpy(&u, &d, 8); put32(p, (unsigned)u); put32(p + 4, (unsigned)(u >> 32)); }
int main() {
    unsigned char b[KMaxFix + 40]; memset(b, 0, sizeof b);
    unsigned long long ns = 1796005104905721000ULL;
    put32(b, (unsigned)ns); put32(b + 4, (unsigned)(ns >> 32));
    putd(b + 8, -33.8688); putd(b + 16, 151.2093); putf(b + 24, NAN); putf(b + 28, 7.5f); putf(b + 32, NAN);
    putf(b + 36, 3.25f); putf(b + 40, 270.0f); putf(b + 44, 0.5f); putf(b + 48, 5.0f);
    b[52] = 2; b[53] = 1; b[54] = 2; putf(b + 56, 1.1f); putf(b + 60, 1.7f); putf(b + 64, 2.0f);
    put32(b + 68, 7); putf(b + 72, 120.0f); putf(b + 76, 45.0f); put32(b + 80, 41); b[84] = 1;
    put32(b + 88, 300); putf(b + 92, 10.0f); putf(b + 96, 5.0f); put32(b + 100, 22); b[104] = 0;
    TFix f; int r = ParseFix(b, 108, f);
    printf("parse %d %.4f %.4f %d %d %d %d %g\n", r, f.iLat, f.iLon, (int)IsNan(f.iAlt), (int)IsNan(f.iVAcc), f.iFixType, f.iNumSats, f.iSpeed);
    printf("sat %d %g %g %d %d | %d %d\n", f.iSats[0].iPrn, f.iSats[0].iAzimuth, f.iSats[0].iElevation, f.iSats[0].iCn0, f.iSats[0].iUsed, f.iSats[1].iPrn, f.iSats[1].iUsed);
    printf("short %d %d\n", ParseFix(b, 67, f), ParseFix(b, 107, f));
    b[54] = 21; printf("toomany %d\n", ParseFix(b, sizeof b, f)); b[54] = 2;
    printf("time %lld\n", TimeUs(0));
    printf("time-now %lld\n", TimeUs(ns));
    printf("dev %d %d %d %d %d\n", DeviceStatus(1), DeviceStatus(2), DeviceStatus(3), DeviceStatus(4), DeviceStatus(9));
    printf("qual %d %d %d %d\n", QualityStatus(2), QualityStatus(3), QualityStatus(4), QualityStatus(0));
    f.iFixType = 3; int a = FixStatus(f); f.iFixType = 0; printf("fixstatus %d %d\n", a, FixStatus(f));
    printf("power %u %u %u\n", PowerMode(4), PowerMode(0), PowerMode(7));
    printf("delay %u %u %u %u\n", DelayMs(5000000, 1000000), DelayMs(1, 5), DelayMs(1000000000LL, 0), DelayMs(1500, 0));
    printf("maxfix %u %u %u\n", MaxFixSeconds(0), MaxFixSeconds(1), MaxFixSeconds(30000000));
    printf("resend %d %d %d %d\n", (int)ResendOnStatus(1, true), (int)ResendOnStatus(1, false), (int)ResendOnStatus(2, true), (int)ResendOnStatus(3, true));
    return 0;
}
"""
HBLOCATION = os.path.join(ROOT, 'src/adaptation/hblocation')


class LocationPlugin(unittest.TestCase):
    """our agpsnpeintegmodule.dll (src/adaptation/hblocation): the payload mapping (hblocationmap.h, compiled for the
    host) and checks of the built module"""

    def test_mapping(self):
        with tempfile.TemporaryDirectory() as d:
            src, exe = os.path.join(d, 't.cpp'), os.path.join(d, 't')
            open(src, 'w').write(LOCMAP_DRIVER)
            subprocess.run(['c++', '-Wall', '-Werror', '-I', os.path.join(HBLOCATION, 'inc'), src, '-o', exe], check=True)
            out = dict(l.split(' ', 1) for l in subprocess.run([exe], capture_output=True, text=True,
                                                               check=True).stdout.splitlines())
        self.assertEqual(out['parse'], '0 -33.8688 151.2093 1 1 2 2 3.25', 'south/east, NaN altitude and v accuracy')
        self.assertEqual(out['sat'], '7 120 45 41 1 | 300 0')
        self.assertEqual(out['short'], '-1 -1', 'shorter than the header / than its satellites')
        self.assertEqual(out['toomany'], '-2', 'more than 20 satellites refused')
        self.assertEqual(out['time'], '62168256000000000', '1970-01-01 as a Symbian TTime')
        self.assertEqual(out['time-now'], str(62168256000000000 + 1796005104905721))
        self.assertEqual(out['dev'], '6 7 3 1 -1', 'ready, active, inactive, error (TDeviceStatus); unknown ignored')
        self.assertEqual(out['qual'], '1 2 3 -1', 'loss, partial, normal')
        self.assertEqual(out['fixstatus'], '0 1', 'no position: KPositionQualityLoss')
        self.assertEqual(out['power'], '4 1 1')
        self.assertEqual(out['delay'], '4000 0 60000 1', 'ms to the target, capped at 60 s')
        self.assertEqual(out['maxfix'], '0 1 30')
        self.assertEqual(out['resend'], '1 0 0 0', 'START again only on "ready" (= a re-open) with a request pending')

    def built(self):
        elf = os.path.join(ROOT, 'build/adaptation/hblocation/obj/agpsnpeintegmodule.elf')
        gcc = os.path.expanduser(os.environ.get('GCC14', '~/gcc-builds/gcc-14.2.0')) + '/bin/arm-none-symbianelf-'
        if not os.path.exists(gcc + 'objdump'):
            self.skipTest('GCC 14 symbianelf not installed')
        if not os.path.exists(elf) or os.path.getmtime(elf) < os.path.getmtime(
                os.path.join(HBLOCATION, 'src/hblocation.cpp')):
            r = subprocess.run([os.path.join(HBLOCATION, 'build.sh')], capture_output=True, text=True)
            if r.returncode:
                self.skipTest('module does not build here: ' + (r.stdout + r.stderr)[-300:])
        return elf, gcc

    def test_observer_call_not_devirtualised(self):
        """as the clock plug-in's regression (2026-11-30): calls through lbsgpslocmanager's observer must stay virtual"""
        elf, gcc = self.built()
        dis = subprocess.run([gcc + 'objdump', '-d', elf], capture_output=True, text=True, check=True).stdout
        self.assertNotRegex(dis, r'\bbl\s+\w+ <__cxa_pure_virtual@plt>', 'a direct call of __cxa_pure_virtual')

    def test_position_time_is_phone_time(self):
        """regression (2026-12-01): the module stamped TPosition with the host's GNSS time; with the phone's clock ahead
        of it (QEMU's guest clock drifts by seconds; reproduced with location.json time_offset_s -30) lbsgpslocmanager
        took every fix after the first as older than the request's target time and 1 s tracking stalled. The position
        time must be the phone's clock at receipt; the GNSS time goes to the satellite time."""
        src = open(os.path.join(HBLOCATION, 'src/hblocation.cpp')).read()
        self.assertRegex(src, r'received\.UniversalTime\(\);')
        self.assertIn('pos.SetTime(received);', src)
        self.assertNotIn('pos.SetTime(when);', src)
        self.assertIn('info->SetSatelliteTime(when);', src)

    def test_early_fix_is_held(self):
        """regression (2026-12-01): a fix reaching the phone before the request's target time by the phone's clock (the
        guest clock slower than the host's: QEMU under load) was passed on, lbsgpslocmanager dropped it and asked for no
        other: 1 s tracking stalled. Seen in QEMU as 'HBLOC: fix N ms before the target time' (up to 600 ms); the module
        must hold it and send START again for the time left."""
        src = open(os.path.join(HBLOCATION, 'src/hblocation.cpp')).read()
        i = src.index('received < iTarget')
        self.assertLess(i, src.index('iObserver->UpdateLocation('), 'checked before the fix is passed on')
        self.assertIn('SendStart()', src[i:i + 600])

    def test_extended_satellite_info_from_lbs(self):
        """the fix object is the 808's TPositionExtendedSatelliteInfo (lbs ordinal 406, size 0x410): lbsgpslocmanager
        copies that many bytes from it"""
        elf, gcc = self.built()
        syms = subprocess.run([gcc + 'readelf', '-Ws', elf], capture_output=True, text=True).stdout
        self.assertIn('_ZN30TPositionExtendedSatelliteInfoC1Ev@lbs', syms)
        self.assertNotIn('lbslocdatasource', syms, 'the base class is ours: lbslocdatasource.dll not linked')


# ---------------------------------------------------------------- wlan (docs/hostbridge/wlan.md)

import wlan as hbwlan  # noqa: E402
import _wlan80211 as w80211  # noqa: E402


class WlanCh(FakeChannel):
    def __init__(self):
        super().__init__()
        self.replies = []

    def reply(self, id, status, payload=b''):
        self.replies.append((id, status, payload))


def wlan_connect_payload(bssid, ssid, ie=b''):
    s = ssid.encode()
    return (w80211.mac_bytes(bssid) + bytes([len(s)]) + s.ljust(32, b'\0') + b'\0'
            + struct.pack('<HHIIH', 0, 0, 0, 0, len(ie)) + ie)


class Wlan80211(unittest.TestCase):
    def test_pmk_ieee_vector(self):
        # IEEE 802.11-2012 J.4.2: "password" / "IEEE"
        self.assertEqual(w80211.pmk('password', 'IEEE').hex()[:32], 'f42c6fc52df0ebef9ebb4b90b38a5f90')

    def test_aes_and_key_wrap_rfc3394_vector(self):
        kek = bytes.fromhex('000102030405060708090A0B0C0D0E0F')
        data = bytes.fromhex('00112233445566778899AABBCCDDEEFF')
        self.assertEqual(w80211.aes_key_wrap(kek, data).hex().upper(), '1FA68B0A8112B447AEF34BD8FB5A7B829D3E862371D2CFE5')
        self.assertEqual(w80211.aes_key_unwrap(kek, w80211.aes_key_wrap(kek, data)), data)
        self.assertIsNone(w80211.aes_key_unwrap(kek, b'\0' * 24))

    def test_aes128_fips197_vector(self):
        self.assertEqual(w80211.aes128_encrypt(bytes(range(16)), bytes.fromhex('00112233445566778899aabbccddeeff')).hex(),
                         '69c4e0d86a7b0430d8cdb78070b4c55a')

    def test_beacon_ies(self):
        body = w80211.beacon_body('net', 6, 'wpa2')
        ies = dict(w80211.parse_ies(body[12:]))
        self.assertEqual(ies[0], b'net')
        self.assertEqual(ies[3], b'\x06')
        self.assertIn(48, ies)
        self.assertTrue(struct.unpack_from('<H', body, 10)[0] & w80211.CAP_PRIVACY)
        self.assertFalse(struct.unpack_from('<H', w80211.beacon_body('o', 1, 'open'), 10)[0] & w80211.CAP_PRIVACY)

    def test_dhcp_offer_and_ack(self):
        sta = '02:00:00:00:00:09'
        def client(mtype):
            bootp = bytes([1, 1, 6, 0]) + b'\x11\x22\x33\x44' + b'\0' * 20 + w80211.mac_bytes(sta) + b'\0' * 202 \
                + w80211.DHCP_MAGIC + bytes([53, 1, mtype, 255])
            return w80211.ether('ff:ff:ff:ff:ff:ff', sta, w80211.ETH_IP, w80211.udp4('0.0.0.0', 68, '255.255.255.255', 67, bootp))
        for mtype, want in ((1, 2), (3, 5)):
            r = w80211.dhcp_reply(client(mtype), '10.0.4.1', hbwlan.GW_MAC, '10.0.4.15', ['1.1.1.1'])
            self.assertEqual(r[:6], w80211.mac_bytes(sta))
            b = r[14 + 20 + 8:]
            self.assertEqual(b[16:20], bytes([10, 0, 4, 15]))
            self.assertIn(bytes([53, 1, want]), b[240:])
        self.assertIsNone(w80211.dhcp_reply(client(7), '10.0.4.1', hbwlan.GW_MAC, '10.0.4.15', []))

    def test_arp_reply_only_for_gateway(self):
        sta = w80211.mac_bytes('02:00:00:00:00:09')
        req = lambda ip: w80211.ether('ff:ff:ff:ff:ff:ff', sta, w80211.ETH_ARP, struct.pack('!HHBBH', 1, 0x800, 6, 4, 1)
                                      + sta + bytes([10, 0, 4, 15]) + b'\0' * 6 + socket.inet_aton(ip))
        r = w80211.arp_reply(req('10.0.4.1'), '10.0.4.1', hbwlan.GW_MAC)
        self.assertEqual(r[12:14], b'\x08\x06')
        self.assertEqual(r[14 + 8:14 + 14], w80211.mac_bytes(hbwlan.GW_MAC))
        self.assertIsNone(w80211.arp_reply(req('10.0.4.7'), '10.0.4.1', hbwlan.GW_MAC))


class FakeUdp:
    """a UDP socket stand-in for DnsRelay: records what is sent, answers from `answers` (server -> reply function)"""
    made = []

    def __init__(self, fam, kind, answers=None):
        self.sent, self.peer, self.closed, self.answers = [], None, False, answers or {}
        FakeUdp.made.append(self)

    def setblocking(self, b):
        pass

    def settimeout(self, t):
        pass

    def connect(self, addr):
        self.peer = addr

    def send(self, data):
        self.sent.append(data)

    def recv(self, n):
        fn = self.answers.get(self.peer[0])
        if fn is None:
            raise socket.timeout('no answer')
        return fn(self.sent[-1])

    def close(self):
        self.closed = True


class WifiDnsUnanswered(unittest.TestCase):
    """bug wifi-dns-unanswered (Pixel 2026-12-01): the 808 browser over Wi-Fi asked 10.0.4.1:53 (the lease's DNS =
    the gateway, run.sh found no resolver behind systemd-resolved's stub) and nothing answered: every page failed. The
    gateway now relays UDP DNS at its own address to the host's resolver and answers as gateway:53."""
    STA = '02:51:4d:00:00:01'

    def setUp(self):
        FakeUdp.made = []
        self.dir = tempfile.mkdtemp()
        self.resolv = os.path.join(self.dir, 'resolv.conf')
        with open(self.resolv, 'w') as f:
            f.write('# stub\nnameserver 127.0.0.53\noptions edns0\n')
        self.ctx = FakeCtx('real', self.dir)
        self.out = []

    def relay(self, upstream=None, answers=None):
        return hbwlan.DnsRelay(self.ctx, upstream, self.resolv, sock=lambda f, k: FakeUdp(f, k, answers))

    def query(self, dst='10.0.4.1', dport=53, txid=0x1234):
        q = struct.pack('!HHHHHH', txid, 0x0100, 1, 0, 0, 0) + b'\x07httpbin\x03org\x00\x00\x01\x00\x01'
        return w80211.ether(hbwlan.GW_MAC, self.STA, w80211.ETH_IP, w80211.udp4('10.0.4.15', 40000, dst, dport, q)), q

    def test_query_to_gateway_is_relayed_and_answered_from_gateway_53(self):
        answer = lambda q: q[:2] + b'\x81\x80' + q[4:]
        r = self.relay(answers={'127.0.0.53': answer})
        gw = hbwlan.Gateway('10.0.4.15', '10.0.4.1', [], self.out.append, r)
        frame, q = self.query()
        got = []
        gw.frame_from_station(frame, got.append)
        self.assertEqual(self.out, [], 'the query must not go to the TUN (Linux does not serve 10.0.4.1:53)')
        self.assertEqual(FakeUdp.made[0].peer, ('127.0.0.53', 53), 'the host resolver, stub included')
        self.assertEqual(FakeUdp.made[0].sent, [q])
        self.assertTrue(FakeUdp.made[0].closed)
        self.assertEqual(len(got), 1)
        f = got[0]
        self.assertEqual(f[:6], w80211.mac_bytes(self.STA))
        ip = f[14:]
        self.assertEqual((ip[9], ip[12:16], ip[16:20]), (17, socket.inet_aton('10.0.4.1'), socket.inet_aton('10.0.4.15')))
        self.assertEqual(struct.unpack_from('!HH', ip, 20), (53, 40000))
        self.assertEqual(ip[28:], answer(q))
        self.assertEqual(r.stats, {'queries': 1, 'answers': 1, 'failed': 0})

    def test_fixed_upstream_wins_over_resolv_conf(self):
        r = self.relay('192.0.2.53', answers={'192.0.2.53': lambda q: q})
        hbwlan.Gateway('10.0.4.15', '10.0.4.1', [], self.out.append, r).frame_from_station(self.query()[0], lambda f: 0)
        self.assertEqual(FakeUdp.made[0].peer, ('192.0.2.53', 53))

    def test_no_answer_counts_a_failure_and_sends_nothing(self):
        r = self.relay(answers={})
        got = []
        hbwlan.Gateway('10.0.4.15', '10.0.4.1', [], self.out.append, r).frame_from_station(self.query()[0], got.append)
        self.assertEqual((got, r.stats['failed']), ([], 1))

    def test_event_loop_answer_and_timeout(self):
        class Sel:
            def __init__(self):
                self.cb = {}
            def register(self, s, ev, cb):
                self.cb[s] = cb
            def unregister(self, s):
                del self.cb[s]
        self.ctx.sel = Sel()
        r = self.relay(answers={'127.0.0.53': lambda q: b'A' + q})
        got = []
        self.assertTrue(r.query(b'q1', got.append))
        self.assertTrue(r.query(b'q2', got.append))
        s1, s2 = FakeUdp.made
        self.ctx.sel.cb[s1](s1)                       # the first answer arrives
        self.assertEqual(got, [b'Aq1'])
        self.assertTrue(s1.closed and s1 not in self.ctx.sel.cb)
        self.ctx.fire()                               # the second never does: dropped at the timeout
        self.assertTrue(s2.closed and s2 not in self.ctx.sel.cb and not r.pending)
        self.assertEqual(r.stats, {'queries': 2, 'answers': 1, 'failed': 1})
        r.close()

    def test_no_resolver_at_all(self):
        open(self.resolv, 'w').write('# nothing\n')
        r = self.relay()
        self.assertFalse(r.query(b'x', lambda a: 0))
        self.assertEqual(FakeUdp.made, [])

    def test_other_traffic_still_goes_to_the_tun(self):
        r = self.relay(answers={'127.0.0.53': lambda q: q})
        gw = hbwlan.Gateway('10.0.4.15', '10.0.4.1', [], self.out.append, r)
        gw.frame_from_station(self.query(dst='1.1.1.1')[0], lambda f: 0)       # DNS to another server: NAT
        gw.frame_from_station(self.query(dport=5353)[0], lambda f: 0)          # not port 53 at the gateway
        self.assertEqual(len(self.out), 2)
        self.assertEqual(FakeUdp.made, [])

    def test_handler_relays_only_without_a_given_dns(self):
        env = {'HOSTBRIDGE_WLAN_RESOLV': self.resolv}
        h = hbwlan.Handler(FakeCtx('real', self.dir, env), WlanCh())
        self.assertIsNotNone(h.relay)
        self.assertIs(h.gateway.relay, h.relay)
        self.assertTrue(any('relayed to the host\'s resolver (127.0.0.53)' in l for l in h.ctx.lines), h.ctx.lines)
        h2 = hbwlan.Handler(FakeCtx('real', self.dir, dict(env, HOSTBRIDGE_WLAN_DNS='9.9.9.9')), WlanCh())
        self.assertIsNone(h2.relay)
        self.assertEqual(h2.gateway.dns, ['9.9.9.9'])

    def test_host_resolver_skips_ipv6_and_comments(self):
        open(self.resolv, 'w').write('# x\nnameserver fe80::1\nnameserver 192.168.88.1\n')
        self.assertEqual(hbwlan.host_resolver(self.resolv), '192.168.88.1')
        self.assertIsNone(hbwlan.host_resolver(os.path.join(self.dir, 'missing')))


class WlanService(unittest.TestCase):
    """the fake radio: scan, open join, the WPA2 4-way handshake against the passphrase, data gating"""

    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.ctx, self.ch = FakeCtx('fake', self.dir), WlanCh()
        self.h = hbwlan.create(self.ctx, self.ch)
        self.ap = hbwlan.FAKE_WORLD['aps'][0]

    def scan(self, ssid=b''):
        self.assertIsNone(self.h.request(5, hbwlan.OP_SCAN, bytes([len(ssid)]) + ssid.ljust(32, b'\0')))
        self.ctx.fire()
        return [n for n in self.ch.notes if n[0] == hbwlan.NOTE_BSS]

    def test_scan_lists_the_fake_world_as_probe_responses(self):
        bss = self.scan()
        self.assertEqual(len(bss), len(hbwlan.FAKE_WORLD['aps']))
        self.assertEqual(self.ch.replies[-1], (5, 0, struct.pack('<H', len(bss))))
        frame = bss[0][2][4:]
        self.assertEqual(struct.unpack_from('<H', frame)[0], w80211.FC_PROBE_RESP)
        self.assertEqual(frame[4:10], self.h.mac)
        self.assertEqual(dict(w80211.parse_ies(frame[24 + 12:]))[0], b'qembian')

    def test_scan_for_one_ssid(self):
        self.assertEqual(len(self.scan(b'qembian-open')), 1)

    def test_second_scan_in_use_and_stop_scan_cancels(self):
        self.h.request(5, hbwlan.OP_SCAN, bytes(33))
        self.assertEqual(self.h.request(6, hbwlan.OP_SCAN, bytes(33))[0], hbwlan.KErrInUse)
        self.assertEqual(self.h.request(7, hbwlan.OP_STOP_SCAN, b'')[0], 0)
        self.assertEqual(self.ch.replies[-1][:2], (5, hbwlan.KErrCancel))
        self.ctx.fire()
        self.assertEqual(len(self.ch.replies), 1, 'the cancelled scan does not answer again')

    def test_world_file_replaces_default(self):
        with open(os.path.join(self.dir, 'wlan.json'), 'w') as f:
            json.dump({'aps': [{'ssid': 'only', 'bssid': '02:00:00:00:00:05', 'channel': 3, 'security': 'open'}]}, f)
        self.assertEqual(len(self.scan()), 1)

    def test_connect_unknown_and_unsupported(self):
        self.assertEqual(self.h.request(1, hbwlan.OP_CONNECT, wlan_connect_payload('02:00:00:00:00:77', 'nope'))[0],
                         hbwlan.KErrNotFound)
        wpa3 = hbwlan.FAKE_WORLD['aps'][3]
        self.assertEqual(self.h.request(1, hbwlan.OP_CONNECT, wlan_connect_payload(wpa3['bssid'], wpa3['ssid']))[0],
                         hbwlan.KErrNotSupported)
        self.assertEqual(self.h.request(1, hbwlan.OP_CONNECT, b'short')[0], hbwlan.KErrArgument)

    def handshake(self, passphrase, sta='02:51:3e:aa:bb:cc'):
        """run the station side; sta differs from the service's MAC (the 808's engine takes its own from wlanhwinit)"""
        self.assertEqual(self.h.request(1, hbwlan.OP_CONNECT, wlan_connect_payload(self.ap['bssid'], 'qembian'))[0], 0)
        self.ctx.fire()
        frames = [n[2] for n in self.ch.notes if n[0] == hbwlan.NOTE_FRAME]
        m1 = w80211.parse_eapol_key(frames[-1][14:])
        self.assertEqual(m1['info'] & w80211.KI_ACK, w80211.KI_ACK)
        sn = os.urandom(32)
        kck, kek, tk = w80211.ptk(w80211.pmk(passphrase, 'qembian'), w80211.mac_bytes(self.ap['bssid']),
                                  w80211.mac_bytes(sta), m1['nonce'], sn)
        m2 = w80211.with_mic(kck, w80211.eapol_key(w80211.KI_VER2 | w80211.KI_PAIRWISE | w80211.KI_MIC, m1['replay'], sn,
                                                   w80211.rsn_ie()))
        n = len(self.ch.notes)
        self.h.request(2, hbwlan.OP_TX, struct.pack('<HH', 1, 0) + w80211.ether(self.ap['bssid'], sta, w80211.ETH_EAPOL, m2))
        return kck, kek, tk, self.ch.notes[n:]

    def test_wpa2_handshake_right_passphrase(self):
        kck, kek, tk, after = self.handshake('qembianwlan')
        m3 = w80211.parse_eapol_key(after[0][2][14:])
        self.assertEqual(w80211.eapol_mic(kck, m3['frame']), m3['mic'])
        kd = w80211.aes_key_unwrap(kek, m3['data'])
        self.assertTrue(kd.startswith(w80211.rsn_ie()), 'msg 3 carries the AP RSN IE')
        self.assertIn(b'\xdd\x16\x00\x0f\xac\x01', kd, 'and a GTK KDE')
        m4 = w80211.with_mic(kck, w80211.eapol_key(w80211.KI_VER2 | w80211.KI_PAIRWISE | w80211.KI_MIC | w80211.KI_SECURE,
                                                   m3['replay']))
        self.h.request(3, hbwlan.OP_TX, struct.pack('<HH', 1, 0) + w80211.ether(self.ap['bssid'], '02:51:3e:aa:bb:cc',
                                                                               w80211.ETH_EAPOL, m4))
        self.assertTrue(self.h.authorized)
        msg = bytearray(0xa4)                     # the engine's ADD_CIPHER_KEY message as the LDD forwards it
        msg[0:4] = struct.pack('<I', 0x0C00000C)
        msg[0x20:0x30] = tk
        self.h.request(4, hbwlan.OP_ADD_KEY, bytes(msg))
        self.assertIn('wlan: ADD_KEY: the pairwise key matches the handshake', self.ctx.lines + ['wlan: ' + l for l in self.ctx.lines])

    def test_wpa2_wrong_passphrase_no_msg3_then_linkdown(self):
        """the 808 must show its own error: no message 3, retries of message 1, then LINKDOWN 15 (as an AP's deauth)"""
        _, _, _, after = self.handshake('wrong-passphrase')
        self.assertEqual(after, [])
        self.assertFalse(self.h.authorized)
        for _ in range(hbwlan.MSG1_RETRIES + 1):
            self.ctx.fire()
        down = [n for n in self.ch.notes if n[0] == hbwlan.NOTE_LINKDOWN]
        self.assertEqual(down, [(hbwlan.NOTE_LINKDOWN, 0, struct.pack('<i', hbwlan.REASON_4WAY_TIMEOUT))])
        self.assertIsNone(self.h.ap)
        fail = [l for l in self.ctx.lines if 'handshake failed' in l]
        self.assertEqual(len(fail), 1)
        self.assertIn('1 message 2 with a wrong MIC', fail[0])
        self.assertIn('passphrase', fail[0])

    def timeout(self):
        for _ in range(hbwlan.MSG1_RETRIES + 1):
            self.ctx.fire()
        self.assertEqual([n for n in self.ch.notes if n[0] == hbwlan.NOTE_LINKDOWN],
                         [(hbwlan.NOTE_LINKDOWN, 0, struct.pack('<i', hbwlan.REASON_4WAY_TIMEOUT))])
        fail = [l for l in self.ctx.lines if 'handshake failed' in l]
        self.assertEqual(len(fail), 1)
        return fail[0]

    def test_handshake_timeout_no_eapol_at_all_is_not_the_passphrase(self):
        """regression (Pixel 2026-12-01): the station never answered message 1 (it went to the daemon's default MAC,
        not the 808's); the log said 'no valid message 2 (wrong passphrase?)' and sent us after the passphrase. With no
        EAPOL frame from the station the verdict names the address/driver, never the passphrase"""
        self.assertEqual(self.h.request(1, hbwlan.OP_CONNECT, wlan_connect_payload(self.ap['bssid'], 'qembian'))[0], 0)
        self.h.request(2, hbwlan.OP_TX, struct.pack('<HH', 0, 0) + w80211.ether(   # one ARP, no EAPOL
            'ff:ff:ff:ff:ff:ff', '02:51:3e:aa:bb:cc', w80211.ETH_ARP, bytes(28)))
        line = self.timeout()
        self.assertIn('no EAPOL frame from the station at all', line)
        self.assertIn('after %d message 1 to %s' % (hbwlan.MSG1_RETRIES, w80211.mac_str(self.h.mac)), line)
        self.assertIn('(1 other frames from it)', line)
        self.assertIn('not the passphrase', line)
        self.assertNotIn('wrong MIC', line)

    def test_handshake_timeout_eapol_but_wrong_replay_is_not_the_passphrase(self):
        """an EAPOL-Key from the station that is not a message 2 of this handshake (stale replay counter): its own
        verdict, not the MIC one (the MIC was never checked)"""
        self.assertEqual(self.h.request(1, hbwlan.OP_CONNECT, wlan_connect_payload(self.ap['bssid'], 'qembian'))[0], 0)
        self.ctx.fire()
        m1 = w80211.parse_eapol_key([n[2] for n in self.ch.notes if n[0] == hbwlan.NOTE_FRAME][-1][14:])
        m2 = w80211.eapol_key(w80211.KI_VER2 | w80211.KI_PAIRWISE | w80211.KI_MIC, m1['replay'] + 7, os.urandom(32),
                              w80211.rsn_ie())
        self.h.request(2, hbwlan.OP_TX, struct.pack('<HH', 1, 0) + w80211.ether(self.ap['bssid'], '02:51:3e:aa:bb:cc',
                                                                               w80211.ETH_EAPOL, m2))
        line = self.timeout()
        self.assertIn('1 EAPOL frames from the station, none a message 2', line)
        self.assertNotIn('wrong MIC', line)

    def test_handshake_verdict_counts_reset_per_connect(self):
        """a MIC failure of an earlier join must not colour the next one's verdict"""
        self.handshake('wrong-passphrase')
        self.assertEqual(self.h.request(3, hbwlan.OP_CONNECT, wlan_connect_payload(self.ap['bssid'], 'qembian'))[0], 0)
        self.assertEqual(self.h.hs, {'frames': 0, 'eapol': 0, 'mic': 0})

    def test_connect_sends_association_response_first(self):
        """bug 2026-12-01: the 808's engine waited forever after CONNECT (core_state_connect_frame) because no
        association response frame came; the 4-way handshake never started"""
        o = hbwlan.FAKE_WORLD['aps'][1]
        self.assertEqual(self.h.request(1, hbwlan.OP_CONNECT, wlan_connect_payload(o['bssid'], o['ssid']))[0], 0)
        frames = [n[2][4:] for n in self.ch.notes if n[0] == hbwlan.NOTE_BSS]
        self.assertEqual(len(frames), 1)
        self.assertEqual(struct.unpack_from('<H', frames[0])[0], w80211.FC_ASSOC_RESP)
        self.assertEqual(frames[0][4:10], self.h.mac)
        self.assertEqual(frames[0][16:22], w80211.mac_bytes(o['bssid']))
        self.assertEqual(struct.unpack_from('<H', frames[0], 24 + 2)[0], 0, 'status success')

    def test_open_join_data_needs_user_data(self):
        o = hbwlan.FAKE_WORLD['aps'][1]
        self.assertEqual(self.h.request(1, hbwlan.OP_CONNECT, wlan_connect_payload(o['bssid'], o['ssid']))[0], 0)
        sta = '02:51:3e:aa:bb:cc'
        dhcp = w80211.ether('ff:ff:ff:ff:ff:ff', sta, w80211.ETH_IP, w80211.udp4(
            '0.0.0.0', 68, '255.255.255.255', 67, bytes([1, 1, 6, 0]) + bytes(24) + w80211.mac_bytes(sta) + bytes(202)
            + w80211.DHCP_MAGIC + bytes([53, 1, 1, 255])))
        self.h.request(2, hbwlan.OP_TX, struct.pack('<HH', 0, 0) + dhcp)
        self.assertFalse([n for n in self.ch.notes if n[0] == hbwlan.NOTE_FRAME], 'dropped before ENABLE_USER_DATA')
        self.h.request(3, hbwlan.OP_USER_DATA, b'\x01')
        self.h.request(4, hbwlan.OP_TX, struct.pack('<HH', 0, 0) + dhcp)
        offer = [n[2] for n in self.ch.notes if n[0] == hbwlan.NOTE_FRAME]
        self.assertEqual(len(offer), 1)
        self.assertIn(bytes([53, 1, 2]), offer[0][14 + 28 + 240:])

    def test_info_and_rcpi(self):
        st, p = self.h.request(1, hbwlan.OP_INFO, b'')
        self.assertEqual((st, p[:6]), (0, w80211.mac_bytes(hbwlan.FAKE_MAC)))
        self.assertEqual(self.h.request(2, hbwlan.OP_RCPI, b''), (0, b'\0'))


class WlanReal(unittest.TestCase):
    """real mode over a fake nmcli: scan list, security mapping, the passphrase from NetworkManager"""

    def nm(self, table):
        def run(argv):
            return table.get(tuple(argv[1:]), '')
        return run

    def test_nmcli_scan_and_psk(self):
        t = {('-t', '-e', 'yes', '-f', 'SSID,BSSID,CHAN,SIGNAL,SECURITY', 'dev', 'wifi', 'list', '--rescan', 'auto'):
             'Home:AA\\:BB\\:CC\\:DD\\:EE\\:01:6:80:WPA2\nCafe\\:Free:AA\\:BB\\:CC\\:DD\\:EE\\:02:1:40:\n'
             'New:AA\\:BB\\:CC\\:DD\\:EE\\:03:36:60:WPA3\n',
             ('-t', '-e', 'yes', '-f', 'NAME,TYPE', 'connection', 'show'): 'home conn:802-11-wireless\nusb0:ethernet\n',
             ('-g', '802-11-wireless.ssid', 'connection', 'show', 'id', 'home conn'): 'Home\n',
             ('-s', '-g', '802-11-wireless-security.psk', 'connection', 'show', 'id', 'home conn'): 'secret-home\n'}
        world = hbwlan.NmWorld({}, self.nm(t))
        aps = world.scan()
        self.assertEqual([(a['ssid'], a['bssid'], a['security']) for a in aps],
                         [('Home', 'aa:bb:cc:dd:ee:01', 'wpa2'), ('Cafe:Free', 'aa:bb:cc:dd:ee:02', 'open'),
                          ('New', 'aa:bb:cc:dd:ee:03', 'wpa3')])
        self.assertEqual(aps[0]['rcpi'], hbwlan.rcpi_of_dbm(80 / 2 - 100))
        self.assertEqual(world.passphrase(aps[0]), 'secret-home')
        self.assertIsNone(world.passphrase(aps[2]))

    def test_psk_file_first(self):
        d = tempfile.mkdtemp()
        pf = os.path.join(d, 'psk.json')
        with open(pf, 'w') as f:
            json.dump({'Home': 'from-file'}, f)
        self.assertEqual(hbwlan.NmWorld({'HOSTBRIDGE_WLAN_PSK_FILE': pf}, self.nm({})).passphrase({'ssid': 'Home'}),
                         'from-file')

    def test_real_unknown_passphrase_access_denied_and_nmcli_failure_empty_scan(self):
        ctx, ch = FakeCtx('real', tempfile.mkdtemp()), WlanCh()
        h = hbwlan.create(ctx, ch)
        h.world = hbwlan.NmWorld({}, self.nm({('-t', '-e', 'yes', '-f', 'SSID,BSSID,CHAN,SIGNAL,SECURITY', 'dev', 'wifi',
                                                 'list', '--rescan', 'auto'): 'X:AA\\:BB\\:CC\\:DD\\:EE\\:09:6:50:WPA2\n'}))
        self.assertEqual(h.request(1, hbwlan.OP_CONNECT, wlan_connect_payload('aa:bb:cc:dd:ee:09', 'X'))[0],
                         hbwlan.KErrAccessDenied)

        def boom(argv):
            raise FileNotFoundError('nmcli')
        h.world = hbwlan.NmWorld({}, boom)
        h.request(2, hbwlan.OP_SCAN, bytes(33))
        ctx.fire()
        self.assertEqual(ch.replies[-1], (2, 0, struct.pack('<H', 0)), 'no nmcli: an empty list, not a dead service')

    def test_real_data_path_from_run_sh_env(self):
        """run.sh's WLANENV (task wlan-pixel-bundle): the gateway takes the phone, gateway and DNS addresses run.sh
        gives; without HOSTBRIDGE_WLAN_TUN the log says why there is no data path"""
        ctx = FakeCtx('real', tempfile.mkdtemp(), env={'HOSTBRIDGE_WLAN_PHONE': '10.0.9.15', 'HOSTBRIDGE_WLAN_GW':
                                                       '10.0.9.1', 'HOSTBRIDGE_WLAN_DNS': '192.0.2.53'})
        h = hbwlan.create(ctx, WlanCh())
        self.assertEqual((h.gateway.phone, h.gateway.gw, h.gateway.dns), ('10.0.9.15', '10.0.9.1', ['192.0.2.53']))
        self.assertIsNone(h.tun)
        self.assertTrue(any('without HOSTBRIDGE_WLAN_TUN' in l and 'WLAN=0' in l for l in ctx.lines), ctx.lines)


class WlanLdd(unittest.TestCase):
    """our WLAN LDD (src/standins/wlanldd) against the recovered contracts: the numbers and chunk positions"""

    def test_contract_numbers_match_the_recovered_headers(self):
        src = open(os.path.join(ROOT, 'src/standins/wlanldd/wlanldd.cpp')).read()
        for k, v in (('KMgmtFastGetRxFrame', '0x0E000000'), ('KEthFastAllocTxBuffer', '0x0F000000'),
                     ('KChunkSize', '0x1d000'), ('KMgmtTxBuf', '0xdef0'), ('KMgmtXfer', '0x1c8e8'),
                     ('KStackTxArea', '0xe920')):
            self.assertRegex(src, r'%s = %s\b' % (k, v))
        self.assertIn('KStackXfer = KChunkSize - 0x6f0', src)
        # the user sides compute these from the size (wlannif 0x81e860f8, wlmserversrv): tail positions
        self.assertEqual(0x1d000 - 0xf110, 0xdef0)
        self.assertEqual(0x1d000 - 0x718, 0x1c8e8)
        self.assertIn('iParseMask = KDeviceAllowUnit;', src, 'no PDD needed')

    def test_mgmt_send_always_completes(self):
        """bug 2026-12-01: the engine's management TX (request 2) is synchronous; the LDD completed it only on error,
        so WlanServer hung in WaitForRequest after sending EAPOL message 2 and never read message 1 retries"""
        src = open(os.path.join(ROOT, 'src/standins/wlanldd/wlanldd.cpp')).read()
        case = src[src.index('case EMgmtReqSend:'):src.index('case EMgmtReqCommand:')]
        self.assertIn('Kern::RequestComplete(aT, aS,', case)
        self.assertNotRegex(case.split('Kern::RequestComplete(aT, aS,')[1], r'return r[ ;]', 'no path returns r (KErrNone = left pending)')

    def test_host_channel_closed_with_the_last_unit(self):
        """bug 2026-12-01: the engine unloads/reloads the driver when idle; each load opened a new kernel channel to
        the daemon and never closed the old one (three "wlan" channels after one daemon restart, 32 at most)"""
        src = open(os.path.join(ROOT, 'src/standins/wlanldd/wlanldd.cpp')).read()
        dtor = src[src.index('DWlanChannel::~DWlanChannel()'):src.index('TInt DWlanChannel::DoCreate')]
        self.assertIn('HbKern::Close(TheWlan.iHb)', dtor)
        self.assertIn('TheWlan.iHb = 0', dtor)

    def test_daemon_down_is_a_radio_without_networks(self):
        """2026-12-01: without the daemon InitSystem failed (-18), the engine's driver load failed and the Wi-Fi app
        searched until cancelled; now the driver loads and scans end empty (scan-completed indication) at once"""
        src = open(os.path.join(ROOT, 'src/standins/wlanldd/wlanldd.cpp')).read()
        init = src[src.index('case EMgmtReqInitSystem:'):src.index('case EMgmtReqFinitSystem:')]
        self.assertIn('Kern::RequestComplete(aT, aS, KErrNone)', init)
        cmd = src[src.index('TInt DWlanChannel::Command('):src.index('TInt DWlanChannel::InitBuffers(')]
        self.assertRegex(cmd, r'r != KErrNone && oid == KOidScan\)\s*\{\s*Kern::RequestComplete\(aT, aS, KErrNone\);'
                              r'[^}]*Indicate\(KIndScanCompleted\)')

    def test_no_large_arrays_on_the_kernel_stack(self):
        """bug 2026-12-01: a 2.5 KB TX buffer in the request path overflowed the engine thread's 4 KB supervisor
        stack (kernel FAULT, DFAR just above SVC sp, right after InitBuffers); buffers live in the radio object"""
        src = open(os.path.join(ROOT, 'src/standins/wlanldd/wlanldd.cpp')).read()
        body = src[src.index('// ---------------------------------------------------------------- DWlan'):]
        for m in re.finditer(r'^\t+TUint8 \w+\[([^\]]+)\]', body, re.M):
            size = m.group(1)
            self.assertTrue(size in ('KOidMsgLength', '9') or size.isdigit() and int(size) <= 256,
                            'local array %s on the stack' % m.group(0).strip())


if __name__ == '__main__':
    unittest.main()

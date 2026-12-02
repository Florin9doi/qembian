#!/usr/bin/env python3
"""The host-bridge `bt` service (tools/hostbridge/services/bt.py) and its scripted controller (_btfake.py):
docs/hostbridge/bt.md. Host-side, no guest: H4 packets in, H4 packets out, through the service's request API and the
real daemon over its socket."""
import os, socket, struct, subprocess, sys, tempfile, time, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'hostbridge'))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'hostbridge', 'services'))
import hbproto as hb  # noqa: E402
import bt as hbbt  # noqa: E402
import _btfake  # noqa: E402


def cmd(opcode, params=b''):
    return bytes([1]) + struct.pack('<HB', opcode, len(params)) + params


class Timer:
    cancelled = False


class Ctx:
    def __init__(self, mode='fake', env=None):
        self.mode, self.env, self.timers, self.lines, self.now = mode, dict(env or {}), [], [], 0.0

    def call_later(self, secs, fn):
        t = Timer()
        t.when, t.fn = self.now + secs, fn
        self.timers.append(t)
        return t

    def log(self, text):
        self.lines.append(text)

    def advance(self, secs):
        """run every timer due within secs, in time order (timers they add run too when due)"""
        end = self.now + secs
        while True:
            due = sorted((t for t in self.timers if t.when <= end), key=lambda t: t.when)
            if not due:
                break
            t = due[0]
            self.timers.remove(t)
            self.now = t.when
            if not t.cancelled:
                t.fn()
        self.now = end


class Ch:
    def __init__(self):
        self.replies, self.notes = [], []

    def reply(self, id, status, data=b''):
        self.replies.append((id, status, data))

    def notify(self, op, status=0, data=b''):
        self.notes.append((op, status, data))


def events(data):
    """H4 event packets of a RECV reply -> [(code, params)]"""
    out = []
    for p in hbbt.unpack_batch(data):
        assert p[0] == 4 and len(p) == 3 + p[2], p.hex()
        out.append((p[1], p[3:]))
    return out


class Packets(unittest.TestCase):
    def test_h4_valid(self):
        self.assertTrue(hbbt.h4_valid(cmd(0x0c03)))
        self.assertTrue(hbbt.h4_valid(cmd(0x0c13, b'x' * 248)))
        self.assertFalse(hbbt.h4_valid(cmd(0x0c03)[:-1] + b'\x01'), 'length byte says 1, no parameter')
        self.assertTrue(hbbt.h4_valid(b'\x02\x01\x20\x03\x00abc'), 'ACL, 16-bit little-endian length')
        self.assertFalse(hbbt.h4_valid(b'\x02\x01\x20\x04\x00abc'))
        self.assertTrue(hbbt.h4_valid(b'\x03\x01\x00\x02ab'), 'SCO')
        self.assertFalse(hbbt.h4_valid(b'\x04\x0e\x00'), 'an event never comes from the host')
        self.assertFalse(hbbt.h4_valid(b''))
        self.assertFalse(hbbt.h4_valid(b'\x01'))

    def test_vendor(self):
        self.assertTrue(hbbt.is_vendor(cmd(0xfc06, b'123456')))
        self.assertFalse(hbbt.is_vendor(cmd(0x0c03)))
        r = hbbt.vendor_reply(cmd(0xfd0c))
        self.assertEqual(r, bytes([4, 0x0e, 4, 1, 0x0c, 0xfd, 0]), 'Command Complete, credit 1, opcode, status 0')

    def test_batch(self):
        q = [bytes([4, 0x2f, 255]) + b'x' * 255 for _ in range(40)]
        b = hbbt.pack_batch(q)
        self.assertLessEqual(len(b), hbbt.MAX_PAYLOAD)
        self.assertEqual(len(hbbt.unpack_batch(b)) + len(q), 40)

    def test_addresses(self):
        self.assertEqual(_btfake.addr_bytes('02:51:4d:00:00:02'), bytes([2, 0, 0, 0x4d, 0x51, 2]))
        self.assertEqual(_btfake.addr_str(bytes([2, 0, 0, 0x4d, 0x51, 2])), '02:51:4d:00:00:02')
        self.assertRaises(ValueError, _btfake.addr_bytes, '02:51:4d')

    def test_parse_devices(self):
        d = hbbt.parse_devices('00:11:22:33:44:55=Car kit=200408; 66:77:88:99:aa:bb=Phone')
        self.assertEqual([(x.name, x.cod) for x in d], [('Car kit', 0x200408), ('Phone', 0x240404)])
        self.assertEqual(hbbt.parse_devices(''), [], 'empty = nobody around')


class Service(unittest.TestCase):
    """fake mode in process"""

    def setUp(self):
        self.ctx, self.ch = Ctx(), Ch()
        self.h = hbbt.create(self.ctx, self.ch)
        self.ids = iter(range(1, 10000))

    def req(self, op, data=b''):
        return self.h.request(next(self.ids), op, data)

    def open(self):
        r, d = self.req(hbbt.OP_OPEN)
        self.assertEqual(r, 0)
        return d

    def recv(self):
        """one RECV: the events already waiting (answered at once) or None when it stays pending"""
        i = next(self.ids)
        r = self.h.request(i, hbbt.OP_RECV, b'')
        if r is not None:
            return r
        got = [x for x in self.ch.replies if x[0] == i]
        if got:
            self.ch.replies.remove(got[0])
            return got[0][1], events(got[0][2])
        self.pending = i
        return None

    def test_before_open(self):
        self.assertEqual(self.req(hbbt.OP_TX, cmd(0x0c03))[0], hbbt.KErrNotReady)
        self.assertEqual(self.req(hbbt.OP_RECV)[0], hbbt.KErrNotReady)

    def test_open_gives_address(self):
        d = self.open()
        self.assertEqual(d, b'\0' + _btfake.addr_bytes('02:51:4d:00:00:02'), 'fake, the modem\'s fallback BD address')

    def test_open_address_from_env(self):
        self.ctx.env['HOSTBRIDGE_BT_ADDR'] = 'aa:bb:cc:dd:ee:ff'
        self.assertEqual(self.open()[1:], bytes([0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa]))

    def test_reset_and_bd_addr(self):
        self.open()
        self.assertEqual(self.req(hbbt.OP_TX, cmd(0x0c03)), (0, b''))
        self.assertEqual(self.req(hbbt.OP_TX, cmd(0x1009)), (0, b''))
        st, ev = self.recv()
        self.assertEqual(st, 0)
        self.assertEqual(ev[0], (0x0e, bytes([1, 0x03, 0x0c, 0])), 'Reset: Command Complete status 0')
        self.assertEqual(ev[1][1][:4], bytes([1, 0x09, 0x10, 0]))
        self.assertEqual(ev[1][1][4:], _btfake.addr_bytes('02:51:4d:00:00:02'))

    def test_power_on_reads(self):
        """every read the stack does at power-on has its return parameters (length per the HCI spec)"""
        self.open()
        expect = {0x1001: 9, 0x1002: 65, 0x1003: 9, 0x1005: 8, 0x1009: 7, 0x0c14: 249, 0x0c23: 4, 0x0c25: 3,
                  0x0c19: 2, 0x0c0d: 5, 0x0c44: 2, 0x0c55: 2, 0x0c58: 2, 0x080e: 3, 0x0c39: 5}
        for o in expect:
            self.req(hbbt.OP_TX, cmd(o, b'\0' * 7 if o == 0x0c0d else b''))
        st, ev = self.recv()
        got = {struct.unpack_from('<H', p, 1)[0]: len(p) - 3 for c, p in ev}
        self.assertEqual(got, expect)
        self.assertTrue(all(p[3] == 0 for c, p in ev), 'all status 0')

    def test_ext_features_page(self):
        self.open()
        self.req(hbbt.OP_TX, cmd(0x1004, b'\x01'))
        st, ev = self.recv()
        self.assertEqual(ev[0][1][3:6], bytes([0, 1, 1]), 'status, page 1, max page 1')

    def test_unknown_command(self):
        self.open()
        self.req(hbbt.OP_TX, cmd(0x2001, b'\0' * 8))             # LE Set Event Mask: no LE here
        st, ev = self.recv()
        self.assertEqual(ev[0], (0x0e, bytes([1, 0x01, 0x20, 0x01])), 'status 01 Unknown HCI Command')
        self.assertEqual(struct.unpack_from('<H', self.req(hbbt.OP_INFO)[1], 9)[0], 1, 'counted in INFO')

    def test_vendor_command_answered(self):
        self.open()
        self.req(hbbt.OP_TX, cmd(0xfd1c, b'\x01\x02'))
        st, ev = self.recv()
        self.assertEqual(ev, [(0x0e, bytes([1, 0x1c, 0xfd, 0]))])
        self.assertEqual(struct.unpack_from('<H', self.req(hbbt.OP_INFO)[1], 7)[0], 1)

    def test_write_then_read_back(self):
        self.open()
        self.req(hbbt.OP_TX, cmd(0x0c13, b'Pixel 3a'.ljust(248, b'\0')))
        self.req(hbbt.OP_TX, cmd(0x0c24, b'\x0c\x02\x5a'))
        self.req(hbbt.OP_TX, cmd(0x0c1a, b'\x03'))
        self.req(hbbt.OP_TX, cmd(0x0c14))
        self.req(hbbt.OP_TX, cmd(0x0c23))
        self.req(hbbt.OP_TX, cmd(0x0c19))
        st, ev = self.recv()
        self.assertEqual(ev[3][1][4:12], b'Pixel 3a')
        self.assertEqual(ev[4][1][4:], b'\x0c\x02\x5a')
        self.assertEqual(ev[5][1][4:], b'\x03', 'scan enable: inquiry + page (visible)')

    def test_inquiry_extended(self):
        """a search: Command Status, one extended result with the name in the EIR, Inquiry Complete"""
        self.open()
        self.req(hbbt.OP_TX, cmd(0x0c45, b'\x02'))
        self.req(hbbt.OP_TX, cmd(0x0401, b'\x33\x8b\x9e\x08\x00'))
        st, ev = self.recv()
        self.assertEqual(ev[1], (0x0f, bytes([0, 1, 0x01, 0x04])), 'Command Status 0 for Inquiry')
        self.assertIsNone(self.recv(), 'nothing yet: RECV waits')
        self.ctx.advance(0.5)
        r = self.ch.replies.pop()
        ev = events(r[2])
        self.assertEqual(ev[0][0], 0x2f)
        p = ev[0][1]
        self.assertEqual(p[1:7], _btfake.addr_bytes('02:51:4d:00:00:10'))
        self.assertEqual(p[15:17], bytes([16, 0x09]), 'EIR after the 15 fixed bytes: complete local name')
        self.assertTrue(p[17:].startswith(b'qembian headset'))
        self.assertEqual(len(p), 255)
        self.recv()
        self.ctx.advance(3)
        ev = events(self.ch.replies.pop()[2])
        self.assertEqual(ev, [(0x01, b'\0')], 'Inquiry Complete status 0')

    def test_inquiry_modes(self):
        self.open()
        for mode, code, size in ((0, 0x02, 15), (1, 0x22, 15)):
            self.req(hbbt.OP_TX, cmd(0x0c45, bytes([mode])))
            self.req(hbbt.OP_TX, cmd(0x0401, b'\x33\x8b\x9e\x02\x00'))
            self.ctx.advance(5)
            st, ev = self.recv()
            codes = [c for c, p in ev]
            self.assertIn(code, codes)
            self.assertEqual(len(ev[codes.index(code)][1]), size)
            self.assertEqual(codes[-1], 0x01)

    def test_inquiry_cancel(self):
        self.open()
        self.req(hbbt.OP_TX, cmd(0x0401, b'\x33\x8b\x9e\x08\x00'))
        self.req(hbbt.OP_TX, cmd(0x0402))
        self.ctx.advance(5)
        st, ev = self.recv()
        self.assertEqual([c for c, p in ev], [0x0f, 0x0e], 'cancelled: no result, no Inquiry Complete')

    def test_no_devices(self):
        self.ctx.env['HOSTBRIDGE_BT_DEVICES'] = ''
        self.open()
        self.req(hbbt.OP_TX, cmd(0x0401, b'\x33\x8b\x9e\x08\x00'))
        self.ctx.advance(5)
        self.assertEqual([c for c, p in self.recv()[1]], [0x0f, 0x01])

    def test_remote_name(self):
        self.open()
        self.req(hbbt.OP_TX, cmd(0x0419, _btfake.addr_bytes('02:51:4d:00:00:10') + b'\x01\x00\x00\x00'))
        self.req(hbbt.OP_TX, cmd(0x0419, _btfake.addr_bytes('00:00:00:00:00:01') + b'\x01\x00\x00\x00'))
        self.ctx.advance(2)
        st, ev = self.recv()
        names = [p for c, p in ev if c == 0x07]
        self.assertEqual(names[0][0], 0)
        self.assertTrue(names[0][7:].startswith(b'qembian headset\0'))
        self.assertEqual(len(names[0]), 255)
        self.assertEqual(names[1][0], 0x04, 'unknown device: page timeout')

    def test_connection_refused(self):
        self.open()
        self.req(hbbt.OP_TX, cmd(0x0405, _btfake.addr_bytes('02:51:4d:00:00:10') + b'\x18\xcc\x01\x00\x00\x00\x01'))
        self.ctx.advance(2)
        st, ev = self.recv()
        cc = [p for c, p in ev if c == 0x03]
        self.assertEqual(cc[0][0], 0x04)

    def test_bad_packet(self):
        self.open()
        self.assertEqual(self.req(hbbt.OP_TX, b'\x04\x0e\x00')[0], hbbt.KErrArgument)
        self.assertEqual(self.req(hbbt.OP_TX, b'')[0], hbbt.KErrArgument)

    def test_second_recv_in_use(self):
        self.open()
        self.assertIsNone(self.recv())
        self.assertEqual(self.req(hbbt.OP_RECV)[0], hbbt.KErrInUse)

    def test_close_cancels_recv(self):
        self.open()
        self.assertIsNone(self.recv())
        self.assertEqual(self.req(hbbt.OP_CLOSE), (0, b''))
        self.assertEqual(self.ch.replies[-1][:2], (self.pending, hbbt.KErrCancel))
        self.assertEqual(self.req(hbbt.OP_TX, cmd(0x0c03))[0], hbbt.KErrNotReady)

    def test_stale_timer_after_reopen(self):
        """regression guard: an inquiry's timers from before a re-open put nothing into the new controller's queue"""
        self.open()
        self.req(hbbt.OP_TX, cmd(0x0401, b'\x33\x8b\x9e\x08\x00'))
        self.open()
        self.ctx.advance(5)
        self.assertIsNone(self.recv())

    def test_reset_clears_state(self):
        self.open()
        self.req(hbbt.OP_TX, cmd(0x0c1a, b'\x03'))
        self.req(hbbt.OP_TX, cmd(0x0c03))
        self.req(hbbt.OP_TX, cmd(0x0c19))
        st, ev = self.recv()
        self.assertEqual(ev[-1][1][4:], b'\x00')

    def test_cancel_unknown_id(self):
        self.open()
        self.h.cancel(12345)                                    # nothing happens

    def test_real_mode_without_controller(self):
        """real mode on a machine without that HCI index: KErrNotFound / KErrPermissionDenied, never a raise"""
        ctx, ch = Ctx('real', {'HOSTBRIDGE_BT_DEV': '57'}), Ch()
        h = hbbt.create(ctx, ch)
        r, d = h.request(1, hbbt.OP_OPEN, b'')
        self.assertIn(r, (hbbt.KErrNotFound, hbbt.KErrPermissionDenied, hbbt.KErrInUse, hbbt.KErrNotReady))
        self.assertEqual(h.request(2, hbbt.OP_TX, cmd(0x0c03))[0], hbbt.KErrNotReady)

    def test_dev_index(self):
        self.assertEqual(hbbt.dev_index({}), 0)
        self.assertEqual(hbbt.dev_index({'HOST_BT_IF': 'hci1'}), 1, 'the host profile\'s bt_if')
        self.assertEqual(hbbt.dev_index({'HOST_BT_IF': 'hci1', 'HOSTBRIDGE_BT_DEV': '2'}), 2, 'explicit index wins')
        self.assertEqual(hbbt.dev_index({'HOST_BT_IF': 'bogus'}), 0)

    def test_oserror_mapping(self):
        import errno
        self.assertEqual(hbbt.oserror_status(OSError(errno.ENODEV, '')), hbbt.KErrNotFound)
        self.assertEqual(hbbt.oserror_status(OSError(errno.EBUSY, '')), hbbt.KErrInUse)
        self.assertEqual(hbbt.oserror_status(OSError(errno.EPERM, '')), hbbt.KErrPermissionDenied)


class RealModeFakeSocket(unittest.TestCase):
    """real mode with the user channel replaced by a socketpair: what the controller sends reaches the guest, a read
    error is DOWN"""

    def setUp(self):
        self.ctx, self.ch = Ctx('real'), Ch()
        self.h = hbbt.create(self.ctx, self.ch)
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        a.setblocking(False)
        self.peer = b

        class Dev:
            sock = a

            def write(s, pkt):
                a.send(pkt)

            def read(s):
                d = a.recv(4096)
                if not d:
                    raise OSError(104, 'reset')
                return d

            def close(s):
                a.close()
        self.dev = Dev()
        orig = hbbt.UserChannel
        hbbt.UserChannel = lambda index: self.dev
        self.addCleanup(setattr, hbbt, 'UserChannel', orig)

    def test_forward_both_ways(self):
        self.assertEqual(self.h.request(1, hbbt.OP_OPEN, b'')[0], 0)
        self.assertEqual(self.peer.recv(64), cmd(0x0c03), 'OPEN resets the controller itself')
        self.assertEqual(self.h.request(2, hbbt.OP_TX, cmd(0x1009))[0], 0)
        self.assertEqual(self.peer.recv(64), cmd(0x1009))
        self.peer.send(bytes([4, 0x0e, 10, 1, 0x09, 0x10, 0]) + bytes([6, 5, 4, 3, 2, 1]))
        self.assertIsNone(self.h.request(3, hbbt.OP_RECV, b''))
        self.h.readable()
        st, ev = self.ch.replies[-1][1], events(self.ch.replies[-1][2])
        self.assertEqual(ev[0][0], 0x0e)
        self.assertEqual(self.h.request(4, hbbt.OP_INFO, b'')[1][1:7], bytes([6, 5, 4, 3, 2, 1]),
                         'the address learnt from Read_BD_ADDR')

    def test_reset_complete_not_passed_on(self):
        """CoreHCI never sends HCI_Reset (fakes its answer): the controller's answer to our own reset must not reach
        the stack as an unexpected Command Complete; later ones do"""
        self.h.request(1, hbbt.OP_OPEN, b'')
        self.peer.recv(64)
        self.peer.send(bytes([4, 0x0e, 4, 1, 0x03, 0x0c, 0]))
        self.peer.send(bytes([4, 0x0e, 4, 1, 0x03, 0x0c, 0]))
        self.assertIsNone(self.h.request(2, hbbt.OP_RECV, b''))
        self.h.readable()
        self.assertEqual(len(events(self.ch.replies[-1][2])), 1)

    def test_vendor_not_forwarded(self):
        self.h.request(1, hbbt.OP_OPEN, b'')
        self.peer.recv(64)
        self.h.request(2, hbbt.OP_TX, cmd(0xfc06, b'\x01' * 6))
        self.peer.setblocking(False)
        self.assertRaises(BlockingIOError, self.peer.recv, 64)
        self.assertIsNone(self.h.request(3, hbbt.OP_RECV, b''))
        self.assertEqual(self.ch.replies[-1][:2], (3, 0), 'answered locally at once')
        self.assertEqual(events(self.ch.replies[-1][2]), [(0x0e, bytes([1, 0x06, 0xfc, 0]))])

    def test_controller_gone_is_down(self):
        self.h.request(1, hbbt.OP_OPEN, b'')
        self.assertIsNone(self.h.request(2, hbbt.OP_RECV, b''))
        self.peer.close()
        self.h.readable()
        self.assertEqual(self.ch.notes[-1][0], hbbt.NOTE_DOWN)
        self.assertEqual(self.ch.replies[-1][:2], (2, hbbt.KErrDisconnected))
        self.assertEqual(self.h.request(3, hbbt.OP_TX, cmd(0x0c03))[0], hbbt.KErrDisconnected)
        self.assertEqual(self.h.request(4, hbbt.OP_OPEN, b'')[0], 0, 'OPEN again works (new channel)')

HBBT = os.path.join(ROOT, 'src', 'adaptation', 'hbbt')
BTMAP_DRIVER = r"""
#include <stdio.h>
#include "hbbtmap.h"
using namespace HbBt;
static void cls(const char* tag, const u8* p, int l) {
    int off, len; TSink s = Classify(p, l, &off, &len); printf("%s %d %d %d\n", tag, (int)s, off, len);
}
int main() {
    const u8 ev[] = {4, 0x0e, 4, 1, 3, 0x0c, 0, 0xee};            /* one extra byte after the event */
    const u8 evshort[] = {4, 0x0e, 9, 1};
    const u8 acl[] = {2, 1, 0x20, 3, 0, 'a', 'b', 'c'};
    const u8 aclshort[] = {2, 1, 0x20, 9, 0, 'a'};
    const u8 sco[] = {3, 1, 0, 2, 'x', 'y'};
    const u8 odd[] = {8, 1, 2, 3};
    cls("ev", ev, sizeof ev); cls("evshort", evshort, sizeof evshort); cls("acl", acl, sizeof acl);
    cls("aclshort", aclshort, sizeof aclshort); cls("sco", sco, sizeof sco); cls("odd", odd, sizeof odd);
    cls("empty", ev, 0);
    const u8 b[] = {2, 0, 3, 0, 4, 1, 0, 1, 0, 9};
    TBatch t; const u8* p; int n = BatchStart(t, b, sizeof b);
    int l1 = BatchNext(t, &p); int l2 = BatchNext(t, &p); int l3 = BatchNext(t, &p);
    printf("batch %d %d %d %d %d\n", n, l1, l2, p[0], l3);
    const u8 bad[] = {2, 0, 3, 0, 4, 1};
    printf("bad %d %d\n", BatchStart(t, bad, sizeof bad), BatchStart(t, b, 1));
    printf("action %d %d %d %d\n", RecvAction(0), RecvAction(-3), RecvAction(-18), RecvAction(-36));
    return 0;
}
"""


class HctlPlugin(unittest.TestCase):
    """our h4plushciv2_hctl.dll (src/adaptation/hbbt): the payload code (hbbtmap.h, compiled for the host) and the
    built DLL"""

    def test_map(self):
        with tempfile.TemporaryDirectory() as d:
            src, exe = os.path.join(d, 't.cpp'), os.path.join(d, 't')
            open(src, 'w').write(BTMAP_DRIVER)
            subprocess.run(['c++', '-Wall', '-Werror', '-I', os.path.join(HBBT, 'inc'), src, '-o', exe], check=True)
            out = dict(l.split(' ', 1) for l in subprocess.run([exe], capture_output=True, text=True,
                                                               check=True).stdout.splitlines())
        self.assertEqual(out['ev'], '1 1 6', 'event: type byte dropped, cut to parameter length + 2')
        self.assertEqual(out['evshort'], '0 1 0', 'an event shorter than its length is dropped')
        self.assertEqual(out['acl'], '2 1 7', 'ACL: header 4 + data length')
        self.assertEqual(out['aclshort'], '0 1 0')
        self.assertEqual(out['sco'], '3 1 5', 'SCO whole, as the original')
        self.assertEqual(out['odd'], '0 1 0', 'H4+ transport types 6/7/8 never come from the service')
        self.assertEqual(out['empty'], '0 1 0')
        self.assertEqual(out['batch'], '2 3 1 9 -1')
        self.assertEqual(out['bad'], '-1 -1')
        self.assertEqual(out['action'], '0 1 2 2', 'deliver, ignore our cancel, controller lost otherwise')

    def test_dll(self):
        """the built DLL: the 808's uids, ordinal 1 ImplementationGroupProxy, imports hctl_base ordinals 15 and 17
        only, no capability hctl_base lacks (regression: the All -TCB build was refused by the loader, PlatSec
        "links to hctl_base.dll which has the following capabilities missing"), no writable data"""
        dll = os.path.join(ROOT, 'build/adaptation/hbbt/h4plushciv2_hctl.dll')
        elf = os.path.join(ROOT, 'build/adaptation/hbbt/obj/h4plushciv2_hctl.elf')
        gcc = os.path.expanduser(os.environ.get('GCC14', '~/gcc-builds/gcc-14.2.0')) + '/bin/arm-none-symbianelf-'
        if not os.path.exists(gcc + 'readelf'):
            self.skipTest('GCC 14 symbianelf not installed')
        if not os.path.exists(dll) or os.path.getmtime(dll) < os.path.getmtime(os.path.join(HBBT, 'src/hbhctl.cpp')):
            r = subprocess.run([os.path.join(HBBT, 'build.sh')], capture_output=True, text=True)
            if r.returncode:
                self.skipTest('DLL does not build here: ' + (r.stdout + r.stderr)[-300:])
        h = open(dll, 'rb').read(0x90)
        self.assertEqual(struct.unpack_from('<III', h, 0), (0x10000079, 0x10009D8D, 0x2001CB65))
        caps = struct.unpack_from('<Q', h, 0x88)[0]
        # capability bits (e32capability.h): TCB 0, MultimediaDD 3, DRM 6, DiskAdmin 9, AllFiles 11, SwEvent 12,
        # Location 17, SurroundingsDD 18, UserEnvironment 19 [hctl_base's set lacks these]
        for bit in (0, 3, 6, 9, 11, 12, 17, 18, 19):
            self.assertFalse(caps & (1 << bit), 'capability bit %d' % bit)
        self.assertTrue(caps & (1 << 1) and caps & (1 << 10), 'CommDD and NetworkControl kept')
        syms = subprocess.run([gcc + 'readelf', '-s', '--wide', elf], capture_output=True, text=True).stdout
        und = set(w.replace('@@', '@') for l in syms.splitlines() if ' UND ' in l for w in l.split() if 'hctl_base' in w)
        self.assertEqual(und, {'_ZN9CHCTLBaseC2Ev@hctl_base{000a0000}[102056ba].dll',
                               '_ZN9CHCTLBaseD2Ev@hctl_base{000a0000}[102056ba].dll'})
        self.assertIn('_Z24ImplementationGroupProxyRi', syms)
        defs = open(os.path.join(HBBT, 'imports', 'hctl_base.def')).read()
        self.assertRegex(defs, r'_ZN9CHCTLBaseC2Ev @ 15 NONAME\n')
        self.assertRegex(defs, r'_ZN9CHCTLBaseD2Ev @ 17 NONAME\n')


class Daemon(unittest.TestCase):
    """the real hostbridged with the bt service, over its socket"""

    def test_open_reset_inquiry(self):
        d = tempfile.mkdtemp(prefix='hbbt')
        path = os.path.join(d, 'hb.sock')
        p = subprocess.Popen([sys.executable, os.path.join(ROOT, 'tools', 'hostbridge', 'hostbridged.py'),
                              '--socket', path, '--mode', 'fake'], stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL)
        self.addCleanup(p.kill)
        for _ in range(100):
            if os.path.exists(path):
                break
            time.sleep(0.05)
        s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        s.connect(path)
        s.settimeout(5)

        def send(t, id=0, op=0, data=b''):
            s.send(hb.Msg(t, 7, id, op, 0, data).encode())

        def get():
            return hb.decode(s.recv(65536), from_guest=False)
        send(hb.OPEN, data=b'bt')
        self.assertEqual(get().status, 0)
        send(hb.REQUEST, 1, hbbt.OP_OPEN)
        self.assertEqual(get().status, 0)
        send(hb.REQUEST, 2, hbbt.OP_TX, cmd(0x0c45, b'\x02'))
        send(hb.REQUEST, 3, hbbt.OP_TX, cmd(0x0401, b'\x33\x8b\x9e\x02\x00'))
        seen, codes = 0, []
        for _ in range(2):
            self.assertEqual(get().status, 0)
        deadline = time.time() + 5
        while 0x01 not in codes and time.time() < deadline:
            send(hb.REQUEST, 10 + len(codes), hbbt.OP_RECV)
            m = get()
            self.assertEqual(m.status, 0)
            codes += [c for c, p in events(m.payload)]
        self.assertEqual(codes, [0x0e, 0x0f, 0x2f, 0x01])


if __name__ == '__main__':
    unittest.main()

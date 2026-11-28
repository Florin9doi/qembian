#!/usr/bin/env python3
"""syborg-pointer multitouch (2026-11-28) end to end on the QEMU device: QEMU in qtest mode (no CPU runs), fingers
injected as QEMU input-layer multitouch events (QMP input-send-event "mtt": the same per-finger path the Android
app's JNI calls, syborg_pointer_touch), the device's FIFO read back through its registers (LATCH, X, Y, SLOT,
FLAGS, CAPS) as exyin reads it."""
import json, os, socket, subprocess, tempfile, time, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
QEMU = os.path.join(ROOT, 'build/qemu-modern/build/qemu-system-arm')
BASE = 0xc0004000
REG = dict(count=2, x=3, y=4, buttons=6, int_enable=7, caps=10, slot=11, flags=14, latch=1)
DOWN, UP, MOVE, CANCEL = 1, 2, 4, 16


class Qemu:
    def __init__(self):
        self.dir = tempfile.mkdtemp()
        qmp = os.path.join(self.dir, 'qmp')
        self.p = subprocess.Popen([QEMU, '-M', 'syborg', '-audio', 'none', '-accel', 'qtest', '-qtest', 'stdio', '-display', 'none',
                                   '-nodefaults', '-global', 'syborg-pointer.input=on', '-qmp', 'unix:%s,server=on,wait=off' % qmp],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        for _ in range(100):
            if os.path.exists(qmp):
                break
            time.sleep(0.05)
        self.q = socket.socket(socket.AF_UNIX)
        self.q.connect(qmp)
        self.f = self.q.makefile('rw')
        self.f.readline()
        self.qmp('qmp_capabilities')

    def qmp(self, cmd, **args):
        self.f.write(json.dumps({'execute': cmd, 'arguments': args}) + '\n')
        self.f.flush()
        while True:
            r = json.loads(self.f.readline())
            if 'return' in r or 'error' in r:
                return r

    def qt(self, line):
        self.p.stdin.write(line + '\n')
        self.p.stdin.flush()
        while True:
            r = self.p.stdout.readline().strip()
            if r.startswith('OK') or r.startswith('FAIL'):
                return r

    def rd(self, reg):
        return int(self.qt('readl 0x%x' % (BASE + 4 * REG[reg])).split()[1], 16)

    def wr(self, reg, v):
        self.qt('writel 0x%x 0x%x' % (BASE + 4 * REG[reg], v))

    def fingers(self, *evs):
        """evs: (kind, slot, x, y) with kind begin/update/end/cancel; one report (one sync)"""
        events = []
        for kind, slot, x, y in evs:
            events.append({'type': 'mtt', 'data': {'type': kind, 'slot': slot, 'tracking-id': slot, 'axis': 'x', 'value': 0}})
            if x is not None:
                events.append({'type': 'mtt', 'data': {'type': 'data', 'slot': slot, 'tracking-id': slot, 'axis': 'x', 'value': x}})
                events.append({'type': 'mtt', 'data': {'type': 'data', 'slot': slot, 'tracking-id': slot, 'axis': 'y', 'value': y}})
        r = self.qmp('input-send-event', events=events)
        assert 'return' in r, r

    def drain(self):
        out = []
        while self.rd('count'):
            self.wr('latch', 1)
            out.append((self.rd('flags') & 0x1f, self.rd('slot'), self.rd('x'), self.rd('y')))
        return out

    def close(self):
        self.f.close()
        self.q.close()
        self.p.kill()
        self.p.wait()
        self.p.stdin.close()
        self.p.stdout.close()


@unittest.skipUnless(os.path.exists(QEMU), 'QEMU not built')
class PointerMultitouch(unittest.TestCase):
    def setUp(self):
        self.q = Qemu()

    def tearDown(self):
        self.q.close()

    def test_caps_report_several_slots(self):
        self.assertGreaterEqual(self.q.rd('caps') >> 8, 2)

    def test_two_fingers_keep_their_slots(self):
        q = self.q
        q.fingers(('begin', 0, 1000, 2000))
        q.fingers(('begin', 1, 9000, 9000))
        q.fingers(('update', 1, 9100, 9200))
        q.fingers(('end', 0, None, None))
        q.fingers(('end', 1, None, None))
        ev = q.drain()
        flags = [(f & ~8, s) for f, s, _, _ in ev]
        self.assertEqual(flags[0], (DOWN, 0))
        self.assertEqual(flags[1], (DOWN, 1))
        self.assertIn((UP, 0), flags)
        self.assertEqual(flags[-1], (UP, 1))
        self.assertEqual(ev[0][2:], (1000, 2000))
        self.assertEqual(ev[1][2:], (9000, 9000))
        self.assertEqual(sum(1 for f, s in flags if f == DOWN), 2)        # no extra presses (phantom taps)

    def test_cancel(self):
        q = self.q
        q.fingers(('begin', 2, 500, 500))
        q.fingers(('cancel', 2, None, None))
        ev = q.drain()
        self.assertEqual([(f, s) for f, s, _, _ in ev], [(DOWN, 2), (UP | CANCEL, 2)])

    def test_single_touch_path_unchanged(self):
        q = self.q
        q.qmp('input-send-event', events=[{'type': 'abs', 'data': {'axis': 'x', 'value': 300}},
                                          {'type': 'abs', 'data': {'axis': 'y', 'value': 400}},
                                          {'type': 'btn', 'data': {'button': 'left', 'down': True}}])
        q.qmp('input-send-event', events=[{'type': 'btn', 'data': {'button': 'left', 'down': False}}])
        ev = q.drain()
        self.assertEqual([(f & ~8, s) for f, s, _, _ in ev], [(DOWN, 0), (UP, 0)])


if __name__ == '__main__':
    unittest.main()

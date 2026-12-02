#!/usr/bin/env python3
"""Host-bridge `sensors` (docs/hostbridge/sensors.md "As built", hack H-sensors-hostbridge):
- the payload mapping our SSYs use (src/adaptation/hbsensors/inc/hbsensorsmap.h, compiled for the host): orientation
  bands, sample parsing, proximity/light mapping, subscription combining;
- tools/hostbridge/services/sensors.py in fake mode (sensors.json: defaults, on-change and periodic samples, READ, LIST,
  READY, errors) and in real mode against a fake D-Bus (iio-sensor-proxy: claims, PropertiesChanged, orientation ->
  vector, light units, re-claim after a proxy restart, no bus = no sensors and a retry);
- the minimal D-Bus client: wire format round trips, AUTH + Hello over a socket pair;
- the built SSYs (uids, no writable data, calls through the server's callback kept virtual) and the profile entries.
  python3 tests/hostbridge_sensors_test.py"""
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HBSENSORS = os.path.join(ROOT, 'src/adaptation/hbsensors')
sys.path.insert(0, os.path.join(ROOT, 'tools/hostbridge/services'))
import sensors as S  # noqa: E402

MAP_DRIVER = r'''
#include <stdio.h>
#include "hbsensorsmap.h"
using namespace HbSensors;
int main() {
    printf("ori %d %d %d %d %d %d %d\n", Orientation(0, 1000, 0), Orientation(1000, 0, 0), Orientation(-1000, 0, 0),
           Orientation(0, -1000, 0), Orientation(0, 0, 1000), Orientation(0, 0, -1000), Orientation(0, 0, 0));
    printf("bands %d %d %d %d\n", Orientation(700, 710, 0), Orientation(710, 700, 0), Orientation(300, 900, 400),
           Orientation(100, 200, 900));
    unsigned char b[40];
    Put32(b, 1); Put32(b + 4, 1); Put32(b + 8, 0x89abcdef); Put32(b + 12, 0x01234567);
    for (int i = 0; i < 6; i++) Put32(b + 16 + 4 * i, (unsigned)(i - 3) * 1000u);
    TSample s;
    int r = ParseSample(b, 40, s);
    printf("parse %d %u %u %llx %d %d %d\n", r, s.iSensor, s.iFlags, (unsigned long long)s.iTimeUs, s.iV[0], s.iV[3], s.iV[5]);
    printf("short %d\n", ParseSample(b, 39, s));
    printf("prox %d %d\n", ProximityState(0), ProximityState(1));
    printf("light %d %d %d\n", LightLevel(-5), LightLevel(60), LightLevel(250));
    printf("scaled %d %d %d\n", AccelScaled(5000), AccelScaled(-5000), AccelScaled(981));
    printf("period %u %u %u\n", PeriodMs(40), PeriodMs(100), PeriodMs(0));
    printf("combine %d %d %d %d %d %d\n", Combine(-1, -1), Combine(-1, 0), Combine(0, 25), Combine(25, 0),
           Combine(25, 10), Combine(10, -1));
    return 0;
}
'''


class SensorsMapping(unittest.TestCase):
    def test_mapping(self):
        with tempfile.TemporaryDirectory() as d:
            src, exe = os.path.join(d, 't.cpp'), os.path.join(d, 't')
            open(src, 'w').write(MAP_DRIVER)
            subprocess.run(['c++', '-Wall', '-Werror', '-I', os.path.join(HBSENSORS, 'inc'), src, '-o', exe], check=True)
            out = dict(l.split(' ', 1) for l in subprocess.run([exe], capture_output=True, text=True,
                                                               check=True).stdout.splitlines())
        self.assertEqual(out['ori'], '1 4 3 2 5 6 0',
                         'portrait DisplayUp, Turn view (+x) DisplayRightUp, -x LeftUp, -y Down, +z Upwards, -z '
                         'Downwards, zero undefined')
        self.assertEqual(out['bands'], '1 4 1 5', 'the dominant axis wins; z dominant = face up')
        self.assertEqual(out['parse'], '0 1 1 123456789abcdef -3000 0 2000')
        self.assertEqual(out['short'], '-1')
        self.assertEqual(out['prox'], '1 2', 'far = EProximityIndiscernible, near = EProximityDiscernible')
        self.assertEqual(out['light'], '0 60 100')
        self.assertEqual(out['scaled'], '2000 -2000 981', 'clamped to the scaled range +-2000')
        self.assertEqual(out['period'], '25 10 0')
        self.assertEqual(out['combine'], '-1 0 25 25 10 10', 'streams beat on-change, the shortest period wins')


class FakeTimer:
    cancelled = False


class Ctx:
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
        due, self.timers = [t for t in self.timers if t.secs <= max_secs], [t for t in self.timers if t.secs > max_secs]
        for t in due:
            if not t.cancelled:
                t.fn()


class Ch:
    def __init__(self):
        self.notes = []

    def notify(self, op, status=0, payload=b''):
        self.notes.append((op, status, payload))

    def samples(self, sensor=None):
        out = [S.unpack_sample(p) for op, st, p in self.notes if op == S.OP_SAMPLE]
        return [s for s in out if sensor is None or s['sensor'] == sensor]


def sub(sensor, period=0):
    return struct.pack('<II', sensor, period)


class SensorsFake(unittest.TestCase):
    def setUp(self):
        S.HUBS.clear()
        self.tmp = tempfile.TemporaryDirectory()
        self.d = self.tmp.name
        self.ctx = Ctx('fake', self.d)
        self.file = os.path.join(self.d, 'sensors.json')

    def tearDown(self):
        self.tmp.cleanup()

    def open(self):
        ch = Ch()
        h = S.create(self.ctx, ch)
        return h, ch

    def test_ready_and_list(self):
        h, ch = self.open()
        self.ctx.fire(0)
        self.assertEqual(ch.notes[0][0], S.OP_READY)
        self.assertEqual(struct.unpack('<I', ch.notes[0][2])[0], 31, 'fake mode: all five sensors')
        st, p = h.request(1, S.OP_LIST, b'')
        self.assertEqual((st, struct.unpack('<I', p)[0]), (0, 31))

    def test_defaults(self):
        h, _ = self.open()
        st, p = h.request(1, S.OP_READ, struct.pack('<I', S.ACCEL))
        self.assertEqual(st, 0)
        self.assertEqual(S.unpack_sample(p)['v'][:3], [0, 1000, 0], 'portrait upright')
        self.assertEqual(S.unpack_sample(h.request(1, S.OP_READ, struct.pack('<I', S.PROX))[1])['v'][0], 0, 'far')
        lv = S.unpack_sample(h.request(1, S.OP_READ, struct.pack('<I', S.LIGHT))[1])['v']
        self.assertEqual(lv[:2], [200, 60], '200 lux = level Light')

    def test_on_change_subscription(self):
        h, ch = self.open()
        self.assertEqual(h.request(1, S.OP_SUBSCRIBE, sub(S.ACCEL)), (0, b''))
        self.ctx.fire(0)
        self.assertEqual([s['v'][:3] for s in ch.samples(S.ACCEL)], [[0, 1000, 0]], 'one sample at once')
        self.ctx.fire(1)                          # a poll without a change: nothing
        self.assertEqual(len(ch.samples(S.ACCEL)), 1)
        S.write_fake(self.file, {'accel': [1000, 0, 0]})
        os.utime(self.file, ns=(1, 12345))        # a different mtime even within the clock's granularity
        self.ctx.fire(1)
        self.assertEqual(ch.samples(S.ACCEL)[-1]['v'][:3], [1000, 0, 0], 'Turn view arrives')
        self.assertTrue(ch.samples(S.ACCEL)[-1]['valid'])
        self.assertEqual(len(ch.samples(S.PROX)), 0, 'not subscribed: no proximity samples')

    def test_periodic_subscription_and_unsubscribe(self):
        h, ch = self.open()
        h.request(1, S.OP_SUBSCRIBE, sub(S.ACCEL, 25))
        self.ctx.fire(0)                          # first tick at once
        self.ctx.fire(1)
        self.ctx.fire(1)
        self.assertEqual(len(ch.samples(S.ACCEL)), 3, 'a sample per period, changed or not')
        self.assertEqual(h.request(1, S.OP_UNSUBSCRIBE, struct.pack('<I', S.ACCEL)), (0, b''))
        self.ctx.fire(1)
        self.assertEqual(len(ch.samples(S.ACCEL)), 3, 'none after unsubscribe')

    def test_resubscribe_replaces_period(self):
        h, ch = self.open()
        h.request(1, S.OP_SUBSCRIBE, sub(S.ACCEL, 25))
        h.request(2, S.OP_SUBSCRIBE, sub(S.ACCEL, 0))
        self.ctx.fire(0)
        self.ctx.fire(1)
        self.ctx.fire(1)
        self.assertEqual(len(ch.samples(S.ACCEL)), 1, 'the periodic timer of the first subscription is gone')

    def test_period_floor(self):
        h, _ = self.open()
        h.request(1, S.OP_SUBSCRIBE, sub(S.ACCEL, 1))
        self.assertEqual(h.subs[S.ACCEL], S.MIN_PERIOD_MS)

    def test_prox_light_heading(self):
        h, ch = self.open()
        for s in (S.PROX, S.LIGHT, S.COMPASS, S.MAG):
            h.request(1, S.OP_SUBSCRIBE, sub(s))
        self.ctx.fire(0)
        S.write_fake(self.file, {'prox': 1, 'lux': 20000, 'heading': 90})
        self.ctx.fire(1)
        self.assertEqual(ch.samples(S.PROX)[-1]['v'][0], 1)
        self.assertEqual(ch.samples(S.LIGHT)[-1]['v'][:2], [20000, 100])
        self.assertEqual(ch.samples(S.COMPASS)[-1]['v'][0], 90)
        self.assertEqual(len(ch.samples(S.MAG)), 2, 'the magnetometer follows the heading')

    def test_two_channels_share_state(self):
        h1, ch1 = self.open()
        h2, ch2 = self.open()
        h1.request(1, S.OP_SUBSCRIBE, sub(S.ACCEL))
        h2.request(1, S.OP_SUBSCRIBE, sub(S.PROX))
        self.ctx.fire(0)
        S.write_fake(self.file, {'accel': [-1000, 0, 0], 'prox': 1})
        self.ctx.fire(1)
        self.assertEqual(ch1.samples(S.ACCEL)[-1]['v'][:3], [-1000, 0, 0])
        self.assertEqual(ch1.samples(S.PROX), [])
        self.assertEqual(ch2.samples(S.PROX)[-1]['v'][0], 1)

    def test_errors(self):
        h, _ = self.open()
        self.assertEqual(h.request(1, 99, b''), (S.KErrNotSupported, b''))
        self.assertEqual(h.request(1, S.OP_SUBSCRIBE, struct.pack('<I', 1)), (S.KErrArgument, b''), 'short payload')
        self.assertEqual(h.request(1, S.OP_READ, b''), (S.KErrArgument, b''))
        self.assertEqual(h.request(1, S.OP_SUBSCRIBE, sub(3)), (S.KErrArgument, b''), 'not a sensor bit')
        self.assertEqual(h.request(1, S.OP_UNSUBSCRIBE, struct.pack('<I', S.LIGHT)), (0, b''), 'twice is fine')
        self.assertEqual(h.request(1, S.OP_UNSUBSCRIBE, struct.pack('<I', S.LIGHT)), (0, b''))

    def test_bad_json_keeps_defaults(self):
        open(self.file, 'w').write('{not json')
        h, _ = self.open()
        self.assertEqual(S.unpack_sample(h.request(1, S.OP_READ, struct.pack('<I', S.ACCEL))[1])['v'][:3], [0, 1000, 0])

    def test_close_stops_polling(self):
        h, ch = self.open()
        h.request(1, S.OP_SUBSCRIBE, sub(S.ACCEL, 25))
        h.close()
        self.ctx.fire(1)
        self.ctx.fire(1)
        self.assertEqual(ch.samples(), [])
        self.assertEqual(S.hub_for(self.ctx).handlers, [])

    def test_write_fake_accel_merges(self):
        S.write_fake(self.file, {'prox': 1})
        S.write_fake_accel(self.d, (1000, 0, 0))
        self.assertEqual(json.load(open(self.file)), {'prox': 1, 'accel': [1000, 0, 0]})

    def test_env_override(self):
        other = os.path.join(self.d, 'other.json')
        S.write_fake(other, {'lux': 3})
        ctx = Ctx('fake', self.d, {'HOSTBRIDGE_SENSORS_FILE': other})
        h = S.create(ctx, Ch())
        self.assertEqual(S.unpack_sample(h.request(1, S.OP_READ, struct.pack('<I', S.LIGHT))[1])['v'][:2], [3, 0])


class Scaling(unittest.TestCase):
    def test_lux_level_edges(self):
        self.assertEqual([S.lux_level(x) for x in (0, 1, 4.9, 5, 49, 50, 199, 200, 999, 1000, 9999, 10000, 100000)],
                         [0, 0, 0, 20, 20, 40, 40, 60, 60, 80, 80, 100, 100])

    def test_orientation_strings(self):
        self.assertEqual(S.ORIENT_VECTOR['normal'], (0, 1000, 0))
        self.assertEqual(S.ORIENT_VECTOR['bottom-up'], (0, -1000, 0))
        self.assertEqual(S.ORIENT_VECTOR['left-up'], (-1000, 0, 0))
        self.assertEqual(S.ORIENT_VECTOR['right-up'], (1000, 0, 0))
        for name, vec in S.ORIENT_VECTOR.items():
            self.assertEqual(S.orientation(*vec), name, 'the SSY derives the same orientation back')
        self.assertNotIn('undefined', S.ORIENT_VECTOR, 'undefined keeps the last vector')

    def test_magnetic_field(self):
        m = S.magnetic_field(0, (0, 1000, 0))          # upright, back facing north
        self.assertAlmostEqual(m[2], -20000, 0, 'north = out of the back (-z)')
        self.assertAlmostEqual(m[1], -45000, 0, 'down component along -y')
        m = S.magnetic_field(90, (0, 0, 1000))         # flat, top facing east
        self.assertAlmostEqual(m[0], -20000, 0, 'north is to the left')
        self.assertAlmostEqual(m[2], -45000, 0)


# ---------------------------------------------------------------- real mode with a fake bus

class FakeBus:
    """the DBusConnection interface: call() records and answers from `answers`; signals injected by the test"""
    def __init__(self, source_box, answers=None):
        self.calls, self.box, self.answers, self.closed = [], source_box, answers or {}, False

    def call(self, dest, path, iface, member, sig='', args=(), reply=None):
        self.calls.append((path, iface, member, tuple(args)))
        if reply:
            a = self.answers.get((path, member, tuple(args)))
            if a is None:
                reply({'type': S.METHOD_RETURN, 'args': []})
            elif isinstance(a, str):
                reply({'type': S.ERROR, 'error': a, 'args': []})
            else:
                reply({'type': S.METHOD_RETURN, 'args': [a]})
        return len(self.calls)

    def readable(self):
        return not self.closed

    def close(self):
        self.closed = True

    def members(self):
        return [c[2] for c in self.calls]


PROXY_ALL = {'HasAccelerometer': True, 'AccelerometerOrientation': 'normal', 'HasAmbientLight': True,
             'LightLevelUnit': 'lux', 'LightLevel': 321.0, 'HasProximity': True, 'ProximityNear': False}


class SensorsReal(unittest.TestCase):
    def setUp(self):
        S.HUBS.clear()
        self.ctx = Ctx('real', '/nonexistent')
        self.buses = []

    def make(self, answers=None, fail=False):
        ans = {(S.PROXY_PATH, 'GetAll', (S.PROXY,)): dict(PROXY_ALL),
               (S.COMPASS_PATH, 'GetAll', (S.COMPASS_IFACE,)): {'HasCompass': True, 'CompassHeading': 12.6}}
        ans.update(answers or {})

        def connect():
            if fail:
                raise OSError('no bus')
            b = FakeBus(None, ans)
            self.buses.append(b)
            return b
        hub = S.Hub(self.ctx, source=lambda h: S.ProxySource(h, connect))
        ch = Ch()
        return S.Handler(self.ctx, ch, hub), ch, hub

    def test_values_and_present(self):
        h, ch, hub = self.make()
        self.assertEqual(hub.present(), S.ACCEL | S.LIGHT | S.PROX | S.COMPASS, 'no magnetometer from the proxy')
        self.assertEqual(hub.value(S.ACCEL), [0, 1000, 0])
        self.assertEqual(hub.value(S.LIGHT), [321, 60])
        self.assertEqual(hub.value(S.PROX), [0])
        self.assertEqual(hub.value(S.COMPASS), [13])
        self.assertIsNone(hub.value(S.MAG))
        self.assertEqual(h.request(1, S.OP_READ, struct.pack('<I', S.MAG)), (S.KErrNotReady, b''))
        self.assertIn('AddMatch', self.buses[0].members())

    def test_claim_on_subscribe_release_on_last(self):
        h, ch, hub = self.make()
        h2 = S.Handler(self.ctx, Ch(), hub)
        b = self.buses[0]
        h.request(1, S.OP_SUBSCRIBE, sub(S.ACCEL))
        h2.request(1, S.OP_SUBSCRIBE, sub(S.ACCEL))
        h.request(1, S.OP_SUBSCRIBE, sub(S.PROX))
        h.request(1, S.OP_SUBSCRIBE, sub(S.COMPASS))
        self.assertEqual(b.members().count('ClaimAccelerometer'), 1, 'claimed once for two channels')
        self.assertIn('ClaimProximity', b.members())
        self.assertIn((S.COMPASS_PATH, S.COMPASS_IFACE, 'ClaimCompass', ()), b.calls)
        h.request(1, S.OP_UNSUBSCRIBE, struct.pack('<I', S.ACCEL))
        self.assertNotIn('ReleaseAccelerometer', b.members(), 'the other channel still listens')
        h2.close()
        self.assertIn('ReleaseAccelerometer', b.members())
        h.close()
        self.assertIn('ReleaseProximity', b.members())

    def test_properties_changed_rotates(self):
        h, ch, hub = self.make()
        h.request(1, S.OP_SUBSCRIBE, sub(S.ACCEL))
        self.ctx.fire(0)
        src = hub.source
        for name, vec in (('right-up', [1000, 0, 0]), ('undefined', [1000, 0, 0]), ('left-up', [-1000, 0, 0]),
                          ('bottom-up', [0, -1000, 0]), ('normal', [0, 1000, 0])):
            src.signal({'member': 'PropertiesChanged', 'args': [S.PROXY, {'AccelerometerOrientation': name}, []]})
            self.assertEqual(ch.samples(S.ACCEL)[-1]['v'][:3], vec, name)
        self.assertEqual(len(ch.samples(S.ACCEL)), 5, 'initial + 4 changes ("undefined" sends nothing)')

    def test_proximity_and_light_events(self):
        h, ch, hub = self.make()
        h.request(1, S.OP_SUBSCRIBE, sub(S.PROX))
        h.request(1, S.OP_SUBSCRIBE, sub(S.LIGHT))
        self.ctx.fire(0)
        hub.source.signal({'member': 'PropertiesChanged', 'args': [S.PROXY, {'ProximityNear': True}, []]})
        self.assertEqual(ch.samples(S.PROX)[-1]['v'][0], 1)
        hub.source.signal({'member': 'PropertiesChanged',
                           'args': [S.PROXY, {'LightLevelUnit': 'vendor', 'LightLevel': 37.0}, []]})
        self.assertEqual(ch.samples(S.LIGHT)[-1]['v'][:2], [37, 37], 'vendor unit: the value is the level')

    def test_proxy_restart_reclaims(self):
        h, ch, hub = self.make()
        h.request(1, S.OP_SUBSCRIBE, sub(S.ACCEL))
        b = self.buses[0]
        hub.source.signal({'member': 'NameOwnerChanged', 'args': [S.PROXY, ':1.5', '']})
        self.assertEqual(hub.present(), 0, 'gone')
        n = len(b.calls)
        hub.source.signal({'member': 'NameOwnerChanged', 'args': [S.PROXY, '', ':1.9']})
        again = [c[2] for c in b.calls[n:]]
        self.assertIn('ClaimAccelerometer', again, 'claimed again on the new proxy')
        self.assertIn('GetAll', again, 'values read again')
        self.assertTrue(hub.present() & S.ACCEL)

    def test_bus_lost_reconnects_and_reclaims(self):
        h, ch, hub = self.make()
        h.request(1, S.OP_SUBSCRIBE, sub(S.PROX))
        self.buses[0].closed = True
        self.assertFalse(hub.source.readable())
        self.assertEqual(hub.present(), 0)
        self.ctx.fire(S.ProxySource.RETRY)
        self.assertEqual(len(self.buses), 2, 'a new connection')
        self.assertIn('ClaimProximity', self.buses[1].members())

    def test_no_bus(self):
        h, ch, hub = self.make(fail=True)
        self.assertEqual(h.request(1, S.OP_LIST, b''), (0, struct.pack('<I', 0)))
        self.assertEqual(h.request(1, S.OP_SUBSCRIBE, sub(S.ACCEL)), (0, b''), 'accepted, no data')
        self.ctx.fire(0)
        self.assertEqual(ch.samples(), [])
        self.assertTrue(any('no system bus' in l for l in self.ctx.lines))
        self.assertTrue(any(t.secs == S.ProxySource.RETRY for t in self.ctx.timers), 'tried again later')

    def test_proxy_absent(self):
        h, ch, hub = self.make({(S.PROXY_PATH, 'GetAll', (S.PROXY,)): 'org.freedesktop.DBus.Error.ServiceUnknown',
                                (S.COMPASS_PATH, 'GetAll', (S.COMPASS_IFACE,)): 'org.freedesktop.DBus.Error.ServiceUnknown'})
        self.assertEqual(hub.present(), 0)
        self.assertTrue(any('not reachable' in l for l in self.ctx.lines))


# ---------------------------------------------------------------- the D-Bus client itself

class DBusWire(unittest.TestCase):
    def test_roundtrip(self):
        sig = 'sa{sv}as'
        vals = ['net.hadess.SensorProxy', {'LightLevel': ('d', 12.5), 'HasProximity': ('b', True),
                                           'AccelerometerOrientation': ('s', 'left-up')}, ['x', 'yz']]
        data = bytes(S.Marshal.encode(sig, vals))
        out, end = S.Marshal.decode(sig, data)
        self.assertEqual(end, len(data))
        self.assertEqual(out[0], vals[0])
        self.assertEqual(out[1], {'LightLevel': 12.5, 'HasProximity': True, 'AccelerometerOrientation': 'left-up'})
        self.assertEqual(out[2], ['x', 'yz'])

    def test_message_roundtrip_and_partial(self):
        m = S.encode_message(S.SIGNAL, 7, {S.F_PATH: '/net/hadess/SensorProxy', S.F_IFACE: S.PROPS,
                                           S.F_MEMBER: 'PropertiesChanged'}, 'sa{sv}as',
                             [S.PROXY, {'ProximityNear': ('b', True)}, []])
        d, n = S.decode_message(m[:-1])
        self.assertIsNone(d, 'incomplete: wait for more')
        d, n = S.decode_message(m + b'extra')
        self.assertEqual(n, len(m))
        self.assertEqual((d['type'], d['serial'], d['member'], d['args'][1]),
                         (S.SIGNAL, 7, 'PropertiesChanged', {'ProximityNear': True}))

    def test_encode_with_body_signature(self):
        """regression (2026-12-01): encode_message merged the signature field with dict(fields, **{8: sig}), which raises
        TypeError (keywords must be strings): every call with arguments (AddMatch, GetAll) failed in real mode"""
        m = S.encode_message(S.METHOD_CALL, 3, {S.F_PATH: '/', S.F_MEMBER: 'AddMatch'}, 's', ['type=signal'])
        d, n = S.decode_message(m)
        self.assertEqual((d['sig'], d['args']), ('s', ['type=signal']))

    def test_bus_address(self):
        self.assertEqual(S.system_bus_path({}), '/run/dbus/system_bus_socket')
        self.assertEqual(S.system_bus_path({'DBUS_SYSTEM_BUS_ADDRESS': 'unix:path=/tmp/x'}), '/tmp/x')
        self.assertEqual(S.system_bus_path({'DBUS_SYSTEM_BUS_ADDRESS': 'unix:abstract=foo'}), '\0foo')

    def test_auth_hello_and_signal_over_socket(self):
        a, b = socket.socketpair()
        got = {}

        def server():
            buf = b''
            while b'\r\n' not in buf:
                buf += b.recv(256)
            got['auth'] = buf
            b.sendall(b'OK 0123456789abcdef\r\n')
            buf = b''
            while b'BEGIN\r\n' not in buf:
                buf += b.recv(256)
            rest = buf.split(b'BEGIN\r\n', 1)[1]
            while True:
                m, n = S.decode_message(rest)
                if m:
                    break
                rest += b.recv(4096)
            got['call'] = m
            b.sendall(S.encode_message(S.METHOD_RETURN, 1, {S.F_REPLY: m['serial']}, 's', [':1.42']))
            b.sendall(S.encode_message(S.SIGNAL, 2, {S.F_PATH: S.PROXY_PATH, S.F_IFACE: S.PROPS,
                                                     S.F_MEMBER: 'PropertiesChanged'}, 'sa{sv}as',
                                       [S.PROXY, {'LightLevel': ('d', 5.0)}, []]))
        t = threading.Thread(target=server)
        t.start()
        sigs = []
        c = S.DBusConnection(None, sigs.append, sock=a)
        names = []
        c.call('org.freedesktop.DBus', '/org/freedesktop/DBus', 'org.freedesktop.DBus', 'Hello',
               reply=lambda m: names.append(m['args'][0]))
        t.join(5)
        import time
        for _ in range(100):
            c.readable()
            if sigs:
                break
            time.sleep(0.01)
        self.assertTrue(got['auth'].startswith(b'\0AUTH EXTERNAL '))
        self.assertEqual(got['call']['member'], 'Hello')
        self.assertEqual(names, [':1.42'])
        self.assertEqual(sigs[0]['args'][1], {'LightLevel': 5.0})
        b.close()
        for _ in range(50):
            if not c.readable():
                break
            time.sleep(0.01)
        self.assertTrue(c.closed, 'peer gone: the connection reports it')
        a.close()


# ---------------------------------------------------------------- the built SSYs and the profile

MODULES = {'accssy': 0x20000585, 'magnetometer_ssy': 0x2000058a, 'prxssy': 0x20000588, 'alsssy': 0x2000bf14}


class SsyBuild(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.gcc = os.path.expanduser(os.environ.get('GCC14', '~/gcc-builds/gcc-14.2.0')) + '/bin/arm-none-symbianelf-'
        cls.out = os.path.join(ROOT, 'build/adaptation/hbsensors')
        if not os.path.exists(cls.gcc + 'objdump'):
            raise unittest.SkipTest('GCC 14 symbianelf not installed')
        src = os.path.join(HBSENSORS, 'src/hbssy.cpp')
        stale = any(not os.path.exists(os.path.join(cls.out, m + '.dll')) or
                    os.path.getmtime(os.path.join(cls.out, m + '.dll')) < os.path.getmtime(src) for m in MODULES)
        if stale:
            r = subprocess.run([os.path.join(HBSENSORS, 'build.sh')], capture_output=True, text=True)
            if r.returncode:
                raise unittest.SkipTest('SSYs do not build here: ' + (r.stdout + r.stderr)[-300:])

    def test_uids(self):
        for m, uid in MODULES.items():
            hdr = open(os.path.join(self.out, m + '.dll'), 'rb').read(12)
            self.assertEqual(struct.unpack('<III', hdr), (0x10000079, 0x10009D8D, uid), m)

    def test_callbacks_stay_virtual(self):
        """as the clock plug-in's regression (2026-11-30): calls through the server's MSsyCallback must stay virtual"""
        for m in MODULES:
            dis = subprocess.run([self.gcc + 'objdump', '-d', os.path.join(self.out, 'obj', m + '.elf')],
                                 capture_output=True, text=True, check=True).stdout
            self.assertNotRegex(dis, r'\bbl\s+\w+ <__cxa_pure_virtual@plt>', m)

    def test_imports(self):
        for m in MODULES:
            syms = subprocess.run([self.gcc + 'readelf', '-Ws', os.path.join(self.out, 'obj', m + '.elf')],
                                  capture_output=True, text=True).stdout
            libs = set(l.rsplit('@', 1)[1].split()[0].split('{')[0].lower() for l in syms.splitlines()
                       if 'UND' in l and '@' in l)
            self.assertLessEqual(libs, {'euser', 'ecom', 'sensrvutil', 'scppnwdl', 'drtaeabi', 'dfpaeabi'}, m)
            self.assertIn('sensrvutil', libs)
            self.assertNotIn('hostbridge', libs, 'inline channel code, no hostbridge.dll')

    def test_channel_tables_match_the_firmware(self):
        """the channel types each module registers = the firmware's ECom default_data (808 ecom.json) [verified]"""
        src = open(os.path.join(HBSENSORS, 'src/hbssy.cpp')).read()
        for define, types in (('HBSSY_ACC', ['AccelerometerXYZAxisData', 'AccelerometerDoubleTappingData',
                                             'OrientationData']),
                              ('HBSSY_MAG', ['MagnetometerXYZAxisData']), ('HBSSY_PRX', ['ProximityMonitor']),
                              ('HBSSY_ALS', ['AmbientLightData'])):
            block = src.split('defined(%s)' % define, 1)[1].split('#elif', 1)[0].split('#else', 1)[0]
            self.assertEqual(__import__('re').findall(r'KSensrvChannelTypeId(\w+),', block), types, define)


class Profile(unittest.TestCase):
    def test_rofs_entries_and_variants(self):
        import tomllib
        prof = tomllib.load(open(os.path.join(ROOT, 'models/nokia-808-rm807/model.toml'), 'rb'))
        adds = {a['path']: a for a in prof['rom']['rofs_add'] if a.get('hack') == 'H-sensors-hostbridge'}
        self.assertEqual(set(adds), {'sys/bin/%s.dll' % m for m in MODULES})
        for a in adds.values():
            self.assertEqual(a['image'], 3)
            self.assertEqual(a['make'], 'src/adaptation/hbsensors/build.sh')
        v = prof['rom']['variants']
        self.assertIn('H-sensors-hostbridge', v['pixel'].get('restore_patches', []), 'the Pixel runs ours')
        self.assertIn('H-sensors-hostbridge', v['sensors-hostbridge'].get('restore_patches', []))


if __name__ == '__main__':
    unittest.main()

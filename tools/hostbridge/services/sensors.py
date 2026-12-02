"""Host-bridge service `sensors`: accelerometer, magnetometer, proximity, ambient light and compass for our SSY plug-ins
of the 808's sensor server (src/adaptation/hbsensors: accssy, magnetometer_ssy, prxssy, alsssy shadowed from ROFS3,
hack H-sensors-hostbridge; docs/hostbridge/sensors.md "As built"). Every SSY opens its own channel; the sensor state is
shared by all channels of a daemon (one Hub per daemon). Original work (no EPL, no GPL code).

  op 1 LIST         -> u32 mask of present sensors: 1 accel, 2 magnetometer, 4 proximity, 8 ambient light, 16 compass
  op 2 SUBSCRIBE    u32 sensor, u32 period_ms -> status; a SAMPLE at once, then every period_ms (> 0) or on every
                    change (0). A repeat replaces the period.
  op 3 UNSUBSCRIBE  u32 sensor -> status
  op 4 READ         u32 sensor -> one SAMPLE payload (KErrNotReady when the sensor has no value)
  NOTIFY 5 SAMPLE   u32 sensor, u32 flags (bit 0 valid), i64 host time us, i32 v[6]   (40 bytes)
  NOTIFY 6 READY    u32 mask, after every open (a restarted daemon: the SSYs subscribe again)
Values (the SSYs only copy): accel v0..2 milli-g, the "up" reaction in device axes (x to the display's right edge, y to
its top, z out of the display; portrait upright (0, +1000, 0), Turn view (+1000, 0, 0)); magnetometer v0..2 raw = v3..5
calibrated, nT; proximity v0 1 near / 0 far; light v0 lux, v1 level 0..100 (lux_level); compass v0 heading degrees.
Errors: unknown op KErrNotSupported (-5), short payload or unknown sensor KErrArgument (-6).

fake  <socket's directory>/sensors.json (a sydb session's <session>/sensors.json, written by `sydb sensors` and the phone
      window's Turn view; $HOSTBRIDGE_SENSORS_FILE overrides), checked every 100 ms:
        {"accel": [X, Y, Z], "prox": 0|1, "lux": N, "heading": DEG}       missing keys: DEFAULTS
      the magnetometer is synthesised from heading and accel (a 20 uT north, 45 uT down field).
real  iio-sensor-proxy on the system bus (net.hadess.SensorProxy, /net/hadess/SensorProxy): a subscribe claims the
      sensor (ClaimAccelerometer / ClaimLight / ClaimProximity; ClaimCompass on .../Compass), the last unsubscribe
      releases it; values from GetAll and PropertiesChanged (AccelerometerOrientation, LightLevel + LightLevelUnit,
      ProximityNear, CompassHeading). The accel vector is synthesised from the orientation string (ORIENT_VECTOR); no
      magnetometer. NameOwnerChanged of the proxy (a restart) -> every claim made again and the values read again.
      No bus / no proxy: LIST 0, no samples, the bus is tried again every 5 s.
"""
import json
import math
import os
import socket
import struct
import sys
import time

KErrNone, KErrNotSupported, KErrArgument, KErrNotReady = 0, -5, -6, -18
OP_LIST, OP_SUBSCRIBE, OP_UNSUBSCRIBE, OP_READ, OP_SAMPLE, OP_READY = 1, 2, 3, 4, 5, 6
ACCEL, MAG, PROX, LIGHT, COMPASS = 1, 2, 4, 8, 16
SENSORS = (ACCEL, MAG, PROX, LIGHT, COMPASS)
NAMES = {ACCEL: 'accel', MAG: 'magnetometer', PROX: 'proximity', LIGHT: 'light', COMPASS: 'compass'}
SAMPLE = '<IIq6i'
FLAG_VALID = 1
FAKE_POLL = 0.1
MIN_PERIOD_MS = 10
DEFAULTS = {'accel': [0, 1000, 0], 'prox': 0, 'lux': 200, 'heading': 0}
G = 1000

# iio-sensor-proxy's AccelerometerOrientation -> the 808's "up" vector (docs/devices/nokia-n8-rm596/accelerometer.md 4:
# Turn view = top of the phone to the left = its right edge up = (+G, 0, 0) -> DisplayRightUp -> landscape)
ORIENT_VECTOR = {'normal': (0, G, 0), 'bottom-up': (0, -G, 0), 'left-up': (-G, 0, 0), 'right-up': (G, 0, 0),
                 'face-up': (0, 0, G), 'face-down': (0, 0, -G)}

# lux -> TSensrvAmbientLightData level (VeryDark 0, Dark 20, Twilight 40, Light 60, Bright 80, Sunny 100), lower bounds
# [I: the 808's own ALS steps come from the modem side and were not read]
LUX_STEPS = ((10000, 100), (1000, 80), (200, 60), (50, 40), (5, 20), (0, 0))


def lux_level(lux):
    for low, level in LUX_STEPS:
        if lux >= low:
            return level
    return 0


def pack_sample(sensor, values, valid=True, t_us=None):
    v = [int(round(x)) for x in list(values)[:6]]
    v += [0] * (6 - len(v))
    return struct.pack(SAMPLE, sensor, FLAG_VALID if valid else 0, int(time.time() * 1e6) if t_us is None else t_us, *v)


def unpack_sample(data):
    s, flags, t, *v = struct.unpack_from(SAMPLE, data)
    return {'sensor': s, 'valid': bool(flags & FLAG_VALID), 't_us': t, 'v': v}


def orientation(x, y, z):
    """the device orientation our accssy derives from a vector (hbsensorsmap.h Orientation; for sydb's display)"""
    h = x * x + y * y
    if h == 0 and z == 0:
        return 'undefined'
    if z * z > h:
        return 'face-up' if z > 0 else 'face-down'
    if abs(x) >= abs(y):
        return 'right-up' if x > 0 else 'left-up'
    return 'normal' if y > 0 else 'bottom-up'


def magnetic_field(heading, up, bh=20000.0, bv=45000.0):
    """the earth's field in device axes (nT) for a heading (degrees from north of the device's back, or of its top when
    it lies flat) and an "up" vector [I: a plain dipole field, for tiltcompensationssy's sake]"""
    n = math.sqrt(sum(c * c for c in up)) or 1.0
    u = [c / n for c in up]
    ref = (0.0, 0.0, -1.0)
    if abs(sum(a * b for a, b in zip(ref, u))) > 0.9:
        ref = (0.0, 1.0, 0.0)
    d = sum(a * b for a, b in zip(ref, u))
    f = [r - d * c for r, c in zip(ref, u)]
    fn = math.sqrt(sum(c * c for c in f)) or 1.0
    f = [c / fn for c in f]
    uxf = (u[1] * f[2] - u[2] * f[1], u[2] * f[0] - u[0] * f[2], u[0] * f[1] - u[1] * f[0])
    h = math.radians(heading)
    north = [f[i] * math.cos(h) + uxf[i] * math.sin(h) for i in range(3)]
    return [bh * north[i] - bv * u[i] for i in range(3)]


# ---------------------------------------------------------------- fake state (sydb sensors, Turn view)

def fake_file(ctx):
    env = getattr(ctx, 'env', None) or os.environ
    if env.get('HOSTBRIDGE_SENSORS_FILE'):
        return env['HOSTBRIDGE_SENSORS_FILE']
    return os.path.join(os.path.dirname(os.path.abspath(ctx.path)), 'sensors.json')


def read_fake(path):
    d = dict(DEFAULTS)
    try:
        with open(path) as f:
            v = json.load(f)
        if isinstance(v, dict):
            d.update(v)
    except (OSError, ValueError):
        pass
    return d


def write_fake(path, changes):
    """merge changes into the session's sensors.json (atomic replace)"""
    d = {}
    try:
        with open(path) as f:
            d = json.load(f)
        if not isinstance(d, dict):
            d = {}
    except (OSError, ValueError):
        pass
    d.update(changes)
    tmp = path + '.tmp'
    with open(tmp, 'w') as f:
        json.dump(d, f)
    os.replace(tmp, path)
    return d


def write_fake_accel(sdir, vec):
    """the phone window's Turn view and `sydb accel`: the vector for our accssy too"""
    try:
        write_fake(os.path.join(sdir, 'sensors.json'), {'accel': [int(c) for c in vec]})
    except OSError:
        pass


def fake_values(d):
    """sensors.json -> {sensor: [values]} (all present in fake mode)"""
    acc = [int(c) for c in (list(d.get('accel') or DEFAULTS['accel']) + [0, 0, 0])[:3]]
    lux = max(0, int(d.get('lux', DEFAULTS['lux'])))
    heading = float(d.get('heading', 0)) % 360
    m = [int(round(c)) for c in magnetic_field(heading, acc if any(acc) else DEFAULTS['accel'])]
    return {ACCEL: acc, MAG: m + m, PROX: [1 if d.get('prox') in (1, True, 'near') else 0],
            LIGHT: [lux, lux_level(lux)], COMPASS: [int(round(heading))]}


class FakeSource:
    """sensors.json polled every FAKE_POLL s while a channel is open"""

    def __init__(self, hub):
        self.hub, self.path, self.mtime, self.timer = hub, fake_file(hub.ctx), None, None
        self.present = ACCEL | MAG | PROX | LIGHT | COMPASS
        self.values = fake_values(read_fake(self.path))

    def start(self):
        if self.timer is None:
            self.timer = self.hub.ctx.call_later(FAKE_POLL, self.poll)

    def stop(self):
        if self.timer is not None:
            self.timer.cancelled = True
            self.timer = None

    def claim(self, sensor, on):
        pass

    def poll(self):
        self.timer = None
        try:
            m = os.stat(self.path).st_mtime_ns
        except OSError:
            m = None
        if m != self.mtime:
            self.mtime = m
            new = fake_values(read_fake(self.path))
            for s in SENSORS:
                if new[s] != self.values.get(s):
                    self.values[s] = new[s]
                    self.hub.changed(s)
        if self.hub.handlers:
            self.start()


# ---------------------------------------------------------------- a minimal D-Bus client (real mode)

class DBusError(Exception):
    pass


def _align(n, a):
    return (n + a - 1) // a * a


class Marshal:
    """D-Bus wire format, little-endian; the types iio-sensor-proxy uses (y b n q i u x t d s o g a v ( ) { })"""
    FIXED = {'y': ('<B', 1), 'b': ('<I', 4), 'n': ('<h', 2), 'q': ('<H', 2), 'i': ('<i', 4), 'u': ('<I', 4),
             'x': ('<q', 8), 't': ('<Q', 8), 'd': ('<d', 8), 'h': ('<I', 4)}

    @staticmethod
    def split(sig):
        """a signature -> its complete types"""
        out, i = [], 0
        while i < len(sig):
            j = Marshal._end(sig, i)
            out.append(sig[i:j])
            i = j
        return out

    @staticmethod
    def _end(sig, i):
        c = sig[i]
        if c == 'a':
            return Marshal._end(sig, i + 1)
        if c in '({':
            close = ')' if c == '(' else '}'
            i += 1
            while sig[i] != close:
                i = Marshal._end(sig, i)
            return i + 1
        return i + 1

    @staticmethod
    def alignment(t):
        c = t[0]
        if c in 'ybg' and c != 'b':
            return 1
        if c in '({':
            return 8
        if c == 'a':
            return 4
        if c == 'v':
            return 1
        if c in 'so':
            return 4
        return Marshal.FIXED[c][1]

    @staticmethod
    def encode(sig, values, buf=None):
        buf = bytearray() if buf is None else buf
        for t, v in zip(Marshal.split(sig), values):
            Marshal._put(buf, t, v)
        return buf

    @staticmethod
    def _pad(buf, a):
        buf.extend(b'\0' * (_align(len(buf), a) - len(buf)))

    @staticmethod
    def _put(buf, t, v):
        c = t[0]
        if c in Marshal.FIXED:
            fmt, a = Marshal.FIXED[c]
            Marshal._pad(buf, a)
            buf.extend(struct.pack(fmt, int(bool(v)) if c == 'b' else v))
        elif c in 'so':
            b = v.encode()
            Marshal._pad(buf, 4)
            buf.extend(struct.pack('<I', len(b)) + b + b'\0')
        elif c == 'g':
            b = v.encode()
            buf.extend(struct.pack('<B', len(b)) + b + b'\0')
        elif c == 'v':
            sig, val = v
            Marshal._put(buf, 'g', sig)
            Marshal._put(buf, sig, val)
        elif c == '(':
            Marshal._pad(buf, 8)
            for tt, vv in zip(Marshal.split(t[1:-1]), v):
                Marshal._put(buf, tt, vv)
        elif c == 'a':
            et = t[1:]
            Marshal._pad(buf, 4)
            at = len(buf)
            buf.extend(b'\0\0\0\0')
            Marshal._pad(buf, Marshal.alignment(et))
            start = len(buf)
            items = v.items() if et[0] == '{' else v
            for item in items:
                if et[0] == '{':
                    Marshal._pad(buf, 8)
                    kt, vt = Marshal.split(et[1:-1])
                    Marshal._put(buf, kt, item[0])
                    Marshal._put(buf, vt, item[1])
                else:
                    Marshal._put(buf, et, item)
            struct.pack_into('<I', buf, at, len(buf) - start)
        else:
            raise DBusError('cannot marshal %r' % t)

    @staticmethod
    def decode(sig, data, off=0):
        out = []
        for t in Marshal.split(sig):
            v, off = Marshal._get(data, off, t)
            out.append(v)
        return out, off

    @staticmethod
    def _get(data, off, t):
        c = t[0]
        if c in Marshal.FIXED:
            fmt, a = Marshal.FIXED[c]
            off = _align(off, a)
            v = struct.unpack_from(fmt, data, off)[0]
            return (bool(v) if c == 'b' else v), off + a
        if c in 'so':
            off = _align(off, 4)
            n = struct.unpack_from('<I', data, off)[0]
            return bytes(data[off + 4:off + 4 + n]).decode('utf-8', 'replace'), off + 5 + n
        if c == 'g':
            n = data[off]
            return bytes(data[off + 1:off + 1 + n]).decode(), off + 2 + n
        if c == 'v':
            sig, off = Marshal._get(data, off, 'g')
            return Marshal._get(data, off, sig)
        if c == '(':
            off = _align(off, 8)
            vals = []
            for tt in Marshal.split(t[1:-1]):
                v, off = Marshal._get(data, off, tt)
                vals.append(v)
            return tuple(vals), off
        if c == 'a':
            et = t[1:]
            off = _align(off, 4)
            n = struct.unpack_from('<I', data, off)[0]
            off = _align(off + 4, Marshal.alignment(et))
            end = off + n
            if et[0] == '{':
                kt, vt = Marshal.split(et[1:-1])
                d = {}
                while off < end:
                    off = _align(off, 8)
                    k, off = Marshal._get(data, off, kt)
                    v, off = Marshal._get(data, off, vt)
                    d[k] = v
                return d, end
            vals = []
            while off < end:
                v, off = Marshal._get(data, off, et)
                vals.append(v)
            return vals, end
        raise DBusError('cannot unmarshal %r' % t)


METHOD_CALL, METHOD_RETURN, ERROR, SIGNAL = 1, 2, 3, 4
F_PATH, F_IFACE, F_MEMBER, F_ERROR, F_REPLY, F_DEST, F_SENDER, F_SIG = 1, 2, 3, 4, 5, 6, 7, 8
FIELD_SIG = {F_PATH: 'o', F_IFACE: 's', F_MEMBER: 's', F_ERROR: 's', F_REPLY: 'u', F_DEST: 's', F_SENDER: 's',
             F_SIG: 'g'}


def encode_message(mtype, serial, fields, sig='', args=(), flags=0):
    body = bytes(Marshal.encode(sig, args)) if sig else b''
    if sig:
        fields = dict(fields)
        fields[F_SIG] = sig
    hdr = bytearray(struct.pack('<BBBBII', ord('l'), mtype, flags, 1, len(body), serial))
    Marshal._put(hdr, 'a(yv)', [(k, (FIELD_SIG[k], v)) for k, v in sorted(fields.items())])
    Marshal._pad(hdr, 8)
    return bytes(hdr) + body


def decode_message(data):
    """one message from the front of data -> (message dict, length) or (None, 0) when incomplete"""
    if len(data) < 16:
        return None, 0
    if data[0:1] != b'l':
        raise DBusError('big-endian peer not supported')
    mtype, flags, _ver, blen, serial, flen = struct.unpack_from('<BBBIII', data, 1)
    hend = _align(16 + flen, 8)
    total = hend + blen
    if len(data) < total:
        return None, 0
    fields, _ = Marshal._get(data, 12, 'a(yv)')
    f = {k: v for k, v in fields}
    sig = f.get(F_SIG, '')
    args = Marshal.decode(sig, data[hend:total])[0] if sig else []
    return {'type': mtype, 'serial': serial, 'path': f.get(F_PATH), 'iface': f.get(F_IFACE),
            'member': f.get(F_MEMBER), 'error': f.get(F_ERROR), 'reply': f.get(F_REPLY), 'sender': f.get(F_SENDER),
            'sig': sig, 'args': args}, total


def system_bus_path(env=None):
    env = env if env is not None else os.environ
    addr = env.get('DBUS_SYSTEM_BUS_ADDRESS', 'unix:path=/run/dbus/system_bus_socket')
    for part in addr.split(';'):
        if part.startswith('unix:'):
            kv = dict(p.split('=', 1) for p in part[5:].split(',') if '=' in p)
            if 'path' in kv:
                return kv['path']
            if 'abstract' in kv:
                return '\0' + kv['abstract']
    return '/run/dbus/system_bus_socket'


class DBusConnection:
    """one connection to a bus: AUTH EXTERNAL, Hello, calls with reply callbacks, signals to on_signal. Non-blocking
    reads driven by the daemon's selector (ctx.sel) or, without one, polled from a timer."""

    def __init__(self, path, on_signal, log=None, sock=None):
        self.on_signal, self.log = on_signal, log or (lambda s: None)
        self.serial, self.pending, self.buf, self.name = 0, {}, b'', None
        self.sock = sock or socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        if sock is None:
            self.sock.settimeout(2.0)
            self.sock.connect(path)
        self.sock.settimeout(2.0)
        self._auth()
        self.sock.setblocking(False)
        self.closed = False

    def _auth(self):
        uid = str(os.getuid()).encode().hex().encode()
        self.sock.sendall(b'\0AUTH EXTERNAL ' + uid + b'\r\n')
        line = b''
        while not line.endswith(b'\r\n'):
            c = self.sock.recv(256)
            if not c:
                raise DBusError('bus closed during AUTH')
            line += c
        if not line.startswith(b'OK'):
            raise DBusError('AUTH refused: %r' % line.strip())
        self.sock.sendall(b'BEGIN\r\n')

    def call(self, dest, path, iface, member, sig='', args=(), reply=None):
        self.serial += 1
        f = {F_PATH: path, F_MEMBER: member}
        if dest:
            f[F_DEST] = dest
        if iface:
            f[F_IFACE] = iface
        if reply:
            self.pending[self.serial] = reply
        try:
            self.sock.setblocking(True)
            self.sock.sendall(encode_message(METHOD_CALL, self.serial, f, sig, args, 0 if reply else 1))
            self.sock.setblocking(False)
        except OSError as e:
            self.closed = True
            raise DBusError('send: %s' % e)
        return self.serial

    def readable(self):
        """read what is there and dispatch; False when the bus went away"""
        while True:
            try:
                c = self.sock.recv(65536)
            except BlockingIOError:
                break
            except OSError:
                c = b''
            if not c:
                self.closed = True
                return False
            self.buf += c
        while True:
            m, n = decode_message(self.buf)
            if not m:
                break
            self.buf = self.buf[n:]
            self.dispatch(m)
        return True

    def dispatch(self, m):
        if m['type'] in (METHOD_RETURN, ERROR):
            cb = self.pending.pop(m['reply'], None)
            if cb:
                cb(m)
        elif m['type'] == SIGNAL:
            self.on_signal(m)

    def close(self):
        self.closed = True
        try:
            self.sock.close()
        except OSError:
            pass


PROXY = 'net.hadess.SensorProxy'
PROXY_PATH = '/net/hadess/SensorProxy'
COMPASS_PATH = '/net/hadess/SensorProxy/Compass'
COMPASS_IFACE = 'net.hadess.SensorProxy.Compass'
PROPS = 'org.freedesktop.DBus.Properties'
CLAIM = {ACCEL: (PROXY_PATH, PROXY, 'Accelerometer'), LIGHT: (PROXY_PATH, PROXY, 'Light'),
         PROX: (PROXY_PATH, PROXY, 'Proximity'), COMPASS: (COMPASS_PATH, COMPASS_IFACE, 'Compass')}
HAS = {'HasAccelerometer': ACCEL, 'HasAmbientLight': LIGHT, 'HasProximity': PROX, 'HasCompass': COMPASS}


class ProxySource:
    """iio-sensor-proxy (real mode). `connect` = a function returning a DBusConnection-like object (tests: a fake)"""
    RETRY = 5.0

    def __init__(self, hub, connect=None):
        self.hub, self.values, self.present = hub, {}, 0
        self.claimed, self.bus, self.retry, self.unit, self.poll_timer = set(), None, None, 'lux', None
        self.connect_fn = connect or self._connect
        self.open_bus()

    def log(self, s):
        self.hub.ctx.log('sensors: ' + s)

    def _connect(self):
        return DBusConnection(system_bus_path(getattr(self.hub.ctx, 'env', None) or os.environ), self.signal,
                              self.log)

    def open_bus(self):
        self.retry = None
        try:
            self.bus = self.connect_fn()
        except (OSError, DBusError) as e:
            self.bus = None
            self.log('no system bus (%s): no sensors; again in %d s' % (e, self.RETRY))
            self.retry = self.hub.ctx.call_later(self.RETRY, self.open_bus)
            return
        sel = getattr(self.hub.ctx, 'sel', None)
        if sel is not None and hasattr(self.bus, 'sock'):
            import selectors
            sel.register(self.bus.sock, selectors.EVENT_READ, lambda _s: self.readable())
        elif hasattr(self.bus, 'readable'):
            self._poll()
        b = self.bus
        b.call('org.freedesktop.DBus', '/org/freedesktop/DBus', 'org.freedesktop.DBus', 'Hello', reply=self._hello)
        for rule in ("type='signal',sender='%s',interface='%s',member='PropertiesChanged'" % (PROXY, PROPS),
                     "type='signal',sender='org.freedesktop.DBus',member='NameOwnerChanged',arg0='%s'" % PROXY):
            b.call('org.freedesktop.DBus', '/org/freedesktop/DBus', 'org.freedesktop.DBus', 'AddMatch', 's', [rule])
        self.read_all()
        for s in sorted(self.claimed):
            self._claim(s, True)

    def _poll(self):
        self.poll_timer = None
        if self.bus and not self.readable():
            return
        if self.bus:
            self.poll_timer = self.hub.ctx.call_later(0.05, self._poll)

    def _hello(self, m):
        if m['args']:
            self.bus.name = m['args'][0]

    def readable(self):
        if not self.bus:
            return False
        if not self.bus.readable():
            self.lost('the system bus closed the connection')
            return False
        return True

    def lost(self, why):
        self.log(why + ': sensors gone; again in %d s' % self.RETRY)
        sel = getattr(self.hub.ctx, 'sel', None)
        if sel is not None and self.bus is not None and hasattr(self.bus, 'sock'):
            try:
                sel.unregister(self.bus.sock)
            except (KeyError, ValueError):
                pass
        if self.bus:
            self.bus.close()
        self.bus, self.present = None, 0
        self.retry = self.hub.ctx.call_later(self.RETRY, self.open_bus)

    def read_all(self):
        if not self.bus:
            return
        self.bus.call(PROXY, PROXY_PATH, PROPS, 'GetAll', 's', [PROXY], reply=lambda m: self.props(m, PROXY))
        self.bus.call(PROXY, COMPASS_PATH, PROPS, 'GetAll', 's', [COMPASS_IFACE],
                      reply=lambda m: self.props(m, COMPASS_IFACE))

    def props(self, m, iface):
        if m['type'] == ERROR:
            if iface == PROXY:
                self.log('iio-sensor-proxy not reachable (%s): no sensors' % m.get('error'))
            return
        self.apply(m['args'][0] if m['args'] else {})

    def apply(self, d):
        for k, s in HAS.items():
            if k in d:
                self.present = (self.present | s) if d[k] else (self.present & ~s)
        if 'LightLevelUnit' in d:
            self.unit = d['LightLevelUnit']
        new = {}
        if 'AccelerometerOrientation' in d:
            vec = ORIENT_VECTOR.get(d['AccelerometerOrientation'])
            if vec:                                  # 'undefined' (flat, moving): the last one stays
                new[ACCEL] = list(vec)
        if 'LightLevel' in d:
            v = float(d['LightLevel'])
            lux = v if self.unit == 'lux' else v       # "vendor": a 0..100 level [I]: used as lux and as level
            level = lux_level(lux) if self.unit == 'lux' else max(0, min(100, int(round(v))))
            new[LIGHT] = [int(round(lux)), level]
        if 'ProximityNear' in d:
            new[PROX] = [1 if d['ProximityNear'] else 0]
        if 'CompassHeading' in d:
            new[COMPASS] = [int(round(float(d['CompassHeading']))) % 360]
        for s, v in new.items():
            if self.values.get(s) != v:
                self.values[s] = v
                self.hub.changed(s)

    def signal(self, m):
        if m['member'] == 'PropertiesChanged' and len(m['args']) >= 2:
            self.apply(m['args'][1])
        elif m['member'] == 'NameOwnerChanged' and len(m['args']) >= 3 and m['args'][0] == PROXY:
            if m['args'][2]:
                self.log('iio-sensor-proxy (re)started: claims made again')
                self.read_all()
                for s in sorted(self.claimed):
                    self._claim(s, True)
            else:
                self.log('iio-sensor-proxy went away: sensors absent until it is back')
                self.present = 0

    def _claim(self, sensor, on):
        if sensor not in CLAIM or not self.bus:
            return
        path, iface, what = CLAIM[sensor]
        member = ('Claim' if on else 'Release') + what
        try:
            self.bus.call(PROXY, path, iface, member,
                          reply=lambda m: m['type'] == ERROR and self.log('%s: %s' % (member, m.get('error'))))
        except DBusError as e:
            self.lost(str(e))

    def claim(self, sensor, on):
        if on and sensor not in self.claimed:
            self.claimed.add(sensor)
            self._claim(sensor, True)
        elif not on and sensor in self.claimed:
            self.claimed.discard(sensor)
            self._claim(sensor, False)

    def start(self):
        pass

    def stop(self):
        pass


# ---------------------------------------------------------------- the shared state and the channels

class Hub:
    """one per daemon: the source and every channel's subscriptions"""

    def __init__(self, ctx, source=None):
        self.ctx, self.handlers = ctx, []
        self.source = source(self) if source else (ProxySource(self) if ctx.mode == 'real' else FakeSource(self))

    def value(self, sensor):
        return self.source.values.get(sensor)

    def present(self):
        return self.source.present

    def changed(self, sensor):
        for h in list(self.handlers):
            h.changed(sensor)

    def add(self, h):
        self.handlers.append(h)
        self.source.start()

    def remove(self, h):
        if h in self.handlers:
            self.handlers.remove(h)
        self.update_claims()
        if not self.handlers:
            self.source.stop()

    def update_claims(self):
        wanted = set()
        for h in self.handlers:
            wanted |= set(h.subs)
        for s in SENSORS:
            self.source.claim(s, s in wanted)


HUBS = {}


def hub_for(ctx):
    h = HUBS.get(id(ctx))
    if h is None or h.ctx is not ctx:
        h = HUBS[id(ctx)] = Hub(ctx)
    return h


class Handler:
    def __init__(self, ctx, channel, hub=None):
        self.ctx, self.ch, self.hub = ctx, channel, hub or hub_for(ctx)
        self.subs, self.timers = {}, {}
        self.hub.add(self)
        ctx.call_later(0, self._ready)              # after the open's reply

    def _ready(self):
        if self.hub and self in self.hub.handlers:
            self.ch.notify(OP_READY, KErrNone, struct.pack('<I', self.hub.present()))

    def sample(self, sensor):
        v = self.hub.value(sensor)
        if v is None:
            return None
        return pack_sample(sensor, v)

    def send(self, sensor):
        p = self.sample(sensor)
        if p is not None:
            self.ch.notify(OP_SAMPLE, KErrNone, p)

    def changed(self, sensor):
        if self.subs.get(sensor) == 0:
            self.send(sensor)

    def _tick(self, sensor):
        self.timers.pop(sensor, None)
        period = self.subs.get(sensor)
        if not period:
            return
        self.send(sensor)
        self.timers[sensor] = self.ctx.call_later(period / 1000.0, lambda: self._tick(sensor))

    def _stop_timer(self, sensor):
        t = self.timers.pop(sensor, None)
        if t:
            t.cancelled = True

    def request(self, id, op, data):
        if op == OP_LIST:
            return KErrNone, struct.pack('<I', self.hub.present())
        if op not in (OP_SUBSCRIBE, OP_UNSUBSCRIBE, OP_READ):
            return KErrNotSupported, b''
        need = 8 if op == OP_SUBSCRIBE else 4
        if len(data) < need:
            return KErrArgument, b''
        sensor = struct.unpack_from('<I', data)[0]
        if sensor not in SENSORS:
            return KErrArgument, b''
        if op == OP_READ:
            p = self.sample(sensor)
            return (KErrNone, p) if p is not None else (KErrNotReady, b'')
        self._stop_timer(sensor)
        if op == OP_UNSUBSCRIBE:
            self.subs.pop(sensor, None)
            self.ctx.log('sensors: op=unsubscribe %s' % NAMES[sensor])
            self.hub.update_claims()
            return KErrNone, b''
        period = struct.unpack_from('<I', data, 4)[0]
        if period:
            period = max(MIN_PERIOD_MS, period)
        self.subs[sensor] = period
        self.ctx.log('sensors: op=subscribe %s period %d ms' % (NAMES[sensor], period))
        self.hub.update_claims()
        if period:
            self.timers[sensor] = self.ctx.call_later(0, lambda: self._tick(sensor))
        else:
            self.ctx.call_later(0, lambda: self.subs.get(sensor) == 0 and self.send(sensor))
        return KErrNone, b''

    def close(self):
        for s in list(self.timers):
            self._stop_timer(s)
        self.subs.clear()
        if self.hub:
            self.hub.remove(self)


def create(ctx, channel):
    return Handler(ctx, channel)

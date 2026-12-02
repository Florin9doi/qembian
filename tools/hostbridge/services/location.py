"""Host-bridge service `location`: GNSS fixes for our A-GPS integration module (src/adaptation/hblocation, the 808's
agpsnpeintegmodule.dll shadowed from ROFS3, hack H-location-hostbridge; docs/hostbridge/location.md). The module sits
under lbsgpslocmanager: RPositioner -> eposserver -> lbsgpsagpspsy -> LBS buses -> lbsgpslocmanager -> it -> here.
Original work (no EPL, no GPL code).

  op 1 INFO    -> u32 sources (bit 0 GNSS, 1 network, 2 fake), u32 flags (bit 0 altitude, 1 speed/course, 2 sats)
  op 2 START   u32 interval_ms (0 = one fix), u32 max_fix_s, f32 h_acc_m, f32 v_acc_m[, u32 delay_ms] -> status;
               then NOTIFY op 4 (FIX) per fix, the first not before delay_ms (the request's target time), and op 5
               (STATUS) on change. A repeat replaces the previous request. One-shot: the first fix with fix_type >= 2
               ends the request (the module asks again for the next one).
  op 3 STOP    -> status (no more fixes; GNSS disabled in real mode)
  NOTIFY 4 FIX    FIX_HEAD = u64 utc_ns, f64 lat_deg, f64 lon_deg, f32 alt_m (NaN none), f32 h_acc_m, f32 v_acc_m,
               f32 speed_mps, f32 course_deg, f32 speed_acc, f32 course_acc (NaN = none), u8 fix_type (0 none, 2 2D,
               3 3D), u8 n_used, u8 n_sat, u8 0, f32 hdop, f32 vdop, f32 pdop (68 bytes); then n_sat (<= 20) x
               {i32 prn, f32 azimuth, f32 elevation, i32 cn0_dbhz, u8 used, 3 x 0} (20 bytes)
  NOTIFY 5 STATUS u32 device (1 ready, 2 active, 3 inactive, 4 error), u32 quality (2 loss, 3 partial, 4 normal):
               sent after the open and on every change
  op 6 POWER   u32 mode (1 on, 2 standby, 3 off, 4 close) -> status; 2..4 stop like op 3
Errors: unknown op KErrNotSupported (-5), short payload KErrArgument (-6).

fake  <socket's directory>/location.json (a sydb session's <session>/location.json, written by `sydb location`;
      $HOSTBRIDGE_LOCATION_FILE overrides), read at every tick:
        {"lat": D, "lon": D, "alt": M, "h_acc": M, "speed": MPS, "course": DEG, "sats": N}   a fixed point
        {"nmea": "FILE", "loop": true}                                                     an NMEA log, one epoch/s
        {"off": true}                                                                      no fix (quality loss)
      missing file: the fixed point DEFAULT_POINT. Fixes carry the PC's current UTC time (replay too).
real  ModemManager's Location interface over D-Bus (busctl, the first modem): START = Setup(enabled | GPS_RAW |
      GPS_NMEA, false) + SetGpsRefreshRate(1), then GetLocation() every second (NMEA sentences, else the raw dict);
      STOP/POWER off = Setup(enabled without the two). No ModemManager / no GPS capability: INFO sources 0, STATUS
      device error; the module reports EDeviceError (docs/hostbridge/location.md "Fallbacks").
"""
import calendar
import json
import math
import os
import struct
import sys
import time

KErrNone, KErrNotSupported, KErrArgument, KErrNotReady = 0, -5, -6, -18
OP_INFO, OP_START, OP_STOP, OP_FIX, OP_STATUS, OP_POWER = 1, 2, 3, 4, 5, 6
DEV_READY, DEV_ACTIVE, DEV_INACTIVE, DEV_ERROR = 1, 2, 3, 4
Q_LOSS, Q_PARTIAL, Q_NORMAL = 2, 3, 4
SRC_GNSS, SRC_NETWORK, SRC_FAKE = 1, 2, 4
FLAG_ALT, FLAG_COURSE, FLAG_SATS = 1, 2, 4
MAX_SATS = 20                       # KPositionMaxSatellitesInView: TPositionSatelliteInfo holds 20
FIX_HEAD = '<QddfffffffBBBxfff'
SAT = '<iffiB3x'
TICK = 1.0                          # the fix rate: 1 Hz (fake and real)
UERE_M = 5.0                        # accuracy from DOP when the source gives none: DOP x a typical range error [I]
DEFAULT_POINT = {'lat': 60.1756, 'lon': 24.8277, 'alt': 12.0, 'h_acc': 10.0}   # Keilaniemi, Espoo
NAN = float('nan')

# ModemManager [MM API: MMModemLocationSource GPS_RAW 0x2, GPS_NMEA 0x4]
MM = 'org.freedesktop.ModemManager1'
MM_LOC = MM + '.Modem.Location'
MM_GPS_RAW, MM_GPS_NMEA = 0x2, 0x4

HERE = os.path.dirname(os.path.abspath(__file__))


# ---------------------------------------------------------------- the wire format

def empty_fix(utc_ns=0):
    return {'utc_ns': utc_ns, 'lat': 0.0, 'lon': 0.0, 'alt': NAN, 'h_acc': NAN, 'v_acc': NAN, 'speed': NAN,
            'course': NAN, 'speed_acc': NAN, 'course_acc': NAN, 'fix_type': 0, 'hdop': NAN, 'vdop': NAN,
            'pdop': NAN, 'sats': []}


def pack_fix(f):
    sats = f.get('sats', [])[:MAX_SATS]
    used = sum(1 for s in sats if s[4])
    n_used = f.get('n_used', used)
    out = struct.pack(FIX_HEAD, int(f['utc_ns']), f['lat'], f['lon'], f['alt'], f['h_acc'], f['v_acc'], f['speed'],
                      f['course'], f['speed_acc'], f['course_acc'], f['fix_type'], min(255, n_used), len(sats),
                      f['hdop'], f['vdop'], f['pdop'])
    for prn, az, el, cn0, u in sats:
        out += struct.pack(SAT, prn, az, el, cn0, 1 if u else 0)
    return out


def unpack_fix(data):
    """the FIX payload as a dict (tests, sydb)"""
    v = struct.unpack_from(FIX_HEAD, data)
    keys = ('utc_ns', 'lat', 'lon', 'alt', 'h_acc', 'v_acc', 'speed', 'course', 'speed_acc', 'course_acc',
            'fix_type', 'n_used', 'n_sat', 'hdop', 'vdop', 'pdop')
    f = dict(zip(keys, v))
    off = struct.calcsize(FIX_HEAD)
    f['sats'] = [struct.unpack_from(SAT, data, off + i * 20) for i in range(f['n_sat'])]
    return f


# ---------------------------------------------------------------- NMEA 0183

def nmea_ok(line):
    """the sentence's fields without the checksum, or None when it is not a sentence or its checksum is wrong"""
    line = line.strip()
    if not line.startswith(('$', '!')):
        return None
    body = line[1:]
    if '*' in body:
        body, cs = body.split('*', 1)
        x = 0
        for c in body:
            x ^= ord(c)
        try:
            if int(cs[:2], 16) != x:
                return None
        except ValueError:
            return None
    f = body.split(',')
    return f if f and len(f[0]) >= 5 else None


def _float(s, default=NAN):
    try:
        return float(s) if s not in ('', None) else default
    except ValueError:
        return default


def nmea_coord(value, hemi):
    """ddmm.mmmm / dddmm.mmmm + N/S/E/W -> signed degrees (NaN when empty)"""
    if not value or not hemi:
        return NAN
    try:
        v = float(value)
    except ValueError:
        return NAN
    deg = int(v // 100)
    d = deg + (v - deg * 100) / 60.0
    return -d if hemi in ('S', 'W') else d


def nmea_time(hhmmss, ddmmyy=None, today=None):
    """UTC ns of an NMEA time (+ date; without one: the date of `today` (UTC ns), else the PC's)"""
    try:
        h, m, s = int(hhmmss[0:2]), int(hhmmss[2:4]), float(hhmmss[4:])
    except (ValueError, IndexError):
        return None
    if ddmmyy and len(ddmmyy) >= 6:
        try:
            day, mon, yy = int(ddmmyy[0:2]), int(ddmmyy[2:4]), int(ddmmyy[4:6])
        except ValueError:
            return None
        year = 2000 + yy if yy < 80 else 1900 + yy
    else:
        t = time.gmtime((today if today is not None else time.time_ns()) // 10 ** 9)
        year, mon, day = t.tm_year, t.tm_mon, t.tm_mday
    try:
        secs = calendar.timegm((year, mon, day, h, m, 0, 0, 0, 0))
    except (ValueError, OverflowError):
        return None
    return secs * 10 ** 9 + int(round(s * 1e9))


class NmeaEpoch:
    """the sentences of one epoch (one time) folded into a fix"""

    def __init__(self, today=None):
        self.today = today
        self.f = empty_fix()
        self.time = None              # the hhmmss of this epoch
        self.date = None
        self.gsa_mode = None
        self.used = set()
        self.sats = {}                # prn -> [prn, az, el, cn0, used]
        self.have_pos = False
        self.rmc_valid = None
        self.gga_quality = None

    def add(self, f):
        kind = f[0][-3:]
        g = f + [''] * 20
        if kind == 'RMC':
            self.time = self.time or g[1]
            self.rmc_valid = g[2] == 'A'
            self.date = g[9] or self.date
            if g[2] == 'A':
                self._pos(g[3], g[4], g[5], g[6])
                kn = _float(g[7])
                if not math.isnan(kn):
                    self.f['speed'] = kn * 0.514444
                self.f['course'] = _float(g[8])
        elif kind == 'GGA':
            self.time = self.time or g[1]
            q = int(g[6]) if g[6].isdigit() else 0
            self.gga_quality = q
            if q > 0:
                self._pos(g[2], g[3], g[4], g[5])
                self.f['alt'] = _float(g[9])
                if math.isnan(self.f['hdop']):
                    self.f['hdop'] = _float(g[8])
                if g[7].isdigit():
                    self.f['n_used_gga'] = int(g[7])
        elif kind == 'GLL':
            self.time = self.time or g[5]
            if g[6] == 'A':
                self._pos(g[1], g[2], g[3], g[4])
        elif kind == 'GSA':
            if g[2].isdigit():
                self.gsa_mode = int(g[2])
            for p in g[3:15]:
                if p.isdigit():
                    self.used.add(int(p))
            self.f['pdop'], self.f['hdop'], self.f['vdop'] = _float(g[15]), _float(g[16]), _float(g[17].split('*')[0])
        elif kind == 'GSV':
            for i in range(4, len(f) - 3, 4):
                if not f[i].isdigit():
                    continue
                prn = int(f[i])
                self.sats[prn] = [prn, _float(f[i + 2], 0.0), _float(f[i + 1], 0.0),
                                  int(f[i + 3]) if f[i + 3].isdigit() else 0, False]
        elif kind == 'GST':
            # GST: time, rms, semi-major, semi-minor, orientation, lat err, lon err, alt err (1-sigma, metres)
            la, lo, al = _float(g[6]), _float(g[7]), _float(g[8])
            if not (math.isnan(la) or math.isnan(lo)):
                self.f['h_acc'] = math.hypot(la, lo)
            if not math.isnan(al):
                self.f['v_acc'] = al

    def _pos(self, lat, ns, lon, ew):
        la, lo = nmea_coord(lat, ns), nmea_coord(lon, ew)
        if not (math.isnan(la) or math.isnan(lo)):
            self.f['lat'], self.f['lon'], self.have_pos = la, lo, True

    def fix(self):
        f = dict(self.f)
        t = nmea_time(self.time, self.date, self.today) if self.time else None
        f['utc_ns'] = t or 0
        if self.have_pos and self.rmc_valid is not False and self.gga_quality != 0:
            if self.gsa_mode in (2, 3):
                f['fix_type'] = self.gsa_mode
            else:
                f['fix_type'] = 3 if not math.isnan(f['alt']) else 2
        else:
            f['fix_type'] = 0
        if f['fix_type'] == 2:
            f['alt'] = NAN
        for prn in self.used:
            self.sats.setdefault(prn, [prn, 0.0, 0.0, 0, False])
        sats = sorted(self.sats.values(), key=lambda s: (not (s[0] in self.used), s[0]))
        f['sats'] = [(s[0], s[1], s[2], s[3], s[0] in self.used) for s in sats][:MAX_SATS]
        n = len(self.used) or f.pop('n_used_gga', 0)
        f.pop('n_used_gga', None)
        f['n_used'] = n
        if math.isnan(f['h_acc']) and not math.isnan(f['hdop']):
            f['h_acc'] = f['hdop'] * UERE_M
        if math.isnan(f['v_acc']) and f['fix_type'] == 3:
            f['v_acc'] = (f['vdop'] if not math.isnan(f['vdop']) else
                          (f['hdop'] * 1.5 if not math.isnan(f['hdop']) else NAN)) * UERE_M
        return f


TIMED = ('RMC', 'GGA', 'GLL', 'GST', 'ZDA')


def nmea_epochs(lines, today=None):
    """NMEA lines -> one fix per epoch (a new epoch starts when a timed sentence carries another time)"""
    out, ep = [], None
    for line in lines:
        f = nmea_ok(line)
        if not f:
            continue
        kind = f[0][-3:]
        t = None
        if kind in TIMED:
            idx = 5 if kind == 'GLL' else 1
            t = f[idx] if len(f) > idx else ''
        if ep is None or (t and ep.time and t != ep.time):
            if ep is not None:
                out.append(ep.fix())
            ep = NmeaEpoch(today)
        if t and not ep.time:
            ep.time = t
        ep.add(f)
    if ep is not None and (ep.time or ep.sats):
        out.append(ep.fix())
    return out


def nmea_fix(text, today=None):
    """the last complete fix in a block of NMEA (ModemManager's GPS_NMEA value: the latest sentence of each kind)"""
    eps = nmea_epochs(text.replace('\r', '\n').split('\n'), today)
    if not eps:
        return None
    if len(eps) > 1:                  # sentences of two times: merge, the newest wins per field (MM keeps one of each)
        ep = NmeaEpoch(today)
        for line in text.replace('\r', '\n').split('\n'):
            f = nmea_ok(line)
            if f:
                ep.add(f)
        f = ep.fix()
        f['utc_ns'] = max(e['utc_ns'] for e in eps)
        return f
    return eps[0]


# ---------------------------------------------------------------- sources

def fake_file(ctx):
    f = (getattr(ctx, 'env', None) or os.environ).get('HOSTBRIDGE_LOCATION_FILE')
    if f:
        return f
    return os.path.join(os.path.dirname(os.path.abspath(getattr(ctx, 'path', '.') or '.')), 'location.json')


def read_fake(path):
    try:
        with open(path) as f:
            d = json.load(f)
        return d if isinstance(d, dict) else {}
    except (OSError, ValueError):
        return {}


def write_fake(path, d):
    """sydb location: replace the fake source's description (atomic)"""
    tmp = path + '.tmp'
    with open(tmp, 'w') as f:
        json.dump(d, f)
    os.replace(tmp, path)


def point_fix(d, now_ns):
    """a fixed point description -> fix"""
    f = empty_fix(now_ns)
    f['lat'], f['lon'] = float(d['lat']), float(d['lon'])
    f['alt'] = float(d['alt']) if d.get('alt') is not None else NAN
    f['h_acc'] = float(d.get('h_acc', 10.0))
    f['v_acc'] = float(d.get('v_acc', f['h_acc'] * 1.5)) if not math.isnan(f['alt']) else NAN
    f['speed'] = float(d.get('speed', 0.0))
    f['course'] = float(d.get('course', 0.0))
    f['speed_acc'] = float(d.get('speed_acc', 0.5))
    f['course_acc'] = float(d.get('course_acc', 10.0))
    f['fix_type'] = 3 if not math.isnan(f['alt']) else 2
    n = int(d.get('sats', 8))
    f['sats'] = [(i + 1, (i * 360.0 / max(n, 1)) % 360.0, 15.0 + (i * 9) % 70, 30 + (i * 3) % 15, True)
                 for i in range(min(n, MAX_SATS))]
    f['hdop'] = float(d.get('hdop', 1.0))
    f['vdop'] = float(d.get('vdop', 1.5))
    f['pdop'] = float(d.get('pdop', 1.8))
    return f


class FakeSource:
    """the fake source of a QEMU session: the description file read at every fix (so `sydb location` acts at once)"""

    def __init__(self, path):
        self.path = path
        self.replay_key, self.epochs, self.pos = None, [], 0

    def sources(self):
        return SRC_FAKE

    def start(self):
        return True

    def stop(self):
        pass

    def next_fix(self, now_ns):
        d = read_fake(self.path) if self.path and os.path.exists(self.path) else dict(DEFAULT_POINT)
        now_ns += int(float(d.get('time_offset_s', 0)) * 1e9)     # a skewed GNSS time (tests: clock skew)
        if d.get('off'):
            return empty_fix(now_ns)
        if d.get('nmea'):
            p = d['nmea']
            if not os.path.isabs(p):
                p = os.path.join(os.path.dirname(os.path.abspath(self.path)), p)
            try:
                key = (p, os.stat(p).st_mtime_ns)
            except OSError:
                return empty_fix(now_ns)
            if key != self.replay_key:
                with open(p, errors='replace') as fh:
                    self.epochs = nmea_epochs(fh, now_ns)
                self.replay_key, self.pos = key, 0
            if not self.epochs:
                return empty_fix(now_ns)
            if self.pos >= len(self.epochs):
                if not d.get('loop', True):
                    f = dict(self.epochs[-1])
                    f['utc_ns'] = now_ns
                    return f
                self.pos = 0
            f = dict(self.epochs[self.pos])
            self.pos += 1
            f['utc_ns'] = now_ns      # replayed positions, today's time (an old time would be a stale fix)
            return f
        if 'lat' in d and 'lon' in d:
            return point_fix(d, now_ns)
        return point_fix(DEFAULT_POINT, now_ns)


def busctl(*args):
    sys.path.insert(0, HERE)
    try:
        import modemstate
    finally:
        sys.path.remove(HERE)
    return modemstate.busctl(*args)


class MMSource:
    """ModemManager's Location interface (real mode). `bus` = busctl(...) -> parsed JSON or None (tests replace it)"""

    def __init__(self, bus=busctl, log=None):
        self.bus, self.log = bus, log or (lambda t: None)
        self.path, self.caps = None, 0
        self.noted = False

    def find(self):
        objs = self.bus('call', MM, '/org/freedesktop/ModemManager1', 'org.freedesktop.DBus.ObjectManager',
                        'GetManagedObjects')
        self.path, self.caps = None, 0
        try:
            for path, ifaces in objs['data'][0].items():
                loc = ifaces.get(MM_LOC)
                if loc is not None:
                    self.path = path
                    self.caps = int(loc.get('Capabilities', {}).get('data', 0))
                    break
        except (KeyError, IndexError, AttributeError, TypeError, ValueError):
            pass
        if not self.path and not self.noted:
            self.noted = True
            self.log('location: no ModemManager modem with a Location interface (busctl): no GNSS source')
        return self.path

    def sources(self):
        if not self.find():
            return 0
        return SRC_GNSS if self.caps & (MM_GPS_RAW | MM_GPS_NMEA) else 0

    def enabled(self):
        r = self.bus('get-property', MM, self.path, MM_LOC, 'Enabled')
        try:
            return int(r['data'])
        except (KeyError, TypeError, ValueError):
            return 0

    def setup(self, on):
        if not self.path and not self.find():
            return False
        want = MM_GPS_RAW | MM_GPS_NMEA
        cur = self.enabled()
        new = (cur | (want & self.caps)) if on else (cur & ~want)
        ok = self.bus('call', MM, self.path, MM_LOC, 'Setup', 'ub', str(new), 'false') is not None
        if on:
            self.bus('call', MM, self.path, MM_LOC, 'SetGpsRefreshRate', 'u', '1')
        self.log('location: ModemManager Setup(0x%x) %s' % (new, 'done' if ok else 'failed'))
        return ok

    def start(self):
        return self.setup(True)

    def stop(self):
        if self.path:
            self.setup(False)

    def next_fix(self, now_ns):
        if not self.path:
            return empty_fix(now_ns)
        r = self.bus('call', MM, self.path, MM_LOC, 'GetLocation')
        try:
            loc = r['data'][0]
        except (KeyError, IndexError, TypeError):
            return empty_fix(now_ns)
        return mm_location_fix(loc, now_ns)


def mm_location_fix(loc, now_ns):
    """ModemManager's GetLocation a{uv} (busctl JSON: {"4": {"type": "s", "data": NMEA}, "2": {"type": "a{sv}",
    "data": {...}}}) -> fix; NMEA preferred (DOP, satellites, speed), the raw dict when there is no NMEA position"""
    def val(k):
        v = loc.get(str(k)) if isinstance(loc, dict) else None
        return v.get('data') if isinstance(v, dict) else v
    f = None
    nm = val(MM_GPS_NMEA)
    if isinstance(nm, str) and nm:
        f = nmea_fix(nm, now_ns)
    raw = val(MM_GPS_RAW)
    if (f is None or f['fix_type'] < 2) and isinstance(raw, dict) and raw:
        g = {k: (v.get('data') if isinstance(v, dict) else v) for k, v in raw.items()}
        if g.get('latitude') is not None and g.get('longitude') is not None:
            f = f or empty_fix(now_ns)
            f['lat'], f['lon'] = float(g['latitude']), float(g['longitude'])
            alt = g.get('altitude')
            f['alt'] = float(alt) if alt is not None else NAN
            f['fix_type'] = 3 if alt is not None else 2
            if math.isnan(f['h_acc']):
                f['h_acc'] = 20.0                     # MM's raw dict has no accuracy [I: a GNSS order of magnitude]
            t = g.get('utc-time')
            f['utc_ns'] = (nmea_time(t, None, now_ns) if isinstance(t, str) else None) or now_ns
    if f is None:
        return empty_fix(now_ns)
    if not f['utc_ns']:
        f['utc_ns'] = now_ns
    return f


# ---------------------------------------------------------------- the channel

class Handler:
    def __init__(self, ctx, channel, source=None):
        self.ctx, self.ch = ctx, channel
        self.real = getattr(ctx, 'mode', 'fake') == 'real'
        self.log = getattr(ctx, 'log', None) or (lambda t: None)
        self.src = source or (MMSource(log=self.log) if self.real else FakeSource(fake_file(ctx)))
        self.started = False
        self.one_shot = True
        self.interval = TICK
        self.timer = None
        self.status = None                    # (device, quality) last sent
        self.device = DEV_READY if self.src.sources() else DEV_ERROR
        self.quality = Q_LOSS
        self.fixes = 0
        ctx.call_later(0, self._send_status)  # after the open's reply

    def _send_status(self):
        s = (self.device, self.quality)
        if s != self.status:
            self.status = s
            self.ch.notify(OP_STATUS, KErrNone, struct.pack('<II', *s))

    def _cancel(self):
        if self.timer:
            self.timer.cancelled = True
        self.timer = None

    def _tick(self):
        self.timer = None
        if not self.started:
            return
        f = self.src.next_fix(time.time_ns())
        good = f['fix_type'] >= 2
        self.quality = Q_NORMAL if good else (Q_PARTIAL if f['sats'] else Q_LOSS)
        self.device = DEV_ACTIVE
        self._send_status()
        if good or not self.one_shot:
            self.ch.notify(OP_FIX, KErrNone, pack_fix(f))
            self.fixes += 1
            self.note('FIX type %d %.6f %.6f' % (f['fix_type'], f['lat'], f['lon']))
        if good and self.one_shot:
            self.started = False              # done: the module asks again for the next fix
            return
        self.timer = self.ctx.call_later(self.interval, self._tick)

    def _start(self, data):
        if len(data) < 16:
            return KErrArgument
        interval_ms, max_fix_s, h_acc, v_acc = struct.unpack_from('<IIff', data)
        delay_ms = struct.unpack_from('<I', data, 16)[0] if len(data) >= 20 else 0
        if not self.src.sources():
            self.device = DEV_ERROR
            self._send_status()
            return KErrNotReady
        if not self.started and not self.src.start():
            self.device = DEV_ERROR
            self._send_status()
            return KErrNotReady
        self._cancel()
        self.started = True
        self.one_shot = interval_ms == 0
        self.interval = max(TICK, interval_ms / 1000.0)
        self.timer = self.ctx.call_later(min(delay_ms, 60000) / 1000.0, self._tick)
        self.note('START interval %d ms, max %d s, delay %d ms' % (interval_ms, max_fix_s, delay_ms))
        return KErrNone

    def note(self, text):
        """the log, without repeating a line for every fix of a tracking session (the first 20, then every 100th)"""
        self.notes = getattr(self, 'notes', 0) + 1
        if self.notes <= 20 or self.notes % 100 == 0:
            self.log('location: %s (fixes sent %d)' % (text, self.fixes))

    def _stop(self, device=DEV_INACTIVE):
        self._cancel()
        was = self.started
        self.started = False
        self.src.stop()
        if was or self.device == DEV_ACTIVE:
            self.device = device
            self._send_status()

    def request(self, id, op, data):
        if op == OP_INFO:
            src = self.src.sources()
            flags = FLAG_ALT | FLAG_COURSE | FLAG_SATS if src else 0
            return KErrNone, struct.pack('<II', src, flags)
        if op == OP_START:
            return self._start(data), b''
        if op == OP_STOP:
            self.note('STOP')
            self._stop()
            return KErrNone, b''
        if op == OP_POWER:
            if len(data) < 4:
                return KErrArgument, b''
            mode = struct.unpack_from('<I', data)[0]
            self.note('POWER %d' % mode)
            if mode >= 2:
                self._stop()
            return KErrNone, b''
        return KErrNotSupported, b''

    def cancel(self, id):
        pass

    def close(self):
        self._cancel()
        if self.started:
            self.started = False
            self.src.stop()


def create(ctx, channel):
    return Handler(ctx, channel)

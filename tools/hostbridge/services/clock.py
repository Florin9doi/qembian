"""Host-bridge service `clock`: the host's UTC time and time zone for our clocknitzplugin.dll (src/adaptation/hbclock,
docs/hostbridge/clock.md), the 808's automatic-time source (clockserver -> User::SetUTCTime, RTz::SetTimeZoneL).
Replaces hostbridged's old built-in test clock (op 1 keeps its first three fields). Original work.

  op 1  -> TIME: u64 realtime_ns (CLOCK_REALTIME), u64 monotonic_ns, i32 utc_offset_s (incl. DST), i32 dst_s,
           u32 flags (bit 0 synchronised, bit 1 zone known), u8 name_len, name (the zone as the 808's tz database
           names it: the host's Olson name through SYMBIAN_ZONE, e.g. Europe/Kyiv -> Europe/Kiev; ASCII, <= 64)
  op 2  u32 min_interval_ms -> status; then NOTIFY op 1 (TIME) at once and on every change (rate-limited)
  op 3  -> status; no more notifications
  op 4  u64 utc_ns -> status: set the host clock. Real mode: KErrNotSupported (Linux owns time: NTP).
                      Fake mode: the fake clock jumps there
Subscribed from the open on (min interval 1000 ms), so a channel the guest's LDD re-opens after a daemon restart
(HOSTUP) gets the time without asking. A change = the zone, offset, DST or flags differ, or the clock stepped by more
than 1 s against CLOCK_MONOTONIC (NTP slews do not count). Polled every 0.5 s (fake) / 1 s (real).
Errors: unknown op KErrNotSupported, short payload KErrArgument.

real  time.time_ns(); zone: $TZ (a name), else the /etc/localtime link's name, else the libc zone (no name);
      offset/DST of a named zone through zoneinfo; synchronised: adjtimex() != TIME_ERROR
fake  a steppable fake clock: HOSTBRIDGE_CLOCK_FILE, else <socket's directory>/clock.json (sydb sessions:
      <session>/clock.json, written by `sydb clock`): {"offset_ns": N (added to the PC's clock), "zone": "Area/City",
      "synced": true}; missing: offset 0 and the PC's own zone
"""
import ctypes
import json
import os
import struct
import time
from datetime import datetime, timezone

KErrNone, KErrNotSupported, KErrArgument = 0, -5, -6
OP_TIME, OP_SUBSCRIBE, OP_STOP, OP_SET = 1, 2, 3, 4
FLAG_SYNCED, FLAG_ZONE = 1, 2
DEFAULT_INTERVAL_MS = 1000
STEP_NS = 1000000000            # a jump of the wall clock against the monotonic one larger than this is a step
MAX_NAME = 64

# Olson names the 808's tz database (Belle FP2, tzdb.dbz: rules of about 2011) does not have: renamed zones and zones
# created later, each to the 808's zone that keeps (or kept in 2011) the same time [names checked against the
# 808's tzdb word list; offsets of the newer zones may differ from what that old database says: hacks.md H-clock-hostbridge]
SYMBIAN_ZONE = {
    'Europe/Kyiv': 'Europe/Kiev',
    'America/Nuuk': 'America/Godthab',
    'Asia/Yangon': 'Asia/Rangoon',
    'Asia/Calcutta': 'Asia/Kolkata',
    'Asia/Katmandu': 'Asia/Kathmandu',
    'Asia/Saigon': 'Asia/Ho_Chi_Minh',
    'Asia/Ulan_Bator': 'Asia/Ulaanbaatar',
    'Atlantic/Faeroe': 'Atlantic/Faroe',
    'Africa/Asmera': 'Africa/Asmara',
    'Pacific/Kanton': 'Pacific/Enderbury',
    'Pacific/Truk': 'Pacific/Chuuk',
    'Pacific/Ponape': 'Pacific/Pohnpei',
    'America/Ciudad_Juarez': 'America/Ojinaga',
    'America/Punta_Arenas': 'America/Santiago',
    'Europe/Kirov': 'Europe/Moscow',
    'Europe/Astrakhan': 'Europe/Samara',
    'Europe/Saratov': 'Europe/Samara',
    'Europe/Ulyanovsk': 'Europe/Samara',
    'Europe/Busingen': 'Europe/Zurich',
    'Asia/Barnaul': 'Asia/Novosibirsk',
    'Asia/Tomsk': 'Asia/Novosibirsk',
    'Asia/Chita': 'Asia/Yakutsk',
    'Asia/Khandyga': 'Asia/Yakutsk',
    'Asia/Ust-Nera': 'Asia/Vladivostok',
    'Asia/Srednekolymsk': 'Asia/Magadan',
    'Asia/Famagusta': 'Asia/Nicosia',
    'Asia/Atyrau': 'Asia/Aqtau',
    'Asia/Qostanay': 'Asia/Qyzylorda',
    'Pacific/Bougainville': 'Pacific/Port_Moresby',
    'America/Kralendijk': 'America/Curacao',
    'America/Lower_Princes': 'America/Curacao',
    'America/Creston': 'America/Phoenix',
    'America/North_Dakota/Beulah': 'America/Chicago',
    'America/Fort_Nelson': 'America/Vancouver',
    'UTC': 'Etc/UTC', 'Etc/Universal': 'Etc/UTC', 'Etc/Zulu': 'Etc/UTC', 'Universal': 'Etc/UTC', 'Zulu': 'Etc/UTC',
    'GMT': 'Etc/GMT', 'Etc/Greenwich': 'Etc/GMT', 'Greenwich': 'Etc/GMT', 'GMT0': 'Etc/GMT', 'Etc/GMT0': 'Etc/GMT',
}


def symbian_zone(name):
    """the 808's name for an Olson zone name ('' stays ''); posix/ and right/ prefixes dropped"""
    if not name:
        return ''
    for p in ('posix/', 'right/'):
        if name.startswith(p):
            name = name[len(p):]
    return SYMBIAN_ZONE.get(name, name)


def zone_from_link(path='/etc/localtime'):
    """the Olson name /etc/localtime links to ('' when it is a copy, not a link, or missing)"""
    try:
        target = os.path.realpath(path) if os.path.islink(path) else ''
    except OSError:
        return ''
    i = target.find('zoneinfo/')
    return target[i + len('zoneinfo/'):] if i >= 0 else ''


def host_zone_name():
    tz = os.environ.get('TZ', '')
    if tz.startswith(':'):
        tz = tz[1:]
    if tz and '/' in tz and not tz.startswith('/'):
        return tz
    if tz.startswith('/'):
        return zone_from_link(tz) if os.path.islink(tz) else ''
    return zone_from_link()


def zone_offsets(name, utc_ns):
    """(utc_offset_s incl. DST, dst_s) of zone `name` at utc_ns, None when the zone is not known here"""
    try:
        from zoneinfo import ZoneInfo
        z = ZoneInfo(name)
    except Exception:
        return None
    t = datetime.fromtimestamp(utc_ns / 1e9, tz=timezone.utc).astimezone(z)
    d = t.dst()
    return int(t.utcoffset().total_seconds()), int(d.total_seconds()) if d else 0


def libc_offsets():
    lt = time.localtime()
    return lt.tm_gmtoff, (3600 if lt.tm_isdst > 0 else 0)   # libc gives no DST amount: one hour [I]


TIME_ERROR = 5


def ntp_synced():
    """adjtimex() state != TIME_ERROR (no NTP, or not yet in sync); unknown (no adjtimex) counts as synchronised"""
    try:
        libc = ctypes.CDLL(None, use_errno=True)
        buf = ctypes.create_string_buffer(512)    # struct timex, modes = 0: read only
        return libc.adjtimex(buf) != TIME_ERROR
    except (OSError, AttributeError):
        return True


def pack_time(realtime_ns, monotonic_ns, offset_s, dst_s, flags, name):
    n = name.encode('ascii', 'replace')[:MAX_NAME]
    return struct.pack('<QQiiIB', realtime_ns, monotonic_ns, offset_s, dst_s, flags, len(n)) + n


def unpack_time(data):
    """the TIME payload as a dict (tests, sydb)"""
    real, mono, off, dst, flags, n = struct.unpack_from('<QQiiIB', data)
    return {'realtime_ns': real, 'monotonic_ns': mono, 'offset_s': off, 'dst_s': dst, 'flags': flags,
            'zone': data[29:29 + n].decode('ascii', 'replace')}


def fake_file(ctx):
    f = (getattr(ctx, 'env', None) or os.environ).get('HOSTBRIDGE_CLOCK_FILE')
    if f:
        return f
    return os.path.join(os.path.dirname(os.path.abspath(getattr(ctx, 'path', '.') or '.')), 'clock.json')


def read_fake(path):
    try:
        with open(path) as f:
            d = json.load(f)
        return d if isinstance(d, dict) else {}
    except (OSError, ValueError):
        return {}


def write_fake(path, **kw):
    """sydb clock: merge kw into the fake clock file (atomic replace)"""
    d = read_fake(path)
    d.update(kw)
    tmp = path + '.tmp'
    with open(tmp, 'w') as f:
        json.dump(d, f)
    os.replace(tmp, path)
    return d


class Handler:
    def __init__(self, ctx, channel):
        self.ctx, self.ch = ctx, channel
        self.real = getattr(ctx, 'mode', 'fake') == 'real'
        self.file = None if self.real else fake_file(ctx)
        self.interval = DEFAULT_INTERVAL_MS / 1000.0
        self.subscribed, self.last, self.last_base, self.last_sent = True, None, None, None
        self.poll_timer = self.send_timer = None
        # the open is the subscription: one at once, after the daemon's open reply (a NOTIFY before it would reach
        # the guest's LDD on a channel it does not know as open yet)
        self.send_timer = ctx.call_later(0, self._deferred)
        self._schedule_poll()

    # ---- the clock
    def state(self):
        mono = time.monotonic_ns()
        if self.real:
            real = time.time_ns()
            host = host_zone_name()
            synced = ntp_synced()
        else:
            d = read_fake(self.file)
            real = time.time_ns() + int(d.get('offset_ns', 0))
            host = d.get('zone') or host_zone_name()
            synced = bool(d.get('synced', True))
        offs = zone_offsets(host, real) if host else None
        if offs is None:
            offs, host = libc_offsets(), ''
        flags = (FLAG_SYNCED if synced else 0) | (FLAG_ZONE if host else 0)
        return real, mono, offs[0], offs[1], flags, symbian_zone(host)

    def payload(self):
        return pack_time(*self.state())

    # ---- notifications
    def _send(self):
        s = self.state()
        self.last, self.last_base, self.last_sent = s[2:], s[0] - s[1], time.monotonic()
        self.ch.notify(OP_TIME, KErrNone, pack_time(*s))

    def _schedule_poll(self):
        self.poll_timer = self.ctx.call_later(1.0 if self.real else 0.5, self._poll)

    def _poll(self):
        self.poll_timer = None
        if not self.subscribed:
            return
        if self.changed() and not self.send_timer:
            wait = (self.last_sent or 0) + self.interval - time.monotonic()
            if wait <= 0:
                self._send()
            else:                                 # rate limit: deferred, not dropped
                self.send_timer = self.ctx.call_later(wait, self._deferred)
        self._schedule_poll()

    def _deferred(self):
        self.send_timer = None
        if self.subscribed:
            self._send()

    def changed(self):
        if self.last is None:
            return True
        s = self.state()
        return s[2:] != self.last or abs((s[0] - s[1]) - self.last_base) > STEP_NS

    def _stop(self):
        self.subscribed = False
        for t in (self.poll_timer, self.send_timer):
            if t:
                t.cancelled = True
        self.poll_timer = self.send_timer = None

    # ---- requests
    def request(self, id, op, data):
        if op == OP_TIME:
            return KErrNone, self.payload()
        if op == OP_SUBSCRIBE:
            if len(data) < 4:
                return KErrArgument, b''
            self._stop()
            self.interval = max(10, struct.unpack_from('<I', data)[0]) / 1000.0
            self.subscribed = True
            self.send_timer = self.ctx.call_later(0, self._deferred)    # after this request's reply
            self._schedule_poll()
            return KErrNone, b''
        if op == OP_STOP:
            self._stop()
            return KErrNone, b''
        if op == OP_SET:
            if len(data) < 8:
                return KErrArgument, b''
            if self.real:
                return KErrNotSupported, b''
            utc_ns = struct.unpack_from('<Q', data)[0]
            write_fake(self.file, offset_ns=utc_ns - time.time_ns())
            log = getattr(self.ctx, 'log', None)
            if log:
                log('clock: fake clock set to %d ns' % utc_ns)
            return KErrNone, b''
        return KErrNotSupported, b''

    def close(self):
        self._stop()


def create(ctx, channel):
    return Handler(ctx, channel)

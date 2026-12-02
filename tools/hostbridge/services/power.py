"""power: battery and charger for the 808's HWRM power state plug-in (src/adaptation/hbpowerstate), from Linux
power_supply. Contract and mapping: docs/hostbridge/power.md (from src/recovered/emadaptation/README.md).

Ops (payload little-endian):
  REQUEST op 1 get      -> {i32 level 1..7 / -1, i32 battery status 0 ok / 1 low / 2 empty / -1, i32 charging -1..5}
  NOTIFY  op 2 changed  the same payload: once when the channel opens (so a channel re-opened at HOSTUP learns the
                        values without asking), then whenever a value differs from the last one sent on the channel
Source, polled (sysfs power_supply raises no inotify events; uevents would need netlink):
  real  HOST_BATTERY / HOST_CHARGER (power_supply directories; the host profile's battery / charger), else the first
        /sys/class/power_supply/* of type Battery / with an `online` file; every 2 s
  fake  a power_supply tree of files in HOSTBRIDGE_POWER_DIR, else <socket's directory>/power_supply (a sydb session:
        <session>/power_supply/{battery,charger}/...), created at 100 %, Discharging, charger offline; `sydb battery`
        writes it; every 0.5 s
"""
import os
import struct

POLL = {'fake': 0.5, 'real': 2.0}
OP_GET, OP_CHANGED = 1, 2
KErrNotSupported = -5

# [inferred] thresholds for the battery status when the kernel gives no capacity_level (the 808's own EM server decides
# this from its voltage model; Linux fuel gauges usually publish capacity_level themselves)
EMPTY_PERCENT = 5
LOW_PERCENT = 15


def read(path):
    """a sysfs attribute's text, or None (missing, unreadable, empty)"""
    if not path:
        return None
    try:
        with open(path, 'rb') as f:
            t = f.read(256).decode('ascii', 'replace').strip()
    except OSError:
        return None
    return t or None


def read_int(path):
    t = read(path)
    try:
        return int(t) if t is not None else None
    except ValueError:
        return None


def level_of(capacity):
    """bars 1..7 from percent (README proposal: 1 + (capacity*6 + 50)/100, clamped); -1 unknown"""
    if capacity is None:
        return -1
    c = min(100, max(0, capacity))
    return min(7, max(1, 1 + (c * 6 + 50) // 100))


def battery_status_of(capacity, capacity_level, online):
    """0 ok, 1 low ("Battery low"), 2 empty ("Recharge battery"), -1 unknown. On the charger the battery is ok
    (a plugged charger is never "low": the H-em-host bug of 2026-11-29)."""
    if online:
        return 0
    lvl = (capacity_level or '').lower()
    if lvl == 'critical':
        return 2
    if lvl == 'low':
        return 1
    if lvl in ('normal', 'high', 'full'):
        return 0
    if capacity is None:
        return -1
    if capacity <= EMPTY_PERCENT:
        return 2
    if capacity <= LOW_PERCENT:
        return 1
    return 0


def charging_of(online, status, health):
    """KHWRMChargingStatus: -1 error, 0 not connected, 1 charging, 2 connected not charging, 4 complete
    (3 almost complete and 5 charging continued have no power_supply counterpart)"""
    if online is None:
        return -1
    if not online:
        return 0
    if health and health.lower() not in ('good', 'unknown'):
        return -1
    s = (status or '').lower()
    return {'charging': 1, 'full': 4, 'not charging': 2, 'discharging': 2}.get(s, 1)


def values(battery_dir, charger_dir):
    """(level, battery status, charging status) from two power_supply directories (either may be None)"""
    j = lambda d, n: os.path.join(d, n) if d else None
    capacity = read_int(j(battery_dir, 'capacity'))
    if capacity is not None and not 0 <= capacity <= 1000:
        capacity = None                                   # garbage
    status = read(j(battery_dir, 'status'))
    online = read_int(j(charger_dir, 'online'))
    if online is not None:
        online = 1 if online else 0
    elif status and status.lower() in ('charging', 'full', 'not charging'):
        online = 1                                        # no charger node: the battery says it is on one
    elif status and status.lower() == 'discharging':
        online = 0
    return (level_of(capacity),
            battery_status_of(capacity, read(j(battery_dir, 'capacity_level')), online),
            charging_of(online, status, read(j(battery_dir, 'health'))))


def find_supplies(root='/sys/class/power_supply'):
    """(battery dir, charger dir) of a Linux phone without a host profile: the first of type Battery, the first
    other one that has `online` (prefer USB)"""
    bat = chg = None
    try:
        names = sorted(os.listdir(root))
    except OSError:
        return None, None
    for n in names:
        d = os.path.join(root, n)
        t = (read(os.path.join(d, 'type')) or '').lower()
        if t == 'battery' and not bat:
            bat = d
        elif t != 'battery' and os.path.exists(os.path.join(d, 'online')):
            if not chg or t == 'usb':
                chg = d
    return bat, chg


FAKE_DEFAULTS = {'battery': {'type': 'Battery', 'capacity': '100', 'status': 'Discharging', 'health': 'Good'},
                 'charger': {'type': 'USB', 'online': '0'}}


def fake_root(ctx):
    d = os.environ.get('HOSTBRIDGE_POWER_DIR')
    if not d:
        d = os.path.join(os.path.dirname(os.path.abspath(getattr(ctx, 'path', '.') or '.')), 'power_supply')
    return d


def ensure_fake(root):
    """the fake tree, created with FAKE_DEFAULTS where a file is missing (an existing value is kept)"""
    for sub, attrs in FAKE_DEFAULTS.items():
        os.makedirs(os.path.join(root, sub), exist_ok=True)
        for k, v in attrs.items():
            p = os.path.join(root, sub, k)
            if not os.path.exists(p):
                with open(p, 'w') as f:
                    f.write(v + '\n')
    return os.path.join(root, 'battery'), os.path.join(root, 'charger')


def set_fake(root, capacity=None, online=None, status=None, capacity_level=None, health=None):
    """write the fake tree (sydb battery, tests); None leaves a value as it is, '' removes the file"""
    ensure_fake(root)
    for sub, name, v in (('battery', 'capacity', capacity), ('charger', 'online', online), ('battery', 'status', status),
                         ('battery', 'capacity_level', capacity_level), ('battery', 'health', health)):
        if v is None:
            continue
        p = os.path.join(root, sub, name)
        if v == '':
            if os.path.exists(p):
                os.unlink(p)
            continue
        tmp = p + '.tmp'
        with open(tmp, 'w') as f:
            f.write('%s\n' % v)
        os.replace(tmp, p)


def pack(v):
    return struct.pack('<iii', *v)


class Handler:
    def __init__(self, ctx, channel):
        self.ctx, self.ch, self.last, self.timer = ctx, channel, None, None
        self.mode = getattr(ctx, 'mode', 'fake')
        if self.mode == 'real':
            bat, chg = os.environ.get('HOST_BATTERY'), os.environ.get('HOST_CHARGER')
            if not bat or not chg:
                fb, fc = find_supplies()
                bat, chg = bat or fb, chg or fc
            self.dirs = (bat, chg)
        else:
            self.dirs = ensure_fake(fake_root(ctx))
        self.log('power: battery %s, charger %s (mode %s)' % (self.dirs[0], self.dirs[1], self.mode))
        # the first NOTIFY after the open's REPLY (the daemon answers the open when create() has returned)
        if hasattr(ctx, 'call_later'):
            self.timer = ctx.call_later(0, self.poll)

    def log(self, text):
        if hasattr(self.ctx, 'log'):
            self.ctx.log(text)

    def current(self):
        return values(*self.dirs)

    def poll(self):
        v = self.current()
        if v != self.last:
            self.log('power: level %d, battery status %d, charging %d' % v)
            self.last = v
            self.ch.notify(OP_CHANGED, 0, pack(v))
        if hasattr(self.ctx, 'call_later'):
            self.timer = self.ctx.call_later(POLL.get(self.mode, 2.0), self.poll)

    def request(self, id, op, data):
        if op == OP_GET:
            return 0, pack(self.current())
        return KErrNotSupported, b''

    def cancel(self, id):
        pass

    def close(self):
        if self.timer:
            self.timer.cancelled = True
            self.timer = None


def create(ctx, channel):
    return Handler(ctx, channel)

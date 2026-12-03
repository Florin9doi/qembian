"""Linux device helpers shared by the light and haptics services (not a service: the leading "_" keeps it out of
hostbridged's discovery). Original work.

  Backlight(dir)        sysfs backlight class directory: set(percent) -> brightness = percent * max_brightness / 100
  GlPanel(path)         the GL server's channel file (GLCHAN, src/hosted/include/board/syborg_glchan.h): panel power
                        through GLCHAN_W_PANEL, the same word the hosted light model (hlight.cpp) writes; the server
                        applies it with --kms (DPMS); partial_active(): the board's partial (power-save) display band is
                        on (GLCHAN_W_PARTIAL bit 0: the 808's big-clock screensaver)
  panel_kind(env)       the host profile's panel: HOST_PANEL "oled" | "lcd" (default lcd); idle_percent(env): the
                        backlight while an OLED panel shows only the idle band, HOST_IDLE_BRIGHTNESS (default 5)
  Rumble(dev, ...)      evdev FF_RUMBLE on the input device named `dev` (or a path), one effect re-uploaded per play
  record(ctx, svc, **)  fake mode: the call is kept in ctx.records (tests) and logged (hostbridge.log: QEMU sessions)
"""
import ctypes
import fcntl
import mmap
import os
import struct

# ---------------------------------------------------------------- recording (fake mode, and a log line in both)


def record(ctx, service, **kw):
    recs = ctx.__dict__.setdefault('records', [])
    kw['service'] = service
    recs.append(kw)
    log = getattr(ctx, 'log', None)
    if log:
        log('%s: %s' % (service, ' '.join('%s=%s' % (k, v) for k, v in kw.items() if k != 'service')))


def env_of(ctx):
    return getattr(ctx, 'env', None) or os.environ


# ---------------------------------------------------------------- backlight

class Backlight:
    def __init__(self, path):
        self.dir = path
        self.max = int(open(os.path.join(path, 'max_brightness')).read().split()[0])
        if self.max <= 0:
            raise ValueError('%s: max_brightness %d' % (path, self.max))

    def value(self, percent):
        percent = max(0, min(100, percent))
        v = (percent * self.max + 50) // 100
        return max(v, 1) if percent > 0 else 0

    def set(self, percent):
        v = self.value(percent)
        with open(os.path.join(self.dir, 'brightness'), 'w') as f:
            f.write('%d\n' % v)
        return v


# ---------------------------------------------------------------- panel power through the GL server's channel

W_SRV_BELL, W_SRV_WAITING, W_PANEL, W_PARTIAL = 162, 163, 176, 178
PANEL_ON, PANEL_OFF = 1, 2
PANELS = ('oled', 'lcd')
IDLE_PERCENT = 5


def panel_kind(env):
    v = (env.get('HOST_PANEL') or 'lcd').strip().lower()
    return v if v in PANELS else 'lcd'


def idle_percent(env):
    try:
        v = int(env.get('HOST_IDLE_BRIGHTNESS') or IDLE_PERCENT)
    except ValueError:
        return IDLE_PERCENT
    return v if 1 <= v <= 100 else IDLE_PERCENT
SYS_FUTEX = {'aarch64': 98, 'x86_64': 202, 'armv7l': 240, 'armv8l': 240}


class GlPanel:
    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR)
        self.mm = mmap.mmap(self.fd, (W_PARTIAL + 4) * 4)

    def _ld(self, w):
        return struct.unpack_from('<I', self.mm, w * 4)[0]

    def _st(self, w, v):
        struct.pack_into('<I', self.mm, w * 4, v & 0xffffffff)

    def partial_active(self):
        return bool(self._ld(W_PARTIAL) & 1)

    def set(self, on):
        self._st(W_PANEL, PANEL_ON if on else PANEL_OFF)
        # ring the server (it also polls, so a lost wake only delays the change)
        self._st(W_SRV_BELL, self._ld(W_SRV_BELL) + 1)
        if self._ld(W_SRV_WAITING):
            nr = SYS_FUTEX.get(os.uname().machine)
            if nr:
                try:
                    libc = ctypes.CDLL(None, use_errno=True)
                    addr = ctypes.addressof(ctypes.c_char.from_buffer(self.mm, W_SRV_BELL * 4))
                    libc.syscall(nr, ctypes.c_void_p(addr), 1, 1, None, None, 0)    # FUTEX_WAKE, 1 waiter
                except (OSError, AttributeError, TypeError):
                    pass

    def close(self):
        self.mm.close()
        os.close(self.fd)


# ---------------------------------------------------------------- evdev force feedback

EV_FF, FF_RUMBLE = 0x15, 0x50
FF_HEAD = '=HhHHHHH'                        # type, id, direction, trigger {button, interval}, replay {length, delay}
FF_UNION_OFF = 16
FF_SIZE = 48 if struct.calcsize('P') == 8 else 44      # struct ff_effect (the union holds a pointer)
EVENT_FMT = '@llHHi'                        # struct input_event: struct timeval, type, code, value
UNTIL_STOP_MS = 30000                       # "until stopped" on the host is capped (as H-vibra-hook)


def ioc(direction, nr, size):
    return (direction << 30) | (size << 16) | (ord('E') << 8) | nr


EVIOCGNAME = ioc(2, 0x06, 256)
EVIOCSFF = ioc(1, 0x80, FF_SIZE)


def ff_effect(eid, strength, ms):
    b = bytearray(FF_SIZE)
    struct.pack_into(FF_HEAD, b, 0, FF_RUMBLE, eid, 0, 0, 0, max(0, min(0xffff, ms)), 0)
    s = max(0, min(0xffff, int(round(strength * 0xffff))))
    struct.pack_into('=HH', b, FF_UNION_OFF, s, s)          # strong, weak magnitude
    return b


class Rumble:
    """open the device: `dev` is a path (starts with "/") or an evdev name looked up in input_dir"""
    def __init__(self, dev, input_dir='/dev/input', ioctl=None):
        self.ioctl = ioctl or fcntl.ioctl
        self.fd, self.path, self.id = None, None, -1
        cands = [dev] if dev.startswith('/') else [
            os.path.join(input_dir, f) for f in sorted(os.listdir(input_dir), key=lambda f: (len(f), f))
            if f.startswith('event')]
        for p in cands:
            try:
                fd = os.open(p, os.O_RDWR)
            except OSError:
                continue
            if not dev.startswith('/'):
                try:
                    name = bytearray(256)
                    self.ioctl(fd, EVIOCGNAME, name, True)
                    if name.split(b'\0', 1)[0].decode('utf-8', 'replace') != dev:
                        os.close(fd)
                        continue
                except OSError:
                    os.close(fd)
                    continue
            self.fd, self.path = fd, p
            break
        if self.fd is None:
            raise OSError('no evdev device %s (or not writable)' % dev)

    def _event(self, code, value):
        os.write(self.fd, struct.pack(EVENT_FMT, 0, 0, EV_FF, code, value))

    def play(self, strength, ms):
        """strength 0..1; ms 0 = until stop()"""
        eff = ff_effect(self.id, strength, ms if ms > 0 else UNTIL_STOP_MS)
        self.ioctl(self.fd, EVIOCSFF, eff, True)
        self.id = struct.unpack_from('=h', eff, 2)[0]
        self._event(self.id, 1)

    def stop(self):
        if self.id >= 0:
            self._event(self.id, 0)

    def close(self):
        if self.fd is not None:
            os.close(self.fd)
            self.fd = None

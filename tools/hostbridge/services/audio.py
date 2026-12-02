"""Host-bridge service `audio`: PCM play and record for our PCM16 hardware device (src/adaptation/audiobridge, the
808's rawhwdevice.dll replaced), docs/hostbridge/audio.md. One stream per channel; message mode (every buffer one
REQUEST, answered when the host has queued it, which paces the guest). Original work.

Ops (payload little-endian; reply status 0 or a Symbian error):
  1 OPEN     {u32 dir 0 play / 1 record, u32 rate Hz, u16 channels 1|2, u16 format 1 = S16_LE, u32 period bytes,
              u32 periods, u32 transport 0 = message}  -> {u32 stream 1, u32 host buffer bytes, u32 ring 0}
             again on an open channel: the old stream is closed first
  2 WRITE    PCM (play)            -> when queued: {u32 frames queued so far (low word), u32 xruns}
  3 READ     {u32 max bytes}       -> captured PCM (record), whole frames, <= max and <= 8192; answered once at least
                                      min(max, one period) is there
  4 PAUSE    5 RESUME              -> {}
  6 DRAIN                          -> when everything written has been played (play; record: at once)
  7 STOP                           -> drop queued data / pending WRITEs (answered KErrCancel); the stream stays open
  8 CLOSE                          -> the stream closes (also when the channel closes)
  9 POSITION                       -> {u64 frames played / captured, u32 xruns, u32 delay frames}
 10 SET_VOLUME {u32 0..0x10000}    -> recorded (fake) / logged (real); the gain path is a later task
NOTIFY (from the host, unsolicited): 3 LOST {i32 error} when the device fails while open (pending requests are then
answered with that error). Ops 1..10 stay valid when a shared ring is added (transport 1, task hostbridge-pcm-ring):
OPEN returns the ring, WRITE/READ are replaced by the ring's counters, NOTIFY 1 PERIOD / 2 XRUN wake the guest.

Modes:
  fake  play: every stream to a WAV file in HOSTBRIDGE_AUDIO_DIR, else <socket's directory>/audio (a sydb session:
        <session>/audio/play-NNN.wav, the header kept valid after each write), consumed in real time by a virtual
        device of HOSTBRIDGE_AUDIO_BUFFER_MS (default 200) ms; record: HOSTBRIDGE_AUDIO_RECORD (a WAV of 16-bit PCM,
        looped) else a 1 kHz sine at 1/4 full scale, produced in real time.
  real  ALSA through libasound.so.2 (ctypes; the phone needs alsa-lib): PCM HOST_ALSA_PCM, else
        plughw:CARD=<HOST_ALSA_CARD>, else "default"; latency HOST_AUDIO_LATENCY_MS (default 100); non-blocking,
        polled by the daemon's timers (no thread).
"""
import ctypes
import ctypes.util
import math
import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _hostdev as hd  # noqa: E402

KErrNone, KErrNotFound, KErrGeneral, KErrCancel = 0, -1, -2, -3
KErrNotSupported, KErrArgument, KErrNotReady, KErrInUse, KErrDied = -5, -6, -18, -14, -13

OPEN, WRITE, READ, PAUSE, RESUME, DRAIN, STOP, CLOSE, POSITION, SET_VOLUME, SET_ROUTE = range(1, 12)
N_PERIOD, N_XRUN, N_LOST = 1, 2, 3
PLAY, RECORD = 0, 1
S16_LE, S24_32 = 1, 2               # guest sample formats (OPEN's u16 format)
OUTPUTS = {0: 'speaker', 1: 'earpiece', 2: 'headset', 3: 'bt', 4: 'hdmi', 5: 'usb'}
MAX_PAYLOAD = 8192
RATES = (8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000)
POLL_MIN = 0.002                       # s: the earliest retry of a waiting request


def env_int(env, key, default):
    try:
        return int(env.get(key, default))
    except (TypeError, ValueError):
        return default


# ---------------------------------------------------------------- fake device (QEMU sessions, tests)

class FakePlay:
    """A device that consumes `rate` frames per second from a buffer of `cap` frames, writing what it gets to a WAV."""

    def __init__(self, rate, ch, cap, path, clock):
        self.rate, self.ch, self.cap, self.clock = rate, ch, cap, clock
        self.written = 0                 # frames accepted
        self.played_base, self.t0 = 0, None     # frames played before t0; t0 = None: not consuming (paused/idle)
        self.xruns, self.dry = 0, False
        self.paused = False
        self.path = path
        self.f = open(path, 'wb')
        self.f.write(wav_header(rate, ch, 0))

    def played(self):
        if self.t0 is None:
            return self.played_base
        p = self.played_base + int((self.clock() - self.t0) * self.rate + 1e-6)
        if p > self.written:             # ran dry; an underrun if more data follows (silence on a real device)
            self.dry = True
            self.played_base, self.t0 = self.written, None
            return self.written
        return p

    def queued(self):
        return self.written - self.played()

    def room(self):
        return self.cap - self.queued()

    def write(self, data):
        frames = len(data) // (2 * self.ch)
        self.played()
        if self.dry and frames:
            self.xruns += 1
            self.dry = False
        self.f.write(data)
        n = self.written + frames
        self.f.seek(0)
        self.f.write(wav_header(self.rate, self.ch, n))
        self.f.seek(0, 2)
        self.f.flush()
        self.written = n
        if self.t0 is None and not self.paused:
            self.t0 = self.clock() - 0.0   # starts at once (a real device starts at its threshold)
        return frames

    def wait_for(self, frames):
        """seconds until `frames` more fit (or until the queue is empty: frames = None)"""
        q = self.queued()
        need = q if frames is None else frames - (self.cap - q)
        if self.paused or self.t0 is None:
            return None if need > 0 else 0.0
        return max(0.0, need / float(self.rate))

    def pause(self, on):
        if on and not self.paused:
            self.played_base, self.t0 = self.played(), None
        elif not on and self.paused and self.written > self.played_base:
            self.t0 = self.clock()
        self.paused = on

    def drop(self):
        self.played_base, self.t0 = self.written, None    # the queued frames are not played

    def delay(self):
        return self.queued()

    def position(self):
        return self.played()

    def close(self):
        if self.f:
            self.f.close()
            self.f = None


class FakeRecord:
    """Produces `rate` frames per second from a source (looped WAV data or a sine); keeps at most `cap` frames."""

    def __init__(self, rate, ch, cap, source, clock):
        self.rate, self.ch, self.cap, self.clock = rate, ch, cap, clock
        self.src = source
        self.t0 = clock()
        self.base = 0            # frames produced before t0
        self.taken = 0           # frames handed out
        self.xruns = 0
        self.paused = False

    def produced(self):
        if self.paused:
            return self.base
        return self.base + int((self.clock() - self.t0) * self.rate + 1e-6)

    def available(self):
        a = self.produced() - self.taken
        if a > self.cap:         # overrun: the oldest are lost
            self.xruns += 1
            self.taken += a - self.cap
            a = self.cap
        return a

    def read(self, frames):
        frames = min(frames, self.available())
        out = self.src.frames(self.taken, frames)
        self.taken += frames
        return out

    def wait_for(self, frames):
        if self.paused:
            return None
        return max(0.0, (frames - self.available()) / float(self.rate))

    def pause(self, on):
        if on and not self.paused:
            self.base, self.paused = self.produced(), True
        elif not on and self.paused:
            self.t0, self.paused = self.clock(), False

    def drop(self):
        self.taken = max(self.taken, self.produced())

    def delay(self):
        return self.available()

    def position(self):
        return self.taken

    def close(self):
        pass


class Sine:
    def __init__(self, rate, ch, hz=1000, amp=8192):
        self.rate, self.ch, self.hz, self.amp = rate, ch, hz, amp

    def sample(self, i):
        return int(round(self.amp * math.sin(2 * math.pi * self.hz * i / self.rate)))

    def frames(self, start, n):
        out = bytearray()
        for i in range(start, start + n):
            out += struct.pack('<h', self.sample(i)) * self.ch
        return bytes(out)


class Looped:
    """frames of a 16-bit PCM WAV, converted to the stream's channel count, looped (rate as is: a test source)"""

    def __init__(self, path, ch):
        rate, fch, data = read_wav(path)
        frames = [data[i:i + 2 * fch] for i in range(0, len(data) - 2 * fch + 1, 2 * fch)]
        if not frames:
            raise ValueError('%s: no PCM frames' % path)
        self.data = b''.join((f[:2] * ch if fch != ch else f) for f in frames)
        self.fsize, self.n = 2 * ch, len(frames)

    def frames(self, start, n):
        out = bytearray()
        for i in range(start, start + n):
            j = (i % self.n) * self.fsize
            out += self.data[j:j + self.fsize]
        return bytes(out)


def wav_header(rate, ch, frames):
    data = frames * 2 * ch
    return struct.pack('<4sI4s4sIHHIIHH4sI', b'RIFF', 36 + data, b'WAVE', b'fmt ', 16, 1, ch, rate, rate * 2 * ch,
                       2 * ch, 16, b'data', data)


def read_wav(path):
    """(rate, channels, PCM bytes) of a 16-bit PCM WAV"""
    with open(path, 'rb') as f:
        b = f.read()
    if b[:4] != b'RIFF' or b[8:12] != b'WAVE':
        raise ValueError('%s: not a WAV file' % path)
    i, rate, ch, bits, data = 12, None, None, None, None
    while i + 8 <= len(b):
        cid, size = b[i:i + 4], struct.unpack_from('<I', b, i + 4)[0]
        body = b[i + 8:i + 8 + size]
        if cid == b'fmt ':
            fmt, ch, rate = struct.unpack_from('<HHI', body)
            bits = struct.unpack_from('<H', body, 14)[0]
            if fmt != 1 or bits != 16:
                raise ValueError('%s: not 16-bit PCM' % path)
        elif cid == b'data':
            data = body
        i += 8 + size + (size & 1)
    if rate is None or data is None:
        raise ValueError('%s: no fmt/data chunk' % path)
    return rate, ch, data


# ---------------------------------------------------------------- ALSA (real mode)

class AlsaError(Exception):
    def __init__(self, err, what):
        Exception.__init__(self, '%s: %s' % (what, err))
        self.err = err


class AlsaLib:
    """the few libasound calls we use, as Python methods (tests replace this object)"""
    PCM_STREAM_PLAYBACK, PCM_STREAM_CAPTURE, PCM_NONBLOCK = 0, 1, 1
    FORMAT_S16_LE, ACCESS_RW_INTERLEAVED = 2, 3
    STATE_SETUP, STATE_PREPARED, STATE_RUNNING, STATE_XRUN, STATE_DRAINING, STATE_PAUSED = 1, 2, 3, 4, 5, 6

    def __init__(self, path=None):
        name = path or ctypes.util.find_library('asound') or 'libasound.so.2'
        self.lib = ctypes.CDLL(name)
        L, P, I, U, L_ = self.lib, ctypes.c_void_p, ctypes.c_int, ctypes.c_uint, ctypes.c_long
        L.snd_pcm_open.argtypes = [ctypes.POINTER(P), ctypes.c_char_p, I, I]
        L.snd_pcm_set_params.argtypes = [P, I, I, U, U, I, U]
        L.snd_pcm_writei.argtypes = [P, ctypes.c_char_p, ctypes.c_ulong]
        L.snd_pcm_writei.restype = L_
        L.snd_pcm_readi.argtypes = [P, ctypes.c_char_p, ctypes.c_ulong]
        L.snd_pcm_readi.restype = L_
        L.snd_pcm_avail_update.argtypes = [P]
        L.snd_pcm_avail_update.restype = L_
        L.snd_pcm_delay.argtypes = [P, ctypes.POINTER(L_)]
        for f in ('snd_pcm_close', 'snd_pcm_prepare', 'snd_pcm_start', 'snd_pcm_drop', 'snd_pcm_drain',
                  'snd_pcm_state'):
            getattr(L, f).argtypes = [P]
        L.snd_pcm_pause.argtypes = [P, I]
        L.snd_pcm_recover.argtypes = [P, I, I]
        L.snd_strerror.restype = ctypes.c_char_p

    def strerror(self, e):
        return self.lib.snd_strerror(e).decode('ascii', 'replace')

    def _chk(self, r, what):
        if r < 0:
            raise AlsaError(r, '%s: %s' % (what, self.strerror(r)))
        return r

    def open(self, name, capture, rate, ch, latency_us):
        h = ctypes.c_void_p()
        self._chk(self.lib.snd_pcm_open(ctypes.byref(h), name.encode(), 1 if capture else 0, self.PCM_NONBLOCK),
                  'snd_pcm_open %s' % name)
        r = self.lib.snd_pcm_set_params(h, self.FORMAT_S16_LE, self.ACCESS_RW_INTERLEAVED, ch, rate, 1, latency_us)
        if r < 0:
            self.lib.snd_pcm_close(h)
            self._chk(r, 'snd_pcm_set_params %d Hz %d ch' % (rate, ch))
        return h

    def close(self, h):
        self.lib.snd_pcm_close(h)

    def avail(self, h):
        return self.lib.snd_pcm_avail_update(h)

    def delay(self, h):
        d = ctypes.c_long()
        return d.value if self.lib.snd_pcm_delay(h, ctypes.byref(d)) == 0 else 0

    def writei(self, h, data, frames):
        return self.lib.snd_pcm_writei(h, data, frames)

    def readi(self, h, frames, fsize):
        buf = ctypes.create_string_buffer(frames * fsize)
        n = self.lib.snd_pcm_readi(h, buf, frames)
        return n, (buf.raw[:n * fsize] if n > 0 else b'')

    def state(self, h):
        return self.lib.snd_pcm_state(h)

    def call(self, fn, h, *a):
        return getattr(self.lib, 'snd_pcm_' + fn)(h, *a)


class AlsaStream:
    """the FakePlay/FakeRecord interface on a non-blocking ALSA PCM"""

    def __init__(self, lib, name, capture, rate, ch, latency_ms):
        self.lib, self.capture, self.rate, self.ch, self.fsize = lib, capture, rate, ch, 2 * ch
        self.h = lib.open(name, capture, rate, ch, latency_ms * 1000)
        self.xruns, self.frames, self.paused = 0, 0, False
        self.cap = max(1, rate * latency_ms // 1000)
        if capture:
            lib.call('start', self.h)

    def _recover(self, err):
        if err in (-32, -86):            # EPIPE (xrun), ESTRPIPE (suspend)
            self.xruns += 1
            r = self.lib.call('recover', self.h, err, 1)
            if r < 0:
                raise AlsaError(r, 'snd_pcm_recover: %s' % self.lib.strerror(r))
            if self.capture:
                self.lib.call('start', self.h)
            return
        raise AlsaError(err, self.lib.strerror(err))

    def _avail(self):
        for _ in range(2):
            a = self.lib.avail(self.h)
            if a >= 0:
                return a
            self._recover(a)
        return 0

    def room(self):
        return self._avail()

    def available(self):
        return self._avail()

    def write(self, data):
        frames = len(data) // self.fsize
        done = 0
        while done < frames:
            n = self.lib.writei(self.h, data[done * self.fsize:], frames - done)
            if n == -11:                 # EAGAIN: the caller waits for room first; should not happen
                break
            if n < 0:
                self._recover(n)
                continue
            done += n
        self.frames += done
        return done

    def read(self, frames):
        n, data = self.lib.readi(self.h, frames, self.fsize)
        if n == -11:
            return b''
        if n < 0:
            self._recover(n)
            return b''
        self.frames += n
        return data

    def wait_for(self, frames):
        if self.paused:
            return None
        if frames is None:               # drain: until the device has played what it holds
            st = self.lib.state(self.h)
            if st not in (AlsaLib.STATE_RUNNING, AlsaLib.STATE_DRAINING):
                if st == AlsaLib.STATE_PREPARED and self.lib.delay(self.h) > 0:
                    self.lib.call('start', self.h)          # a sound shorter than the start threshold
                    return max(POLL_MIN, self.lib.delay(self.h) / float(self.rate))
                return 0.0
            return max(POLL_MIN, self.lib.delay(self.h) / float(self.rate))
        have = self._avail()
        return max(POLL_MIN, (frames - have) / float(self.rate)) if have < frames else 0.0

    def pause(self, on):
        if on == self.paused:
            return
        if self.lib.call('pause', self.h, 1 if on else 0) < 0:
            if on:
                self.lib.call('drop', self.h)   # no hardware pause: the queued audio is lost
            else:
                self.lib.call('prepare', self.h)
                if self.capture:
                    self.lib.call('start', self.h)
        self.paused = on

    def drop(self):
        self.lib.call('drop', self.h)
        self.lib.call('prepare', self.h)
        if self.capture:
            self.lib.call('start', self.h)

    def delay(self):
        return max(0, self.lib.delay(self.h))

    def position(self):
        return self.frames - (0 if self.capture else self.delay())

    def close(self):
        if self.h:
            self.lib.call('drop', self.h)
            self.lib.close(self.h)
            self.h = None


def alsa_error_status(e):
    return {-16: KErrInUse, -22: KErrNotSupported, -2: KErrNotFound}.get(getattr(e, 'err', 0), KErrNotReady)


# ---------------------------------------------------------------- guest formats <-> S16 interleaved

class GuestFormat:
    """the guest's sample layout: 16-bit or 24-in-32 (right-justified) samples, interleaved or planar chunks of
    `chunk` frames per channel (left chunk, then right chunk: the 808's audio engine for its 48 kHz stereo device
    link). The host side (fake WAV, ALSA) is always S16 interleaved."""

    def __init__(self, fmt, ch, chunk):
        self.fmt, self.ch = fmt, ch
        self.bps = 4 if fmt == S24_32 else 2
        self.chunk = chunk if ch == 2 and chunk else 0
        self.fsize = self.bps * ch                      # guest bytes per frame
        self.unit = self.fsize * (self.chunk or 1)      # the smallest whole piece of guest data

    def plain(self):
        return self.bps == 2 and not self.chunk

    def to_s16(self, data):
        if self.plain():
            return data
        n = len(data) // self.bps
        code = '<%d%s' % (n, 'i' if self.bps == 4 else 'h')
        v = struct.unpack_from(code, data)
        if self.bps == 4:
            v = [max(-32768, min(32767, x >> 8)) for x in v]
        if self.chunk:
            out, c = [], self.chunk
            for b in range(0, len(v), 2 * c):
                left, right = v[b:b + c], v[b + c:b + 2 * c]
                for i in range(len(left)):
                    out += (left[i], right[i] if i < len(right) else 0)
            v = out
        return struct.pack('<%dh' % len(v), *v)

    def from_s16(self, data):
        if self.plain():
            return data
        v = list(struct.unpack_from('<%dh' % (len(data) // 2), data))
        if self.chunk:
            out, c = [], self.chunk
            for b in range(0, len(v), 2 * c):
                fr = v[b:b + 2 * c]
                out += fr[0::2] + fr[1::2]
            v = out
        if self.bps == 4:
            return struct.pack('<%di' % len(v), *[x << 8 for x in v])
        return struct.pack('<%dh' % len(v), *v)


# ---------------------------------------------------------------- the service

class Handler:
    counter = [0]                        # play-NNN numbering, per daemon

    def __init__(self, ctx, channel):
        self.ctx, self.ch = ctx, channel
        self.env = hd.env_of(ctx)
        self.clock = getattr(ctx, 'monotonic', None) or time.monotonic
        self.stream = None               # FakePlay / FakeRecord / AlsaStream
        self.dir = None
        self.fsize = 0
        self.rest = b''                  # a partial frame of the last WRITE
        self.pending = []                # [id, op, data]: requests waiting for the device, in order
        self.timer = None
        self.volume = 0x10000
        self.route = None
        self.gf = GuestFormat(S16_LE, 1, 0)
        self.alsa = getattr(ctx, 'alsa', None)

    def log(self, text):
        log = getattr(self.ctx, 'log', None)
        if log:
            log('audio: ' + text)

    # ---------------------------------------------------------------- open / close
    def _open(self, data):
        if len(data) < 24:
            return KErrArgument, b''
        d, rate, chans, fmt, period, periods, transport = struct.unpack_from('<IIHHIII', data)
        chunk = struct.unpack_from('<I', data, 24)[0] if len(data) >= 28 else 0
        if d not in (PLAY, RECORD) or chans not in (1, 2) or rate not in RATES:
            return KErrNotSupported, b''
        if fmt not in (S16_LE, S24_32) or transport != 0 or chunk > 4096:
            return KErrNotSupported, b''
        self._close('reopen')
        try:
            if self.ctx.mode == 'real':
                lat = env_int(self.env, 'HOST_AUDIO_LATENCY_MS', 100)
                if self.alsa is None:
                    self.alsa = AlsaLib()
                self.stream = AlsaStream(self.alsa, self.pcm_name(), d == RECORD, rate, chans, lat)
            else:
                cap = rate * env_int(self.env, 'HOSTBRIDGE_AUDIO_BUFFER_MS', 200) // 1000
                if d == PLAY:
                    d_out = self.out_dir()
                    while True:                      # the next free number (a restarted daemon keeps the old files)
                        Handler.counter[0] += 1
                        path = os.path.join(d_out, 'play-%03d.wav' % Handler.counter[0])
                        if not os.path.exists(path):
                            break
                    self.stream = FakePlay(rate, chans, cap, path, self.clock)
                else:
                    src = self.env.get('HOSTBRIDGE_AUDIO_RECORD')
                    self.stream = FakeRecord(rate, chans, cap, Looped(src, chans) if src else Sine(rate, chans),
                                             self.clock)
        except (OSError, AlsaError, ValueError) as e:
            self.log('open %s %d Hz %d ch failed: %s' % ('play' if d == PLAY else 'record', rate, chans, e))
            self.stream = None
            return alsa_error_status(e), b''
        self.dir, self.rate, self.chans, self.fsize = d, rate, chans, 2 * chans
        self.gf = GuestFormat(fmt, chans, chunk)
        u = self.gf.unit
        self.period = max(u, min(MAX_PAYLOAD, period) // u * u) if period else 0     # guest bytes
        self.opened = self.clock()
        self.rest, self.total = b'', 0
        hd.record(self.ctx, 'audio', op='open', dir='play' if d == PLAY else 'record', rate=rate, ch=chans,
                  format='s24in32' if fmt == S24_32 else 's16', chunk=self.gf.chunk,
                  path=getattr(self.stream, 'path', None))
        return KErrNone, struct.pack('<III', 1, self.stream.cap * self.fsize, 0)

    def pcm_name(self):
        if self.env.get('HOST_ALSA_PCM'):
            return self.env['HOST_ALSA_PCM']
        if self.env.get('HOST_ALSA_CARD'):
            return 'plughw:CARD=%s' % self.env['HOST_ALSA_CARD']
        return 'default'

    def out_dir(self):
        d = self.env.get('HOSTBRIDGE_AUDIO_DIR')
        if not d:
            d = os.path.join(os.path.dirname(os.path.abspath(getattr(self.ctx, 'path', None) or '.')), 'audio')
        os.makedirs(d, exist_ok=True)
        return d

    def _close(self, why):
        if not self.stream:
            return
        for p in self.pending:
            self.ch.reply(p[0], KErrCancel, b'')
        self.pending = []
        self._cancel_timer()
        s, self.stream = self.stream, None
        played = s.position()
        info = dict(op='close', why=why, frames=played, xruns=s.xruns,
                    secs=round(played / float(self.rate), 3) if self.rate else 0)
        if isinstance(s, FakePlay):
            info.update(path=s.path, written=s.written, secs=round(s.written / float(self.rate), 3))
        s.close()
        hd.record(self.ctx, 'audio', **info)

    # ---------------------------------------------------------------- requests
    def request(self, id, op, data):
        if op == OPEN:
            return self._open(data)
        if op == SET_VOLUME:
            if len(data) < 4:
                return KErrArgument, b''
            self.volume = min(0x10000, struct.unpack_from('<I', data)[0])
            hd.record(self.ctx, 'audio', op='volume', value=self.volume)
            return KErrNone, b''
        if op == SET_ROUTE:
            if len(data) < 6:
                return KErrArgument, b''
            dev, on, out = struct.unpack_from('<IBB', data)
            name = data[6:36].split(b'\0')[0].decode('ascii', 'replace')
            self.route = (dev, on, out, name)
            hd.record(self.ctx, 'audio', op='route', device=dev, on=on, output=OUTPUTS.get(out, out), name=name)
            return KErrNone, b''
        if not self.stream:
            return KErrNotReady, b''
        if op == CLOSE:
            self._close('close')
            return KErrNone, b''
        if op == POSITION:
            return KErrNone, struct.pack('<QII', self.stream.position(), self.stream.xruns, self.stream.delay())
        if op == PAUSE or op == RESUME:
            self.stream.pause(op == PAUSE)
            self._pump()
            return KErrNone, b''
        if op == STOP:
            for p in self.pending:
                self.ch.reply(p[0], KErrCancel, b'')
            self.pending, self.rest = [], b''
            self.stream.drop()
            return KErrNone, b''
        if op == WRITE:
            if self.dir != PLAY:
                return KErrArgument, b''
        elif op == READ:
            if self.dir != RECORD or len(data) < 4:
                return KErrArgument, b''
        elif op == DRAIN:
            if self.dir != PLAY:
                return KErrNone, b''
        else:
            return KErrNotSupported, b''
        self.pending.append([id, op, data])
        self._pump()
        return None

    def cancel(self, id):
        self.pending = [p for p in self.pending if p[0] != id]
        if not self.pending:
            self._cancel_timer()

    def close(self):
        self._close('channel closed')

    # ---------------------------------------------------------------- pacing
    def _cancel_timer(self):
        if self.timer:
            self.timer.cancelled = True
            self.timer = None

    def _pump(self):
        """answer what the device can take now, in order; then wait for the first that it cannot"""
        self._cancel_timer()
        try:
            while self.pending and self.stream:
                id, op, data = self.pending[0][:3]
                wait = self._try(op, data)
                if wait is not None and wait is not True:
                    if wait == 'never':
                        return
                    self.timer = self.ctx.call_later(max(POLL_MIN, wait), self._tick)
                    return
                self.pending.pop(0)
        except AlsaError as e:
            self._lost(e)

    def _tick(self):
        self.timer = None
        self._pump()

    def _try(self, op, data):
        """True: answered; a number: seconds to wait; 'never': only an event (resume) can move it"""
        s = self.stream
        if op == WRITE:
            p = self.pending[0]
            if p[2] is not None:           # first try: whole frames now, a partial frame waits for the next WRITE
                data = self.rest + data
                whole = len(data) // self.gf.unit * self.gf.unit
                self.rest, p[2] = data[whole:], None
                p.append(self.gf.to_s16(data[:whole]))     # p[3]: what is still to be queued (S16 interleaved)
            left = p[3]
            while left:
                room = s.room()
                if room <= 0:
                    w = s.wait_for(min(len(left) // self.fsize, s.cap))
                    p[3] = left
                    return 'never' if w is None else max(POLL_MIN, w)
                n = s.write(left[:room * self.fsize])
                if n <= 0:
                    p[3] = left
                    return POLL_MIN
                self.total += n
                left = left[n * self.fsize:]
            self.ch.reply(p[0], KErrNone, struct.pack('<II', self.total & 0xffffffff, s.xruns))
            return True
        if op == DRAIN:
            w = s.wait_for(None)
            if w is None:
                return 'never'
            if w > 0:
                return w
            hd.record(self.ctx, 'audio', op='drained', frames=s.position(), xruns=s.xruns)
            self.ch.reply(self.pending[0][0], KErrNone, b'')
            return True
        if op == READ:
            g = self.gf
            units = min(struct.unpack_from('<I', data)[0], MAX_PAYLOAD) // g.unit    # whole guest pieces
            fpu = g.unit // g.fsize                                                    # frames per piece
            if units <= 0:
                self.ch.reply(self.pending[0][0], KErrArgument, b'')
                return True
            want = units * fpu
            need = min(want, self.period // g.fsize) if self.period else want
            if s.available() < need:
                w = s.wait_for(need)
                return 'never' if w is None else max(POLL_MIN, w)
            out = s.read(min(want, s.available()) // fpu * fpu)
            self.ch.reply(self.pending[0][0], KErrNone, g.from_s16(out))
            return True
        return True

    def _lost(self, e):
        st = KErrDied
        self.log('device lost: %s' % e)
        self.ch.notify(N_LOST, st, struct.pack('<i', st))
        for p in self.pending:
            self.ch.reply(p[0], st, b'')
        self.pending = []
        s, self.stream = self.stream, None
        try:
            s.close()
        except Exception:
            pass


def create(ctx, channel):
    return Handler(ctx, channel)

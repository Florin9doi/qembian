"""Host-bridge service `haptics`: HWRM vibra commands (our vibraadaptation.dll) and haptics vibe packets (our
hapticsadaptation.dll), src/adaptation/hwrmbridge, docs/hostbridge/haptics.md. Op = HWRM command id, payload = HWRM's
data, unparsed by the guest.

Vibra (reply: status only)
  2001 StartVibra       {i32 intensity -100..100}       rumble at |intensity|/100 until 2003 (0: stop)
  2002 StartVibraDefault                                rumble at the default strength until 2003
  2003 StopVibra                                        stop (KErrNone when already off)
  2004 PulseVibra       {u32 durationMs, s8 intensity}  one timed rumble; duration >= 65536 -> KErrArgument
Haptics (3001: payload = one vibe packet, u16 LE opcode first, docs/research/haptics-isi-808.md 2; reply payload =
the reply packet the packetizer decodes: {u16 opcode, s8 status 0, values}; an opcode we do not know ->
KErrNotSupported with no packet, which the server fails without decoding)
  0x12 open -> u32 device handle 1         0x13 close
  0x1C / 0x1D play / modify mag-sweep, 0x1E / 0x1F periodic: [6..9] duration ms, [10..13] magnitude 0..10000 -> rumble;
       0x1C/0x1D answer a u32 effect handle
  0x04 / 0x05 IVT effect: not parsed, a 30 ms full rumble; u32 effect handle    0x17 -> u32    0x1B -> s8 0
  0x07 / 0x08 stop    0x10 0x16 0x18 0x19 0x1A 0x20: status only
  0x09 / 0x11 property / capability query: typed answer (int 1, bool 1, string empty) [I]
Real mode: evdev FF_RUMBLE on the device named HOST_HAPTICS (or a path; HOST_INPUT_DIR, default /dev/input);
missing: only logged. Fake mode: every call is recorded (ctx.records, hostbridge.log). Original work.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _hostdev as hd  # noqa: E402

KErrNone, KErrNotSupported, KErrArgument = 0, -5, -6
DEFAULT_STRENGTH = 1.0      # 2002 / a pulse of intensity 0 [I: the profile's vibra strength is not passed down]
IVT_MS = 30                 # an IVT effect (touch feedback) as a short full pulse (as H-vibra-hook did)
FOREVER = (0, 0x7fffffff)   # a duration that means "until stopped"


class Handler:
    def __init__(self, ctx, channel):
        self.ctx, self.ch = ctx, channel
        self.real = ctx.mode == 'real'
        self.rumble = None
        self.effect = 0
        if self.real:
            env = hd.env_of(ctx)
            dev = env.get('HOST_HAPTICS')
            if dev:
                try:
                    self.rumble = hd.Rumble(dev, env.get('HOST_INPUT_DIR', '/dev/input'), getattr(ctx, 'ioctl', None))
                    ctx.log('haptics: evdev %s (%s)' % (self.rumble.path, dev))
                except OSError as e:
                    ctx.log('haptics: %s: vibration only logged' % e)

    # ---------------------------------------------------------------- the motor
    def _play(self, why, strength, ms):
        hd.record(self.ctx, 'haptics', op=why, strength=round(strength, 3), ms=ms)
        if self.rumble:
            if strength <= 0:
                self.rumble.stop()
            else:
                self.rumble.play(strength, ms)

    def _stop(self, why):
        hd.record(self.ctx, 'haptics', op=why)
        if self.rumble:
            self.rumble.stop()

    # ---------------------------------------------------------------- requests
    def request(self, id, op, data):
        if op == 2001:
            if len(data) < 4:
                return KErrArgument, b''
            i = struct.unpack_from('<i', data)[0]
            if not -100 <= i <= 100:
                return KErrArgument, b''
            if i == 0:
                self._stop('vibra-stop')
            else:
                self._play('vibra-start', abs(i) / 100.0, 0)
            return KErrNone, b''
        if op == 2002:
            self._play('vibra-start', DEFAULT_STRENGTH, 0)
            return KErrNone, b''
        if op == 2003:
            self._stop('vibra-stop')
            return KErrNone, b''
        if op == 2004:
            if len(data) < 5:
                return KErrArgument, b''
            ms, i = struct.unpack_from('<Ib', data)
            if ms >= 65536:
                return KErrArgument, b''
            if ms:
                self._play('vibra-pulse', abs(i) / 100.0 if i else DEFAULT_STRENGTH, ms)
            return KErrNone, b''
        if op == 3001:
            return self.packet(data)
        return KErrNotSupported, b''

    def _handle(self):
        self.effect = self.effect % 0x7fffffff + 1
        return self.effect

    def packet(self, p):
        if len(p) < 2:
            return KErrArgument, b''
        code = struct.unpack_from('<H', p)[0]
        ok = struct.pack('<Hb', code, 0)
        if code == 0x12:
            hd.record(self.ctx, 'haptics', op='open')
            return KErrNone, ok + struct.pack('<I', 1)
        if code == 0x13:
            hd.record(self.ctx, 'haptics', op='close')
            return KErrNone, ok
        if code in (0x1C, 0x1D, 0x1E, 0x1F):
            if len(p) < 14:
                return KErrArgument, b''
            ms, mag = struct.unpack_from('<ii', p, 6)
            mag = max(0, min(10000, mag))
            self._play('effect-%02x' % code, mag / 10000.0, 0 if ms in FOREVER or ms < 0 else ms)
            return KErrNone, ok + (struct.pack('<I', self._handle()) if code in (0x1C, 0x1D) else b'')
        if code in (0x04, 0x05):
            self._play('ivt-%02x' % code, 1.0, IVT_MS)
            return KErrNone, ok + struct.pack('<I', self._handle())
        if code in (0x07, 0x08):
            self._stop('stop-%02x' % code)
            return KErrNone, ok
        if code == 0x17:
            return KErrNone, ok + struct.pack('<I', 0)
        if code == 0x1B:
            return KErrNone, ok + b'\0'
        if code in (0x10, 0x16, 0x18, 0x19, 0x1A, 0x20):
            hd.record(self.ctx, 'haptics', op='op-%02x' % code)
            return KErrNone, ok
        if code in (0x09, 0x11):
            if len(p) < 3:
                return KErrArgument, b''
            kind = p[2]
            value = {1: struct.pack('<i', 1), 2: b'\x01', 3: b''}.get(kind)
            if value is None:
                return KErrNone, ok              # the decoder reads the status only for other types
            hd.record(self.ctx, 'haptics', op='query-%02x' % code, type=kind)
            return KErrNone, ok + b'\0' * 4 + bytes([kind, len(value)]) + value
        hd.record(self.ctx, 'haptics', op='unknown-%02x' % code, status=KErrNotSupported)
        return KErrNotSupported, b''

    def close(self):
        if self.rumble:
            self.rumble.stop()
            self.rumble.close()


def create(ctx, channel):
    return Handler(ctx, channel)

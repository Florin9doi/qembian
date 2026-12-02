"""Host-bridge message framing (docs/hosted-eka2/host-bridge.md; the C side: src/qemu-syborg/hw/arm/syborg_hostbridge.h).

    u16 version, u16 type, u32 channel, u32 id, u32 op, i32 status, u32 length, payload[length]   (little-endian)

One message = one SOCK_SEQPACKET packet. tests/hostbridge_test.py checks these numbers against the C header."""
import struct

VERSION = 1
HDR = struct.Struct('<HHIIIiI')
HDR_LEN = HDR.size                      # 24
MAX_PAYLOAD = 8192
MAX_MSG = HDR_LEN + MAX_PAYLOAD
MAX_SERVICE = 32

OPEN, CLOSE, REQUEST, REPLY, CANCEL, NOTIFY, HOSTDOWN, HOSTUP = range(1, 9)
TYPE_NAMES = {OPEN: 'OPEN', CLOSE: 'CLOSE', REQUEST: 'REQUEST', REPLY: 'REPLY', CANCEL: 'CANCEL', NOTIFY: 'NOTIFY',
              HOSTDOWN: 'HOSTDOWN', HOSTUP: 'HOSTUP'}

# Symbian error codes
KErrNone, KErrNotFound, KErrCancel, KErrNotSupported, KErrArgument = 0, -1, -3, -5, -6
KErrBadHandle, KErrNotReady, KErrTooBig, KErrGeneral = -8, -18, -40, -2


class Msg:
    __slots__ = ('version', 'type', 'channel', 'id', 'op', 'status', 'payload')

    def __init__(self, type, channel=0, id=0, op=0, status=0, payload=b'', version=VERSION):
        self.version, self.type, self.channel, self.id, self.op, self.status = version, type, channel, id, op, status
        self.payload = bytes(payload)

    def encode(self, declared=None):
        n = len(self.payload) if declared is None else declared
        return HDR.pack(self.version, self.type, self.channel, self.id, self.op, self.status, n) + self.payload

    def __repr__(self):
        return '%s(ch=%d id=%d op=%d st=%d len=%d)' % (TYPE_NAMES.get(self.type, self.type), self.channel, self.id,
                                                     self.op, self.status, len(self.payload))


class FrameError(Exception):
    """a packet that is not a valid message; .reply_status: what to answer (None = drop silently)"""

    def __init__(self, why, msg=None, reply_status=None):
        super().__init__(why)
        self.msg, self.reply_status = msg, reply_status


def decode(pkt, from_guest=True):
    """one packet -> Msg; FrameError for a truncated, mismatched, oversize or wrong-version packet"""
    if len(pkt) < HDR_LEN:
        raise FrameError('truncated header (%d bytes)' % len(pkt))
    v, t, ch, i, op, st, n = HDR.unpack_from(pkt)
    m = Msg(t, ch, i, op, st, pkt[HDR_LEN:HDR_LEN + MAX_PAYLOAD], version=v)
    answerable = from_guest and t in (OPEN, REQUEST)
    if v != VERSION:
        raise FrameError('version %d, expected %d' % (v, VERSION), m, KErrNotSupported if answerable else None)
    if n > MAX_PAYLOAD or len(pkt) > MAX_MSG:
        raise FrameError('oversize (%d bytes declared)' % n, m, KErrTooBig if answerable else None)
    if n != len(pkt) - HDR_LEN:
        raise FrameError('length %d, packet carries %d' % (n, len(pkt) - HDR_LEN), m)
    allowed = (OPEN, CLOSE, REQUEST, CANCEL) if from_guest else (REPLY, NOTIFY, HOSTDOWN, HOSTUP)
    if t not in allowed:
        raise FrameError('type %d not allowed from the %s' % (t, 'guest' if from_guest else 'host'), m)
    if t == OPEN and not 0 < n <= MAX_SERVICE:
        raise FrameError('service name of %d bytes' % n, m, KErrArgument)
    return m

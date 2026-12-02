"""Host-bridge service `bt`: raw HCI for our Bluetooth transport plug-in (src/adaptation/hbbt: h4plushciv2_hctl.dll in
the 808's place; docs/hostbridge/bt.md). The Symbian Bluetooth stack (bt_v2.prt, Nokia's CoreHCI, the initialisor)
stays the phone's own; the HCTL forwards H4 packets here and takes them back. Original work.

  op 1 OPEN    -> u8 flags (bit 0 real controller), u8 bdaddr[6] (HCI order, least significant first; zeros when
               unknown). Powers the controller up for this channel: real mode binds the HCI user channel of
               HOSTBRIDGE_BT_DEV (index, default 0); fake mode resets the scripted controller. Opening again resets.
               Errors: KErrNotFound (no such controller), KErrInUse (BlueZ still has it up: see bt.md "Pixel"),
               KErrPermissionDenied (the daemon lacks CAP_NET_ADMIN).
  op 2 TX      one H4 packet: u8 type (1 command, 2 ACL, 3 SCO) + the HCI packet -> KErrNone once handed on;
               KErrArgument (empty, unknown type, length field not matching); KErrNotReady before OPEN,
               KErrDisconnected after DOWN.
  op 3 CLOSE   -> KErrNone; real mode releases the user channel (BlueZ may take the controller back).
  op 4 INFO    -> u8 flags, u8 bdaddr[6], u16 vendor commands answered here, u16 unknown commands (fake)
  op 5 RECV    -> u16 count, {u16 len, H4 packet} * count, <= 8192 bytes; answered as soon as one packet waits (RX is
               pulled like `net`: the LDD keeps only 16 notices per channel). One outstanding per channel (a second:
               KErrInUse). KErrNotReady before OPEN, KErrDisconnected after DOWN.
  NOTIFY 0x11 DOWN  i32 reason: the controller went away (real: a read error; the pending RECV completes too).

Vendor commands (OGF 0x3F) never reach a controller: they belong to the 808's own chip (its initialisor's init
script, sleep and baud settings) and the Pixel's controller is already set up by Linux (btqca). The service answers
each with Command Complete, status 0, and logs it (`vendor_reply`).

fake  _btfake.FakeController: a BR/EDR controller with address HOSTBRIDGE_BT_ADDR (default 02:51:4d:00:00:02, the
      fake modem's fallback BD address) that finds HOSTBRIDGE_BT_DEVICES ("addr=name[=cod hex];...", default one
      "qembian headset") in an inquiry.
real  the controller is HOSTBRIDGE_BT_DEV (index), else the host profile's bt_if (HOST_BT_IF=hci0), else hci0.
      OPEN resets the controller (HCI_Reset, its Command Complete kept from the guest: the 808's CoreHCI never sends
      one, the H4+ link handshake did that on the phone). The HCI user channel (AF_BLUETOOTH, BTPROTO_HCI, HCI_CHANNEL_USER) on hci<HOSTBRIDGE_BT_DEV>: exclusive, the
      kernel (btqca) has loaded the firmware already; BlueZ must have released the controller (bt.md "Pixel").
"""
import ctypes
import ctypes.util
import errno
import os
import socket
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _btfake  # noqa: E402

KErrNone, KErrNotFound, KErrCancel, KErrNotSupported, KErrArgument = 0, -1, -3, -5, -6
KErrInUse, KErrNotReady, KErrDisconnected, KErrPermissionDenied = -14, -18, -36, -46
OP_OPEN, OP_TX, OP_CLOSE, OP_INFO, OP_RECV = 1, 2, 3, 4, 5
NOTE_DOWN = 0x11
MAX_PAYLOAD = 8192
QUEUE_MAX = 512                 # packets waiting for the guest's RECV, the oldest dropped beyond
H4_CMD, H4_ACL, H4_SCO, H4_EVT = 1, 2, 3, 4
AF_BLUETOOTH, BTPROTO_HCI, HCI_CHANNEL_USER = 31, 1, 1


def _btfake_reset():
    return bytes([H4_CMD, 0x03, 0x0c, 0])


def h4_valid(pkt):
    """an H4 packet from the host stack whose length field matches its size"""
    if len(pkt) < 2:
        return False
    t = pkt[0]
    if t == H4_CMD:
        return len(pkt) >= 4 and len(pkt) == 4 + pkt[3]
    if t == H4_ACL:
        return len(pkt) >= 5 and len(pkt) == 5 + struct.unpack_from('<H', pkt, 3)[0]
    if t == H4_SCO:
        return len(pkt) >= 4 and len(pkt) == 4 + pkt[3]
    return False


def is_vendor(pkt):
    return len(pkt) >= 4 and pkt[0] == H4_CMD and (struct.unpack_from('<H', pkt, 1)[0] >> 10) == 0x3F


def vendor_reply(pkt):
    """the Command Complete the service sends for a vendor command (status 0, no return parameters)"""
    return _btfake.cmd_complete(struct.unpack_from('<H', pkt, 1)[0], b'\0')


def pack_batch(queue, limit=MAX_PAYLOAD):
    out, n, size = [], 0, 2
    while queue and (n == 0 or size + 2 + len(queue[0]) <= limit):
        p = queue.pop(0)
        out.append(struct.pack('<H', len(p)) + p)
        size += 2 + len(p)
        n += 1
    return struct.pack('<H', n) + b''.join(out)


def unpack_batch(data):
    n = struct.unpack_from('<H', data)[0]
    pos, out = 2, []
    for _ in range(n):
        ln = struct.unpack_from('<H', data, pos)[0]
        out.append(data[pos + 2:pos + 2 + ln])
        pos += 2 + ln
    if pos != len(data):
        raise ValueError('batch: %d bytes used of %d' % (pos, len(data)))
    return out


def parse_devices(text):
    """HOSTBRIDGE_BT_DEVICES: 'aa:bb:cc:dd:ee:ff=Name[=240404];...' -> [FakeDevice]"""
    devs = []
    for item in filter(None, (s.strip() for s in text.split(';'))):
        parts = item.split('=')
        cod = int(parts[2], 16) if len(parts) > 2 and parts[2] else 0x240404
        devs.append(_btfake.FakeDevice(parts[0], parts[1] if len(parts) > 1 else parts[0], cod))
    return devs


class UserChannel:
    """the HCI user channel of one controller: exclusive raw access, H4 framing on read/write"""

    def __init__(self, index):
        libc = ctypes.CDLL(ctypes.util.find_library('c') or 'libc.so.6', use_errno=True)
        self.sock = socket.socket(AF_BLUETOOTH, socket.SOCK_RAW | socket.SOCK_NONBLOCK, BTPROTO_HCI)
        addr = struct.pack('<HHH', AF_BLUETOOTH, index, HCI_CHANNEL_USER)
        buf = ctypes.create_string_buffer(addr, len(addr))
        if libc.bind(self.sock.fileno(), buf, len(addr)) != 0:
            e = ctypes.get_errno()
            self.sock.close()
            raise OSError(e, os.strerror(e))

    def fileno(self):
        return self.sock.fileno()

    def write(self, pkt):
        os.write(self.sock.fileno(), pkt)

    def read(self):
        return os.read(self.sock.fileno(), 4096)

    def close(self):
        self.sock.close()


def dev_index(env):
    """the controller: HOSTBRIDGE_BT_DEV (an index), else the host profile's bt_if (HOST_BT_IF, 'hci0'), else 0"""
    v = env.get('HOSTBRIDGE_BT_DEV') or env.get('HOST_BT_IF') or '0'
    v = v[3:] if v.startswith('hci') else v
    try:
        return int(v)
    except ValueError:
        return 0


def oserror_status(e):
    if e.errno in (errno.ENODEV, errno.ENOENT, errno.EAFNOSUPPORT, errno.EPROTONOSUPPORT):
        return KErrNotFound
    if e.errno in (errno.EBUSY, errno.EALREADY, errno.EADDRINUSE):
        return KErrInUse
    if e.errno in (errno.EPERM, errno.EACCES):
        return KErrPermissionDenied
    return KErrNotReady


class Handler:
    def __init__(self, ctx, channel):
        self.ctx, self.ch = ctx, channel
        env = getattr(ctx, 'env', None)
        self.env = os.environ if env is None else env
        self.real = getattr(ctx, 'mode', 'fake') == 'real'
        self.up, self.down_reason = False, 0
        self.queue, self.recv_id = [], None
        self.dev = self.fake = None
        self.addr = b'\0' * 6
        self.stats = {'tx': 0, 'rx': 0, 'vendor': 0, 'cmd': 0, 'bad': 0, 'lost': 0}
        self.unknown = 0
        self.gen = 0
        self.swallow_reset = False

    def log(self, text):
        log = getattr(self.ctx, 'log', None)
        if log:
            log('bt: ' + text)

    def _sel(self):
        return getattr(self.ctx, 'sel', None)

    def _later(self, secs, fn):
        return self.ctx.call_later(secs, lambda: (fn(), self.flush()))

    # ---- controller
    def _open(self):
        self._close_dev()
        if self.real:
            index = dev_index(self.env)
            try:
                self.dev = UserChannel(index)
            except OSError as e:
                self.log('hci%d user channel: %s' % (index, e))
                return oserror_status(e)
            if self._sel():
                self._sel().register(self.dev.sock, 1, lambda _f: self.readable())
            self.log('hci%d user channel open' % index)
            self.addr = b'\0' * 6               # learnt from the stack's own Read_BD_ADDR (to_guest)
            # the 808's CoreHCI never sends HCI_Reset (it fakes the answer; the H4+ handshake reset the chip):
            # reset the controller here, its Command Complete is not passed on
            try:
                self.dev.write(_btfake_reset())
                self.swallow_reset = True
            except OSError as e:
                self.log('reset: %s' % e)
        else:
            devs = self.env.get('HOSTBRIDGE_BT_DEVICES')
            try:
                devices = parse_devices(devs) if devs is not None else None
                self.gen += 1
                gen = self.gen
                # a timer of an earlier controller (closed, re-opened) emits nothing
                emit = lambda pkt: gen == self.gen and self.to_guest(pkt)
                self.fake = _btfake.FakeController(emit, self._later,
                                                   self.env.get('HOSTBRIDGE_BT_ADDR', '02:51:4d:00:00:02'),
                                                   devices, self.log)
            except (ValueError, IndexError) as e:
                self.log('fake controller: %s' % e)
                return KErrArgument
            self.addr = self.fake.addr
        return KErrNone

    def _close_dev(self):
        if self.dev is not None:
            if self._sel():
                try:
                    self._sel().unregister(self.dev.sock)
                except (KeyError, ValueError):
                    pass
            self.dev.close()
            self.dev = None
        if self.fake is not None:
            self.gen += 1                       # pending fake timers do nothing
            self.unknown += len(self.fake.unknown)
            self.fake = None

    def link_down(self, reason=KErrDisconnected):
        if not self.up:
            return
        self.up, self.down_reason = False, reason
        self.queue.clear()
        self.log('controller down (%d)' % reason)
        self.ch.notify(NOTE_DOWN, 0, struct.pack('<i', reason))
        if self.recv_id is not None:
            rid, self.recv_id = self.recv_id, None
            self.ch.reply(rid, KErrDisconnected, b'')

    # ---- packets
    def to_guest(self, pkt):
        if not self.up or not pkt:
            return
        pkt = bytes(pkt)
        if self.swallow_reset and pkt[:1] == bytes([H4_EVT]) and pkt[1:2] == b'\x0e' and pkt[4:6] == b'\x03\x0c':
            self.swallow_reset = False
            if len(pkt) > 6 and pkt[6]:
                self.log('controller reset: status %02x' % pkt[6])
            return
        # the controller's own address, seen in the answer to Read_BD_ADDR (Command Complete 0x0e, opcode 0x1009)
        if len(pkt) >= 13 and pkt[0] == H4_EVT and pkt[1] == 0x0E and pkt[4:6] == b'\x09\x10' and pkt[6] == 0:
            self.addr = pkt[7:13]
        self.queue.append(pkt)
        if len(self.queue) > QUEUE_MAX:
            self.queue.pop(0)
            self.stats['lost'] += 1
        self.stats['rx'] += 1

    def flush(self):
        if self.recv_id is not None and self.queue:
            rid, self.recv_id = self.recv_id, None
            self.ch.reply(rid, KErrNone, pack_batch(self.queue))

    def from_guest(self, pkt):
        self.stats['tx'] += 1
        if is_vendor(pkt):
            self.stats['vendor'] += 1
            if self.stats['vendor'] <= 3:            # the 808's init script is ~313 of them: count, do not list
                self.log('vendor command %04x (%d bytes) answered here%s' % (
                    struct.unpack_from('<H', pkt, 1)[0], len(pkt) - 4, '' if self.stats['vendor'] < 3 else
                    ' (further ones counted only)'))
            self.to_guest(vendor_reply(pkt))
            return
        if pkt[0] == H4_CMD:
            self.stats['cmd'] += 1
            if self.stats['cmd'] <= 64:
                self.log('command %04x (%d bytes)' % (struct.unpack_from('<H', pkt, 1)[0], len(pkt) - 4))
        if self.real:
            try:
                self.dev.write(pkt)
            except OSError as e:
                self.log('write: %s' % e)
                self._close_dev()
                self.link_down(KErrDisconnected)
        else:
            self.fake.packet(pkt)

    def readable(self):
        for _ in range(64):
            if self.dev is None:
                break
            try:
                pkt = self.dev.read()
            except BlockingIOError:
                break
            except OSError as e:
                self.log('read: %s' % e)
                self._close_dev()
                self.link_down(KErrDisconnected)
                break
            if not pkt:
                break
            self.to_guest(pkt)
        self.flush()

    # ---- requests
    def request(self, id, op, data):
        if op == OP_OPEN:
            r = self._open()
            if r != KErrNone:
                return r, b''
            self.queue.clear()
            self.up, self.down_reason = True, 0
            self.log('open (%s, %s)' % ('real' if self.real else 'fake', _btfake.addr_str(self.addr)))
            return KErrNone, struct.pack('<B', 1 if self.real else 0) + self.addr
        if op == OP_TX:
            if not self.up:
                return (KErrDisconnected if self.down_reason else KErrNotReady), b''
            if not h4_valid(data):
                self.stats['bad'] += 1
                self.log('bad H4 packet from the guest: %s' % bytes(data[:8]).hex())
                return KErrArgument, b''
            self.from_guest(bytes(data))
            self.flush()
            return KErrNone, b''
        if op == OP_CLOSE:
            self._stop()
            return KErrNone, b''
        if op == OP_INFO:
            unknown = self.unknown + (len(self.fake.unknown) if self.fake else 0)
            return KErrNone, (struct.pack('<B', 1 if self.real else 0) + self.addr
                              + struct.pack('<HH', self.stats['vendor'] & 0xffff, unknown & 0xffff))
        if op == OP_RECV:
            if not self.up:
                return (KErrDisconnected if self.down_reason else KErrNotReady), b''
            if self.recv_id is not None:
                return KErrInUse, b''
            self.recv_id = id
            self.flush()
            return None
        return KErrNotSupported, b''

    def cancel(self, id):
        if self.recv_id == id:
            self.recv_id = None

    def _stop(self):
        if self.recv_id is not None:
            rid, self.recv_id = self.recv_id, None
            self.ch.reply(rid, KErrCancel, b'')
        was_up = self.up
        self.up, self.down_reason = False, 0
        self.queue.clear()
        self._close_dev()
        if was_up:
            self.log('closed: %s' % ' '.join('%s %d' % kv for kv in sorted(self.stats.items())))

    def close(self):
        self.recv_id = None
        self._stop()


def create(ctx, channel):
    return Handler(ctx, channel)

"""Host-bridge service `net`: IP packets for our packet-data BCA (src/adaptation/hbbca, hbbca.dll in bcatoisc.dll's
place; docs/hostbridge/net.md "(a) as built"). rawip.dll hands the BCA one bare IP datagram per Write and takes one
per Read; the BCA carries them here. Original work.

  op 1 OPEN    u16 len, channel id (UTF-8, logging only) -> u16 mtu. The link is up for this channel (real mode: the
               TUN is opened here). Opening again resets the queue.
  op 2 TX      one IP datagram -> KErrNone (also when dropped: a host error never tears the guest's connection down);
               KErrNotReady before OPEN (the BCA opens again: a restarted daemon), KErrDisconnected after DOWN
  op 3 CLOSE   -> KErrNone; link down for this channel (pending RECV: KErrCancel)
  op 4 CONFIG  -> u8 ip4[4], u8 dns1[4], u8 dns2[4], u16 mtu, u8 ip6_iid[8] (the address for linuxtsy's GetConfig)
  op 5 RECV    -> u16 count, {u16 len, datagram} * count, <= 8192 bytes: answered as soon as one packet is queued,
               with as many as fit (batching). One outstanding per channel (a second one: KErrInUse). KErrNotReady
               before OPEN, KErrDisconnected after DOWN.
  NOTIFY 0x11 DOWN  i32 reason: the Linux side of the link went away (a pending RECV completes KErrDisconnected too)
RX is pulled (RECV), not pushed as notices as the proposal had it: the LDD keeps 16 notices per channel and drops the
oldest, so a pushed downlink burst would be lost in the guest; a pulled one waits here (queue of QUEUE_MAX packets,
oldest dropped and counted, like a NIC ring).

fake  no TUN. ICMP echo requests (IPv4) to any address are answered (the guest can ping the gateway, the DNS, the
      world). Everything else goes to a loop socket: AF_UNIX SOCK_DGRAM bound at HOSTBRIDGE_NET_LOOP, else
      <socket's directory>/net-loop.sock (a sydb session: <session>/net-loop.sock). A peer that sends a datagram there
      becomes the peer: it gets every later guest packet that is not an echo request; what it sends is an IP packet
      to the guest, or b"DOWN" + i32 reason (DOWN), or b"UP" (link up again without a new OPEN; tests).
real  HOSTBRIDGE_NET_TUN = a TUN interface that exists (the bundle's run.sh creates it, owned by the user, with the
      address and NAT; docs/hostbridge/net.md (c1)), opened IFF_TUN|IFF_NO_PI; no root needed. A read error on it
      (the interface deleted) = DOWN.
CONFIG: HOSTBRIDGE_NET_PHONE (default 10.0.2.15), HOSTBRIDGE_NET_DNS (fake default 10.0.2.3, real default none),
HOSTBRIDGE_NET_MTU (1500).
"""
import errno
import fcntl
import os
import socket
import struct

KErrNone, KErrNotFound, KErrCancel, KErrNotSupported, KErrArgument = 0, -1, -3, -5, -6
KErrInUse, KErrNotReady, KErrDisconnected = -14, -18, -36
OP_OPEN, OP_TX, OP_CLOSE, OP_CONFIG, OP_RECV = 1, 2, 3, 4, 5
NOTE_DOWN = 0x11
MAX_PAYLOAD = 8192
QUEUE_MAX = 256                 # packets waiting for the guest's RECV, the oldest dropped beyond
READ_BURST = 64                 # TUN / loop reads per wake-up
TUNSETIFF, IFF_TUN, IFF_NO_PI = 0x400454ca, 0x0001, 0x1000


# ---------------------------------------------------------------- packets (also used by the tests)

def csum(data):
    if len(data) & 1:
        data += b'\0'
    s = sum(struct.unpack('!%dH' % (len(data) // 2), data))
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return ~s & 0xffff


def ip4(src, dst, proto, payload, ttl=64, ident=0):
    h = struct.pack('!BBHHHBBH4s4s', 0x45, 0, 20 + len(payload), ident, 0, ttl, proto, 0,
                    socket.inet_aton(src), socket.inet_aton(dst))
    return h[:10] + struct.pack('!H', csum(h)) + h[12:] + payload


def icmp_echo(src, dst, ident=1, seq=1, data=b'qembian', reply=False):
    m = struct.pack('!BBHHH', 0 if reply else 8, 0, 0, ident, seq) + data
    m = m[:2] + struct.pack('!H', csum(m)) + m[4:]
    return ip4(src, dst, 1, m)


def echo_reply(pkt):
    """the reply to an IPv4 ICMP echo request, else None"""
    if len(pkt) < 28 or pkt[0] >> 4 != 4:
        return None
    ihl = (pkt[0] & 15) * 4
    total = struct.unpack_from('!H', pkt, 2)[0]
    if ihl < 20 or total > len(pkt) or total < ihl + 8 or pkt[9] != 1 or pkt[ihl] != 8:
        return None
    if struct.unpack_from('!H', pkt, 6)[0] & 0x3fff:           # a fragment: not answered
        return None
    icmp = bytearray(pkt[ihl:total])
    icmp[0], icmp[2], icmp[3] = 0, 0, 0
    icmp[2:4] = struct.pack('!H', csum(bytes(icmp)))
    h = bytearray(pkt[:ihl])
    h[8] = 64
    h[12:16], h[16:20] = pkt[16:20], pkt[12:16]
    h[10:12] = b'\0\0'
    h[10:12] = struct.pack('!H', csum(bytes(h)))
    return bytes(h) + bytes(icmp)


def pack_batch(queue, limit=MAX_PAYLOAD):
    """take as many packets from the front of `queue` (a list) as fit in one RECV reply; at least one"""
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


def pack_config(phone, dns1='', dns2='', mtu=1500):
    a = lambda s: socket.inet_aton(s) if s else b'\0' * 4
    return a(phone) + a(dns1) + a(dns2) + struct.pack('<H', mtu) + b'\0' * 8


def open_tun(name):
    fd = os.open('/dev/net/tun', os.O_RDWR | os.O_NONBLOCK)
    try:
        fcntl.ioctl(fd, TUNSETIFF, struct.pack('16sH', name.encode(), IFF_TUN | IFF_NO_PI))
    except OSError:
        os.close(fd)
        raise
    return fd


# ---------------------------------------------------------------- the service

class Handler:
    def __init__(self, ctx, channel):
        self.ctx, self.ch = ctx, channel
        self.env = getattr(ctx, 'env', None) or os.environ
        self.real = getattr(ctx, 'mode', 'fake') == 'real'
        self.mtu = int(self.env.get('HOSTBRIDGE_NET_MTU', '1500'))
        self.up, self.down_reason = False, 0
        self.queue, self.recv_id = [], None
        self.stats = {'tx': 0, 'rx': 0, 'echo': 0, 'dropped': 0, 'lost': 0}
        self.tun = self.loop = self.peer = None
        self.name = ''

    def log(self, text):
        log = getattr(self.ctx, 'log', None)
        if log:
            log('net: ' + text)

    def _sel(self):
        return getattr(self.ctx, 'sel', None)

    # ---- link
    def _open_link(self):
        if self.real:
            if self.tun is None:
                name = self.env.get('HOSTBRIDGE_NET_TUN', '')
                if not name:
                    self.log('real mode without HOSTBRIDGE_NET_TUN: no link')
                    return KErrNotFound
                try:
                    self.tun = open_tun(name)
                except OSError as e:
                    self.log('TUN %s: %s' % (name, e))
                    return KErrNotFound
                if self._sel():
                    self._sel().register(self.tun, 1, lambda _f: self.readable())
                self.log('TUN %s open' % name)
        elif self.loop is None:
            path = self.env.get('HOSTBRIDGE_NET_LOOP') or os.path.join(
                os.path.dirname(os.path.abspath(getattr(self.ctx, 'path', None) or '.')), 'net-loop.sock')
            s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
            try:
                if os.path.exists(path):
                    os.unlink(path)                 # an earlier channel's (or daemon's): the newest wins
                s.bind(path)
            except OSError as e:
                self.log('loop socket %s: %s (echo only)' % (path, e))
                s.close()
                s = None
            if s:
                s.setblocking(False)
                self.loop, self.loop_path = s, path
                if self._sel():
                    self._sel().register(s, 1, lambda _f: self.readable())
        return KErrNone

    def _close_link(self):
        for attr in ('tun', 'loop'):
            f = getattr(self, attr)
            if f is None:
                continue
            if self._sel():
                try:
                    self._sel().unregister(f)
                except (KeyError, ValueError):
                    pass
            if attr == 'tun':
                os.close(f)
            else:
                f.close()
                try:
                    if os.path.exists(self.loop_path):
                        os.unlink(self.loop_path)
                except OSError:
                    pass
            setattr(self, attr, None)
        self.peer = None

    def link_down(self, reason=KErrDisconnected):
        """the Linux side went away: DOWN to the guest, a pending RECV completes KErrDisconnected"""
        if not self.up:
            return
        self.up, self.down_reason = False, reason
        self.queue.clear()
        self.log('link down (%d)' % reason)
        self.ch.notify(NOTE_DOWN, 0, struct.pack('<i', reason))
        if self.recv_id is not None:
            rid, self.recv_id = self.recv_id, None
            self.ch.reply(rid, KErrDisconnected, b'')

    # ---- packets
    def to_guest(self, pkt):
        if not self.up or not pkt:
            self.stats['dropped'] += 1
            return
        if len(pkt) > self.mtu:
            self.stats['dropped'] += 1
            return
        self.queue.append(bytes(pkt))
        if len(self.queue) > QUEUE_MAX:
            self.queue.pop(0)
            self.stats['lost'] += 1
            if self.stats['lost'] & 255 == 1:
                self.log('RX queue full: oldest dropped (%d)' % self.stats['lost'])
        self.stats['rx'] += 1

    def flush(self):
        if self.recv_id is not None and self.queue:
            rid, self.recv_id = self.recv_id, None
            self.ch.reply(rid, KErrNone, pack_batch(self.queue))

    def from_guest(self, pkt):
        self.stats['tx'] += 1
        if self.real:
            if self.tun is not None:
                try:
                    os.write(self.tun, pkt)
                except OSError:
                    self.stats['dropped'] += 1
            return
        r = echo_reply(pkt)
        if r is not None:
            self.stats['echo'] += 1
            self.to_guest(r)
            return
        if self.loop is not None and self.peer:
            try:
                self.loop.sendto(pkt, self.peer)
                return
            except OSError:
                self.peer = None
        self.stats['dropped'] += 1

    def readable(self):
        for _ in range(READ_BURST):
            if self.real:
                if self.tun is None:
                    break
                try:
                    pkt = os.read(self.tun, 65536)
                except BlockingIOError:
                    break
                except OSError as e:
                    self.log('TUN read: %s' % e)
                    self._close_link()
                    self.link_down(KErrDisconnected)
                    break
                self.to_guest(pkt)
            else:
                if self.loop is None:
                    break
                try:
                    pkt, addr = self.loop.recvfrom(65536)
                except BlockingIOError:
                    break
                except OSError:
                    break
                if addr:
                    self.peer = addr
                if pkt.startswith(b'DOWN'):
                    reason = struct.unpack_from('<i', pkt, 4)[0] if len(pkt) >= 8 else KErrDisconnected
                    self.link_down(reason)
                elif pkt == b'UP':
                    self.up, self.down_reason = True, 0
                elif pkt == b'HELLO':
                    pass                            # a peer announcing itself
                else:
                    self.to_guest(pkt)
        self.flush()

    # ---- requests
    def request(self, id, op, data):
        if op == OP_OPEN:
            if len(data) >= 2:
                n = struct.unpack_from('<H', data)[0]
                self.name = data[2:2 + n].decode('utf-8', 'replace')
            r = self._open_link()
            if r != KErrNone:
                return r, b''
            self.queue.clear()
            self.up, self.down_reason = True, 0
            self.log('open "%s" (mtu %d, %s)' % (self.name, self.mtu, 'TUN' if self.real else 'fake'))
            return KErrNone, struct.pack('<H', self.mtu)
        if op == OP_TX:
            if not self.up:
                return (KErrDisconnected if self.down_reason else KErrNotReady), b''
            if not data or len(data) > self.mtu:
                self.stats['dropped'] += 1
                return KErrNone, b''
            self.from_guest(data)
            self.flush()
            return KErrNone, b''
        if op == OP_CLOSE:
            self._stop()
            return KErrNone, b''
        if op == OP_CONFIG:
            dns = self.env.get('HOSTBRIDGE_NET_DNS', '' if self.real else '10.0.2.3')
            try:
                return KErrNone, pack_config(self.env.get('HOSTBRIDGE_NET_PHONE', '10.0.2.15'), dns, '', self.mtu)
            except OSError:
                return KErrArgument, b''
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
        self.up, self.down_reason = False, 0
        self.queue.clear()
        self._close_link()
        if self.stats['tx'] or self.stats['rx']:
            self.log('closed "%s": %s' % (self.name, ' '.join('%s %d' % kv for kv in sorted(self.stats.items()))))

    def close(self):
        self.recv_id = None
        self._stop()


def create(ctx, channel):
    return Handler(ctx, channel)

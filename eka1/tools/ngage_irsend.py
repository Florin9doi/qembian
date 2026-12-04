"""Send files to an emulated phone over its IrDA link (qembian: -M nokia6600, nokia6260, nokia9210, nokia9500 ... with --irda).

The phone's IR link (UDP) carries the raw SIR byte stream (docs/devices/nokia-6600-nhl10/infrared.md). This
script is the other phone: a small IrDA endpoint with SIR framing + FCS, IrLAP, IrLMP/IAS and TinyTP. OBEX
remains the default; --protocol irtranp selects the in-file IrCOMM cooked 3-Wire + SCEP + bFTP implementation;
--protocol rfsd is the Nokia 9000/9110 PC link (IrCOMM + the phone's DLE frames + its remote shell). No companion
Python module is required.

  # Nokia 9110: start the script, then on the phone System, Infrared activation, Activate (again for every
  # run: after a session the phone waits on "Connecting over IR..."; Cancel it first)
  python3 ngage_irsend.py --protocol rfsd --list            # the phone's current folder (B:\\NOKIA)
  python3 ngage_irsend.py --protocol rfsd note.txt          # store files there
  python3 ngage_irsend.py --protocol rfsd --get '*.TXT' --out got/

  python3 eka1/tools/ngage_phone.py --model nokia6600 --phone ir-1 --irda a
  # on the phone: Menu, Connect., Infrared (it listens for about two minutes)
  python3 ngage_irsend.py photo.jpg card.vcf
  python3 ngage_irsend.py --out inbox/       # no files: receive (on the phone: Send, Via infrared)

Receiving, the script answers the phone's discovery as "qembian" (--nick), accepts its connection, offers OBEX in
its IAS and saves each pushed item in --out (never overwriting: name-1.ext, ...). It keeps listening for more
until Ctrl-C (--once: stop after one connection).

--link (default b) is the end of the link the script takes; the phone takes the other one:
  a / b                        the local UDP pair of ngage_sess.py (phone --irda a <-> script b, and the reverse)
  udp:HOST:PORT@LHOST:LPORT    send to HOST:PORT, receive on LHOST:LPORT (the board's irda= form)
  tcp:HOST:PORT                connect to a phone started with --irda tcp:HOST:PORT,server=on,wait=off
  tcp-listen:HOST:PORT         listen; start the phone with --irda tcp:HOST:PORT afterwards
"""
from __future__ import annotations

import argparse, mimetypes, os, random, select, signal, socket, struct, sys, time
from datetime import datetime
from subprocess import TimeoutExpired
from dataclasses import dataclass
from typing import Iterable, List, Optional, Tuple, Union

# ---------------------------------------------------------------- transport

IRDA_ENDS = {'a': 'udp:127.0.0.1:7471@127.0.0.1:7470', 'b': 'udp:127.0.0.1:7470@127.0.0.1:7471'}


class Link:
    """A byte pipe to the phone's SIR UART."""

    def __init__(self, spec):
        spec = IRDA_ENDS.get(spec, spec)
        kind, _, rest = spec.partition(':')
        if kind == 'udp':
            remote, _, local = rest.partition('@')
            self.remote = self._hp(remote)
            self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            # no local end given: an ephemeral port, on the loopback when the phone is local (the board accepts its
            # peer's host on any port)
            self.sock.bind(self._hp(local) if local else
                           ('127.0.0.1' if self.remote[0].startswith('127.') else '', 0))
            self.udp = True
        elif kind == 'tcp':
            self.sock = socket.create_connection(self._hp(rest))
            self.udp = False
        elif kind == 'tcp-listen':
            srv = socket.socket()
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(self._hp(rest))
            srv.listen(1)
            log('waiting for the phone to connect to %s' % rest)
            self.sock, _ = srv.accept()
            srv.close()
            self.udp = False
        else:
            raise SystemExit('unknown link %r' % spec)
        if not self.udp:
            self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    @staticmethod
    def _hp(s):
        h, _, p = s.rpartition(':')
        return (h or '127.0.0.1', int(p))

    def write(self, data):
        if self.udp:
            for i in range(0, len(data), 1024):      # the board's IR socket reads datagrams of up to 4096 bytes
                self.sock.sendto(data[i:i + 1024], self.remote)
        else:
            self.sock.sendall(data)

    def read(self, timeout):
        r, _, _ = select.select([self.sock], [], [], max(0.0, timeout))
        if not r:
            return b''
        d = self.sock.recv(65536)
        if not d and not self.udp:
            raise LinkLost('the phone closed the connection')
        return d


class LinkLost(Exception):
    pass


class Disconnected(LinkLost):
    """The phone closed the link the normal way (DISC)."""


VERBOSE = 0


def log(msg, level=0):
    if VERBOSE >= level:
        print(msg, file=sys.stderr, flush=True)


# ---------------------------------------------------------------- SIR framing

BOF, EOF, CE = 0xC0, 0xC1, 0x7D


def _fcs_table():
    t = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = (c >> 1) ^ 0x8408 if c & 1 else c >> 1
        t.append(c)
    return t


FCS_TABLE = _fcs_table()


def fcs16(data, fcs=0xFFFF):
    for b in data:
        fcs = (fcs >> 8) ^ FCS_TABLE[(fcs ^ b) & 0xFF]
    return fcs


def sir_wrap(frame, xbofs):
    f = frame + struct.pack('<H', fcs16(frame) ^ 0xFFFF)
    out = bytearray([BOF] * (xbofs + 1))
    for b in f:
        if b in (BOF, EOF, CE):
            out += bytes([CE, b ^ 0x20])
        else:
            out.append(b)
    out.append(EOF)
    return bytes(out)


class SirReader:
    def __init__(self):
        self.buf = None          # None = hunting for a BOF
        self.esc = False

    def feed(self, data):
        frames = []
        for b in data:
            if b == BOF:
                self.buf, self.esc = bytearray(), False
            elif self.buf is None:
                continue
            elif b == EOF:
                f, self.buf = bytes(self.buf), None
                if len(f) >= 4 and fcs16(f) == 0xF0B8:
                    frames.append(f[:-2])
                elif f:
                    log('  rx: bad FCS, dropped %d bytes' % len(f), 2)
            elif b == CE:
                self.esc = True
            else:
                self.buf.append(b ^ 0x20 if self.esc else b)
                self.esc = False
        return frames


# ---------------------------------------------------------------- IrLAP

XID_CMD, XID_RSP, SNRM, UA, DISC, DM, FRMR, UI, TEST = 0x2F, 0xAF, 0x83, 0x63, 0x43, 0x0F, 0x87, 0x03, 0xE3
RD = DISC                # the secondary's Request Disconnect response has the DISC command's encoding
RR, RNR, REJ, SREJ = 0x01, 0x05, 0x09, 0x0D
PF = 0x10

# QoS: bit tables (value of bit i)
BAUDS = [2400, 9600, 19200, 38400, 57600, 115200, 576000, 1152000, 4000000]
DATA_SIZES = [64, 128, 256, 512, 1024, 2048]
XBOFS = [48, 24, 12, 5, 3, 2, 1, 0]
MIN_TURN_US = [10000, 5000, 1000, 500, 100, 50, 10, 0]


def qos_params(data):
    out, i = {}, 0
    while i + 2 <= len(data):
        pi, pl = data[i], data[i + 1]
        out[pi] = int.from_bytes(data[i + 2:i + 2 + pl], 'little')
        i += 2 + pl
    return out


def highest_bit(v):
    return v.bit_length() - 1 if v else -1


def lowest_bit(v):
    return (v & -v).bit_length() - 1 if v else -1


# what we offer: baud 9600 | 115200 (the bytes on the UDP link do not care), max turnaround 500 ms, any data size up
# to 2048, window 7, no extra BOFs, no min turnaround, link disconnect up to 40 s
OUR_QOS = {0x01: 0x22, 0x82: 0x01, 0x83: 0x3F, 0x84: 0x7F, 0x85: 0x80, 0x86: 0x80, 0x08: 0xFF}


def qos_bytes(q):
    return b''.join(bytes([pi, 1, v]) for pi, v in q.items())


# Discovery hints: ext, then OBEX; charset ASCII. Never the Computer bit (0x04 in the first byte): a 6600 with
# Infrared on takes a computer for a PC Suite host, and its mRouter probes us in the middle of a push (IAS mRouter,
# IrCOMM, IrModem, IrLPT, then LM-Connect to LSAP 2); when all of that is refused the phone drops the link
# without answering the OBEX DISCONNECT, sends SNRMs of its own and freezes. A phone advertises 92 25 and is
# never probed.
DISCOVERY_HINTS = bytes([0x80, 0x20])
PRINTER_HINTS = bytes([0x88, 0x20])      # + Printer (0x08): a phone's print function lists only devices with it


def discovery_info(nickname, hints=None):
    return (DISCOVERY_HINTS if hints is None else hints) + b'\x00' + nickname


def discovery_nickname(di):
    """The device name in an XID discovery-info field: hint bytes (bit 7 = another follows), the charset, the name.
    Charset 0xFF is Unicode: the 9210 sends its "EPOC" as UTF-16 little-endian (the spec leaves the byte order open:
    the zero bytes tell). Other charsets are ASCII / ISO-8859-x. The name ends at its first NUL: the 9000 sends
    "Nokia 9000", a NUL and then what was left in its buffer."""
    j = 0
    while j < len(di) and di[j] & 0x80:
        j += 1
    if len(di) <= j + 1:
        return '?'
    cs, name = di[j + 1], di[j + 2:]
    if cs == 0xFF:
        name = name[:len(name) & ~1]
        le = sum(1 for b in name[1::2] if b == 0) >= sum(1 for b in name[0::2] if b == 0)
        return name.decode('utf-16-le' if le else 'utf-16-be', 'replace').split('\0')[0]
    return name.decode('latin-1', 'replace').split('\0')[0]


class IrLap:
    def __init__(self, link, slots=6, slot_time=0.25, ftimer=3.0, retries=10, idle=0.02, link_timeout=30.0):
        self.link, self.rd = link, SirReader()
        self.primary = True
        self.link_timeout = link_timeout
        self.saddr = struct.pack('<I', random.randint(1, 0xFFFFFFFE))
        self.slots, self.slot_time, self.ftimer, self.retries, self.idle = slots, slot_time, ftimer, retries, idle
        self.xbofs = 10
        self.data_size_ours = DATA_SIZES[highest_bit(OUR_QOS[0x83])]
        self.pending = []        # received frames not yet consumed
        self.on_wait = None      # secondary: called about every 0.5 s while the phone sends nothing
        self.connected = False

    # -- raw frames
    def send(self, frame):
        log('  tx %s' % frame.hex(), 3)
        self.link.write(sir_wrap(frame, self.xbofs))

    def recv(self, deadline):
        while True:
            if self.pending:
                return self.pending.pop(0)
            t = deadline - time.monotonic()
            if t <= 0:
                return None
            for f in self.rd.feed(self.link.read(t)):
                log('  rx %s' % f.hex(), 3)
                self.pending.append(f)

    def flush(self):
        self.pending.clear()
        while self.link.read(0):
            pass
        self.rd = SirReader()

    # -- discovery
    def discover(self, timeout, nickname=b'qembian'):
        flag = {1: 0, 6: 1, 8: 2, 16: 3}[self.slots]
        info = discovery_info(nickname)
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            found = {}
            for slot in list(range(self.slots)) + [0xFF]:
                body = bytes([0x01]) + self.saddr + b'\xff\xff\xff\xff' + bytes([flag, slot, 0x00])
                self.send(bytes([0xFF, XID_CMD | PF]) + body + (info if slot == 0xFF else b''))
                dl = time.monotonic() + (0.05 if slot == 0xFF else self.slot_time)
                while True:
                    f = self.recv(dl)
                    if f is None:
                        break
                    if len(f) >= 14 and f[1] & ~PF & 0xFF == XID_RSP and f[3 + 4:3 + 8] == self.saddr:
                        daddr, di = f[3:7], f[14:]
                        found[daddr] = discovery_nickname(di)
            if found:
                return list(found.items())[0]
            time.sleep(0.3)
        return None

    # -- connection
    def connect(self, daddr):
        self.daddr = daddr
        self.ca = random.randint(1, 0x7E)
        ours = qos_bytes(OUR_QOS)
        frame = bytes([0xFF, SNRM | PF]) + self.saddr + daddr + bytes([self.ca << 1]) + ours
        for _ in range(self.retries):
            self.send(frame)
            dl = time.monotonic() + self.ftimer
            while True:
                f = self.recv(dl)
                if f is None:
                    break
                if f[0] == self.ca << 1 and f[1] == UA | PF:
                    q = qos_params(f[10:])
                    self._apply_qos(q)
                    self._link_up(True)
                    return
                if f[1] & ~PF & 0xFF == DM:
                    raise LinkLost('the phone refused the connection (DM)')
        raise LinkLost('no answer to SNRM')

    def _link_up(self, primary):
        self.primary = primary
        self.vs = self.vr = 0
        self.unacked = []        # [(ns, info)]
        self.peer_busy = False
        self.connected = True

    def _apply_qos(self, q):
        baud = q.get(0x01, 0x02) & OUR_QOS[0x01]
        self.baud = BAUDS[highest_bit(baud)] if baud else 9600
        self.data_size = DATA_SIZES[min(highest_bit(q.get(0x83, 1)), 5)]
        self.window = max(1, min(7, highest_bit(q.get(0x84, 1)) + 1))
        self.xbofs = XBOFS[lowest_bit(q.get(0x85, 0x80))] if q.get(0x85) else 0
        self.min_turn = MIN_TURN_US[lowest_bit(q.get(0x86, 0x80))] / 1e6 if q.get(0x86) else 0
        log('link up: %d baud, data size %d, window %d, %d extra BOFs, min turnaround %g ms'
            % (self.baud, self.data_size, self.window, self.xbofs, self.min_turn * 1e3), 1)

    def disconnect(self):
        if not self.connected:
            return
        if not self.primary:
            self._secondary_disconnect()
            return
        self.connected = False
        for _ in range(3):
            self.send(bytes([self.ca << 1 | 1, DISC | PF]))
            dl = time.monotonic() + self.ftimer
            while True:
                f = self.recv(dl)
                if f is None:
                    break
                if f[0] >> 1 == self.ca and f[1] & ~PF & 0xFF in (UA, DM):
                    return

    def _secondary_disconnect(self, timeout=None):
        """Secondary: ask the phone to end the link (RD on its next poll), answer its DISC with UA.
        Bug fixed ("rfsd_exit_leaves_phone_polling"): we left without a word, so the 9110 polled the dead link
        (RR every 0.5 s) until its link-disconnect threshold, ignored a new script meanwhile, and its
        Cancel waited on the same timeout. A phone that never sends DISC gets DM on its next poll."""
        self.connected = False
        end = time.monotonic() + (timeout if timeout is not None else max(3 * self.ftimer, 5.0))
        rds = 0
        while True:
            f = self.recv(end)
            if f is None:
                return
            if len(f) < 2 or f[0] >> 1 != self.ca or not f[0] & 1:
                continue                          # not a command on our link
            c = f[1]
            if c & 3 == 3 and c & ~PF & 0xFF == DISC:
                self.send(bytes([self.ca << 1, UA | PF]))
                log('  link closed (RD, DISC, UA)', 2)
                return
            if not c & PF:
                continue
            time.sleep(self.min_turn)
            if rds < 3:
                self.send(bytes([self.ca << 1, RD | PF]))
                rds += 1
            else:
                self.send(bytes([self.ca << 1, DM | PF]))
                log('  the phone ignored RD: DM sent', 2)
                return

    # -- the secondary side: answer the phone's discovery, accept its SNRM
    def listen(self, deadline, nickname=b'qembian'):
        """Wait for a phone to discover us and connect. Returns (its address, its nickname) or None."""
        info = discovery_info(nickname)
        chosen, responded, last_slot, nick = None, False, -1, {}
        while True:
            f = self.recv(deadline)
            if f is None:
                return None
            if len(f) >= 2 and f[0] != 0xFF and f[0] & 1 and f[1] & PF:
                # a poll on a connection we do not have (a script before us left without closing it): DM, so
                # the phone drops it now instead of polling until its link-disconnect threshold
                self.send(bytes([f[0] & 0xFE, DM | PF]))
                log('  DM to a poll on a stale connection (address %02x)' % (f[0] >> 1), 2)
                continue
            if len(f) < 2 or f[0] != 0xFF:
                continue
            if f[1] == XID_CMD | PF and len(f) >= 14 and f[7:11] in (b'\xff' * 4, self.saddr):
                peer, flags, slot = f[3:7], f[11], f[12]
                if slot == 0xFF:                      # end of the round: the phone's own name is in it
                    nick[peer] = discovery_nickname(f[14:])
                    chosen, last_slot = None, -1
                    continue
                if chosen is None or slot <= last_slot:   # a new round
                    chosen, responded = random.randrange({0: 1, 1: 6, 2: 8, 3: 16}[flags & 3]), False
                last_slot = slot
                if not responded and slot >= chosen:
                    self.send(bytes([0xFE, XID_RSP | PF, 0x01]) + self.saddr + peer + bytes([flags, slot, 0x00]) + info)
                    responded = True
                    log('  answered discovery from %s in slot %d' % (peer[::-1].hex(), slot), 2)
            elif f[1] == SNRM | PF and len(f) >= 11 and f[6:10] == self.saddr:
                self.daddr, self.ca = f[2:6], f[10] >> 1
                q = qos_params(f[11:])
                neg = dict(OUR_QOS)
                neg[0x01] = (q.get(0x01, 0x02) & OUR_QOS[0x01]) or 0x02    # type 0: the common bits
                neg[0x08] = (q.get(0x08, 0x01) & OUR_QOS[0x08]) or 0x01
                self.ua = bytes([self.ca << 1, UA | PF]) + self.saddr + self.daddr + qos_bytes(neg)
                self._apply_qos(q)
                self._link_up(False)
                time.sleep(self.min_turn)
                self.send(self.ua)
                return self.daddr, nick.get(self.daddr, '?')

    def respond(self, outq):
        """Secondary: take the phone's frames up to its poll (P), answer it with our I-frames (a window from
        outq, go-back-N on what it has not acknowledged) or an RR, F on the last. Returns the infos received."""
        got = []
        dl = time.monotonic() + self.link_timeout
        while True:
            f = self.recv(min(dl, time.monotonic() + 0.5))
            if f is None and time.monotonic() < dl:
                if self.on_wait:
                    self.on_wait()          # the phone is not polling: the user's chance to act (a print job's end)
                continue
            if f is None:
                self.connected = False
                raise LinkLost('the phone went quiet')
            if len(f) < 2:
                continue
            if f[0] == 0xFF:
                if f[1] == SNRM | PF and f[2:6] == self.daddr and f[6:10] == self.saddr and f[10] >> 1 == self.ca:
                    self._link_up(False)                           # our UA was lost: the phone asks again
                    self.send(self.ua)
                    continue
                if f[1] in (XID_CMD | PF, SNRM | PF):
                    # the phone discovers or connects anew: its side of this link is gone (it gave up without a
                    # DISC we saw). Hand the frame to listen() now instead of staying deaf until link_timeout.
                    self.pending.insert(0, f)
                    self.connected = False
                    raise LinkLost('the phone started over (new discovery or connection)')
                continue
            if f[0] >> 1 != self.ca or not f[0] & 1:
                continue
            c = f[1]
            if c & 1 == 0:
                if (c >> 1) & 7 == self.vr:
                    got.append(f[2:])
                    self.vr = (self.vr + 1) % 8
                self._ack(c >> 5)
            elif c & 3 == 1:
                self._ack(c >> 5)
                self.peer_busy = c & 0x0F == RNR
            else:
                u = c & ~PF & 0xFF
                if u == DISC:
                    self.send(bytes([self.ca << 1, UA | PF]))
                    self.connected = False
                    raise Disconnected('the phone closed the link')
                if u == SNRM:
                    self._link_up(False)
                    self.send(self.ua)
                continue
            if not c & PF:
                continue
            time.sleep(self.min_turn)
            while not self.peer_busy and len(self.unacked) < self.window and outq:
                self.unacked.append((self.vs, outq.pop(0)))
                self.vs = (self.vs + 1) % 8
            frames = [] if self.peer_busy else self.unacked
            for k, (ns, info) in enumerate(frames):
                fb = PF if k == len(frames) - 1 else 0
                self.send(bytes([self.ca << 1, self.vr << 5 | fb | ns << 1]) + info)
            if not frames:
                self.send(bytes([self.ca << 1, self.vr << 5 | PF | RR]))
            return got

    def cycle(self, outq):
        return self.exchange(outq) if self.primary else self.respond(outq)

    # -- data transfer: one poll/response cycle
    def exchange(self, outq):
        """Send up to a window of I-frames from outq (a list, consumed from the front) -- or an RR poll when
        there is nothing new -- with P on the last; collect the phone's frames up to its F. Returns the
        in-sequence I-frame infos received."""
        if not self.connected:
            raise LinkLost('the link is down')
        got, tries = [], 0
        busy = False
        while True:
            time.sleep(self.min_turn)
            while not busy and len(self.unacked) < self.window and outq:
                self.unacked.append((self.vs, outq.pop(0)))
                self.vs = (self.vs + 1) % 8
            frames = self.unacked if not busy else []
            if frames:
                for k, (ns, info) in enumerate(frames):
                    p = PF if k == len(frames) - 1 else 0
                    self.send(bytes([self.ca << 1 | 1, self.vr << 5 | p | ns << 1]) + info)
            else:
                self.send(bytes([self.ca << 1 | 1, self.vr << 5 | PF | RR]))
            dl = time.monotonic() + self.ftimer
            final, busy = False, False
            while not final:
                f = self.recv(dl)
                if f is None:
                    break
                if len(f) >= 10 and f[0] == 0xFF and f[1] == SNRM | PF and f[6:10] == self.saddr:
                    # the phone dropped our link on its side and asks for a new one: refuse it, so it stops
                    # retrying, and end ours
                    self.send(bytes([0xFE, DM | PF]))
                    self.connected = False
                    raise LinkLost('the phone dropped the link and asked for a new one (SNRM)')
                if len(f) < 2 or f[0] >> 1 != self.ca or f[0] & 1:
                    continue                          # not ours, or someone else's command
                c = f[1]
                final = bool(c & PF)
                if c & 1 == 0:                        # I-frame
                    if (c >> 1) & 7 == self.vr:
                        got.append(f[2:])
                        self.vr = (self.vr + 1) % 8
                    self._ack(c >> 5)
                elif c & 3 == 1:                      # S-frame
                    self._ack(c >> 5)
                    if c & 0x0F == RNR:
                        busy = True
                else:
                    u = c & ~PF & 0xFF
                    if u in (DM, DISC, FRMR):
                        self.connected = False
                        raise LinkLost('the phone dropped the link (%s)'
                                       % {DM: 'DM', DISC: 'DISC', FRMR: 'FRMR'}[u])
            if not final:
                tries += 1
                if tries > self.retries:
                    raise LinkLost('the phone stopped answering')
                log('  F-timer expired, retry %d' % tries, 2)
                continue
            if busy:
                time.sleep(0.1)
                continue
            # unacked frames left after a final = lost: go back N (next cycle resends them)
            if self.unacked:
                tries += 1
                if tries > self.retries:
                    raise LinkLost('frames not acknowledged')
                continue
            return got

    def _ack(self, nr):
        while self.unacked and self.unacked[0][0] != nr:
            self.unacked.pop(0)


# ---------------------------------------------------------------- IrLMP + IAS + TinyTP

LM_CONNECT, LM_CONNECT_CNF, LM_DISCONNECT = 0x01, 0x81, 0x02
IAS_GET_VALUE_BY_CLASS = 0x04


class IrLmp:
    def __init__(self, lap, nickname=b'qembian'):
        self.lap, self.outq, self.conns = lap, [], {}   # conns: (our lsap, their lsap) -> handler
        self.ctl = []                                    # control frames for us: (ours, theirs, opcode, data)
        self.ias_srv = set()                             # their lsaps connected to our IAS server
        self.listeners = {}                              # our lsap -> accept(their lsap, user data) -> handler
        # our IAS: (class, attribute) -> value (int = integer, bytes = user string)
        self.ias = {(b'Device', b'DeviceName'): nickname, (b'Device', b'IrLMPSupport'): None}

    def send(self, dlsap, slsap, data, ctl=False):
        self.outq.append(bytes([(0x80 if ctl else 0) | dlsap, slsap]) + data)

    def pump(self):
        had = bool(self.outq)
        for f in self.lap.cycle(self.outq):
            self._rx(f)
        if self.lap.primary and not had and not self.outq:
            time.sleep(self.lap.idle)

    def _rx(self, f):
        if len(f) < 2:
            return
        ctl, ours, theirs, data = f[0] & 0x80, f[0] & 0x7F, f[1] & 0x7F, f[2:]
        if ctl:
            op = data[0] if data else 0
            if op == LM_CONNECT and ours == 0:            # the phone asks our IAS
                self.send(theirs, 0, bytes([LM_CONNECT_CNF, 0]), ctl=True)
                self.ias_srv.add(theirs)
            elif op == LM_CONNECT and ours in self.listeners and (ours, theirs) not in self.conns:
                self.conns[(ours, theirs)] = self.listeners[ours](theirs, data[2:])
            elif op == LM_CONNECT and (ours, theirs) not in self.conns:
                self.send(theirs, ours, bytes([LM_DISCONNECT, 0x02]), ctl=True)   # no such service
            elif op == LM_DISCONNECT and ours == 0:
                self.ias_srv.discard(theirs)
            else:
                self.ctl.append((ours, theirs, op, data[1:]))
                h = self.conns.get((ours, theirs))
                if op == LM_DISCONNECT and h:
                    h.closed = True
                    if getattr(h, 'finish', None):
                        h.finish()                            # a connection that ends the job (IrLPT)
            return
        if ours == 0 and theirs in self.ias_srv:
            if data and data[0] & 0x80:                   # last frame of a query
                self.send(theirs, 0, self._ias_answer(data))
            return
        h = self.conns.get((ours, theirs))
        if h:
            h.data(data)

    def _ias_answer(self, q):
        op = q[0] & 0x3F
        if op != IAS_GET_VALUE_BY_CLASS:
            return bytes([0x80 | op, 0xFF])                       # unsupported operation
        try:
            n = q[1]
            cls = q[2:2 + n]
            attr = q[3 + n:3 + n + q[2 + n]]
        except IndexError:
            return bytes([0x80 | op, 0xFF])
        log('  IAS query %s %s' % (cls.decode('latin-1'), attr.decode('latin-1')), 2)
        if not any(c == cls for c, _ in self.ias):
            return bytes([0x80 | op, 0x01])                       # no such class
        if (cls, attr) not in self.ias:
            return bytes([0x80 | op, 0x02])                       # no such attribute
        v = self.ias[(cls, attr)]
        if isinstance(v, int):
            val = bytes([1]) + struct.pack('>I', v)
        elif isinstance(v, bytearray):
            val = bytes([2]) + struct.pack('>H', len(v)) + bytes(v)           # octet sequence
        elif isinstance(v, bytes):
            val = bytes([3, 0, len(v)]) + v                       # user string, ASCII
        else:
            val = bytes([2]) + struct.pack('>H', 3) + b'\x01\x00\x00'   # IrLMPSupport: version 1, no extras
        return bytes([0x80 | op, 0x00]) + struct.pack('>HH', 1, 0) + val

    def wait(self, cond, timeout, what):
        end = time.monotonic() + timeout
        while not cond():
            if time.monotonic() > end:
                raise LinkLost('timed out waiting for %s' % what)
            self.pump()

    def _ctl_for(self, ours, theirs, ops):
        for i, (o, t, op, d) in enumerate(self.ctl):
            if o == ours and t == theirs and op in ops:
                return self.ctl.pop(i)

    def connect(self, ours, theirs, udata, timeout):
        self.send(theirs, ours, bytes([LM_CONNECT, 0]) + udata, ctl=True)
        res = []

        def answered():
            if not res:
                r = self._ctl_for(ours, theirs, (LM_CONNECT_CNF, LM_DISCONNECT))
                if r:
                    res.append(r)
            return bool(res)
        self.wait(answered, timeout, 'LM-Connect')
        o, t, op, d = res[0]
        if op != LM_CONNECT_CNF:
            raise LinkLost('LSAP %d refused the connection (reason %d)' % (theirs, d[0] if d else 0))
        return d[1:]                 # past the reserved parameter byte: the user data

    def disconnect(self, ours, theirs):
        self.send(theirs, ours, bytes([LM_DISCONNECT, 0x01]), ctl=True)
        self.conns.pop((ours, theirs), None)
        while self.outq:
            self.pump()

    def ias_query(self, cls, attr, timeout):
        """IAS GetValueByClass: every object of the class that has the attribute, as [(object id, value)]; value is
        an int, bytes (octet sequence or user string) or None. The answer is empty when there is none."""
        ours = 0x10
        box = type('Box', (), {'buf': b'', 'done': False, 'closed': False})()

        def data(d):
            box.buf += d[1:]
            box.done = bool(d and d[0] & 0x80)
            box.op = d[0] if d else 0
        box.data = data
        self.conns[(ours, 0)] = box
        self.connect(ours, 0, b'', timeout)
        q = bytes([0x80 | IAS_GET_VALUE_BY_CLASS, len(cls)]) + cls + bytes([len(attr)]) + attr
        self.send(0, ours, q)
        self.wait(lambda: box.done or box.closed, timeout, 'the IAS answer')
        self.disconnect(ours, 0)
        r = box.buf
        out = []
        if not r or r[0] != 0:
            return out
        n = struct.unpack('>H', r[1:3])[0]
        i = 3
        for _ in range(n):
            obj, typ = struct.unpack('>H', r[i:i + 2])[0], r[i + 2]
            if typ == 1:
                out.append((obj, struct.unpack('>I', r[i + 3:i + 7])[0]))
                i += 7
            elif typ == 2:
                ln = struct.unpack('>H', r[i + 3:i + 5])[0]
                out.append((obj, r[i + 5:i + 5 + ln]))
                i += 5 + ln
            elif typ == 3:
                ln = r[i + 4]
                out.append((obj, r[i + 5:i + 5 + ln]))
                i += 5 + ln
            else:
                out.append((obj, None))
                i += 3
        return out

    def ias_lsap(self, cls, attr, timeout):
        for _, v in self.ias_query(cls, attr, timeout):
            if isinstance(v, int):
                return v
        return None


class TinyTp:
    """A TinyTP connection used as a byte stream (no SAR)."""
    INITIAL_CREDIT = 14

    def __init__(self, lmp, ours, theirs, timeout=None, accept=None, preserve_sdus=False):
        """Connect to the phone's LSAP, or (accept = the LM-Connect user data) take the phone's connection."""
        self.lmp, self.ours, self.theirs = lmp, ours, theirs
        self.rx, self.closed = b'', False
        self.rx_sdus = []                 # populated only for cooked IrCOMM
        self.preserve_sdus = preserve_sdus
        self.backlog = []                     # PDUs waiting for credit (queue / service)
        self.give = 0                         # credit owed to the phone
        self.peer_left = self.INITIAL_CREDIT  # PDUs the phone may still send us
        self.credit = 0                       # PDUs we may still send; data() adds to it, even before the confirm
        lmp.conns[(ours, theirs)] = self
        if accept is None:
            d = lmp.connect(ours, theirs, bytes([self.INITIAL_CREDIT]), timeout)
        else:
            d = accept
            lmp.send(theirs, ours, bytes([LM_CONNECT_CNF, 0, self.INITIAL_CREDIT]), ctl=True)
        self.credit = min(127, self.credit + (d[0] & 0x7F if d else 0))
        self.max_sdu = 0
        if d and d[0] & 0x80 and len(d) > 1:
            p = d[2:2 + d[1]]
            i = 0
            while i + 2 <= len(p):
                pi, pl = p[i], p[i + 1]
                if pi == 0x01:
                    self.max_sdu = int.from_bytes(p[i + 2:i + 2 + pl], 'big')
                i += 2 + pl
        self.pdu_max = lmp.lap.data_size - 3
        if self.max_sdu:
            self.pdu_max = min(self.pdu_max, self.max_sdu)
        log('TinyTP to LSAP %d: credit %d, PDU up to %d bytes' % (theirs, self.credit, self.pdu_max), 1)

    def data(self, d):
        if not d:
            return
        self.credit = min(127, self.credit + (d[0] & 0x7F))
        if len(d) > 1:
            if self.preserve_sdus:
                self.rx_sdus.append(d[1:])
            else:
                self.rx += d[1:]
            self.peer_left -= 1
            self.give += 1

    def _grant(self):
        g = min(self.give, 127)
        self.give -= g
        self.peer_left += g
        return g

    def write(self, data, timeout):
        for i in range(0, len(data), self.pdu_max):
            self.lmp.wait(lambda: self.credit > 0 or self.closed, timeout, 'TinyTP credit')
            if self.closed:
                raise LinkLost('the phone closed the OBEX connection')
            self.credit -= 1
            self.lmp.send(self.theirs, self.ours, bytes([self._grant()]) + data[i:i + self.pdu_max])
        while self.lmp.outq:
            self.lmp.pump()

    def queue(self, data):
        for i in range(0, len(data), self.pdu_max):
            self.backlog.append(data[i:i + self.pdu_max])

    def service(self):
        """Send what credit allows from the backlog; return credit with a dataless PDU when the phone runs low."""
        while self.backlog and self.credit > 0:
            self.credit -= 1
            self.lmp.send(self.theirs, self.ours, bytes([self._grant()]) + self.backlog.pop(0))
        if self.peer_left < self.INITIAL_CREDIT // 2 and self.give and not self.lmp.outq:
            self.lmp.send(self.theirs, self.ours, bytes([self._grant()]))

    def pump(self):
        if self.peer_left < self.INITIAL_CREDIT // 2 and self.give and not self.lmp.outq:
            self.lmp.send(self.theirs, self.ours, bytes([self._grant()]))    # dataless credit PDU
        self.lmp.pump()

    def next_obex(self):
        """A whole OBEX packet from what has arrived, or None."""
        if len(self.rx) < 3 or len(self.rx) < struct.unpack('>H', self.rx[1:3])[0]:
            return None
        n = max(3, struct.unpack('>H', self.rx[1:3])[0])
        pkt, self.rx = self.rx[:n], self.rx[n:]
        return pkt

    def read_obex(self, timeout):
        end = time.monotonic() + timeout
        while True:
            pkt = self.next_obex()
            if pkt:
                return pkt
            if self.closed:
                raise LinkLost('the phone closed the OBEX connection')
            if time.monotonic() > end:
                raise LinkLost('timed out waiting for an OBEX response')
            self.pump()


# ---------------------------------------------------------------- OBEX

OBEX_CONNECT, OBEX_DISCONNECT, OBEX_PUT, OBEX_FINAL = 0x80, 0x81, 0x02, 0x80
H_NAME, H_TYPE, H_LENGTH, H_BODY, H_END_BODY = 0x01, 0x42, 0xC3, 0x48, 0x49
RSP_CONTINUE, RSP_SUCCESS = 0x90, 0xA0
RSP_NAMES = {0xC0: 'Bad Request', 0xC1: 'Unauthorized', 0xC3: 'Forbidden', 0xC4: 'Not Found',
             0xC6: 'Not Acceptable', 0xCD: 'Request Entity Too Large', 0xCF: 'Unsupported Media Type',
             0xD0: 'Internal Server Error', 0xD3: 'Service Unavailable'}


def hdr_unicode(hi, s):
    v = s.encode('utf-16-be') + b'\0\0'
    return bytes([hi]) + struct.pack('>H', 3 + len(v)) + v


def hdr_bytes(hi, v):
    return bytes([hi]) + struct.pack('>H', 3 + len(v)) + v


def obex_pkt(op, body):
    return bytes([op]) + struct.pack('>H', 3 + len(body)) + body


class Obex:
    def __init__(self, ttp, timeout):
        self.ttp, self.timeout = ttp, timeout
        mine = min(ttp.pdu_max, 0xFFFF)
        self._req(obex_pkt(OBEX_CONNECT, bytes([0x10, 0x00]) + struct.pack('>H', mine)))
        r = self._rsp()
        if r[0] != RSP_SUCCESS:
            raise LinkLost('OBEX CONNECT refused: %s' % self._rname(r[0]))
        theirs = struct.unpack('>H', r[5:7])[0] if len(r) >= 7 else 255
        self.pkt_max = max(255, min(theirs, mine))
        log('OBEX connected, packets up to %d bytes' % self.pkt_max, 1)

    @staticmethod
    def _rname(c):
        return RSP_NAMES.get(c & 0x7F | 0x80, '0x%02x' % c)

    def _req(self, p):
        self.ttp.write(p, self.timeout)

    def _rsp(self):
        return self.ttp.read_obex(self.timeout)

    def put(self, name, data, mime, progress):
        hdrs = hdr_unicode(H_NAME, name) + bytes([H_LENGTH]) + struct.pack('>I', len(data))
        if mime:
            hdrs += hdr_bytes(H_TYPE, mime.encode('ascii') + b'\0')
        pos = 0
        while True:
            room = self.pkt_max - 3 - len(hdrs) - 3
            if room < 0:
                raise LinkLost('headers do not fit in one OBEX packet (%d bytes)' % self.pkt_max)
            chunk = data[pos:pos + room]
            last = pos + len(chunk) >= len(data)
            body = hdrs + hdr_bytes(H_END_BODY if last else H_BODY, chunk)
            self._req(obex_pkt(OBEX_PUT | (OBEX_FINAL if last else 0), body))
            r = self._rsp()
            pos += len(chunk)
            hdrs = b''
            progress(pos)
            if last:
                if r[0] != RSP_SUCCESS:
                    raise LinkLost('the phone rejected %s: %s' % (name, self._rname(r[0])))
                return
            if r[0] != RSP_CONTINUE:
                raise LinkLost('the phone stopped %s: %s' % (name, self._rname(r[0])))

    def disconnect(self):
        self._req(obex_pkt(OBEX_DISCONNECT, b''))
        try:
            self._rsp()
        except LinkLost:
            pass


OBEX_LSAP = 0x11
RSP_BAD_REQUEST, RSP_NOT_IMPLEMENTED = 0xC0, 0xD1
TYPE_EXT = {'text/x-vcard': '.vcf', 'text/x-vcalendar': '.vcs', 'text/x-vnote': '.vnt', 'text/x-vmsg': '.vmg',
            'image/jpeg': '.jpg', 'image/gif': '.gif', 'image/png': '.png', 'audio/amr': '.amr',
            'application/java-archive': '.jar', 'application/vnd.symbian.install': '.sis'}


def obex_headers(b):
    """(id, value) pairs: unicode headers decoded to str, 1- and 4-byte ones to int, the rest bytes"""
    out, i = [], 0
    while i < len(b):
        hi, kind = b[i], b[i] & 0xC0
        if kind == 0x80:
            out.append((hi, b[i + 1]))
            i += 2
        elif kind == 0xC0:
            out.append((hi, struct.unpack('>I', b[i + 1:i + 5])[0]))
            i += 5
        else:
            n = struct.unpack('>H', b[i + 1:i + 3])[0]
            if n < 3:
                raise ValueError('bad header length')
            v = b[i + 3:i + n]
            out.append((hi, v.decode('utf-16-be', 'replace').rstrip('\0') if kind == 0 else v))
            i += n
    return out


class ObexServer:
    """Takes OBEX PUTs and saves them in out_dir."""

    def __init__(self, out_dir, max_pkt):
        self.out_dir, self.max_pkt = out_dir, max_pkt
        self.saved = []
        self._reset()

    def _reset(self):
        self.name, self.mime, self.length, self.body, self.t0 = None, None, None, bytearray(), None

    def handle(self, pkt):
        op = pkt[0]
        if op == OBEX_CONNECT:
            return obex_pkt(RSP_SUCCESS, bytes([0x10, 0x00]) + struct.pack('>H', self.max_pkt))
        if op == OBEX_DISCONNECT:
            return obex_pkt(RSP_SUCCESS, b'')
        if op == 0xFF:                                    # ABORT
            self._reset()
            return obex_pkt(RSP_SUCCESS, b'')
        if op & 0x7F != OBEX_PUT:
            return obex_pkt(RSP_NOT_IMPLEMENTED, b'')     # GET, SETPATH, ...
        try:
            hdrs = obex_headers(pkt[3:])
        except (ValueError, IndexError, struct.error):
            self._reset()
            return obex_pkt(RSP_BAD_REQUEST, b'')
        if self.t0 is None:
            self.t0 = time.monotonic()
        for hi, v in hdrs:
            if hi == H_NAME:
                self.name = v
            elif hi == H_TYPE:
                self.mime = v.rstrip(b'\0').decode('ascii', 'replace')
            elif hi == H_LENGTH:
                self.length = v
            elif hi in (H_BODY, H_END_BODY):
                self.body += v
        if self.length:
            sys.stderr.write('\r%s: %d/%d bytes' % (self.name or '(no name)', len(self.body), self.length))
            sys.stderr.flush()
        if not op & OBEX_FINAL:
            return obex_pkt(RSP_CONTINUE, b'')
        path = self._save()
        sys.stderr.write('\n' if self.length else '')
        log('received %s (%d bytes%s) -> %s' % (self.name or '(no name)', len(self.body),
                                                ', ' + self.mime if self.mime else '', path))
        self._reset()
        return obex_pkt(RSP_SUCCESS, b'')

    def _save(self):
        name = os.path.basename((self.name or '').replace('\\', '/')).strip().lstrip('.')
        name = ''.join(ch for ch in name if ch >= ' ' and ch not in '<>:"|?*')
        if not name:
            name = 'received' + TYPE_EXT.get((self.mime or '').lower(), '.bin')
        base, ext = os.path.splitext(name)
        path, n = os.path.join(self.out_dir, name), 1
        while os.path.exists(path):
            path = os.path.join(self.out_dir, '%s-%d%s' % (base, n, ext))
            n += 1
        with open(path, 'wb') as fh:
            fh.write(self.body)
        self.saved.append(path)
        return path


def receive_session(lap, nickname, out_dir):
    """Serve one IrLAP connection the phone opened: IAS + OBEX on LSAP OBEX_LSAP. Returns the files saved."""
    lmp = IrLmp(lap, nickname)
    for cls in (b'OBEX', b'OBEX:IrXfer'):
        lmp.ias[(cls, b'IrDA:TinyTP:LsapSel')] = OBEX_LSAP
    server = ObexServer(out_dir, lap.data_size_ours - 3)
    ttps = []

    def accept(theirs, udata):
        t = TinyTp(lmp, OBEX_LSAP, theirs, accept=udata)
        ttps.append(t)
        return t
    lmp.listeners[OBEX_LSAP] = accept
    try:
        while True:
            for t in ttps:
                while not t.closed:
                    pkt = t.next_obex()
                    if not pkt:
                        break
                    t.queue(server.handle(pkt))
                t.service()
            ttps[:] = [t for t in ttps if not t.closed]
            lmp.pump()
    except Disconnected:
        pass
    if server.name is not None or server.body:
        log('the link closed in the middle of %s: not saved' % (server.name or 'a file'))
    return server.saved


# ---------------------------------------------------------------- IrTran-P wire codecs (inlined; no companion module required)



class ProtocolError(ValueError):
    """Malformed or unsupported IrTran-P/IrCOMM data."""


# ---------------------------------------------------------------------------
# IrCOMM 3-Wire cooked framing

IRCOMM_SERVICE_TYPE = 0x00
IRCOMM_3_WIRE = 0x02
IRCOMM_PORT_TYPE = 0x01
IRCOMM_SERIAL = 0x00


def ircomm_parameter(pi: int, value: bytes) -> bytes:
    if not 0 <= pi <= 255 or len(value) > 255:
        raise ProtocolError("IrCOMM parameter out of range")
    return bytes((pi, len(value))) + value


def parse_ircomm_parameters(data: bytes) -> List[Tuple[int, bytes]]:
    out, pos = [], 0
    while pos < len(data):
        if pos + 2 > len(data):
            raise ProtocolError("truncated IrCOMM parameter header")
        pi, length = data[pos], data[pos + 1]
        pos += 2
        if pos + length > len(data):
            raise ProtocolError("truncated IrCOMM parameter value")
        out.append((pi, data[pos:pos + length]))
        pos += length
    return out


def ircomm_ias_parameters() -> bytes:
    """IAS Parameters attribute for a cooked 3-Wire serial service."""
    return (ircomm_parameter(IRCOMM_SERVICE_TYPE, bytes((IRCOMM_3_WIRE,))) +
            ircomm_parameter(IRCOMM_PORT_TYPE, bytes((IRCOMM_SERIAL,))))


def ircomm_frame(user_data: bytes, control: bytes = b"") -> bytes:
    """Build a cooked IrCOMM frame: Clen, Cvalue, then serial user data."""
    if len(control) > 255:
        raise ProtocolError("IrCOMM control channel exceeds 255 bytes")
    parse_ircomm_parameters(control)
    return bytes((len(control),)) + control + user_data


def parse_ircomm_frame(frame: bytes) -> Tuple[List[Tuple[int, bytes]], bytes]:
    if not frame:
        raise ProtocolError("missing IrCOMM control-length byte")
    n = frame[0]
    if 1 + n > len(frame):
        raise ProtocolError("IrCOMM control channel overruns frame")
    return parse_ircomm_parameters(frame[1:1 + n]), frame[1 + n:]


# ---------------------------------------------------------------------------
# SCEP envelope and connection negotiation

SCEP_CONNECT = 0x10
SCEP_DISCONNECT = 0x30
SCEP_INFO_REASON = 0x20


def scep_negotiation_info(max_pdu: int = 2048, product: Optional[str] = None,
                          username: Optional[str] = None) -> bytes:
    """Encode NegInf v0x11 with the standard `fr`, optional `id` and `nm` fields."""
    sizes = {512: "1", 1024: "2", 2048: "3", 4096: "4"}
    if max_pdu not in sizes:
        raise ProtocolError("SCEP max PDU must be 512, 1024, 2048 or 4096")
    lines = ["fr: %s\r\n" % sizes[max_pdu]]
    if product:
        lines.append("id: %s\r\n" % _ascii_value(product, 127))
    if username:
        lines.append("nm: %s\r\n" % _ascii_value(username, 32))
    content = "".join(lines).encode("ascii")
    return b"\x11" + content


def parse_scep_negotiation_info(data: bytes) -> dict:
    if not data:
        return {}
    if data[0] != 0x11:
        return {}  # Unknown NegInf version is ignored per the specification.
    result = {}
    for line in data[1:].split(b"\r\n"):
        if not line:
            continue
        if b":" not in line or any(c < 0x20 or c > 0x7e for c in line):
            raise ProtocolError("invalid SCEP NegInf line")
        key, value = line.split(b":", 1)
        result[key.decode("ascii")] = value.strip().decode("ascii")
    if "fr" in result:
        try:
            result["max_pdu"] = {"1": 512, "2": 1024, "3": 2048, "4": 4096}[result["fr"]]
        except KeyError as exc:
            raise ProtocolError("invalid SCEP fr negotiation value") from exc
    else:
        result["max_pdu"] = 512
    return result


def _ascii_value(value: str, limit: int) -> str:
    try:
        raw = value.encode("ascii")
    except UnicodeEncodeError as exc:
        raise ProtocolError("SCEP negotiation strings must be ASCII") from exc
    if not raw or len(raw) > limit or any(c < 0x20 or c > 0x7e for c in raw):
        raise ProtocolError("invalid SCEP negotiation string")
    return value


def scep_connect(primary_id: bytes = b"\0" * 8, secondary_id: bytes = b"\0" * 8,
                 max_pdu: int = 2048, can_respond: bool = True,
                 product: Optional[str] = None, username: Optional[str] = None) -> bytes:
    """Con PDU (MsgType 10h), as the 9210's irtranp.dll builds and parses it [V: its code 0x5085A634, 0x50859F90]:
    00 10 | 00 01 (InfType 00, version) | 01 L | 10 CFLG SecondaryID PrimaryID NegInf | 10 02 00 00 (extension).
    L counts what follows it up to the extension; the extension is outside L."""
    if len(primary_id) != 8 or len(secondary_id) != 8:
        raise ProtocolError("SCEP MachineID values must be exactly 8 bytes")
    neg = scep_negotiation_info(max_pdu, product, username)
    item = bytes((0x10, 0x04 if can_respond else 0x00)) + secondary_id + primary_id + neg
    return b"\x00\x10\x00\x01\x01" + bytes((len(item),)) + item + b"\x10\x02\x00\x00"


def scep_cack(primary_id: bytes, secondary_id: bytes, max_pdu: int = 2048, can_respond: bool = True,
              product: Optional[str] = None) -> bytes:
    """Cack PDU (MsgType 11h) [V 0x5085A474]: 00 11 | 01 L | 10 CFLG PrimaryID SecondaryID NegInf (no extension)."""
    neg = scep_negotiation_info(max_pdu, product)
    item = bytes((0x10, 0x04 if can_respond else 0x00)) + primary_id + secondary_id + neg
    return b"\x00\x11\x01" + bytes((len(item),)) + item


def scep_disconnect(reason: int = 1) -> bytes:
    """Dis PDU: 00 30 | 20 02 | reason (2 bytes: 0 unspecified, 1 user, 2 provider) [V 0x50859F40 reads a u16]."""
    if reason not in (0, 1, 2):
        raise ProtocolError("reserved SCEP disconnect reason")
    return bytes((0, SCEP_DISCONNECT, SCEP_INFO_REASON, 2)) + struct.pack(">H", reason)


# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class BftpAttribute:
    name: bytes
    kind: int
    value: bytes
    flags: int = 0


def bftp_attribute(name: Union[str, bytes], value: bytes, kind: int = 0, flags: int = 0) -> bytes:
    name = name.encode("ascii") if isinstance(name, str) else bytes(name)
    if len(name) != 4 or kind not in (0, 1, 6) or flags != 0:
        raise ProtocolError("invalid bFTP attribute header")
    return name + struct.pack(">I", len(value) + 2) + bytes((kind, flags)) + value


def bftp_attributes(attributes: Iterable[BftpAttribute]) -> bytes:
    attrs = list(attributes)
    if len(attrs) > 0xffff:
        raise ProtocolError("too many bFTP attributes")
    return struct.pack(">H", len(attrs)) + b"".join(
        bftp_attribute(a.name, a.value, a.kind, a.flags) for a in attrs)


def parse_bftp_attributes(data: bytes) -> List[BftpAttribute]:
    if len(data) < 2:
        raise ProtocolError("truncated bFTP attribute count")
    count = struct.unpack_from(">H", data)[0]
    pos, out = 2, []
    for _ in range(count):
        if pos + 10 > len(data):
            raise ProtocolError("truncated bFTP attribute")
        name = data[pos:pos + 4]
        size = struct.unpack_from(">I", data, pos + 4)[0]
        kind, flags = data[pos + 8], data[pos + 9]
        pos += 10
        if kind not in (0, 1, 6) or flags != 0 or size < 2 or pos + size - 2 > len(data):
            raise ProtocolError("invalid bFTP attribute value")
        value_size = size - 2
        out.append(BftpAttribute(name, kind, data[pos:pos + value_size], flags))
        pos += value_size
    if pos != len(data):
        raise ProtocolError("trailing bytes after bFTP attributes")
    return out


def bftp_query_request(category: str) -> bytes:
    if category not in ("RIMG", "RINF", "RCMD"):
        raise ProtocolError("bFTP query category must be RIMG, RINF or RCMD")
    return bftp_attributes((BftpAttribute(b"CMD0", 0, bytes.fromhex("00010040")),
                            BftpAttribute(b"WHT0", 1, category.encode("ascii"))))


def bftp_query_reply(body: bytes) -> bytes:
    return bftp_attributes((BftpAttribute(b"BDY0", 0, body),))


def bftp_put_request(filename: str, body: bytes, long_name: Optional[str] = None,
                     timestamp: Optional[str] = None) -> bytes:
    """Encode the bFTP Put_Req file-information attributes in standard order."""
    base = os.path.basename(filename.replace("\\", "/"))
    if not base or len(base.encode("ascii", "strict")) > 12 or "." not in base:
        raise ProtocolError("bFTP FIL0 name must be an ASCII 8.3 filename")
    if any(c not in "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_." for c in base):
        raise ProtocolError("invalid bFTP FIL0 filename")
    attrs = []
    if long_name:
        raw = long_name.encode("latin-1")
        attrs.append(BftpAttribute(b"LFL0", 1, raw))
    if timestamp:
        if len(timestamp) != 14 or not timestamp.isdigit():
            raise ProtocolError("bFTP timestamp must be YYYYMMDDHHMMSS")
        attrs.append(BftpAttribute(b"TIM0", 6, timestamp.encode("ascii")))
    attrs.append(BftpAttribute(b"BDY0", 0, body))
    # FIL0 is part of the Put request envelope and precedes file-information attributes.
    # CMD0 = 0 is Put (spec 3.3.2.6), then FIL0, then the file information
    return bftp_attributes((BftpAttribute(b"CMD0", 0, bytes(4)), BftpAttribute(b"FIL0", 1, base.encode("ascii")), *attrs))


# ---------------------------------------------------------------- IrTran-P over IrCOMM / TinyTP

IRCOMM_LSAP = 0x12
IRTRANP_MACHINE_ID = b'\0' * 8
IRTRANP_REQUESTER_PID = 1
IRTRANP_BFTP_PID = 8


SCEP_HEAD = 0x58                # the command header's first byte [V 0x5085A060 checks 'X']
PDU_REQ, PDU_ACK, PDU_NACK = 0x00, 0x40, 0x80


def scep_command_header(pdu_type, user_len, dst_id, src_id, dst_pid, src_pid, cmd_id):
    """The 28-byte command header (spec 3.2.2.1.3, matches the 9210's reader): 58h, PduType, Length4 (4), DST
    MachineID (8), SRC MachineID (8), DST PID (2), SRC PID (2), CmdID (2). Length4 = user data + 0x16 [V 0x5085A83C]."""
    if len(dst_id) != 8 or len(src_id) != 8:
        raise ProtocolError('SCEP MachineID must be eight octets')
    return (bytes((SCEP_HEAD, pdu_type)) + struct.pack('>I', user_len + 0x16) + dst_id + src_id +
            struct.pack('>HHH', dst_pid, src_pid, cmd_id & 0xffff))


def _scep_data_head(after):
    """00 20 03 Length1 [Length2]: Length1 counts the bytes after it (FF + Length2 when it would not fit)."""
    n = len(after)
    return b'\x00\x20\x03' + (bytes((n,)) if n < 0xff else b'\xff' + struct.pack('>H', n)) + after


def scep_command_pdus(header, user_data, max_pdu):
    """A command as one single PDU (DFLG C1h) or as first / intermediate / last segments (41h / 01h / 81h), none
    longer than max_pdu. Segment: 10 DFLG Length3 SeqNo (4) RestNo (4) data; RestNo counts the segments left, this
    one included (the first has all of them, the last 1) [V 0x50859CBC]; the command header is in the first data."""
    payload = header + user_data
    single = _scep_data_head(b'\x10\xc1' + struct.pack('>H', len(payload)) + payload)
    if len(single) <= max_pdu:
        return [single]
    room = max_pdu - 18                                   # the longest head: 00 20 03 FF len2 | 10 DFLG len3 seq rest
    if room <= 0:
        raise ProtocolError('negotiated SCEP PDU size is too small')
    chunks = [payload[k:k + room] for k in range(0, len(payload), room)]
    n = len(chunks)
    out = []
    for seq, chunk in enumerate(chunks):
        flag = 0x41 if seq == 0 else (0x81 if seq == n - 1 else 0x01)
        out.append(_scep_data_head(bytes((0x10, flag)) + struct.pack('>HII', len(chunk), seq, n - seq) + chunk))
    return out


def parse_scep_data_pdu(pdu):
    """(DFLG, SeqNo, RestNo, data) of a Data PDU; SeqNo and RestNo are None for a single PDU."""
    if len(pdu) < 8 or pdu[:3] != b'\x00\x20\x03':
        raise ProtocolError('not a SCEP Data PDU')
    p = 6 if pdu[3] == 0xff else 4
    flag = pdu[p + 1]
    p += 4                                                # InfVer, DFLG, Length3
    if flag == 0xc1:
        return flag, None, None, pdu[p:]
    if flag in (0x41, 0x01, 0x81):
        seq, rest = struct.unpack_from('>II', pdu, p)
        return flag, seq, rest, pdu[p + 8:]
    raise ProtocolError('SCEP DFLG %02x (interrupted or rejected)' % flag)


class IrCommStream:
    """Byte stream over cooked 3-Wire IrCOMM carried by TinyTP SDUs."""
    def __init__(self, ttp, timeout):
        self.ttp, self.timeout = ttp, timeout
        self.rx = bytearray()

    def _pump_sdus(self, deadline):
        while not self.ttp.rx_sdus:
            if self.ttp.closed:
                raise LinkLost('IrCOMM TinyTP connection closed')
            if time.monotonic() >= deadline:
                raise LinkLost('timed out waiting for IrCOMM data')
            self.ttp.pump()
        while self.ttp.rx_sdus:
            sdu = self.ttp.rx_sdus.pop(0)
            try:
                _control, user = parse_ircomm_frame(sdu)
            except ProtocolError as e:
                raise LinkLost('invalid IrCOMM cooked frame: %s' % e)
            self.rx.extend(user)

    def read_exact(self, n):
        deadline = time.monotonic() + self.timeout
        while len(self.rx) < n:
            self._pump_sdus(deadline)
        out = bytes(self.rx[:n])
        del self.rx[:n]
        return out

    def write(self, data):
        # One cooked frame per TinyTP SDU; Clen=0 means no control-channel parameters.
        room = max(1, self.ttp.pdu_max - 1)
        for pos in range(0, len(data), room):
            self.ttp.write(ircomm_frame(data[pos:pos + room]), self.timeout)

    def read_pdu(self):
        """One whole SCEP PDU from the stream (the 9210's reader 0x508596D4 frames them the same way)."""
        h = self.read_exact(3)
        if h[:2] == b'\x7e\xff':
            raise LinkLost('the phone\'s IrCOMM port speaks PPP (dial-up), not IrTran-P: this phone has no IrTran-P '
                           'receiver; send with the default --protocol obex')
        if h[0] != 0 or h[1] not in (0x10, 0x11, 0x20, 0x30):
            raise LinkLost('unexpected SCEP PDU start %s' % h.hex())
        if h[1] == 0x10 and h[2] == 0:                    # Con: 00 10 00 | 01 01 L ... | extension (4)
            mid = self.read_exact(3)
            return h + mid + self.read_exact(mid[2] + 4)
        n = self.read_exact(1)[0]
        pre = h + bytes((n,))
        if n == 0xff:
            ext = self.read_exact(2)
            n, pre = struct.unpack('>H', ext)[0], pre + ext
        return pre + self.read_exact(n)


class ScepEndpoint:
    """SCEP 1.0 connection and command exchange over an IrCOMM byte stream."""
    def __init__(self, stream, primary, timeout, product='ngage_irsend', machine_id=IRTRANP_MACHINE_ID):
        self.stream, self.primary, self.timeout = stream, primary, timeout
        self.machine_id = machine_id
        self.peer_id = IRTRANP_MACHINE_ID
        self.max_pdu = 512                                # what the peer may receive (its fr:)
        self.cmd_id = 1
        if primary:
            self._connect_primary(product)
        else:
            self._connect_secondary(product)

    def _connect_primary(self, product):
        self.stream.write(scep_connect(self.machine_id, self.peer_id, 2048, can_respond=True, product=product))
        pdu = self.stream.read_pdu()
        if len(pdu) < 22 or pdu[:3] != b'\x00\x11\x01':
            raise LinkLost('IrTran-P SCEP connection was not accepted (%s)' % pdu.hex())
        self.peer_id = pdu[14:22]                         # Cack: CFLG, PrimaryID (ours echoed), SecondaryID
        self.max_pdu = parse_scep_negotiation_info(pdu[22:]).get('max_pdu', 512)

    def _connect_secondary(self, product):
        pdu = self.stream.read_pdu()
        if len(pdu) < 28 or pdu[:2] != b'\x00\x10':
            raise LinkLost('expected an IrTran-P SCEP connection request')
        self.peer_id = pdu[16:24]                         # Con: CFLG, SecondaryID, PrimaryID (the requester's)
        self.max_pdu = parse_scep_negotiation_info(pdu[24:-4]).get('max_pdu', 512)
        self.stream.write(scep_cack(self.peer_id, self.machine_id, 2048, product=product))

    def send_command(self, user_data, dst_pid=IRTRANP_BFTP_PID, src_pid=IRTRANP_REQUESTER_PID):
        cmd = self.cmd_id
        self.cmd_id = (self.cmd_id + 1) & 0xffff or 1
        header = scep_command_header(PDU_REQ, len(user_data), self.peer_id, self.machine_id, dst_pid, src_pid, cmd)
        for pdu in scep_command_pdus(header, user_data, self.max_pdu):
            self.stream.write(pdu)
        rheader, rdata = self.recv_command()
        if struct.unpack('>H', rheader[26:28])[0] != cmd:
            raise LinkLost('SCEP command ID mismatch')
        if rheader[1] & 0xc0 != PDU_ACK:
            err = ''
            try:
                err = ' ERRCODE %s' % ''.join('%02x' % b for b in parse_bftp_attributes(rdata)[0].value)
            except (ProtocolError, IndexError):
                err = ' ' + rdata.hex()
            raise LinkLost('IrTran-P command refused (PduType %02x)%s' % (rheader[1], err))
        return rdata

    def recv_command(self):
        """(28-byte command header, user data) of the next command or result, reassembled from its segments."""
        pdu = self.stream.read_pdu()
        if pdu[:2] == b'\x00\x30':
            raise LinkLost('peer disconnected the SCEP session')
        try:
            flag, seq, rest, data = parse_scep_data_pdu(pdu)
            chunks = [data]
            if flag == 0x41:
                want = 1
                while True:
                    f, s, r, d = parse_scep_data_pdu(self.stream.read_pdu())
                    if f not in (0x01, 0x81) or s != want:
                        raise LinkLost('out-of-order SCEP segment')
                    chunks.append(d)
                    want += 1
                    if f == 0x81:
                        break
            elif flag != 0xc1:
                raise LinkLost('SCEP segment without its first PDU')
        except ProtocolError as e:
            raise LinkLost(str(e))
        payload = b''.join(chunks)
        if len(payload) < 28 or payload[0] != SCEP_HEAD:
            raise LinkLost('short or bad SCEP command header')
        return payload[:28], payload[28:]

    def send_reply(self, request_header, user_data=b'', error=None):
        if error is not None:
            user_data = bftp_attributes((BftpAttribute(b'ERR0', 0, struct.pack('>H', error)),))
        h = scep_command_header(PDU_NACK if error is not None else PDU_ACK, len(user_data),
                                request_header[14:22], request_header[6:14],       # swapped: to the requester
                                struct.unpack('>H', request_header[24:26])[0],
                                struct.unpack('>H', request_header[22:24])[0],
                                struct.unpack('>H', request_header[26:28])[0])
        for pdu in scep_command_pdus(h, user_data, self.max_pdu):
            self.stream.write(pdu)

    def disconnect(self):
        self.stream.write(scep_disconnect(1))


def _irtranp_ias(lmp):
    lmp.ias[(b'IrDA:IrCOMM', b'IrDA:TinyTP:LsapSel')] = IRCOMM_LSAP
    lmp.ias[(b'IrDA:IrCOMM', b'Parameters')] = bytearray(ircomm_ias_parameters())     # octet sequence


# ---------------------------------------------------------------- UPF (Uni Picture Format, IrTran-P 1.0 appendix)

UPF_SIZE = (640, 480)                 # VGA: what the 9210 accepts (its RIMG answer: tag 02, 0280 x 01E0)
UPF_INDEX = (80, 60)


def _upf_date(t=None):
    """8 bytes: time difference (1), year (2), month, day, hour, minute, second."""
    t = time.localtime(t)
    return bytes((0,)) + struct.pack('>H', t.tm_year) + bytes((t.tm_mon, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec))


def _upf_jpeg(img, size, quality):
    import io
    out = io.BytesIO()
    img.save(out, 'JPEG', quality=quality, subsampling=2, optimize=False)    # baseline, 4:2:0, the standard tables
    return out.getvalue()


def make_upf(data):
    """A UPF file (header 384 bytes, index image, image) from any picture Pillow reads; UPF input is kept.
    The 9210 takes the entry table at 0xF0 (start, size per entry, 36 bytes each, starts counted from 0x180) and the
    image size at entry + 10 [V irtranp.dll 0x5085AED8]; the other header fields are from the spec's field list, in
    its order, and not checked by the phone [I]."""
    if data[:8] == b'SSS V100':
        return data
    try:
        from PIL import Image, ImageOps
        import io
        img = ImageOps.exif_transpose(Image.open(io.BytesIO(data))).convert('RGB')
    except ImportError:
        raise ProtocolError('IrTran-P needs UPF pictures: install Pillow to convert, or pass a .upf file')
    except Exception as e:
        raise ProtocolError('cannot read the picture: %s' % e)
    main = _upf_jpeg(ImageOps.fit(img, UPF_SIZE), UPF_SIZE, 85)
    thumb = Image.new('RGB', (80, 64))                    # 80 x 64 with 80 x 60 of picture, the rest dummy lines
    thumb.paste(ImageOps.fit(img, UPF_INDEX), (0, 0))
    idx = _upf_jpeg(thumb, (80, 64), 80)

    def pad(b):
        return b + b'\0' * (-len(b) % 4)
    idx, main = pad(idx), pad(main)
    hdr = bytearray(0x180)
    hdr[0:8], hdr[8:16] = b'SSS V100', b'UPF V100'
    hdr[16:20] = struct.pack('>HH', 0x0100, 0x0100)       # file ID, file version
    hdr[20:28] = hdr[28:36] = _upf_date()                 # making date, editing date
    hdr[36:44] = b'\xff' * 8                              # maker / model codes: not defined
    hdr[44] = 2                                           # data entries [I: offset unknown]
    # index image entry: start, size, type 11h, reserve, then 26 info bytes: size 80 x 64, 4:2:0, ..., real data
    # at (0, 0) of 80 x 60, JPEG
    info = struct.pack('>HHBBBBBBBHHHHB', 80, 64, 0, 0, 0xff, 0xff, 0xff, 1, 0, 0, 0, 80, 60, 0)
    hdr[0xf0:0xf0 + 36] = struct.pack('>IIBB', 0, len(idx), 0x11, 0) + info.ljust(26, b'\0')
    info = struct.pack('>HHBBBBBBBHHHHB', UPF_SIZE[0], UPF_SIZE[1], 0, 0, 0, 0xff, 0xff, 0xff, 0, 0, 0, UPF_SIZE[0],
                       UPF_SIZE[1], 0)
    hdr[0x114:0x114 + 36] = struct.pack('>IIBB', len(idx), len(main), 0x10, 0) + info.ljust(26, b'\0')
    for k in (0x138, 0x15c):                              # no sub data
        hdr[k:k + 8] = b'\xff\xff\xff\xff\0\0\0\0'
    return bytes(hdr) + idx + main


def send_irtranp_files(a, link):
    items = []
    for i, path in enumerate(a.files):
        with open(path, 'rb') as fh:
            data = fh.read()
        name = a.name[i] if i < len(a.name) else os.path.basename(path)
        try:
            data = make_upf(data)                         # IrTran-P carries UPF files (spec 4)
        except ProtocolError as e:
            log('%s: %s' % (path, e))
            return 1
        items.append((os.path.splitext(name)[0] + '.upf', data))
    lap = IrLap(link, slots=a.slots, ftimer=a.ftimer)
    wait = 120 if a.wait is None else a.wait
    lap.flush()
    log('looking for an IrTran-P receiver...')
    dev = lap.discover(wait, a.nick.encode('latin-1'))
    if not dev:
        log('no device answered in %g s' % wait)
        return 2
    daddr, nick = dev
    log('found "%s"' % nick)
    try:
        lap.connect(daddr)
        lmp = IrLmp(lap, a.nick.encode('latin-1'))
        lsap = lmp.ias_lsap(b'IrDA:IrCOMM', b'IrDA:TinyTP:LsapSel', a.timeout)
        if lsap is None:
            raise LinkLost('peer has no IrCOMM service in IAS')
        ttp = TinyTp(lmp, 0x13, lsap, a.timeout, preserve_sdus=True)
        stream = IrCommStream(ttp, a.timeout)
        scep = ScepEndpoint(stream, True, a.timeout)
        # Query the receiver's still-image capability before putting files.
        query = bftp_query_request('RIMG')
        try:
            result = scep.send_command(query)
            log('receiver RIMG capability response: %d bytes: %s' % (len(result), result.hex()), 1)
        except LinkLost as e:
            log('receiver did not complete RIMG query: %s' % e, 1)
        for name, data in items:
            safe = ''.join(c for c in os.path.basename(name) if c.isascii() and (c.isalnum() or c in '._'))
            base, ext = os.path.splitext(safe)
            fil0 = (base[:8] + ext[:4]).upper()
            if not base:
                fil0 = 'IMAGE.BIN'
            elif '.' not in fil0:
                fil0 += '.BIN'
            long_name = os.path.basename(name)
            if any(ord(c) > 255 for c in long_name):
                long_name = None
            request = bftp_put_request(fil0, data, long_name=long_name)
            result = scep.send_command(request)
            log('IrTran-P put %s: %d response bytes' % (name, len(result)))
        scep.disconnect()
        try:
            lmp.disconnect(0x13, lsap)
        except LinkLost:
            pass
    except (LinkLost, ProtocolError) as e:
        log('IrTran-P send failed: %s' % e)
        return 1
    finally:
        try:
            lap.disconnect()
        except (LinkLost, OSError):
            pass
    return 0


def _save_irtranp_file(out_dir, attrs):
    values = {a.name: a for a in attrs}
    body = values.get(b'BDY0')
    if body is None:
        raise ProtocolError('bFTP Put request has no BDY0 body')
    raw_name = values.get(b'LFL0') or values.get(b'FIL0')
    name = raw_name.value.decode('latin-1', 'replace') if raw_name else 'image.bin'
    name = os.path.basename(name.replace('\\', '/')).strip().lstrip('.')
    name = ''.join(c for c in name if c >= ' ' and c not in '<>:"|?*') or 'image.bin'
    base, ext = os.path.splitext(name)
    path, n = os.path.join(out_dir, name), 1
    while os.path.exists(path):
        path = os.path.join(out_dir, '%s-%d%s' % (base, n, ext))
        n += 1
    with open(path, 'wb') as fh:
        fh.write(body.value)
    return path, len(body.value)


def receive_irtranp_session(lap, nickname, out_dir, timeout):
    lmp = IrLmp(lap, nickname)
    _irtranp_ias(lmp)
    ttps = []
    saved = []

    def accept(theirs, udata):
        t = TinyTp(lmp, IRCOMM_LSAP, theirs, accept=udata, preserve_sdus=True)
        ttps.append(t)
        return t

    lmp.listeners[IRCOMM_LSAP] = accept
    end = time.monotonic() + 3600
    try:
        while time.monotonic() < end:
            for t in list(ttps):
                if t.closed:
                    continue
                stream = getattr(t, '_ircomm_stream', None)
                if not t.rx_sdus and (stream is None or not stream.rx):
                    continue
                if stream is None:
                    stream = t._ircomm_stream = IrCommStream(t, timeout)
                    # Server side: receive the SCEP Con PDU, accept it, then process commands.
                    try:
                        t._scep = ScepEndpoint(stream, False, timeout)
                    except Disconnected:
                        raise
                    except (LinkLost, ProtocolError) as e:
                        log('IrTran-P SCEP connection failed: %s' % e)
                        t.closed = True
                        continue
                try:
                    # Pump one PDU when bytes are available; SCEP's stream reader handles SDU boundaries.
                    header, user_data = t._scep.recv_command()
                except Disconnected:
                    raise
                except LinkLost as e:
                    log('IrTran-P peer/session ended: %s' % e, 2)
                    t.closed = True
                    continue
                try:
                    attrs = parse_bftp_attributes(user_data)
                    amap = {x.name: x for x in attrs}
                    if b'CMD0' in amap and b'WHT0' in amap:
                        category = amap[b'WHT0'].value.decode('ascii', 'replace')
                        # Minimal receiver capability response: no format conversion is claimed.
                        # RIMG: VGA original/accepted size, 4:2:0 sampling, unrestricted file size.
                        body = (b'\x01\x02\x80\x01\xe0' + b'\x02\x01\x02\x80\x01\xe0' +
                                b'\x03\xc4\x20' + b'\x04\x01\xc4\x20' + b'\x05\xff\xff\xff\xff')
                        reply = bftp_query_reply(body if category == 'RIMG' else b'')
                        t._scep.send_reply(header, reply)
                    elif b'FIL0' in amap and b'BDY0' in amap:
                        path, size = _save_irtranp_file(out_dir, attrs)
                        saved.append(path)
                        log('received IrTran-P file (%d bytes) -> %s' % (size, path))
                        stored = os.path.basename(path).encode('ascii', 'replace')[:31]
                        reply = bftp_attributes((BftpAttribute(b'RPL0', 1, stored),))
                        t._scep.send_reply(header, reply)
                    else:
                        t._scep.send_reply(header, error=0x0011)
                except (ProtocolError, OSError) as e:
                    log('IrTran-P request rejected: %s' % e)
                    t._scep.send_reply(header, error=0x0001)
            lmp.pump()
    except Disconnected:
        pass
    return saved


def receive_irtranp_files(a, link):
    os.makedirs(a.out, exist_ok=True)
    nick = a.nick.encode('latin-1')
    end = None if a.wait is None else time.monotonic() + a.wait
    total, prev = [], None
    log('waiting for an IrTran-P sender; received pictures go to %s' % a.out)
    while True:
        lap = IrLap(link, ftimer=a.ftimer, link_timeout=a.timeout)
        if prev is not None:
            lap.pending, lap.rd, lap.saddr = prev.pending, prev.rd, prev.saddr
        deadline = end if end is not None else time.monotonic() + 3600
        dev = lap.listen(deadline, nick)
        if not dev:
            if end is not None:
                break
            continue
        daddr, pnick = dev
        log('"%s" connected' % pnick, 1)
        try:
            total += receive_irtranp_session(lap, nick, a.out, a.timeout)
        except LinkLost as e:
            log('IrTran-P link lost: %s' % e)
        if a.once:
            break
        prev = lap
    log('%d IrTran-P file(s) received' % len(total))
    return 0 if total or not a.once else 1

# ---------------------------------------------------------------- IrLPT printer (a phone's Print, Infrared)

IRLPT_LSAP = 0x02


class RawPrintJob:
    """One IrLPT connection: the printer data is a raw byte stream straight in IrLMP data frames (no TinyTP, no
    framing), ending with the connection. It is saved unchanged; a PNG is made only when it is itself an image."""

    IDLE = 2.0                  # the phone (9500) keeps the connection open after a job: a job that has ended (a form
                                # feed, or PJL's UEL after a PCL job) is saved after this many quiet seconds
    LONG_IDLE = 30.0            # a job without such an end: the HP driver pauses for seconds while it renders
    ENDS = (b'\x0c', b'\x1b%-12345X')

    def __init__(self, out_dir):
        self.out_dir = out_dir
        self.buf = bytearray()
        self.closed = False
        self.last = time.monotonic()
        self.jobs = []              # every file this connection produced

    def data(self, d):
        if not self.closed:
            self.buf.extend(d)
            self.last = time.monotonic()

    def idle(self):
        if not self.buf:
            return False
        quiet = time.monotonic() - self.last
        return quiet > self.LONG_IDLE or (quiet > self.IDLE and bytes(self.buf[-16:]).endswith(self.ENDS))

    def finish(self):
        """Save what has arrived as a job (a connection that carries several jobs saves each one): the raw bytes as
        .pcl (PCL), .ps (PostScript: the 9000's and 9110's GEOS driver) or .prn (other printer languages), what the
        page says as .txt, and the page as .png (HP raster, or PostScript through Ghostscript)."""
        payload, self.buf = bytes(self.buf), bytearray()
        if not payload:
            return
        kind = job_kind(payload)
        stamp = datetime.now().strftime('%Y%m%d-%H%M%S')
        base, n = os.path.join(self.out_dir, 'print-%s' % stamp), 1
        while any(os.path.exists(base + e) for e in ('.pcl', '.ps', '.prn', '.txt', '.png')):
            base, n = os.path.join(self.out_dir, 'print-%s-%d' % (stamp, n)), n + 1
        raw = base + {'pcl': '.pcl', 'ps': '.ps'}.get(kind, '.prn')
        with open(raw, 'wb') as fh:
            fh.write(payload)
        self.jobs.append(raw)
        log('saved the print job (%d bytes) -> %s' % (len(payload), raw))
        try:
            text = {'pcl': pcl_text, 'ps': ps_text}.get(kind, escp_text)(payload)
            if text.strip():
                with open(base + '.txt', 'w') as fh:
                    fh.write(text)
                log('its text -> %s' % (base + '.txt'))
            if kind == 'pcl' and b'\x1b*b' in payload:
                pcl_to_png(payload, base + '.png')
                log('rendered -> %s' % (base + '.png'))
            elif kind == 'ps':
                if ps_to_png(raw, base + '.png'):
                    log('rendered -> %s' % (base + '.png'))
                else:
                    log('rendering PostScript needs Ghostscript (gs): the .ps is kept')
        except ImportError:
            log('rendering the job needs Pillow: the %s is kept' % os.path.splitext(raw)[1])
        except (ValueError, IndexError, OSError, OverflowError, TimeoutExpired) as e:
            log('cannot render the job (%s): the %s is kept' % (e, os.path.splitext(raw)[1]))


def job_kind(payload):
    """'pcl', 'ps' or 'other' (ESC/P, IBM mode ...): by the job's first bytes, or PJL's ENTER LANGUAGE."""
    head = payload.lstrip(b'\0\x04')
    pjl = payload[:20000]
    if head.startswith(b'%!') or b'ENTER LANGUAGE=POSTSCRIPT' in pjl.upper():
        return 'ps'
    if head[:2] == b'\x1bE' or b'\x1b%-12345X' in pjl:
        return 'pcl'
    return 'other'


class _Page:
    """Text placed by line and column; a printed space does not erase what is under it (overprinting)."""
    def __init__(self):
        self.lines, self.y, self.x = [[]], 0, 0

    def put(self, ch):
        line = self.lines[self.y]
        line.extend(' ' * (self.x + 1 - len(line)))
        if ch != ' ' or line[self.x] == ' ':
            line[self.x] = ch
        self.x += 1

    def newline(self, n=1):
        self.y, self.x = self.y + n, 0
        self.lines.extend([] for _ in range(self.y + 1 - len(self.lines)))

    def text(self):
        return '\n'.join(''.join(l).rstrip() for l in self.lines).strip('\n') + '\n'


def _pcl_length(value, remaining):
    # A negative W parameter can move the parser back onto the same command.
    n = float(value or 0)
    if not n.is_integer() or not 0 <= n <= remaining:
        raise ValueError('invalid PCL data length')
    return int(n)


def pcl_text(job):
    """The text of a PCL job (the 9210's and 9500's PCL drivers): escape sequences skipped (with the data of the
    ones that carry bytes), a line per vertical position (*p<y>Y), form feed = a new page."""
    import re
    esc = re.compile(rb'\x1b(?:([!-/])([`-~]?)((?:[-+]?[0-9.]*[`-~])*[-+]?[0-9.]*[@-^])|[0-~])')   # ESC ( 0N: no group
    page, i, y = _Page(), 0, None
    while i < len(job):
        b = job[i]
        if b == 0x1b:
            m = esc.match(job, i)
            if not m:
                i += 1
                continue
            i = m.end()
            if m.group(1):
                for v, t in re.findall(rb'([-+]?[0-9.]*)([@-~])', m.group(3)):
                    t = t.upper()
                    if t == b'W':                    # binary data follows (fonts, raster rows, ...)
                        i += _pcl_length(v, len(job) - i)
                    elif m.group(1) + m.group(2) == b'*p' and t == b'Y':
                        if y is not None and float(v or 0) > y:
                            page.newline()
                        y = float(v or 0)
            continue
        if job.startswith(b'@PJL', i):                # PJL lines after a UEL
            i = job.find(b'\n', i) + 1 or len(job)
            continue
        if b in (0x0a, 0x0b):
            page.newline()
        elif b == 0x0d:
            page.x = 0
        elif b == 0x0c:
            page.newline(2)
            y = None
        elif 0x20 <= b < 0x7f or b >= 0xa0:
            page.put(bytes([b]).decode('latin-1'))
        i += 1
    return page.text()


# Parameter bytes of the ESC/P (Epson) and IBM-mode (Canon BJ) commands the phones' drivers send; ESC [ c nL nH
# carries nL + 256 nH bytes. Unknown commands take none.
_ESCP_ARGS = {**dict.fromkeys(b'xRlQN+3AkpwWJjIS!-atrqsUe/i%&', 1), **dict.fromkeys(b'\\$dX*', 2)}


def escp_text(job):
    """The text of an ESC/P or IBM-mode job: commands skipped, ESC J / LF / VT = a new line, CR = column 0."""
    page, i = _Page(), 0
    while i < len(job):
        b = job[i]
        if b == 0x1b and i + 1 < len(job):
            c, i = job[i + 1], i + 2
            if c == ord('['):                         # ESC [ c nL nH data
                i += 3 + (job[i + 1] | job[i + 2] << 8 if i + 2 < len(job) else 0)
            elif c == ord('C'):                       # page length: ESC C n, or ESC C NUL n
                i += 2 if i < len(job) and job[i] == 0 else 1
            elif c == ord('J'):
                if i < len(job) and job[i]:
                    page.newline()
                i += 1
            elif c == ord('*') and i + 2 < len(job):  # bit image: ESC * m nL nH, then nL + 256 nH columns of
                m = job[i]                            # 1 (8-pin modes), 3 (24-pin: 32..40) or 6 (48-dot) bytes
                i += 3 + (job[i + 1] | job[i + 2] << 8) * (3 if 32 <= m <= 40 else 6 if m >= 64 else 1)
            else:
                i += _ESCP_ARGS.get(c, 0)
            continue
        if b in (0x0a, 0x0b):
            page.newline()
        elif b == 0x0d:
            page.x = 0
        elif b == 0x0c:
            page.newline(2)
        elif 0x20 <= b < 0x7f or b >= 0xa0:
            page.put(bytes([b]).decode('latin-1'))
        i += 1
    return page.text()


# HP PCL3 raster, as the 9500's HP driver sends it [V: a job, 2026-12-02]: 11000 NULs, UEL, @PJL ENTER LANGUAGE=PCL3,
# 600 dpi, *r4800S (width), *v6W = 24-bit RGB by pixel, *g12W raster configuration, then per row *p<y>Y and
# *b<n>W with the row in compression method 10 (a 0-byte row repeats the one above), *b<n>Y skips rows.
WHITE = 0xFFFFFF


def _mode10_color(data, i, above):
    """A new pixel: 2 bytes 1rrrrrgggggbbbbb = signed deltas to the pixel above (blue in steps of 2), or 3 bytes
    0rrrrrrr rggggggg gbbbbbbb = the colour with blue's lowest bit dropped."""
    if data[i] & 0x80:
        v = data[i] << 8 | data[i + 1]
        d = [((v >> s) & 31) - (32 if (v >> s) & 16 else 0) for s in (10, 5, 0)]
        r, g, b = (above >> 16) + d[0], (above >> 8 & 255) + d[1], (above & 255) + 2 * d[2]
        return (r & 255) << 16 | (g & 255) << 8 | b & 255, i + 2
    v = data[i] << 16 | data[i + 1] << 8 | data[i + 2]
    return (v >> 15 & 255) << 16 | (v >> 7 & 255) << 8 | (v & 127) << 1, i + 3


def _mode10_count(data, i, n, full):
    """A count at its field's maximum continues in the next bytes, added up until one is not 255."""
    if n == full:
        while True:
            n, i = n + data[i], i + 1
            if data[i - 1] != 255:
                break
    return n, i


def mode10_row(data, seed):
    """One row in compression method 10. Each command byte: bit 7 run (else literal pixels), bits 6-5 the first
    pixel's source (new colour, west, north-east, the last new colour), bits 4-3 pixels kept from the row above
    (3: more bytes), bits 2-0 the count (run: + 2, literal: + 1; 7: more bytes, after the first pixel) [V data]."""
    width, row, x, i, cache = len(seed), list(seed), 0, 0, WHITE
    while i < len(data) and x < width:
        c = data[i]
        keep, i = _mode10_count(data, i + 1, c >> 3 & 3, 3)
        x += keep
        if x >= width:
            break
        src = c >> 5 & 3
        if src == 0:
            p, i = _mode10_color(data, i, seed[x])
            cache = p
        else:
            p = (row[x - 1] if x else WHITE) if src == 1 else (seed[x + 1] if x + 1 < width else WHITE) if src == 2 \
                else cache
        count, i = _mode10_count(data, i, c & 7, 7)
        if c & 0x80:
            row[x:x + count + 2] = [p] * min(count + 2, width - x)
            x += count + 2
            continue
        row[x] = p
        x += 1
        for _ in range(count):
            if i >= len(data) or x >= width:
                break
            p, i = _mode10_color(data, i, seed[x])
            cache, row[x], x = p, p, x + 1
    return row[:width]


def pcl_to_png(job, path):
    """An HP raster job to a PNG: 24-bit colour (*v6W, the 9500's PCL3, compression method 10) or monochrome."""
    if b'\x1b*v6W' in job:
        return pcl_rgb_to_png(job, path)
    return pcl_mono_to_png(job, path)


def pcl_rgb_to_png(job, path):
    import re
    from PIL import Image
    width, y, seed, rows, i = 4800, 0, None, {}, 0
    cmd = re.compile(rb'\x1b([*&][a-z])(-?\d*)([A-Za-z])')
    while (i := job.find(b'\x1b', i)) >= 0:
        m = cmd.match(job, i)
        if not m:
            i += 1
            continue
        grp, n, t = m.group(1), int(m.group(2) or 0), m.group(3)
        i = m.end()
        if grp == b'*r' and t == b'S':
            width = n
        elif grp == b'*p' and t == b'Y':
            y = n
        elif grp == b'*b' and t == b'Y':
            y, seed = y + n, None
        elif grp == b'*b' and t == b'W':
            n = _pcl_length(n, len(job) - i)
            seed = seed or [WHITE] * width
            rows[y] = seed = mode10_row(job[i:i + n], seed) if n else seed
            i, y = i + n, y + 1
    if not rows:
        raise ValueError('no raster rows')
    y0 = min(rows)
    img = Image.new('RGB', (width, max(rows) - y0 + 1), 'white')
    for y, row in rows.items():
        img.paste(Image.frombytes('RGB', (width, 1), b''.join(p.to_bytes(3, 'big') for p in row)), (0, y - y0))
    box = Image.eval(img, lambda v: 255 - v).getbbox()
    (img.crop(box) if box else img).save(path)


def ps_text(job):
    """The text of a PostScript job: Ghostscript's txtwrite device when gs is there, else the strings the page shows
    (the parenthesised ones between %%Page: and the trailer; GEOS's driver passes each run of text as one)."""
    import shutil, subprocess, tempfile
    if shutil.which('gs'):
        with tempfile.NamedTemporaryFile(suffix='.ps') as f:
            f.write(job)
            f.flush()
            r = subprocess.run(['gs', '-q', '-dSAFER', '-dBATCH', '-dNOPAUSE', '-sDEVICE=txtwrite', '-sOutputFile=-',
                                f.name], capture_output=True, timeout=30)
        if r.returncode == 0:
            return '\n'.join(l.strip() for l in r.stdout.decode('latin-1').splitlines()).strip('\n') + '\n'
    import re
    page = job[job.find(b'%%Page:'):] if b'%%Page:' in job else job
    page = page[:page.find(b'%%Trailer')] if b'%%Trailer' in page else page
    strings = re.findall(rb'\(((?:[^()\\]|\\.)*)\)', page)
    return '\n'.join(re.sub(rb'\\(.)', rb'\1', s).decode('latin-1') for s in strings) + '\n'


def ps_to_png(src, path, dpi=150):
    """Render a PostScript job's first page with Ghostscript, cropped to what is printed. False: no gs."""
    import shutil, subprocess
    if not shutil.which('gs'):
        return False
    r = subprocess.run(['gs', '-q', '-dSAFER', '-dBATCH', '-dNOPAUSE', '-dFirstPage=1', '-dLastPage=1',
                        '-sDEVICE=png16m', '-r%d' % dpi, '-sOutputFile=%s' % path, src], capture_output=True, timeout=30)
    if r.returncode or not os.path.exists(path):
        raise ValueError('gs failed: %s' % r.stderr.decode(errors='replace').strip()[:200])
    from PIL import Image, ImageOps
    img = Image.open(path).convert('RGB')
    box = ImageOps.invert(img.convert('L')).getbbox()
    (img.crop(box) if box else img).save(path)
    return True


def pcl_commands(job):
    """The PCL escape sequences of a job: (group, value, letter, data) for each parameter of a parameterised command
    (ESC * b 16 W = ('*b', '16', 'W', the 16 bytes); combined ones like ESC & l 1 o 0 L give one entry each)."""
    import re
    param = re.compile(rb'([-+]?[0-9.]*)([@-~])')
    i = 0
    while (i := job.find(b'\x1b', i)) >= 0 and i + 2 < len(job):
        c = job[i + 1]
        if not 0x21 <= c <= 0x2f or not 0x60 <= job[i + 2] <= 0x7e:
            i += 2
            continue
        grp, i = job[i + 1:i + 3].decode('latin-1'), i + 3
        while i < len(job):
            m = param.match(job, i)
            if not m:
                break
            v, t, i = m.group(1).decode(), m.group(2).decode('latin-1'), m.end()
            data = b''
            if t in 'Ww':
                n = _pcl_length(v, len(job) - i)
                data, i = job[i:i + n], i + n
            yield grp, v, t.upper(), data
            if t.isupper():
                break


def pcl_rle_row(data, method, seed):
    """One monochrome raster row: method 0 unencoded, 1 run-length, 2 TIFF PackBits, 3 delta row (from seed)."""
    if method == 0:
        return bytes(data)
    out, i = bytearray(), 0
    if method == 1:
        while i + 1 < len(data):
            out += bytes([data[i + 1]]) * (data[i] + 1)
            i += 2
    elif method == 2:
        while i < len(data):
            c = data[i] - 256 if data[i] > 127 else data[i]
            if c >= 0:
                out += data[i + 1:i + 2 + c]
                i += 2 + c
            elif c > -128:
                out += bytes([data[i + 1]]) * (1 - c)
                i += 2
            else:
                i += 1
    elif method == 3:
        out, x = bytearray(seed), 0
        while i < len(data):
            n, off = (data[i] >> 5) + 1, data[i] & 31
            i += 1
            if off == 31:
                while i < len(data):
                    off, i = off + data[i], i + 1
                    if data[i - 1] != 255:
                        break
            x += off
            out[len(out):] = bytes(max(0, x + n - len(out)))
            out[x:x + n] = data[i:i + n]
            i, x = i + n, x + n
    else:
        raise ValueError('raster compression method %d' % method)
    return bytes(out)


def pcl_mono_to_png(job, path):
    """Monochrome HP raster (the 9000's and 9110's GEOS PCL driver: 300 dpi, a *r1A ... *b<n>W ... *rB block per
    row placed with *p<y>Y *p<x>X) to a PNG, cropped to what is printed."""
    from PIL import Image
    units, res, method = 300, 300, 0
    cx = cy = 0.0
    rows = []                           # (x dot, y dot, bytes), 1 = black, most significant bit leftmost
    rx = ry = 0
    seed = b''
    for grp, v, t, data in pcl_commands(job):
        n = float(v or 0)
        rel = v[:1] in ('+', '-')
        if grp == '&u' and t == 'D':
            units = n or 300
        elif grp == '*t' and t == 'R':
            res = n or 300
        elif grp == '*p' and t in 'XY':
            if t == 'X':
                cx = cx + n if rel else n
            else:
                cy = cy + n if rel else n
        elif grp == '*r' and t == 'A':
            rx = round(cx * res / units) if n == 1 else 0
            ry, seed = round(cy * res / units), b''
        elif grp == '*b' and t == 'M':
            method = int(n)
        elif grp == '*b' and t == 'Y':
            ry += int(n)
            seed = b''
        elif grp == '*b' and t == 'W':
            seed = pcl_rle_row(data, method, seed)
            rows.append((rx, ry, seed))
            ry += 1
        elif grp == '*r' and t in 'BC':
            cy += (ry - round(cy * res / units)) * units / res
    rows = [r for r in rows if any(r[2])]
    if not rows:
        raise ValueError('no raster rows')
    x0, y0 = min(r[0] for r in rows), min(r[1] for r in rows)
    w = max(r[0] + 8 * len(r[2]) for r in rows) - x0
    h = max(r[1] for r in rows) - y0 + 1
    img = Image.new('1', (w, h), 1)
    for x, y, b in rows:
        img.paste(Image.frombytes('1', (8 * len(b), 1), bytes(255 - c for c in b)), (x - x0, y - y0))
    box = Image.eval(img.convert('L'), lambda p: 255 - p).getbbox()
    (img.crop(box) if box else img).save(path)


def irlpt_listener(lmp, out_dir, jobs):
    """The IrLMP listener of the printer LSAP: confirms the connection (no TinyTP: just LM-Connect confirm) and
    returns the job that takes its data."""
    def accept(theirs, udata):
        job = RawPrintJob(out_dir)
        jobs.append(job)
        lmp.send(theirs, IRLPT_LSAP, bytes([LM_CONNECT_CNF, 0]), ctl=True)
        log('IrLPT connection from LSAP %d' % theirs, 1)
        return job
    return accept


def receive_printer_session(lap, nickname, out_dir):
    """Serve one IrLAP connection from a phone printing: IAS class IrLPT, then its LM-Connect to that LSAP (answered
    with an LM-Connect confirmation, or the phone says "Printer not responding"). Returns the jobs saved."""
    lmp = IrLmp(lap, nickname)
    lmp.ias[(b'IrLPT', b'IrDA:IrLMP:LsapSel')] = IRLPT_LSAP
    jobs = []
    lmp.listeners[IRLPT_LSAP] = irlpt_listener(lmp, out_dir, jobs)

    def save_idle_jobs():
        for job in jobs:
            if job.idle():
                job.finish()
    lap.on_wait = save_idle_jobs     # the 9500 stops polling after a job: the save must not wait for its next poll
    try:
        while True:
            lmp.pump()
            save_idle_jobs()
    except Disconnected:
        pass
    finally:
        for job in jobs:
            job.finish()
    return [p for j in jobs for p in j.jobs]


def receive_printer_files(a, link):
    os.makedirs(a.out, exist_ok=True)
    nick = a.nick.encode('latin-1')
    end = None if a.wait is None else time.monotonic() + a.wait
    total, prev = [], None
    log('waiting for a phone to print to "%s" (Print, Connection type: Infrared); jobs go to %s' % (a.nick, a.out))
    while True:
        lap = IrLap(link, ftimer=a.ftimer, link_timeout=a.timeout)
        if prev is not None:
            lap.pending, lap.rd, lap.saddr = prev.pending, prev.rd, prev.saddr
        dev = lap.listen(end if end is not None else time.monotonic() + 3600, nick)
        if not dev:
            if end is not None:
                break
            continue
        log('"%s" connected' % dev[1], 1)
        try:
            total += receive_printer_session(lap, nick, a.out)
        except LinkLost as e:
            log('printer link lost: %s' % e)
        if a.once:
            break
        prev = lap
    log('%d print job(s) received' % len(total))
    return 0 if total or not a.once else 1


# ---------------------------------------------------------------- Nokia 9000/9110 PC link (--protocol rfsd)
#
# What the 9110 (GEOS 3.0, uk608) speaks after System, Infrared activation, Activate [V: captured from the phone,
# 2026-12-04, and read in its code in RAM]. It is not the Geoworks RFSD RPC (rfsd.geo: FSFunction calls in SLIP-like
# packets on socket SID_RFSD): no rfsd geode is loaded, and the bytes are a remote DOS-style shell instead. The
# phone is IrLAP primary: it discovers us, reads IAS IrDA:IrCOMM, connects to IrCOMM (cooked, 9-wire service type in
# its control channel) and then talks a byte stream:
#
#   raw "ESC R B", then everything in DLE frames (0x95 = DLE, doubled inside a frame):
#     data   95 SEQ <data> 95 02 CRCLO CRCHI      SEQ 0/1 alternates per sender; CRC-16/CCITT-FALSE (poly 1021,
#     ack    95 (4+SEQ) CRCLO CRCHI               init FFFF) over SEQ, data, 02 (the ack: over 4+SEQ) [V]
#     status 95 SEQ <data> 95 03 X CRC / 95 03 X CRC   error byte X piggy-backed [I: from the sender code, not seen]
#   stop-and-wait: a sender waits for the ack of each frame (the phone retries 3 times) and ignores data frames
#   that arrive while it waits [V: a frame we sent then was never acked], so we retransmit until acked.
#
#   On top: commands "ESC XY args !" (XF: "ESC XF sub name NUL ..."), each answered by its output, the prompt
#   "<cwd>>", ";" when EB (echoback) is on and "ESC ACK" / "ESC NAK code" when AK (acknowledge) is on [V].
#   The phone's server table [V, RAM]: XF LS CD MD RD RF MV CP EX LL LM AD FS EB AK DD DX RB RK FZ RE BT ND FB FA.
#   Both ends are client and server: right after connecting the phone probes us (EB on, AK on, CD ., AK off,
#   EB off; we answer as a PC at C:\), then waits for our commands.
#
#   XF 04 name NUL     the phone sends the matching files (wildcards work): per file FF name NUL size(4, LE) data
#                      80; then 02 and ESC ACK [V: seen]
#   XF 01 name NUL size(4, LE) data 80   the phone stores a file in its current directory, answers ESC ACK [V]
#   LS pattern !       a DOS-style dir listing (name, size or <DIR>, date, time); ESC NAK when nothing matches [V]
#   CD path ! / CD . ! change / print the current directory (the phone starts in B:\NOKIA) [V]
#   [doubt] The phone never answers our closing EB off (AK off is answered); harmless, the link goes down next.
#   [doubt] XF 04 on a missing or open file stalls the phone after FF (see N9kSession.get).
#   Closing: LM-Disconnect on the IrCOMM LSAP, then RD on the phone's poll; it sends DISC, we UA [V: 2026-12-05].
#   [doubt] Afterwards the phone stays on "Connecting over IR...", silent: the next session needs Cancel (40-60 s)
#   and Activate on the phone (docs/devices/nokia-9110/bring-up.md "Infrared").

N9K_DLE = 0x95
N9K_ESC = b'\x1b'


def n9k_crc(data, crc=0xFFFF):
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def _n9k_stuff(b):
    return bytes(b).replace(b'\x95', b'\x95\x95')


def n9k_data_frame(seq, data):
    return (b'\x95' + bytes([seq]) + _n9k_stuff(data) + b'\x95\x02' +
            _n9k_stuff(n9k_crc(bytes([seq]) + bytes(data) + b'\x02').to_bytes(2, 'little')))


def n9k_ack_frame(seq):
    v = 4 + seq
    return b'\x95' + bytes([v]) + _n9k_stuff(n9k_crc(bytes([v])).to_bytes(2, 'little'))


class N9kFrameParser:
    """Bytes in, events out: ('raw', bytes) outside frames, ('data', seq, payload, status), ('ack', seq),
    ('bad', bytes) for a frame with a wrong CRC (status: None, or the byte after a 95 03 end)."""

    def __init__(self):
        self.buf = bytearray()

    def feed(self, data):
        self.buf += data
        out = []
        while self.buf:
            i = self.buf.find(b'\x95')
            if i:
                n = len(self.buf) if i < 0 else i
                out.append(('raw', bytes(self.buf[:n])))
                del self.buf[:n]
                continue
            ev = self._frame()
            if ev is None:
                break
            out.append(ev)
        return out

    def _unstuff(self, k, n):
        """n bytes from buf[k:], undoing DLE doubling: (bytes, next index) or None when more input is needed."""
        got = bytearray()
        while len(got) < n:
            if k >= len(self.buf):
                return None
            if self.buf[k] == N9K_DLE:
                if k + 1 >= len(self.buf):
                    return None
                k += 1
            got.append(self.buf[k])
            k += 1
        return bytes(got), k

    def _frame(self):
        b = self.buf
        if len(b) < 2:
            return None
        x = b[1]
        if x in (3, 4, 5):                  # ack: 95 4+SEQ CRC; bare status: 95 03 X CRC
            r = self._unstuff(2, 3 if x == 3 else 2)
            if r is None:
                return None
            got, k = r
            raw = bytes(b[:k])
            del b[:k]
            body = bytes([x]) + got[:-2]
            if int.from_bytes(got[-2:], 'little') != n9k_crc(body):
                return ('bad', raw)
            return ('ack', x - 4) if x != 3 else ('data', None, b'', got[0])
        if x not in (0, 1):
            del b[:2]                       # not a frame start
            return ('bad', bytes([N9K_DLE, x]))
        j, data = 2, bytearray()
        while True:                         # data frame: 95 SEQ data 95 02|03 [X] CRC
            if j + 1 >= len(b):
                return None
            if b[j] != N9K_DLE:
                data.append(b[j])
                j += 1
                continue
            end = b[j + 1]
            if end == N9K_DLE:
                data.append(N9K_DLE)
                j += 2
                continue
            if end not in (2, 3):
                del b[:j]
                return ('bad', b'')
            r = self._unstuff(j + 2, 3 if end == 3 else 2)
            if r is None:
                return None
            got, k = r
            raw = bytes(b[:k])
            del b[:k]
            status = got[0] if end == 3 else None
            if int.from_bytes(got[-2:], 'little') != n9k_crc(bytes([x]) + bytes(data) + bytes([end]) + got[:-2]):
                return ('bad', raw)
            return ('data', x, bytes(data), status)


class N9kLink:
    """The phone's DLE link over a cooked IrCOMM TinyTP connection: stop-and-wait both ways."""
    FRAME_MAX = 512                         # the phone's receive buffer holds 1024 data bytes [V: 0x8B4..0xCB4]

    def __init__(self, lmp, ttp, timeout):
        self.lmp, self.ttp, self.timeout = lmp, ttp, timeout
        self.parser = N9kFrameParser()
        self.rx = bytearray()               # the phone's stream, frames delivered in order
        self.raw = bytearray()              # bytes outside frames (ESC R B, a fallback ESC AK off!)
        self.txseq, self.last_rx, self.acked = 0, None, set()
        self.status = None

    def _ircomm(self, data):
        room = max(1, self.ttp.pdu_max - 1)
        for i in range(0, len(data), room):
            self.ttp.queue(ircomm_frame(data[i:i + room]))

    def pump(self):
        if self.ttp.closed:
            raise LinkLost('the phone closed the IrCOMM connection')
        while self.ttp.rx_sdus:
            try:
                _ctl, user = parse_ircomm_frame(self.ttp.rx_sdus.pop(0))
            except ProtocolError as e:
                log('bad IrCOMM frame: %s' % e, 2)
                continue
            for ev in self.parser.feed(user):
                self._event(ev)
        self.ttp.service()
        self.lmp.pump()

    def _event(self, ev):
        kind = ev[0]
        if kind == 'raw':
            self.raw += ev[1]
            log('  phone raw: %r' % ev[1], 3)
        elif kind == 'ack':
            self.acked.add(ev[1])
        elif kind == 'data':
            _, seq, data, status = ev
            self._ircomm(n9k_ack_frame(seq if seq is not None else 0))
            if status is not None:
                self.status = status
            if seq is None or seq != self.last_rx:
                self.last_rx = seq
                self.rx += data
                log('  phone: %r' % data, 3)
        else:
            log('  bad frame from the phone: %s' % ev[1].hex(), 2)

    def send(self, data):
        for i in range(0, len(data), self.FRAME_MAX):
            self._send_frame(bytes(data[i:i + self.FRAME_MAX]))

    def _send_frame(self, chunk):
        seq = self.txseq
        frame = n9k_data_frame(seq, chunk)
        for _ in range(8):
            self.acked.discard(seq)
            self._ircomm(frame)
            end = time.monotonic() + 3
            while time.monotonic() < end:
                self.pump()
                if seq in self.acked:
                    self.txseq ^= 1
                    return
        raise LinkLost('the phone did not acknowledge a frame')

    def wait(self, cond, timeout=None, what='the phone'):
        end = time.monotonic() + (self.timeout if timeout is None else timeout)
        while not cond():
            if time.monotonic() > end:
                raise LinkLost('timed out waiting for %s' % what)
            self.pump()

    def take(self, n, timeout=None):
        self.wait(lambda: len(self.rx) >= n, timeout, '%d bytes' % n)
        out = bytes(self.rx[:n])
        del self.rx[:n]
        return out

    def take_until(self, delim, timeout=None):
        self.wait(lambda: delim in self.rx, timeout, repr(delim))
        k = self.rx.index(delim) + len(delim)
        out = bytes(self.rx[:k])
        del self.rx[:k]
        return out


class N9kSession:
    """Our side of a connected phone: answer its probe as a PC, then run commands on it."""
    PC_CWD = b'C:\\'

    def __init__(self, link):
        self.link = link
        self.echo = self.ak = False         # our server's EB / AK state (the phone's probe sets them)
        self.probed = False
        self.prompt = None

    # -- our server: the phone's probe
    def serve(self):
        """Answer the commands the phone has sent us (whole ones only). Returns True when one was handled."""
        rx = self.link.rx
        while rx and rx[0] in (0x00, 0x0A, 0x0D):
            del rx[0]
        if len(rx) < 3 or rx[:1] != N9K_ESC:
            if rx and rx[:1] != N9K_ESC:
                log('  unexpected from the phone: %r' % bytes(rx), 2)
                rx.clear()
            return False
        op = bytes(rx[1:3])
        if op in (b'RK', b'RB'):            # link reset: no answer [V: the phone's own RK handler]
            del rx[:3]
            return True
        k = rx.find(b'!', 3)
        if k < 0:
            return False
        arg = bytes(rx[3:k])
        del rx[:k + 1]
        log('  phone asks %s %r' % (op.decode('latin-1'), arg), 2)
        out = b''
        if op == b'EB':
            self.echo = arg == b'on'
            if not self.echo:
                self.probed = True
        elif op == b'AK':
            self.ak = arg == b'on'
        elif op == b'CD' and arg == b'.':
            out = self.PC_CWD               # the phone strips the ">;" after it [V: its client code]
        elif op == b'FS':
            out = b'0'                      # free bytes on our "PC" [I: nothing is stored here]
        reply = out + b'>' if out else b'\n\r' + self.PC_CWD + b'>'
        if self.echo:
            reply += b';'
        if self.ak:
            reply += b'\x1bACK' if op in (b'EB', b'AK', b'CD', b'FS') else b'\x1bNAK\x01'
        self.link.send(reply)
        return True

    def wait_probe(self, quiet=4.0):
        """Serve the phone's probe; done when it turns echoback off, or after `quiet` s without a command."""
        last = time.monotonic()
        while not self.probed and time.monotonic() - last < quiet:
            if self.serve():
                last = time.monotonic()
            self.link.pump()
        log('the phone is ready', 1)

    # -- our client
    def reply(self, timeout=None):
        """The rest of a command's answer up to ESC ACK / ESC NAK x (AK on): (ok, text without prompt)."""
        data = bytearray()
        end = time.monotonic() + (self.link.timeout if timeout is None else timeout)
        while True:
            i = self.link.rx.find(b'\x1bACK')
            j = self.link.rx.find(b'\x1bNAK')
            if i >= 0 and (j < 0 or i < j):
                data += self.link.rx[:i]
                del self.link.rx[:i + 4]
                return True, self._text(data)
            if j >= 0 and len(self.link.rx) > j + 4:
                code = self.link.rx[j + 4]
                data += self.link.rx[:j]
                del self.link.rx[:j + 5]
                return False, self._text(data) + ('\n(error %d)' % code)
            if time.monotonic() > end:
                raise LinkLost('timed out waiting for the phone\'s answer')
            self.link.pump()

    def _text(self, data):
        t = bytes(data).decode('cp850', 'replace').replace('\r', '')
        t = t.rstrip(';')
        lines = t.strip('\n').split('\n')
        if lines and lines[-1].endswith('>'):
            self.prompt = lines.pop()[:-1]        # the prompt: the phone's current directory
        return '\n'.join(lines)

    def command(self, op, arg=b'', ack=True):
        self.link.send(N9K_ESC + op + arg + b'!')
        if ack:
            return self.reply()
        self.link.take_until(b';')
        return True, ''

    def start(self):
        self.command(b'EB', b'on', ack=False)
        ok, _ = self.command(b'AK', b'on')
        if not ok:
            raise LinkLost('the phone refused AK on')

    def stop(self):
        """AK off, EB off: the phone's server as its own probe left it. Best effort: the link goes down next."""
        try:
            self.link.send(N9K_ESC + b'AKoff!')
            self.link.take_until(b';', 10)
            self.link.send(N9K_ESC + b'EBoff!')
            self.link.take_until(b'>', 3)
        except LinkLost as e:
            log('closing the session: %s' % e, 2)

    def cwd(self):
        self.prompt = None
        ok, _ = self.command(b'CD', b'.')
        return self.prompt if ok else None

    def put(self, name, data, progress):
        """XF 01: store `data` as `name` in the phone's current directory."""
        self.link.send(N9K_ESC + b'XF\x01' + name.encode('cp850', 'replace') + b'\0' +
                       struct.pack('<I', len(data)))
        for i in range(0, len(data), 1024):
            self.link.send(data[i:i + 1024])
            progress(min(i + 1024, len(data)))
        self.link.send(b'\x80')            # the byte after the data, as the phone sends it [V: seen]; the
                                            # receiver reads and drops it [V: its code]
        return self.reply(timeout=max(self.link.timeout, 60))

    def get(self, pattern, out_dir):
        """XF 04: the phone sends every file matching `pattern`. Returns the paths saved."""
        self.link.send(N9K_ESC + b'XF\x04' + pattern.encode('cp850', 'replace') + b'\0')
        saved = []
        while True:
            self.link.wait(lambda: any(b in self.link.rx for b in (b'\xff', b'\x02', b'\x1b')), None,
                           'the phone\'s file')
            rx = self.link.rx
            k = min(rx.find(c) for c in (b'\xff', b'\x02', b'\x1b') if rx.find(c) >= 0)
            mark = rx[k]
            del rx[:k + (mark != 0x1B)]
            if mark != 0xFF:
                break                                       # 02 = no more files; ESC = an early ACK / NAK
            # FF goes out before the phone opens the file; when that fails its code sends a message and 02
            # instead of the name, but nothing more arrives: a missing name and a file the phone holds open
            # (GEOS.INI, TOKEN_DA.000) both stall after FF [V: seen; [doubt] where it blocks]. n9k_run checks
            # with LS first, so only the second case gets here.
            try:
                self.link.wait(lambda: any(c in self.link.rx for c in (b'\0', b'\x02')), 20, 'the file name')
            except LinkLost:
                raise LinkLost('the phone stopped answering after FF: it could not open %s (a file in use, such '
                               'as GEOS.INI or TOKEN_DA.000?); cancel IR activation on the phone' % pattern)
            k0, k2 = self.link.rx.find(b'\0'), self.link.rx.find(b'\x02')
            if k2 >= 0 and (k0 < 0 or k2 < k0):
                text = self._text(self.link.rx[:k2])
                del self.link.rx[:k2 + 1]
                log('the phone could not send %s: %s' % (pattern, text.strip()))
                break
            name = self.link.take_until(b'\0')[:-1].decode('cp850', 'replace')
            size = struct.unpack('<I', self.link.take(4))[0]
            body, t0 = bytearray(), time.monotonic()
            while len(body) < size:
                self.link.wait(lambda: self.link.rx, None, 'file data')
                n = min(size - len(body), len(self.link.rx))
                body += self.link.rx[:n]
                del self.link.rx[:n]
                sys.stderr.write('\r%s: %d/%d bytes (%.1f kB/s)' % (name, len(body), size,
                                                                     len(body) / max(time.monotonic() - t0, 1e-3) / 1e3))
            sys.stderr.write('\n')
            st = self.link.take(1)[0]             # the byte the sender adds after the data: 80 [V: seen]
            if st != 0x80:
                log('the phone ended %s with %02x' % (name, st), 1)
            saved.append(_n9k_save(out_dir, name, bytes(body)))
            log('received %s (%d bytes) -> %s' % (name, size, saved[-1]))
        ok, text = self.reply()
        if not ok or not saved:
            log('the phone: %s' % (text.strip() or ('no file matches %s' % pattern)))
        return saved


def _n9k_save(out_dir, name, body):
    name = os.path.basename(name.replace('\\', '/')).strip().lstrip('.')
    name = ''.join(ch for ch in name if ch >= ' ' and ch not in '<>:"|?*') or 'received.bin'
    base, ext = os.path.splitext(name)
    path, n = os.path.join(out_dir, name), 1
    while os.path.exists(path):
        path = os.path.join(out_dir, '%s-%d%s' % (base, n, ext))
        n += 1
    with open(path, 'wb') as fh:
        fh.write(body)
    return path


def n9k_session(a, link, work):
    """Wait for the phone's IR activation, answer its probe, then run work(session)."""
    nick = a.nick.encode('latin-1')
    log('waiting for the phone as "%s" (on the 9110: System, Infrared activation, Activate)' % a.nick)
    lap = IrLap(link, ftimer=a.ftimer, link_timeout=a.timeout)
    end = time.monotonic() + (3600 if a.wait is None else a.wait)
    dev = lap.listen(end, nick)
    if not dev:
        log('the phone did not connect')
        return 2
    log('"%s" connected' % dev[1], 1)
    lmp = IrLmp(lap, nick)
    _irtranp_ias(lmp)
    ttps = []
    lmp.listeners[IRCOMM_LSAP] = lambda theirs, udata: ttps.append(
        TinyTp(lmp, IRCOMM_LSAP, theirs, accept=udata, preserve_sdus=True)) or ttps[-1]
    try:
        lmp.wait(lambda: ttps, a.timeout, 'the phone\'s IrCOMM connection')
        s = N9kSession(N9kLink(lmp, ttps[0], a.timeout))
        s.link.wait(lambda: b'\x1bRB' in s.link.raw or s.link.rx, a.timeout, 'the phone\'s ESC R B')
        s.wait_probe()
        s.start()
        rc = work(s)
        s.stop()
        return rc
    except LinkLost as e:
        sys.stderr.write('\n')
        log('error: %s' % e)
        return 1
    finally:
        try:
            if ttps and not ttps[0].closed and lap.connected:
                lmp.disconnect(IRCOMM_LSAP, ttps[0].theirs)   # IrCOMM first, as the OBEX paths end, then IrLAP
        except (LinkLost, OSError):
            pass
        try:
            lap.disconnect()
        except (LinkLost, OSError):
            pass


def n9k_run(a, link):
    def work(s):
        log('phone directory: %s' % s.cwd())
        if a.cd:
            ok, text = s.command(b'CD', a.cd.encode('cp850', 'replace'))
            if not ok:
                log('CD %s failed: %s' % (a.cd, text.strip()))
                return 1
            log('now in %s' % s.cwd())
        rc = 0
        if a.list is not None:
            ok, text = s.command(b'LS', (a.list or '*.*').encode('cp850', 'replace'))
            print(text.strip('\n'))
            rc |= 0 if ok else 1
        for path in a.files:
            with open(path, 'rb') as fh:
                data = fh.read()
            i = a.files.index(path)
            name = a.name[i] if i < len(a.name) else os.path.basename(path)
            t0 = time.monotonic()

            def progress(n, name=name, total=len(data), t0=t0):
                sys.stderr.write('\r%s: %d/%d bytes (%.1f kB/s)' % (name, n, total,
                                                                     n / max(time.monotonic() - t0, 1e-3) / 1e3))
            ok, text = s.put(name, data, progress)
            sys.stderr.write('\n')
            log(('sent %s' if ok else 'the phone refused %s') % name + ('' if ok else ': ' + text.strip()))
            rc |= 0 if ok else 1
        if a.get:
            os.makedirs(a.out, exist_ok=True)
            for pattern in a.get:
                ok, text = s.command(b'LS', pattern.encode('cp850', 'replace'))
                if not ok:                  # XF on a name that matches nothing stalls the phone (see get)
                    log('no file on the phone matches %s' % pattern)
                    rc = 1
                elif not s.get(pattern, a.out):
                    rc = 1
        return rc
    return n9k_session(a, link, work)


# ---------------------------------------------------------------- main

EXT_TYPES = {'.vcf': 'text/x-vcard', '.vcs': 'text/x-vcalendar', '.jad': 'text/vnd.sun.j2me.app-descriptor',
             '.jar': 'application/java-archive', '.sis': 'application/vnd.symbian.install'}


def send_files(a, link):
    items = []
    for i, path in enumerate(a.files):
        with open(path, 'rb') as fh:
            data = fh.read()
        name = a.name[i] if i < len(a.name) else os.path.basename(path)
        if a.type is not None:
            mime = a.type
        else:
            mime = EXT_TYPES.get(os.path.splitext(name)[1].lower()) or mimetypes.guess_type(name)[0] or ''
        items.append((name, data, mime))

    lap = IrLap(link, slots=a.slots, ftimer=a.ftimer)
    wait = 120 if a.wait is None else a.wait
    log('looking for the phone (turn Infrared on: Menu, Connect., Infrared)...')
    lap.flush()
    dev = lap.discover(wait, a.nick.encode('latin-1'))
    if not dev:
        log('no phone answered in %g s' % wait)
        return 2
    daddr, nick = dev
    log('found "%s" (%s)' % (nick, daddr[::-1].hex()))
    try:
        lap.connect(daddr)
        lmp = IrLmp(lap, a.nick.encode('latin-1'))
        lsap = lmp.ias_lsap(b'OBEX', b'IrDA:TinyTP:LsapSel', a.timeout)
        if lsap is None:
            raise LinkLost('the phone has no OBEX service in its IAS')
        log('OBEX is on LSAP %d' % lsap, 1)
        ttp = TinyTp(lmp, 0x11, lsap, a.timeout)
        obex = Obex(ttp, a.timeout)
        for name, data, mime in items:
            t0 = time.monotonic()

            def progress(n, name=name, total=len(data), t0=t0):
                dt = max(time.monotonic() - t0, 1e-3)
                sys.stderr.write('\r%s: %d/%d bytes (%.1f kB/s)' % (name, n, total, n / dt / 1e3))
                sys.stderr.flush()
            obex.put(name, data, mime, progress)
            sys.stderr.write('  sent\n')
        try:
            obex.disconnect()
            lmp.disconnect(0x11, lsap)
        except LinkLost as e:
            log('every file was delivered, but closing the connection failed: %s' % e)
    except LinkLost as e:
        sys.stderr.write('\n')
        log('error: %s' % e)
        return 1
    finally:
        try:
            lap.disconnect()
        except (LinkLost, OSError):
            pass
    log('done: %d file(s) in the phone\'s Inbox' % len(items))
    return 0


def receive_files(a, link):
    os.makedirs(a.out, exist_ok=True)
    nick = a.nick.encode('latin-1')
    end = None if a.wait is None else time.monotonic() + a.wait
    total = []
    log('waiting for the phone as "%s" (on the phone: Send, Via infrared); files go to %s' % (a.nick, a.out))
    prev = None
    while True:
        lap = IrLap(link, ftimer=a.ftimer, link_timeout=a.timeout)
        if prev is not None:
            # keep what already arrived: a discovery that came with (or ended) the last link is the next attempt
            lap.pending, lap.rd = prev.pending, prev.rd
            lap.saddr = prev.saddr          # the same device to the phone: a reconnect to it still reaches us
        dl = end if end is not None else time.monotonic() + 3600
        dev = lap.listen(dl, nick)
        if not dev:
            if end is not None:
                break
            continue
        daddr, pnick = dev
        log('"%s" (%s) connected' % (pnick, daddr[::-1].hex()), 1)
        try:
            total += receive_session(lap, nick, a.out)
            log('link closed', 1)
        except LinkLost as e:
            log('link lost: %s' % e)
        if a.once:
            break
        prev = lap
    log('%d file(s) received' % len(total))
    return 0 if total or not a.once else 1


def _sigterm(*_):
    raise KeyboardInterrupt


def main():
    global VERBOSE, DISCOVERY_HINTS
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('files', nargs='*', help='files to send; none = receive what the phone sends')
    ap.add_argument('--protocol', choices=('obex', 'irtranp', 'rfsd'), default='obex',
                    help='transfer protocol (default: obex; rfsd = the Nokia 9000/9110 PC link)')
    ap.add_argument('--link', default='b', help='our end of the link: a, b, udp:..., tcp:..., tcp-listen:... '
                    '(default b: the phone runs with --irda a)')
    ap.add_argument('--name', action='append', default=[], help='send: name shown on the phone (once per file, in '
                    'order; default the file name)')
    ap.add_argument('--type', default=None, help='send: MIME type for every file ("" = no Type header; default: '
                    'guessed from the name)')
    ap.add_argument('--out', default='.', help='receive: folder for the files (default: the current one)')
    ap.add_argument('--once', action='store_true', help='receive: stop after the first connection')
    ap.add_argument('--printer', action='store_true', help='receive as an IrLPT printer: a phone\'s Print, Connection type Infrared (default: an OBEX inbox)')
    ap.add_argument('--get', action='append', default=[], metavar='PATTERN',
                    help='rfsd: fetch the phone\'s files matching PATTERN into --out (repeatable)')
    ap.add_argument('--list', nargs='?', const='', default=None, metavar='PATTERN',
                    help='rfsd: list the phone\'s folder (default *.*)')
    ap.add_argument('--cd', default=None, metavar='DIR', help='rfsd: change the phone\'s folder first')
    ap.add_argument('--nick', default='qembian', help='our device name, as the phone lists it (default qembian)')
    ap.add_argument('--wait', type=float, default=None, help='seconds to look for (send, default 120) or wait '
                    'for (receive, default for ever) the phone')
    ap.add_argument('--timeout', type=float, default=60, help='seconds to wait for any one answer (default 60)')
    ap.add_argument('--hints', default=None, help='discovery hint bytes in hex (default: OBEX for OBEX mode, OBEX+IrCOMM for IrTran-P)')
    ap.add_argument('--slots', type=int, default=6, choices=(1, 6, 8, 16), help='send: discovery slots (default 6)')
    ap.add_argument('--ftimer', type=float, default=3.0, help='send: IrLAP F-timer in seconds (default 3; the '
                    'emulated phone is slower than a real one)')
    ap.add_argument('-v', '--verbose', action='count', default=0, help='-v link details, -vv retries, -vvv frames')
    a = ap.parse_args()
    VERBOSE = a.verbose + 1
    DISCOVERY_HINTS = (bytes.fromhex(a.hints) if a.hints is not None else
                       PRINTER_HINTS if a.printer else
                       (bytes([0x80, 0x24]) if a.protocol in ('irtranp', 'rfsd') else bytes([0x80, 0x20])))
    link = Link(a.link)
    # SIGTERM (timeout, kill) as Ctrl-C: the finally blocks still close the IR link, so the phone is not left polling
    signal.signal(signal.SIGTERM, _sigterm)
    try:
        if a.printer:
            return receive_printer_files(a, link)
        if a.protocol == 'rfsd':
            return n9k_run(a, link)
        if a.protocol == 'irtranp':
            return send_irtranp_files(a, link) if a.files else receive_irtranp_files(a, link)
        return send_files(a, link) if a.files else receive_files(a, link)
    except KeyboardInterrupt:
        sys.stderr.write('\n')
        return 130


if __name__ == '__main__':
    sys.exit(main())

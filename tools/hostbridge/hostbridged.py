#!/usr/bin/env python3
"""hostbridged: the Linux end of the host bridge (docs/hosted-eka2/host-bridge.md).

The syborg-hostbridge device (QEMU syborg_hostbridge.c, hosted hhostbridge.cpp) connects to this daemon's Unix
SOCK_SEQPACKET socket and forwards every message of the guest's hostbridge.ldd (framing: hbproto.py). The daemon keeps,
per connection, the channels the guest opened, each served by a handler of the named service.

    hostbridged.py --socket PATH [--mode fake|real] [--service NAME=FILE.py ...] [--log FILE]

Services: the built-in `echo` (below), every tools/hostbridge/services/<name>.py, and each --service
NAME=FILE.py. A service module defines
    create(ctx, channel) -> handler          ctx.mode is "fake" (QEMU sessions, tests) or "real" (the Linux phone)
and the handler has
    request(id, op, payload)  -> (status, reply_payload), or None to answer later with channel.reply(id, status, data)
    cancel(id)                (optional) the guest cancelled request id (it has already completed it)
    close()                   (optional) the channel closed or the guest went away
and may call channel.notify(op, status, payload) at any time and ctx.call_later(seconds, fn) for timers.
A handler that raises is logged and its request answered KErrGeneral; the daemon keeps running.
A module may also define start(ctx), called once when the daemon listens, for work that needs no guest channel
(modemstate: the phone's radio requests, ModemManager polling).

Who starts it: sydb sessions (tools/sydb/daemon.py, <session>/hostbridge.sock, log <session>/hostbridge.log) and the
Pixel bundle's run.sh (tools/hosted/device-bundle.py: $RUN/hostbridge.sock -> HOST_BRIDGE_SOCKET).
"""
import argparse
import heapq
import importlib.util
import itertools
import os
import selectors
import socket
import struct
import sys
import time
import traceback

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hbproto as hb  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))


# ---------------------------------------------------------------- built-in services

class Echo:
    """echo: op 1 returns the payload; op 2 returns it after a delay (first 4 bytes: u32 ms, LE; for cancel tests);
    op 3 replies OK and sends the payload back as NOTIFY op 3; op 4 replies with the status given in the first 4
    bytes (i32 LE) and the rest as payload; other ops: KErrNotSupported."""

    def __init__(self, ctx, channel):
        self.ctx, self.ch, self.later = ctx, channel, {}

    def request(self, id, op, data):
        if op == 1:
            return hb.KErrNone, data
        if op == 2 and len(data) >= 4:
            ms = struct.unpack_from('<I', data)[0]
            self.later[id] = self.ctx.call_later(ms / 1000.0, lambda: self._late(id, data[4:]))
            return None
        if op == 3:
            self.ch.notify(3, 0, data)
            return hb.KErrNone, b''
        if op == 4 and len(data) >= 4:
            return struct.unpack_from('<i', data)[0], data[4:]
        return hb.KErrNotSupported, b''

    def _late(self, id, data):
        if self.later.pop(id, None):
            self.ch.reply(id, hb.KErrNone, data)

    def cancel(self, id):
        t = self.later.pop(id, None)
        if t:
            t.cancelled = True

    def close(self):
        for t in self.later.values():
            t.cancelled = True
        self.later.clear()


BUILTINS = {'echo': lambda ctx, ch: Echo(ctx, ch)}


# ---------------------------------------------------------------- daemon

class Timer:
    __slots__ = ('when', 'fn', 'cancelled', 'seq')

    def __lt__(self, o):
        return (self.when, self.seq) < (o.when, o.seq)


class Channel:
    def __init__(self, conn, number, service):
        self.conn, self.number, self.service, self.handler, self.closed = conn, number, service, None, False

    def reply(self, id, status, payload=b''):
        if not self.closed:
            self.conn.send(hb.Msg(hb.REPLY, self.number, id, 0, status, payload))

    def notify(self, op, status=0, payload=b''):
        if not self.closed:
            self.conn.send(hb.Msg(hb.NOTIFY, self.number, 0, op, status, payload))


class Conn:
    def __init__(self, daemon, sock):
        self.d, self.sock, self.channels, self.dead = daemon, sock, {}, False

    def send(self, m):
        if self.dead:
            return
        try:
            self.sock.send(m.encode())
        except OSError as e:
            self.d.log('send failed (%s): connection dropped' % e)
            self.d.drop(self)


class Daemon:
    def __init__(self, path, mode='fake', services=None, log=None):
        self.path, self.mode, self.logf = path, mode, log
        self.services = dict(BUILTINS)
        self.services.update(discover())
        self.services.update(services or {})
        self.sel = selectors.DefaultSelector()
        self.timers, self.seq = [], itertools.count()
        self.conns = []
        self.stats = {'messages': 0, 'dropped': 0}
        self.listener = None

    def log(self, text):
        line = '%s hostbridged: %s' % (time.strftime('%H:%M:%S'), text)
        print(line, file=self.logf or sys.stderr, flush=True)

    def call_later(self, secs, fn):
        t = Timer()
        t.when, t.fn, t.cancelled, t.seq = time.monotonic() + secs, fn, False, next(self.seq)
        heapq.heappush(self.timers, t)
        return t

    def listen(self):
        if os.path.exists(self.path):
            os.unlink(self.path)               # a previous daemon's socket (restart)
        s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        s.bind(self.path)
        s.listen(4)
        s.setblocking(False)
        self.listener = s
        self.sel.register(s, selectors.EVENT_READ, self.accept)
        self.log('listening on %s (mode %s; services: %s)' % (self.path, self.mode, ', '.join(sorted(self.services))))
        for name, make in sorted(self.services.items()):    # a module's start(ctx): work without a guest channel
            start = getattr(make, 'start', None)
            if start:
                try:
                    start(self)
                except Exception:
                    self.log('service %s: start raised:\n%s' % (name, traceback.format_exc()))

    def accept(self, _):
        s, _a = self.listener.accept()
        c = Conn(self, s)
        self.conns.append(c)
        self.sel.register(s, selectors.EVENT_READ, lambda _s: self.readable(c))
        self.log('device connected')

    def drop(self, c):
        if c.dead:
            return
        c.dead = True
        for ch in list(c.channels.values()):
            self.close_channel(c, ch)
        try:
            self.sel.unregister(c.sock)
        except (KeyError, ValueError):
            pass
        c.sock.close()
        self.conns.remove(c)
        self.log('device disconnected')

    def readable(self, c):
        try:
            pkt = c.sock.recv(hb.MAX_MSG + 1)
        except BlockingIOError:
            return
        except OSError:
            pkt = b''
        if not pkt:
            self.drop(c)
            return
        self.handle(c, pkt)

    def handle(self, c, pkt):
        try:
            m = hb.decode(pkt, from_guest=True)
        except hb.FrameError as e:
            self.stats['dropped'] += 1
            self.log('dropped a packet from the device: %s' % e)
            if e.reply_status is not None and e.msg:
                c.send(hb.Msg(hb.REPLY, e.msg.channel, e.msg.id, e.msg.op, e.reply_status))
            return
        self.stats['messages'] += 1
        if m.type == hb.OPEN:
            self.open(c, m)
        elif m.type == hb.CLOSE:
            ch = c.channels.get(m.channel)
            if ch:
                self.close_channel(c, ch)
        elif m.type == hb.REQUEST:
            ch = c.channels.get(m.channel)
            if not ch:
                c.send(hb.Msg(hb.REPLY, m.channel, m.id, m.op, hb.KErrBadHandle))
                return
            try:
                r = ch.handler.request(m.id, m.op, m.payload)
            except Exception:
                self.log('service %s: request op %d raised:\n%s' % (ch.service, m.op, traceback.format_exc()))
                r = (hb.KErrGeneral, b'')
            if r is not None:
                st, data = r
                if len(data) > hb.MAX_PAYLOAD:
                    self.log('service %s: reply of %d bytes cut to %d' % (ch.service, len(data), hb.MAX_PAYLOAD))
                    st, data = hb.KErrTooBig, b''
                c.send(hb.Msg(hb.REPLY, m.channel, m.id, m.op, st, data))
        elif m.type == hb.CANCEL:
            ch = c.channels.get(m.channel)
            if ch and hasattr(ch.handler, 'cancel'):
                try:
                    ch.handler.cancel(m.id)
                except Exception:
                    self.log('service %s: cancel raised:\n%s' % (ch.service, traceback.format_exc()))

    def open(self, c, m):
        name = m.payload.decode('ascii', 'replace')
        if m.channel in c.channels:                   # opened again (the guest's HOSTUP re-open on a live one)
            self.close_channel(c, c.channels[m.channel])
        make = self.services.get(name)
        if not make:
            self.log('open "%s" (channel %d): no such service' % (name, m.channel))
            c.send(hb.Msg(hb.REPLY, m.channel, m.id, 0, hb.KErrNotFound))
            return
        ch = Channel(c, m.channel, name)
        try:
            ch.handler = make(self, ch)
        except Exception:
            self.log('service %s: create raised:\n%s' % (name, traceback.format_exc()))
            c.send(hb.Msg(hb.REPLY, m.channel, m.id, 0, hb.KErrGeneral))
            return
        c.channels[m.channel] = ch
        self.log('open "%s" channel %d' % (name, m.channel))
        c.send(hb.Msg(hb.REPLY, m.channel, m.id, 0, hb.KErrNone))

    def close_channel(self, c, ch):
        ch.closed = True
        c.channels.pop(ch.number, None)
        if hasattr(ch.handler, 'close'):
            try:
                ch.handler.close()
            except Exception:
                self.log('service %s: close raised:\n%s' % (ch.service, traceback.format_exc()))
        self.log('close "%s" channel %d' % (ch.service, ch.number))

    def run_once(self, timeout=None):
        now = time.monotonic()
        while self.timers and (self.timers[0].cancelled or self.timers[0].when <= now):
            t = heapq.heappop(self.timers)
            if not t.cancelled:
                try:
                    t.fn()
                except Exception:
                    self.log('timer raised:\n%s' % traceback.format_exc())
        wait = timeout
        if self.timers:
            d = max(0.0, self.timers[0].when - time.monotonic())
            wait = d if wait is None else min(wait, d)
        for key, _ in self.sel.select(wait):
            key.data(key.fileobj)

    def serve(self):
        self.listen()
        while True:
            self.run_once()


def load_module(path):
    name = 'hbsvc_' + os.path.splitext(os.path.basename(path))[0]
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    if not hasattr(mod, 'create'):
        raise SystemExit('%s: a service module needs create(ctx, channel)' % path)
    if hasattr(mod, 'start'):              # optional start(ctx), called once the daemon listens (Daemon.listen)
        mod.create.start = mod.start
    return mod.create


def discover():
    """every tools/hostbridge/services/<name>.py is service <name>"""
    out = {}
    d = os.path.join(HERE, 'services')
    for f in sorted(os.listdir(d)) if os.path.isdir(d) else []:
        if f.endswith('.py') and not f.startswith('_'):
            out[f[:-3]] = load_module(os.path.join(d, f))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--socket', default=os.environ.get('HOST_BRIDGE_SOCKET'), help='default: $HOST_BRIDGE_SOCKET')
    ap.add_argument('--mode', choices=['fake', 'real'], default='fake')
    ap.add_argument('--service', action='append', default=[], metavar='NAME=FILE.py')
    ap.add_argument('--log', help='append the log here (default stderr)')
    a = ap.parse_args()
    if not a.socket:
        ap.error('--socket or HOST_BRIDGE_SOCKET')
    services = {}
    for s in a.service:
        name, _, path = s.partition('=')
        if not name or not path:
            ap.error('--service NAME=FILE.py: %s' % s)
        services[name] = load_module(path)
    logf = open(a.log, 'a', buffering=1) if a.log else None
    d = Daemon(a.socket, a.mode, services, logf)
    import signal
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    try:
        d.serve()
    except KeyboardInterrupt:
        pass
    finally:
        try:
            os.unlink(a.socket)
        except OSError:
            pass


if __name__ == '__main__':
    main()

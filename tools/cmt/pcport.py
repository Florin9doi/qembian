#!/usr/bin/env python3
"""Talk to the emulated N95 8GB as a PC on USB PhoNet (the modem's PC port, docs/research/n95-cmt-pc-port.md).

  python3 tools/cmt/pcport.py send SOCKET HEX [HEX...] [--wait SECS]
  python3 tools/cmt/pcport.py replay SOCKET CAPTURE.jsonl [--from F] [--to F] [--all] [--res HEX] [--wait SECS] [--json OUT]

SOCKET is <session>/pc.sock of a `sydb start --modem real` session (or probe.py --pc). Frames are USB PhoNet
frames as on the wire: 1b RDEV SDEV RES LEN_HI LEN_LO ROBJ SOBJ TID MSGID ... (the PC is device 0x10).

send: one frame per HEX, prints every frame that comes back within --wait seconds of each.
replay: sends the PC's frames ("d": "out") of a USB capture in the nokia_flash jsonl format
({"f": FRAME, "d": "out"|"in", "h": HEX}) and compares what the emulated phone answers with what the real phone
answered in the capture. By default it stops before the first flash (ADL) frame (resources 0x6f / 0x21 / 0x23:
UPS upload and reboot to flash mode); --all sends those too. Each request gets one verdict:
  same      the answer is byte-identical to the capture
  same-msg  same resource and message id, different content (per-phone data, versions)
  differ    a different message came back (e.g. f0 xx: not reachable / not supported)
  missing   the real phone answered, the emulator did not
  ok-quiet  neither answered (indications, subscriptions)
  extra     the emulator answered where the real phone did not
Exit status: 0 when no request is "missing" or "differ".
"""
import argparse, json, socket, struct, sys, time

ADL_RESOURCES = (0x6f, 0x21, 0x23)


def frame_bytes(m):
    return bytes.fromhex(m) if isinstance(m, str) else bytes(m)


def describe(f):
    if len(f) < 10:
        return 'short ' + f.hex()
    return f'res={f[3]:02x} tid={f[8]:02x} id={f[9]:02x} robj={f[6]:02x} sobj={f[7]:02x} len={len(f)}'


class Port:
    """The PC port: u16 little-endian length + USB PhoNet frame, both ways."""

    def __init__(self, path=None, sock=None):
        if sock is None:
            sock = socket.socket(socket.AF_UNIX)
            sock.connect(path)
        self.s = sock
        self.buf = b''

    def send(self, f):
        f = frame_bytes(f)
        if len(f) < 8 or f[0] != 0x1b:
            raise ValueError('not a USB PhoNet frame (byte 0 must be 0x1b): ' + f.hex())
        self.s.sendall(struct.pack('<H', len(f)) + f)

    def _pop(self):
        if len(self.buf) >= 2:
            n = struct.unpack_from('<H', self.buf)[0]
            if len(self.buf) >= 2 + n:
                f, self.buf = self.buf[2:2 + n], self.buf[2 + n:]
                return f
        return None

    def recv(self, timeout):
        """The next frame, or None after timeout seconds."""
        end = time.time() + timeout
        while True:
            f = self._pop()
            if f is not None:
                return f
            left = end - time.time()
            if left <= 0:
                return None
            self.s.settimeout(left)
            try:
                chunk = self.s.recv(65536)
            except socket.timeout:
                return None
            if not chunk:
                raise ConnectionError('the emulator closed the PC port')
            self.buf += chunk

    def close(self):
        self.s.close()


def load_capture(path):
    rows = []
    for line in open(path):
        line = line.strip()
        if line:
            r = json.loads(line)
            rows.append((r['f'], r['d'], bytes.fromhex(r['h'])))
    return rows


def expected_answers(rows):
    """For each PC request in the capture: the phone's frames that answer it, matched by transaction id and object
    (the answer's receiver object = the request's sender object), searched until the PC reuses that transaction id
    on the same object. Returns [(frame number, request, [answers])]."""
    out = []
    for i, (fn, d, f) in enumerate(rows):
        if d != 'out' or len(f) < 10:
            continue
        ans = []
        for fn2, d2, g in rows[i + 1:]:
            if len(g) < 10:
                continue
            if d2 == 'out' and g[8] == f[8] and g[7] == f[7]:
                break
            if d2 == 'in' and g[8] == f[8] and g[6] == f[7] and g[2] == f[1]:
                ans.append(g)
        out.append((fn, f, ans))
    return out


def verdict(expected, got):
    if not expected and not got:
        return 'ok-quiet'
    if expected and not got:
        return 'missing'
    if got and not expected:
        return 'extra'
    e, g = expected[0], got[0]
    if e == g:
        return 'same'
    if len(e) >= 10 and len(g) >= 10 and e[3] == g[3] and e[9] == g[9]:
        return 'same-msg'
    return 'differ'


def select(reqs, first=None, last=None, include_adl=False, res=None):
    sel = []
    for fn, f, ans in reqs:
        if res is not None and f[3] not in res:
            continue
        if first is not None and fn < first:
            continue
        if last is not None and fn > last:
            break
        if not include_adl and f[3] in ADL_RESOURCES:
            break
        sel.append((fn, f, ans))
    return sel


def replay(port, reqs, wait=3.0, quiet_wait=0.3, log=print):
    """Send each request, collect the answers with its transaction id; one result dict per request."""
    results = []
    pending = []                       # answers that came for another request (late ones)
    for fn, f, expected in reqs:
        port.send(f)
        got = []
        end = time.time() + (wait if expected else quiet_wait)
        while time.time() < end:
            g = port.recv(max(0.0, end - time.time()))
            if g is None:
                break
            if len(g) >= 10 and g[8] == f[8] and g[6] == f[7]:
                got.append(g)
                if len(got) >= len(expected):
                    break
            else:
                pending.append(g)
        v = verdict(expected, got)
        results.append({'frame': fn, 'request': f.hex(), 'verdict': v,
                        'expected': [e.hex() for e in expected], 'got': [g.hex() for g in got]})
        log(f'{fn:6d} {v:9s} > {describe(f)}')
        if v not in ('same', 'ok-quiet'):
            for e in expected[:1]:
                log(f'{"":16s}phone  {e.hex()}')
            for g in got[:1]:
                log(f'{"":16s}qemu   {g.hex()}')
    if pending:
        log(f'{len(pending)} frame(s) matched no request: ' + ', '.join(describe(p) for p in pending[:8]))
    return results


def summary(results):
    c = {}
    for r in results:
        c[r['verdict']] = c.get(r['verdict'], 0) + 1
    return c


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    s = sub.add_parser('send')
    s.add_argument('socket')
    s.add_argument('frames', nargs='+')
    s.add_argument('--wait', type=float, default=2.0)
    r = sub.add_parser('replay')
    r.add_argument('socket')
    r.add_argument('capture')
    r.add_argument('--from', dest='first', type=int)
    r.add_argument('--to', dest='last', type=int)
    r.add_argument('--all', action='store_true', help='also the flash (ADL) frames: UPS upload, reboot to flash mode')
    r.add_argument('--wait', type=float, default=3.0)
    r.add_argument('--json', metavar='OUT')
    r.add_argument('--res', action='append', type=lambda x: int(x, 16), metavar='HEX',
                   help='only requests to this resource (repeatable), e.g. --res 6f: the modem\'s part of a flash')
    a = ap.parse_args()
    port = Port(a.socket)
    if a.cmd == 'send':
        for h in a.frames:
            f = frame_bytes(h)
            port.send(f)
            print('>', f.hex(), ' ', describe(f))
            while True:
                g = port.recv(a.wait)
                if g is None:
                    break
                print('<', g.hex(), ' ', describe(g))
        return 0
    reqs = select(expected_answers(load_capture(a.capture)), a.first, a.last, a.all, a.res)
    results = replay(port, reqs, a.wait)
    c = summary(results)
    print('summary: ' + ', '.join(f'{k} {v}' for k, v in sorted(c.items())))
    if a.json:
        json.dump(results, open(a.json, 'w'), indent=1)
    return 1 if c.get('missing') or c.get('differ') else 0


if __name__ == '__main__':
    sys.exit(main())

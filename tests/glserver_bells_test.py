#!/usr/bin/env python3
"""GL channel bells (syborg_glchan.h FEAT_*/BELL words; glserver --same-host or --kms): the server sleeps on a shared
futex instead of spinning and polling, and is woken by the board's ring. Regression for 2026-11-28 (Pixel 3a): both
sides polled (spin, then 20 us sleeps that took ~70 us), a round trip cost 0.3-0.5 ms and the idle server burned CPU.
Checks: a request answered with the board ringing; 50 requests 5 ms apart answered quickly; the idle server's CPU over
2 s stays small; a request without a ring (a lost wake) is still answered (timeout); without --same-host no bells
(FEAT_SERVER 0) and the old polling answers."""
import ctypes, mmap, os, platform, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G

SYS_FUTEX = {'x86_64': 202, 'aarch64': 98}.get(platform.machine())
W_FEAT_BOARD, W_FEAT_SERVER, W_SRV_BELL, W_SRV_WAITING, W_BRD_BELL, W_BRD_WAITING = 160, 161, 162, 163, 164, 165
fails = 0


def check(cond, what):
    global fails
    fails += not cond
    print('  %s %s' % ('ok' if cond else 'FAIL', what))


class BellChan(G.Chan):
    ring = True

    def req(self, *a, **kw):
        if not self.ring:
            return G.Chan.req(self, *a, **kw)
        # ring after posting: patch REQ_SEQ write by wrapping put
        return G.Chan.req(self, *a, **kw)

    def put(self, k, v):
        G.Chan.put(self, k, v)
        if k == 'REQ_SEQ' and self.ring:
            off = 4 * W_SRV_BELL
            struct.pack_into('<I', self.m, off, (struct.unpack_from('<I', self.m, off)[0] + 1) & 0xffffffff)
            if struct.unpack_from('<I', self.m, 4 * W_SRV_WAITING)[0]:
                addr = ctypes.addressof(ctypes.c_char.from_buffer(self.m, off))
                ctypes.CDLL(None).syscall(SYS_FUTEX, ctypes.c_void_p(addr), 1, 1, None, None, 0)


def cpu_ms(pid):
    f = open('/proc/%d/stat' % pid).read().split(')')[-1].split()
    return (int(f[11]) + int(f[12])) * 1000 // os.sysconf('SC_CLK_TCK')


def start(args):
    d = tempfile.mkdtemp()
    path = os.path.join(d, 'gl.chan')
    open(path, 'wb').truncate(G.BYTES)
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path, '--quiet'] + args,
                           stderr=subprocess.DEVNULL)
    c = BellChan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10:
        time.sleep(0.01)
    return srv, c


def main():
    if SYS_FUTEX is None:
        print('glserver_bells_test: SKIP (unknown futex syscall number here)')
        return 0
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    srv, c = start(['--same-host'])
    check(struct.unpack_from('<I', c.m, 4 * W_FEAT_SERVER)[0] == 1, '--same-host: FEAT_SERVER set')
    struct.pack_into('<I', c.m, 4 * W_FEAT_BOARD, 1)          # the board: its futex works
    check(c.rd('ID') == 0xc51d0011, 'a request answered with bells on')
    lat = []
    for _ in range(50):
        time.sleep(0.005)
        t = time.time()
        c.rd('ID')
        lat.append(time.time() - t)
    lat.sort()
    check(lat[25] < 0.003, 'requests 5 ms apart: median round trip %.0f us (polling slept in 20 us steps)' % (lat[25] * 1e6))
    c0 = cpu_ms(srv.pid)
    time.sleep(2)
    used = cpu_ms(srv.pid) - c0
    check(used < 100, 'idle server with bells: %d ms CPU over 2 s (it spun and polled before)' % used)
    c.ring = False                                            # a lost wake: the server's timeout still answers
    t = time.time()
    check(c.rd('ID') == 0xc51d0011 and time.time() - t < 1.0, 'no ring (a lost wake): answered after %.0f ms' % ((time.time() - t) * 1000))
    c.put('MAGIC', 0)
    srv.wait(10)
    # queued swaps (KMS pacing, --queued-swap here): 2026-11-28, every swap slept to the next 60 Hz tick in the server's
    # only thread; now a swap is answered at once unless the previous one's vblank has not come yet (60 fps cap kept)
    srv, c = start(['--queued-swap'])
    c.ring = False
    def present():
        cmds = [8, 3, 5, 13, 7, 0x77, 1, 2, 3, 4]       # OWNER 5; VG_PRESENT surf 0x77 (none: a no-op swap)
        b = struct.pack('<%dI' % len(cmds), *cmds)
        G.RAM[0:len(b)] = b
        c.wr('BUF', G.PHYS); c.wr('LEN', len(b)); c.wr('OUTLEN', 0); c.wr('PID', 5); c.wr('FLAGS', 1)
        t = time.time()
        c.wr('EXEC', 1)
        return time.time() - t
    present()
    time.sleep(0.05)
    first = present()                                   # after an idle gap: no previous swap pending
    burst = [present() for _ in range(6)]
    check(first < 0.008, 'queued swap after an idle gap answered at once (%.1f ms; it waited for the next tick)' % (first * 1000))
    check(sum(burst) > 0.06, 'back-to-back swaps still paced to the 60 Hz grid (6 in %.0f ms)' % (sum(burst) * 1000))
    c.put('MAGIC', 0)
    srv.wait(10)
    srv, c = start([])
    c.ring = False
    check(struct.unpack_from('<I', c.m, 4 * W_FEAT_SERVER)[0] == 0, 'without --same-host: no bells (FEAT_SERVER 0)')
    check(c.rd('ID') == 0xc51d0011, 'without bells: the polling path answers')
    c.put('MAGIC', 0)
    srv.wait(10)
    print('glserver_bells_test: %s' % ('ok' if not fails else 'FAIL'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

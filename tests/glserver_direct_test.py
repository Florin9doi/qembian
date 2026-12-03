#!/usr/bin/env python3
"""Direct guest reads (syborg_glchan.h AS_SEQ/AS_PID/BOARD_PID/NONCE, glserver --same-host/--kms): inside a request
the server reads guest virtual memory with process_vm_readv on the board's process instead of a callback, but only
while the requester's process is in place (AS_PID == REQ_PID) and no process switch is under way (AS_SEQ even and
unchanged). Regression for 2026-11-28 (Pixel 3a): every read of guest memory not prefetched was a round trip through
the board's helper thread, 68-449 a second at 0.5-0.7 ms each. Here the test process is the "board": it maps the guest
page at the guest address in itself. Checks: 0 read callbacks when in place; another process in place, a switch in
progress, GLDIRECT=0 and no --same-host each fall back to the callback."""
import ctypes, os, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G

W_AS_SEQ, W_AS_PID, W_BOARD_PID, W_NONCE, W_NONCE_VA = 168, 169, 170, 171, 172
fails = 0


def check(cond, what):
    global fails
    fails += not cond
    print('  %s %s' % ('ok' if cond else 'FAIL', what))


def map_guest_page(addr):
    libc = ctypes.CDLL(None, use_errno=True)
    libc.mmap.restype = ctypes.c_void_p
    libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
    p = libc.mmap(addr, 4096, 3, 0x02 | 0x20 | 0x100000, -1, 0)   # RW, private anonymous, FIXED_NOREPLACE
    libc.prctl(0x59616d61, ctypes.c_ulong(-1 & 0xffffffffffffffff), 0, 0, 0)   # PR_SET_PTRACER any (Yama)
    return p == addr


def setw(c, i, v):
    c.w[i] = v & 0xffffffff             # one store (Chan.w: the server reads these words concurrently)


def run(args, env=None):
    d = tempfile.mkdtemp()
    path = os.path.join(d, 'gl.chan')
    open(path, 'wb').truncate(G.BYTES)
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path, '--quiet'] + args,
                           stderr=subprocess.DEVNULL, env=dict(os.environ, **(env or {})))
    c = G.Chan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10:
        time.sleep(0.01)
    return srv, c


def egl(c, fn, args):
    cmds = [8, 3, 6, 31, 4 + len(args), fn, 1] + list(args)
    cbuf = struct.pack('<%dI' % len(cmds), *cmds)
    kick = struct.pack('<5I', 0x00600000, len(cbuf), 0x00700000, 16, 0)
    c.req(2, 'KICK', 0x00500000, pre=(('PID', 6), ('FLAGS', 1)), pf=((0x00500000, kick), (0x00600000, cbuf)), pid=6)


def choose(c, va, num_va):
    egl(c, 2, [1, 0, 0])                                         # eglInitialize(dpy 1): ChooseConfig needs it
    cmds = [8, 3, 6, 31, 4 + 5, 6, 1, 1, va, 0, 0, num_va]      # EGL ChooseConfig(dpy, attribs, NULL, 0, num)
    cbuf = struct.pack('<%dI' % len(cmds), *cmds)
    kick = struct.pack('<5I', 0x00600000, len(cbuf), 0x00700000, 16, 0)
    before = G.CB_COUNT.get(1, 0)
    c.req(2, 'KICK', 0x00500000, pre=(('PID', 6), ('FLAGS', 1)), pf=((0x00500000, kick), (0x00600000, cbuf)), pid=6)
    return G.CB_COUNT.get(1, 0) - before


def main():
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    if not map_guest_page(G.VIRT):
        print('glserver_direct_test: SKIP (cannot map the guest page 0x%x here)' % G.VIRT)
        return 0
    guest = (ctypes.c_char * 4096).from_address(G.VIRT)
    pairs = [0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3040, 1, 0x3038]
    lst = struct.pack('<%dI' % len(pairs), *pairs)
    ctypes.memmove(G.VIRT, lst, len(lst))                       # the board's memory (direct reads see this)
    G.VRAM[0:len(lst)] = lst                                    # the callback's view (the same list)
    nonce = 0x1234abcd
    ctypes.memmove(G.VIRT + 4092, struct.pack('<I', nonce), 4)
    for args, env, in_place, seq, what, want_direct in (
            (['--same-host'], None, True, 0, 'the requester in place: no read callback', True),
            (['--same-host'], None, False, 0, 'another process in place: the callback', False),
            (['--same-host'], None, True, 1, 'a switch in progress (AS_SEQ odd): the callback', False),
            (['--same-host'], {'GLDIRECT': '0'}, True, 0, 'GLDIRECT=0: the callback', False),
            ([], None, True, 0, 'no --same-host (the VM): the callback', False)):
        srv, c = run(args, env)
        setw(c, W_BOARD_PID, os.getpid())
        setw(c, W_NONCE_VA, G.VIRT + 4092)
        setw(c, W_NONCE, nonce)
        setw(c, W_AS_SEQ, 2 + seq)
        setw(c, W_AS_PID, 6 if in_place else 99)
        reads = choose(c, G.VIRT, G.VIRT + 2048)
        check((reads == 0) == want_direct and (want_direct or reads >= 1), '%s (%d read callbacks)' % (what, reads))
        c.put('MAGIC', 0)
        srv.wait(10)
    print('glserver_direct_test: %s' % ('ok' if not fails else 'FAIL'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

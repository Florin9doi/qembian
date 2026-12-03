#!/usr/bin/env python3
"""glserver SIGUSR2 (roadmap docs/research/n9-speed-roadmap.md step 4a): the SGX's drawing off and on while the phone
runs (no layer draws in compositions, no OpenVG fills; requests, replies and swaps stay), so uibench can set the phone
up with drawing on and measure with it off. 2026-12-02: with SYBORG_GL_SKIP_OP / SYBORG_GL_COMPOSE_SKIP from the start
the benchmark could not see the screen and tapped into the Clock app.
Checks (host GL; skips without one): the same composition three times on one server: drawn, after one SIGUSR2 not
drawn (the frame stays the clear colour), after a second one drawn again and equal to the first; the run's result is
0 every time (the protocol is unchanged); the server logs each switch.

    python3 tests/glserver_diag_skip_test.py
"""
import os, signal, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G
import glserver_cp_variants_test as CP

fails = 0


def check(cond, what):
    global fails
    fails += not cond
    print('  %s %s' % ('ok' if cond else 'FAIL', what))


def frame(c, cmds, SW, SH):
    b = struct.pack('<%dI' % len(cmds), *cmds)
    G.RAM[0:len(b)] = b
    seq0 = struct.unpack_from('<I', c.m, 4 * CP.W_FRAME_SEQ)[0]
    c.wr('BUF', G.PHYS); c.wr('LEN', len(b)); c.wr('OUT', G.PHYS + 0x8000); c.wr('OUTLEN', 64)
    c.wr('PID', 5); c.wr('FLAGS', 3)
    c.wr('EXEC', 1)
    res = c.rd('EXEC')
    t0 = time.time()
    while struct.unpack_from('<I', c.m, 4 * CP.W_FRAME_SEQ)[0] in (seq0, seq0 | 1) and time.time() - t0 < 2:
        time.sleep(0.01)
    return res, list(struct.unpack_from('<%dI' % (SW * SH), c.m, CP.GLCHAN_FRAME))


def main():
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    d = tempfile.mkdtemp()
    path = os.path.join(d, 'gl.chan')
    open(path, 'wb').truncate(G.BYTES)
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path],
                           stderr=open(path + '.err', 'w'), env=dict(os.environ, SYBORG_GL_ES2='1'))
    c = G.Chan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10:
        time.sleep(0.01)
    try:
        if not c.rd('CAPS') & 1:
            print('  SKIP: no host GL here')
            return 77
        cmds, ram, SW, SH = CP.commands()
        for o, data in ram.items():
            G.RAM[o:o + len(data)] = data
        r1, f1 = frame(c, cmds, SW, SH)
        srv.send_signal(signal.SIGUSR2)
        time.sleep(0.3)
        r2, f2 = frame(c, cmds, SW, SH)
        srv.send_signal(signal.SIGUSR2)
        time.sleep(0.3)
        r3, f3 = frame(c, cmds, SW, SH)
        check(r1 == r2 == r3 == 0, 'every run succeeds (%x %x %x)' % (r1, r2, r3))
        check(len(set(f1)) > 50, 'drawn: %d colours' % len(set(f1)))
        check(len(set(f2)) <= 2, 'after SIGUSR2 nothing is drawn: %d colours' % len(set(f2)))
        check(f3 == f1, 'after a second SIGUSR2 the same frame as the first')
        log = open(path + '.err').read()
        check(log.count('drawing skipped') == 1 and log.count('drawing on') == 1, 'the server logs both switches')
    finally:
        c.put('MAGIC', 0)
        try:
            srv.wait(10)
        except subprocess.TimeoutExpired:
            srv.kill()
    print('glserver_diag_skip_test: %s' % ('PASS' if not fails else '%d FAILED' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

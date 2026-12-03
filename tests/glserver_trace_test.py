#!/usr/bin/env python3
"""glserver's event trace (SYBORG_GL_TRACE=FILE, roadmap docs/research/n9-speed-roadmap.md step 2): the server keeps
its events (request begin/end, memory callbacks, window swaps, pacing, flips, presents, compositions) in a ring and
writes it to FILE when the phone's diagnosis word (phone.shm 0x80, the trigger of kn_efile's own GLTRACE/SCHEDTRACE
dump) changes, so one bump dumps both sides on one clock (CLOCK_MONOTONIC us, 32 bits).
Checks, on a real server (host GL; skips without one):
  - no dump at start (only a later bump of the word), and none without SYBORG_GL_TRACE;
  - after a kernel run with a composition: REQ / REQ_END pairs, the composition (COMPOSE with its owner), callbacks
    paired, times in order and on the caller's CLOCK_MONOTONIC;
  - the ring restarts after a dump (a second bump writes only the newer events).

    python3 tests/glserver_trace_test.py
"""
import os, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G
import glserver_cp_variants_test as CP

fails = 0


def check(cond, what):
    global fails
    fails += not cond
    print('  %s %s' % ('ok' if cond else 'FAIL', what))


def bump(shm, v):
    with open(shm, 'r+b') as f:
        f.seek(0x80)
        f.write(struct.pack('<I', v))


def wait_file(path, secs=3.0):
    t0 = time.time()
    while time.time() - t0 < secs:
        if os.path.exists(path) and os.path.getsize(path) > 0:
            time.sleep(0.05)                # written in one go; let it close
            return open(path).read().splitlines()
        time.sleep(0.02)
    return None


def now_us():
    return int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1e6) & 0xffffffff


def start(d, trace):
    path = os.path.join(d, 'gl.chan')
    open(path, 'wb').truncate(G.BYTES)
    shm = os.path.join(d, 'phone.shm')
    open(shm, 'wb').truncate(4 << 20)
    bump(shm, 7)                            # a value from before the server: no dump for it
    env = dict(os.environ, SYBORG_GL_ES2='1')
    if trace:
        env['SYBORG_GL_TRACE'] = os.path.join(d, 'trace.txt')
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path, '--quiet',
                            '--phone-shm', shm], stderr=open(path + '.err', 'w'), env=env)
    c = G.Chan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10:
        time.sleep(0.01)
    return srv, c, shm, path


def stop(srv, c):
    c.put('MAGIC', 0)
    try:
        srv.wait(10)
    except subprocess.TimeoutExpired:
        srv.kill()


def compose_run(c):
    cmds, ram, _, _ = CP.commands()
    for o, data in ram.items():
        G.RAM[o:o + len(data)] = data
    b = struct.pack('<%dI' % len(cmds), *cmds)
    G.RAM[0:len(b)] = b
    c.wr('BUF', G.PHYS); c.wr('LEN', len(b)); c.wr('OUT', G.PHYS + 0x8000); c.wr('OUTLEN', 64)
    c.wr('PID', 5); c.wr('FLAGS', 3)
    c.wr('EXEC', 1)
    return c.rd('EXEC')


def main():
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    d = tempfile.mkdtemp()
    srv, c, shm, path = start(d, True)
    trace = os.path.join(d, 'trace.txt')
    try:
        t_before = now_us()                 # every traced event comes after this (the CAPS read is the first)
        if not c.rd('CAPS') & 1:
            print('  SKIP: no host GL here')
            return 77
        time.sleep(0.2)
        check(not os.path.exists(trace), 'no dump at start (the word held a value already)')
        res = compose_run(c)
        t_after = now_us()
        bump(shm, 8)
        lines = wait_file(trace)
        check(lines is not None, 'a bump of phone.shm 0x80 writes the trace (%s lines)' % (len(lines) if lines else 0))
        lines = lines or []
        ev = []
        for l in lines:
            p = l.split()
            if len(p) == 4 and p[0] == 'GLS':
                s, us = p[1].split('.')
                ev.append(((int(s) * 1000000 + int(us)) & 0xffffffff, p[2], int(p[3], 16)))
        check(len(ev) == len(lines) and ev, 'every line is "GLS sec.usec NAME hexarg" (%d)' % len(ev))
        names = [e[1] for e in ev]
        check(res == 0, 'the run with the composition succeeded (%x)' % res)
        n_req, n_end = names.count('REQ'), names.count('REQ_END')
        check(n_req >= 9 and n_req == n_end, 'requests paired: %d REQ, %d REQ_END' % (n_req, n_end))
        alt = [n for n in names if n in ('REQ', 'REQ_END')]
        check(all(alt[i] == ('REQ' if i % 2 == 0 else 'REQ_END') for i in range(len(alt))),
              'REQ and REQ_END alternate (one request at a time)')
        comp = [e for e in ev if e[1] == 'COMPOSE']
        check(len(comp) == 1 and comp[0][2] == 5, 'the composition is traced with its owner (%s)' % comp)
        reqs = [e for e in ev if e[1] == 'REQ']
        check(any(e[2] & 0xff == G.REG['EXEC'] and not e[2] & 0x100 and e[2] >> 16 == 0 for e in reqs) and
              any(e[2] & 0xff == G.REG['EXEC'] and e[2] & 0x100 for e in reqs),
              'REQ names the register, read or write, and the process')
        check(names.count('CB') == names.count('CB_END') and names.count('CB') > 0,
              'memory callbacks paired (%d)' % names.count('CB'))
        ts = [e[0] for e in ev]
        check(all(b >= a for a, b in zip(ts, ts[1:])), 'times in order')
        check(all((t - t_before) & 0xffffffff <= (t_after - t_before) & 0xffffffff for t in ts),
              'times on the caller\'s CLOCK_MONOTONIC (inside the run: %u..%u)' % (t_before, t_after))
        os.remove(trace)
        c.rd('ID')
        bump(shm, 9)
        again = wait_file(trace) or []
        check(len(again) == 2 and again[0].split()[2] == 'REQ',
              'the ring restarts after a dump: the next one has only the newer request (%d lines)' % len(again))
    finally:
        stop(srv, c)

    d2 = tempfile.mkdtemp()
    srv, c, shm, path = start(d2, False)
    try:
        c.rd('ID')
        bump(shm, 8)
        time.sleep(0.5)
        check(not os.path.exists(os.path.join(d2, 'trace.txt')) and not [f for f in os.listdir(d2) if 'trace' in f],
              'without SYBORG_GL_TRACE: no trace file')
    finally:
        stop(srv, c)
    print('glserver_trace_test: %s' % ('PASS' if not fails else '%d FAILED' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

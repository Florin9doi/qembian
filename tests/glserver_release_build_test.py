#!/usr/bin/env python3
"""glserver's release build (SYGL_DIAG=0; owner 2026-12-02: "are the measurement things zero cost, or compiled out in
the release?"): scripts/build-glserver.sh GLSERVER_DIAG=0 compiles out the statistics, counts, per-command timing,
event trace, SIGUSR2 drawing skips and debug hooks of syborg_gl.c and glserver.c; the N9 bundle uses that build
(tools/hosted/n9/build-glserver.sh, DIAG=1 for measurement builds).
Checks: the diagnostic build holds the marker strings of that code and the release build none of them (the code is
gone, not just switched off); the release build draws a composition, and a SIGUSR2 (uibench --skipdraw against the
wrong build) neither kills it nor changes what it draws; asking it for a trace says it is a release build.

    python3 tests/glserver_release_build_test.py     (the drawing part needs a host GL; skipped without one)
"""
import os, signal, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G
import glserver_cp_variants_test as CP
import glserver_diag_skip_test as DS

fails = 0
MARKERS = [b'diagnostic: drawing', b'counts per frame', b'SYBORG_GL_COMPOSE_SKIP', b'SYBORG_GL_CHECK_TEX',
           b'host ms by command', b'SYBORG_GL_FINISH_EACH', b'SYBORG_GL_DUMP_LAYERS', b'SYBORG_GL_SKIP_FULLCOPY',
           b'GLS %u.%06u', b'KICKTOT', b'SYBORG_GL_X_KICKLOG', b'qk_counts', b'qk_wait_ns']


def check(cond, what):
    global fails
    fails += not cond
    print('  %s %s' % ('ok' if cond else 'FAIL', what))


def build(out, diag):
    env = dict(os.environ, GLSERVER_OUT=out, GLSERVER_DIAG=str(diag))
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True, env=env)
    if r.returncode:
        print(r.stdout + r.stderr)
    return r.returncode == 0


def main():
    base = os.path.join(ROOT, 'build/tests/glserver-release')
    rel, dia = os.path.join(base, 'release'), os.path.join(base, 'diag')
    if not build(rel, 0) or not build(dia, 1):
        return 1
    brel = open(os.path.join(rel, 'glserver'), 'rb').read()
    bdia = open(os.path.join(dia, 'glserver'), 'rb').read()
    for m in MARKERS:
        check(m in bdia and m not in brel, '%s: in the diagnostic build only' % m.decode())
    d = tempfile.mkdtemp()
    path = os.path.join(d, 'gl.chan')
    open(path, 'wb').truncate(G.BYTES)
    srv = subprocess.Popen([os.path.join(rel, 'glserver'), '--chan', path], stderr=open(path + '.err', 'w'),
                           env=dict(os.environ, SYBORG_GL_ES2='1', SYBORG_GL_TRACE=os.path.join(d, 't.txt')))
    c = G.Chan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10:
        time.sleep(0.01)
    try:
        if not c.rd('CAPS') & 1:
            print('  SKIP (drawing part): no host GL here')
        else:
            cmds, ram, SW, SH = CP.commands()
            for o, data in ram.items():
                G.RAM[o:o + len(data)] = data
            r1, f1 = DS.frame(c, cmds, SW, SH)
            srv.send_signal(signal.SIGUSR2)
            time.sleep(0.3)
            check(srv.poll() is None, 'a SIGUSR2 does not kill the release build')
            r2, f2 = DS.frame(c, cmds, SW, SH)
            check(r1 == r2 == 0 and len(set(f1)) > 50 and f2 == f1,
                  'it draws the composition, the same after the signal (%d colours)' % len(set(f1)))
    finally:
        c.put('MAGIC', 0)
        try:
            srv.wait(10)
        except subprocess.TimeoutExpired:
            srv.kill()
    log = open(path + '.err').read()
    check('release build' in log, 'asked for a trace, it says it is a release build')
    print('glserver_release_build_test: %s' % ('PASS' if not fails else '%d FAILED' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

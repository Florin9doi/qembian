#!/usr/bin/env python3
"""glserver --rt-priority N (2026-12-03, Nokia N9: the GL server in SCHED_FIFO so a request's bell hands it the one
CPU at once; platform/hosts/nokia-n9.toml [glserver] rt_priority). Checks on a real server (host GL not needed:
the channel only):
  - the server comes up and serves with --rt-priority whatever the outcome: FIFO when allowed, else it says why
    (no privilege, or the kernel's RT throttling off: it never runs real-time without throttling) and stays in the
    normal class;
  - when it reports FIFO, the kernel agrees (/proc/PID/sched policy 1), and RT throttling is on;
  - when this host's throttling is off (runtime >= period), it refuses.

    python3 tests/glserver_rt_priority_test.py
"""
import os, re, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G

fails = 0


def check(cond, what):
    global fails
    fails += not cond
    print('  %s %s' % ('ok' if cond else 'FAIL', what))


def rd(path):
    try:
        return int(open(path).read().split()[0])
    except (OSError, ValueError, IndexError):
        return None


def main():
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    d = tempfile.mkdtemp()
    path = os.path.join(d, 'gl.chan')
    open(path, 'wb').truncate(G.BYTES)
    err = path + '.err'
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path, '--rt-priority', '10'],
                           stderr=open(err, 'w'))
    c = G.Chan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10 and srv.poll() is None:
        time.sleep(0.01)
    up = c.get('UP') == 1
    policy = None
    try:
        for line in open('/proc/%d/sched' % srv.pid):
            if line.startswith('policy'):
                policy = int(line.split(':')[1])
    except OSError:
        pass
    c.put('MAGIC', 0)
    try:
        srv.wait(10)
    except subprocess.TimeoutExpired:
        srv.kill()
    log = open(err).read()
    check(up, 'the server comes up with --rt-priority')
    fifo = 'SCHED_FIFO priority 10' in log
    refused = re.search(r'--rt-priority 10 (refused|: )', log) is not None
    check(fifo or refused, 'it reports FIFO or why not: %r' % [l for l in log.splitlines() if 'rt-priority' in l or 'FIFO' in l])
    rt, per = rd('/proc/sys/kernel/sched_rt_runtime_us'), rd('/proc/sys/kernel/sched_rt_period_us')
    throttled = rt is not None and per and 0 <= rt < per
    if fifo:
        check(throttled, 'FIFO only with RT throttling on (%s of %s)' % (rt, per))
        if policy is not None:
            check(policy == 1, 'the kernel has the server in SCHED_FIFO (policy %s)' % policy)
    if not throttled:
        check('refused' in log, 'throttling off on this host: refused')
    print('glserver_rt_priority_test: %s' % ('PASS' if not fails else '%d FAILED' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

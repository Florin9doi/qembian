#!/usr/bin/env python3
"""tools/hosted/n9/frametrace.py on a made-up trace whose answer is known (roadmap step 2): a phone.log diagnosis dump
(THREADMAP, SCHED, GLREQ in us) and a GL server trace (GLS) with two frames (three compositions):

  frame 1, 0-100 ms: thread A runs 0-30; A asks GL at 30 (answered at 70) and spins 0.5 ms, then the null thread;
    the server takes the request 31-69, inside it the window swap 40-60; thread B runs 45-50 (overlaps the swap) and
    leaves while A's request is open, its own request starts 70.2 (GlLock waiter: 50 -> 70.2); A runs 70-80; null
    80-100.
    -> RUN_GUEST 30 + 5 + 10 = 45 (A's spin is not work), RUN_SRV 9 + 9 = 18, W_GPU 20 - 5 = 15, W_HOP 1 + 1 = 2
       (30-31 nobody, 69-70 answered, A not back), W_GUEST 20; W_LOCK 20.2 (beside the classes)
  frame 2, 100-200 ms: the null thread only -> W_GUEST 100.
The clock is 32-bit us near a wrap (the rings keep the low 32 bits): the times cross 2^32 in frame 2.

    python3 tests/n9_frametrace_test.py
"""
import json, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
fails = 0


def check(cond, what):
    global fails
    fails += not cond
    print('  %s %s' % ('ok' if cond else 'FAIL', what))


BASE = (1 << 32) - 150000          # frame 2 crosses the 32-bit wrap
A, B, N = 0x1000, 0x2000, 0x3000


def ts(ms):
    v = (BASE + int(round(ms * 1000))) & 0xffffffff
    return '%u.%06u' % (v // 1000000, v % 1000000)


def write(d):
    ph = ['noise before the dump', 'PHONEDIAG begin',
          'THREADMAP %08x app.exe::A' % A, 'THREADMAP %08x app.exe::B' % B, 'THREADMAP %08x ekern.exe::Null' % N]
    sched = [(0, N, A), (30.5, A, N), (45, N, B), (50, B, N), (70, N, A), (80, A, N), (200, N, N)]
    ph += ['SCHED %s %08x %08x' % (ts(t), f, to) for t, f, to in sched]
    ph += ['GLREQ %s 40000 us reg 7 write blocked thread %08x' % (ts(30), A),
           'GLREQ %s 100 us reg 7 write thread %08x' % (ts(70.2), B)]
    ph.append('PHONEDIAG end')
    gls = [(-1, 'COMPOSE', 5), (0, 'COMPOSE', 5), (31, 'REQ', 7), (40, 'SWAP', 0), (60, 'SWAP_END', 0),
           (69, 'REQ_END', 1), (70.2, 'REQ', 7), (70.3, 'REQ_END', 2), (100, 'COMPOSE', 5), (200, 'COMPOSE', 5)]
    gl = ['GLS %s %s %x' % (ts(t), n, a) for t, n, a in gls]
    p1, p2 = os.path.join(d, 'phone.log'), os.path.join(d, 'gl-trace.txt')
    open(p1, 'w').write('\n'.join(ph) + '\n')
    open(p2, 'w').write('\n'.join(gl) + '\n')
    return p1, p2


# --present-thread and --hwperf (2026-12-03): frames 0-50 and 50-100 ms (compositions at -1, 0, 50, 100):
#   frame 1: thread A runs 0-10, asks GL 10-40 (blocked): the server's request 11-39 holds a slot wait 15-25; the
#     present thread swaps 40-48 while only the null thread runs and no request is open; null until 50.
#     -> RUN_GUEST 10, W_HOP 1 + 1 = 2 (10-11, 39-40), W_SLOT 10, RUN_SRV 18, W_PT 8, W_GUEST 2
#   frame 2: null only, W_GUEST 50.
#   The GPU (HWPerf): 3D 15-25 (inside the slot wait) and 41-47 (inside the present swap): 16 ms busy in frame 1.
#   The SGX counter runs 12.2 counts per us and wraps at 2^32 inside the run; the HWT reads lag their entries by
#   0.4-1.5 ms (the smallest lag sets the offset: the GPU runs land up to 0.4 ms late, inside the method's error).
def write_pt(d):
    ph = ['PHONEDIAG begin', 'THREADMAP %08x app.exe::A' % A, 'THREADMAP %08x ekern.exe::Null' % N]
    sched = [(-0.5, N, A), (10.2, A, N), (40, N, A), (40.1, A, N), (110, N, N)]
    ph += ['SCHED %s %08x %08x' % (ts(t), f, to) for t, f, to in sched]
    ph += ['GLREQ %s 30000 us reg 7 write blocked thread %08x' % (ts(10), A), 'PHONEDIAG end']
    gls = [(-1, 'COMPOSE', 5), (0, 'COMPOSE', 5), (11, 'REQ', 7), (15, 'SLOT_WAIT', 0), (25, 'SLOT_WAIT_END', 0),
           (39, 'REQ_END', 1), (39.5, 'PT_JOB', 1), (40, 'SWAP', 1), (48, 'SWAP_END', 1), (48.2, 'PT_DONE', 1),
           (50, 'COMPOSE', 5), (100, 'COMPOSE', 5), (105, 'REQ', 7), (105.1, 'REQ_END', 0)]
    gl = ['GLS %s %s %x' % (ts(t), n, a) for t, n, a in gls]
    rate, c0 = 12.2, (1 << 32) - int(30000 * 12.2)       # the counter wraps 30 ms into the run (-> at 0 ms here)
    host0 = (2 << 32) + BASE                           # 64-bit host us whose low 32 bits are the rings' BASE

    def cnt(ms):
        return int(c0 + (ms + 30) * 1000 * rate) & 0xffffffff
    hw = []
    for a, b in ((15, 25), (41, 47)):
        hw += ['HWP %u start 3D 1 99 0001 0 0' % cnt(a), 'HWP %u end 3D 1 99 0001 0 0' % cnt(b)]
    hwt = [('HWT %u %u 200000000' % (host0 + int((ms + lag) * 1000), cnt(ms))) for ms, lag in
           ((-20, 0.9), (26, 0.4), (48, 1.5), (90, 0.7))]
    lines = [hwt[0], hw[0], hw[1], hwt[1], hw[2], hw[3], hwt[2], hwt[3]]
    p1, p2, p3 = (os.path.join(d, n) for n in ('pt-phone.log', 'pt-gl.txt', 'pt-hwp.txt'))
    open(p1, 'w').write('\n'.join(ph) + '\n')
    open(p2, 'w').write('\n'.join(gl) + '\n')
    open(p3, 'w').write('\n'.join(lines) + '\n')
    return p1, p2, p3


def present_thread_case(d):
    p1, p2, p3 = write_pt(d)
    js = os.path.join(d, 'pt.json')
    r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/hosted/n9/frametrace.py'), p1, p2, '--frames',
                        '--hwperf=' + p3, '--json=' + js], capture_output=True, text=True)
    out = r.stdout
    check(r.returncode == 0, 'present thread case runs (%s)' % (r.stderr.strip()[-300:] or out[-300:]))
    fr = [l for l in out.splitlines() if re.match(r'frame +[0-9]', l)]
    check(len(fr) == 2, 'present thread case: two frames (%d)' % len(fr))
    if len(fr) == 2:
        val = lambda line, k: float((re.search(r'\b%s ([0-9.]+)' % k, line) or [0, 0])[1])
        want = {'RUN_GUEST': 10, 'W_HOP': 2, 'W_SLOT': 10, 'RUN_SRV': 18, 'W_PT': 8, 'W_GUEST': 2}
        for k, v in want.items():
            check(abs(val(fr[0], k) - v) <= 0.3, 'present thread frame 1 %s %.1f ms (want %d)' % (k, val(fr[0], k), v))
        check(val(fr[0], 'W_GPU') == 0, 'the present thread\'s swap is not the server thread\'s (W_GPU 0)')
        check(abs(val(fr[0], 'gpu') - 16) <= 0.3, 'GPU busy 16 ms in frame 1 through the wrapped counter (%.1f)'
              % val(fr[0], 'gpu'))
        check(abs(val(fr[1], 'W_GUEST') - 50) <= 0.3, 'present thread frame 2 all W_GUEST')
    m = re.search(r'^W_SLOT .* +(\d+)%$', out, re.M)
    check(m is not None and int(m.group(1)) >= 90, 'the slot wait had the GPU busy (gpu column %s%%, >= 90)'
          % (m.group(1) if m else '?'))
    try:
        ev = json.load(open(js))['traceEvents']
        names = {e.get('name') for e in ev}
        check({'run', 'present swap', 'slot wait', '3D', 'COMPOSE'} <= names, 'timeline has runs, present swaps, '
              'slot waits, GPU runs and compositions')
    except Exception as e:
        check(False, 'timeline JSON readable (%s)' % e)


def main():
    d = tempfile.mkdtemp()
    present_thread_case(d)
    p1, p2 = write(d)
    r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/hosted/n9/frametrace.py'), p1, p2, '--frames'],
                       capture_output=True, text=True)
    out = r.stdout
    check(r.returncode == 0, 'runs (%s)' % r.stderr.strip()[-200:])
    fr = [l for l in out.splitlines() if re.match(r'frame +[0-9]', l)]
    check(len(fr) == 2, 'two frames between the compositions in the common window (%d)' % len(fr))

    def val(line, k):
        m = re.search(r'\b%s ([0-9.]+)' % k, line)
        return float(m.group(1)) if m else 0.0

    if len(fr) == 2:
        f1, f2 = fr
        want = {'RUN_GUEST': 45, 'RUN_SRV': 18, 'W_GPU': 15, 'W_HOP': 2, 'W_GUEST': 20}
        for k, v in want.items():
            check(abs(val(f1, k) - v) <= 0.3, 'frame 1 %s %.1f ms (want %d)' % (k, val(f1, k), v))
        check(abs(val(f1, 'lock') - 20.2) <= 0.3, 'frame 1 GlLock wait %.1f ms (want 20.2)' % val(f1, 'lock'))
        check(val(f1, 'W_PACE') == 0 and val(f1, 'W_CB') == 0, 'no pacing or callback time in frame 1')
        check(abs(val(f2, 'W_GUEST') - 100) <= 0.3 and val(f2, 'RUN_GUEST') == 0,
              'frame 2 (across the 32-bit wrap) is all W_GUEST (%.1f)' % val(f2, 'W_GUEST'))
    check(re.search(r'W_GUEST +60\.0 ms +100\.0 ms', out) is not None, 'median and p90 (nearest rank) over the frames')
    check('app.exe::A' in out and 'GL round trips by thread' in out, 'threads are named from THREADMAP')
    print('n9_frametrace_test: %s' % ('PASS' if not fails else '%d FAILED' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

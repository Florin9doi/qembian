#!/usr/bin/env python3
"""frametrace: what each screen frame of the hosted 808 waited for (docs/research/n9-speed-roadmap.md step 2).

Merges, on one clock (CLOCK_MONOTONIC us, 32 bits), the board's rings from kn_efile's diagnosis dump (phone.log:
THREADMAP, SCHED = every EKA2 switch, GLREQ = every GL round trip; env SCHEDTRACE=1 GLTRACE=1) and the GL server's
ring (SYBORG_GL_TRACE file: requests, swaps, pacing, callbacks, flips, presents, compositions, the present thread's
jobs and the server's waits for a frame slot). One bump of phone.shm 0x80 dumps both. A frame is the time between two
compositions (COMPOSE: GCE's screen); each microsecond of it gets one class, first match wins:
  RUN_GUEST  an EKA2 thread runs that is not the null thread and not a requester waiting for its own GL answer
  W_GPU      the server's own thread is inside the window's eglSwapBuffers (without --present-thread)
  W_SLOT     the server's thread waits for a frame texture the present thread still presents (--present-thread:
             SLOT_WAIT; the GPU or the panel is a frame behind)
  W_PACE     the server sleeps to its swap grid (--vsync-hz)
  W_CB       the server waits for the board to serve a memory callback
  RUN_SRV    the server is inside a request (none of the above): GL work on the CPU, or a GL call waiting for the GPU
             inside the driver (the trace cannot tell those apart; --hwperf shows whether the GPU was busy)
  W_HOP      a GL request is open but neither side works on it (hand-overs: bell, helper, virtual IRQ, scheduling)
  W_PT       none of the above, the present thread is inside its eglSwapBuffers (the screen's GPU work, nobody waits)
  W_GUEST    nothing outstanding: the 808 waits for its own timer or input
W_LOCK (reported beside, overlapping the classes): a thread that left the CPU while another thread's GL request was
open and started its own request within 300 us of that one's end [inferred: GlLock is the only lock between them].
Linux time of other processes is not seen: the classes are the 808's and the server's view.

--hwperf=FILE (tools/hosted/n9/hwperf.c output, HWP + HWT lines, taken during the same run): the SGX's own TA / 3D /
TRANSFER runs on the same clock (HWT: the host clock beside the SGX counter); per frame the GPU's busy time, and per
class the share of it with the GPU busy ("gpu" column: a class spent with the GPU idle is not waiting for the GPU).
--json=FILE: the common window as a Chrome/Perfetto trace (open in ui.perfetto.dev or chrome://tracing): a track per
EKA2 thread (its runs and GL round trips), the server's thread (requests, callbacks, pacing, slot waits, swaps), the
present thread (frame jobs, swaps), the GPU (TA, 3D, transfer) and the compositions as markers.

    python3 tools/hosted/n9/frametrace.py PHONE_LOG GL_TRACE [--frames] [--max-ms=N] [--hwperf=FILE] [--json=FILE]
"""
import json, math, re, statistics, sys

CLASSES = ['RUN_GUEST', 'W_GPU', 'W_SLOT', 'W_PACE', 'W_CB', 'RUN_SRV', 'W_HOP', 'W_PT', 'W_GUEST']


def us_of(s):
    a, b = s.split('.')
    return int(a) * 1000000 + int(b.ljust(6, '0')[:6]) if len(b) == 6 else int(a) * 1000000 + int(b) * 1000


def parse_phone(path):
    """the last diagnosis dump: thread names, switches, GL round trips"""
    lines = open(path, errors='replace').read().splitlines()
    begin = max((i for i, l in enumerate(lines) if 'PHONEDIAG begin' in l), default=-1)
    names, sched, gl = {}, [], []
    for l in lines[begin + 1:]:
        if l.startswith('THREADMAP '):
            p = l.split(None, 2)
            names[int(p[1], 16)] = p[2] if len(p) > 2 else '?'
        elif l.startswith('SCHED '):
            p = l.split()
            sched.append((us_of(p[1]), int(p[2], 16), int(p[3], 16)))
        elif l.startswith('GLREQ '):
            m = re.match(r'GLREQ (\d+\.\d+) (\d+) us reg (\d+) (read|write)( blocked)? thread ([0-9a-f]+)', l)
            if m:
                gl.append((us_of(m.group(1)), int(m.group(2)), int(m.group(3)), m.group(4), bool(m.group(5)),
                           int(m.group(6), 16)))
    return names, sched, gl


def parse_server(path):
    ev = []
    for l in open(path, errors='replace'):
        p = l.split()
        if len(p) == 4 and p[0] == 'GLS':
            s, u = p[1].split('.')
            ev.append((int(s) * 1000000 + int(u), p[2], int(p[3], 16)))
    return ev


def parse_hwperf(path):
    """the SGX's runs [(op, host_us_start, host_us_end)] (64-bit host us) from hwperf.c's lines: the HWP clock field
    (SGX clocks / 16) mapped to the host clock by the HWT lines (host us at a read, the newest entry's clock field).
    Rate: the slope between the first and the last HWT. Offset: the smallest lag over all reads (an entry is read
    0-2 ms after it happened, so the read closest to its entry is the truest) [inferred]."""
    # one 32-bit counter in both kinds of line, made monotonic in the order the lines were written
    merged, base, last = [], 0, None
    order = []
    for l in open(path, errors='replace'):
        p = l.split()
        if len(p) >= 3 and p[0] == 'HWT':
            order.append(('t', int(p[1]), int(p[2]), None, None))
        elif len(p) >= 4 and p[0] == 'HWP':
            order.append(('p', None, int(p[1]), p[2], p[3]))
    for kind, u, c, se, op in order:
        if last is not None and c < last and last - c > 1 << 31:
            base += 1 << 32
        last = c
        merged.append((kind, u, c + base, se, op))
    t = [(u, c) for kind, u, c, se, op in merged if kind == 't']
    if len(t) < 2:
        return []
    rate = (t[-1][1] - t[0][1]) / float(t[-1][0] - t[0][0]) if t[-1][0] > t[0][0] else 0
    if rate <= 0:
        return []
    off = min(u - (c - t[0][1]) / rate for u, c in t)
    runs, open_at = [], {}
    for kind, u, c, se, op in merged:
        if kind != 'p' or op not in ('TA', '3D', 'TRANSFER', 'SPM'):
            continue
        h = off + (c - t[0][1]) / rate
        if se == 'start':
            open_at[op] = h
        elif op in open_at:
            runs.append((op, open_at.pop(op), h))
    return runs


def unwrap(t, ref):
    """a 32-bit us time near ref (the rings keep the low 32 bits of CLOCK_MONOTONIC us)"""
    d = (t - ref) & 0xffffffff
    return ref + d - (1 << 32 if d >= 1 << 31 else 0)


def intervals(ev, begin, end, ref, arg=None):
    """(start, end) pairs of begin/end events (arg: only events with that argument)"""
    out, open_at = [], None
    for t, n, a in ev:
        if arg is not None and a != arg and n in (begin, end):
            continue
        if n == begin:
            open_at = unwrap(t, ref)
        elif n == end and open_at is not None:
            out.append((open_at, unwrap(t, ref)))
            open_at = None
    return out


def merge(ivs):
    """sorted intervals, overlapping ones joined"""
    out = []
    for a, b in sorted(ivs):
        if out and a <= out[-1][1]:
            out[-1] = (out[-1][0], max(out[-1][1], b))
        else:
            out.append((a, b))
    return out


def covered(ivs):
    """sorted (start, end) list -> lookup by time"""
    ivs.sort()
    return ivs


def in_any(ivs, t, hint):
    """is t inside one of the sorted intervals; hint: a moving index (times are visited in order)"""
    i = hint[0]
    while i < len(ivs) and ivs[i][1] <= t:
        i += 1
    hint[0] = i
    return i < len(ivs) and ivs[i][0] <= t


def write_json(path, lo, hi, names, run_at, gl, sev_iv, gpu, comps):
    """Chrome trace events (us): pid 1 the 808's EKA2 threads, pid 2 the GL server, pid 3 the GPU"""
    ev = [{'ph': 'M', 'pid': 1, 'name': 'process_name', 'args': {'name': '808 (EKA2 threads)'}},
          {'ph': 'M', 'pid': 2, 'name': 'process_name', 'args': {'name': 'GL server'}},
          {'ph': 'M', 'pid': 3, 'name': 'process_name', 'args': {'name': 'SGX530'}},
          {'ph': 'M', 'pid': 2, 'tid': 1, 'name': 'thread_name', 'args': {'name': 'server thread'}},
          {'ph': 'M', 'pid': 2, 'tid': 2, 'name': 'thread_name', 'args': {'name': 'present thread'}}]
    tids = {}

    def tid(th):
        if th not in tids:
            tids[th] = len(tids) + 1
            ev.append({'ph': 'M', 'pid': 1, 'tid': tids[th], 'name': 'thread_name',
                       'args': {'name': names.get(th, '%08x' % th)}})
        return tids[th]

    def span(pid, t, name, a, b, cat):
        if b > lo and a < hi:
            ev.append({'ph': 'X', 'pid': pid, 'tid': t, 'name': name, 'cat': cat, 'ts': max(a, lo) - lo,
                       'dur': max(1, min(b, hi) - max(a, lo))})
    for i in range(len(run_at) - 1):
        t0, th = run_at[i]
        if th and 'null' not in names.get(th, '').lower():
            span(1, tid(th), 'run', t0, run_at[i + 1][0], 'cpu')
    for t, d, r, op, b, th in gl:
        span(1, tid(th), 'GL reg %d %s' % (r, op), t, t + d, 'gl')
    for name, (t, ivs) in sev_iv.items():
        for a, b in ivs:
            span(2, t, name, a, b, 'server')
    for op, a, b in gpu:
        span(3, {'TA': 1, '3D': 2, 'SPM': 2, 'TRANSFER': 3}[op], op, a, b, 'gpu')
    for c in comps:
        if lo <= c <= hi:
            ev.append({'ph': 'i', 'pid': 2, 'tid': 1, 'name': 'COMPOSE', 's': 'g', 'ts': c - lo})
    json.dump({'traceEvents': ev, 'displayTimeUnit': 'ms'}, open(path, 'w'))


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    opt = dict(a[2:].split('=', 1) for a in sys.argv[1:] if a.startswith('--') and '=' in a)
    if len(args) != 2:
        print(__doc__)
        return 2
    names, sched, gl = parse_phone(args[0])
    sev = parse_server(args[1])
    if not sched or not sev:
        print('frametrace: no SCHED lines (%d) or no server events (%d): SCHEDTRACE=1 GLTRACE=1 and SYBORG_GL_TRACE '
              'set, and phone.shm 0x80 bumped?' % (len(sched), len(sev)))
        return 1
    ref = sev[0][0]
    sched = [(unwrap(t, ref), f, to) for t, f, to in sched]
    gl = [(unwrap(t, ref), d, r, op, b, th) for t, d, r, op, b, th in gl]
    srv_req = covered(intervals(sev, 'REQ', 'REQ_END', ref))
    swap = covered(intervals(sev, 'SWAP', 'SWAP_END', ref, 0))        # the server's own thread
    ptswap = covered(intervals(sev, 'SWAP', 'SWAP_END', ref, 1))      # the present thread
    slot = covered(intervals(sev, 'SLOT_WAIT', 'SLOT_WAIT_END', ref))
    ptjob = covered(intervals(sev, 'PT_JOB', 'PT_DONE', ref))
    pace = covered(intervals(sev, 'PACE', 'PACE_END', ref))
    cb = covered(intervals(sev, 'CB', 'CB_END', ref))
    greq = covered([(t, t + d) for t, d, r, op, b, th in gl])
    req_thread = sorted((t, t + d, th) for t, d, r, op, b, th in gl)
    comps = [unwrap(t, ref) for t, n, a in sev if n == 'COMPOSE']
    gpu = []
    if opt.get('hwperf'):
        gpu = sorted((op, unwrap(int(a) & 0xffffffff, ref), unwrap(int(a) & 0xffffffff, ref) + (b - a))
                     for op, a, b in parse_hwperf(opt['hwperf']))
        if not gpu:
            print('frametrace: no GPU runs in %s (HWP lines and two HWT lines needed)' % opt['hwperf'])
    gpu_iv = merge([(a, b) for op, a, b in gpu])
    # the window both rings cover
    # (the GL ring bounds it only once it wrapped: 4096 round trips; before that, no line means no request)
    lo = max(sched[0][0], unwrap(sev[0][0], ref), gl[0][0] if len(gl) >= 4096 else -(1 << 62))
    hi = min(sched[-1][0], unwrap(sev[-1][0], ref))
    if gpu:
        glo, ghi = gpu[0][1], max(b for op, a, b in gpu)
        if ghi < lo or glo > hi:
            print('frametrace: the GPU runs (%.1f s) do not overlap the rings\' window: clocks differ? (ignored)' %
                  ((ghi - glo) / 1e6))
            gpu, gpu_iv = [], []
    comps = [c for c in comps if lo <= c <= hi]
    if len(comps) < 3:
        print('frametrace: %d compositions in the common window (%.1f s): nothing to divide' % (len(comps), (hi - lo) / 1e6))
        return 1
    null_ids = {k for k, v in names.items() if 'null' in v.lower()}
    # the running EKA2 thread at time t: the last switch's target
    run_at = [(t, to) for t, f, to in sched]

    def classify(t, h):
        while h['s'] + 1 < len(run_at) and run_at[h['s'] + 1][0] <= t:
            h['s'] += 1
        cur = run_at[h['s']][1]
        while h['r'] < len(req_thread) and req_thread[h['r']][1] <= t:
            h['r'] += 1
        waiting_self = any(a <= t < b and th == cur for a, b, th in req_thread[h['r']:h['r'] + 4])
        if cur not in null_ids and cur != 0 and not waiting_self:
            return 'RUN_GUEST'
        if in_any(swap, t, h['sw']):
            return 'W_GPU'
        if in_any(slot, t, h['sl']):
            return 'W_SLOT'
        if in_any(pace, t, h['pa']):
            return 'W_PACE'
        if in_any(cb, t, h['cb']):
            return 'W_CB'
        if in_any(srv_req, t, h['rq']):
            return 'RUN_SRV'
        if in_any(greq, t, h['gr']):
            return 'W_HOP'
        if in_any(ptswap, t, h['pt']):
            return 'W_PT'
        return 'W_GUEST'

    # W_LOCK: a thread switched out while another's request was open, its own request starting <= 300 us after that end
    lock_waits = []
    outs = {}
    for t, f, to in sched:
        outs.setdefault(f, []).append(t)
    for i, (t, d, r, op, b, th) in enumerate(gl):
        prev = [x for x in req_thread if x[1] <= t and x[1] >= t - 300 and x[2] != th]
        if not prev:
            continue
        a, e, other = prev[-1]
        so = [x for x in outs.get(th, []) if a <= x < e]
        if so:
            lock_waits.append((so[0], t, th))

    frames = []
    step = 50                                   # us per sample: the 32 kHz clock is ~31 us
    for k in range(len(comps) - 1):
        a, b = comps[k], comps[k + 1]
        h = {'s': 0, 'r': 0, 'sw': [0], 'sl': [0], 'pa': [0], 'cb': [0], 'rq': [0], 'gr': [0], 'pt': [0], 'g': [0]}
        while h['s'] + 1 < len(run_at) and run_at[h['s'] + 1][0] <= a:
            h['s'] += 1
        cnt = dict.fromkeys(CLASSES, 0)
        gb = dict.fromkeys(CLASSES, 0)          # of each class, the time the GPU was busy
        t = a
        while t < b:
            c = classify(t, h)
            cnt[c] += step
            if gpu_iv and in_any(gpu_iv, t, h['g']):
                gb[c] += step
            t += step
        lw = sum(min(e, b) - max(s, a) for s, e, th in lock_waits if e > a and s < b)
        frames.append((a, b, cnt, lw, gb))
    maxms = float(opt['max-ms']) if 'max-ms' in opt else None
    if maxms:                                   # --max-ms=N: only frames up to N ms (a still screen is not a frame)
        n0 = len(frames)
        frames = [f for f in frames if f[1] - f[0] <= maxms * 1000]
        print('frametrace: %d of %d frames up to %g ms' % (len(frames), n0, maxms))
    ms = lambda v: v / 1000.0
    p90 = lambda v: sorted(v)[max(0, math.ceil(0.9 * len(v)) - 1)]     # nearest rank
    print('frametrace: %d frames in %.2f s (%.1f fps), %d EKA2 switches, %d GL round trips, %d server events%s' %
          (len(frames), (comps[-1] - comps[0]) / 1e6, len(frames) / ((comps[-1] - comps[0]) / 1e6), len(sched), len(gl),
           len(sev), ', %d GPU runs' % len(gpu) if gpu else ''))
    durs = [f[1] - f[0] for f in frames]
    print('frame time: median %.1f ms, p90 %.1f ms, max %.1f ms' % (ms(statistics.median(durs)),
          ms(p90(durs)), ms(max(durs))))
    print('%-10s %8s %8s %8s%s' % ('class', 'median', 'p90', 'share', '   gpu' if gpu else ''))
    tot = sum(durs)
    for c in CLASSES + ['W_LOCK']:
        v = [f[2][c] if c != 'W_LOCK' else f[3] for f in frames]
        g = ''
        if gpu and c != 'W_LOCK':
            sv = sum(v)
            g = '   %3.0f%%' % (100.0 * sum(f[4][c] for f in frames) / sv) if sv else '      -'
        print('%-10s %6.1f ms %6.1f ms %6.0f%%%s' % (c, ms(statistics.median(v)), ms(p90(v)), 100.0 * sum(v) / tot, g))
    if gpu:
        busy = [sum(f[4].values()) for f in frames]
        print('GPU busy per frame: median %.1f ms, p90 %.1f ms (%.0f%% of the frames\' time)' %
              (ms(statistics.median(busy)), ms(p90(busy)), 100.0 * sum(busy) / tot))
        per = {}
        for op, a, b in gpu:
            if comps[0] <= a < comps[-1]:
                per[op] = per.get(op, 0) + b - a
        print('GPU runs per frame: ' + ', '.join('%s %.1f ms' % (op, ms(v) / len(frames)) for op, v in sorted(per.items())))
    # who ran (guest threads) and who requested GL, over the frames
    first, last = comps[0], comps[-1]
    by = {}
    for i in range(len(run_at) - 1):
        t0, th = run_at[i]
        t1 = run_at[i + 1][0]
        if t1 <= first or t0 >= last:
            continue
        by[th] = by.get(th, 0) + min(t1, last) - max(t0, first)
    print('EKA2 threads on the CPU (top 8, share of the frames\' time):')
    for th, v in sorted(by.items(), key=lambda x: -x[1])[:8]:
        print('  %5.1f%%  %s' % (100.0 * v / (last - first), names.get(th, '%08x' % th)))
    rq = {}
    for t, d, r, op, b, th in gl:
        if first <= t < last:
            n, s = rq.get(th, (0, 0))
            rq[th] = (n + 1, s + d)
    print('GL round trips by thread (count per frame, ms per frame):')
    for th, (n, s) in sorted(rq.items(), key=lambda x: -x[1][1])[:6]:
        print('  %5.1f  %6.2f ms  %s' % (n / len(frames), ms(s) / len(frames), names.get(th, '%08x' % th)))
    if ptjob:
        pj = [b - a for a, b in ptjob if first <= a < last]
        if pj:
            print('present thread: %d frame jobs, median %.1f ms from taking a frame to its flip queued' %
                  (len(pj), ms(statistics.median(pj))))
    if '--frames' in sys.argv:
        for a, b, c, lw, gb in frames:
            print('frame %8.1f ms  %s  lock %.1f%s' % (ms(b - a), ' '.join('%s %.1f' % (k, ms(v)) for k, v in c.items() if v),
                                                       ms(lw), '  gpu %.1f' % ms(sum(gb.values())) if gpu else ''))
    if opt.get('json'):
        write_json(opt['json'], first, last, names, run_at, gl,
                   {'request': (1, srv_req), 'callback': (1, cb), 'pace': (1, pace), 'slot wait': (1, slot),
                    'swap': (1, swap), 'frame job': (2, ptjob), 'present swap': (2, ptswap)}, gpu, comps)
        print('frametrace: timeline in %s (ui.perfetto.dev)' % opt['json'])
    return 0


if __name__ == '__main__':
    sys.exit(main())

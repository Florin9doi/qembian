#!/usr/bin/env python3
"""frametl: the frame timeline of the hosted 808 on the N9, from the PC (plan: docs/research/n9-frame-timeline-plan.md).
Where each scroll frame's time goes, on one clock: the 808's EKA2 threads and GL round trips (kernel rings), the GL
server's thread and its present thread (server ring), the SGX's own runs (HWPerf). Every probe takes CPU from the frame
it measures (one core), so each can be switched on alone and priced against the untraced release build.

    python3 tools/hosted/n9/frametl.py setup
        push the measurement GL server (glserver-tl), hwperf, frametl.sh, uibench.sh
    python3 tools/hosted/n9/frametl.py start [--probes=kernel,server,gpu|none] [--build=release|diag]
        restart the 808 with those probes (default all; the build defaults to diag when the server probe is on, else
        release: glserver-pt) and wait until it settles; the next run starts with a warm-up
    python3 tools/hosted/n9/frametl.py run LABEL [--n=K]
        K measured scrolls (default 1: LABEL, else LABEL-1..K), each pulled to build/n9/frametl/<label>/ and analysed
        (report.txt; with kernel+server probes also frames.txt and timeline.json for ui.perfetto.dev)
    python3 tools/hosted/n9/frametl.py analyse LABEL      the analysis again on pulled files
    python3 tools/hosted/n9/frametl.py overhead [PREFIX]  fps per (build, probes) set: n, mean, sd, 95% interval, and
                                                         the cost against the release build with no probe
    python3 tools/hosted/n9/frametl.py restore            back to the release GL server, no probes
The 808 restarts take ~5 minutes each (settling).
"""
import base64, gzip, math, os, re, statistics, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
N9 = os.path.join(ROOT, 'tools/hosted/n9')
OUT = os.path.join(ROOT, 'build/n9/frametl')
KN = os.path.join(ROOT, 'build/n9/deployed/kn_efile')
RUNQ = '/mnt/q/root/run/qembian'
BUILDS = {'release': 'pt', 'diag': 'tl'}
PROBES = ('kernel', 'server', 'gpu')


def sh(cmd, t=30):
    r = subprocess.run([sys.executable, os.path.join(N9, 'n9sh.py'), cmd, str(t)], capture_output=True, text=True,
                       timeout=t + 30)
    return r.stdout.replace('\r', '')


def push(dest, *files):
    subprocess.run([sys.executable, os.path.join(N9, 'pushfiles.py'), dest] + list(files), capture_output=True,
                   timeout=120)


def pull(path):
    out = sh('gzip -c %s | base64' % path, 120)
    b64 = ''.join(l for l in out.splitlines() if l and all(c.isalnum() or c in '+/=' for c in l))
    return gzip.decompress(base64.b64decode(b64)) if b64 else b''


def counters():
    """uibench's CTR string (the kernel counters at nm addresses of the deployed kn_efile)"""
    sys.path.insert(0, N9)
    import uibench
    return uibench.ctr_string(KN)


def restart(build, glxenv='', phoneenv=''):
    """the 808 on GL server glserver-BUILD with these extra environments; wait until the boot settles"""
    print(sh("cd /mnt/q/bundle; sh start.sh stop; cp -p glserver/glserver-%s glserver/glserver && "
             "(GLXENV='%s' PHONEENV='%s' sh start.sh > /tmp/start.out 2>&1 < /dev/null &); echo started %s"
             % (build, glxenv, phoneenv, build), 60).strip().splitlines()[-1:])
    t0 = time.time()
    while True:
        time.sleep(10)
        load = sh('cut -d" " -f1 /proc/loadavg', 15).strip().splitlines()
        try:
            l = float(load[-1])
        except (ValueError, IndexError):
            l = 99
        if time.time() - t0 > 90 and l < 1.0:
            print('frametl: settled at %.0f s (load %.2f)' % (time.time() - t0, l))
            return True
        if time.time() - t0 > 480:
            print('frametl: not settled at %.0f s (load %.2f): check %s/phone.log' % (time.time() - t0, l, RUNQ))
            return False


def read(d, f):
    p = os.path.join(d, f)
    return open(p, errors='replace').read() if os.path.exists(p) else ''


def run_info(d):
    """(build, probes, fps, frames, seconds, counters per s) of a pulled run"""
    clocks, ub = read(d, 'clocks.txt'), read(d, 'uibench.txt')
    m = re.search(r'^probes (.*)$', clocks, re.M)
    probes = tuple(sorted(p for p in m.group(1).split() if p != 'none')) if m else ()
    b = re.search(r'^build (\S+)', clocks, re.M)
    f = re.search(r'(\d+) frames in ([0-9.]+) s = ([0-9.]+) fps', ub)
    ctr = {k: float(v) for k, v in re.findall(r'^(\w+) +([0-9.]+)/s$', ub, re.M)}
    return (b.group(1) if b else '?', probes, float(f.group(3)) if f else None, int(f.group(1)) if f else 0,
            float(f.group(2)) if f else 0.0, ctr)


def crosscheck(d, lines):
    """each probe against an independent count (the plan's rule: off by > 10% = the probe is broken)"""
    build, probes, fps, frames, secs, ctr = run_info(d)
    out = []
    ph, gl = read(d, 'phone-diag.log'), read(d, 'gl-trace.txt')

    def span(times):
        return (max(times) - min(times)) / 1e6 if len(times) > 1 else 0

    def chk(what, a, b):
        ok = b and abs(a - b) / b <= 0.10
        out.append('  %s %s: %.0f/s in the ring vs %.0f/s counted' % ('ok  ' if ok else 'OFF ', what, a, b))
    sw = [float(l.split()[1]) * 1e6 for l in ph.splitlines() if l.startswith('SCHED ')]
    if 'kernel' in probes and sw and ctr.get('Switches'):
        chk('EKA2 switches', (len(sw) - 1) / span(sw), ctr['Switches'])
    gq = [float(l.split()[1]) * 1e6 for l in ph.splitlines() if l.startswith('GLREQ ')]
    if 'kernel' in probes and gq and ctr.get('GlRequests'):
        chk('GL round trips', (len(gq) - 1) / span(gq), ctr['GlRequests'])
    comp = [float(l.split()[1]) * 1e6 for l in gl.splitlines() if ' COMPOSE ' in l]
    if 'server' in probes and comp and fps:
        out.append('  info compositions in the server ring: %d over %.1f s (includes the still screen after the '
                   'scroll; uibench %.1f fps)' % (len(comp), span(comp), fps))
    hw = read(d, 'hwperf.txt')
    if 'gpu' in probes:
        n = hw.count('\nHWP ') + hw.startswith('HWP ')
        out.append('  %s GPU events: %d%s' % ('ok  ' if n else 'OFF ', n, ' (none: HWPerf not enabled?)' if not n else ''))
    if out:
        lines.append('cross-checks:')
        lines.extend(out)


def analyse(label):
    d = os.path.join(OUT, label)
    build, probes, fps, frames, secs, ctr = run_info(d)
    lines = [read(d, f) for f in ('clocks.txt', 'summary.txt', 'uibench.txt')]
    crosscheck(d, lines)
    hw = os.path.join(d, 'hwperf.txt')
    has_hw = 'gpu' in probes and os.path.exists(hw) and os.path.getsize(hw) > 0
    if 'kernel' in probes and 'server' in probes:
        args = [sys.executable, os.path.join(N9, 'frametrace.py'), os.path.join(d, 'phone-diag.log'),
                os.path.join(d, 'gl-trace.txt'), '--max-ms=500', '--json=' + os.path.join(d, 'timeline.json')]
        if has_hw:
            args.append('--hwperf=' + hw)
        r = subprocess.run(args + ['--frames'], capture_output=True, text=True)
        open(os.path.join(d, 'frames.txt'), 'w').write(r.stdout + r.stderr)
        r = subprocess.run(args, capture_output=True, text=True)
        lines.append(r.stdout + r.stderr)
    else:
        if 'kernel' in probes:
            lines.append(kernel_only(d))
        if 'server' in probes:
            lines.append(server_only(d))
        if has_hw:
            r = subprocess.run([sys.executable, os.path.join(N9, 'hwperf_report.py'), hw] +
                               ([str(frames)] if frames else []), capture_output=True, text=True)
            lines.append('GPU (hwperf_report, per uibench frame):\n' + r.stdout + r.stderr)
    rep = '\n'.join(l.rstrip('\n') for l in lines if l) + '\n'
    open(os.path.join(d, 'report.txt'), 'w').write(rep)
    print(rep)
    print('frametl: %s/report.txt' % d)


def pct(v, q):
    v = sorted(v)
    return v[max(0, math.ceil(q * len(v)) - 1)] if v else 0


def kernel_only(d):
    """kernel rings alone: GL round trips by thread (count, median, p90, total ms per s) and EKA2 run shares"""
    sys.path.insert(0, N9)
    import frametrace
    names, sched, gl = frametrace.parse_phone(os.path.join(d, 'phone-diag.log'))
    if not sched:
        return 'kernel rings: no SCHED lines'
    ref = sched[0][0]
    sched = [(frametrace.unwrap(t, ref), f, to) for t, f, to in sched]
    span = (sched[-1][0] - sched[0][0]) / 1e6
    out = ['kernel rings alone: %d switches over %.1f s' % (len(sched), span)]
    by = {}
    for (t0, f, th), (t1, _, _) in zip(sched, sched[1:]):
        by[th] = by.get(th, 0) + t1 - t0
    out.append('EKA2 threads on the CPU (share of the window):')
    for th, v in sorted(by.items(), key=lambda x: -x[1])[:10]:
        out.append('  %5.1f%%  %s' % (100.0 * v / (span * 1e6), names.get(th, '%08x' % th)))
    rq = {}
    for t, dur, r, op, b, th in gl:
        rq.setdefault(th, []).append(dur)
    out.append('GL round trips by thread: per s, median us, p90 us, ms waited per s')
    for th, v in sorted(rq.items(), key=lambda x: -sum(x[1]))[:8]:
        out.append('  %6.1f  %6.0f  %6.0f  %6.1f  %s' % (len(v) / span, statistics.median(v), pct(v, 0.9),
                                                       sum(v) / 1000.0 / span, names.get(th, '%08x' % th)))
    return '\n'.join(out)


def server_only(d):
    """server ring alone: intervals per kind (count per s, median, p90 ms) and the frame intervals (compositions)"""
    sys.path.insert(0, N9)
    import frametrace
    ev = frametrace.parse_server(os.path.join(d, 'gl-trace.txt'))
    if not ev:
        return 'server ring: no events'
    ref = ev[0][0]
    span = (frametrace.unwrap(ev[-1][0], ref) - ref) / 1e6
    out = ['server ring alone: %d events over %.1f s' % (len(ev), span)]
    for name, b, e, arg in (('request', 'REQ', 'REQ_END', None), ('callback', 'CB', 'CB_END', None),
                            ('pacing', 'PACE', 'PACE_END', None), ('slot wait', 'SLOT_WAIT', 'SLOT_WAIT_END', None),
                            ('server swap', 'SWAP', 'SWAP_END', 0), ('present swap', 'SWAP', 'SWAP_END', 1),
                            ('present job', 'PT_JOB', 'PT_DONE', None)):
        iv = [y - x for x, y in frametrace.intervals(ev, b, e, ref, arg)]
        if iv:
            out.append('  %-13s %7.1f/s  median %6.2f ms  p90 %6.2f ms  %6.1f ms per s' %
                       (name, len(iv) / span, statistics.median(iv) / 1e3, pct(iv, 0.9) / 1e3, sum(iv) / 1e3 / span))
    comp = [frametrace.unwrap(t, ref) for t, n, a in ev if n == 'COMPOSE']
    gaps = [b - a for a, b in zip(comp, comp[1:]) if b - a <= 500000]
    if gaps:
        out.append('  frame intervals (compositions <= 500 ms apart): %d, median %.1f ms, p90 %.1f ms' %
                   (len(gaps), statistics.median(gaps) / 1e3, pct(gaps, 0.9) / 1e3))
    return '\n'.join(out)


def overhead(prefix):
    sets = {}
    for lab in sorted(os.listdir(OUT)) if os.path.isdir(OUT) else []:
        if prefix and not lab.startswith(prefix):
            continue
        build, probes, fps, frames, secs, ctr = run_info(os.path.join(OUT, lab))
        if fps:
            sets.setdefault((build, probes), []).append((lab, fps))
    if not sets:
        print('frametl: no runs under %s' % OUT)
        return 1
    base = sets.get(('release', ()))
    bm = statistics.mean(f for l, f in base) if base else None
    print('%-8s %-20s %3s %7s %6s %15s %8s' % ('build', 'probes', 'n', 'fps', 'sd', '95% interval', 'cost'))
    for (build, probes), runs in sorted(sets.items()):
        v = [f for l, f in runs]
        m = statistics.mean(v)
        sd = statistics.stdev(v) if len(v) > 1 else 0
        half = 1.96 * sd / math.sqrt(len(v)) if len(v) > 1 else float('nan')
        cost = '%+.1f%%' % (100 * (m - bm) / bm) if bm else '-'
        print('%-8s %-20s %3d %7.2f %6.2f %6.2f..%-6.2f %8s' % (build, ','.join(probes) or 'none', len(v), m, sd,
                                                           m - half, m + half, cost))
    if not base:
        print('frametl: no release build run without probes yet: no cost column (start --probes=none)')
    else:
        print('rule: a probe set is usable when its cost is within -5%; -5..-10% with the cost beside every number; '
              'beyond -10% not used (docs/research/n9-frame-timeline-plan.md)')
    return 0


def main():
    a = sys.argv[1:]
    opt = dict(x[2:].split('=', 1) for x in a if x.startswith('--') and '=' in x)
    pos = [x for x in a if not x.startswith('--')]
    if not pos or pos[0] not in ('setup', 'start', 'run', 'analyse', 'overhead', 'restore'):
        print(__doc__)
        return 2
    cmd = pos[0]
    if cmd == 'setup':
        gls = os.path.join(ROOT, 'build/n9/glserver-diag/glserver')
        hwp = os.path.join(ROOT, 'build/n9/hwperf')
        for f in (gls, hwp, KN):
            if not os.path.exists(f):
                sys.exit('frametl: no %s (DIAG=1 build-glserver.sh, build-hwperf.sh, the deployed kn_efile)' % f)
        push('/mnt/q/bundle/glserver', gls + '=glserver-tl', hwp)
        push('/tmp', os.path.join(N9, 'frametl.sh'), os.path.join(N9, 'uibench.sh'))
        print(sh('cd /mnt/q/bundle; ls -l glserver/glserver-tl glserver/glserver-pt glserver/hwperf /tmp/frametl.sh '
                 '/tmp/uibench.sh; md5sum t/kn_efile').strip())
        print('frametl: the local kn_efile for the counters: %s (must be the deployed one)' % KN)
        return 0
    if cmd == 'start':
        p = opt.get('probes', 'kernel,server,gpu')
        probes = [] if p == 'none' else [x for x in p.split(',') if x]
        bad = [x for x in probes if x not in PROBES]
        if bad:
            sys.exit('frametl: unknown probe %s (kernel, server, gpu, none)' % ','.join(bad))
        build = opt.get('build', 'diag' if 'server' in probes else 'release')
        if build not in BUILDS:
            sys.exit('frametl: --build=release|diag')
        if 'server' in probes and build != 'diag':
            sys.exit('frametl: the server probe needs the measurement build (--build=diag)')
        ok = restart(BUILDS[build], 'SYBORG_GL_TRACE=/run/qembian/gl.trace' if 'server' in probes else '',
                     'SCHEDTRACE=1 GLTRACE=1' if 'kernel' in probes else '')
        sh('echo "%s" > %s/frametl.probes; echo %s > %s/frametl.build; rm -f %s/frametl.warm'
           % (' '.join(probes) or 'none', RUNQ, build, RUNQ, RUNQ))
        print('frametl: started, build %s, probes %s' % (build, ' '.join(probes) or 'none'))
        return 0 if ok else 1
    if cmd == 'restore':
        ok = restart(BUILDS['release'])
        sh('rm -f %s/frametl.probes %s/frametl.build %s/frametl.warm' % (RUNQ, RUNQ, RUNQ))
        print(sh('cd /mnt/q/bundle; md5sum glserver/glserver glserver/glserver-pt').strip())
        return 0 if ok else 1
    if cmd == 'overhead':
        return overhead(pos[1] if len(pos) > 1 else '')
    if len(pos) < 2:
        sys.exit('frametl: %s LABEL' % cmd)
    label = pos[1]
    if cmd == 'analyse':
        analyse(label)
        return 0
    # run: a warm-up after each start (the first scroll after a boot is cold), then K measured scrolls
    n = int(opt.get('n', '1'))
    push('/tmp', os.path.join(N9, 'frametl.sh'), os.path.join(N9, 'uibench.sh'))
    ctr = counters()
    if 'warm' not in sh('cat %s/frametl.warm 2>/dev/null' % RUNQ):
        print(sh('sh /tmp/uibench.sh frametl-warm > /dev/null 2>&1; head -1 /tmp/uibench-frametl-warm.txt; '
                 'echo warm > %s/frametl.warm' % RUNQ, 150).strip())
    for k in range(1, n + 1):
        lab = label if n == 1 else '%s-%d' % (label, k)
        sh('rm -f /tmp/frametl.out; (CTR="%s" sh /tmp/frametl.sh %s > /tmp/frametl.out 2>&1 &); echo bg' % (ctr, lab))
        out = ''
        for _ in range(80):
            time.sleep(3)
            out = sh('cat /tmp/frametl.out 2>/dev/null')
            if 'FRAMETL done' in out or 'frametl: the phone' in out:
                break
        print(out.strip())
        if 'FRAMETL done' not in out:
            return 1
        d = os.path.join(OUT, lab)
        os.makedirs(d, exist_ok=True)
        for f in ('clocks.txt', 'uibench.txt', 'summary.txt', 'phone-diag.log', 'gl-trace.txt', 'hwperf.txt'):
            open(os.path.join(d, f), 'wb').write(pull('/tmp/frametl-%s/%s' % (lab, f)))
        analyse(lab)
    return 0


if __name__ == '__main__':
    sys.exit(main())

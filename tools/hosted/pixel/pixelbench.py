#!/usr/bin/env python3
"""One-command measurement loop for the hosted phone on the Pixel 3a (docs/hosted-eka2/gl-transport-design.md 11).

Runs on the PC, drives the phone over ssh (key ~/.ssh/pixel3a, user `user`, USB network 172.16.42.1):

    python3 tools/hosted/pixel/pixelbench.py deploy [--glserver] [--syvg] [--kernel] [--bundle DEV]
    python3 tools/hosted/pixel/pixelbench.py run LABEL [--rounds 2] [--no-restart]
    python3 tools/hosted/pixel/pixelbench.py compare LABEL...

deploy: --glserver / --syvg copy the GL server's sources (src/hosted/glserver, src/qemu-syborg/hw/arm/syborg_gl*,
        src/syvg, scripts) into the phone's bundle and build there (--syvg: OpenVG from scratch); --kernel copies the
        PC-built kn_efile (tools/hosted/device-bundle.py --rom DEV builds it); --bundle DEV builds and copies the
        whole bundle (kept: the phone's build/ directory).
run:    restarts the phone service (a fresh boot: the keys are not yet locked), waits for the home screen state,
        runs tools/hosted/pixel/uiload.py with screenshots, and saves build/pixel/bench/LABEL/: the workload's
        lines, CPU per thread over the run, the GL server's GLSTAT / "host ms by function" / "kicks ended by"
        lines of the run, the board's GLSTAT lines, the screenshots. Prints a summary.
compare: the summaries side by side.
Original work for qembian.
"""
import argparse, json, os, re, shlex, statistics, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
HOST = 'user@172.16.42.1'
SSH = ['ssh', '-i', os.path.expanduser('~/.ssh/pixel3a'), '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5']
BUNDLE = '/home/user/qembian/808x3'
OUT = os.path.join(ROOT, 'build/pixel/bench')


def ssh(cmd, timeout=120, check=True):
    r = subprocess.run(SSH + [HOST, cmd], capture_output=True, text=True, timeout=timeout)
    if check and r.returncode:
        sys.exit('pixelbench: remote command failed (%d):\n%s\n%s' % (r.returncode, cmd[:200], r.stderr[-2000:]))
    return r.stdout


def rsync(paths, dest, timeout=600):
    cmd = ['rsync', '-a', '-e', ' '.join(SSH), '--relative'] + paths + ['%s:%s/' % (HOST, dest)]
    subprocess.run(cmd, cwd=ROOT, check=True, timeout=timeout)


def deploy(a):
    global BUNDLE
    BUNDLE = a.dest or BUNDLE
    if a.bundle:
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools/hosted/device-bundle.py'), '--rom', a.bundle],
                       check=True, timeout=1800)
        src = os.path.join(ROOT, 'build/hosted/bundle', a.bundle) + '/'
        subprocess.run(['rsync', '-aS', '-e', ' '.join(SSH), '--exclude', 'build/', src, '%s:%s/' % (HOST, BUNDLE)],
                       check=True, timeout=1800)
        a.glserver = True
    if a.kernel:
        dev = a.device
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools/hosted/device-bundle.py'), '--rom', dev],
                       check=True, timeout=1800)
        src = os.path.join(ROOT, 'build/hosted/bundle', dev)
        subprocess.run(['rsync', '-a', '-e', ' '.join(SSH), src + '/t/', '%s:%s/t/' % (HOST, BUNDLE)], check=True)
    if a.syvg or a.glserver:
        rsync(['src/hosted/glserver', 'src/hosted/include/board', 'src/syvg', 'scripts/build-glserver.sh',
               'scripts/build-syvg.sh'] + ['src/qemu-syborg/hw/arm/' + f for f in os.listdir(
               os.path.join(ROOT, 'src/qemu-syborg/hw/arm')) if f.startswith('syborg_gl') or f == 'syborg.h'], BUNDLE)
        out = ssh('cd %s && %s bash scripts/build-glserver.sh 2>&1 | tail -3' % (
            BUNDLE, 'rm -rf build/syvg &&' if a.syvg else ''), timeout=900)
        print(out.strip())
    rsync(['tools/hosted/pixel/uiload.py'], '/home/user/qembian-setup', timeout=60)
    subprocess.run(SSH + [HOST, 'cp qembian-setup/tools/hosted/pixel/uiload.py qembian-setup/uiload.py 2>/dev/null; true'])


THREADS = r'''P=$(pidof kn_efile); G=$(pidof glserver); for t in /proc/$P/task/* /proc/$G/task/*; do
  echo "$(cat $t/comm 2>/dev/null)|$(cut -d" " -f14,15 $t/stat 2>/dev/null)"; done'''


def cpu_by_name(text):
    d = {}
    for line in text.splitlines():
        if '|' not in line:
            continue
        name, v = line.split('|', 1)
        p = v.split()
        if len(p) == 2:
            d[name] = d.get(name, 0) + int(p[0]) + int(p[1])
    return d


def run(a):
    out = os.path.join(OUT, a.label)
    os.makedirs(out, exist_ok=True)
    if not a.no_restart:
        ssh('sudo systemctl restart qembian', timeout=60)
        time.sleep(2)
    w = ssh('for i in $(seq 120); do sudo grep -a -q -E "101f8766/0*46 = (104|110)" /run/qembian/phone.log '
            '2>/dev/null && break; sleep 1; done; echo $i', timeout=150)
    home_s = int(w.strip() or 0)
    ssh('sleep 8', timeout=30)                          # the home screen's own start-up animation
    gl0 = int(ssh('sudo wc -l < /run/qembian/gl.log').strip())
    ph0 = int(ssh('sudo wc -l < /run/qembian/phone.log').strip())
    t0 = cpu_by_name(ssh(THREADS))
    t = time.time()
    wl = ssh('cd qembian-setup && sudo rm -rf /tmp/shots && sudo python3 uiload.py --rounds %d --wake --shots /tmp/shots'
             % a.rounds, timeout=600)
    dur = time.time() - t
    t1 = cpu_by_name(ssh(THREADS))
    gl = ssh('sudo tail -n +%d /run/qembian/gl.log | grep -a -v "KHR: fill"; true' % (gl0 + 1), timeout=60)
    ph = ssh("sudo tail -n +%d /run/qembian/phone.log | grep -a -E 'GLSTAT|HGL|hgl|Panic|Killed'; true" % (ph0 + 1),
             timeout=60)
    shots = ssh('cd /tmp/shots 2>/dev/null && sudo tar cf - *.ppm | gzip -1 | base64 -w0', timeout=120)
    open(os.path.join(out, 'workload.txt'), 'w').write(wl)
    open(os.path.join(out, 'gl.log'), 'w').write(gl)
    open(os.path.join(out, 'phone-gl.log'), 'w').write(ph)
    if shots.strip():
        import base64
        open(os.path.join(out, 'shots.tgz'), 'wb').write(base64.b64decode(shots))
    cpu = {k: (t1.get(k, 0) - t0.get(k, 0)) * 10 for k in t1}
    steps = {}
    for line in wl.splitlines():
        m = re.match(r'(\S.*?)\s+([\d.]+) s\s+presents\s+(\d+)\s+flips\s+(\d+)', line)
        if m and not m.group(1).startswith('probe'):
            steps.setdefault(m.group(1), []).append(int(m.group(3)))
    stat = [re.search(r'(\d+) req/s, busy (\d+) us/s, of it waiting for callbacks (\d+) us/s; (\d+) cb/s', l)
            for l in gl.splitlines()]
    stat = [tuple(int(x) for x in m.groups()) for m in stat if m]
    summ = {
        'label': a.label, 'home_s': home_s, 'run_s': round(dur, 1),
        'presents': sum(sum(v) for v in steps.values()),
        'steps': {k: v for k, v in steps.items()},
        'cpu_ms': {k: v for k, v in sorted(cpu.items(), key=lambda x: -x[1])[:10] if v >= 50},
        'glstat_median': [statistics.median(c) for c in zip(*stat)] if stat else None,
        'panics': [l for l in ph.splitlines() if 'Panic' in l or 'Killed' in l][:10],
    }
    json.dump(summ, open(os.path.join(out, 'summary.json'), 'w'), indent=1)
    show(summ)


def show(s):
    print('== %s: home %ss, run %ss, presents %d' % (s['label'], s['home_s'], s['run_s'], s['presents']))
    for k, v in s['steps'].items():
        print('   %-20s %s' % (k, v))
    print('   cpu ms: ' + ', '.join('%s %d' % kv for kv in s['cpu_ms'].items()))
    if s['glstat_median']:
        r, b, w, c = s['glstat_median'][:4]
        print('   glserver median: %d req/s, busy %d us/s, callback wait %d us/s, %d cb/s' % (r, b, w, c))
    for p in s['panics']:
        print('   ' + p[:120])


def compare(a):
    for l in a.labels:
        show(json.load(open(os.path.join(OUT, l, 'summary.json'))))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest='cmd', required=True)
    d = sp.add_parser('deploy')
    d.add_argument('--glserver', action='store_true')
    d.add_argument('--syvg', action='store_true')
    d.add_argument('--kernel', action='store_true')
    d.add_argument('--device', default='nokia-808-res30')
    d.add_argument('--bundle')
    d.add_argument('--dest', help='bundle directory on the phone (default %s)' % BUNDLE)
    r = sp.add_parser('run')
    r.add_argument('label')
    r.add_argument('--rounds', type=int, default=2)
    r.add_argument('--no-restart', action='store_true')
    c = sp.add_parser('compare')
    c.add_argument('labels', nargs='+')
    a = ap.parse_args()
    {'deploy': deploy, 'run': run, 'compare': compare}[a.cmd](a)


if __name__ == '__main__':
    main()

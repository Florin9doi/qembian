#!/usr/bin/env python3
"""emit_scan.py: every block the a64 back end would be asked for in real 808 code, emitted with the phone's options;
reports each block it refuses (bug 2026-12-02: a block of SettingsUtility.dll refused with XB_BAD stopped the phone).

Blocks: the leaders tests/xlat_a64_size_test.py lifts from its 808 ROM modules (recursive descent of the census; plain
and trace leaders), plus ROFS modules (--rofs N: the N largest ROFS images; --module NAME: these too). Each leader is
lifted as rt does (XJ_RTAVAIL: 64 instructions within the page and the next) and emitted by
src/hosted/xlat/a64/tests/xj_harness.c --blocks (qemu-aarch64) with --opts (default 1bff: XR_OPT_P3B 0x6eff's emitter
options with the guest view); --sweep N also emits each block into every smaller window in steps of N words (each must
be XB_FULL, the status that makes rt move on).
  python3 tools/xlat/emit_scan.py [--opts 1bff,1fdf] [--rofs 40] [--module settingsutility.dll] [--sweep 1]
Prints per module: blocks, lift failures, refusals (address, Thumb, status) and windows that were not XB_FULL.
Original work for qembian."""
import argparse
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import xlat_a64_emit_test as E  # noqa: E402
import xlat_a64_size_test as S  # noqa: E402


def rofs_workload(names, limit, trace):
    """[(name, base, path, leaders)] of ROFS modules (code at the image's own code base, not relocated)"""
    C = S._census()
    p = C.device_paths('nokia-808-rm807')
    jobs, _ = C.collect_jobs(p)
    rofs = [j for j in jobs if j[0] == 'e32' and j[2].startswith('rofs')]
    rofs.sort(key=lambda j: -len(j[3]))
    want = [j for j in rofs if j[1].lower().replace('\\', '/').rsplit('/', 1)[-1] in names]
    pick = rofs[:limit] + [j for j in want if j not in rofs[:limit]]
    out = []
    os.makedirs(S.CACHE, exist_ok=True)
    for j in pick:
        name = j[1].replace('\\', '/').rsplit('/', 1)[-1].lower()
        try:
            code, cb, strong, ptrs, exps, _ = C.e32_job(j[3])
        except Exception as e:     # an image the census cannot read: reported, not fatal
            print('%s: not read (%s)' % (name, e))
            continue
        lead = S._leaders(C, code, cb, strong, ptrs, exps, trace)
        path = os.path.join(S.CACHE, 'rofs-' + name + '.code')
        with open(path, 'wb') as fh:
            fh.write(code)
        out.append((name, cb, path, lead))
    return out


def scan(name, base, path, lead, opts, sweep):
    inp = 'M %x %d %s 0\n' % (base, os.path.getsize(path), path) + ''.join('L %x %d\n' % (a, t) for a, t in lead)
    env = dict(os.environ, XJ_OPTS='%x' % opts, XJ_VERBOSE='1', XJ_RTAVAIL='1')
    if sweep:
        env['XJ_SWEEP'] = str(sweep)
    p = subprocess.run([E.QEMU64, E.harness(), '--blocks'], input=inp, capture_output=True, text=True, timeout=7200,
                       env=env)
    if p.returncode != 0:
        return None, p.stderr[-300:]
    r = {k: int(v) for k, v in (ln.split() for ln in p.stdout.splitlines())}
    return r, [ln for ln in p.stderr.splitlines() if ln.startswith(('emit_failed', 'window_bad'))]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--opts', default='1bff')
    ap.add_argument('--rofs', type=int, default=0)
    ap.add_argument('--module', action='append', default=[])
    ap.add_argument('--sweep', type=int, default=0)
    a = ap.parse_args()
    work = []
    for trace in (False, True):
        tag = 'trace' if trace else 'plain'
        for base, path, lead in S.workload_808(trace):
            work.append(('%s/%s' % (os.path.basename(path)[:-5], tag), base, path, lead))
        if a.rofs or a.module:
            for name, base, path, lead in rofs_workload([m.lower() for m in a.module], a.rofs, trace):
                work.append(('rofs:%s/%s' % (name, tag), base, path, lead))
    bad = 0
    for o in a.opts.split(','):
        opts = int(o, 16)
        tot = [0, 0, 0, 0]
        for name, base, path, lead in work:
            r, lines = scan(name, base, path, lead, opts, a.sweep)
            if r is None:
                print('%s %s: harness failed: %s' % (o, name, lines))
                bad += 1
                continue
            tot[0] += r['blocks']
            tot[1] += r['lift_failed']
            tot[2] += r['emit_failed']
            tot[3] += r['window_bad']
            if r['emit_failed'] or r['window_bad']:
                print('%s %s: %d blocks, %d refused, %d windows' % (o, name, r['blocks'], r['emit_failed'],
                                                                  r['window_bad']))
                for ln in lines[:20]:
                    print('   ', ln)
                bad += 1
        print('opts %s: %d modules, %d blocks, %d lift failures, %d refused, %d windows not XB_FULL' %
              (o, len(work), tot[0], tot[1], tot[2], tot[3]))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())

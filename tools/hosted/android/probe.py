#!/usr/bin/env python3
"""The M1 probe's lines and the phone process's end, read on the PC (project android-app;
docs/hosted-eka2/android/plan.md "M1 probe", src/hosted/nucleus/nu_probe.h). The app has the same logic in Kotlin
(android-hosted/app/src/main/java/org/qembian/hosted/Probe.kt); tests/android_probe_test.py checks both.

    python3 tools/hosted/android/probe.py FILE [--exit STATUS | --signal N]   summary of a probe file

Line: PROBE <step> <check> <ok|fail|info> [key=value ...]
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
CHECK_H = os.path.join(ROOT, 'src', 'hosted', 'nucleus', 'nu_check.h')
CHECK_C = os.path.join(ROOT, 'src', 'hosted', 'nucleus', 'nu_check.c')

STATUSES = ('ok', 'fail', 'info')
SIGNALS = {4: 'SIGILL', 5: 'SIGTRAP', 6: 'SIGABRT', 7: 'SIGBUS', 9: 'SIGKILL', 11: 'SIGSEGV', 15: 'SIGTERM',
           31: 'SIGSYS'}


def parse_line(s):
    """one line -> dict(step, check, status, kv) or None (not a probe line, or malformed)"""
    w = s.strip().split(' ')
    if len(w) < 4 or w[0] != 'PROBE' or not w[1].isdigit() or w[3] not in STATUSES:
        return None
    kv = {}
    for x in w[4:]:
        k, eq, v = x.partition('=')
        if not eq or not k:
            return None
        kv[k] = v
    return {'step': int(w[1]), 'check': w[2], 'status': w[3], 'kv': kv}


def check_codes():
    """NU_CHECK_* from nu_check.h -> {code: name} (names from nu_check.c's table, in order)"""
    h = open(CHECK_H).read()
    codes = {int(v): k for k, v in re.findall(r'NU_CHECK_([A-Z_]+) = (\d+)', h)}
    base = int(re.search(r'#define NU_EXIT_BASE (\d+)', h).group(1))
    c = open(CHECK_C).read()
    body = re.search(r'Names\[NU_CHECK_COUNT\] = \{(.*?)\};', c, re.S).group(1)
    names = re.findall(r'"([^"]+)"', body)
    return base, codes, names


# src/hosted/variant/hmodem.cpp HostPower: the phone asked its modem for a reset (sysstatemgr gave up during start-up)
RESET_EXIT = 3
RESET_TEXT = 'the phone reset itself during start-up (sysstatemgr asked the modem for a reset)'


def explain_end(exit_code=None, signal=None):
    """how the phone process ended -> (kind, detail): kinds nucleus-check, nucleus, no-rom, reset, signal, exit, ok"""
    if signal is not None:
        name = SIGNALS.get(signal, 'signal %d' % signal)
        if signal == 31:
            return 'signal', name + ': a system call is blocked by the app sandbox (seccomp)'
        if signal == 9:
            return 'signal', name + ': killed (low memory killer or phantom process killer?)'
        return 'signal', name
    base, _, names = check_codes()
    if exit_code == 0:
        return 'ok', 'exited normally'
    if exit_code is not None and base < exit_code < base + len(names):
        return 'nucleus-check', names[exit_code - base]
    if exit_code == 127:
        return 'nucleus', 'the loader stopped (see the log: NUCLEUS: ...)'
    if exit_code == 77:
        return 'no-rom', 'no phone ROM (nk_rom.args missing or incomplete)'
    if exit_code == RESET_EXIT:
        return 'reset', RESET_TEXT
    return 'exit', 'exit code %s' % exit_code


def summary(lines):
    """the probe's state: last step reached, first failure, steps passed, milestones"""
    out = {'last_step': 0, 'failure': None, 'passed': [], 'lowmaps': [], 'start': {}, 'milestones': {}}
    for s in lines:
        p = parse_line(s)
        if not p:
            continue
        out['last_step'] = max(out['last_step'], p['step'])
        if p['status'] == 'fail' and not out['failure']:
            out['failure'] = (p['step'], p['check'], p['kv'].get('code', '?'))
        elif p['status'] == 'ok':
            out['passed'].append(p['check'])
        if p['check'] == 'lowmap':
            out['lowmaps'].append(p['kv'].get('line', ''))
        if p['check'] == 'start':
            out['start'] = p['kv']
        if p['step'] >= 7 and 'ms' in p['kv']:
            out['milestones'].setdefault(p['check'] if p['check'] != 'process' else p['kv'].get('name', '?'),
                                         int(p['kv']['ms']))
    return out


def main():
    import argparse
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('file')
    ap.add_argument('--exit', type=int)
    ap.add_argument('--signal', type=int)
    a = ap.parse_args()
    s = summary(open(a.file, errors='replace').read().splitlines())
    print('last step %d; passed: %s' % (s['last_step'], ' '.join(s['passed'])))
    if s['failure']:
        print('FAILED at step %d (%s): %s' % s['failure'])
    for k, v in s['milestones'].items():
        print('  %-16s %d ms' % (k, v))
    if a.exit is not None or a.signal is not None:
        print('end: %s: %s' % explain_end(a.exit, a.signal))
    return 1 if s['failure'] else 0


if __name__ == '__main__':
    sys.exit(main())

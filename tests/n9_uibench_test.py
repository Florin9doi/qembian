#!/usr/bin/env python3
"""tools/hosted/n9/uibench.{sh,py}: the N9 UI benchmark parses (busybox sh), and every hosted-kernel counter it reads
from the phone's memory is still a symbol the kernel defines.

2026-12-02: the exec counter was renamed (HostedExecTraps -> HostedExecCalls, it counts every exec call; the SIGSYS
traps are HostedExecSigsys); a counter missing from `nm` is silently left out of the report, so a rename would make
the benchmark lose a column without a word.

    python3 tests/n9_uibench_test.py
"""
import glob, os, re, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools/hosted/n9'))
import uibench

fails = 0


def check(cond, what):
    global fails
    print('  %s %s' % ('ok' if cond else 'FAIL', what))
    fails += 0 if cond else 1


def main():
    r = subprocess.run(['sh', '-n', os.path.join(ROOT, 'tools/hosted/n9/uibench.sh')], capture_output=True, text=True)
    check(r.returncode == 0, 'uibench.sh parses %s' % r.stderr.strip())
    src = ''
    for f in glob.glob(os.path.join(ROOT, 'src/hosted/**/*.cpp'), recursive=True):
        if '/tests/' not in f:
            src += open(f, errors='replace').read()
    for name in uibench.COUNTERS + ['HostedExecTrapSites']:
        # a definition: a declarator at file scope that is not `extern`
        defined = any(not l.lstrip().startswith('extern') for l in src.splitlines()
                      if re.search(r'^\S.*\b%s\b\s*(\[[^]]*\])?\s*[;,=]' % name, l) and '(' not in l.split(name)[0])
        check(defined, 'the kernel defines %s' % name)
    check('HostedExecTraps' not in uibench.COUNTERS, 'the old name is gone')
    print('n9_uibench_test: %s' % ('PASS' if not fails else '%d FAILED' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

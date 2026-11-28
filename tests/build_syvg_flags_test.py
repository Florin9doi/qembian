#!/usr/bin/env python3
"""scripts/build-syvg.sh passes -m64 to g++ only on x86-64. Regression for 2026-11-27: on the Pixel 3a (arm64
postmarketOS) `run.sh build-gl` failed with "g++: error: unrecognized command-line option '-m64'". Checks the
script's compiler choice for x86_64, aarch64 and armv7l with a fake uname, and that SYVG_CXX still wins."""
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPT = os.path.join(ROOT, 'scripts/build-syvg.sh')


def compiler_for(machine, syvg_cxx=None):
    # run only the lines up to the CXX array, with uname faked, then print the compiler words
    lines = open(SCRIPT).read().split('\n')
    end = next(i for i, l in enumerate(lines) if l.startswith('CXX=('))
    head = [l for l in lines[:end] if l.startswith('case "$(uname -m)"')]
    d = tempfile.mkdtemp(prefix='syvg-flags-')
    open(os.path.join(d, 'uname'), 'w').write('#!/bin/sh\necho %s\n' % machine)
    os.chmod(os.path.join(d, 'uname'), 0o755)
    sh = '\n'.join(head) + '\nCC_WORDS=(${SYVG_CXX:-$DEF_CXX})\necho "${CC_WORDS[*]}"\n'
    env = dict(os.environ, PATH=d + ':' + os.environ['PATH'])
    env.pop('SYVG_CXX', None)
    if syvg_cxx:
        env['SYVG_CXX'] = syvg_cxx
    return subprocess.run(['bash', '-c', sh], capture_output=True, text=True, env=env).stdout.strip()


def main():
    fails = 0
    for got, want, what in [
        (compiler_for('x86_64'), 'g++ -m64', 'x86_64: g++ -m64'),
        (compiler_for('aarch64'), 'g++', 'aarch64 (Pixel 3a): plain g++'),
        (compiler_for('armv7l'), 'g++', 'armv7l: plain g++'),
        (compiler_for('aarch64', 'clang++ --target=aarch64-linux-gnu'), 'clang++ --target=aarch64-linux-gnu',
         'SYVG_CXX overrides'),
    ]:
        ok = got == want
        fails += not ok
        print('  %s %s%s' % ('ok' if ok else 'FAIL', what, '' if ok else ': got %r' % got))
    print('build_syvg_flags_test: %s' % ('FAIL' if fails else 'ok'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

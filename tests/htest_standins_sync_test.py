#!/usr/bin/env python3
"""The hosted build compiles the stand-ins from the baseport's copy (htest.STANDINS); htest.sync_standins refreshes it
from src/standins first.

Bug 2026-11-28: only an ARM build for the syborg baseport (scripts/build-standins.sh on the N95) refreshed that copy,
so the 808's new nfcdrv stand-in was missing from the hosted build (device-bundle: "No such file ... nfcdrv.mmp") and
an edited stand-in was built from its old source."""
import os, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools/hosted'))
import htest  # noqa: E402


def main():
    fails = []
    with tempfile.TemporaryDirectory() as t:
        src, dst = os.path.join(t, 'src'), os.path.join(t, 'baseport', 'standins')
        os.makedirs(os.path.join(src, 'newdrv'))
        os.makedirs(os.path.join(dst, 'olddrv'))
        open(os.path.join(src, 'newdrv', 'newdrv.mmp'), 'w').write('new\n')
        open(os.path.join(dst, 'olddrv', 'x.cpp'), 'w').write('stale\n')
        os.makedirs(os.path.join(src, 'olddrv'))
        open(os.path.join(src, 'olddrv', 'x.cpp'), 'w').write('edited\n')
        htest.sync_standins(src, dst + '/')
        if not os.path.exists(os.path.join(dst, 'newdrv', 'newdrv.mmp')):
            fails.append('a new stand-in is not copied into the hosted build\'s tree')
        if open(os.path.join(dst, 'olddrv', 'x.cpp')).read() != 'edited\n':
            fails.append('an edited stand-in keeps its stale source')
        # no baseport tree yet (fresh checkout): nothing to refresh, no error
        htest.sync_standins(src, os.path.join(t, 'missing', 'standins') + '/')
    for f in fails:
        print('  FAIL ' + f)
    print('htest_standins_sync_test: %s' % ('FAIL' if fails else 'ok'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

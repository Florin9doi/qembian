#!/usr/bin/env python3
"""tools/hosted/htest.py seed_dir: a firmware overlay without its own seed uses its model's. Regression for
2026-11-27: the hosted bundle of the 808's 3x resolution build (nokia-808-res30, an overlay of the stock firmware)
came out without drives because build/seeds/nokia-808-res30 does not exist. Also: a device with its own seed keeps
it; an unknown device id gets its own (missing) path, no exception."""
import os, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools/hosted'))
import htest


def main():
    seeds = os.path.join(ROOT, 'build/seeds')
    fails = 0
    cases = [(htest.seed_dir('nokia-808-rm807'), os.path.join(seeds, 'nokia-808-rm807'), 'own seed kept'),
             (htest.seed_dir('no-such-device-xyz'), os.path.join(seeds, 'no-such-device-xyz'), 'unknown id: own path')]
    if os.path.isdir(os.path.join(seeds, 'nokia-808-rm807')) and not os.path.isdir(os.path.join(seeds, 'nokia-808-res30')):
        cases.append((htest.seed_dir('nokia-808-res30'), os.path.join(seeds, 'nokia-808-rm807'),
                      'overlay without a seed: the model\'s seed'))
    else:
        print('  skip: overlay case (needs build/seeds/nokia-808-rm807 and no nokia-808-res30 seed)')
    for got, want, what in cases:
        ok = got == want
        fails += not ok
        print('  %s %s%s' % ('ok' if ok else 'FAIL', what, '' if ok else ': got %s' % got))
    print('htest_seed_dir_test: %s' % ('FAIL' if fails else 'ok'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

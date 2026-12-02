#!/usr/bin/env python3
"""The touchscreen's axes against the panel's (syborg_gl_present.h sygl_touch_panel, glserver --touch-transform):
the Nokia N9's maXTouch reports X 0..853 along the long side and Y 0..479 across, on a 480x864 portrait panel, so
its raw axes are swapped (and possibly mirrored) against the panel's. Cases: identity, swap, swap + each mirror,
the corners and the clamping of points outside the raw range."""
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = r'''
#include <stdio.h>
#include "syborg_gl_present.h"
int main(void) {
    int sw, ix, iy, rx, ry;
    while (scanf("%d %d %d %d %d", &sw, &ix, &iy, &rx, &ry) == 5) {
        SyglTouchXf t = { sw, ix, iy };
        int px, py;
        sygl_touch_panel(t, rx, 0, 853, ry, 0, 479, 480, 864, &px, &py);
        printf("%d %d\n", px, py);
    }
    return 0;
}
'''
# (swap, invx, invy, raw x, raw y) -> panel (x, y) on 480x864, raw X 0..853, raw Y 0..479
CASES = [
    ((0, 0, 0, 0, 0), (0, 0), 'identity: raw origin is the panel origin'),
    ((0, 0, 0, 853, 479), (479, 862), 'identity: raw maximum is the last pixel row the range reaches (v * 864 / 854)'),
    ((1, 0, 0, 0, 0), (0, 0), 'swap: origin stays'),
    ((1, 0, 0, 853, 0), (0, 862), 'swap: raw X along the long axis is the panel row'),
    ((1, 0, 0, 0, 479), (479, 0), 'swap: raw Y across is the panel column'),
    ((1, 1, 0, 0, 0), (479, 0), 'swap + invx: mirrored columns'),
    ((1, 0, 1, 0, 0), (0, 863), 'swap + invy: mirrored rows'),
    ((1, 1, 1, 426, 240), (239, 433), 'swap + both mirrors: the centre stays near the centre'),
    ((1, 0, 0, 2000, -50), (0, 863), 'outside the raw range: clamped to the edge'),
]


def main():
    d = tempfile.mkdtemp(prefix='gl-touchxf-')
    c, exe = os.path.join(d, 't.c'), os.path.join(d, 't')
    open(c, 'w').write(SRC)
    subprocess.run(['cc', '-O1', '-Wall', '-I', os.path.join(ROOT, 'src/qemu-syborg/hw/arm'), '-o', exe, c], check=True)
    inp = ''.join('%d %d %d %d %d\n' % k for k, _, _ in CASES)
    out = subprocess.run([exe], input=inp, capture_output=True, text=True, check=True).stdout.split('\n')
    bad = 0
    for (k, want, what), line in zip(CASES, out):
        got = tuple(int(v) for v in line.split())
        ok = got == want
        bad += not ok
        print('  %s %s%s' % ('ok' if ok else 'FAIL', what, '' if ok else ': got %s want %s' % (got, want)))
    print('gl_touch_transform_test: %s' % ('ok' if not bad else '%d failed' % bad))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())

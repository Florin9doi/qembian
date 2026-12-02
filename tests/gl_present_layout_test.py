#!/usr/bin/env python3
"""Where the composed screen goes on a panel or in a window (src/qemu-syborg/hw/arm/syborg_gl_present.h,
sygl_place). present=kms (glserver --kms on the Pixel 3a, docs/hosted-eka2/pixel-3a-native-plan.md P1): the
largest integer scale, centred horizontally, at the top, nearest filtering; present=window (Android): fit with the
aspect kept, centred, linear. Edge cases: a panel smaller than the guest screen, landscape guest on a portrait
panel, zero sizes, a panel exactly the guest's size."""
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = r'''
#include <stdio.h>
#include "syborg_gl_present.h"
int main(void) {
    int pw, ph, sw, sh, kms;
    while (scanf("%d %d %d %d %d", &pw, &ph, &sw, &sh, &kms) == 5) {
        SyglPlace p = sygl_place(pw, ph, sw, sh, kms);
        printf("%d %d %d %d %d %d\n", p.x, p.y, p.w, p.h, p.scale, p.nearest);
    }
    return 0;
}
'''

# (panel w, h, guest w, h, kms) -> (x, y, w, h, scale, nearest)
CASES = [
    ((1080, 2220, 360, 640, 1), (0, 0, 1080, 1920, 3, 1), 'Pixel 3a, 808 portrait: 3x at the top, 300 rows free'),
    ((1080, 2220, 640, 360, 1), (220, 0, 640, 360, 1, 1), 'landscape guest on a portrait panel: 1x, centred'),
    ((1080, 2220, 540, 960, 1), (0, 0, 1080, 1920, 2, 1), '1.5x guest (540x960): 2x'),
    ((1080, 2220, 1080, 2220, 1), (0, 0, 1080, 2220, 1, 1), 'guest exactly the panel: 1x, whole panel'),
    ((1080, 2220, 400, 700, 1), (140, 0, 800, 1400, 2, 1), 'non-dividing size: 2x, centred horizontally'),
    ((320, 480, 360, 640, 1), (25, 0, 270, 480, 0, 0), 'panel smaller than the guest: window fit (height-limited), linear'),
    ((1080, 2220, 360, 640, 0), (0, 150, 1080, 1920, 0, 0), 'window rule: fractional fit, centred vertically'),
    ((1920, 1080, 360, 640, 0), (656, 0, 607, 1080, 0, 0), 'window rule: portrait guest in a landscape window'),
    ((480, 864, 360, 640, 2), (0, 5, 480, 853, 0, 0), 'kms fit (glserver --fit, Nokia N9): 4/3, full width, centred, linear, no strip'),
    ((480, 864, 640, 360, 2), (0, 297, 480, 270, 0, 0), 'kms fit: landscape guest on the N9 panel'),
    ((0, 2220, 360, 640, 1), (0, 0, 0, 0, 0, 0), 'zero panel width: nothing'),
    ((1080, 2220, 0, 640, 1), (0, 0, 0, 0, 0, 0), 'zero guest width: nothing'),
]


def main():
    d = tempfile.mkdtemp(prefix='gl-present-')
    c, exe = os.path.join(d, 't.c'), os.path.join(d, 't')
    open(c, 'w').write(SRC)
    r = subprocess.run([os.environ.get('CC', 'cc'), '-O1', '-I', os.path.join(ROOT, 'src/qemu-syborg/hw/arm'),
                        '-o', exe, c], capture_output=True, text=True)
    if r.returncode:
        print(r.stderr)
        print('gl_present_layout_test: FAIL (build)')
        return 1
    inp = ''.join('%d %d %d %d %d\n' % a for a, _, _ in CASES)
    out = subprocess.run([exe], input=inp, capture_output=True, text=True).stdout.split('\n')
    fails = 0
    for (a, want, what), line in zip(CASES, out):
        got = tuple(int(v) for v in line.split())
        ok = got == want
        fails += not ok
        print('  %s %s%s' % ('ok' if ok else 'FAIL', what, '' if ok else ': got %s, want %s' % (got, want)))
    print('gl_present_layout_test: %s' % ('FAIL' if fails else 'ok'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

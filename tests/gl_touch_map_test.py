#!/usr/bin/env python3
"""Touch on a phone's own panel (glserver --kms, src/qemu-syborg/hw/arm/syborg_gl_present.h): a physical panel
point -> the guest's absolute pointer units, the key strip under the picture, the digitiser axis scaling.

The guest side (src/standins/exyin) takes the ring's 0..32767 >> 3 = 12-bit units and its default calibration
maps 0..4095 onto the LCD size: guest pixel = units * size / 4096 [inferred: linear default calibration]. For every
physical pixel inside the picture that decode must give the guest pixel the finger is on, at any integer scale
and any guest size: 360x640 at 3x (stock 808 on the Pixel 3a), 540x960 at 2x (the 1.5x build), 1080x1920 at 1x
(the 3x build, docs/research/808-resolution-experiments.md), 640x360 landscape at 1x, centred."""
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = r'''
#include <stdio.h>
#include "syborg_gl_present.h"
/* commands on stdin:
   T pw ph sw sh                 -> "bad" count of physical pixels (full row + full column scan) decoding wrong
   C pw ph sw sh px py           -> "in gx gy": inside, the guest pixel the guest decodes
   H pw ph sw sh px py           -> strip key index or -1
   S pw ph sw sh                 -> "has y0 h"
   A v min max pixels            -> panel pixel */
static int decode(int a, int size) { return (int)(((long long)(a >> 3) * size) / 4096); }
int main(void) {
    char c;
    int pw, ph, sw, sh;
    while (scanf(" %c", &c) == 1) {
        if (c == 'A') {
            int v, mn, mx, px; scanf("%d %d %d %d", &v, &mn, &mx, &px);
            printf("%d\n", sygl_axis(v, mn, mx, px));
            continue;
        }
        scanf("%d %d %d %d", &pw, &ph, &sw, &sh);
        SyglPlace p = sygl_place(pw, ph, sw, sh, 1);
        if (c == 'T') {
            int bad = 0, ax, ay;
            for (int dx = 0; dx < p.w; dx++) {          /* every column along a row */
                sygl_touch(p, sw, sh, p.x + dx, p.y + p.h / 2, &ax, &ay);
                if (decode(ax, sw) != (int)((long long)dx * sw / p.w)) bad++;
            }
            for (int dy = 0; dy < p.h; dy++) {          /* every row along a column */
                sygl_touch(p, sw, sh, p.x + p.w / 2, p.y + dy, &ax, &ay);
                if (decode(ay, sh) != (int)((long long)dy * sh / p.h)) bad++;
            }
            printf("%d\n", bad);
        } else if (c == 'C' || c == 'H') {
            int px, py, ax = -1, ay = -1; scanf("%d %d", &px, &py);
            if (c == 'C') { int in = sygl_touch(p, sw, sh, px, py, &ax, &ay);
                            printf("%d %d %d\n", in, decode(ax, sw), decode(ay, sh)); }
            else printf("%d\n", sygl_strip_hit(pw, ph, p, px, py));
        } else if (c == 'S') {
            int y0 = -1, h = -1, has = sygl_strip(pw, ph, p, &y0, &h);
            printf("%d %d %d\n", has, y0, h);
        }
    }
    return 0;
}
'''

PIXEL = (1080, 2220)


def main():
    d = tempfile.mkdtemp(prefix='gl-touch-')
    c, exe = os.path.join(d, 't.c'), os.path.join(d, 't')
    open(c, 'w').write(SRC)
    r = subprocess.run([os.environ.get('CC', 'cc'), '-O2', '-I', os.path.join(ROOT, 'src/qemu-syborg/hw/arm'),
                        '-o', exe, c], capture_output=True, text=True)
    if r.returncode:
        print(r.stderr)
        print('gl_touch_map_test: FAIL (build)')
        return 1
    cases = []          # (command, expected output, what)
    for sw, sh, what in [(360, 640, 'stock 808, 3x'), (540, 960, '1.5x build, 2x'), (1080, 1920, '3x build, 1x'),
                         (640, 360, 'landscape guest, 1x centred'), (1080, 2220, 'guest = panel'),
                         (400, 700, 'odd size, 2x')]:
        cases.append(('T %d %d %d %d' % (PIXEL + (sw, sh)), '0', 'every physical pixel -> its guest pixel: ' + what))
    cases += [
        ('C 1080 2220 360 640 0 0', '1 0 0', 'top-left physical pixel: guest pixel 0,0'),
        ('C 1080 2220 360 640 1079 1919', '1 359 639', 'bottom-right of the 3x picture: guest 359,639'),
        ('C 1080 2220 360 640 4 5', '1 1 1', '3x: physical 4,5 is in guest pixel 1,1'),
        ('C 1080 2220 360 640 500 2000', '0 166 639', 'in the strip: clamped to the bottom row, outside'),
        ('C 1080 2220 640 360 100 100', '0 0 100', 'left of a centred landscape picture: clamped to x 0, outside'),
        ('C 1080 2220 1080 1920 1079 1919', '1 1079 1919', '3x build at 1x: the last pixel'),
        ('C 1080 2220 1080 2220 1079 2219', '1 1079 2219', 'guest = panel (2220 rows > 2048): the last pixel'),
        ('S 1080 2220 360 640', '1 1920 300', 'strip: the 300 rows under the 3x picture'),
        ('S 1080 2220 1080 1920', '1 1920 300', 'strip under the 3x build at 1x'),
        ('S 1080 2220 1080 2220', '0 -1 -1', 'no strip when the picture fills the panel'),
        ('S 1080 2010 360 640', '0 -1 -1', 'no strip with 90 free rows (< 96)'),
        ('H 1080 2220 360 640 10 2100', '0', 'strip left third: call'),
        ('H 1080 2220 360 640 540 2219', '1', 'strip middle, last row: menu'),
        ('H 1080 2220 360 640 1079 1920', '2', 'strip right, first row: end'),
        ('H 1080 2220 360 640 540 1919', '-1', 'last picture row: not the strip'),
        ('H 1080 2220 1080 2220 540 2100', '-1', 'no strip: no key'),
        ('A 0 0 1079 1080', '0', 'axis: min -> 0'),
        ('A 1079 0 1079 1080', '1079', 'axis: max -> last pixel'),
        ('A 2219 0 4095 2220', '1202', 'axis: a wider digitiser range scales'),
        ('A 5000 0 1079 1080', '1079', 'axis: beyond max clamps'),
        ('A -5 0 1079 1080', '0', 'axis: below min clamps'),
        ('A 5 7 7 1080', '0', 'axis: an empty range gives 0'),
    ]
    out = subprocess.run([exe], input='\n'.join(x for x, _, _ in cases) + '\n', capture_output=True,
                         text=True).stdout.split('\n')
    fails = 0
    for (cmd, want, what), got in zip(cases, out):
        ok = got.strip() == want
        fails += not ok
        print('  %s %s%s' % ('ok' if ok else 'FAIL', what, '' if ok else ': got %r, want %r' % (got, want)))
    print('gl_touch_map_test: %s' % ('FAIL' if fails else 'ok'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

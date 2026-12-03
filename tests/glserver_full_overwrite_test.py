#!/usr/bin/env python3
"""glserver --present-swap: an OpenVG image fill counts as a whole-surface overwrite only when it is one.

Bug 2026-12-02 (outside review of the N9 GL layer): vg_fill took any SRC image fill with 4 edges whose box held the
surface as "the whole surface is overwritten" and skipped copying the surface's content back after a swapping present.
A diamond whose box covers the surface, or a surface-sized rectangle painted with an image smaller than the surface,
left pixels of the old content undrawn: those pixels then showed whatever the swapped-in texture held. Now the edges
must be the surface's rectangle and the image must cover every pixel centre.
This runs the steps on a copying and a swapping server and compares the composed frames and a read of the surface:
  red, presented; blue, presented (a swapping server's surface now holds the red texture), then a diamond (box over
  the surface) of an image, SRC, presented; green, presented, then a full rectangle of an image twice smaller (scale
  2: half the surface outside it), presented; yellow, presented, then a full rectangle of a covering image (the real
  whole overwrite), presented. A present and the fill after it share one step: the harness reads the surface after
  each step, and that read copies the content back.

    python3 tests/glserver_full_overwrite_test.py     (needs a host GL; skips without one)
"""
import os, re, struct, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_present_swap_test as PS

SURF, TEX, VG_FILL = 1, 3, 11
S1, S2, N, K = PS.S1, PS.S2, PS.N, 0xC4
f2u = lambda f: struct.unpack('<I', struct.pack('<f', f))[0]


def image_fill(pts, scale=1.0):
    e = []
    for i in range(len(pts)):
        (x0, y0), (x1, y1) = pts[i], pts[(i + 1) % len(pts)]
        e += [f2u(x0), f2u(y0), f2u(x1), f2u(y1)]
    pb = [K, N, N, 1, 0] + [f2u(v) for v in (scale, 0, 0, 0, scale, 0, 0, 0, 1)]   # mode 0: normal image
    fill = [S1, 0, 0x2000, 1, 0xff000000, len(pb)] + pb + [0, len(pts)] + e
    return [VG_FILL, 2 + len(fill)] + fill


TEXCMD = [TEX, 8 + N * N, K, 1, N, N, 0, N] + [0xff000000 | (x * 30) << 16 | (y * 30) << 8 | 0x80
                                               for y in range(N) for x in range(N)]
DIAMOND = [(N / 2, -1), (N + 1, N / 2), (N / 2, N + 1), (-1, N / 2)]
RECT = [(0, 0), (N, 0), (N, N), (0, N)]
# each fill follows a present in the same step: a read between them (the harness reads the surface after each step)
# would copy the content back and hide the bug
STEPS = [
    ('red, presented', [SURF, 6, S1, N, N, 2, SURF, 6, S2, N, N, 2] + TEXCMD + PS.clear(S1, 0xffff0000) + PS.present(S1)),
    ('blue, presented, then a diamond of an image (box over the surface), presented',
     PS.clear(S1, 0xff0000ff) + PS.present(S1) + image_fill(DIAMOND) + PS.present(S1)),
    ('green, presented, then a full rectangle of an image twice smaller, presented',
     PS.clear(S1, 0xff00ff00) + PS.present(S1) + image_fill(RECT, 2.0) + PS.present(S1)),
    ('yellow, presented, then a full rectangle of a covering image, presented',
     PS.clear(S1, 0xffffff00) + PS.present(S1) + image_fill(RECT) + PS.present(S1)),
]


def main():
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    PS.STEPS = STEPS
    os.environ['SYBORG_GL_STATS'] = '1'      # the server prints present_swap's restores at its end
    a = PS.run([])
    b = PS.run(['--present-swap'])
    if a is None or b is None:
        print('  SKIP: no host GL here')
        return 77
    for i, (name, _) in enumerate(STEPS):
        fa, fb = [v & 0xffffff for v in a[0][i]], [v & 0xffffff for v in b[0][i]]
        bad = sum(x != y for x, y in zip(fa, fb))
        PS.check(fa == fb and any(fa), 'step %d, %s: the same frame (%d pixels differ)' % (i + 1, name, bad))
        ra, rb = [v & 0xffffff for v in a[1][i]], [v & 0xffffff for v in b[1][i]]
        PS.check(ra == rb, 'step %d: a read of the surface gives the same content' % (i + 1))
    f2 = [v & 0xffffff for v in a[0][1]]
    PS.check(f2[0] == 0x0000ff and f2[N * N // 2 + N // 2] != 0x0000ff,
             'reference: the diamond left blue corners and drew its middle (%06x, %06x)' % (f2[0], f2[N * N // 2 + N // 2]))
    m = re.search(r'present_swap: (\d+) swaps, (\d+) restores, (\d+) restores not needed', b[2])
    PS.check(m is not None and int(m.group(3)) == 1,
             'the covering rectangle (step 4) still needs no copy back, and only it (%s)' % (m.group(0) if m else 'no stats'))
    print('glserver_full_overwrite_test: %s' % ('PASS' if not PS.fails else '%d FAILED' % PS.fails))
    return 1 if PS.fails else 0


if __name__ == '__main__':
    sys.exit(main())

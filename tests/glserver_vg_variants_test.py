#!/usr/bin/env python3
"""OpenVG fills on the specialised paint shaders (the paint coordinate as a varying for an affine paint, the mode a
constant, no bounds test when the fill's box maps inside the image), with the stencil discarded at pass ends and convex contours drawn
without the stencil pass, draw what the generic shader drew through the stencil.

Bug 2026-12-02 (Nokia N9, PowerVR SGX530, "uber-shader"): every OpenVG fill ran one paint shader that branched on
uniforms (paint kind, colour transform, blend), and its stencil pass ran it too; the SGX530 executed every branch for
every pixel, ~100 ms per fill, 2 fps. Now the cover pass uses a variant compiled per (kind, colour transform, blend)
and the stencil pass a colourless program. This runs the same fills (colour, image, pattern, linear and radial
gradients; with and without a colour transform; src-over and the shader blends multiply, darken, lighten) over a
coloured background twice, on the generic program (SYBORG_GL_VG_GENERIC=1) and on the variants, on GLES 2 (the N9's
path), and compares the pixels (+-1 per channel).

    python3 tests/glserver_vg_variants_test.py     (needs a host GL; skips without one)
"""
import os, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G

SURF, TEX, READ, OWNER, VG_CLEAR, VG_FILL = 1, 3, 7, 8, 10, 11
S, S2, K, N = 0xB1, 0xB3, 0xC0, 16         # surfaces, texture key, surface size
f2u = lambda f: struct.unpack('<I', struct.pack('<f', f))[0]


def contour(pts):
    e = []
    for i in range(len(pts)):
        (x0, y0), (x1, y1) = pts[i], pts[(i + 1) % len(pts)]
        e += [f2u(x0), f2u(y0), f2u(x1), f2u(y1)]
    return len(pts), e


def shapes():
    import math
    rect = [(2.5, 3.0), (13.5, 3.0), (13.5, 12.25), (2.5, 12.25)]
    circle = [(8 + 6.3 * math.cos(2 * math.pi * k / 64), 8 + 6.3 * math.sin(2 * math.pi * k / 64)) for k in range(64)]
    return [('star', star()), ('rect', contour(rect)), ('circle', contour(circle)),
            ('circle cw', contour(circle[::-1]))]


def star():
    pts = [(8, 1), (10, 6), (15, 6), (11, 9), (13, 15), (8, 11), (3, 15), (5, 9), (1, 6), (6, 6)]
    e = []
    for i in range(len(pts)):
        (x0, y0), (x1, y1) = pts[i], pts[(i + 1) % len(pts)]
        e += [f2u(x0 + .25), f2u(y0 + .25), f2u(x1 + .25), f2u(y1 + .25)]
    return len(pts), e


MATRICES = {'out': (0.6, 0, 1, 0, 0.6, 1.5, 0, 0, 1),        # the box reaches outside the image (bounds test)
            'in': (0.4, 0.05, 0.6, -0.05, 0.4, 1.0, 0, 0, 1),  # the box maps inside it (no bounds test, no discard)
            'persp': (0.6, 0, 1, 0, 0.6, 1.5, 0.01, 0.005, 1)}  # not affine: the coordinate per pixel


def paint(kind, mode=None, matrix='out'):
    ident = [f2u(v) for v in (1, 0, 0, 0, 1, 0, 0, 0, 1)]
    if kind == 0:
        return []
    if kind in (1, 2):                         # key, w, h, quality, mode/tiling, matrix (surface -> image pixels)
        md = mode if mode is not None else (2 if kind == 2 else 1)
        return [K, 8, 8, 1, md] + [f2u(v) for v in MATRICES[matrix]]
    stops = [f2u(v) for v in (0, 1, 0.2, 0.1, 1, 0.6, 0.1, 0.9, 0.3, 0.8, 1, 0, 0.3, 1, 0.5)]
    geo = (0.5, 0.5, 15.5, 12.0, 0) if kind == 3 else (8.5, 8.5, 6.5, 7.0, 7.5)
    sp = mode if mode is not None else (1 if kind == 3 else 2)
    return ident + [sp, 0] + [f2u(v) for v in geo] + [3] + stops


def commands():
    c = [OWNER, 3, 5, SURF, 6, S, N, N, 2, SURF, 6, S2, N, N, 2]
    tex = [(0xff000000 | (x * 30) << 16 | (y * 30) << 8 | 0x40) for y in range(8) for x in range(8)]
    c += [TEX, 8 + 64, K, 1, 8, 8, 0, 8] + tex
    cases, off = [], 0
    for shape, (ne, edges) in shapes():
      for kind in (0, 1, 2, 3, 4):
        for ct in (0, 1):
            for blend in (0x2001, 0x2005, 0x2007, 0x2008):
                pb = paint(kind)
                fill = [S, 0, blend, kind, 0xc0806040, len(pb)] + pb + [0, ne] + edges
                if ct:
                    fill += [1] + [f2u(v) for v in (0.8, 1.2, 0.5, 0.9, 0.1, -0.05, 0.2, 0.0)]
                c += [VG_CLEAR, 5, S, 0x90304060, 0]
                c += [VG_FILL, 2 + len(fill)] + fill
                # another surface's fill ends S's pass (its stencil discarded), then S again (cleared before the fill)
                c += [VG_FILL, 2 + len(fill)] + [S2] + fill[1:]
                c += [VG_FILL, 2 + len(fill)] + fill
                c += [READ, 6, S, off, 0, N]
                cases.append((shape, kind, ct, blend, off))
                off += N * N * 4
    # N9 2026-12-02 (paint coordinate as a varying, mode as a constant, no bounds test inside the image): every image
    # mode and pattern tiling with a box inside the image, reaching outside it, and a perspective (per-pixel) matrix;
    # every gradient spread
    ne, edges = shapes()[1][1]
    sweep = [(k, md, mx) for k, modes in ((1, 3), (2, 4)) for md in range(modes) for mx in MATRICES] + \
            [(k, sp, 'out') for k in (3, 4) for sp in range(3)]
    for kind, md, mx in sweep:
        for blend in (0x2000, 0x2001):
            pb = paint(kind, md, mx)
            fill = [S, 0, blend, kind, 0xc0806040, len(pb)] + pb + [0, ne] + edges
            c += [VG_CLEAR, 5, S, 0x90304060, 0, VG_FILL, 2 + len(fill)] + fill + [READ, 6, S, off, 0, N]
            cases.append(('rect %s mode %d' % (mx, md), kind, 0, blend, off))
            off += N * N * 4
    return c, cases, off


def run(env_extra):
    d = tempfile.mkdtemp()
    path = os.path.join(d, 'gl.chan')
    open(path, 'wb').truncate(G.BYTES)
    err = open(path + '.err', 'w')
    env = dict(os.environ, SYBORG_GL_ES2='1', **{k: v for k, v in env_extra.items() if v is not None})
    for k in [k for k, v in env_extra.items() if v is None]:
        env.pop(k, None)                       # None: unset (the reference run of a switch under test)
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path], stderr=err, env=env)
    c = G.Chan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10:
        time.sleep(0.01)
    if not c.rd('CAPS') & 1:
        c.put('MAGIC', 0)
        srv.wait(10)
        return None
    cmds, cases, outlen = commands()
    b = struct.pack('<%dI' % len(cmds), *cmds)
    G.RAM[0:len(b)] = b
    out = (len(b) + 0xffff) & ~0xffff          # after the commands
    assert out + outlen <= len(G.RAM), 'fake RAM too small'
    G.RAM[out:out + outlen] = b'\0' * outlen
    c.wr('BUF', G.PHYS); c.wr('LEN', len(b)); c.wr('OUT', G.PHYS + out); c.wr('OUTLEN', outlen)
    c.wr('PID', 5); c.wr('FLAGS', 1)
    res = c.wr('EXEC', 1)
    px = {(sh, k, t, bl): struct.unpack_from('<%dI' % (N * N), G.RAM, out + o) for sh, k, t, bl, o in cases}
    c.put('MAGIC', 0)
    try:
        srv.wait(10)
    except subprocess.TimeoutExpired:
        srv.kill()
    return res, px, open(path + '.err').read()


def main():
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    a = run({'SYBORG_GL_VG_GENERIC': '1', 'SYBORG_GL_NO_DISCARD': '1', 'SYBORG_GL_NO_VBO_RING': '1',
             'SYBORG_GL_NO_CONVEX': '1', 'SYBORG_GL_VG_NO_FASTP': '1', 'SYBORG_GL_VG_VIEWPORT': None})   # as before
    b = run({})
    if a is None or b is None:
        print('  SKIP: no host GL here')
        return 77
    fails = 0
    (ra, pa, _), (rb, pb, logb) = a, b
    if ra or rb or 'paint variant' in logb:
        print('  FAIL runs: %x %x %s' % (ra, rb, [l for l in logb.splitlines() if 'variant' in l][:3]))
        return 1
    painted = 0
    for key in pa:
        diff = max(max(abs(((x >> s) & 255) - ((y >> s) & 255)) for s in (0, 8, 16))
                   for x, y in zip(pa[key], pb[key]))
        painted += any(v != pa[key][0] for v in pa[key])
        ok = diff <= 1
        fails += not ok
        if not ok:
            print('  FAIL %s kind %d ct %d blend %x: max channel difference %d' % (key[0], key[1], key[2], key[3], diff))
    print('  %s %d fills: variants draw as the generic shader (+-1); %d of them visibly painted' % (
        'ok' if not fails else 'FAIL', len(pa), painted))
    fails += painted < len(pa) * 3 // 4
    print('glserver_vg_variants_test: %s' % ('PASS' if not fails else 'FAILED'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

#!/usr/bin/env python3
"""glserver's measurement switches (docs/research/n9-speed-roadmap.md, measurement step after the outside review,
2026-12-02): which part of the SGX's drawing costs what, and what the renderer fixes would remove.
  - SIGUSR2 with SYBORG_GL_DIAG_FILE: the file's word sets the mode: "sblend" drops only OpenVG fills with a shader
    blend (multiply/darken/lighten), "fills" every fill, "compose" only the composition's layer draws, "off" none;
    the protocol is unchanged (every run returns 0).
  - SYBORG_GL_COUNTS=1: the "counts per frame" line (printed every 5 s and at the server's end): layers, their pixels,
    opaque layers' pixels (blended for nothing), layers hidden whole under a later opaque layer, shader-blend copies by
    mode and bytes.
Scene: a 16x16 OpenVG surface cleared grey, a src-over red rectangle and a multiply blue rectangle; a composition of
three guest layers on a 16x16 screen: A (ARGB, full), B (XRGB, opaque, full, over A: A hidden), C (ARGB, alpha 170,
4x4).

    python3 tests/glserver_diag_modes_test.py     (needs a host GL; skips without one)
"""
import os, re, signal, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G

SURF, READ, OWNER, VG_CLEAR, VG_FILL, COMPOSE = 1, 7, 8, 10, 11, 14
S, N = 0xB5, 16
GLCHAN_FRAME, W_FRAME_SEQ = 56 << 20, 32
f2u = lambda f: struct.unpack('<I', struct.pack('<f', f))[0]
fails = 0


def check(cond, what):
    global fails
    fails += not cond
    print('  %s %s' % ('ok' if cond else 'FAIL', what))


def fill(blend, argb, x0, y0, x1, y1):
    pts = [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]
    e = []
    for i in range(4):
        (a, b), (c, d) = pts[i], pts[(i + 1) % 4]
        e += [f2u(a), f2u(b), f2u(c), f2u(d)]
    f = [S, 0, blend, 0, argb, 0] + [0, 4] + e
    return [VG_FILL, 2 + len(f)] + f


def layer(sid, rect, fmt, alpha, off):
    x0, y0, x1, y1 = rect
    w, h = x1 - x0, y1 - y0
    return [sid, 1, 2, 3, x0, y0, x1, y1, 0, 0, w, h, alpha, fmt, G.PHYS + off, w * 4, w, h, 1]


LAYERS = [((0, 0, N, N), 1, 255), ((0, 0, N, N), 0 | 0x400, 255), ((2, 2, 6, 6), 1, 170)]


def scene():
    c = [OWNER, 3, 5, SURF, 6, S, N, N, 2, VG_CLEAR, 5, S, 0xff808080, 0]
    c += fill(0x2001, 0xffff0000, 1, 1, 7, 7)          # src over: red
    c += fill(0x2005, 0xff0000ff, 9, 9, 15, 15)        # multiply: blue (a shader blend)
    c += [READ, 6, S, 0, 0, N]
    ls = []
    for k, (r, fmt, a) in enumerate(LAYERS):
        ls += layer(0x5000 + k, r, fmt, a, 0x10000 + k * 0x1000)
    c += [COMPOSE, 2 + 5 + len(ls), 0, N, N, N * 4, len(LAYERS)] + ls
    return c


def run(c, cmds):
    for k, (r, fmt, a) in enumerate(LAYERS):
        w, h = r[2] - r[0], r[3] - r[1]
        col = (0xff00ff00, 0xffffff00, 0x80ff00ff)[k]
        G.RAM[0x10000 + k * 0x1000:0x10000 + k * 0x1000 + w * h * 4] = struct.pack('<I', col) * (w * h)
    b = struct.pack('<%dI' % len(cmds), *cmds)
    G.RAM[0:len(b)] = b
    G.RAM[0x8000:0x8000 + N * N * 4] = b'\0' * (N * N * 4)
    seq0 = struct.unpack_from('<I', c.m, 4 * W_FRAME_SEQ)[0]
    c.wr('BUF', G.PHYS); c.wr('LEN', len(b)); c.wr('OUT', G.PHYS + 0x8000); c.wr('OUTLEN', N * N * 4)
    c.wr('PID', 5); c.wr('FLAGS', 3)
    c.wr('EXEC', 1)
    res = c.rd('EXEC')
    t0 = time.time()
    while struct.unpack_from('<I', c.m, 4 * W_FRAME_SEQ)[0] in (seq0, seq0 | 1) and time.time() - t0 < 2:
        time.sleep(0.005)
    surf = list(struct.unpack_from('<%dI' % (N * N), G.RAM, 0x8000))
    frame = list(struct.unpack_from('<%dI' % (N * N), c.m, GLCHAN_FRAME))
    return res, surf, frame


def main():
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    d = tempfile.mkdtemp()
    path, modef = os.path.join(d, 'gl.chan'), os.path.join(d, 'mode')
    open(path, 'wb').truncate(G.BYTES)
    env = dict(os.environ, SYBORG_GL_ES2='1', SYBORG_GL_COUNTS='1', SYBORG_GL_DIAG_FILE=modef)
    env.pop('SYBORG_GL_STATS', None)
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path],
                           stderr=open(path + '.err', 'w'), env=env)
    c = G.Chan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10:
        time.sleep(0.01)
    out = {}
    try:
        if not c.rd('CAPS') & 1:
            print('  SKIP: no host GL here')
            return 77
        cmds = scene()
        out['first'] = run(c, cmds)
        for mode in ('sblend', 'fills', 'compose', 'off'):
            open(modef, 'w').write(mode + '\n')
            srv.send_signal(signal.SIGUSR2)
            time.sleep(0.3)
            out[mode] = run(c, cmds)
    finally:
        c.put('MAGIC', 0)
        try:
            srv.wait(10)
        except subprocess.TimeoutExpired:
            srv.kill()
    log = open(path + '.err').read()
    if any(v[0] for v in out.values()):
        print('\n'.join('    | ' + l for l in log.splitlines()[-40:]))
    px = lambda img, x, y: img[y * N + x] & 0xffffff
    check(all(v[0] == 0 for v in out.values()), 'every run succeeds (the protocol is unchanged): %s' % {k: '%x' % v[0] for k, v in out.items()})
    _, s0, f0 = out['first']
    red, blue = px(s0, 3, 3), px(s0, 12, 12)
    check(red != px(s0, 0, 0) and blue != px(s0, 0, 0), 'drawn: the red and the multiplied rectangle (%06x %06x on %06x)'
          % (red, blue, px(s0, 0, 0)))
    _, s1, _ = out['sblend']
    check(px(s1, 3, 3) == red and px(s1, 12, 12) == px(s1, 0, 0), 'sblend: src-over drawn, multiply not')
    _, s2, _ = out['fills']
    check(px(s2, 3, 3) == px(s2, 0, 0) and px(s2, 12, 12) == px(s2, 0, 0), 'fills: no fill drawn, the clear is')
    _, s3, f3 = out['compose']
    check(s3 == s0, 'compose: the fills drawn as at first')
    check(len(set(v & 0xffffff for v in f3)) <= 1 and f3 != f0, 'compose: no layer drawn in the frame')
    _, s4, f4 = out['off']
    check(s4 == s0 and f4 == f0, 'off: everything as at first')
    for m in ('sblend', 'fills', 'compose', 'off'):
        check('mode %s)' % m in log, 'the server logs mode %s' % m)
    m = re.findall(r'counts per frame \((\d+) frames\): (.*)', log)
    check(len(m) >= 1, 'a counts line at the end (%d)' % len(m))
    names = ['layers', 'px', 'opaque-blended px', 'hidden', 'hidden-px', 'sblend-copies multiply', 'darken',
             'lighten', 'sblend-bytes', 'fills', 'fill-cover-px', 'uploads', 'upload-bytes', 'rt-changes', 'draws']
    tot, nfr = dict.fromkeys(names, 0.0), 0
    for frames, rest in m:              # each line: per frame since the one before; summed back over the frames
        vals = re.findall(r'(-?[0-9.]+)', re.sub(r'[a-z-]+[a-z]', ' ', rest))
        for k, v in zip(names, vals):
            tot[k] += float(v) * int(frames)
        nfr += int(frames)
    check(nfr == 5, 'five frames counted (%d)' % nfr)
    per = {k: v / max(nfr, 1) for k, v in tot.items()}
    want = {'layers': 3, 'px': N * N * 2 + 16, 'opaque-blended px': N * N, 'hidden': 1, 'hidden-px': N * N,
            'sblend-copies multiply': 3 / 5.0, 'sblend-bytes': 3 / 5.0 * N * N * 4}
    for k, v in want.items():               # the multiply fill ran in 3 of the 5 runs (not in "sblend", "fills")
        check(abs(per[k] - v) < 0.01, 'counts per frame: %s %.2f (want %.2f)' % (k, per[k], v))
    print('glserver_diag_modes_test: %s' % ('PASS' if not fails else '%d FAILED' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

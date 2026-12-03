#!/usr/bin/env python3
"""glserver skips a glBindFramebuffer of the framebuffer already bound (bug: PowerVR SGX530 with TI's 1.17 user
space kicks the TA on every bind, even of the bound one: one kick per OpenVG fill, ~21 per frame of a menu scroll on
the Nokia N9, 2026-12-03). Checks, on a real server (host GL; skips without one), with SYBORG_GL_COUNTS=1 (the
measurement build's "fb-binds": binds that reached the driver):
  - eight fills in a row on one surface: fewer binds than with SYBORG_GL_REBIND_SAME=1 (every bind, as before), and
    the same pixels;
  - the skip does not outlive the framebuffer: the surface freed (its framebuffer deleted while bound: GL leaves the
    binding at 0) and made again (the driver may hand out the same name), then cleared and filled: the new pixels,
    not the old surface's and not the window's;
  - a guest GLES context made current in between (another binding of its own) and the device's fills after it land
    on the surface.

    python3 tests/glserver_fb_rebind_test.py
"""
import os, re, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G

SURF, SURF_FREE, READ, OWNER, VG_CLEAR, VG_FILL = 1, 2, 7, 8, 10, 11
GL2_NEW, GL2_CURRENT, GL2_FREE = 21, 22, 23
S, N = 0xB5, 16
f2u = lambda f: struct.unpack('<I', struct.pack('<f', f))[0]
fails = 0


def check(cond, what):
    global fails
    fails += not cond
    print('  %s %s' % ('ok' if cond else 'FAIL', what))


def fill(argb, x0, y0, x1, y1):
    pts = [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]
    e = []
    for i in range(4):
        (a, b), (c, d) = pts[i], pts[(i + 1) % 4]
        e += [f2u(a), f2u(b), f2u(c), f2u(d)]
    f = [S, 0, 0x2001, 0, argb, 0] + [0, 4] + e      # src over, colour paint, no scissor
    return [VG_FILL, 2 + len(f)] + f


COLOURS = [0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffff00, 0xffff00ff, 0xff00ffff, 0xff800000, 0xff008000]


def eight_fills():
    c = [OWNER, 3, 5, SURF, 6, S, N, N, 2, VG_CLEAR, 5, S, 0xff808080, 0]
    for k, col in enumerate(COLOURS):                   # one 2x2 square each, along the diagonal
        c += fill(col, 2 * k, 2 * k, 2 * k + 2, 2 * k + 2)
    return c + [READ, 6, S, 0, 0, N]


def remade():
    c = [OWNER, 3, 5, SURF, 6, S, N, N, 2, VG_CLEAR, 5, S, 0xff808080, 0]
    c += fill(0xffff0000, 0, 0, N, N)                   # the old surface: all red
    c += [SURF_FREE, 3, S, SURF, 6, S, N, N, 2]         # its framebuffer deleted while bound, a new one made
    c += [VG_CLEAR, 5, S, 0xff000000, 0]
    c += fill(0xff00ff00, 4, 4, 12, 12)                 # green square on black
    c += fill(0xff0000ff, 0, 0, 2, 2)                   # blue corner (a second fill: the skip after the remake)
    return c + [READ, 6, S, 0, 0, N]


def with_context():
    ctx = 0x7700
    c = [OWNER, 3, 5, SURF, 6, S, N, N, 2, VG_CLEAR, 5, S, 0xff808080, 0]
    c += fill(0xffff0000, 0, 0, 4, 4)
    c += [GL2_NEW, 5, ctx, 0, 2, GL2_CURRENT, 6, ctx, S, N, N]     # a guest context binds the surface's own fbo
    c += [GL2_CURRENT, 6, ctx, 0, 0, 0]
    c += fill(0xff00ff00, 8, 8, 12, 12)
    c += fill(0xff0000ff, 12, 12, 16, 16)
    c += [GL2_FREE, 3, ctx]
    return c + [READ, 6, S, 0, 0, N]


def run(c, cmds):
    b = struct.pack('<%dI' % len(cmds), *cmds)
    G.RAM[0:len(b)] = b
    G.RAM[0x8000:0x8000 + N * N * 4] = b'\0' * (N * N * 4)
    c.wr('BUF', G.PHYS); c.wr('LEN', len(b)); c.wr('OUT', G.PHYS + 0x8000); c.wr('OUTLEN', N * N * 4)
    c.wr('PID', 5); c.wr('FLAGS', 3)
    c.wr('EXEC', 1)
    res = c.rd('EXEC')
    return res, list(struct.unpack_from('<%dI' % (N * N), G.RAM, 0x8000))


def server(scene, rebind):
    d = tempfile.mkdtemp()
    path = os.path.join(d, 'gl.chan')
    open(path, 'wb').truncate(G.BYTES)
    env = dict(os.environ, SYBORG_GL_ES2='1', SYBORG_GL_COUNTS='1')
    env.pop('SYBORG_GL_STATS', None)
    env.pop('SYBORG_GL_REBIND_SAME', None)
    if rebind:
        env['SYBORG_GL_REBIND_SAME'] = '1'
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path],
                           stderr=open(path + '.err', 'w'), env=env)
    c = G.Chan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10:
        time.sleep(0.01)
    try:
        if not c.rd('CAPS') & 1:
            return None
        res, px = run(c, scene)
    finally:
        c.put('MAGIC', 0)
        try:
            srv.wait(10)
        except subprocess.TimeoutExpired:
            srv.kill()
    log = open(path + '.err').read()
    m = re.findall(r'counts per frame \((\d+) frames\):.* fb-binds ([0-9.]+)', log)
    binds = sum(float(b) * max(int(f), 1) for f, b in m) if m else None
    if res:
        print('\n'.join('    | ' + l for l in log.splitlines()[-30:]))
    return res, px, binds


def main():
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    if open(os.path.join(ROOT, 'build/hosted/glserver/.diag')).read().strip() == '0':
        print('  SKIP: a release build (no counts)')
        return 77
    px = lambda img, x, y: img[y * N + x] & 0xffffff
    rgb = lambda v: v & 0xffffff
    a = server(eight_fills(), False)
    if a is None:
        print('  SKIP: no host GL here')
        return 77
    b = server(eight_fills(), True)
    check(a[0] == 0 and b[0] == 0, 'eight fills run (%x, %x)' % (a[0], b[0]))
    check(a[2] is not None and b[2] is not None, 'fb-binds counted (%s, %s)' % (a[2], b[2]))
    if a[2] is not None and b[2] is not None:
        check(a[2] + 7 <= b[2], 'eight fills on one surface: %d binds, %d when every bind reaches the driver' %
              (a[2], b[2]))
    check(a[1] == b[1], 'the same pixels with and without the skip')
    # READ of a GL surface: row 0 is VG y 0 (both bottom-up here): square k is at (2k, 2k)
    ok = all(px(a[1], 2 * k, 2 * k) == rgb(col) for k, col in enumerate(COLOURS))
    check(ok, 'every fill landed on the surface: %s' % [hex(px(a[1], 2 * k, 2 * k)) for k in range(8)])

    r2 = server(remade(), False)
    check(r2[0] == 0, 'free and remake the bound surface: runs (%x)' % r2[0])
    check(px(r2[1], 8, 8) == 0x00ff00 and px(r2[1], 0, 0) == 0x0000ff and px(r2[1], 14, 14) == 0,
          'the remade surface has the new fills on black, not the old red (%06x %06x %06x)' %
          (px(r2[1], 8, 8), px(r2[1], 0, 0), px(r2[1], 14, 14)))

    r3 = server(with_context(), False)
    check(r3[0] == 0, 'a guest context made current in between: runs (%x)' % r3[0])
    check(px(r3[1], 1, 1) == 0xff0000 and px(r3[1], 9, 9) == 0x00ff00 and px(r3[1], 13, 13) == 0x0000ff,
          'the fills before and after the guest context land on the surface (%06x %06x %06x)' %
          (px(r3[1], 1, 1), px(r3[1], 9, 9), px(r3[1], 13, 13)))
    print('glserver_fb_rebind_test: %s' % ('PASS' if not fails else '%d FAILED' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

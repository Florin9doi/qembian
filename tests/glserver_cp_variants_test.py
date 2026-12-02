#!/usr/bin/env python3
"""glserver's composition programs per layer format (the format a constant) compose the same frame as the one program
that took the format as a uniform (SYBORG_GL_CP_GENERIC=1).

N9 2026-12-02 (tools/hosted/n9/fillprobe.c on the PowerVR SGX530): a branch on a uniform runs per pixel there, 155 ->
24 Mpx/s; the composition shader branched on the layer format and on RGB out for every pixel of every layer. Now
cp_use binds a program per (format, RGB out). This composes, on GLES 2, guest layers in every format (XRGB, ARGB,
ARGB premultiplied, RGB 565), translucent and opaque-flagged, overlapping, and a host image (an OpenVG surface
presented) drawn blended and opaque, and compares the frames of the two servers (exactly).

    python3 tests/glserver_cp_variants_test.py      (needs a host GL; skips without one)
"""
import os, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G

SURF, OWNER, VG_CLEAR, VG_PRESENT, COMPOSE = 1, 8, 10, 13, 14
GLCHAN_FRAME, W_FRAME_SEQ = 56 << 20, 32
OPAQUE = 0x400
W, H = 16, 12
VGS = 0xE1


def guest_pixels(fmt, seed):
    """the layer's bytes in guest memory and its stride"""
    if fmt == 3:
        words = [((x * 2 + seed) & 31) << 11 | ((y * 5 + seed) & 63) << 5 | ((x + y) & 31) for y in range(H) for x in range(W)]
        return struct.pack('<%dH' % len(words), *words), W * 2
    out = []
    for y in range(H):
        for x in range(W):
            a = (x * 16 + y * 9 + seed) & 255
            r, g, b = (x * 15 + seed) & 255, (y * 20) & 255, (x * y + seed) & 255
            if fmt == 2:                    # premultiplied: no channel above alpha
                r, g, b = r * a // 255, g * a // 255, b * a // 255
            out.append(a << 24 | r << 16 | g << 8 | b)
    return struct.pack('<%dI' % len(out), *out), W * 4


def commands():
    cmds = [OWNER, 3, 5, SURF, 6, VGS, W, H, 2,
            VG_CLEAR, 5, VGS, 0x80c04020, 0, VG_CLEAR, 9, VGS, 0xff2080ff, 1, 3, 3, 6, 5,
            VG_PRESENT, 7, VGS, 0x99, 1, 2, 3]
    layers, ram = [], {}
    off = 0x10000
    n = 0
    for fmt in (0, 1, 2, 3):
        for opaque in (0, OPAQUE):
            for alpha in (255, 170):
                data, stride = guest_pixels(fmt, n * 37)
                ram[off] = data
                x0, y0 = (n % 4) * 5, (n // 4) * 3
                layers += [0x4000 + n, 1, 2, 3, x0, y0, x0 + W, y0 + H, 0, 0, W, H, alpha, fmt | opaque,
                           G.PHYS + off, stride, W, H, 1]
                off += 0x1000
                n += 1
    for opaque in (0, OPAQUE):                 # the presented OpenVG surface: a host image
        for alpha in (255, 120):
            layers += [0x99, 1, 2, 3, 2 + n % 3, 1, 2 + n % 3 + W, 1 + H, 0, 0, W, H, alpha, 1 | opaque, 0, 0, W, H, 0]
            n += 1
    SW, SH = 40, 30
    nl = len(layers) // 19
    cmds += [COMPOSE, 2 + 5 + len(layers), 0, SW, SH, SW * 4, nl] + layers
    return cmds, ram, SW, SH


def run(env_extra):
    d = tempfile.mkdtemp()
    path = os.path.join(d, 'gl.chan')
    open(path, 'wb').truncate(G.BYTES)
    env = dict(os.environ, SYBORG_GL_ES2='1', **env_extra)
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path],
                           stderr=open(path + '.err', 'w'), env=env)
    c = G.Chan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10:
        time.sleep(0.01)
    if not c.rd('CAPS') & 1:
        c.put('MAGIC', 0)
        srv.wait(10)
        return None
    cmds, ram, SW, SH = commands()
    for o, data in ram.items():
        G.RAM[o:o + len(data)] = data
    b = struct.pack('<%dI' % len(cmds), *cmds)
    G.RAM[0:len(b)] = b
    seq0 = struct.unpack_from('<I', c.m, 4 * W_FRAME_SEQ)[0]
    c.wr('BUF', G.PHYS); c.wr('LEN', len(b)); c.wr('OUT', G.PHYS + 0x8000); c.wr('OUTLEN', 64)
    c.wr('PID', 5); c.wr('FLAGS', 3)
    res = c.wr('EXEC', 1)
    t0 = time.time()
    while struct.unpack_from('<I', c.m, 4 * W_FRAME_SEQ)[0] in (seq0, seq0 | 1) and time.time() - t0 < 2:
        time.sleep(0.01)
    frame = list(struct.unpack_from('<%dI' % (SW * SH), c.m, GLCHAN_FRAME))
    log = open(path + '.err').read()
    c.put('MAGIC', 0)
    try:
        srv.wait(10)
    except subprocess.TimeoutExpired:
        srv.kill()
    return res, frame, log


def main():
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    a = run({'SYBORG_GL_CP_GENERIC': '1'})
    b = run({})
    if a is None or b is None:
        print('  SKIP: no host GL here')
        return 77
    fails = 0
    (ra, fa, _), (rb, fb, logb) = a, b
    ok = ra == 0 and rb == 0 and 'composition variant' not in logb
    print('  %s runs (%x %x)%s' % ('ok' if ok else 'FAIL', ra, rb, '' if ok else ' ' + logb[-300:]))
    fails += not ok
    diff = sum(1 for x, y in zip(fa, fb) if x != y)
    distinct = len(set(fa))
    ok = diff == 0 and distinct > 50
    print('  %s 16 guest layers (4 formats x opaque flag x alpha) + 4 host-image cases: %d pixels differ, %d colours'
          % ('ok' if ok else 'FAIL', diff, distinct))
    fails += not ok
    print('glserver_cp_variants_test: %s' % ('PASS' if not fails else 'FAILED'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

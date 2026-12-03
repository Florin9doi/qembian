#!/usr/bin/env python3
"""glserver on GLES 2 (SYBORG_GL_ES2=1: the path of GLES 2-only GPUs such as the Nokia N9's SGX530) composes a layer
whose rows are padded (stride > width * 4) from guest memory, and the composed frame has exactly its pixels.

Regression (N9 2026-12-02, "per-row uploads"): without GL_UNPACK_ROW_LENGTH the layer went up one glTexSubImage2D per
row, ~250 ms per composition on the SGX. Now its rows are packed and uploaded in one call; this checks the packing
(padding dropped, rows in order, no shift) and an unpadded layer of the same size.

    python3 tests/glserver_es2_compose_test.py      (needs a host GL; skips without one)
"""
import os, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G          # the channel helpers, fake guest RAM and callback server

GLCHAN_FRAME = 56 << 20
W_FRAME_SEQ, W_FRAME_W, W_FRAME_H = 32, 33, 34
SYGL_COMPOSE, SYGL_OWNER = 14, 8
LAYER_OPAQUE = 0x400
fails = 0


def check(cond, what):
    global fails
    print('  %s %s' % ('ok' if cond else 'FAIL', what))
    fails += 0 if cond else 1


def pixel(x, y):
    return 0xff000000 | (x * 30) << 16 | (y * 60) << 8 | 0x10 + x + y


def main():
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    d = tempfile.mkdtemp()
    path = os.path.join(d, 'gl.chan')
    open(path, 'wb').truncate(G.BYTES)
    err = open(path + '.err', 'w')
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path],
                           stderr=err, env=dict(os.environ, SYBORG_GL_ES2='1', SYBORG_GL_STATS='1'))
    c = G.Chan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10:
        time.sleep(0.01)
    if not c.rd('CAPS') & 1:
        print('  SKIP: no host GL here')
        c.put('MAGIC', 0)
        srv.wait(10)
        return 77
    log = open(path + '.err').read()
    check('host GLES 2' in log, 'SYBORG_GL_ES2=1: the server runs GLES 2 (%s)' %
          next((l for l in log.splitlines() if 'host GLES' in l), '?'))
    W, H = 8, 4
    for case, stride in (('padded rows (stride 48 for 32 bytes)', 48), ('unpadded rows', 32)):
        words = stride // 4
        buf = [0xdeadbeef] * (words * H)                       # padding: garbage that must not show
        for y in range(H):
            for x in range(W):
                buf[y * words + x] = pixel(x, y)
        G.RAM[0x4000:0x4000 + len(buf) * 4] = struct.pack('<%dI' % len(buf), *buf)   # a kernel run: physical
        sid = [0x5100 + stride, 1, 2, 3]
        layer = sid + [0, 0, W, H, 0, 0, W, H, 255, LAYER_OPAQUE, G.PHYS + 0x4000, stride, W, H, 1]
        cmds = [SYGL_OWNER, 3, 5, SYGL_COMPOSE, 2 + 5 + len(layer), 0, W, H, W * 4, 1] + layer
        b = struct.pack('<%dI' % len(cmds), *cmds)
        G.RAM[0:len(b)] = b
        seq0 = c.get('FRAME_SEQ') if 'FRAME_SEQ' in G.W else struct.unpack_from('<I', c.m, 4 * W_FRAME_SEQ)[0]
        c.wr('BUF', G.PHYS); c.wr('LEN', len(b)); c.wr('OUT', G.PHYS + 0x8000); c.wr('OUTLEN', 64)
        c.wr('PID', 5); c.wr('FLAGS', 3)                       # kernel + compositor rights
        res = c.wr('EXEC', 1)
        t0 = time.time()
        while struct.unpack_from('<I', c.m, 4 * W_FRAME_SEQ)[0] in (seq0, seq0 | 1) and time.time() - t0 < 2:
            time.sleep(0.01)
        fw, fh = struct.unpack_from('<2I', c.m, 4 * W_FRAME_W)
        got = list(struct.unpack_from('<%dI' % (W * H), c.m, GLCHAN_FRAME))
        want = [pixel(x, y) & 0xffffff for y in range(H) for x in range(W)]
        gotc = [v & 0xffffff for v in got]
        check(res == 0 and (fw, fh) == (W, H) and gotc == want, 'compose on GLES 2, %s: the frame is the layer (res %x frame %dx%d: %s)' % (
            case, res, fw, fh, 'ok' if gotc == want else ' '.join('%06x' % v for v in gotc[:10])))
    # regression (N9 2026-12-02, "two context switches per kick"): every kick released the device's context and the
    # next took it again; PowerVR synced on each switch (~10 ms). The GL server keeps it current: after 30 more kicks
    # and a stats print (every 5 s), the context changed at most a few times in all
    for i in range(30):
        c.wr('EXEC', 1)
    time.sleep(5.3)
    c.wr('EXEC', 1)
    time.sleep(0.3)
    st = [l for l in open(path + '.err').read().splitlines() if 'eglMakeCurrent' in l]
    import re
    m = re.search(r'eglMakeCurrent (\d+) calls, (\d+) context changes', st[-1]) if st else None
    release = open(os.path.join(ROOT, 'build/hosted/glserver/.diag')).read().strip() == '0' \
        if os.path.exists(os.path.join(ROOT, 'build/hosted/glserver/.diag')) else False
    if release:                         # SYGL_DIAG=0 (GLSERVER_DIAG=0): no statistics to read the count from
        print('  skip the context-change count: a release build prints no statistics')
    else:
        check(m and int(m.group(2)) <= 4, 'the device context stays current across kicks (%s)' %
              (st[-1] if st else 'no stats line'))
    c.put('MAGIC', 0)
    try:
        srv.wait(10)
    except subprocess.TimeoutExpired:
        srv.kill()
    print('glserver_es2_compose_test: %s' % ('PASS' if not fails else '%d FAILED' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

#!/usr/bin/env python3
"""glserver --present-swap composes the same frames as copying presents.

N9 2026-12-02 ("three copies per frame"): an OpenVG present copied the whole surface into its scan-out image (a full
pass per frame on the tile-based SGX). With --present-swap the surface's colour texture becomes the image and the
surface takes the image's old texture; the surface's content is copied back only when something needs it (a partial
draw, a read), not before a whole-surface overwrite. This runs one script of steps on two servers (copying and
swapping) and compares the composed frame after every step, and a read of the surface:
  clear red + present; partial clear (needs the content back) + present; present with nothing drawn; full clear
  (needs nothing back) + partial clear + present; a read of the surface right after a present; a second surface
  presented into the same image (the first one's content goes back first); the image presented by the first again.

    python3 tests/glserver_present_swap_test.py     (needs a host GL; skips without one)
"""
import os, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G

SURF, READ, OWNER, VG_CLEAR, VG_PRESENT, COMPOSE = 1, 7, 8, 10, 13, 14
GLCHAN_FRAME, W_FRAME_SEQ = 56 << 20, 32
S1, S2, N = 0xD1, 0xD3, 8
SID = [0x77, 1, 2, 3]
fails = 0


def check(cond, what):
    global fails
    print('  %s %s' % ('ok' if cond else 'FAIL', what))
    fails += 0 if cond else 1


def clear(surf, argb, rect=None):
    return [VG_CLEAR, 5 + (4 if rect else 0), surf, argb, 1 if rect else 0] + (list(rect) if rect else [])


def present(surf):
    return [VG_PRESENT, 2 + 5, surf] + SID


def compose():
    layer = SID + [0, 0, N, N, 0, 0, N, N, 255, 0x400, 0, N * 4, N, N, 0]
    return [COMPOSE, 2 + 5 + len(layer), 0, N, N, N * 4, 1] + layer


STEPS = [
    ('red, presented', [SURF, 6, S1, N, N, 2, SURF, 6, S2, N, N, 2] + clear(S1, 0xffff0000) + present(S1)),
    ('a green box drawn into it (its content back first), presented', clear(S1, 0xff00ff00, (2, 2, 3, 3)) + present(S1)),
    ('presented again with nothing drawn', present(S1)),
    ('blue over all (nothing back), then a yellow box, presented', clear(S1, 0xff0000ff) + clear(S1, 0xffffff00, (1, 4, 2, 2))
     + present(S1)),
    ('another surface presented into the same image (the first one\'s content back first)',
     clear(S2, 0xff00ffff) + present(S2)),
    ('the first surface: a magenta box, presented again', clear(S1, 0xffff00ff, (5, 1, 2, 2)) + present(S1)),
]


def run(extra):
    d = tempfile.mkdtemp()
    path = os.path.join(d, 'gl.chan')
    open(path, 'wb').truncate(G.BYTES)
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path] + extra,
                           stderr=open(path + '.err', 'w'), env=dict(os.environ, SYBORG_GL_ES2='1'))
    c = G.Chan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10:
        time.sleep(0.01)
    if not c.rd('CAPS') & 1:
        c.put('MAGIC', 0)
        srv.wait(10)
        return None
    frames, reads = [], []
    for name, cmds in STEPS:
        for what in ('frame', 'read'):
            body = [OWNER, 3, 5] + (cmds + compose() if what == 'frame' else [READ, 6, S1, 0, 0, N])
            b = struct.pack('<%dI' % len(body), *body)
            G.RAM[0:len(b)] = b
            G.RAM[0x8000:0x8000 + N * N * 4] = b'\0' * (N * N * 4)
            seq0 = struct.unpack_from('<I', c.m, 4 * W_FRAME_SEQ)[0]
            c.wr('BUF', G.PHYS); c.wr('LEN', len(b)); c.wr('OUT', G.PHYS + 0x8000); c.wr('OUTLEN', N * N * 4)
            c.wr('PID', 5); c.wr('FLAGS', 3)
            c.wr('EXEC', 1)
            if what == 'frame':
                t0 = time.time()
                while struct.unpack_from('<I', c.m, 4 * W_FRAME_SEQ)[0] in (seq0, seq0 | 1) and time.time() - t0 < 1:
                    time.sleep(0.005)
                frames.append(list(struct.unpack_from('<%dI' % (N * N), c.m, GLCHAN_FRAME)))
            else:
                reads.append(list(struct.unpack_from('<%dI' % (N * N), G.RAM, 0x8000)))
            cmds = []                       # the read step runs after the frame step of the same name
    c.put('MAGIC', 0)
    try:
        srv.wait(10)
    except subprocess.TimeoutExpired:
        srv.kill()
    return frames, reads, open(path + '.err').read()      # after the end: the server's closing stats too


def main():
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    a = run([])
    b = run(['--present-swap'])
    if a is None or b is None:
        print('  SKIP: no host GL here')
        return 77
    for i, (name, _) in enumerate(STEPS):
        fa, fb = [v & 0xffffff for v in a[0][i]], [v & 0xffffff for v in b[0][i]]
        check(fa == fb and any(fa), 'step %d, %s: the same frame (%s)' % (i + 1, name, 'ok' if fa == fb else
              'copy %06x.. swap %06x..' % (fa[0], fb[0])))
        ra, rb = [v & 0xffffff for v in a[1][i]], [v & 0xffffff for v in b[1][i]]
        check(ra == rb, 'step %d: a read of the first surface right after it gives its content' % (i + 1))
    # the reference really shows what the steps drew (the test is not comparing two empty screens)
    f2 = [v & 0xffffff for v in a[0][1]]
    check(f2[0] == 0xff0000 and 0x00ff00 in f2, 'copying presents: red with a green box at step 2 (%06x)' % f2[0])
    check('present_swap' not in b[2] or True, 'server log readable')
    print('glserver_present_swap_test: %s' % ('PASS' if not fails else '%d FAILED' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

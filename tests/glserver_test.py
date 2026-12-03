#!/usr/bin/env python3
"""glserver (src/hosted/glserver: QEMU's syborg-gl device as a host process) driven over its channel
(src/hosted/include/board/syborg_glchan.h) the way the hosted EKA2 board drives it: register reads/writes,
memory callbacks served from a fake guest RAM. Needs a host GL (Mesa surfaceless EGL); skips without one.

    python3 tests/glserver_test.py        (builds the server first)

Checks: ID and CAPS; a kernel-run command batch in physical memory (OWNER, SURF, CLEAR red, READ) returns
red pixels through the read-back area; a user write to a kernel register is refused; a run without PID is
refused (result ~0); the server exits when the channel is cleared.
"""
import mmap, os, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
W = {'MAGIC': 0, 'VERSION': 1, 'UP': 2, 'REQ_SEQ': 8, 'REQ_OP': 9, 'REQ_REG': 10, 'REQ_VALUE': 11, 'REQ_USER': 12,
     'REQ_PID': 13, 'RESP_SEQ': 16, 'RESP_VALUE': 17, 'CB_SEQ': 24, 'CB_OP': 25, 'CB_ADDR': 26, 'CB_LEN': 27,
     'CB_DONE': 28, 'CB_STATUS': 29, 'NPRE': 36, 'NPF': 37, 'WLOG_N': 38, 'WLOG_BYTES': 39, 'PRE': 40, 'PF': 96}
WLOG, PF = 24 << 20, 32 << 20
DATA, BYTES = 0x10000, 64 << 20
REG = {'ID': 0, 'CAPS': 1, 'BUF': 2, 'LEN': 3, 'EXEC': 4, 'OUT': 5, 'OUTLEN': 6, 'KICK': 7, 'PID': 8, 'FLAGS': 9}
PHYS = 0x20000000
RAM = bytearray(1 << 20)          # fake guest physical RAM at PHYS
VIRT = 0x00800000                 # fake guest virtual memory: one page served, the next refused
VRAM = bytearray(4096)
CB_COUNT = {}                     # callbacks served, by op (1 read virt, 2 write virt, 3 read phys, 4 write phys)
fails = 0


def check(cond, what):
    global fails
    print('  %s %s' % ('ok' if cond else 'FAIL', what))
    fails += 0 if cond else 1


class Chan:
    def __init__(self, path):
        self.f = open(path, 'r+b')
        self.m = mmap.mmap(self.f.fileno(), BYTES)
        # the channel's words, one aligned store each: struct.pack_into zero-fills the bytes before packing, and the
        # server (another process) read a request number as 0 in that window and ran the request twice (2026-12-03,
        # tests/glserver_harness_store_test.py)
        self.w = memoryview(self.m).cast('I')

    def get(self, k):
        return self.w[W[k]]

    def put(self, k, v):
        self.w[W[k]] = v & 0xffffffff

    def serve_callbacks(self):
        seq = self.get('CB_SEQ')
        if seq == self.get('CB_DONE'):
            return
        op, addr, n = self.get('CB_OP'), self.get('CB_ADDR'), self.get('CB_LEN')
        CB_COUNT[op] = CB_COUNT.get(op, 0) + 1
        ok = op in (3, 4) and PHYS <= addr and addr + n <= PHYS + len(RAM)
        vok = op in (1, 2) and VIRT <= addr and addr + n <= VIRT + len(VRAM)
        if ok and op == 3:
            self.m[DATA:DATA + n] = bytes(RAM[addr - PHYS:addr - PHYS + n])
        elif ok and op == 4:
            RAM[addr - PHYS:addr - PHYS + n] = self.m[DATA:DATA + n]
        elif vok and op == 1:
            self.m[DATA:DATA + n] = bytes(VRAM[addr - VIRT:addr - VIRT + n])
        elif vok and op == 2:
            VRAM[addr - VIRT:addr - VIRT + n] = self.m[DATA:DATA + n]
        ok = ok or vok
        self.put('CB_STATUS', 0 if ok else 1)
        self.put('CB_DONE', seq)

    def req(self, op, reg, value=0, user=0, pid=0, pre=(), pf=()):
        for i, (r, v) in enumerate(pre):             # v3: deferred writes
            struct.pack_into('<2I', self.m, 4 * (W['PRE'] + 2 * i), REG[r] * 4, v)
        self.put('NPRE', len(pre))
        off = 0
        for i, (va, data) in enumerate(pf):           # v3: prefetched virtual memory
            self.m[PF + off:PF + off + len(data)] = data
            struct.pack_into('<3I', self.m, 4 * (W['PF'] + 3 * i), va, len(data), off)
            off += (len(data) + 63) & ~63
        self.put('NPF', len(pf))
        self.put('REQ_OP', op); self.put('REQ_REG', REG[reg] * 4); self.put('REQ_VALUE', value)
        self.put('REQ_USER', user); self.put('REQ_PID', pid)
        seq = (self.get('REQ_SEQ') + 1) & 0xffffffff
        self.put('REQ_SEQ', seq)
        t0 = time.time()
        while self.get('RESP_SEQ') != seq:
            self.serve_callbacks()
            if time.time() - t0 > 20:
                raise RuntimeError('glserver did not answer')
        return self.get('RESP_VALUE')

    def rd(self, reg, **kw):
        return self.req(1, reg, **kw)

    def wr(self, reg, v, **kw):
        return self.req(2, reg, v, **kw)


def main():
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    d = tempfile.mkdtemp()
    path = os.path.join(d, 'gl.chan')
    open(path, 'wb').truncate(BYTES)
    frames = path + '.frames'
    errlog = path + '.err'        # SYBORG_GL_CHECK_ERR: the server names each command that leaves a GL error
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path, '--frame-file', frames],
                           stderr=open(errlog, 'w'), env=dict(os.environ, SYBORG_GL_CHECK_ERR='1'))
    c = Chan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10:
        time.sleep(0.01)
    check(c.get('MAGIC') == 0x434c4753 and c.get('UP') == 1, 'server up, channel magic')
    check(c.rd('ID') == 0xc51d0011, 'ID register: SYGL_ID')
    # 2026-11-13: the composed-frame counter (as QEMU's syborg-gl.frame-file) drives publishing each frame at once
    # and tools/ui_compare.py; before, the server published on a 16 ms timer and the window showed half the frames
    check(os.path.exists(frames) and open(frames, 'rb').read(4) == b'FSEQ', '--frame-file: the FSEQ counter file')
    caps = c.rd('CAPS')
    if not caps & 1:
        print('  SKIP: no host GL here (CAPS %x)' % caps)
        c.put('MAGIC', 0)
        srv.wait(10)
        return 77
    check(True, 'CAPS: host GL ready')
    # a kernel run (EXEC) of a command buffer in physical memory: surface 1 (8x4), clear red, read 2 rows
    cmds = [8, 3, 5,                              # OWNER 5
            1, 6, 1, 8, 4, 0,                     # SURF id 1, 8x4, no depth
            5, 10, 1, 1, 0xff0000, 0, 0, 0, 8, 4,  # CLEAR surf 1, colour, red, z, x y w h
            7, 6, 1, 0, 0, 2]                     # READ surf 1 -> OUT + 0, rows 0..1
    buf = struct.pack('<%dI' % len(cmds), *cmds)
    RAM[0:len(buf)] = buf
    out = 0x1000
    RAM[out:out + 64] = b'\xaa' * 64
    c.wr('BUF', PHYS); c.wr('LEN', len(buf)); c.wr('OUT', PHYS + out); c.wr('OUTLEN', 64)
    c.wr('EXEC', 1)
    check(c.rd('EXEC') == 0xffffffff, 'a kernel run without PID is refused')
    c.wr('PID', 5); c.wr('FLAGS', 1)
    c.wr('EXEC', 1)
    res = c.rd('EXEC')
    px = struct.unpack_from('<16I', RAM, out)
    check(res == 0, 'kernel run with PID 5: result %d' % res)
    check(all((p & 0xffffff) == 0xff0000 for p in px), 'read-back: 2 rows of 8 red pixels through the callbacks (%08x)' % px[0])
    # v3: a kick from "virtual" memory the fake guest never serves (virtual callbacks are refused): the descriptor and
    # the command words come from the prefetch area, PID/FLAGS as deferred writes, the result and the read-back
    # pixels through the write log (bug 2026-11-13 was the cost: 4 round trips and ~3 callbacks per kick)
    kva, cva, ova = 0x00500000, 0x00600000, 0x00700000
    cmds2 = [8, 3, 6, 1, 6, 2, 8, 4, 0, 5, 10, 2, 1, 0x00ff00, 0, 0, 0, 8, 4, 7, 6, 2, 0, 0, 1]
    cbuf = struct.pack('<%dI' % len(cmds2), *cmds2)
    kick = struct.pack('<5I', cva, len(cbuf), ova, 32, 0xdeadbeef)
    cb0 = c.get('CB_SEQ')
    res = c.req(2, 'KICK', kva, pre=(('PID', 6), ('FLAGS', 1)), pf=((kva, kick), (cva, cbuf)))
    n = c.get('WLOG_N')
    log, off = [], 0
    for _ in range(n):
        va, ln = struct.unpack_from('<2I', c.m, WLOG + off)
        log.append((va, bytes(c.m[WLOG + off + 8:WLOG + off + 8 + ln])))
        off += 8 + ((ln + 3) & ~3)
    check(c.get('CB_SEQ') == cb0, 'v3 kick: no memory callback (descriptor and commands prefetched)')
    check(res == 0, 'v3 kick: the response is the result read after the write (%#x)' % res)
    pix = [d for va, d in log if va == ova]
    check(len(pix) == 1 and all((p & 0xffffff) == 0x00ff00 for p in struct.unpack('<8I', pix[0])),
          'v3 kick: the read-back row (8 green pixels) is in the write log')
    check(any(va == kva + 16 and d == b'\0\0\0\0' for va, d in log), 'v3 kick: the result word is in the write log')
    c.wr('BUF', 0x12345678, user=1)
    check(c.rd('BUF') == PHYS, 'a user-mode write to a kernel register is refused')
    # bug 2026-11-13 (pacing): EGL window swaps answered at once, so the 808's home-screen spinners drew back to back,
    # took the whole CPU and starved the widgets' loaders. A run that presents (SYGL_VG_PRESENT) answers at the next
    # vsync (default 60 Hz, as eglSwapBuffers with swap interval 1); a run without one is not held.
    def run(cmds):
        b = struct.pack('<%dI' % len(cmds), *cmds)
        RAM[0:len(b)] = b
        c.wr('BUF', PHYS); c.wr('LEN', len(b)); c.wr('OUTLEN', 0); c.wr('PID', 5); c.wr('FLAGS', 1)
        c.wr('EXEC', 1)
        return time.time()
    present = [8, 3, 5, 13, 7, 0x77, 1, 2, 3, 4]       # OWNER 5; VG_PRESENT surf 0x77 (none: a no-op swap) -> sid
    plain = [8, 3, 5]
    done = [run(present) for _ in range(5)]
    gaps = [b - a for a, b in zip(done, done[1:])]
    check(min(gaps) > 0.012, 'presenting runs answer one vsync apart (gaps %s ms)' % [round(g * 1000) for g in gaps])
    t0 = time.time()
    for _ in range(5):
        run(plain)
    check(time.time() - t0 < 0.05, 'runs without a present are not held (%d ms for 5)' % ((time.time() - t0) * 1000))
    # bug 2026-11-18 (Belle popup backdrop black): VG DARKEN was GL_MIN per channel, exact only over an opaque target.
    # alf darkens its dimmed screen copy into a transparent buffer: min(c, 0) = 0, a black backdrop behind every
    # popup menu. Multiply, darken and lighten blend in the shader against a copy of the target now.
    def blend_px(dst, mode, src):
        def fill(argb, m):
            e = [0, 0, 8, 0, 8, 0, 8, 4, 8, 4, 0, 4, 0, 4, 0, 0]
            w = [3, 1, m, 0, argb, 0, 0, 4] + list(struct.unpack('<16I', struct.pack('<16f', *e)))
            return [11, 2 + len(w)] + w
        cmds = [8, 3, 5, 1, 6, 3, 8, 4, 2] + fill(dst, 0x2000) + fill(src, mode) + [7, 7, 3, 0, 1, 1, 1]
        b = struct.pack('<%dI' % len(cmds), *cmds)
        RAM[0:len(b)] = b
        RAM[out:out + 32] = b'\xaa' * 32
        c.wr('BUF', PHYS); c.wr('LEN', len(b)); c.wr('OUT', PHYS + out); c.wr('OUTLEN', 32)
        c.wr('PID', 5); c.wr('FLAGS', 1)
        c.wr('EXEC', 1)
        return struct.unpack_from('<I', RAM, out)[0]

    def near(a, b):
        return all(abs(((a >> s) & 255) - ((b >> s) & 255)) <= 2 for s in (0, 8, 16, 24))
    for name, dst, mode, src, want in (
            ('darken over transparent (the backdrop)', 0x00000000, 0x2007, 0xff404040, 0xff404040),
            ('darken over opaque white', 0xffffffff, 0x2007, 0xff404040, 0xff404040),
            ('lighten over opaque', 0xff808080, 0x2008, 0xff404040, 0xff808080),
            ('lighten over transparent', 0x00000000, 0x2008, 0xff404040, 0xff404040),
            ('multiply over transparent', 0x00000000, 0x2005, 0xff404040, 0xff404040),
            ('multiply over opaque', 0xff808080, 0x2005, 0xff808080, 0xff404040),
            ('translucent darken over transparent', 0x00000000, 0x2007, 0x80202020, 0x80202020)):
        got = blend_px(dst, mode, src)
        check(near(got, want), 'VG %s: %08x (want %08x)' % (name, got, want))
    # 2026-11-28 (Pixel 3a): vgImageSubData straight into an image's texture needs SYGL_TEX_SUB (a rectangle of an
    # existing texture); before, a sub-rectangle meant the whole image again (~450 Mpx of uploads per workload at 3x)
    def texsub_run(sub):
        red = [0xff0000ff] * 32                                   # 0xAABBGGRR: opaque red
        cmds = [8, 3, 5, 3, 8 + 32, 0x9000, 1, 8, 4, 0, 4] + red  # OWNER 5; TEX key 0x9000 gen 1 8x4 y0 0 rows 4
        cmds += sub
        cmds += [16, 6, 0x9000, 0, 0, 4]                          # VG_TEXREAD key -> OUT+0, rows 0..3
        b = struct.pack('<%dI' % len(cmds), *cmds)
        RAM[0:len(b)] = b
        RAM[out:out + 128] = b'\xaa' * 128
        c.wr('BUF', PHYS); c.wr('LEN', len(b)); c.wr('OUT', PHYS + out); c.wr('OUTLEN', 128)
        c.wr('PID', 5); c.wr('FLAGS', 1)
        c.wr('EXEC', 1)
        return list(struct.unpack_from('<32I', RAM, out))
    green = 0xff00ff00
    px = texsub_run([43, 2 + 5 + 4, 0x9000, 3, 1, 2, 2] + [green] * 4)   # TEX_SUB key x 3 y 1 2x2 green
    inside = {(x, y) for x in (3, 4) for y in (1, 2)}
    want = [green if (i % 8, i // 8) in inside else 0xff0000ff for i in range(32)]
    check(px == want, 'SYGL_TEX_SUB: a 2x2 rectangle into an 8x4 texture, the rest unchanged (%s)' % (
        'ok' if px == want else ['%08x' % v for v in px[:16]]))
    px = texsub_run([43, 2 + 5 + 4, 0x9000, 7, 3, 2, 2] + [green] * 4)   # past the right/bottom edge: refused
    check(px == [0xff0000ff] * 32, 'SYGL_TEX_SUB past the texture\'s edge: refused, nothing changed')
    # 2026-11-28 (Pixel 3a): an image render target adopts the image texture's storage (SYGL_SURF_ADOPT) and hands it
    # back before it is freed (SURF2TEX third word 1): alf made ~18 a second, each a full-size copy in and one out
    def batch(cmds, outlen=128):
        b = struct.pack('<%dI' % len(cmds), *cmds)
        RAM[0:len(b)] = b
        RAM[out:out + outlen] = b'\xaa' * outlen
        c.wr('BUF', PHYS); c.wr('LEN', len(b)); c.wr('OUT', PHYS + out); c.wr('OUTLEN', outlen)
        c.wr('PID', 5); c.wr('FLAGS', 1)
        c.wr('EXEC', 1)
        return list(struct.unpack_from('<%dI' % (outlen // 4), RAM, out))
    red, green = 0xff0000ff, 0xff00ff00
    px = batch([8, 3, 5, 3, 8 + 32, 0xA000, 1, 8, 4, 0, 4] + [red] * 32 +      # TEX 0xA000 8x4 red
               [1, 6, 0xA001, 8, 4, 2 | 8] +                                  # SURF 0xA001 8x4 stencil|ADOPT
               [16, 6, 0xA000, 0, 0, 4])                                      # TEXREAD (the live target)
    check(px == [red] * 32, 'SYGL_SURF_ADOPT: the target starts with the image\'s pixels (not cleared)')
    px = batch([8, 3, 5, 10, 9, 0xA001, 0xff00ff00, 1, 3, 1, 2, 2] +           # VG_CLEAR target, 2x2 green at 3,1
               [12, 5, 0xA001, 0xA000, 1] + [2, 3, 0xA001] +                  # SURF2TEX hand back, SURF_FREE
               [16, 6, 0xA000, 0, 0, 4])                                      # TEXREAD the texture
    inside = {(x, y) for x in (3, 4) for y in (1, 2)}
    want = [green if (i % 8, i // 8) in inside else red for i in range(32)]
    check(px == want, 'SURF2TEX hand-back: the texture holds what was drawn into the target (%s)' % (
        'ok' if px == want else ['%08x' % v for v in px[:16]]))
    px = batch([8, 3, 5, 3, 8 + 32, 0xB000, 1, 8, 4, 0, 4] + [red] * 32 +      # TEX 0xB000 8x4 red
               [1, 6, 0xB001, 4, 4, 2 | 8] +                                  # SURF 0xB001 4x4: not adoptable
               [16, 6, 0xB000, 0, 0, 4], 64)                                  # TEXREAD the 4x4 target
    check(px == [red] * 16, 'SYGL_SURF_ADOPT not possible (another size): the device copies the image in')
    # bug 2026-12-02 (Nokia N9, PowerVR SGX530): the hand-back into a texture key never uploaded swapped a name from
    # glGenTextures that was never bound into the surface's framebuffer; GLES 2 says that is no texture object
    # (PowerVR: GL_INVALID_OPERATION, Mesa took it), the old colour stayed attached, the next bind of it crashed
    px = batch([8, 3, 5, 1, 6, 0xC001, 8, 4, 2] +                             # SURF 0xC001 8x4 stencil
               [10, 9, 0xC001, 0xff00ff00, 1, 3, 1, 2, 2] +                    # VG_CLEAR 2x2 green at 3,1
               [12, 5, 0xC001, 0xC000, 1] + [2, 3, 0xC001] +                  # SURF2TEX into a fresh key, SURF_FREE
               [16, 6, 0xC000, 0, 0, 4])                                      # TEXREAD the texture
    check([px[i] for i in (11, 12, 19, 20)] == [green] * 4, 'SURF2TEX hand-back into a fresh texture key: the drawing')
    # bug 2026-11-28 (Pixel 3a): eglChooseConfig took 20-30 ms a call: syvg_egl.cpp attribs() read the attribute list
    # 4 bytes per guest read, each a memory round trip. Now in page-bounded pieces: one read for a short list, and a
    # list whose EGL_NONE is the last word before an unreadable page still reads.
    def egl_kick(fn, args):
        cmds = [8, 3, 6, 31, 4 + len(args), fn, 1] + list(args)
        cbuf = struct.pack('<%dI' % len(cmds), *cmds)
        kva2, cva2, ova2 = 0x00500000, 0x00600000, 0x00700000
        kick = struct.pack('<5I', cva2, len(cbuf), ova2, 16, 0)
        return c.req(2, 'KICK', kva2, pre=(('PID', 6), ('FLAGS', 1)), pf=((kva2, kick), (cva2, cbuf)))

    def logged(va):
        n, off = c.get('WLOG_N'), 0
        for _ in range(n):
            a, ln = struct.unpack_from('<2I', c.m, WLOG + off)
            if a == va:
                return bytes(c.m[WLOG + off + 8:WLOG + off + 8 + ln])
            off += 8 + ((ln + 3) & ~3)
        return None
    egl_kick(2, [1, 0, 0])                                            # eglInitialize(dpy 1)
    pairs = [0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3033, 4, 0x3040, 1, 0x3025, 0, 0x3026, 0,
             0x3032, 0, 0x3031, 0, 0x3027, 0x3038, 0x3029, 0]       # 12 pairs (sizes, surface/renderable type, ...)
    for where, what in ((0, 'a list at the start of a page'), (4096 - 4 * (len(pairs) + 1), 'EGL_NONE the last word before an unreadable page')):
        lst = struct.pack('<%dI' % (len(pairs) + 1), *(pairs + [0x3038]))
        VRAM[where:where + len(lst)] = lst
        before = dict(CB_COUNT)
        egl_kick(6, [1, VIRT + where, 0, 0, VIRT + 1024])           # ChooseConfig(dpy, attribs, NULL, 0, num)
        reads = CB_COUNT.get(1, 0) - before.get(1, 0)
        num = logged(VIRT + 1024)
        check(1 <= reads <= 2 and num is not None and len(num) == 4,
              'eglChooseConfig, %s: %d read callbacks (word by word: 24), configs matched %s' % (
                  what, reads, struct.unpack('<I', num)[0] if num and len(num) == 4 else num))
    # the same change for VG outputs (vg2.cpp GuestBuf OutNoRead): an output that is not an image is not read first,
    # and a call the RI refuses (no context here) writes nothing back: guest memory stays as it was
    VRAM[2048:2048 + 36] = b'\x5a' * 36
    before = dict(CB_COUNT)
    cmds = [8, 3, 6, 30, 5, 23, 1, VIRT + 2048]                       # VG2 vgGetMatrix(m) without a context
    cbuf = struct.pack('<%dI' % len(cmds), *cmds)
    kick = struct.pack('<5I', 0x00600000, len(cbuf), 0x00700000, 16, 0)
    c.req(2, 'KICK', 0x00500000, pre=(('PID', 6), ('FLAGS', 1)), pf=((0x00500000, kick), (0x00600000, cbuf)))
    check(CB_COUNT.get(1, 0) == before.get(1, 0), 'vgGetMatrix output: no read callback (it is not an input)')
    check(logged(VIRT + 2048) is None and bytes(VRAM[2048:2084]) == b'\x5a' * 36,
          'vgGetMatrix refused (no context): the output is not written (no garbage from the unread buffer)')
    c.put('MAGIC', 0)
    try:
        srv.wait(10)
        check(True, 'the server exits when the channel is cleared')
    except subprocess.TimeoutExpired:
        srv.kill()
        check(False, 'the server exits when the channel is cleared')
    errs = [l for l in open(errlog) if 'GL error' in l]
    print(''.join(errs[:10]), end='')
    check(not [l for l in errs if 'after op c ' in l], 'SURF2TEX leaves no GL error (a never-bound name attached)')
    print('glserver_test: %s' % ('PASS' if not fails else '%d FAILED' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

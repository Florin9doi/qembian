#!/usr/bin/env python3
"""GPU journals with payloads (SYBORG_GL_JOURNAL + SYBORG_GL_JOURNAL_PAYLOADS, syborg_gl_capture.h) for the GL probe.

    glcap.py stat JOURNAL                  owners, their OpenGL ES calls, swaps, payload bytes
    glcap.py frames JOURNAL [--owner N]    per swap of the app (default: the owner with the most draws): calls,
                                           synchronous calls, read bytes
    glcap.py cut JOURNAL OUT.glp [--frames N] [--end K]   the probe file for glplay (src/n95apps/glplay): the
                                           app's set-up (its calls before its first swap, then only what makes
                                           objects: textures, buffers, shaders, framebuffers, with the binds they
                                           need), two warm-up frames and N timed frames ending K swaps before the
                                           last (default 60, 5); pointers rewritten into the probe's own memory.
                                           --full: the whole recording in order instead (glplay streams it)

Records: {owner, words} then {op, words, ...}; payloads 0xfffffff2 (read) / 0xfffffff3 (write) {va, bytes, data}
follow their command. Original work for qembian.
"""
import argparse, collections, mmap, os, struct, sys

SYGL_GL2, SYGL_GL2_NEW, SYGL_GL2_CURRENT, SYGL_GL2_FREE, SYGL_GL1 = 20, 21, 22, 23, 24
SYGL_EGL = 31
EGL2_FN_SwapBuffers = 30
PAY_READ, PAY_WRITE = 0xfffffff2, 0xfffffff3
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def gl2_names():
    p = os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_gl2_fn.h')
    names = {}
    for line in open(p):
        line = line.strip()
        if line.startswith('GL2_FN_') and '=' in line and 'COUNT' not in line:
            n, v = line.rstrip(',').split('=')
            names[int(v)] = n.strip()[7:]
    return names


def records(path):
    """(index, offset, owner, words-tuple-view) for every record; words as a memoryview of uint32"""
    f = open(path, 'rb')
    m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    if m[:8] != b'SYGLCAP1':
        raise SystemExit('glcap: %s: not a SYGLCAP1 journal' % path)
    off, n, size = 8, 0, len(m)
    u = struct.Struct('<II')
    while off + 16 <= size:
        owner, words = u.unpack_from(m, off)
        if words < 2 or off + 8 + words * 4 > size:
            break
        yield n, off + 8, owner, words, m
        off += 8 + words * 4
        n += 1


def head(m, off, k):
    return struct.unpack_from('<%dI' % k, m, off)


def swap_is(m, off, words):
    if words < 3:
        return False
    op, _, fn = head(m, off, 3)
    return op == SYGL_EGL and fn == EGL2_FN_SwapBuffers


def stat(a):
    names = gl2_names()
    per = collections.defaultdict(lambda: collections.Counter())
    pay = collections.Counter()
    for _, off, owner, words, m in records(a.journal):
        op = struct.unpack_from('<I', m, off)[0]
        if op in (PAY_READ, PAY_WRITE):
            pay[(owner, op)] += struct.unpack_from('<I', m, off + 12)[0]
            continue
        c = per[owner]
        c['records'] += 1
        if op == SYGL_GL2 and words >= 4:
            c['gl2'] += 1
            fn = struct.unpack_from('<I', m, off + 12)[0]
            if names.get(fn) in ('DrawArrays', 'DrawElements'):
                c['draws'] += 1
        elif swap_is(m, off, words):
            c['swaps'] += 1
        else:
            c['op%d' % op] += 1
    for o, c in sorted(per.items(), key=lambda x: -x[1]['records']):
        print('owner %u: %s; read %.1f MB, written %.1f MB' % (o, ', '.join('%s %d' % kv for kv in c.most_common(8)),
              pay[(o, PAY_READ)] / 1e6, pay[(o, PAY_WRITE)] / 1e6))


def app_owner(path):
    names = gl2_names()
    draws = collections.Counter()
    for _, off, owner, words, m in records(path):
        if words >= 4 and struct.unpack_from('<I', m, off)[0] == SYGL_GL2:
            if names.get(struct.unpack_from('<I', m, off + 12)[0]) in ('DrawArrays', 'DrawElements'):
                draws[owner] += 1
    return draws.most_common(1)[0][0]


def frames(a):
    owner = a.owner if a.owner is not None else app_owner(a.journal)
    rows, cur = [], collections.Counter()
    for i, off, o, words, m in records(a.journal):
        if o != owner:
            continue
        op = struct.unpack_from('<I', m, off)[0]
        if op == PAY_READ:
            cur['read'] += struct.unpack_from('<I', m, off + 12)[0]
            continue
        if op == PAY_WRITE:
            continue
        cur['calls'] += 1
        if swap_is(m, off, words):
            cur['rec'] = i
            rows.append(cur)
            cur = collections.Counter()
    print('owner %u: %d swaps' % (owner, len(rows)))
    for k, r in enumerate(rows):
        if a.all or k % 50 == 0 or k == len(rows) - 1:
            print('swap %5d at record %9d: %6d calls, %8d bytes read' % (k, r['rec'], r['calls'], r['read']))


# ---- cut: the probe file (format in src/n95apps/glplay/glplay.cpp)
SWAP_FN, SHADER_SOURCE_FN = 0xFFFF, 0xFFFE
ARRAY_BUFFER, ELEMENT_ARRAY_BUFFER = 0x8892, 0x8893
OUT_ROOM = 1 << 20          # staging room after a call's inputs for its outputs (glGet*, names)
NO_SETUP = {'glDrawArrays', 'glDrawElements', 'glClear', 'glReadPixels', 'glVertexAttribPointer',
            'glEnableVertexAttribArray', 'glDisableVertexAttribArray', 'glFinish', 'glFlush'}
TEX_OPS = {'glTexImage2D', 'glTexSubImage2D', 'glCompressedTexImage2D', 'glCompressedTexSubImage2D',
           'glCopyTexImage2D', 'glCopyTexSubImage2D', 'glGenerateMipmap'}
RESOURCE = TEX_OPS | {'glBufferData', 'glBufferSubData', 'glShaderSource', 'glCompileShader', 'glAttachShader',
                      'glDetachShader', 'glLinkProgram', 'glBindAttribLocation', 'glGetUniformLocation',
                      'glGetAttribLocation', 'glFramebufferTexture2D', 'glFramebufferRenderbuffer',
                      'glRenderbufferStorage', 'glPixelStorei', 'glCreateProgram', 'glCreateShader',
                      'glDeleteProgram', 'glDeleteShader', 'glReleaseShaderCompiler'}


def load_api():
    """fn number -> (name, [(type, param, pointer depth, const)], return type), from tools/gen-gles.py"""
    import runpy, tempfile
    sdk = os.environ.get('S3SDK', os.path.expanduser('~/work/Nokia_Symbian3_SDK_v1.0/epoc32'))
    d = tempfile.mkdtemp()
    argv, sys.argv = sys.argv, ['gen-gles.py', os.path.join(sdk, 'include'), d, d]
    out = sys.stdout
    try:
        sys.stdout = open(os.devnull, 'w')
        g = runpy.run_path(os.path.join(ROOT, 'tools/gen-gles.py'))
    finally:
        sys.stdout, sys.argv = out, argv
    num = g['num'][2]
    return {num[n]: (n, ps, r) for r, n, ps in g['API'][2]}, {n for _, n, _ in g['gl2']}


class Call:
    __slots__ = ('fn', 'args', 'reads', 'writes', 'swap')

    def __init__(self, fn, args, swap=False):
        self.fn, self.args, self.reads, self.writes, self.swap = fn, args, [], [], swap


def app_calls(path, owner):
    """the owner's OpenGL ES 2 calls and swaps in order, each with its payloads (as mmap offsets)"""
    cur = None
    for _, off, o, words, m in records(path):
        op = struct.unpack_from('<I', m, off)[0]
        if op in (PAY_READ, PAY_WRITE):
            if cur is not None and o == owner:
                va, n = struct.unpack_from('<II', m, off + 8)
                (cur.reads if op == PAY_READ else cur.writes).append((va, n, off + 16))
            continue
        if cur is not None:
            yield cur, m
            cur = None
        if o != owner:
            continue
        if op == SYGL_GL2 and words >= 4:
            w = struct.unpack_from('<%dI' % (words - 2), m, off + 8)
            fn = w[1]
            na = (fn >> 16) & 0xff if fn & 0x40000000 else len(w) - 2
            cur = Call(fn & 0xffff if fn & 0x40000000 else fn, w[2:2 + na])
        elif swap_is(m, off, words):
            cur = Call(SWAP_FN, (), True)
    if cur is not None:
        yield cur, m


class Cutter:
    def __init__(self, api, core):
        self.api, self.core = api, core
        self.bound = {ARRAY_BUFFER: 0, ELEMENT_ARRAY_BUFFER: 0}
        self.pending = {}           # bind kind -> the latest bind call not yet emitted (set-up part)
        self.emitted = {}           # bind kind -> args emitted last
        self.unit = 0
        self.unit_last = 0
        self.texbound = {}          # (unit, target) -> texture name bound there
        self.texparam = {}          # (texture, target, pname) -> the last glTexParameter* call on it
        self.stage_max = 0
        self.missing = collections.Counter()

    def track(self, name, c):
        if name == 'glBindTexture':
            self.texbound[(self.unit, c.args[0])] = c.args[1]
        if name.startswith('glTexParameter') and len(c.args) >= 2:
            tex = self.texbound.get((self.unit, c.args[0]), 0)
            self.texparam[(tex, c.args[0], c.args[1])] = c
        if name == 'glBindBuffer' and c.args[0] in self.bound:
            self.bound[c.args[0]] = c.args[1]
        if name == 'glActiveTexture':
            self.unit = c.args[0]
            self.unit_last = c.args[0] - 0x84C0

    def bind_kind(self, name, c):
        if name == 'glActiveTexture':
            return ('unit',)
        if name == 'glBindTexture':
            return ('tex', self.unit, c.args[0])
        if name in ('glBindBuffer', 'glBindFramebuffer', 'glBindRenderbuffer'):
            return (name, c.args[0])
        if name == 'glUseProgram':
            return ('prog',)
        return None

    def needs(self, name, c):
        """the bind kinds a resource call depends on"""
        if name in TEX_OPS:
            t = c.args[0]
            t = 0x8513 if 0x8515 <= t <= 0x851A else t      # cube map faces -> GL_TEXTURE_CUBE_MAP
            return [('unit',), ('tex', self.unit, t)]
        if name in ('glBufferData', 'glBufferSubData'):
            return [('glBindBuffer', c.args[0])]
        if name in ('glFramebufferTexture2D', 'glFramebufferRenderbuffer'):
            return [('glBindFramebuffer', c.args[0])]
        if name == 'glRenderbufferStorage':
            return [('glBindRenderbuffer', c.args[0])]
        return []

    def encode(self, c, m, arena=None):
        """one record: (bytes, synchronous?)"""
        if c.swap:
            return struct.pack('<I', SWAP_FN), True
        name, ps, ret = self.api[c.fn]
        if name == 'glShaderSource':
            return self.shader_source(c, m), True
        args = list(c.args)
        stage, amask, pays, used = 0, 0, [], set()
        smask = 0
        pos = 0
        sync = name in ('glDrawArrays', 'glDrawElements', 'glFinish') or ret != 'void'
        for i, (t, p, ptr, const) in enumerate(ps):
            if not ptr or i >= len(args) or not args[i]:
                continue
            sync = True
            va = args[i]
            if name == 'glVertexAttribPointer':
                if self.bound[ARRAY_BUFFER]:
                    continue                    # an offset into the bound buffer
                args[i] = arena.map(va)
                amask |= 1 << i
                continue
            if name == 'glDrawElements' and self.bound[ELEMENT_ARRAY_BUFFER]:
                continue
            k = next((j for j, r in enumerate(c.reads) if r[0] == va and j not in used), None)
            args[i] = pos
            smask |= 1 << i
            if k is not None:
                used.add(k)
                n = c.reads[k][1]
                pays.append((pos, n, m[c.reads[k][2]:c.reads[k][2] + n]))
                pos += (n + 15) & ~15
            else:
                pos += 4096                     # an output (or a read the host did not make)
        for j, r in enumerate(c.reads):
            if j in used:
                continue
            if arena is None or not arena.has(r[0]):
                self.missing[name] += 1
                continue
            pays.append((0x80000000 | arena.map(r[0]), r[1], m[r[2]:r[2] + r[1]]))
        self.stage_max = max(self.stage_max, pos + OUT_ROOM)
        flags = 1 if (smask or amask) else 0
        exp = b''
        if name.startswith('glGen') and name != 'glGenerateMipmap' and c.writes and smask:
            i = len(ps) - 1
            w = next((x for x in c.writes if x[0] == c.args[i]), None)
            if w:
                flags |= 2
                exp = struct.pack('<III', 1, args[i], w[1] // 4) + m[w[2]:w[2] + (w[1] & ~3)]
        elif name in ('glCreateProgram', 'glCreateShader') and c.writes:
            flags |= 2
            w = c.writes[-1]
            exp = struct.pack('<III', 0, 0, 1) + m[w[2]:w[2] + 4]
        out = [struct.pack('<I', c.fn | len(args) << 16 | flags << 24)]
        if flags & 1:
            out.append(struct.pack('<II', smask, amask))
        out.append(struct.pack('<%dI' % len(args), *args))
        out.append(struct.pack('<I', len(pays)))
        for where, n, data in pays:
            out.append(struct.pack('<II', where, n) + bytes(data) + b'\0' * (-n & 3))
        out.append(exp)
        return b''.join(out), sync

    def shader_source(self, c, m):
        shader, cnt, strs, lens = c.args[:4]
        rd = {r[0]: r for r in c.reads}
        arr = rd.get(strs)
        src = b''
        if arr:
            ptrs = struct.unpack_from('<%dI' % cnt, m, arr[2])
            ln = struct.unpack_from('<%di' % cnt, m, rd[lens][2]) if lens and lens in rd else [-1] * cnt
            for p, l in zip(ptrs, ln):
                r = rd.get(p)
                if r:
                    s = bytes(m[r[2]:r[2] + r[1]])
                    src += s[:l] if l >= 0 else s.split(b'\0')[0]
        self.stage_max = max(self.stage_max, len(src) + 16)
        return struct.pack('<IIII', SHADER_SOURCE_FN | 1 << 16, shader, 1, len(src)) + src + b'\0' * (-len(src) & 3)


class Arena:
    """guest addresses of client arrays -> offsets in the probe's arena (clusters keep their inner layout)"""
    def __init__(self, spans, gap=1 << 16):
        spans = sorted(spans)
        self.lo, self.hi, self.base = [], [], []
        size = 0
        for lo, hi in spans:
            if self.hi and lo <= self.hi[-1] + gap:
                self.hi[-1] = max(self.hi[-1], hi)
                continue
            self.lo.append(lo); self.hi.append(hi)
        for lo, hi in zip(self.lo, self.hi):
            b = ((size + 63) & ~63) + (lo & 63)
            self.base.append(b)
            size = b + hi - lo
        self.size = (size + 4095) & ~4095

    def _k(self, va):
        import bisect
        k = bisect.bisect_right(self.lo, va) - 1
        return k if k >= 0 and va <= self.hi[k] else None

    def has(self, va):
        return self._k(va) is not None

    def map(self, va):
        k = self._k(va)
        return self.base[k] + va - self.lo[k] if k is not None else 0


def cut_full(a, api, core, owner):
    """the whole recording in order (glplay streams it): every call of the app, pointers into staging / arena"""
    cu = Cutter(api, core)
    spans, st = [], {ARRAY_BUFFER: 0, ELEMENT_ARRAY_BUFFER: 0}
    for c, m in app_calls(a.journal, owner):           # pass 1: the arena (client arrays of every draw)
        if c.swap or c.fn not in api:
            continue
        name = api[c.fn][0]
        if name == 'glBindBuffer' and c.args[0] in st:
            st[c.args[0]] = c.args[1]
        if name == 'glVertexAttribPointer' and not st[ARRAY_BUFFER] and len(c.args) > 5 and c.args[5]:
            spans.append((c.args[5], c.args[5] + 1))
        if name in ('glDrawArrays', 'glDrawElements'):
            idx = c.args[3] if name == 'glDrawElements' and not st[ELEMENT_ARRAY_BUFFER] else None
            spans += [(r[0], r[0] + r[1]) for r in c.reads if r[0] != idx]
    arena = Arena(spans)
    calls = frames = size = 0
    skipped = collections.Counter()
    with open(a.out + '.tmp', 'wb') as f:
        f.write(b'\0' * 64)
        for c, m in app_calls(a.journal, owner):       # pass 2: the records
            if not c.swap:
                if c.fn not in api or api[c.fn][0] not in core:
                    skipped[c.fn] += 1
                    continue
                cu.track(api[c.fn][0], c)
            b, _ = cu.encode(c, m, arena)
            f.write(b)
            size += len(b)
            calls += 1
            frames += c.swap
        f.seek(0)
        f.write(struct.pack('<8s14I', b'GLPLAY01', 64, cu.stage_max, arena.size, 0, 0, 0, 0, size, calls, frames,
                            640, 360, 1, 0))
    os.replace(a.out + '.tmp', a.out)
    print('glcap: owner %u, whole recording: %d frames, %d calls, %.1f MB; arena %.1f MB, staging %.1f MB%s'
          % (owner, frames, calls, size / 1e6, arena.size / 1e6, cu.stage_max / 1e6,
             '; left out %s' % dict(skipped) if skipped else ''))
    if cu.missing:
        print('glcap: reads with no place (dropped):', dict(cu.missing.most_common(10)))


def cut(a):
    api, core = load_api()
    owner = a.owner if a.owner is not None else app_owner(a.journal)
    if getattr(a, 'full', False):
        return cut_full(a, api, core, owner)
    nswaps = sum(1 for c, _ in app_calls(a.journal, owner) if c.swap)
    seg_end = nswaps - a.end
    seg_start = seg_end - a.frames
    warm_start = seg_start - 2
    if warm_start < 1:
        raise SystemExit('glcap: only %d swaps' % nswaps)
    cu = Cutter(api, core)
    setup, late = [], []
    swaps, skipped = 0, collections.Counter()
    m = None
    for c, m in app_calls(a.journal, owner):
        if c.swap:
            swaps += 1
            if swaps > warm_start:
                late.append(c)
            if swaps >= seg_end:
                break
            continue
        if c.fn not in api:
            skipped['fn%d' % c.fn] += 1
            continue
        name = api[c.fn][0]
        if swaps >= warm_start:
            late.append(c)
            continue
        if name not in core:
            skipped[name] += 1
            cu.track(name, c)
            continue
        if swaps == 0:                                  # the app's own set-up: all of it but drawing
            if name not in NO_SETUP:
                setup.append(cu.encode(c, m)[0])
            cu.track(name, c)
            continue
        kind = cu.bind_kind(name, c)
        cu.track(name, c)
        if kind:
            cu.pending[kind] = c
            continue
        if name not in RESOURCE and not (name.startswith('glGen') or name.startswith('glDelete')):
            continue
        for k in cu.needs(name, c):
            b = cu.pending.get(k)
            if b is not None and cu.emitted.get(k) != b.args:
                setup.append(cu.encode(b, m)[0])
                cu.emitted[k] = b.args
        setup.append(cu.encode(c, m)[0])
    # texture parameters: their last values per texture (left out above: re3 sets them at every bind, and
    # without them a streamed texture keeps the mipmap filter default and samples black)
    tex_fn = next(k for k, v in api.items() if v[0] == 'glBindTexture')
    unit_fn = next(k for k, v in api.items() if v[0] == 'glActiveTexture')
    setup.append(cu.encode(Call(unit_fn, (0x84C0,)), m)[0])
    last = None
    for (tex, target, pname), c in sorted(cu.texparam.items()):
        if (tex, target) != last:
            setup.append(cu.encode(Call(tex_fn, (target, tex)), m)[0])
            last = (tex, target)
        setup.append(cu.encode(c, m)[0])
    cu.pending.pop(('unit',), None)
    cu.emitted.pop(('unit',), None)
    for k in list(cu.emitted):
        if k[0] == 'tex':
            cu.emitted.pop(k)
    if ('unit',) not in cu.pending:
        cu.pending[('unit',)] = Call(unit_fn, (0x84C0 + cu.unit_last,))
    # binds still pending at the warm-up: emit them all (state the warm-up frames may rely on)
    for k, b in cu.pending.items():
        if cu.emitted.get(k) != b.args:
            setup.append(cu.encode(b, m)[0])
    # the arena: client arrays read by the warm-up and timed frames' draws
    spans = []
    st = dict(cu.bound)
    for c in late:
        if c.swap:
            continue
        name = api[c.fn][0]
        if name == 'glBindBuffer' and c.args[0] in st:
            st[c.args[0]] = c.args[1]
        if name == 'glVertexAttribPointer' and not st[ARRAY_BUFFER] and c.args[5]:
            spans.append((c.args[5], c.args[5] + 1))
        if name in ('glDrawArrays', 'glDrawElements'):
            idx = c.args[3] if name == 'glDrawElements' and not st[ELEMENT_ARRAY_BUFFER] else None
            spans += [(r[0], r[0] + r[1]) for r in c.reads if r[0] != idx]
    arena = Arena(spans)
    warm, seg, sync_seg, frames = [], [], 0, 0
    for c in late:
        name = 'swap' if c.swap else api[c.fn][0]
        if not c.swap:
            cu.track(name, c)
        b, sync = cu.encode(c, m, arena)
        if frames < 2:
            warm.append(b)
        else:
            seg.append(b)
            sync_seg += sync
        if c.swap:
            frames += 1
    hdr = struct.pack('<8s14I', b'GLPLAY01', 64, cu.stage_max, arena.size, sum(map(len, setup)), len(setup),
                      sum(map(len, warm)), len(warm), sum(map(len, seg)), len(seg), frames - 2, 640, 360, 0, 0)
    with open(a.out, 'wb') as f:
        f.write(hdr)
        for part in (setup, warm, seg):
            for b in part:
                f.write(b)
    print('glcap: owner %u, %d swaps; set-up %d calls %.1f MB; warm-up %d calls; timed %d frames, %d calls '
          '(%d synchronous, %.0f per frame) %.1f MB; arena %.1f MB in %d clusters, staging %.1f MB'
          % (owner, nswaps, len(setup), sum(map(len, setup)) / 1e6, len(warm), frames - 2, len(seg), sync_seg,
             sync_seg / max(frames - 2, 1), sum(map(len, seg)) / 1e6, arena.size / 1e6, len(arena.lo),
             cu.stage_max / 1e6))
    if skipped:
        print('glcap: left out (not core OpenGL ES 2):', dict(skipped.most_common(10)))
    if cu.missing:
        print('glcap: reads with no place (dropped):', dict(cu.missing.most_common(10)))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    s = sub.add_parser('stat'); s.add_argument('journal')
    f = sub.add_parser('frames'); f.add_argument('journal'); f.add_argument('--owner', type=int)
    f.add_argument('--all', action='store_true')
    c = sub.add_parser('cut'); c.add_argument('journal'); c.add_argument('out')
    c.add_argument('--owner', type=int); c.add_argument('--frames', type=int, default=60)
    c.add_argument('--end', type=int, default=5)
    c.add_argument('--full', action='store_true', help='the whole recording in order, streamed by glplay')
    a = ap.parse_args()
    {'stat': stat, 'frames': frames, 'cut': cut}[a.cmd](a)


if __name__ == '__main__':
    main()

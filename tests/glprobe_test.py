#!/usr/bin/env python3
"""The GL probe and the GL call batching it measures (docs/hosted-eka2/gl-speedup-plan.md):
- tools/gen-gles.py: array-pointer calls are batched (NOREAD, P2); small input arrays travel in the command
  (inline_size, P4) with overflow-safe sizes and the old waited path kept for large/NULL arrays;
- tools/glprobe/glcap.py: journal parsing with payload records, inline commands, the arena's address mapping,
  the probe-file cut on a synthetic journal (set-up drops draws, client arrays land in the arena);
- syborg_gl_capture.h / glserver.c: the payload record format and the replay entry point stay in place.
"""
import os, re, struct, subprocess, sys, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools/glprobe'))
SDK = os.environ.get('S3SDK', os.path.expanduser('~/work/Nokia_Symbian3_SDK_v1.0/epoc32'))
HAVE_SDK = os.path.isdir(os.path.join(SDK, 'include', 'gles2'))


def gen_stubs():
    d = tempfile.mkdtemp()
    subprocess.run([sys.executable, '-I', os.path.join(ROOT, 'tools/gen-gles.py'), os.path.join(SDK, 'include'), d, d],
                   check=True, capture_output=True)
    return open(os.path.join(d, 'gles_stubs.c')).read(), d


def stub(src, name):
    m = re.search(r'^\w[^\n]* %s\([^)]*\)\n\{\n(.*?)\n\}\n' % re.escape(name), src, re.S | re.M)
    return m.group(1) if m else None


@unittest.skipUnless(HAVE_SDK, 'Symbian^3 SDK headers missing')
class GenGles(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.src, cls.dir = gen_stubs()

    def test_vertex_attrib_pointer_is_batched(self):
        # P2: re3 waited ~3 times per draw in glVertexAttribPointer though the host never reads there
        b = stub(self.src, 'khr2_glVertexAttribPointer')
        self.assertNotIn('khr_gl_sync', b)
        self.assertIn('khr_gl_done', b)

    def test_es1_pointers_are_batched(self):
        for n in ('khr1_glVertexPointer', 'khr1_glColorPointer', 'khr1_glTexCoordPointer', 'khr1_glNormalPointer'):
            self.assertNotIn('khr_gl_sync', stub(self.src, n), n)

    def test_draws_still_wait(self):
        for n in ('khr2_glDrawArrays', 'khr2_glDrawElements', 'khr2_glReadPixels', 'khr2_glGetIntegerv'):
            self.assertIn('khr_gl_sync', stub(self.src, n), n)

    def test_uniform_inline_size_and_fallback(self):
        b = stub(self.src, 'khr2_glUniformMatrix4fv')
        self.assertIn('(long long)count * 16 * 4', b)        # no int overflow for a huge count
        self.assertIn('KHR_GL_INLINE | 4 << 16', b)
        self.assertIn('n_ <= KHR_GL_INLINE_MAX', b)
        self.assertIn('khr_gl_sync', b)                       # the large / NULL case still waits
        self.assertIn('(long long)count * 3 * 4', stub(self.src, 'khr2_glUniform3fv'))
        self.assertIn('(long long)count * 1 * 4', stub(self.src, 'khr2_glUniform1iv'))
        self.assertIn('2 * 4', stub(self.src, 'khr2_glVertexAttrib2fv'))

    def test_inline_buffer_and_delete(self):
        self.assertIn('(long long)size', stub(self.src, 'khr2_glBufferSubData'))
        self.assertIn('(long long)n * 4', stub(self.src, 'khr2_glDeleteTextures'))

    def test_no_inline_for_outputs_or_state_sized_inputs(self):
        for n in ('khr2_glGetUniformfv', 'khr2_glTexImage2D', 'khr2_glBufferData', 'khr2_glTexParameterfv',
                  'khr2_glShaderSource', 'khr2_glGenTextures'):
            self.assertNotIn('KHR_GL_INLINE', stub(self.src, n), n)

    def test_host_halves_unchanged(self):
        # the host replay is the same for batched and waited calls: only the guest stubs differ
        for f in ('syborg_gl1_cases.h', 'syborg_gl2_cases.h', 'syborg_gl1_fn.h', 'syborg_gl2_fn.h'):
            self.assertEqual(open(os.path.join(self.dir, f)).read(),
                             open(os.path.join(ROOT, 'src/qemu-syborg/hw/arm', f)).read(), f)


def rec(owner, words):
    return struct.pack('<II', owner, len(words)) + struct.pack('<%dI' % len(words), *words)


def pay(owner, tag, va, data):
    n = len(data)
    data += b'\0' * (-n & 3)
    w = 4 + len(data) // 4
    return struct.pack('<II', owner, w) + struct.pack('<IIII', tag, w, va, n) + data


class Journal(unittest.TestCase):
    def setUp(self):
        import glcap
        self.g = glcap
        self.api, _ = glcap.load_api() if HAVE_SDK else ({}, set())

    def fn(self, name):
        return next(k for k, v in self.api.items() if v[0] == name)

    def write(self, body):
        f = tempfile.NamedTemporaryFile(delete=False, suffix='.syglcap')
        f.write(b'SYGLCAP1' + body)
        f.close()
        return f.name

    def test_payloads_attach_to_their_command(self):
        j = self.write(rec(7, [20, 6, 1, 99, 5, 6]) + pay(7, 0xfffffff2, 0x1000, b'abcde') +
                       pay(9, 0xfffffff2, 0x2000, b'x') + rec(7, [31, 4, 30, 1]))
        calls = [c for c, _ in self.g.app_calls(j, 7)]
        self.assertEqual(len(calls), 2)
        self.assertEqual(calls[0].fn, 99)
        self.assertEqual(calls[0].args, (5, 6))
        self.assertEqual([(r[0], r[1]) for r in calls[0].reads], [(0x1000, 5)])   # owner 9's payload is not ours
        self.assertTrue(calls[1].swap)

    def test_inline_command_args_and_fn(self):
        # fn | SYGL_GL_INLINE | nargs << 16: the arguments end before the inlined array
        j = self.write(rec(7, [20, 9, 1, 140 | 0x40000000 | 4 << 16, 3, 1, 0, 0x5000, 0x3f800000, 0, 0]))
        c = next(c for c, _ in self.g.app_calls(j, 7))
        self.assertEqual(c.fn, 140)
        self.assertEqual(c.args, (3, 1, 0, 0x5000))

    def test_arena_keeps_cluster_layout(self):
        a = self.g.Arena([(0x656054, 0x656054 + 100), (0x656064, 0x656064 + 88), (0x80000000, 0x80000010)])
        self.assertEqual(len(a.lo), 2)
        self.assertEqual(a.map(0x656064) - a.map(0x656054), 0x10)      # interleaved arrays stay interleaved
        self.assertEqual(a.map(0x656054) % 64, 0x656054 % 64)
        self.assertTrue(a.has(0x80000008))
        self.assertFalse(a.has(0x10))
        self.assertLessEqual(a.map(0x80000010), a.size)

    @unittest.skipUnless(HAVE_SDK, 'Symbian^3 SDK headers missing')
    def test_cut_setup_and_frames(self):
        F = self.fn
        gen, tex, bind, img = F('glGenTextures'), F('glTexImage2D'), F('glBindTexture'), F('glDrawArrays')
        vap, bindbuf = F('glVertexAttribPointer'), F('glBindBuffer')
        swap = [31, 4, 30, 1]
        b = rec(7, [20, 4 + 2, 1, gen, 1, 0x7000]) + pay(7, 0xfffffff3, 0x7000, struct.pack('<I', 5))
        b += rec(7, [20, 4 + 2, 1, bind, 0x0DE1, 5])
        b += rec(7, [20, 4 + 9, 1, tex, 0x0DE1, 0, 0x1908, 1, 1, 0, 0x1908, 0x1401, 0x9000])
        b += pay(7, 0xfffffff2, 0x9000, b'\1\2\3\4')
        b += rec(7, [20, 4 + 3, 1, img, 4, 0, 3])                       # a set-up draw: left out
        for k in range(6):
            b += rec(7, swap)
            b += rec(7, [20, 4 + 2, 1, bindbuf, 0x8892, 0])
            b += rec(7, [20, 4 + 6, 1, vap, 0, 3, 0x1406, 0, 12, 0x656000 + k * 4])
            b += rec(7, [20, 4 + 3, 1, img, 4, 0, 3])
            b += pay(7, 0xfffffff2, 0x656000 + k * 4, b'\0' * 36)
        j = self.write(b)
        out = j + '.glp'
        args = type('A', (), {'journal': j, 'out': out, 'owner': 7, 'frames': 2, 'end': 1})
        self.g.cut(args)
        d = open(out, 'rb').read()
        self.assertEqual(d[:8], b'GLPLAY01')
        h = struct.unpack_from('<14I', d, 8)
        hdr, stage, arena, sb, sc, wb, wc, gb, gc, frames = h[:10]
        self.assertEqual(hdr, 64)
        self.assertEqual(frames, 2)
        self.assertEqual(sc, 5)          # gen, bind, teximage (no draw); unit 0 + the texture bind of the parameter restore
        self.assertGreater(arena, 0)
        self.assertEqual(64 + sb + wb + gb, len(d))
        seg = d[64 + sb + wb:]
        self.assertIn(struct.pack('<I', 0xFFFF), seg)                   # swaps in the timed part
        # the draw's client-array read goes to the arena (bit 31)
        self.assertTrue(any(struct.unpack_from('<I', seg, i)[0] & 0x80000000 and
                            struct.unpack_from('<I', seg, i + 4)[0] == 36 for i in range(0, len(seg) - 8, 4)))


class Sources(unittest.TestCase):
    def test_payload_records_and_replay(self):
        cap = open(os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_gl_capture.h')).read()
        self.assertIn('SYBORG_GL_JOURNAL_PAYLOADS', cap)
        gl = open(os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_gl.c')).read()
        self.assertIn('GL_PAY_READ = 0xfffffff2, GL_PAY_WRITE = 0xfffffff3', gl)
        self.assertIn('uint32_t syborg_gl_replay_cmd(', gl)
        # replay never touches guest memory: every path out is guarded
        for fn in ('static int user_rw(', 'static int gmem_rw(', 'int syvg_guest_read(', 'int syvg_guest_write('):
            body = gl[gl.index(fn):gl.index('\n}\n', gl.index(fn))]
            self.assertIn('gl_rp.on', body, fn)
        srv = open(os.path.join(ROOT, 'src/hosted/glserver/glserver.c')).read()
        self.assertIn('"--replay"', srv)

    def test_gl_spin_default_covers_a_batched_request(self):
        # regression (2026-11-28): a 60 us spin made almost every request block: re3's probe frames at 3.6 fps
        h = open(os.path.join(ROOT, 'src/hosted/variant/hgl.cpp')).read()
        m = re.search(r'hgetenv_hex\("GLSPINUS", (0x[0-9a-f]+)\)', h)
        self.assertGreaterEqual(int(m.group(1), 16), 0x200)

    def test_errors_drained_at_most_once_a_second(self):
        # regression (2026-11-28): glGetError after every batch synced Mesa's glthread on each kick
        gl = open(os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_gl.c')).read()
        i = gl.index('static void gl_errors_drain(')
        body = gl[i:gl.index('\n}\n', i)]
        self.assertIn('now - last < 1000', body)
        self.assertLess(body.index('now - last < 1000'), body.index('glGetError();'))

    def test_owner_command_keeps_the_app_context(self):
        # regression (2026-11-28): SYGL_OWNER, the first command of every guest batch, switched to the device's
        # context (eglMakeCurrent) and the batch's first GL call switched back
        gl = open(os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_gl.c')).read()
        self.assertIn('op > SYGL_GL_TEXIMAGE) && op != SYGL_OWNER && gl_here(s)', gl)

    def test_inline_served_once_and_bounded(self):
        g = open(os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_gles.h')).read()
        i = g.index('if (gl_inl.on) {')
        body = g[i:g.index('}\n    void *d', i)]
        self.assertIn('gl_inl.on = false', body)
        self.assertIn('n > gl_inl.n', body)


if __name__ == '__main__':
    unittest.main()

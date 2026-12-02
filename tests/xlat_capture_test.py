#!/usr/bin/env python3
"""tools/xlat/capture.py (hosted-arm64 P2, plan 8.2): captures of guest blocks, run natively under qemu-arm's gdb stub.
Synthetic captures from hand-assembled blocks (no firmware bytes): the format the kernel's CAPTURE probe writes, the
native replay's stop rules (after a branch, before an svc), registers, flags, memory writes, ARM and Thumb.
Needs llvm-mc, cc, clang and build/hosted/qemu/build-user/qemu-arm; skips without them."""
import importlib.util, json, os, shutil, struct, subprocess, tempfile, unittest
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
spec = importlib.util.spec_from_file_location('capture', os.path.join(ROOT, 'tools/xlat/capture.py'))
CAP = importlib.util.module_from_spec(spec); spec.loader.exec_module(CAP)
HAVE = all(shutil.which(t) for t in ('llvm-mc', 'cc', 'clang')) and os.path.exists(CAP.QEMU_ARM)


def assemble(text, thumb):
    out = subprocess.run(['llvm-mc', '--triple=%s-linux-gnueabi' % ('thumbv6k' if thumb else 'armv6k'), '-mattr=+vfp2',
                          '--show-encoding'], input=text, capture_output=True, text=True, check=True).stdout
    code = b''
    import re
    for m in re.finditer(r'encoding: \[([^\]]*)\]', out):
        code += bytes(int(x, 16) for x in m.group(1).split(','))
    return code


def make_capture(path, addr, thumb, code, regs, pages, cpsr=0x10):
    """pages: {page address: (rights, bytes)}; the code goes into its page at addr"""
    pages = dict(pages)
    cp = addr & ~0xfff
    data = bytearray(pages.get(cp, (0xd, bytes(4096)))[1])
    data[addr - cp:addr - cp + len(code)] = code
    pages[cp] = (0xd, bytes(data))
    r = list(regs) + [0] * (16 - len(regs))
    r[15] = addr
    hdr = CAP.HDR.pack(b'XGCAP1\0\0', 1, addr, thumb, 1, *r, cpsr | (0x20 if thumb else 0), 0, 0, len(pages),
                       addr & ~3, 512, 0, 0, *([0] * 32))
    with open(path, 'wb') as f:
        f.write(hdr)
        for pa, (rights, b) in sorted(pages.items()):
            f.write(struct.pack('<II', pa, rights) + b)


@unittest.skipUnless(HAVE, 'needs llvm-mc, cc, clang and qemu-arm (build/hosted/qemu/build-user)')
class CaptureNativeTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def run_native(self, addr, thumb, asm, regs, pages):
        p = os.path.join(self.tmp, 'c.xgc')
        make_capture(p, addr, thumb, assemble(asm, thumb), regs, pages)
        cap = CAP.Capture(p)
        self.assertEqual((cap.addr, cap.thumb), (addr, thumb))
        native = CAP.run_native(p, cap)
        # the IR half (decode -> lift -> evaluator) must agree with real ARM execution on every block (plan 8.2)
        ir = CAP.run_ir(p)
        self.assertNotIn('error', ir)
        self.assertEqual(CAP.compare(native, ir), [], 'native vs IR on %s' % asm.replace('\n', '; '))
        self.assertEqual((ir['reason'], ir['insns']), (native['reason'], native['insns']))
        # the JIT half (decode -> lift -> the a64 back end under qemu-aarch64, P3a): the same block, the same result
        if CAP.have_jit():
            jit = CAP.run_jit(p)
            self.assertNotIn('error', jit)
            self.assertEqual(CAP.compare(native, jit), [], 'native vs JIT on %s' % asm.replace('\n', '; '))
            self.assertEqual((jit['reason'], jit['insns']), (native['reason'], native['insns']))
        return native

    def test_arm_block_ends_after_the_branch(self):
        r = self.run_native(0x20000000, 0, 'mov r0, #5\nadd r1, r0, r2\nstr r1, [r3]\nadds r4, r0, #0\nbx lr\n',
                            [0, 0, 7, 0x20001000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x20001800, 0x30000000],
                            {0x20001000: (7, bytes(4096))})
        self.assertEqual((r['reason'], r['insns'], r['exit'], r['thumb']), ('branch', 5, 0x30000000, 0))
        self.assertEqual(r['r'][0:2], [5, 12])
        self.assertEqual(r['writes'], [[0x20001000, '0c']])          # 12, the other bytes stay 0
        self.assertEqual(r['cpsr'] & 0xf0000000, 0)                   # adds 5 + 0: N Z C V clear

    def test_thumb_pop_pc_returns_through_memory(self):
        stack = bytearray(4096)
        r = self.run_native(0x20000100, 1, 'push {r4, lr}\nmovs r4, #1\nadds r0, r0, r4\npop {r4, pc}\n',
                            [41, 0, 0, 0, 0x55, 0, 0, 0, 0, 0, 0, 0, 0, 0x20001800, 0x20000201],
                            {0x20001000: (7, bytes(stack))})
        self.assertEqual((r['reason'], r['insns'], r['exit'], r['thumb']), ('branch', 4, 0x20000200, 1))
        self.assertEqual((r['r'][0], r['r'][4], r['r'][13]), (42, 0x55, 0x20001800))
        # the push wrote r4 and lr below sp; writes are runs of changed bytes (lr's zero byte matches the old zero)
        self.assertEqual(sorted(r['writes']), [[0x200017f8, '55'], [0x200017fc, '0102'], [0x200017ff, '20']])

    def test_svc_ends_the_block_before_it(self):
        r = self.run_native(0x20000000, 0, 'mov r0, #1\nmov r1, #2\nsvc #0x23\nmov r2, #3\n',
                            [0] * 13 + [0x20001800, 0], {0x20001000: (7, bytes(4096))})
        self.assertEqual((r['reason'], r['insns'], r['exit']), ('svc', 2, 0x20000008))
        self.assertEqual(r['r'][0:3], [1, 2, 0])

    def test_conditional_branch_not_taken_still_ends_the_block(self):
        r = self.run_native(0x20000000, 0, 'cmp r0, #1\nbeq 0x20000100\nmov r2, #9\n',
                            [0] * 13 + [0x20001800, 0], {0x20001000: (7, bytes(4096))})
        self.assertEqual((r['reason'], r['insns'], r['exit']), ('branch', 2, 0x20000008))
        self.assertEqual(r['r'][2], 0)

    def test_compare_reports_differences(self):
        a = {'exit': 1, 'thumb': 0, 'reason': 'branch', 'cpsr': 0, 'fpscr': 0, 'r': [0] * 16, 'd': [], 'writes': []}
        b = dict(a, r=[0, 1] + [0] * 14, writes=[[16, '00']])
        d = CAP.compare(a, b)
        self.assertTrue(any(x.startswith('r1 ') for x in d) and any('memory' in x for x in d))
        self.assertEqual(CAP.compare(a, dict(a)), [])

    def test_bad_capture_refused(self):
        p = os.path.join(self.tmp, 'bad.xgc')
        open(p, 'wb').write(b'NOTACAPTURE' + bytes(500))
        with self.assertRaises(SystemExit):
            CAP.Capture(p)


if __name__ == '__main__':
    unittest.main()

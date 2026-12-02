#!/usr/bin/env python3
"""The arm64 back end's JIT calling convention (src/hosted/xlat/a64/xb_a64_abi.h, xb_a64_stubs.S; hosted-arm64 P3a step 1),
on the PC: the LP64 test program l_jitabi under qemu-aarch64 (build/hosted/qemu/build-user64; an arm64 runner only, no
QEMU code used). The same program runs in the htest arm64 VM (htest --arch a64 l_jitabi) and on the Pixel 3a.
Skips without aarch64-suse-linux-gcc or qemu-aarch64."""
import os, shutil, subprocess, tempfile, unittest
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
A64 = os.path.join(ROOT, 'src/hosted/xlat/a64')
QEMU = os.path.join(ROOT, 'build/hosted/qemu/build-user64/qemu-aarch64')
GCC = shutil.which('aarch64-suse-linux-gcc')


@unittest.skipUnless(GCC and os.path.exists(QEMU), 'needs aarch64-suse-linux-gcc and qemu-aarch64')
class JitAbiTest(unittest.TestCase):
    def test_l_jitabi(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = os.path.join(tmp, 'l_jitabi')
            subprocess.run([GCC, '-std=c11', '-O2', '-ffreestanding', '-nostdlib', '-static', '-fno-pie', '-no-pie',
                            '-fno-stack-protector', '-mno-outline-atomics', '-ffixed-x18', '-Wall', '-Wextra', '-Werror',
                            '-I', A64, '-o', exe, os.path.join(A64, 'tests', 'l_jitabi.c'), os.path.join(A64, 'xb_a64_stubs.S')],
                           check=True)
            r = subprocess.run([QEMU, exe], capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, r.stdout)
            self.assertNotIn('FAIL', r.stdout)
            self.assertIn('failures 0', r.stdout)

    def test_abi_header_compiles_ilp32_and_lp64(self):
        # the kernel (ILP32) and the translator (LP64) include the same header
        for abi in ([], ['-mabi=ilp32']):
            r = subprocess.run([GCC, '-std=c11', '-ffreestanding', '-fsyntax-only', '-x', 'c', '-', '-I', A64] + abi,
                               input='#include "xb_a64_abi.h"\n', capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)


if __name__ == '__main__':
    unittest.main()

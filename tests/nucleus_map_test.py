#!/usr/bin/env python3
"""The nucleus's two-view memory calls under failing system calls (outside review 2026-12-02, finding 3).

src/hosted/nucleus/tests/nu_map_harness.c includes nucleus.c and nu_xlat.c with every system call through a hook that
fails the one a case names, and checks both views (the low one the kernel uses, the guest view translated code uses)
through the kernel (write()/read() return -EFAULT on a page without access). Regressions: a map whose mirror failed
returned success; a file read error was taken for the end of the file; pwrite64's count was ignored; the translator's
protect left pages changed in one view and not the other."""
import glob, os, shutil, subprocess, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
H = os.path.join(ROOT, 'src', 'hosted')
N = os.path.join(H, 'nucleus')
X = os.path.join(H, 'xlat')
GCC = shutil.which('aarch64-suse-linux-gcc') or shutil.which('aarch64-linux-gnu-gcc')
QEMU64 = os.path.join(ROOT, 'build', 'hosted', 'qemu', 'build-user64', 'qemu-aarch64')
MODS = ('decode', 'ir', 'helpers', 'a64', 'unit', 'rt')


@unittest.skipUnless(GCC and os.path.exists(QEMU64), 'needs an arm64 gcc and qemu-aarch64')
class NucleusMap(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix='nu_map_', dir=os.path.join(ROOT, 'build'))
        cls.exe = os.path.join(cls.tmp, 'nu_map_harness')
        srcs = [os.path.join(N, 'tests', 'nu_map_harness.c')] + [os.path.join(N, f) for f in
                                                                  ('nu_check.c', 'nu_probe.c', 'nu_store.c')]
        srcs += [f for d in MODS for f in sorted(glob.glob(os.path.join(X, d, '*.[cS]')))]
        inc = ['-I', N, '-I', os.path.join(H, 'guest')] + [a for d in MODS for a in ('-I', os.path.join(X, d))]
        subprocess.run([GCC, '-std=c11', '-O1', '-ffreestanding', '-fno-builtin', '-nostdlib', '-static', '-fno-PIE',
                        '-no-pie', '-fno-stack-protector', '-mgeneral-regs-only', '-mno-outline-atomics', '-Wall',
                        '-Wextra', '-Werror', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                        '-Wl,-e,harness_main', '-o', cls.exe] + inc + srcs, check=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, True)

    def test_two_views_under_failures(self):
        p = subprocess.run([QEMU64, self.exe], capture_output=True, text=True, timeout=120)
        cases = [ln.split() for ln in p.stdout.splitlines() if ln.startswith('case ')]
        names = {c[1] for c in cases}
        for want in ('map_both_views', 'regression_map_mirror_failure_is_an_error',
                     'regression_shared_map_mirror_failure_is_an_error', 'regression_file_read_error_is_an_error',
                     'regression_short_writes_complete', 'unmap_both_views', 'regression_protect_all_or_nothing',
                     'regression_restore_all_or_nothing',
                     'regression_kernel_discard_without_madvise_zeroes', 'kernel_discard_error_reported',
                     'regression_unit_handles_budget_from_hard_limit', 'unit_handles_default_when_limit_low',
                     'unit_handles_leave_headroom', 'unit_handles_soft_limit_never_lowered', 'unit_handles_raise_soft_limit'):
            self.assertIn(want, names, p.stdout + p.stderr)
        self.assertEqual([c for c in cases if c[2] != 'ok'], [], p.stdout)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)


if __name__ == '__main__':
    unittest.main()

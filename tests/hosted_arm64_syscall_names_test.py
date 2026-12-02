#!/usr/bin/env python3
"""hosted-arm64: no raw Linux syscall number in portable hosted code.

Bug 2026-12-01 (P3a, the kernel layer on arm64): kn_board, kn_hhw, kn_hostbridge, kn_modemstate and kn_modemtun failed
on --arch a64 because portable code called hsys() with ARM EABI numbers (pread64 180, _llseek 140, lseek 19, ...) and
32-bit structure layouts. The numbers live in src/hosted/rt/<cpu>/hrt_cpu.h (SYS_* names, hpread/hpwrite/hlseek/...);
only CPU directories (arm/, a64/) and tests marked `// htest-arch: arm` may spell numbers.
"""
import os
import re
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HOSTED = os.path.join(ROOT, 'src', 'hosted')
RAW = re.compile(r'\bhsys(?:64)?\(\s*(?:\d|[^,()]*\?\s*\d)')	# also `hsys(c ? 181 : 180, ...)` (mlocal.cpp, 2026-12-01)
LOCAL_ENUM = re.compile(r'\bKSys[A-Z]\w*\s*=\s*\d')
CPU_DIRS = {'arm', 'a64', 'x64'}


def portable_sources():
    for d, dirs, files in os.walk(HOSTED):
        rel = os.path.relpath(d, HOSTED).split(os.sep)
        if CPU_DIRS & set(rel) or rel[0] == 'xlat':      # per-CPU code; the translator is LP64 host code
            continue
        for f in files:
            if f.endswith(('.c', '.cpp', '.h', '.inl')):
                p = os.path.join(d, f)
                with open(p, errors='replace') as fh:
                    first = fh.readline()
                if first.startswith('// htest-arch: arm'):
                    continue
                yield p


def offenders(paths):
    out = []
    for p in paths:
        with open(p, errors='replace') as fh:
            for n, line in enumerate(fh, 1):
                if RAW.search(line) or LOCAL_ENUM.search(line):
                    out.append('%s:%d: %s' % (os.path.relpath(p, ROOT), n, line.strip()))
    return out


class SyscallNames(unittest.TestCase):
    def test_no_raw_numbers_in_portable_code(self):
        bad = offenders(portable_sources())
        self.assertEqual(bad, [], 'raw syscall numbers (use SYS_* / the hrt helpers):\n' + '\n'.join(bad))

    def test_detector_catches_the_2026_12_01_cases(self):
        import tempfile
        with tempfile.NamedTemporaryFile('w', suffix='.cpp', delete=False) as t:
            t.write('TInt r = hsys(180 /* pread64 */, fd, b, n, 0, lo, hi);\n'
                    'TInt n = hsys(aWrite ? 181 /* pwrite64 */ : 180 /* pread64 */, fd, b, n, 0, off, 0);\n'
                    'enum { KSysUnlinkat = 328 };\n'
                    'hsys(SYS_close, fd);\n')
        try:
            self.assertEqual(len(offenders([t.name])), 3)
        finally:
            os.unlink(t.name)

    def test_both_cpus_name_the_same_calls(self):
        names = []
        for cpu in ('arm', 'a64'):
            text = open(os.path.join(HOSTED, 'rt', cpu, 'hrt_cpu.h')).read()
            names.append(set(re.findall(r'\b(SYS_\w+)\s*=', text)))
        arm_only = {n for n in names[0] - names[1] if n.startswith('SYS_ARM_') or n in ('SYS_fork', 'SYS_open', 'SYS_mmap2')}
        self.assertEqual(names[0] - names[1] - arm_only, set(), 'named on ARM only')
        for helper in ('hpread', 'hpwrite', 'hlseek', 'hftruncate', 'hfallocate', 'hexecve', 'htimeval', 'hiovec'):
            for cpu in ('arm', 'a64'):
                self.assertIn(helper, open(os.path.join(HOSTED, 'rt', cpu, 'hrt_cpu.h')).read(), (helper, cpu))


if __name__ == '__main__':
    sys.exit(unittest.main())

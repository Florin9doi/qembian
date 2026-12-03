#!/usr/bin/env python3
"""The hosted test VM's kernel configuration (src/hosted/linux/hosted.config, built by scripts/build-hosted-kernel.sh)
offers every Linux call the hosted kernel's 32-bit runtime makes (src/hosted/rt/arm/hrt_cpu.h).

Bug 2026-12-03, "the test VM had no madvise": CONFIG_ADVISE_SYSCALLS was off, hdiscard's madvise(MADV_DONTNEED)
returned -ENOSYS, and once a failed discard became fatal (2026-12-02) every 808 test stopped at the first decommit
(exit 70: "decommit ...: discard failed (-38): stopping"). Every real host (N9, Pixel, Android) has it."""
import os, re, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def config():
    on = set()
    for l in open(os.path.join(ROOT, 'src/hosted/linux/hosted.config')):
        m = re.match(r'(CONFIG_\w+)=y\b', l)
        if m:
            on.add(m.group(1))
    return on


class VmConfig(unittest.TestCase):
    def test_madvise_for_the_discard(self):
        src = open(os.path.join(ROOT, 'src/hosted/rt/arm/hrt_cpu.h')).read()
        self.assertIn('SYS_madvise', src[src.index('hdiscard'):][:200])
        self.assertIn('CONFIG_ADVISE_SYSCALLS', config())

    def test_memory_files_and_cross_memory(self):
        on = config()
        for opt in ('CONFIG_MEMFD_CREATE', 'CONFIG_SHMEM', 'CONFIG_CROSS_MEMORY_ATTACH', 'CONFIG_FUTEX',
                    'CONFIG_SECCOMP_FILTER', 'CONFIG_COMPAT'):
            self.assertIn(opt, on)


if __name__ == '__main__':
    unittest.main()

#!/usr/bin/env python3
"""Regression (2026-11-28): the guest GL/VG libraries (src/khr) must not contain ARMv6 CP15 barriers
(mcr p15, 0, r, c7, c10, 4/5; c7, c5, 4). GCC emits them for __sync builtins on armv6k; the Pixel 3a's kernel
refuses them in user mode (cp15_barrier emulation off) and alfredserver died with SIGILL at boot, the phone down.
Checks every built libEGL/libGLES*/libOpenVG* ELF of every device that has one."""
import glob, os, re, subprocess, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OBJDUMP = os.path.expanduser(os.environ.get('GCC14', '~/gcc-builds/gcc-14.2.0')) + '/bin/arm-none-symbianelf-objdump'
BARRIER = re.compile(r'\bmcr\s+(p?15), 0, \w+, c?r?7, c?r?(10, \{?[45]\}?|5, \{?4\}?)')


class NoCp15Barrier(unittest.TestCase):
    def test_built_khr_libraries(self):
        elfs = glob.glob(os.path.join(ROOT, 'build/roms/*/*/khr/obj/lib*.elf'))
        if not elfs or not os.path.exists(OBJDUMP):
            self.skipTest('no built khr libraries or no objdump')
        for e in elfs:
            out = subprocess.run([OBJDUMP, '-d', e], capture_output=True, text=True).stdout
            bad = [l.strip() for l in out.splitlines() if BARRIER.search(l)]
            self.assertFalse(bad, '%s: %s' % (os.path.relpath(e, ROOT), bad[:3]))


if __name__ == '__main__':
    unittest.main()

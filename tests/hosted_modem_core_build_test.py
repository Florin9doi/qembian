#!/usr/bin/env python3
"""The shared modem core (src/qemu-syborg/hw/arm/syborg_modem_core.c) compiles for the hosted kernel, whose
freestanding runtime declares the C library itself (src/hosted/include/board/syborg_modem_env.h, rt/hrt.h).
Regression for 2026-11-27: memmove came into the modem core on 2026-11-22 (9321681) and the hosted build stopped
with "call to undeclared function 'memmove'" (nobody had rebuilt hosted since). Compiled with the hosted flags and
-Werror=implicit-function-declaration, so any new libc call without a declaration fails here, not on the phone."""
import os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main():
    if not shutil.which('clang'):
        print('hosted_modem_core_build_test: SKIP (no clang)')
        return 0
    out = os.path.join(tempfile.mkdtemp(prefix='hmodem-'), 'core.o')
    cmd = ['clang', '--target=armv7a-linux-gnueabihf', '-march=armv7ve', '-marm', '-mfloat-abi=soft', '-O2',
           '-ffreestanding', '-fno-stack-protector', '-fno-pic', '-x', 'c', '-std=gnu11', '-DSYBMODEM_HOSTED',
           '-Werror=implicit-function-declaration',
           '-I', os.path.join(ROOT, 'src/hosted/rt'), '-I', os.path.join(ROOT, 'src/qemu-syborg/hw/arm'),
           '-I', os.path.join(ROOT, 'src/hosted/include/board'),
           '-c', os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_modem_core.c'), '-o', out]
    r = subprocess.run(cmd, capture_output=True, text=True)
    ok = r.returncode == 0
    if not ok:
        print(r.stderr[-3000:])
    print('  %s syborg_modem_core.c builds for the hosted kernel' % ('ok' if ok else 'FAIL'))
    print('hosted_modem_core_build_test: %s' % ('ok' if ok else 'FAIL'))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())

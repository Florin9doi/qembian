#!/usr/bin/env python3
"""The GL server inside the Android app (android-hosted/app/src/main/cpp/hostedgl.c includes src/hosted/glserver/
glserver.c; docs/hosted-eka2/android/hacks.md "GL server in the app"):
  - glserver.c compiles without GLSERVER_KMS. Bug 2026-12-02: --no-strip and --touch-transform set StripOn and
    TouchXf, declared only in the KMS part, so every build without gbm/libdrm (the app's) failed to compile.
  - hostedgl.c compiles with the NDK against the Android deps (tools/hosted/android/gl_deps.sh), when they are there.
  - the built APK's libhostedgl.so needs nothing outside the system libraries it names (a shared library links with
    undefined symbols; the app would only fail at System.loadLibrary on the phone).
  python3 tests/glserver_android_test.py
"""
import glob
import os
import shutil
import subprocess
import unittest
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NDK = os.environ.get('ANDROID_NDK', os.path.expanduser('~/Android/Sdk/ndk/28.2.13676358'))
TC = os.path.join(NDK, 'toolchains', 'llvm', 'prebuilt', 'linux-x86_64')
DEPS = os.path.join(ROOT, 'build', 'android-hosted', 'deps')   # per ABI, API 29 (tools/hosted/android/gl_deps.sh)
HW = os.path.join(ROOT, 'src', 'qemu-syborg', 'hw', 'arm')
INC = ['-I' + os.path.join(ROOT, p) for p in ('src/hosted/glserver', 'src/hosted/glserver/shim', 'src/qemu-syborg/hw/arm',
                                              'src/syvg', 'src/hosted/include/board')]
APKS = sorted(glob.glob(os.path.join(ROOT, 'android-hosted', 'app', 'build', 'outputs', 'apk', '*', '*.apk')))


def pkg(*names):
    r = subprocess.run(['pkg-config', '--cflags'] + list(names), capture_output=True, text=True)
    return r.stdout.split() if r.returncode == 0 else None


class Compile(unittest.TestCase):
    def test_host_without_kms(self):
        flags = pkg('glib-2.0', 'epoxy')
        if flags is None or not shutil.which('gcc'):
            self.skipTest('no gcc, glib or epoxy here')
        r = subprocess.run(['gcc', '-fsyntax-only', '-std=gnu11', '-w'] + INC + flags +
                           [os.path.join(ROOT, 'src/hosted/glserver/glserver.c')], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr[-2000:])

    def test_ndk_hostedgl(self):
        # both ABIs of the multi-ABI APK at API 29 (Android 10)
        for abi, triple in (('arm64-v8a', 'aarch64-linux-android29'), ('armeabi-v7a', 'armv7a-linux-androideabi29')):
            ABLD = os.path.join(DEPS, abi)
            cc = os.path.join(TC, 'bin', triple + '-clang')
            if not os.path.exists(cc) or not os.path.exists(os.path.join(ABLD, 'include', 'epoxy', 'gl.h')):
                self.skipTest('no NDK or Android deps (tools/hosted/android/gl_deps.sh)')
            r = subprocess.run([cc, '-fsyntax-only', '-std=gnu11', '-w', '-DSYBORG_NO_FFMPEG', '-I' + os.path.join(ABLD, 'include')]
                               + INC + ['-I' + os.path.join(ABLD, 'prefix', 'include', 'glib-2.0'),
                                        '-I' + os.path.join(ABLD, 'prefix', 'lib', 'glib-2.0', 'include'),
                                        os.path.join(ROOT, 'android-hosted/app/src/main/cpp/hostedgl.c')],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, abi + ': ' + r.stderr[-2000:])


@unittest.skipUnless(APKS and os.path.isdir(TC), 'no APK built or no NDK')
class Apk(unittest.TestCase):
    def test_hostedgl_resolves(self):
        nm = os.path.join(TC, 'bin', 'llvm-nm')
        sysroot = os.path.join(TC, 'sysroot', 'usr', 'lib', 'aarch64-linux-android', '29')   # minSdk: Android 10
        defined = set()
        for lib in ('libc', 'libm', 'libdl', 'libEGL', 'libGLESv1_CM', 'libGLESv3', 'libandroid', 'liblog'):
            out = subprocess.run([nm, '-D', '--defined-only', os.path.join(sysroot, lib + '.so')], capture_output=True,
                                 text=True).stdout
            defined |= {l.split()[-1].split('@')[0] for l in out.splitlines() if l.strip()}
        for apk in APKS:
            with zipfile.ZipFile(apk) as z:
                if 'lib/arm64-v8a/libhostedgl.so' not in z.namelist():
                    self.fail('%s has no libhostedgl.so' % os.path.basename(apk))
                tmp = os.path.join(ROOT, 'build', 'android-hosted', 'libhostedgl-test.so')
                os.makedirs(os.path.dirname(tmp), exist_ok=True)
                open(tmp, 'wb').write(z.read('lib/arm64-v8a/libhostedgl.so'))
            out = subprocess.run([nm, '-D', '--undefined-only', tmp], capture_output=True, text=True).stdout
            strong = {l.split()[-1].split('@')[0] for l in out.splitlines() if l.split() and l.split()[0] == 'U'}
            self.assertEqual(sorted(strong - defined), [], os.path.basename(apk))


if __name__ == '__main__':
    unittest.main()

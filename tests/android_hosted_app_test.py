#!/usr/bin/env python3
"""android-app M1: the app (android-hosted/) in step with the phone program, and the APK's layout.
  - NucleusCodes (Checks.kt) has nu_check.{h,c}'s names in order and the same exit base
  - every probe check the nucleus and kn_efile emit has a name for people in MainActivity.STEP_NAMES
  - ProbeTest.kt and tests/android_probe_test.py test the same sample
  - the built APK (if any): libsymbian32.so is the 32-bit kn_efile (native ARM32 engine);
    libsymbian.so is the a64 kn_efile byte for byte (not stripped: the kernel image is appended),
    native libraries extracted at install, targetSdk = the newest installed platform
The app's own logic has JVM tests: (cd android-hosted && ./gradlew testDebugUnitTest).
  python3 tests/android_hosted_app_test.py
"""
import glob
import os
import re
import shutil
import subprocess
import sys
import unittest
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'hosted', 'android'))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import probe  # noqa: E402

APP = os.path.join(ROOT, 'android-hosted', 'app')
KT = os.path.join(APP, 'src', 'main', 'java', 'org', 'qembian', 'hosted')
NUC = os.path.join(ROOT, 'src', 'hosted', 'nucleus')
KN = os.path.join(ROOT, 'build', 'hosted', 'htest', 'a64', 'nokia-808-rm807', 't', 'kn_efile')
KN32 = os.path.join(ROOT, 'build', 'hosted', 'htest', 'dev', 'nokia-808-rm807', 't', 'kn_efile')	# --arch arm
SDK = os.path.expanduser('~/Android/Sdk')


def kt(name):
    return open(os.path.join(KT, name)).read()


class Mirror(unittest.TestCase):
    def test_spawn_says_why(self):
        # S23 2026-12-02: bionic's posix_spawn child exits 127 silently when exec fails ("exit 127", no log), and
        # ART's libsigchain intercepts sigaction in the vfork child. hostedjni.c spawns with vfork + execve, an error
        # pipe (stage, errno) and raw rt_sigaction; logs are created readable for adb (0660).
        c = open(os.path.join(APP, 'src', 'main', 'cpp', 'hostedjni.c')).read()
        code = re.sub(r'//[^\n]*|/\*.*?\*/', '', c, flags=re.S)
        self.assertNotIn('posix_spawn', code)
        self.assertIn('vfork', code)
        self.assertIn('__NR_rt_sigaction', code)
        self.assertNotRegex(code, r'[^_]sigaction\s*\(')
        self.assertIn('0660', code)

    def test_each_boot_shows_its_screen(self):
        # S23 2026-12-02: after Details was tapped once, a later Boot showed only the checks and logs (showScreen
        # stayed false); a new phone process (pid) shows its screen again
        a = kt('MainActivity.kt')
        self.assertRegex(a, r'Phone\.pid != screenPid\) \{ screenPid = Phone\.pid; showScreen = true')

    def test_install_owner_profile_only(self):
        # S23 2026-12-02: a plain adb install also installed the app into Samsung Dual Messenger (user 95): two icons
        self.assertRegex(open(os.path.join(ROOT, 'tools/hosted/android/m1.sh')).read(), r'adb install -r --user current')

    def test_hardware_keys_reach_the_phone(self):
        # S23 2026-12-02: the 808 sat at its lock screen (touch ignored) with no way to press Lock or Menu; the screen
        # has the front key strip, the floating menu's side keys, volume keys mapped, and Back eaten while it shows
        a = kt('MainActivity.kt')
        self.assertIn('KeyStrip(this, frontKeys(keys))', a)
        self.assertIn('sideKeys(keys)', a)
        self.assertIn('KEYCODE_VOLUME_UP -> "volup"', a)
        self.assertIn('KEYCODE_BACK) return true', a)
        self.assertIn('Java_org_qembian_hosted_Gl_key', open(os.path.join(APP, 'src/main/cpp/hostedgl.c')).read())
        self.assertIn('external fun key(', kt('Gl.kt'))
        self.assertIn('Gl.key(', kt('KeyStrip.kt'))

    def test_gl_server_without_msaa(self):
        # S23 2026-12-02: with 4x MSAA OpenVG surfaces, every rounded skin frame on Adreno 740 had square corners
        # (dialer keys, call button); --msaa 0 after the profile's arguments (the last one wins) fixed it
        self.assertIn('+ profile + arrayOf("--msaa", msaa.toString())', kt('Gl.kt'))
        self.assertIn('const val MSAA_DEFAULT = 0', kt('Gl.kt'))

    def test_bundled_apk_never_committed(self):
        # the APK with the firmware inside is for private sharing: only from build/, never in git
        r = subprocess.run(['git', 'ls-files', '*.apk', 'build/android-hosted'], cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(r.stdout.strip(), '')
        self.assertIn('noCompress += "qsp"', open(os.path.join(APP, 'build.gradle.kts')).read())

    def test_gl_screen_without_mirror(self):
        # with the GL server showing the screen, the board's frame buffer mirror is wasted work
        self.assertIn('"NOMIRROR=1"', kt('Phone.kt'))

    def test_boot_action_boots_from_check_end(self):
        # S23 2026-12-02: adb's boot action waited for the screen refresh and never booted; it boots from Phone.afterCheck
        self.assertIn('Phone.afterCheck', kt('MainActivity.kt'))
        self.assertIn('afterCheck', kt('Phone.kt'))

    def test_reset_exit_code(self):
        # the phone's start-up reset ends the process with hmodem.cpp's code; the app and probe.py read it as 'reset'
        m = re.search(r'hexit\(aWhat == 1 \? 0 : (\d+)\)', open(os.path.join(ROOT, 'src', 'hosted', 'variant', 'hmodem.cpp')).read())
        self.assertIsNotNone(m)
        code = int(m.group(1))
        self.assertEqual(probe.RESET_EXIT, code)
        self.assertIn('const val RESET_EXIT = %d' % code, kt('Probe.kt'))

    def test_nucleus_codes(self):
        base, codes, names = probe.check_codes()
        src = kt('Checks.kt')
        self.assertEqual(int(re.search(r'const val EXIT_BASE = (\d+)', src).group(1)), base)
        body = re.search(r'val NAMES = arrayOf\((.*?)\)', src, re.S).group(1)
        self.assertEqual(re.findall(r'"([^"]+)"', body), names)

    def test_every_code_explained(self):
        src = kt('Checks.kt')
        _, _, names = probe.check_codes()
        for n in names[1:]:
            self.assertIn('"%s" ->' % n, src, n)

    def test_every_probe_check_has_a_name(self):
        emitted = set()
        for f in glob.glob(os.path.join(NUC, '*.c')):
            t = open(f).read()
            emitted |= set(re.findall(r'nu_pl_begin\(&l, \d+, "([a-z-]+)"', t))
            emitted |= set(re.findall(r'(?:line|fail)\(\d+, "([a-z-]+)"', t))
            emitted |= set(re.findall(r'nu_fail\([A-Z_]+, \d+, "([a-z-]+)"', t))
        emitted |= set(re.findall(r'ProbeLine\("([a-z-]+)"', open(os.path.join(ROOT, 'src/hosted/tests/kn_efile.cpp')).read()))
        emitted |= set(re.findall(r'(?:line|fail)\(\d+, "([a-z-]+)"', open(PREFLIGHT32).read()))
        self.assertTrue({'start', 'reserve', 'jit-chain', 'wserv', 'preflight'} <= emitted, emitted)
        body = re.search(r'val STEP_NAMES = mapOf\((.*?)\n        \)', kt('MainActivity.kt'), re.S).group(1)
        named = set(re.findall(r'"([a-z-]+)" to "', body))
        # lowmap and process are info lines the screen does not list
        self.assertEqual(emitted - named - {'lowmap', 'process'}, set())

    def test_preflight32_exit_codes_match_the_app(self):
        # the 32-bit start check (2026-12-02): its refusal exits are 100 + the index of its code= name in Checks.kt NAMES
        c = open(PREFLIGHT32).read()
        codes = dict((k, int(v)) for k, v in re.findall(r'R_([A-Z_]+) = (\d+)', c))
        names = re.findall(r'"([a-z-]+)"', re.search(r'val NAMES = arrayOf\((.*?)\)', kt('Checks.kt'), re.S).group(1))
        used = re.findall(r'fail\(\d+, "[a-z-]+", R_([A-Z_]+), "([a-z-]+)"', c)
        self.assertTrue(used)
        for r, name in used:
            self.assertEqual(names[codes[r]], name, (r, name))

    def test_32bit_phone_runs_its_own_start_check(self):
        # bug 2026-12-02: a 32-bit-only phone skipped the start check (no 32-bit one existed) and the preflight was
        # always the a64 program, which such a phone cannot run
        p = kt('Phone.kt')
        self.assertIn('if (DeviceFacts.only32()) Engine.NATIVE32 else Engine.XLAT64', p)
        self.assertNotIn('preflightPassed = true; refresh(); return', kt('MainActivity.kt'))
        h = open(os.path.join(ROOT, 'src/hosted/rt/hrt.c')).read()
        self.assertIn('"--preflight"', h)
        self.assertIn('hrt_preflight32(envp)', h)

    def test_translate_box_always_shown(self):
        # owner 2026-12-02: the arm64 translator checkbox stays on screen, disabled where only one engine runs
        m = kt('MainActivity.kt')
        self.assertNotIn('translateBox.visibility', m)
        self.assertIn('translateBox.isEnabled = nativeHere && ef.has64', m)

    def test_android10_no_api30_calls(self):
        # bug 2026-12-03: WindowInsets.getInsets(WindowInsets.Type...) (API 30) in the details' insets listener crashed the
        # app on Android 10 (Realme 5i) before its first frame; now guarded, and lint's NewApi fails the release build
        m = kt('MainActivity.kt')
        i = m.index('ins.getInsets(WindowInsets.Type')
        self.assertIn('Build.VERSION.SDK_INT >= 30', m[i - 200:i])
        g = open(os.path.join(APP, 'build.gradle.kts')).read()
        self.assertIn('fatal += "NewApi"', g)

    def test_same_probe_sample(self):
        import android_probe_test
        k = re.search(r'private val sample = """(.*?)"""', open(os.path.join(APP, 'src/test/java/org/qembian/hosted/ProbeTest.kt')).read(), re.S).group(1)
        self.assertEqual([x.strip() for x in k.strip().splitlines()], android_probe_test.SAMPLE)


PREFLIGHT32 = os.path.join(ROOT, 'src/hosted/rt/arm/preflight32.c')
APKS = sorted(glob.glob(os.path.join(APP, 'build', 'outputs', 'apk', '*', '*.apk')))


@unittest.skipUnless(APKS and os.path.exists(KN), 'no APK built (cd android-hosted && ./gradlew assembleRelease)')
class Apk(unittest.TestCase):
    def test_phone_program_unchanged(self):
        for apk in APKS:
            with zipfile.ZipFile(apk) as z:
                lib = z.read('lib/arm64-v8a/libsymbian.so')
            if lib != open(KN, 'rb').read():
                self.skipTest('%s was built from another kn_efile (rebuild the APK)' % os.path.basename(apk))
            self.assertEqual(lib[-16:-8], b'NUIMAGE1')

    def test_native32_program(self):
        # the 32-bit kn_efile (native ARM32 engine) in the arm64 lib dir: Android extracts only the app's ABI dir
        if not os.path.exists(KN32):
            self.skipTest('no 32-bit kn_efile built')
        for apk in APKS:
            with zipfile.ZipFile(apk) as z:
                if 'lib/arm64-v8a/libsymbian32.so' not in z.namelist():
                    self.skipTest('%s has no libsymbian32.so' % os.path.basename(apk))
                lib = z.read('lib/arm64-v8a/libsymbian32.so')
            self.assertEqual(lib[:5], b'\x7fELF\x01')		# ELF32, never stripped
            self.assertEqual(int.from_bytes(lib[18:20], 'little'), 40)	# EM_ARM
            if lib != open(KN32, 'rb').read():
                self.skipTest('%s was built from another 32-bit kn_efile' % os.path.basename(apk))

    def test_abis(self):
        # one APK for Android 10+ (2026-12-02): arm64-v8a carries the translator's program and the 32-bit one,
        # armeabi-v7a (32-bit-only phones) the 32-bit one only; both have the GL server and the JNI part
        for apk in APKS:
            with zipfile.ZipFile(apk) as z:
                libs = {n for n in z.namelist() if n.startswith('lib/')}
            if 'lib/armeabi-v7a/libhostedgl.so' not in libs:
                self.skipTest('%s is from before the multi-ABI build' % os.path.basename(apk))
            self.assertEqual({n.split('/')[1] for n in libs}, {'arm64-v8a', 'armeabi-v7a'})
            for n in ('libhostedgl.so', 'libhostedjni.so', 'libsymbian32.so'):
                self.assertIn('lib/armeabi-v7a/' + n, libs)
                self.assertIn('lib/arm64-v8a/' + n, libs)
            self.assertIn('lib/arm64-v8a/libsymbian.so', libs)
            self.assertNotIn('lib/armeabi-v7a/libsymbian.so', libs)

    def test_portrait_only(self):
        # a friend's phone 2026-12-02: the 808 screen turned; the app's own screen never rotates
        self.assertIn('android:screenOrientation="portrait"',
                      open(os.path.join(APP, 'src/main/AndroidManifest.xml')).read())

    def test_app_rom_has_camera_plugin(self):
        # the stock camera stack dies without hardware and leaves the window server in landscape
        # (docs/hostbridge/sensors.md "landscape stuck"): the app's packs are the camera-hostbridge variant
        for f in ('tools/hosted/android/m1.sh', 'tools/hosted/android/bundle_apk.sh'):
            self.assertIn('--variant camera-hostbridge', open(os.path.join(ROOT, f)).read(), f)

    def test_manifest(self):
        aapt = sorted(glob.glob(os.path.join(SDK, 'build-tools', '*', 'aapt2')))
        if not aapt:
            self.skipTest('no aapt2')
        newest = max(int(p.rsplit('-', 1)[1]) for p in glob.glob(os.path.join(SDK, 'platforms', 'android-*'))
                     if p.rsplit('-', 1)[1].isdigit())
        for apk in APKS:
            x = subprocess.run([aapt[-1], 'dump', 'xmltree', '--file', 'AndroidManifest.xml', apk], capture_output=True,
                               text=True, check=True).stdout
            self.assertRegex(x, r'extractNativeLibs\(0x010104ea\)=true')
            self.assertRegex(x, r'targetSdkVersion\(0x01010270\)=%d\b' % newest)
            self.assertIn('foregroundServiceType', x)
            if 'release' in apk:
                self.assertNotRegex(x, r'debuggable\(0x0101000f\)=true')


if __name__ == '__main__':
    unittest.main()

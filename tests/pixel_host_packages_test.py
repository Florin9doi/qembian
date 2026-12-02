#!/usr/bin/env python3
"""tools/hosted/pixel/host-packages.sh: the Linux packages the bundle's services need on the phone.
Bug camera-pkgs-never-installed (Pixel 2026-12-01): the camera's packages (libcamera's cam, GStreamer with libcamerasrc)
were only in install.sh, which deploy.sh never runs; the Pixel had none of them, the camera service found no camera
("missing cam (libcamera-tools), gst-inspect-1.0 ...") and the 808's camera app showed its error screen. Now deploy.sh
runs host-packages.sh on every deploy (apk only when something is missing).
  python3 tests/pixel_host_packages_test.py"""
import os, subprocess, sys, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PIX = os.path.join(ROOT, 'tools/hosted/pixel')
sys.path.insert(0, os.path.join(ROOT, 'tools/hostbridge/services'))

STUB_APK = """#!/bin/sh
echo "apk $*" >> "$LOG"
if [ "$1" = info ]; then
    case " $HAVE " in *" $3 "*) exit 0;; esac
    exit 1
fi
[ "$1" = add ] && [ -n "$FAIL_ADD" ] && exit 1
exit 0
"""


def run(have='', **env):
    with tempfile.TemporaryDirectory() as t:
        open(os.path.join(t, 'apk'), 'w').write(STUB_APK)
        os.chmod(os.path.join(t, 'apk'), 0o755)
        log = os.path.join(t, 'log')
        open(log, 'w').close()
        r = subprocess.run(['sh', os.path.join(PIX, 'host-packages.sh')], capture_output=True, text=True,
                           env=dict(os.environ, PATH=t + ':' + os.environ['PATH'], LOG=log, HAVE=have, **env))
        return r, open(log).read().splitlines()


def camera_apk():
    src = open(os.path.join(PIX, 'host-packages.sh')).read()
    line = next(l for l in src.splitlines() if l.startswith('CAMERA_APK='))
    return line.split('=', 1)[1].strip('"').split()


class HostPackages(unittest.TestCase):
    def test_camera_pkgs_never_installed_missing_ones_are_added(self):
        r, log = run(have='py3-pillow gst-plugins-base')
        self.assertEqual(r.returncode, 0, r.stderr)
        adds = [l for l in log if l.startswith('apk add')]
        self.assertEqual(adds, ['apk add libcamera-tools libcamera-gstreamer gstreamer-tools'])

    def test_all_present_no_apk_add(self):
        r, log = run(have=' '.join(camera_apk()))
        self.assertFalse([l for l in log if l.startswith('apk add')])
        self.assertIn('all present', r.stdout)

    def test_apk_failure_is_not_fatal(self):
        r, log = run(FAIL_ADD='1')
        self.assertEqual(r.returncode, 0)
        self.assertIn('not installed', r.stdout)

    def test_camera_pkgs_0_skips(self):
        r, log = run(CAMERA_PKGS='0')
        self.assertFalse([l for l in log if l.startswith('apk add')])

    def test_list_covers_the_camera_service(self):
        import camera
        want = set(camera.LIBCAMERA_TOOLS.values()) | set(camera.LIBCAMERA_ELEMENTS.values()) - {'gstreamer'}
        self.assertLessEqual(want, set(camera_apk()), 'camera.py names a package host-packages.sh does not install')

    def test_deploy_and_install_run_it(self):
        dep = open(os.path.join(PIX, 'deploy.sh')).read()
        i = dep.find('tools/hosted/pixel/host-packages.sh')
        self.assertGreater(i, dep.find('ln -sfn $DEST /opt/qembian/current'), 'after the sync (the new script)')
        self.assertLess(i, dep.find('say "restart the phone"'), 'before the restart (the daemon probes at start)')
        self.assertIn('host-packages.sh', open(os.path.join(PIX, 'install.sh')).read())


if __name__ == '__main__':
    unittest.main()

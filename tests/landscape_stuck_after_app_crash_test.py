#!/usr/bin/env python3
"""Regression test for bug landscape-stuck-after-app-crash (2026-12-01): on the Pixel the owner opened Camera, the
original camera stack found no hardware (camservercore Killed -19) and cameraapp died with KERN-EXEC 3 about 0.7 s
after its start; the 808 then stayed landscape for good. cameraapp sets the window server's screen mode 1 itself
(CWsScreenDevice::SetScreenMode at cameraapp+0x6147) and registers its orientation with akncapserver only later; a
death in between leaves mode 1 set while akncapserver still believes mode 0, so upright sensor data change nothing
(docs/hostbridge/sensors.md "Bug 2026-12-01"). The crash was ours: the fix is our camera plug-in in the Pixel's ROM,
which answers with fallback sizes when the host has no camera or no daemon, so the app shows its error screen and
leaves the screen mode through its normal path.

What is checked here (the QEMU evidence is in build/evidence/landscape-stuck/):
- the ROM the Pixel runs (platform/hosts/google-sargo.toml [bundle] rom_variant) brings our cameraplugin.dll in;
- with no camera on the host and no daemon our plug-in still reports still sizes (the empty quality list was the
  crash), and reports camera 0;
- the stuck-state recipe in sensors.md (right-up then normal) stays documented with the sydb command that does it.

  python3 tests/landscape_stuck_after_app_crash_test.py
"""
import os
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MODEL = os.path.join(ROOT, 'models', 'nokia-808-rm807', 'model.toml')
HOST = os.path.join(ROOT, 'platform', 'hosts', 'google-sargo.toml')
HBCAM_INC = os.path.join(ROOT, 'src', 'adaptation', 'hbcamera', 'inc')
HACK = 'H-camera-hostbridge'

FALLBACK = r'''
#include <stdio.h>
#include <string.h>
#include "hbcameramap.h"
using namespace HbCamera;
int main() {
    TInfo info; memset(&info, 0, sizeof info);
    FallbackInfo(info);
    printf("%d %d %d %d %d\n", info.iStill, info.iStill ? info.iStillSize[0].iW : 0, info.iVf,
           ReportedCameras(-18, 0), ReportedCameras(-1, 0));
    return 0;
}
'''


class LandscapeStuckAfterAppCrash(unittest.TestCase):
    def setUp(self):
        self.model = tomllib.load(open(MODEL, 'rb'))

    def pixel_variant(self):
        host = tomllib.load(open(HOST, 'rb'))
        name = host.get('bundle', {}).get('rom_variant')
        self.assertTrue(name, 'the Pixel host profile names its ROM variant')
        return self.model['rom']['variants'][name]

    def test_pixel_rom_has_our_camera_plugin(self):
        """the Pixel's ROM variant restores H-camera-hostbridge, which shadows cameraplugin.dll in ROFS3"""
        self.assertIn(HACK, self.pixel_variant().get('restore_patches', []))
        self.assertNotIn(HACK, self.pixel_variant().get('omit_patches', []))
        adds = [r for r in self.model['rom'].get('rofs_add', []) if r.get('hack') == HACK]
        self.assertIn('sys/bin/cameraplugin.dll', [r['path'].lower() for r in adds])

    def test_no_host_camera_still_has_sizes(self):
        """no camera / no daemon: still sizes and camera 0 all the same (an empty list was cameraapp's KERN-EXEC 3)"""
        cxx = shutil.which('c++')
        if not cxx:
            self.skipTest('no host C++ compiler')
        with tempfile.TemporaryDirectory() as t:
            src, exe = os.path.join(t, 'f.cpp'), os.path.join(t, 'f')
            open(src, 'w').write(FALLBACK)
            subprocess.run([cxx, '-Wall', '-I', HBCAM_INC, src, '-o', exe], check=True)
            still, w, vf, cams_down, cams_none = map(int, subprocess.run([exe], capture_output=True, text=True,
                                                                         check=True).stdout.split())
        self.assertGreater(still, 0)
        self.assertGreater(w, 0)
        self.assertGreater(vf, 0)
        self.assertGreaterEqual(cams_down, 1)
        self.assertGreaterEqual(cams_none, 1)

    def test_recovery_recipe_documented(self):
        """sensors.md keeps the cause and the way out of the stuck state (right-up, then normal)"""
        doc = open(os.path.join(ROOT, 'docs', 'hostbridge', 'sensors.md')).read()
        self.assertIn('landscape-stuck-after-app-crash', doc)
        self.assertIn('SetScreenMode(1)', doc)
        self.assertIn('sensors set orientation right-up', doc)


if __name__ == '__main__':
    unittest.main()

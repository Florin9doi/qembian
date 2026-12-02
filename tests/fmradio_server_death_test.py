#!/usr/bin/env python3
"""Regression test for bug fmradio-server-death (2026-12-01): on every 808 boot radioadaptationserver.exe (the FM radio
server) died KERN-EXEC 3 at ~8.5 s. !AudioServer's fmradioaudiocontrol.dll started it [V: sydb catch on
RProcess::Create, caller fmradioaudiocontrol.dll+0x348, the only launch at boot]; its radio HAL found no Bluetooth
HCI, reported -2 to the launcher and faulted in the HAL destructor. There is no FM radio on our boards or the Pixel,
so H-fmradio-none now also leaves the server out of the core ROM directory ([rom] omit_files, romcompose --omit):
RProcess::Create fails KErrNotFound and the patched fmradioaudiocontrol keeps its unconnected session.

What is checked here:
- the 808 profile omits Sys/Bin/radioadaptationserver.exe under H-fmradio-none, in the default ROM and in the ROM the
  Pixel runs (platform/hosts/google-sargo.toml [bundle] rom_variant): neither leaves the hack out;
- the fmradioaudiocontrol patches the omission relies on (connect failure not fatal, sends -> KErrNotSupported)
  stay in the same hack;
- device.py passes the omission to romcompose and romcompose refuses a path the ROM lacks;
- when the images are built: the firmware's core has the server, our default and Pixel images do not.

  python3 tests/fmradio_server_death_test.py
"""
import os
import sys
import tomllib
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import device  # noqa: E402

DEV = 'nokia-808-rm807'
PATH = 'Sys/Bin/radioadaptationserver.exe'
HACK = 'H-fmradio-none'


def pixel_variant():
    with open(os.path.join(ROOT, 'platform', 'hosts', 'google-sargo.toml'), 'rb') as f:
        return tomllib.load(f)['bundle']['rom_variant']


class FmRadioServerOmitted(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.prof = device.load(DEV)

    def test_profile_omits_the_server_under_the_hack(self):
        om = device.get(self.prof, 'rom.omit_files', [])
        self.assertIn({'path': PATH, 'hack': HACK}, om)

    def test_default_and_pixel_roms_keep_the_hack(self):
        self.assertNotIn(HACK, device.rom_omit(self.prof))
        self.assertNotIn(HACK, device.rom_omit(self.prof, pixel_variant()))

    def test_audio_control_patches_in_the_same_hack(self):
        src = open(os.path.join(ROOT, 'models', DEV, 'code-patches.txt')).read()
        lines = [l for l in src.splitlines() if l.startswith('fmradioaudiocontrol.dll+') and '[%s]' % HACK in l]
        self.assertEqual(sorted(l.split()[0] for l in lines),
                         ['fmradioaudiocontrol.dll+0x126', 'fmradioaudiocontrol.dll+0x422', 'fmradioaudiocontrol.dll+0x426'])

    def test_device_py_and_romcompose_carry_the_omission(self):
        dsrc = open(os.path.join(ROOT, 'tools', 'device.py')).read()
        self.assertIn("rom.omit_files", dsrc)
        self.assertIn("'--omit'", dsrc)
        rsrc = open(os.path.join(ROOT, 'tools', 'romcompose.py')).read()
        self.assertIn("no such file in the ROM directory", rsrc)   # a typo in the profile is an error, not a no-op

    def test_built_images(self):
        import romcompose
        ps = device.paths(self.prof)
        d = ps['dir']
        core = ps.get('core_flat') or os.path.join(d, 'core-flat.img')
        if not os.path.exists(core):
            self.skipTest('firmware not extracted')
        names = lambda p: {f['path'].lower() for f in romcompose.load(p)[2]}
        self.assertIn(PATH.lower(), names(core))   # else the omission is stale: the firmware has no such server
        model = os.path.getmtime(os.path.join(ROOT, 'models', DEV, 'model.toml'))
        checked = 0
        for img in ('hybrid.img', 'hybrid-%s.img' % pixel_variant()):
            p = os.path.join(d, img)
            if os.path.exists(p) and os.path.getmtime(p) >= model:
                self.assertNotIn(PATH.lower(), names(p), img)
                checked += 1
        if not checked:
            self.skipTest('no image built since the profile changed')


if __name__ == '__main__':
    unittest.main()

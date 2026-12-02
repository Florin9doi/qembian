#!/usr/bin/env python3
"""The 808's lightldd stand-in: SALightsService "LightDrv" request decoding (src/standins/lightldd/salights.h), on the
host, and the light device's numbers kept equal in its three homes (QEMU/hosted header, stand-in, hosted model).

Before 2026-11-29 the stand-in completed every request and drove nothing (H-lightdrv): the 808's brightness never
changed and the screen never went off. The request blocks below are the 808's own (QEMU session 2026-11-29,
docs/research/808-salights-lightdrv.md): target 13 is the display, Settings > Display > Brightness sends 6/12/20,
the backlight time-out dims with 5/10 and switches off with LightOff.
  python3 tests/lightldd_salights_test.py"""
import os, re, subprocess, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SA = os.path.join(ROOT, 'src/standins/lightldd')
HDR = os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_light.h')

DRIVER = r'''
#include <stdio.h>
#include <stdlib.h>
#include "salights.h"
/* argv: display full req target w0 w1 w2 w3 -> "ok name target level blink" or "no target" */
int main(int argc, char** argv) {
    SaLights::TConfig c = { atoi(argv[1]), atoi(argv[2]) };
    unsigned w[4] = { (unsigned)strtoul(argv[5], 0, 16), (unsigned)strtoul(argv[6], 0, 16),
                      (unsigned)strtoul(argv[7], 0, 16), (unsigned)strtoul(argv[8], 0, 16) };
    SaLights::TLightOp op;
    bool ok = SaLights::Decode(atoi(argv[3]), (unsigned)strtoul(argv[4], 0, 0), w, c, op);
    if (ok) printf("ok %s %d %d %d %d\n", op.iName, op.iTarget, op.iLevel, op.iBlink, SaLights::ArgBytes(atoi(argv[3])));
    else printf("no %d\n", op.iTarget);
    return 0;
}
'''


class SaLightsDecode(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        src = os.path.join(cls.tmp, 'd.cpp')
        open(src, 'w').write(DRIVER)
        cls.exe = os.path.join(cls.tmp, 'd')
        subprocess.run(['g++', '-Wall', '-Werror', '-I', SA, src, '-o', cls.exe], check=True)

    def dec(self, req, target, words=(0, 0, 0, 0), display=13, full=20):
        args = [self.exe, str(display), str(full), str(req), str(target)] + ['%x' % w for w in words]
        return subprocess.run(args, capture_output=True, text=True, check=True).stdout.split()

    def test_light_on_settings_values_808(self):
        # Settings > Display > Brightness: minimum 6, default 12, maximum 20 (w1 alternates 1/0, w2 = w3 = 1)
        self.assertEqual(self.dec(8, 13, (0x14, 1, 1, 1)), ['ok', 'on', '0', '255', '0', '16'])
        self.assertEqual(self.dec(8, 13, (0x0c, 0, 1, 1)), ['ok', 'on', '0', '153', '0', '16'])
        self.assertEqual(self.dec(8, 13, (0x06, 1, 1, 1)), ['ok', 'on', '0', '77', '0', '16'])

    def test_light_on_dim_values_808(self):
        # the backlight time-out dims with 10 then 5 before LightOff
        self.assertEqual(self.dec(8, 13, (0x0a, 0, 0, 0))[3], '128')
        self.assertEqual(self.dec(8, 13, (0x05, 0, 0, 0))[3], '64')

    def test_light_on_reads_only_the_low_byte(self):
        self.assertEqual(self.dec(8, 13, (0xffffff0c, 0, 0, 0))[3], '153')

    def test_light_on_above_full_clamps_and_zero_is_off(self):
        self.assertEqual(self.dec(8, 13, (100, 0, 0, 0))[3], '255')
        self.assertEqual(self.dec(8, 13, (0, 0, 0, 0))[3], '0')

    def test_small_value_never_rounds_to_dark(self):
        self.assertEqual(self.dec(8, 13, (1, 0, 0, 0), full=255)[3], '1')

    def test_light_off(self):
        # the time-out's LightOff block: w0 = 1, else zeros
        self.assertEqual(self.dec(9, 13, (1, 0, 0, 0)), ['ok', 'off', '0', '0', '0', '8'])

    def test_blink_level_from_byte_8(self):
        self.assertEqual(self.dec(10, 13, (500, 500, 0x14, 0)), ['ok', 'blink', '0', '255', '1', '12'])

    def test_set_intensity_logged_not_applied(self):
        # SetIntensity 50 once at start-up, before any LightOn: not the panel's level
        self.assertEqual(self.dec(1, 13, (0x32, 0, 0, 0)), ['ok', 'intensity', '0', '-1', '0', '16'])

    def test_als_matrix_leaves_level(self):
        self.assertEqual(self.dec(3, 13)[3], '-1')

    def test_unknown_request_and_bad_target(self):
        self.assertEqual(self.dec(2, 13)[0], 'no')
        self.assertEqual(self.dec(8, 14, (12, 0, 0, 0)), ['no', '14'])
        self.assertEqual(self.dec(8, 0xffffffff, (12, 0, 0, 0))[0], 'no')

    def test_display_and_device_target_0_trade_places(self):
        self.assertEqual(self.dec(8, 0, (12, 0, 0, 0))[2], '13')
        self.assertEqual(self.dec(8, 5, (12, 0, 0, 0))[2], '5')

    def test_without_profile_config_ids_are_device_targets_and_percent(self):
        r = self.dec(8, 13, (50, 0, 0, 0), display=-1, full=100)
        self.assertEqual(r[2:4], ['13', '128'])
        self.assertEqual(self.dec(8, 13, (50, 0, 0, 0), display=0, full=0)[2:4], ['13', '128'])


class LightDeviceNumbers(unittest.TestCase):
    def test_stand_in_matches_the_device_header(self):
        h = open(HDR).read()
        s = open(os.path.join(SA, 'lightldd.cpp')).read()
        hid = re.search(r'SYBORG_ID_LIGHT\s+(0x[0-9a-f]+)', h).group(1)
        self.assertIn('KLightId = %s' % hid, s)
        self.assertIn('#define SYBORG_LIGHT_PHYS      0xc001d800u', h)
        self.assertIn('KHwBaseSensor + 0x800', s)
        for name, reg in (('ELightRPower', 'SYBORG_LIGHT_R_POWER'), ('ELightRLevel', 'SYBORG_LIGHT_R_LEVEL'),
                          ('ELightRId', 'SYBORG_LIGHT_R_ID')):
            hv = re.search(reg + r'\s*=\s*(\d+)', h).group(1)
            self.assertRegex(s, name + r'\s*=\s*' + hv + r'\b')
        self.assertIn('KLightTargets = %s' % re.search(r'SYBORG_LIGHT_TARGETS\s+(\d+)', h).group(1), s)
        self.assertIn('KLevelMax = %s' % re.search(r'SYBORG_LIGHT_MAX\s+(\d+)', h).group(1),
                      open(os.path.join(SA, 'salights.h')).read())

    def test_qemu_sensor_leaves_the_upper_half(self):
        sensor = open(os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_sensor.c')).read()
        self.assertIn('"syborg-sensor", 0x800)', sensor)
        board = open(os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg.c')).read()
        self.assertIn('sysbus_mmio_map(SYS_BUS_DEVICE(light), 0, SYBORG_LIGHT_PHYS)', board)

    def test_hosted_model_at_the_same_address(self):
        hl = open(os.path.join(ROOT, 'src/hosted/variant/hlight.cpp')).read()
        self.assertIn('0xC6000000u + (SYBORG_LIGHT_PHYS - 0xC0000000u)', hl)

    def test_808_profile_declares_the_protocol(self):
        m = open(os.path.join(ROOT, 'models/nokia-808-rm807/model.toml')).read()
        self.assertIn('config = { api = "sa", display = 13, full = 20 }', m)


if __name__ == '__main__':
    unittest.main()

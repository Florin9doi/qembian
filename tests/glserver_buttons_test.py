#!/usr/bin/env python3
"""The Linux phone's buttons -> the hosted phone's keys (registry task pixel-keys-lock, 2026-11-30):
platform/hosts/<id>.toml [[buttons]] -> tools/hosted/host_buttons.py -> the GL server's --buttons file, and
src/hosted/glserver/buttons.h (built and run as tests/glserver_buttons_test.c with the 808's keys file).
Regression power_hold_is_never_a_held_power_key: a held Pixel power button kept the 808's power key down, and the
808 switches off when that key stays down ~1.5 s."""
import importlib.util, os, subprocess, sys, tempfile, unittest
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools/hosted'))
import host_buttons as HB
spec = importlib.util.spec_from_file_location('device_bundle', os.path.join(ROOT, 'tools/hosted/device-bundle.py'))
DB = importlib.util.module_from_spec(spec); spec.loader.exec_module(DB)

N808 = 'nokia-808-rm807'


def profile(*buttons):
    return {'host': {'id': 't'}, 'buttons': list(buttons)}


class HostButtons(unittest.TestCase):
    def test_sargo_buttons_by_evdev_name(self):
        # [verified] build/pixel/pixel-probe-report.txt: pwrkey KEY_POWER, resin Vol-, gpio-keys Vol+
        lines = HB.buttons_txt('google-sargo', N808).splitlines()
        self.assertEqual(sorted(lines), sorted(['116 power pm8941_pwrkey', '115 volup gpio-keys',
                                                '114 voldown pm8941_resin']))
        for l in lines:
            self.assertNotIn('/dev/input', l)          # names, never event paths (they change between boots)

    def test_headset_jack_not_grabbed(self):
        self.assertNotIn('Headset', HB.buttons_txt('google-sargo', N808))

    def test_no_host_no_buttons(self):
        self.assertEqual(HB.buttons_txt(None, N808), '')

    def test_n95_has_no_lock_key_but_power_role_is_accepted(self):
        self.assertIn('116 power pm8941_pwrkey', HB.buttons_txt('google-sargo', 'nokia-n95-8gb-rm320'))

    def test_key_the_device_lacks_is_refused(self):
        with mock.patch.object(HB, 'host_profile', return_value=profile(
                {'device': 'gpio-keys', 'code': 'KEY_VOLUMEUP', 'key': 'zoom'})):
            with self.assertRaises(SystemExit) as c:
                HB.buttons_txt('t', N808)
            self.assertIn('zoom', str(c.exception))

    def test_power_role_needs_power_key(self):
        with mock.patch.object(HB, 'host_profile', return_value=profile(
                {'device': 'pwr', 'code': 'KEY_POWER', 'key': 'power'})):
            with self.assertRaises(SystemExit):
                HB.buttons_txt('t', names={'volup', 'lock'})

    def test_unknown_code_name_refused(self):
        with mock.patch.object(HB, 'host_profile', return_value=profile(
                {'device': 'x', 'code': 'KEY_NOPE', 'key': 'volup'})):
            with self.assertRaises(SystemExit):
                HB.buttons_txt('t', names={'volup'})

    def test_numeric_code_and_name_with_spaces(self):
        with mock.patch.object(HB, 'host_profile', return_value=profile(
                {'device': 'Some Device With Spaces', 'code': 212, 'key': 'camera'})):
            self.assertEqual(HB.buttons_txt('t', N808), '212 camera Some Device With Spaces\n')

    def test_same_button_twice_refused(self):
        b = {'device': 'gpio-keys', 'code': 'KEY_VOLUMEUP', 'key': 'volup'}
        with mock.patch.object(HB, 'host_profile', return_value=profile(b, dict(b, key='voldown'))):
            with self.assertRaises(SystemExit):
                HB.buttons_txt('t', names={'volup', 'voldown'})

    def test_missing_device_refused(self):
        with mock.patch.object(HB, 'host_profile', return_value=profile({'code': 'KEY_POWER', 'key': 'power'})):
            with self.assertRaises(SystemExit):
                HB.buttons_txt('t', names={'power'})

    def test_run_sh_passes_buttons_in_kms_mode(self):
        self.assertIn('--buttons "$B/gl/buttons.txt"', DB.RUN_SH)


class ButtonsH(unittest.TestCase):
    def test_buttons_state_machine(self):
        d = tempfile.mkdtemp()
        keys, buttons, exe = (os.path.join(d, n) for n in ('keys.txt', 'buttons.txt', 't'))
        with open(keys, 'w') as f:
            f.write(DB.keys_txt(N808))
        with open(buttons, 'w') as f:
            f.write('# comment\n' + HB.buttons_txt('google-sargo', N808) + '212 camera Some Device With Spaces\n'
                    '115 nosuchkey gpio-keys\n')                       # reported and skipped
        r = subprocess.run(['cc', '-O1', '-g', '-Wall', '-o', exe, os.path.join(ROOT, 'tests/glserver_buttons_test.c')],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        r = subprocess.run([exe, keys, buttons], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('nosuchkey', r.stderr)


if __name__ == '__main__':
    unittest.main()

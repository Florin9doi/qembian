#!/usr/bin/env python3
"""Host profiles (platform/hosts/*.toml) -> HOST_* env of the hosted kernel (tests/hosted_host_profile_test.py).
docs/hosted-eka2/phone-services.md: Linux device paths come from the host profile, never from code."""
import glob, importlib.util, os, sys, tomllib, unittest
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
spec = importlib.util.spec_from_file_location('device_bundle', os.path.join(ROOT, 'tools/hosted/device-bundle.py'))
DB = importlib.util.module_from_spec(spec); spec.loader.exec_module(DB)


class HostProfileTest(unittest.TestCase):
    def test_sargo_env(self):
        env = DB.host_env('google-sargo')
        self.assertIn('HOST_BACKLIGHT=/sys/class/backlight/ae94000.dsi.0', env)
        self.assertIn('HOST_HAPTICS=drv2624:haptics', env)
        self.assertNotIn('HOST_MODEL', env)            # prose, not a device

    def test_no_host_no_env(self):
        self.assertEqual(DB.host_env(None), '')

    def test_unknown_host_refused(self):
        with self.assertRaises(SystemExit):
            DB.host_env('no-such-phone')

    def test_every_host_profile_has_id_and_quotes_safely(self):
        for p in glob.glob(os.path.join(ROOT, 'platform', 'hosts', '*.toml')):
            h = tomllib.load(open(p, 'rb'))['host']
            self.assertEqual(h['id'], os.path.basename(p)[:-5])
            env = DB.host_env(h['id'])
            self.assertNotIn('\n', env)

    def test_run_sh_carries_the_host_env(self):
        self.assertIn('@HOSTENV@', DB.RUN_SH)


if __name__ == '__main__':
    unittest.main()

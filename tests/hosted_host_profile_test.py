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



sys.path.insert(0, os.path.join(ROOT, 'tools', 'hosted'))
import host_panel  # noqa: E402


class HostPanelTest(unittest.TestCase):
    """[host] panel / idle_brightness (2026-12-01, the 808's idle clock on OLED hosts: docs/research/808-idle-screen.md)"""
    def with_profile(self, host):
        old = host_panel.host_profile
        host_panel.host_profile = lambda _h: {'host': host}
        self.addCleanup(setattr, host_panel, 'host_profile', old)

    def test_sargo_is_oled(self):
        c = host_panel.panel_config('google-sargo')
        self.assertEqual((c['panel'], c['idle_brightness']), ('oled', 5))
        self.assertEqual(host_panel.glserver_args('google-sargo'),
                         ['--panel', 'oled', '--idle-brightness', '5', '--backlight', '/sys/class/backlight/ae94000.dsi.0'])
        self.assertIn('HOST_PANEL=oled', DB.host_env('google-sargo'))     # the light service reads it too

    def test_defaults_lcd_5(self):
        self.assertEqual(host_panel.glserver_args(None), ['--panel', 'lcd', '--idle-brightness', '5'])
        self.with_profile({'id': 'x'})
        c = host_panel.panel_config('x')
        self.assertEqual((c['panel'], c['idle_brightness'], c['backlight']), ('lcd', 5, None))

    def test_unknown_panel_refused(self):
        self.with_profile({'panel': 'amoled'})
        with self.assertRaises(SystemExit):
            host_panel.panel_config('x')

    def test_bad_idle_brightness_refused(self):
        for v in (0, 101, '5', 2.5, True):
            self.with_profile({'panel': 'oled', 'idle_brightness': v})
            with self.assertRaises(SystemExit, msg=repr(v)):
                host_panel.panel_config('x')

    def test_every_host_profile_panel_valid(self):
        for p in glob.glob(os.path.join(ROOT, 'platform', 'hosts', '*.toml')):
            host_panel.panel_config(os.path.basename(p)[:-5])

    def test_run_sh_gives_the_panel_to_the_kms_server(self):
        self.assertIn('${KMS:+@PANELARGS@}', DB.RUN_SH)


if __name__ == '__main__':
    unittest.main()

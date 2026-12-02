#!/usr/bin/env python3
"""One host source for the hosted phone's identity (tasks pixel-identity-source, pixel-radio-addresses):
tools/hosted/host_identity.py (ModemManager / sysfs / BT tools -> HOST_IMEI HOST_IMSI HOST_WLAN_MAC HOST_BT_ADDR),
run.sh calling it (tools/hosted/device-bundle.py), the host profile naming the interfaces, and hmodem.cpp's
HostIdentityConfig putting the values first in the fake core's board config (compiled here from the source with
stubs). The core's replies to those keys: tests/modem_unit_test.py ModemCoreReplies.

  python3 tests/host_identity_test.py
"""
import importlib.util
import os
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'hosted'))
import host_identity as HI  # noqa: E402
spec = importlib.util.spec_from_file_location('device_bundle', os.path.join(ROOT, 'tools/hosted/device-bundle.py'))
DB = importlib.util.module_from_spec(spec); spec.loader.exec_module(DB)

MM_MODEM = '''modem.dbus-path                                 : /org/freedesktop/ModemManager1/Modem/0
modem.generic.sim                               : /org/freedesktop/ModemManager1/SIM/0
modem.generic.equipment-identifier              : 358240051111110
modem.3gpp.imei                                 : 358240051111110
'''
MM_SIM = '''sim.dbus-path                  : /org/freedesktop/ModemManager1/SIM/0
sim.properties.imsi            : 244051234567890
'''


def fake_run(table):
    def run(argv):
        return table.get(' '.join(argv), '')
    return run


def fake_read(files):
    return lambda p: files.get(p, '')


class Sources(unittest.TestCase):
    def test_imei_and_imsi_from_modemmanager(self):
        run = fake_run({'mmcli -m any -K': MM_MODEM, 'mmcli -i /org/freedesktop/ModemManager1/SIM/0 -K': MM_SIM})
        self.assertEqual(HI.modem_ids(run), ('358240051111110', '244051234567890'))

    def test_no_modemmanager_gives_nothing(self):
        self.assertEqual(HI.modem_ids(fake_run({})), (None, None))
        self.assertEqual(HI.env_line(HI.identity({}, fake_run({}), fake_read({}))), '')

    def test_equipment_identifier_fallback_and_meid_refused(self):
        run = fake_run({'mmcli -m any -K': 'modem.generic.equipment-identifier : 358240051111110\n'
                                           'modem.generic.sim : --\n'})
        self.assertEqual(HI.modem_ids(run), ('358240051111110', None))
        run = fake_run({'mmcli -m any -K': 'modem.generic.equipment-identifier : A1000012345678\n'})
        self.assertEqual(HI.modem_ids(run), (None, None))      # a CDMA MEID is no IMEI: the profile's stays

    def test_sim_without_imsi(self):
        run = fake_run({'mmcli -m any -K': MM_MODEM, 'mmcli -i /org/freedesktop/ModemManager1/SIM/0 -K':
                        'sim.properties.imsi : --\n'})
        self.assertEqual(HI.modem_ids(run)[1], None)

    def test_addresses_from_the_profile_interfaces(self):
        read = fake_read({'/sys/class/net/wlan0/address': 'AC:37:43:01:02:03\n',
                          '/sys/class/bluetooth/hci0/address': '00:1a:7d:da:71:13\n'})
        ident = HI.identity({'HOST_WLAN_IF': 'wlan0', 'HOST_BT_IF': 'hci0'}, fake_run({}), read)
        self.assertEqual((ident['wlan_mac'], ident['bt_addr']), ('ac:37:43:01:02:03', '00:1a:7d:da:71:13'))
        self.assertEqual(HI.env_line(ident), 'HOST_WLAN_MAC=ac:37:43:01:02:03 HOST_BT_ADDR=00:1a:7d:da:71:13')

    def test_no_interface_named_no_lookup(self):
        read = fake_read({'/sys/class/net/wlan0/address': 'ac:37:43:01:02:03'})
        ident = HI.identity({}, fake_run({}), read)
        self.assertIsNone(ident['wlan_mac'])

    def test_bt_tools_when_sysfs_has_no_address(self):
        self.assertEqual(HI.bt_address('hci0', fake_run({'btmgmt --index 0 info':
                         'hci0:\tPrimary controller\n\taddr 00:1A:7D:DA:71:14 version 8 manufacturer 29\n'}),
                         fake_read({})), '00:1a:7d:da:71:14')
        self.assertEqual(HI.bt_address('hci1', fake_run({'hciconfig hci1':
                         'hci1:\tType: Primary  Bus: UART\n\tBD Address: 00:1A:7D:DA:71:15  ACL MTU: 1024:8\n'}),
                         fake_read({})), '00:1a:7d:da:71:15')
        self.assertEqual(HI.bt_address('hci0', fake_run({'bluetoothctl list': 'Controller 00:1A:7D:DA:71:16 sargo '
                         '[default]\n'}), fake_read({})), '00:1a:7d:da:71:16')
        self.assertIsNone(HI.bt_address('hci1', fake_run({'bluetoothctl list': 'Controller 00:1A:7D:DA:71:16 x\n'}),
                                        fake_read({})))       # bluetoothctl names no index: hci0 only

    def test_zero_or_garbage_address_is_none(self):
        for v in ('00:00:00:00:00:00', '', 'ac:37:43:01:02', 'ac:37:43:01:02:03:04', 'zz:37:43:01:02:03'):
            self.assertIsNone(HI.addr(v), v)
        self.assertIsNone(HI.bt_address('hci0', fake_run({}),
                                        fake_read({'/sys/class/bluetooth/hci0/address': '00:00:00:00:00:00'})))

    def test_missing_tool_is_empty(self):
        self.assertEqual(HI.run_cmd(['/nonexistent/mmcli']), '')


class Plumbing(unittest.TestCase):
    def test_run_sh_adds_the_identity_env(self):
        self.assertIn('tools/hosted/host_identity.py', DB.RUN_SH)
        i, j = DB.RUN_SH.index('host_identity.py'), DB.RUN_SH.index('env -i $ENVV')
        self.assertLess(i, j)                              # before the kernel starts
        self.assertIn('IDENTITY:-1', DB.RUN_SH)

    def test_sargo_names_its_interfaces(self):
        env = DB.host_env('google-sargo')
        self.assertIn('HOST_WLAN_IF=wlan0', env)
        self.assertIn('HOST_BT_IF=hci0', env)

    def test_env_line_is_shell_safe(self):
        line = HI.env_line({'imei': '358240051111110', 'imsi': '244051234567890', 'wlan_mac': 'ac:37:43:01:02:03',
                            'bt_addr': None})
        self.assertRegex(line, r'^(HOST_[A-Z_]+=[0-9a-f:]+ ?)+$')


HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int TInt; typedef unsigned TUint;
#define hgetenv getenv
#define hsnprintf snprintf
static void *sybmodem_host_alloc_zero(size_t n) { return calloc(1, n); }
%s
int main(int argc, char **argv) { puts(HostIdentityConfig(argc > 1 ? argv[1] : NULL)); return 0; }
'''


class HmodemConfig(unittest.TestCase):
    """HostIdentityConfig of src/hosted/variant/hmodem.cpp, compiled as it is"""

    @classmethod
    def setUpClass(cls):
        src = open(os.path.join(ROOT, 'src/hosted/variant/hmodem.cpp')).read()
        m = re.search(r'^static const char\* HostIdentityConfig\(.*?^\t}\n', src, re.M | re.S)
        assert m, 'HostIdentityConfig not found'
        cls.tmp = tempfile.mkdtemp()
        c = os.path.join(cls.tmp, 'h.cpp')
        open(c, 'w').write(HARNESS % m.group(0))
        cls.exe = os.path.join(cls.tmp, 'h')
        subprocess.run(['g++', '-O1', '-Wall', '-o', cls.exe, c], check=True)

    def cfg(self, config, **env):
        e = {k: v for k, v in os.environ.items() if not k.startswith('HOST_')}
        e.update(env)
        return subprocess.run([self.exe] + ([config] if config is not None else []), env=e, capture_output=True,
                              text=True, check=True).stdout.rstrip('\n')

    def test_no_env_keeps_the_profile(self):
        self.assertEqual(self.cfg('modem.imei=490154203237518;x=1'), 'modem.imei=490154203237518;x=1')

    def test_host_values_first(self):
        self.assertEqual(self.cfg('modem.imei=490154203237518', HOST_IMEI='358240051111110', HOST_IMSI='244051234567890',
                                  HOST_WLAN_MAC='ac:37:43:01:02:03', HOST_BT_ADDR='00:1a:7d:da:71:13'),
                         'modem.imei=358240051111110;sim.imsi=244051234567890;modem.wlan_mac=ac:37:43:01:02:03;'
                         'modem.bt_addr=00:1a:7d:da:71:13;modem.imei=490154203237518')

    def test_empty_value_and_no_config(self):
        self.assertEqual(self.cfg(None, HOST_IMEI='', HOST_BT_ADDR='00:1a:7d:da:71:13'), 'modem.bt_addr=00:1a:7d:da:71:13;')


if __name__ == '__main__':
    unittest.main()

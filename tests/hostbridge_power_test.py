#!/usr/bin/env python3
"""The host bridge's `power` service (tools/hostbridge/services/power.py) and the publication rules of our HWRM power
state plug-in (src/adaptation/hbpowerstate/inc/powerrules.h, compiled for the host). Contract:
src/recovered/emadaptation/README.md; docs/hostbridge/power.md.

    python3 tests/hostbridge_power_test.py
"""
import os, shutil, struct, subprocess, sys, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'hostbridge', 'services'))
import power  # noqa: E402

RULES_H = os.path.join(ROOT, 'src', 'adaptation', 'hbpowerstate', 'inc', 'powerrules.h')


def supply(root, battery=None, charger=None):
    """a fake sysfs: {name: text} per directory (None: no directory)"""
    dirs = []
    for sub, attrs in (('battery', battery), ('charger', charger)):
        if attrs is None:
            dirs.append(None)
            continue
        d = os.path.join(root, sub)
        os.makedirs(d, exist_ok=True)
        for k, v in attrs.items():
            with open(os.path.join(d, k), 'w') as f:
                f.write(v)
        dirs.append(d)
    return dirs


class Mapping(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def v(self, battery, charger):
        return power.values(*supply(self.tmp, battery, charger))

    def test_capacity_points_unplugged(self):
        # (capacity) -> (level, battery status): 0 and 5 % empty, 15 % low, 16 % ok, 100 % full bars
        for cap, want in ((0, (1, 2)), (5, (1, 2)), (15, (2, 1)), (16, (2, 0)), (50, (4, 0)), (100, (7, 0))):
            shutil.rmtree(self.tmp); os.makedirs(self.tmp)
            lvl, st, chg = self.v({'capacity': '%d\n' % cap, 'status': 'Discharging\n'}, {'online': '0\n'})
            self.assertEqual((lvl, st), want, cap)
            self.assertEqual(chg, 0)

    def test_charger_plugged_is_not_a_low_battery(self):
        # regression (2026-11-29, H-em-host): a plugged charger made the 808 show "battery low"; on the charger the
        # battery status is ok whatever the capacity
        for cap in (0, 5, 15):
            shutil.rmtree(self.tmp); os.makedirs(self.tmp)
            self.assertEqual(self.v({'capacity': str(cap), 'status': 'Charging'}, {'online': '1'})[1:], (0, 1), cap)

    def test_charging_states(self):
        for status, want in (('Charging', 1), ('Full', 4), ('Not charging', 2), ('Discharging', 2), ('Unknown', 1)):
            shutil.rmtree(self.tmp); os.makedirs(self.tmp)
            self.assertEqual(self.v({'capacity': '80', 'status': status}, {'online': '1'})[2], want, status)

    def test_charger_off_is_not_connected(self):
        for status in ('Discharging', 'Full', 'Not charging'):
            shutil.rmtree(self.tmp); os.makedirs(self.tmp)
            self.assertEqual(self.v({'capacity': '80', 'status': status}, {'online': '0'})[2], 0, status)

    def test_health_not_good_on_charger_is_error(self):
        self.assertEqual(self.v({'capacity': '80', 'status': 'Charging', 'health': 'Overheat'}, {'online': '1'})[2], -1)

    def test_capacity_level_wins_over_thresholds(self):
        self.assertEqual(self.v({'capacity': '40', 'capacity_level': 'Critical'}, {'online': '0'})[1], 2)
        self.assertEqual(self.v({'capacity': '40', 'capacity_level': 'Low'}, {'online': '0'})[1], 1)
        self.assertEqual(self.v({'capacity': '3', 'capacity_level': 'Normal'}, {'online': '0'})[1], 0)

    def test_missing_everything_is_unknown(self):
        self.assertEqual(power.values(None, None), (-1, -1, -1))
        self.assertEqual(power.values(os.path.join(self.tmp, 'nope'), os.path.join(self.tmp, 'nada')), (-1, -1, -1))

    def test_missing_charger_node_uses_battery_status(self):
        self.assertEqual(self.v({'capacity': '50', 'status': 'Charging'}, None), (4, 0, 1))
        self.assertEqual(self.v({'capacity': '50', 'status': 'Discharging'}, None), (4, 0, 0))
        self.assertEqual(self.v({'capacity': '50', 'status': 'Unknown'}, None), (4, 0, -1))

    def test_garbage(self):
        self.assertEqual(self.v({'capacity': 'lots\n', 'status': '\x00\xff'}, {'online': 'yes'}), (-1, -1, -1))
        shutil.rmtree(self.tmp); os.makedirs(self.tmp)
        self.assertEqual(self.v({'capacity': '-4', 'status': 'Discharging'}, {'online': '0'})[0], -1)
        shutil.rmtree(self.tmp); os.makedirs(self.tmp)
        self.assertEqual(self.v({'capacity': '150', 'status': 'Discharging'}, {'online': '0'})[:2], (7, 0))   # clamped
        shutil.rmtree(self.tmp); os.makedirs(self.tmp)
        self.assertEqual(self.v({'capacity': '', 'status': ''}, {'online': ''}), (-1, -1, -1))

    def test_online_nonzero_means_online(self):
        self.assertEqual(self.v({'capacity': '50', 'status': 'Charging'}, {'online': '2'})[2], 1)

    def test_find_supplies(self):
        supply(self.tmp, {'type': 'Battery', 'capacity': '1'}, {'type': 'USB', 'online': '0'})
        os.makedirs(os.path.join(self.tmp, 'ac')); open(os.path.join(self.tmp, 'ac', 'online'), 'w').write('0')
        open(os.path.join(self.tmp, 'ac', 'type'), 'w').write('Mains')
        self.assertEqual(power.find_supplies(self.tmp), (os.path.join(self.tmp, 'battery'), os.path.join(self.tmp, 'charger')))
        self.assertEqual(power.find_supplies(os.path.join(self.tmp, 'none')), (None, None))


class FakeCtx:
    def __init__(self, path, mode='fake'):
        self.path, self.mode, self.timers, self.logs = path, mode, [], []

    def call_later(self, secs, fn):
        class T:
            cancelled = False
        t = T(); t.fn = fn
        self.timers.append(t)
        return t

    def run_timers(self):
        ts, self.timers = self.timers, []
        for t in ts:
            if not t.cancelled:
                t.fn()

    def log(self, s):
        self.logs.append(s)


class FakeChannel:
    def __init__(self):
        self.notes = []

    def notify(self, op, status=0, payload=b''):
        self.notes.append((op, status, struct.unpack('<iii', payload)))


class Service(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        os.environ.pop('HOSTBRIDGE_POWER_DIR', None)
        self.ctx = FakeCtx(os.path.join(self.tmp, 'hostbridge.sock'))
        self.ch = FakeChannel()
        self.h = power.create(self.ctx, self.ch)
        self.root = os.path.join(self.tmp, 'power_supply')

    def tearDown(self):
        self.h.close()
        shutil.rmtree(self.tmp)

    def test_fake_tree_defaults_and_first_notify_after_open(self):
        self.assertEqual(self.ch.notes, [])              # nothing from create(): the open's REPLY goes first
        self.ctx.run_timers()
        self.assertEqual(self.ch.notes, [(2, 0, (7, 0, 0))])
        self.assertTrue(os.path.exists(os.path.join(self.root, 'battery', 'capacity')))

    def test_get(self):
        st, data = self.h.request(1, 1, b'')
        self.assertEqual((st, struct.unpack('<iii', data)), (0, (7, 0, 0)))
        self.assertEqual(self.h.request(2, 9, b'')[0], -5)

    def test_notify_only_on_change(self):
        self.ctx.run_timers()
        self.ctx.run_timers()                            # unchanged: no second notify
        self.assertEqual(len(self.ch.notes), 1)
        power.set_fake(self.root, capacity='12')
        self.ctx.run_timers()
        self.assertEqual(self.ch.notes[-1], (2, 0, (2, 1, 0)))
        power.set_fake(self.root, online='1', status='Charging')
        self.ctx.run_timers()
        self.assertEqual(self.ch.notes[-1], (2, 0, (2, 0, 1)))
        power.set_fake(self.root, capacity='100', status='Full')
        self.ctx.run_timers()
        self.assertEqual(self.ch.notes[-1], (2, 0, (7, 0, 4)))
        self.assertEqual(len(self.ch.notes), 4)

    def test_close_stops_polling(self):
        self.h.close()
        self.ctx.run_timers()
        self.assertEqual(self.ch.notes, [])

    def test_existing_fake_values_kept(self):
        power.set_fake(self.root, capacity='42')
        power.ensure_fake(self.root)
        self.assertEqual(open(os.path.join(self.root, 'battery', 'capacity')).read().strip(), '42')

    def test_env_dir_and_real_mode_env(self):
        d = os.path.join(self.tmp, 'other')
        os.environ['HOSTBRIDGE_POWER_DIR'] = d
        try:
            power.create(FakeCtx(None), FakeChannel())
            self.assertTrue(os.path.isdir(os.path.join(d, 'battery')))
        finally:
            del os.environ['HOSTBRIDGE_POWER_DIR']
        bat, chg = supply(os.path.join(self.tmp, 'real'), {'capacity': '9', 'status': 'Discharging'}, {'online': '0'})
        os.environ.update(HOST_BATTERY=bat, HOST_CHARGER=chg)
        try:
            h = power.create(FakeCtx(None, 'real'), FakeChannel())
            self.assertEqual(h.request(1, 1, b'')[1], struct.pack('<iii', 2, 1, 0))
        finally:
            del os.environ['HOST_BATTERY'], os.environ['HOST_CHARGER']


RULES_TEST = r'''
#include <stdio.h>
#include "powerrules.h"
struct Sink : HbPower::MSink { void Publish(unsigned k, int v) { printf("%u=%d ", k, v); } };
int main() {
    Sink s; HbPower::TRules r;
    int in[][3] = { {-1,-1,-1}, {-1,0,-1}, {7,0,0}, {7,0,0}, {2,1,0}, {2,1,0}, {2,0,1}, {7,0,4}, {-1,0,4}, {9,7,8} };
    for (unsigned i = 0; i < sizeof in / sizeof in[0]; i++) { r.Apply(in[i][0], in[i][1], in[i][2], s); printf("|\n"); }
    return 0;
}
'''


class PluginRules(unittest.TestCase):
    """the plug-in's publication rules: keys 3 and 1 only on change, key 2 on every reading, order 3, 2, 1, nothing
    while unknown"""

    def test_rules(self):
        with tempfile.TemporaryDirectory() as d:
            src, exe = os.path.join(d, 't.cpp'), os.path.join(d, 't')
            open(src, 'w').write(RULES_TEST)
            subprocess.run(['c++', '-Wall', '-Werror', '-I', os.path.dirname(RULES_H), src, '-o', exe], check=True)
            out = [l.strip() for l in subprocess.run([exe], capture_output=True, text=True).stdout.split('|')][:-1]
        self.assertEqual(out, [
            '',                       # all unknown: nothing before a value is known
            '2=0',                    # battery status known alone: sent; level/charging still unknown
            '3=0 2=0 1=7',            # first full reading: order 3, 2, 1
            '2=0',                    # the same again: only key 2 (every reading)
            '2=1 1=2',                # low: status again, level changed, charging unchanged
            '2=1',                    # a repeated "low" re-triggers the note
            '3=1 2=0',                # charger plugged: charging, status ok, level unchanged
            '3=4 2=0 1=7',            # full
            '2=0 1=-1',               # level becomes unknown after being known: sent
            '3=-1',                   # out-of-range charging -> -1 (error), status 7 not sent, level 9 -> -1 unchanged
        ])


if __name__ == '__main__':
    unittest.main()

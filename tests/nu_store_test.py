#!/usr/bin/env python3
"""hosted-arm64: the disk budget of the translator's store (src/hosted/nucleus/nu_store.c; docs/hosted-eka2/arm64/
store-budget.md). nu_store.c is linked as it is into a static arm64 harness (src/hosted/nucleus/tests/
nu_store_harness.c) run under qemu-aarch64 against a temporary store directory. Unit files are sparse (their size is
what counts), their mtimes set by the test (a unit's last use).
  python3 tests/nu_store_test.py
"""
import atexit
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NUC = os.path.join(ROOT, 'src', 'hosted', 'nucleus')
QEMU64 = os.path.join(ROOT, 'build', 'hosted', 'qemu', 'build-user64', 'qemu-aarch64')
GCC = shutil.which('aarch64-suse-linux-gcc')
HAVE = bool(GCC and os.path.exists(QEMU64))
MB = 1 << 20
_tmp = tempfile.mkdtemp(prefix='nu_store_test_')
atexit.register(shutil.rmtree, _tmp, True)
_exe = []


def harness():
    if not _exe:
        exe = os.path.join(_tmp, 'nu_store_harness')
        subprocess.run([GCC, '-std=c11', '-O2', '-static', '-Wall', '-Wextra', '-Werror', '-mgeneral-regs-only',
                        '-I', NUC, '-o', exe, os.path.join(NUC, 'tests', 'nu_store_harness.c'),
                        os.path.join(NUC, 'nu_store.c')], check=True)
        _exe.append(exe)
    return _exe[0]


def run(*args):
    r = subprocess.run([QEMU64, harness()] + [str(a) for a in args], capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, (r.returncode, r.stdout, r.stderr)
    return r.stdout


def counters(out):
    line = [ln for ln in out.splitlines() if ln.startswith('counters ')][-1]
    return {k: int(v) for k, v in (kv.split('=') for kv in line.split()[1:])}


def unit(i):
    return '%032x-rel-v04-o1-c1-b1-h1.xu' % i


class Store:
    """a store directory with sparse unit files of given sizes and ages"""
    def __init__(self, name):
        self.dir = os.path.join(_tmp, name)
        os.makedirs(self.dir)

    def add(self, name, size, age_s):
        p = os.path.join(self.dir, name)
        with open(p, 'wb') as f:
            f.truncate(size)
        t = time.time() - age_s
        os.utime(p, (t, t))

    def names(self):
        return sorted(os.listdir(self.dir))

    def run(self, budget_mb, boot_s, *cmds):
        return run('run', self.dir, budget_mb, boot_s, *cmds)


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc and build/hosted/qemu/build-user64/qemu-aarch64')
class Policy(unittest.TestCase):
    """nu_store_pick alone"""

    def pick(self, total, target, ents):
        out = run('pick', total, target, *('%d:%d:%d' % e for e in ents)).split('\n')
        return [int(x) for x in out[0].split()[1:]], int(out[1].split()[1])

    def test_oldest_first_bigger_first_on_ties(self):
        order, left = self.pick(60, 0, [(10, 300, 0), (20, 100, 0), (30, 100, 0)])
        self.assertEqual(order, [2, 1, 0])
        self.assertEqual(left, 0)

    def test_stops_at_target(self):
        order, left = self.pick(60, 35, [(10, 300, 0), (20, 100, 0), (30, 200, 0)])
        self.assertEqual(order, [1, 2])           # 60 - 20 = 40 > 35, - 30 = 10
        self.assertEqual(left, 10)

    def test_in_use_never_goes(self):
        order, left = self.pick(60, 0, [(10, 1, 1), (20, 2, 0), (30, 3, 1)])
        self.assertEqual(order, [1])
        self.assertEqual(left, 40)                # still over: the caller refuses

    def test_protected_after_every_unprotected_one(self):
        # a protected unit older than all others still goes last
        order, _ = self.pick(100, 0, [(10, 1, 2), (20, 500, 0), (30, 400, 0)])
        self.assertEqual(order, [2, 1, 0])

    def test_under_target_picks_nothing(self):
        order, left = self.pick(10, 10, [(10, 1, 0)])
        self.assertEqual((order, left), ([], 10))


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc and build/hosted/qemu/build-user64/qemu-aarch64')
class Budget(unittest.TestCase):

    def test_start_trims_to_nine_tenths_oldest_first(self):
        s = Store('trim')
        for i, age in enumerate((500, 400, 300, 200, 100)):     # 5 x 3 MB = 15 MB, budget 10 -> keep <= 9
            s.add(unit(i), 3 * MB, age)
        c = counters(s.run(10, 0))
        self.assertEqual(s.names(), [unit(2), unit(3), unit(4)])
        self.assertEqual((c['evicted_files'], c['evicted_bytes'], c['bytes']), (2, 6 * MB, 9 * MB))

    def test_scan_sees_the_store_o_directory_arm64(self):
        """regression (2026-12-02): nu_store.c opened the store with x86's O_DIRECTORY (0200000), which is O_DIRECT on
        arm64: every scan failed (EINVAL), so the store counted 0 bytes and nothing was ever evicted"""
        s = Store('odir')
        s.add(unit(1), 3 * MB, 100)
        c = counters(s.run(100, 0))
        self.assertEqual((c['scans'], c['bytes']), (1, 3 * MB))

    def test_no_budget_never_evicts(self):
        s = Store('nolimit')
        for i in range(4):
            s.add(unit(i), 50 * MB, 100 * i)
        c = counters(s.run(0, 0, 'reserve', 100 * MB))
        self.assertEqual(len(s.names()), 4)
        self.assertEqual((c['evicted_files'], c['refused']), (0, 0))

    def test_only_unit_files_count_and_go(self):
        s = Store('others')
        s.add('notes.txt', 50 * MB, 1000)
        s.add('boot-set.txt.tmp', 50 * MB, 1000)
        s.add(unit(1), 2 * MB, 10)
        c = counters(s.run(1, 0))
        self.assertEqual(s.names(), ['boot-set.txt.tmp', 'notes.txt'])
        self.assertEqual(c['evicted_files'], 1)

    def test_full_append_evicts_unused_not_open_units(self):
        s = Store('inrun')
        s.add(unit(1), 4 * MB, 900)     # oldest, but open in this run: stays
        s.add(unit(2), 4 * MB, 500)
        s.add(unit(3), 1 * MB, 100)
        out = s.run(10, 0, 'open', unit(1), 'reserve', 2 * MB)
        self.assertIn('reserve %d -> 0' % (2 * MB), out)
        self.assertEqual(s.names(), [unit(1), unit(3)])
        c = counters(out)
        self.assertEqual((c['evicted_files'], c['bytes']), (1, 7 * MB))

    def test_refused_when_nothing_can_go_and_stays_refused(self):
        """regression (design): a store whose units are all in use refuses instead of deleting what the run uses"""
        s = Store('refuse')
        s.add(unit(1), 8 * MB, 100)
        out = s.run(10, 0, 'open', unit(1), 'reserve', 3 * MB, 'reserve', 3 * MB, 'reserve', 1)
        self.assertEqual(out.count('reserve %d -> -28' % (3 * MB)), 2)
        self.assertIn('reserve 1 -> 0', out)          # what still fits under the budget is taken
        c = counters(out)
        # one scan at start, one at the first crossing; once full no scan per append
        self.assertEqual((c['refused'], c['scans'], c['evicted_files']), (2, 2, 0))
        self.assertEqual(s.names(), [unit(1)])

    def test_open_marks_last_use(self):
        s = Store('touch')
        s.add(unit(1), 1 * MB, 10000)
        before = os.stat(os.path.join(s.dir, unit(1))).st_mtime
        s.run(10, 0, 'open', unit(1))
        self.assertGreater(os.stat(os.path.join(s.dir, unit(1))).st_mtime, before + 9000)

    def test_appends_count_toward_the_budget(self):
        s = Store('count')
        s.add(unit(1), 1 * MB, 100)
        out = s.run(4, 0, 'open', unit(2), 'append', unit(2), 2 * MB, 'append', unit(2), 2 * MB)
        # 1 + 2 = 3 fits; + 2 = 5 > 4: unit 1 (unused) goes, 2 + 2 = 4 fits
        self.assertEqual(out.count('append %d -> 0' % (2 * MB)), 2)
        self.assertNotIn('-28', out)
        self.assertEqual(s.names(), [unit(2)])


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc and build/hosted/qemu/build-user64/qemu-aarch64')
class BootSet(unittest.TestCase):

    def boot_file(self, s):
        p = os.path.join(s.dir, 'boot-set.txt')
        if not os.path.exists(p):
            return {}
        return {ln[3:]: int(ln[:2], 16) for ln in open(p).read().splitlines()}

    def test_written_after_the_window_with_this_boot_bit(self):
        s = Store('boot1')
        c = counters(s.run(0, 1, 'open', unit(1), 'open', unit(2), 'tick', 'wait', 2, 'open', unit(3), 'tick'))
        self.assertEqual(self.boot_file(s), {unit(1): 1, unit(2): 1})     # unit 3 came after the window
        self.assertEqual((c['boot_units'], c['boot_written']), (2, 1))

    def test_masks_shift_per_boot_and_drop_after_eight(self):
        s = Store('boot2')
        with open(os.path.join(s.dir, 'boot-set.txt'), 'w') as f:
            f.write('01 %s\n80 %s\n03 %s\n' % (unit(1), unit(2), unit(3)))
        s.run(0, 1, 'open', unit(3), 'wait', 2, 'tick')
        # unit 1: not used this boot -> 02; unit 2: bit 7 shifts out -> dropped; unit 3: used -> 07
        self.assertEqual(self.boot_file(s), {unit(1): 2, unit(3): 7})

    def test_malformed_lines_are_skipped(self):
        s = Store('boot3')
        with open(os.path.join(s.dir, 'boot-set.txt'), 'w') as f:
            f.write('zz %s\n01\n\n1 x\n%s\n01 %s\n' % (unit(1), 'y' * 400, unit(2)))
        s.run(0, 1, 'wait', 2, 'tick')
        self.assertEqual(self.boot_file(s), {unit(2): 2})

    def test_boot_units_go_last(self):
        """the owner's case (2026-12-02): an app's unit goes before a unit every boot needs, even an older one"""
        s = Store('boot4')
        s.add(unit(1), 4 * MB, 9000)      # core: old mtime but in the last boot's set
        s.add(unit(2), 4 * MB, 100)       # an app used a minute ago
        s.add(unit(3), 4 * MB, 50)
        with open(os.path.join(s.dir, 'boot-set.txt'), 'w') as f:
            f.write('01 %s\n' % unit(1))
        c = counters(s.run(7, 0))         # 12 MB > 6.3: two must go, the newest two
        self.assertEqual(s.names(), [unit(1), 'boot-set.txt'])
        self.assertEqual((c['protected'], c['evicted_files']), (1, 2))

    def test_protection_ends_after_three_boots(self):
        s = Store('boot5')
        s.add(unit(1), 4 * MB, 9000)
        s.add(unit(2), 4 * MB, 100)
        with open(os.path.join(s.dir, 'boot-set.txt'), 'w') as f:
            f.write('08 %s\n' % unit(1))  # used four boots ago only
        s.run(5, 0)
        self.assertEqual(s.names(), [unit(2), 'boot-set.txt'])


if __name__ == '__main__':
    sys.exit(unittest.main())


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc and build/hosted/qemu/build-user64/qemu-aarch64')
class WriterLock(unittest.TestCase):
    def test_regression_one_writer_per_store(self):
        """review 2026-12-02 (finding 6): two processes appended to one store (offsets predicted at open went wrong, a
        cut truncated a file the other had mapped). The first takes writer.lock; a second gets -EWOULDBLOCK (it runs
        without the store) until the first is gone; the lock file is no unit (never counted or evicted)"""
        d = tempfile.mkdtemp(dir=_tmp)
        first = subprocess.Popen([QEMU64, harness(), 'lock', d, '3'], stdout=subprocess.PIPE, text=True)
        self.assertEqual(first.stdout.readline().split(), ['lock', '0'])
        second = subprocess.run([QEMU64, harness(), 'lock', d, '0'], capture_output=True, text=True, timeout=60)
        self.assertEqual(second.stdout.split(), ['lock', '-11'])
        first.wait(timeout=60)
        third = subprocess.run([QEMU64, harness(), 'lock', d, '0'], capture_output=True, text=True, timeout=60)
        self.assertEqual(third.stdout.split(), ['lock', '0'])
        self.assertTrue(os.path.exists(os.path.join(d, 'writer.lock')))


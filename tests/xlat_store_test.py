#!/usr/bin/env python3
"""tools/xlat/xlat_store.py (P4b): list and prune a translator store. Synthetic stores (names of every form, mtimes set
by the test) and, when the rt harness can run, the names the translator really writes.
  python3 tests/xlat_store_test.py
"""
import atexit
import contextlib
import io
import os
import shutil
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), 'tools', 'xlat'))
sys.path.insert(0, HERE)
import xlat_store as S  # noqa: E402

_tmp = tempfile.mkdtemp(prefix='xs_test_')
atexit.register(shutil.rmtree, _tmp, True)

ID = 'aa' * 16
T1 = 'v03-o000003ff-c00000009-b0000000000000001-h1234abcd'
T2 = 'v03-o800003ff-c00000009-b0000000000000001-h1234abcd'      # the same with lazy metadata
T3 = 'v03-o000003ff-c00000009-b0000000000000002-h1234abcd'      # another build


def mkstore(name, files):
    """files: [(file name, bytes, age in days)]"""
    d = os.path.join(_tmp, name)
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    now = time.time()
    for fn, n, age in files:
        p = os.path.join(d, fn)
        with open(p, 'wb') as fh:
            fh.write(b'\0' * n)
        os.utime(p, (now - age * 86400, now - age * 86400))
    return d


def run(*argv):
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        rc = S.main(list(argv))
    return rc, out.getvalue(), err.getvalue()


def left(d):
    return sorted(os.listdir(d))


STORE = [
    (ID + '-10000000-' + T1 + '.xu', 100, 3),
    (ID[:-1] + 'b-rel-' + T1 + '.xu', 200, 3),
    (ID + '-rel-' + T2 + '.xu', 300, 1),
    (ID + '-rel-' + T3 + '.xu', 400, 0.1),          # the newest: the current tag
    (ID + '-10000000-1234abcd.xu', 50, 20),         # format 1-2
    ('notes.txt', 10, 30),                          # not a unit: never touched
    (ID + '-rel-' + T1 + '.xu.tmp', 10, 30),        # not a unit name
]


class Store(unittest.TestCase):
    def test_parse(self):
        self.assertEqual(S.parse(ID + '-rel-' + T1 + '.xu'), (ID, 'rel', T1))
        self.assertEqual(S.parse(ID + '-0badf00d-' + T2 + '.xu'), (ID, '0badf00d', T2))
        self.assertEqual(S.parse(ID + '-10000000-1234abcd.xu'), (ID, '10000000', 'old-1234abcd'))
        for bad in ('x.xu', ID + '-rel-' + T1, ID + '-REL-' + T1 + '.xu', '../' + ID + '-rel-' + T1 + '.xu', ''):
            self.assertIsNone(S.parse(bad), bad)

    def test_list(self):
        d = mkstore('list', STORE)
        rc, out, _ = run('list', d)
        self.assertEqual(rc, 0)
        self.assertIn('5 units, 1050 bytes, 4 tags', out)
        lines = out.splitlines()[1:]
        self.assertTrue(lines[0].startswith('* ' + T3), lines[0])        # current first
        self.assertIn('2 units', next(ln for ln in lines if T1 in ln))
        self.assertIn('never opened', next(ln for ln in lines if 'old-' in ln))
        self.assertIn('+ lazy', next(ln for ln in lines if T2 in ln))

    def test_prune_keep_tag(self):
        d = mkstore('keep', STORE)
        rc, out, _ = run('prune', d, '--keep-tag', T1)
        self.assertEqual(rc, 0)
        self.assertIn('deleted 3 units, 750 bytes; 2 units left', out)
        self.assertEqual(left(d), sorted([STORE[0][0], STORE[1][0], 'notes.txt', STORE[6][0]]))

    def test_prune_keep_tag_prefix_and_errors(self):
        d = mkstore('keep2', STORE)
        rc, _, err = run('prune', d, '--keep-tag', 'v03-o000003ff')       # two tags start so: refused
        self.assertEqual(rc, 2)
        self.assertIn('matches 2 tags', err)
        rc, _, err = run('prune', d, '--keep-tag', 'v09')                 # no such tag: nothing deleted
        self.assertEqual(rc, 2)
        self.assertEqual(len(left(d)), len(STORE))
        rc, out, _ = run('prune', d, '--keep-tag', 'v03-o800003ff')       # a unique start
        self.assertEqual(rc, 0)
        self.assertEqual(sorted(left(d)), sorted([STORE[2][0], 'notes.txt', STORE[6][0]]))

    def test_prune_older_than(self):
        d = mkstore('old', STORE)
        rc, out, _ = run('prune', d, '--older-than', '2')
        self.assertEqual(rc, 0)
        self.assertIn('deleted 3 units', out)
        self.assertEqual(left(d), sorted([STORE[2][0], STORE[3][0], 'notes.txt', STORE[6][0]]))
        self.assertEqual(run('prune', d, '--older-than', '-1')[0], 2)

    def test_prune_all_but_current_and_dry_run(self):
        d = mkstore('cur', STORE)
        rc, out, _ = run('prune', d, '--all-but-current', '-n')
        self.assertIn('would delete 4 units, 650 bytes', out)
        self.assertEqual(len(left(d)), len(STORE))
        rc, out, _ = run('prune', d, '--all-but-current')
        self.assertEqual(left(d), sorted([STORE[3][0], 'notes.txt', STORE[6][0]]))
        e = mkstore('cur2', STORE)
        run('prune', e, '--all-but-current', '--current', T2)
        self.assertEqual(left(e), sorted([STORE[2][0], 'notes.txt', STORE[6][0]]))

    def test_empty_and_missing(self):
        d = mkstore('empty', [])
        self.assertEqual(run('list', d)[0], 0)
        rc, out, _ = run('prune', d, '--all-but-current')
        self.assertIn('deleted 0 units', out)
        self.assertEqual(run('list', os.path.join(_tmp, 'nope'))[0], 2)

    def test_names_the_translator_writes(self):
        """the names of real units (fixed and relocatable, two configurations) parse, with one tag per configuration"""
        import xlat_rt_test as T
        if not T.HAVE:
            self.skipTest('needs the rt harness toolchain')
        import xlat_unit_reloc_test as X
        d = os.path.join(_tmp, 'real')
        os.makedirs(d, exist_ok=True)
        X.R('addrs', X.ADDRS, X.A, d, opts=0xff)
        X.R('addrs', X.ADDRS, X.A, d, opts=0xff | 0x200, reloc=0)
        us = S.units(d)
        self.assertEqual(len(us), 2)
        self.assertEqual(len(S.by_tag(us)), 2)
        self.assertEqual(sorted(S.parse(os.path.basename(u[0]))[1] == 'rel' for u in us), [False, True])
        rc, out, _ = run('prune', d, '--all-but-current')
        self.assertEqual(len(S.units(d)), 1)



class Order(unittest.TestCase):
    """`order`: the phone's deletion order (nu_store_pick, tests/nu_store_test.py) seen from the tool"""

    def test_boot_set_last_then_age_then_size(self):
        a, b, c, d = ('%032x-rel-%s.xu' % (i, T1) for i in range(4))
        dd = mkstore('order1', [(a, 100, 9), (b, 300, 1), (c, 200, 1), (d, 50, 0)])
        with open(os.path.join(dd, S.BOOT_FILE), 'w') as fh:
            fh.write('01 %s\nzz %s\n08 %s\n' % (a, b, c))     # c: four boots ago only, not protected
        rows = S.deletion_order(S.units(dd), S.boot_set(dd))
        self.assertEqual([os.path.basename(r[0]) for r in rows], [b, c, d, a])
        self.assertEqual(S.boot_set(dd), {a: 1, c: 8})

    def test_budget_marks_what_a_trim_deletes(self):
        a, b = ('%032x-rel-%s.xu' % (i, T1) for i in range(2))
        dd = mkstore('order2', [(a, 600000, 2), (b, 600000, 1)])
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(S.main(['order', dd, '--budget', '1']), 0)
        lines = out.getvalue().splitlines()
        self.assertTrue(lines[1].startswith('-') and lines[1].endswith(a))
        self.assertTrue(lines[2].startswith(' ') and lines[2].endswith(b))
        self.assertIn('would leave 600000 bytes', lines[-1])

if __name__ == '__main__':
    unittest.main()

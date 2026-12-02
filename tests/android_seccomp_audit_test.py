#!/usr/bin/env python3
"""android-app M0: tools/hosted/android/seccomp_audit.py, the audit of our arm64 system calls against Android's app
seccomp filter (docs/hosted-eka2/android/seccomp-audit.md). Offline: the AOSP lists come from the committed snapshot
tools/hosted/android/aosp-app-allowlist.json; the binary scan runs when the a64 build exists.
  python3 tests/android_seccomp_audit_test.py
"""
import os
import shutil
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'hosted', 'android'))
import json  # noqa: E402
import seccomp_audit as sa  # noqa: E402

SNAP = json.load(open(sa.SNAPSHOT))
TAGS = sorted(SNAP['tags'])
NRS = {int(k): v for k, v in SNAP['arm64_nr'].items()}


class SyscallsTxt(unittest.TestCase):
    def test_kernel_name_after_colon(self):
        self.assertEqual(sa.parse_syscalls_txt('int     __openat:openat(int, const char*, int, mode_t) all'), {'openat'})

    def test_alias_bar_is_not_the_kernel_name(self):
        self.assertEqual(sa.parse_syscalls_txt('int fallocate|fallocate64(int, int, off_t, off_t) lp64'), {'fallocate'})

    def test_lp32_lines_are_not_arm64(self):
        self.assertEqual(sa.parse_syscalls_txt('int     setgid:setgid32(gid_t)     lp32'), set())

    def test_arch_lists(self):
        t = 'int a(int) arm,x86\nint b(int) arm64\nint c(int) arm,arm64,x86_64\nint d(int) lp64\nint e(int) riscv64'
        self.assertEqual(sa.parse_syscalls_txt(t), {'b', 'c', 'd'})

    def test_comments_and_blank_lines(self):
        self.assertEqual(sa.parse_syscalls_txt('# int x(int) all\n\nint y(int) all # trailing'), {'y'})

    def test_several_kernel_names(self):
        self.assertEqual(sa.parse_syscalls_txt('int f:g,h(int) all'), {'g', 'h'})


class Merge(unittest.TestCase):
    def test_allowlist_wins_over_blocklist(self):
        # genseccomp.py merge_names: (base - blocklist) | allowlist
        lists = {'SYSCALLS.TXT': 'int a(int) all\nint b(int) all', 'SECCOMP_ALLOWLIST_COMMON.TXT': 'int c(int) all',
                 'SECCOMP_ALLOWLIST_APP.TXT': 'int b(int) all', 'SECCOMP_BLOCKLIST_COMMON.TXT': '',
                 'SECCOMP_BLOCKLIST_APP.TXT': 'int a(int) all\nint b(int) all'}
        self.assertEqual(sa.app_allowed(lists)[0], {'b', 'c'})


class Snapshot(unittest.TestCase):
    def test_versions_present(self):
        for t in ('android-13.0.0_r1', 'android-14.0.0_r1', 'android-15.0.0_r1', 'android-16.0.0_r1'):
            self.assertIn(t, SNAP['tags'])

    def test_known_app_rules(self):
        for t in TAGS:
            allowed = set(SNAP['tags'][t]['allowed'])
            for c in ('clone', 'futex', 'memfd_create', 'mmap', 'rt_sigreturn', 'tgkill', 'sigaltstack', 'gettid'):
                self.assertIn(c, allowed, (t, c))
            for c in ('setuid', 'mount', 'swapon', 'reboot', 'init_module', 'chroot'):
                self.assertNotIn(c, allowed, (t, c))

    def test_arm64_numbers(self):
        for nr, name in ((56, 'openat'), (98, 'futex'), (220, 'clone'), (222, 'mmap'), (279, 'memfd_create'),
                         (79, 'newfstatat'), (62, 'lseek')):
            self.assertEqual(NRS[nr], name)


class Audit(unittest.TestCase):
    allowed = set(SNAP['tags']['android-15.0.0_r1']['allowed'])

    def test_our_tree_passes_every_version(self):
        for t in TAGS:
            res = sa.audit(set(SNAP['tags'][t]['allowed']), NRS, binaries=sa.default_binaries())
            self.assertEqual(res['problems'], [], t)

    def test_no_compat_only_calls(self):
        # regression (2026-12-02): nu_store.c and hmodem.cpp used renameat, which Android 14+ keeps for apps only in
        # SECCOMP_ALLOWLIST_APP (bionic itself uses renameat2): now renameat2
        res = sa.audit(self.allowed, NRS, binaries=sa.default_binaries())
        used = {r['name'] for r in res['rows']}
        for t in TAGS:
            self.assertEqual(used & set(SNAP['tags'][t]['app_compat']), set(), t)

    def test_renameat_is_compat_from_android_14(self):
        self.assertNotIn('renameat', SNAP['tags']['android-13.0.0_r1']['app_compat'])
        self.assertIn('renameat', SNAP['tags']['android-14.0.0_r1']['app_compat'])

    def test_core_calls_are_found(self):
        names = {r['name'] for r in sa.audit(self.allowed, NRS, binaries=[])['rows']}
        for c in ('clone', 'futex', 'mmap', 'memfd_create', 'rt_sigaction', 'tgkill', 'fallocate', 'uname'):
            self.assertIn(c, names)

    def test_a_blocked_call_is_flagged(self):
        d = tempfile.mkdtemp()
        try:
            f = os.path.join(d, 'x.cpp')
            open(f, 'w').write('void f() { hsys(SYS_setuid, 0); hsys(142, 0); }\n')	# 142 = reboot
            res = sa.audit(self.allowed, NRS, binaries=[], files=[f])
            self.assertIn('setuid', res['problems'])
            self.assertIn('reboot', res['problems'])
        finally:
            shutil.rmtree(d)

    def test_enum_lines_are_not_uses(self):
        # the enums name every call we may use; only uses count (SYS_seccomp is in hrt_cpu.h but used by rt/arm only)
        res = sa.audit(self.allowed, NRS, binaries=[])
        self.assertNotIn('seccomp', {r['name'] for r in res['rows']})

    def test_comment_mentions_are_not_uses(self):
        d = tempfile.mkdtemp()
        try:
            f = os.path.join(d, 'x.cpp')
            open(f, 'w').write('int x; // hsys(SYS_setuid, 0) is not called\n')
            self.assertEqual(sa.audit(self.allowed, NRS, binaries=[], files=[f])['problems'], [])
        finally:
            shutil.rmtree(d)

    def test_flag_notes_find_their_sources(self):
        for what, where, needs, check in sa.flag_notes():
            self.assertTrue(where, what)


@unittest.skipUnless(sa.default_binaries() and shutil.which('aarch64-suse-linux-objdump'), 'needs the a64 build')
class Binaries(unittest.TestCase):
    def test_every_svc_resolved_or_hand_checked(self):
        res = sa.audit(set(SNAP['tags']['android-15.0.0_r1']['allowed']), NRS)
        self.assertEqual(res['unresolved'], [])

    def test_park_loop_resolves_to_futex(self):
        img = [b for b in sa.default_binaries() if b.endswith('.img')][0]
        park = [nr for fn, nr in sa.binary_svcs(img) if fn == '_ZL4ParkP13SLxThreadFull']
        self.assertTrue(park)
        self.assertEqual(set(park), {98})

    def test_binary_only_calls_are_named(self):
        # nu_store.c names its calls in its own enum (S_getdents64...): the binary scan finds them
        names = {r['name'] for r in sa.audit(set(), NRS)['rows'] if r['bin']}
        for c in ('getdents64', 'newfstatat', 'utimensat'):
            self.assertIn(c, names)


if __name__ == '__main__':
    unittest.main()

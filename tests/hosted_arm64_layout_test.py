#!/usr/bin/env python3
"""hosted-arm64 P0.5: the layout manifest (tools/hosted/arm64/layout_manifest.py) and the ILP32 toolchain traps it
guards against (docs/hosted-eka2/arm64/p0-facts.md P0.1/P0.5, hacks.md). Needs clang (ARM32) and aarch64-suse-linux-gcc
(ILP32); skips without them."""
import importlib.util, os, shutil, subprocess, tempfile, unittest
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
spec = importlib.util.spec_from_file_location('layout_manifest', os.path.join(ROOT, 'tools/hosted/arm64/layout_manifest.py'))
LM = importlib.util.module_from_spec(spec); spec.loader.exec_module(LM)
GCC = shutil.which('aarch64-suse-linux-gcc')
HAVE = GCC and shutil.which('clang') and shutil.which('llvm-dwarfdump') and shutil.which('aarch64-suse-linux-ld')

SAMPLE = r'''
struct Plain { int a; long long b; char c; };              /* b at 8 on both (8-aligned 64-bit) */
struct WithLd { char c; long double d; };                  /* long double: 8 on ARM EABI, 16 on arm64 */
typedef struct { int x; void *p; } Anon;                   /* named by its typedef */
struct Bits { unsigned a : 3, b : 7; unsigned short s; };
class Base { public: virtual ~Base(); int i; };
class Derived : public Base { public: int j; };
Plain p; WithLd w; Anon an; Bits bi; Derived *dp;
'''


def build(tmp, src_text):
    src = os.path.join(tmp, 's.cpp')
    open(src, 'w').write(src_text)
    out = {}
    for name, cc, emu in (('arm32', ['clang', '--target=armv7a-linux-gnueabihf', '-marm', '-fstandalone-debug'], 'armelf_linux_eabi'),
                          ('ilp32', [GCC, '-mabi=ilp32', '-ffreestanding', '-femit-class-debug-always'], 'aarch64linux32')):
        o, e = os.path.join(tmp, name + '.o'), os.path.join(tmp, name + '.elf')
        subprocess.run(cc + ['-x', 'c++', '-c', '-g', '-O0', '-fno-eliminate-unused-debug-types', src, '-o', o],
                       check=True, capture_output=True)
        subprocess.run(['aarch64-suse-linux-ld', '-m', emu, '-e', '0', '--unresolved-symbols=ignore-all',
                        '--noinhibit-exec', '-o', e, o], check=True, capture_output=True)
        out[name] = LM.manifest(e)
    return out


@unittest.skipUnless(HAVE, 'needs clang, aarch64-suse-linux-gcc/ld, llvm-dwarfdump')
class LayoutManifestTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        cls.m = build(cls.tmp, SAMPLE)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp)

    def test_same_layout_found_equal(self):
        a, b = self.m['arm32'], self.m['ilp32']
        self.assertEqual(a['Plain']['size'], 24)
        self.assertEqual(a['Plain'], b['Plain'])
        self.assertEqual([m[1] for m in a['Plain']['members']], [0, 64, 128])   # bit offsets

    def test_difference_found(self):
        diffs, _, _ = LM.compare(self.m['arm32'], self.m['ilp32'])
        self.assertIn('WithLd', diffs)
        self.assertTrue(any('size' in d for d in diffs['WithLd']))
        self.assertNotIn('Plain', diffs)

    def test_typedef_names_an_anonymous_struct(self):
        self.assertIn('Anon', self.m['arm32'])
        self.assertIn('Anon', self.m['ilp32'])
        self.assertEqual(self.m['arm32']['Anon']['size'], 8)

    def test_bitfields_compared_by_bit(self):
        a = {m[0]: m for m in self.m['arm32']['Bits']['members']}
        self.assertEqual((a['a'][1], a['a'][2]), (0, 3))
        self.assertEqual((a['b'][1], a['b'][2]), (3, 7))
        self.assertEqual(self.m['arm32']['Bits'], self.m['ilp32']['Bits'])

    def test_dynamic_classes_present_on_both(self):
        # regression (2026-12-01): GCC emits a class with virtual functions only beside its vtable; without
        # -femit-class-debug-always every CBase/DObject class was "only in ARM32" and never compared
        for n in ('Base', 'Derived'):
            self.assertIn(n, self.m['ilp32'])
        diffs, _, _ = LM.compare(self.m['arm32'], self.m['ilp32'])
        self.assertNotIn('Derived', diffs)        # _vptr$ (clang) vs _vptr. (GCC) is the same member

    def test_normalize_template_spelling(self):
        self.assertEqual(LM.normalize('TArray<void *>'), 'TArray<void*>')
        self.assertEqual(LM.normalize('Foo<unsigned long>'), 'Foo<unsigned int>')


@unittest.skipUnless(GCC, 'needs aarch64-suse-linux-gcc')
class Ilp32StdintTrapTest(unittest.TestCase):
    """regression (2026-12-01): without -ffreestanding, -mabi=ilp32 takes <stdint.h> from the LP64 sysroot and
    uint64_t is a 4-byte unsigned long; nu.h's layout assertion must catch it, and must pass with -ffreestanding"""
    def compile(self, extra):
        r = subprocess.run([GCC, '-mabi=ilp32', '-std=c11', '-fsyntax-only', '-x', 'c', '-', '-I',
                            os.path.join(ROOT, 'src/hosted/nucleus')] + extra,
                           input='#include "nu.h"\n', capture_output=True, text=True)
        return r.returncode, r.stderr

    def test_freestanding_passes(self):
        self.assertEqual(self.compile(['-ffreestanding'])[0], 0)

    def test_hosted_headers_caught(self):
        code, err = self.compile([])
        if code == 0:
            self.skipTest('this toolchain has a correct ILP32 <stdint.h>')
        self.assertIn('nu_table layout', err)

    def test_lp64_same_layout(self):
        r = subprocess.run([GCC, '-std=c11', '-fsyntax-only', '-x', 'c', '-', '-I', os.path.join(ROOT, 'src/hosted/nucleus')],
                           input='#include "nu.h"\n', capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)


@unittest.skipUnless(HAVE and os.path.isdir(os.path.join(ROOT, 'build/epocroot/sf/os/kernelhwsrv/kernel/eka')),
                     'needs the EPL tree (scripts/setup-epocroot.sh)')
class SharedStructuresTest(unittest.TestCase):
    def test_no_shared_structure_differs(self):
        r = subprocess.run(['python3', os.path.join(ROOT, 'tools/hosted/arm64/layout_manifest.py')],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        for line in r.stdout.splitlines():
            if line.startswith('=='):
                self.assertIn(' 0 differ', line)


if __name__ == '__main__':
    unittest.main()

#!/usr/bin/env python3
"""The opt-in clang guest toolchain (tools/clang/symbian-clang.sh, the build-clang.sh scripts;
docs/research/clang-apps.md): one test per bug found
while moving the guest apps off GCC 14, the EABI helpers against host arithmetic, and the E32 images the
driver makes from tiny ld.lld links. Needs clang, ld.lld, llvm-* and the S60 3rd FP1 SDK ($S60SDK); the
SDK-dependent tests skip without it. The on-phone half is tools/probes/ehprobe (Leave/TRAP, destructors).
  python3 tests/clang_toolchain_test.py"""
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CLANG_DIR = ROOT / 'tools/clang'
SDK = Path(os.environ.get('S60SDK', Path.home() / 'work/S60_3rd_FP1/Epoc32'))
HAVE_TOOLS = all(shutil.which(t) for t in ('clang', 'ld.lld', 'llvm-readelf', 'llvm-ar'))
HAVE_SDK = (SDK / 'release/armv5/lib/euser.dso').exists()


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode:
        raise AssertionError('%s failed:\n%s%s' % (cmd if isinstance(cmd, str) else ' '.join(map(str, cmd)), r.stdout, r.stderr))
    return r.stdout


def driver(script, cwd):
    """Run bash with tools/clang/symbian-clang.sh sourced."""
    return run(['bash', '-c', 'set -euo pipefail; . "%s"; %s' % (CLANG_DIR / 'symbian-clang.sh', script)], cwd=cwd)


class E32:
    """The parts of an uncompressed E32 image (J/V header) the tests look at."""
    def __init__(self, path):
        d = self.raw = Path(path).read_bytes()
        assert d[16:20] == b'EPOC', path
        assert struct.unpack_from('<I', d, 0x1c)[0] == 0, 'compressed image'
        (self.uid1, self.uid2, self.uid3) = struct.unpack_from('<3I', d, 0)
        self.code_size, self.data_size = struct.unpack_from('<2I', d, 0x30)
        self.code_base, = struct.unpack_from('<I', d, 0x4c)
        self.dll_count, self.export_off, self.export_count = struct.unpack_from('<3I', d, 0x54)
        self.code_off, self.data_off, self.import_off, self.code_reloc_off, self.data_reloc_off = \
            struct.unpack_from('<5I', d, 0x64)
        self.exc_desc, = struct.unpack_from('<I', d, 0x90)

    def word(self, code_offset):
        return struct.unpack_from('<I', self.raw, self.code_off + code_offset)[0]

    def imports(self):
        """{dll name: [(code offset, ordinal, addend)]}"""
        out = {}
        if not self.import_off:
            return out
        p = self.import_off + 4
        for _ in range(self.dll_count):
            name_off, n = struct.unpack_from('<2I', self.raw, p); p += 8
            name = self.raw[self.import_off + name_off:].split(b'\0')[0].decode()
            fix = []
            for _ in range(n):
                off, = struct.unpack_from('<I', self.raw, p); p += 4
                w = self.word(off)
                fix.append((off, w & 0xffff, w >> 16))
            out[name] = fix
        return out

    def code_relocs(self):
        """[(code offset, E32 relocation type 1 text / 2 data / 3 inferred)]"""
        out = []
        if not self.code_reloc_off:
            return out
        size, = struct.unpack_from('<I', self.raw, self.code_reloc_off)
        p, end = self.code_reloc_off + 8, self.code_reloc_off + 8 + size
        while p < end:
            page, block = struct.unpack_from('<2I', self.raw, p)
            for i in range((block - 8) // 2):
                e, = struct.unpack_from('<H', self.raw, p + 8 + 2 * i)
                if e:
                    out.append((page + (e & 0xfff), e >> 12))
            p += block
        return out


def dso_ordinals(dso):
    """{symbol: ordinal} from an SDK import library (each symbol's value addresses a word holding its ordinal)."""
    out = {}
    rd = run(['llvm-readelf', '--dyn-syms', '-W', str(dso)])
    raw = Path(dso).read_bytes()
    # the ordinal table is the ER_RO section: symbol value = offset into it
    shoff, = struct.unpack_from('<I', raw, 0x20)
    ro_off, = struct.unpack_from('<I', raw, shoff + 40 + 16)            # section 1 (ER_RO) sh_offset
    for line in rd.splitlines():
        m = re.match(r'\s*\d+:\s+([0-9a-f]+)\s+\d+\s+\w+\s+GLOBAL\s+\w+\s+1\s+(\S+)', line)
        if m:
            out[m.group(2).split('@')[0]] = struct.unpack_from('<I', raw, ro_off + int(m.group(1), 16))[0]
    return out


@unittest.skipUnless(HAVE_TOOLS, 'needs clang, ld.lld, llvm tools')
class AeabiHelpers(unittest.TestCase):
    """tools/clang/rt/aeabi_rt.c (in place of libgcc in raw blobs) against the host's arithmetic."""
    HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
typedef unsigned int u32; typedef int s32; typedef unsigned long long u64; typedef long long s64;
u64 syrt_syrt_udivmod64(u64, u64, u64 *); s64 syrt_syrt_ldivmod(s64, s64, s64 *);
u32 syrt___aeabi_uidiv(u32, u32); s32 syrt___aeabi_idiv(s32, s32);
u64 syrt___aeabi_uidivmod(u32, u32); u64 syrt___aeabi_idivmod(s32, s32);
u64 syrt___aeabi_llsl(u64, int); u64 syrt___aeabi_llsr(u64, int); s64 syrt___aeabi_lasr(s64, int);
u64 syrt___aeabi_lmul(u64, u64); int syrt___aeabi_lcmp(s64, s64); int syrt___aeabi_ulcmp(u64, u64);
static u64 s = 88172645463325252ull;
static u64 rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17;
  switch (s & 3) { case 0: return s >> (s & 63); case 1: return (u32)s >> (s & 31); default: return s; } }
int main(void) {
  int bad = 0;
  for (int i = 0; i < 200000; i++) {
    u64 a = rnd(), b = rnd(); u32 a32 = (u32)a, b32 = (u32)b; s32 sa = (s32)a32, sb = (s32)b32;
    u64 r; s64 sr;
    if (b) { if (syrt_syrt_udivmod64(a, b, &r) != a / b || r != a % b) bad++; }
    if (b && !((s64)a == (-9223372036854775807ll - 1) && (s64)b == -1)) {
      if (syrt_syrt_ldivmod((s64)a, (s64)b, &sr) != (s64)a / (s64)b || sr != (s64)a % (s64)b) bad++; }
    if (b32) { if (syrt___aeabi_uidiv(a32, b32) != a32 / b32) bad++;
      u64 qr = syrt___aeabi_uidivmod(a32, b32); if ((u32)qr != a32 / b32 || (u32)(qr >> 32) != a32 % b32) bad++; }
    if (b32 && !(sa == (-2147483647 - 1) && sb == -1)) {
      if (syrt___aeabi_idiv(sa, sb) != sa / sb) bad++;
      u64 qr = syrt___aeabi_idivmod(sa, sb); if ((s32)qr != sa / sb || (s32)(qr >> 32) != sa % sb) bad++; }
    int sh = (int)(b & 63);
    if (syrt___aeabi_llsl(a, sh) != a << sh || syrt___aeabi_llsr(a, sh) != a >> sh ||
        syrt___aeabi_lasr((s64)a, sh) != (s64)a >> sh) bad++;
    if (syrt___aeabi_lmul(a, b) != a * b) bad++;
    if (syrt___aeabi_lcmp((s64)a, (s64)b) != (((s64)a > (s64)b) - ((s64)a < (s64)b))) bad++;
    if (syrt___aeabi_ulcmp(a, b) != ((a > b) - (a < b))) bad++;
  }
  /* division by zero: quotient 0, remainder the dividend (the Symbian runtime's __aeabi_[l]div0 returns 0) */
  u64 r; if (syrt_syrt_udivmod64(7, 0, &r) != 0 || r != 7 || syrt___aeabi_uidiv(7, 0) != 0) bad++;
  printf("%d\n", bad); return 0; }
'''

    def test_helpers_match_host_arithmetic(self):
        with tempfile.TemporaryDirectory() as t:
            h = Path(t) / 'h.c'; h.write_text(self.HARNESS)
            exe = Path(t) / 'h'
            run(['clang', '-O1', '-DSYRT_HOST_TEST', '-o', exe, h, CLANG_DIR / 'rt/aeabi_rt.c'])
            self.assertEqual(run([exe]).strip(), '0')

    def test_arm_helpers_are_self_contained(self):
        """A raw blob links the helpers with --no-undefined: they must not call each other's EABI names
        through libgcc or import anything (abort.c, which imports from EUSER, is a separate member)."""
        with tempfile.TemporaryDirectory() as t:
            o = Path(t) / 'rt.o'
            run(['clang', '-c', '--target=arm-none-eabi', '-march=armv5t', '-marm', '-mfloat-abi=soft', '-O2',
                 '-ffreestanding', '-fno-builtin', '-o', o, CLANG_DIR / 'rt/aeabi_rt.c'])
            self.assertEqual(run(['llvm-nm', '-u', o]).strip(), '')


@unittest.skipUnless(HAVE_TOOLS, 'needs clang')
class EhabiRuntime(unittest.TestCase):
    """tools/clang/rt/ehabi.c, the template's personality, as fixed for the phone's drtaeabi.dll."""
    def test_ucb_layout_matches_the_ehabi(self):
        """Bug: barrier_cache.bitpattern[4] put pr_cache at 0x44; drtaeabi keeps fnstart/ehtp at 0x48/0x4c
        (the LSDA pointer was read from the wrong word: USER 0 from abort())."""
        with tempfile.TemporaryDirectory() as t:
            c = Path(t) / 'o.c'
            c.write_text('#include "%s"\n'
                         '_Static_assert(__builtin_offsetof(_Unwind_Control_Block, barrier_cache) == 0x20, "b");\n'
                         '_Static_assert(__builtin_offsetof(_Unwind_Control_Block, cleanup_cache) == 0x38, "c");\n'
                         '_Static_assert(__builtin_offsetof(_Unwind_Control_Block, pr_cache) == 0x48, "p");\n'
                         % (CLANG_DIR / 'rt/ehabi.c'))
            run(['clang', '-fsyntax-only', '--target=arm-none-eabi', '-ffreestanding', c])

    def test_personality_sets_r12_and_selector_and_never_begins_the_catch(self):
        """Bugs: r12 (the UCB for the accessors) never set (drtaeabi does not: null fault); __cxa_begin_catch
        called by the personality as well as the landing pad (_Unwind_Complete twice: USER-EXEC 3); r1 (the
        landing pad's selector) unset; frames not unwound before _URC_CONTINUE_UNWIND."""
        src = (CLANG_DIR / 'rt/ehabi.c').read_text()
        body = src[src.index('int __gxx_personality_v0'):src.index('int __gcc_personality_v0')]
        self.assertIn('vrs_set(ctx, 12, (uint32_t)ucb);', body)
        self.assertNotIn('__cxa_begin_catch(', body)
        self.assertIn('vrs_set(ctx, 1, ucb->barrier_cache.bitpattern[2]);', body)
        self.assertRegex(body, r'__gnu_unwind_frame\(ucb, ctx\) != _URC_OK\)\s+return _URC_FAILURE;\s+'
                               r'return _URC_CONTINUE_UNWIND;')

    def test_first_unwind_word_has_three_opcodes(self):
        """Bug: bytes_left = 2 dropped the third opcode byte of the first word."""
        src = (CLANG_DIR / 'rt/ehabi.c').read_text()
        self.assertRegex(src, r's\.bytes_left = 3;')

    def test_type_entries_decode_as_got_relative(self):
        """Bug: the TARGET2 type entry (ld.lld: GOT-relative) was read as an absolute pointer under the absptr
        encoding byte: catch (XLeaveException&) never matched, TRAP's catch (...) panicked USER 0."""
        src = (CLANG_DIR / 'rt/ehabi.c').read_text()
        fn = src[src.index('static uint32_t get_ttype_entry'):]
        fn = fn[:fn.index('\n}\n')]
        self.assertIn('return *(const uint32_t *)(entry + off);', fn)


@unittest.skipUnless(HAVE_TOOLS and HAVE_SDK, 'needs clang, ld.lld and the S60 3rd FP1 SDK')
class ConverterAndDriver(unittest.TestCase):
    """E32 images from tiny ld.lld links (tools/clang/symbian-clang.sh, patches/elf2e32_next/0003)."""
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        t = cls.dir = Path(cls.tmp.name)
        (t / 'startup.s').write_text('''
	.text
	.arm
	.global _E32Startup
_E32Startup:
	tst	pc, #0
	b	1f
	.word	0
	.word	0
1:	bl	_ZN4User9InvariantEv		@ an import through the PLT (R_ARM_JUMP_SLOT)
	ldr	r0, 2f
	bl	_ZN4User5LeaveEi
	ldr	r0, 3f
	bx	lr
2:	.word	text_string			@ a literal pointer into code (R_ARM_RELATIVE, symbol 0)
3:	.word	"Image$$ER_RO$$Limit"		@ one past the code segment
	.section .rodata
text_string:
	.asciz	"x"
''')
        euser = SDK / 'release/armv5/lib/euser.dso'
        cls.ord = dso_ordinals(euser)
        driver('sc_cxxflags "%s" symbian_os_v9.2.hrh -D__EXE__\n'
               'sc_cc startup.o startup.s --target=arm-none-eabi -march=armv5t -marm\n'
               'sc_link exe t.elf "t{000a0000}[e0001234].exe" _E32Startup startup.o -- euser\n'
               'sc_e32 t.elf t.exe --targettype=EXE --uid1=0x1000007a --uid2=0 --uid3=0xE0001234 --sid=0xE0001234'
               ' --vid=0 --capability=None --heap=0x1000,0x10000 --stack=0x2000' % SDK, t)
        cls.e32 = E32(t / 't.exe')

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_plt_imports_are_read(self):
        """Bug: DT_PLTRELSZ was not recorded, so ld.lld's separate .rel.plt (the JUMP_SLOT imports) was skipped:
        an empty import table."""
        imps = self.e32.imports()
        self.assertEqual(sorted(o for _, o, _ in imps['euser{000a0000}[100039e5].dll']),
                         sorted([self.ord['_ZN4User9InvariantEv'], self.ord['_ZN4User5LeaveEi']]))

    def test_import_dll_name_is_the_dsos_version_definition(self):
        """Bug: the DLL was named by the DSO's SONAME (euser{000a0000}.dso), not euser{000a0000}[100039e5].dll."""
        self.assertEqual(list(self.e32.imports()), ['euser{000a0000}[100039e5].dll'])

    def test_jump_slot_word_is_not_an_addend(self):
        """Bug: the lazy-binding PLT0 address in a .got.plt slot became the import's addend."""
        for _, _, addend in self.e32.imports()['euser{000a0000}[100039e5].dll']:
            self.assertEqual(addend, 0)

    def test_relative_relocations_are_typed_by_target(self):
        """Bug: R_ARM_RELATIVE against symbol 0 became KInferredRelocType, which the 9.2 loader misapplies (the
        boot hook's TPtrC16 literal pointed into another process: USER 11); one past the code's end is text."""
        types = [ty for _, ty in self.e32.code_relocs()]
        self.assertTrue(types)
        self.assertEqual(set(types), {1})

    def test_exe_has_no_exports_and_no_data(self):
        """An EXE exports nothing (version script local: *), and .dynamic stays out of the data segment
        (symbian.ld): no writable data in an image that has none."""
        self.assertEqual(self.e32.export_count, 0)
        self.assertEqual(self.e32.data_size, 0)

    def test_exception_descriptor_present_with_prel31_flag(self):
        """Bugs: no Symbian$$CPP$$Exception$$Descriptor (drtaeabi found no tables: USER-EXEC 3); the RO base was
        an absolute symbol (never relocated); bit 0 of the RO base word clear (RVCT's base-relative tables)."""
        self.assertTrue(self.e32.exc_desc & 1)
        off = self.e32.exc_desc & ~1
        ro_base = self.e32.word(off + 8)
        self.assertEqual(ro_base, self.e32.code_base + 1)
        relocated = {o for o, _ in self.e32.code_relocs()}
        self.assertLessEqual({off, off + 4, off + 8, off + 12}, relocated)

    def test_unknown_import_is_an_error(self):
        """0001 dropped an import no DSO exports: a broken image instead of a build error."""
        t = self.dir
        (t / 'bad.s').write_text('\t.text\n\t.global _E32Startup\n_E32Startup:\n\tbl no_such_function\n\tbx lr\n')
        with self.assertRaises(AssertionError):
            driver('sc_cxxflags "%s" symbian_os_v9.2.hrh\nsc_cc bad.o bad.s --target=arm-none-eabi\n'
                   'sc_link exe bad.elf "b{000a0000}[e0001235].exe" _E32Startup bad.o -- euser\n'
                   'sc_e32 bad.elf bad.exe --targettype=EXE --uid1=0x1000007a --uid2=0 --uid3=0xE0001235'
                   ' --sid=0xE0001235 --vid=0 --capability=None' % SDK, t)

    def test_dll_exports_and_imports_resolve(self):
        """Bug: a DLL's export version script gave ld.lld output a .gnu.version_d; the converter then took the DLL
        itself as every import's source (Can't open file ...uiprobe{000a0000}[e0001dd0].dll)."""
        t = self.dir
        (t / 'd.s').write_text('\t.text\n\t.global _E32Dll\n_E32Dll:\n\tmov r0, #0\n\tbx lr\n'
                               '\t.global exported_fn\n\t.type exported_fn, %function\nexported_fn:\n'
                               '\tb _ZN4User9InvariantEv\n')
        (t / 'd.def').write_text('EXPORTS\n\texported_fn @ 1 NONAME\n')
        (t / 'd.vers').write_text('D { global: exported_fn; local: *; };\n')
        driver('sc_cxxflags "%s" symbian_os_v9.2.hrh\nsc_cc d.o d.s --target=arm-none-eabi\n'
               'sc_link dll d.elf "d{000a0000}[e0001236].dll" _E32Dll --exports d.vers d.o -- euser\n'
               'sc_e32 d.elf d.dll --targettype=DLL --uid1=0x10000079 --uid2=0x1000008d --uid3=0xE0001236'
               ' --sid=0xE0001236 --vid=0 --capability=None --definput=d.def --dso=d.dso' % SDK, t)
        e = E32(t / 'd.dll')
        self.assertEqual(e.export_count, 1)
        self.assertEqual(list(e.imports()), ['euser{000a0000}[100039e5].dll'])


@unittest.skipUnless(HAVE_TOOLS and HAVE_SDK, 'needs clang and the S60 3rd FP1 SDK')
class SdkHeaders(unittest.TestCase):
    def test_biditext_wrapper_leaves_the_class_usable(self):
        """biditext.h line 12 (`enum CGraphicsContext::TTextAlign;`) is rejected by clang; the wrapper in
        tools/clang/sdkshim compiles it unchanged and CGraphicsContext stays the class afterwards."""
        with tempfile.TemporaryDirectory() as t:
            c = Path(t) / 'b.cpp'
            c.write_text('#include <biditext.h>\nCGraphicsContext::TTextAlign a = CGraphicsContext::ELeft;\n'
                         'int f(CGraphicsContext* g) { return g != 0; }\n')
            driver('sc_cxxflags "%s" symbian_os_v9.2.hrh\n"$SC_CLANG" -fsyntax-only "${SC_CXXFLAGS[@]}" b.cpp' % SDK, t)


@unittest.skipUnless(HAVE_TOOLS, 'needs clang and ld.lld')
class NosStandin(unittest.TestCase):
    def test_clang_rebuild_reproduces_the_committed_code(self):
        """src/qemu-ngage/nos-standin/build-clang.sh (clang + ld.lld) makes the same stub bytes and symbols as the
        committed headers from build.sh (GCC 14), less GNU ld's own __data_start/_edata."""
        def strip(text):
            return [l for l in text.splitlines()
                    if not l.startswith('/*') and '___data_start' not in l and '__edata' not in l]
        with tempfile.TemporaryDirectory() as t:
            ns = Path(t) / 'qemu-ngage/nos-standin'; hw = Path(t) / 'qemu-ngage/hw/arm'
            shutil.copytree(ROOT / 'src/qemu-ngage/nos-standin', ns); hw.mkdir(parents=True)
            run(['bash', ns / 'build-clang.sh'])
            made = sorted(p.name for p in hw.iterdir())
            self.assertEqual(len(made), 9)
            for name in made:
                self.assertEqual(strip((hw / name).read_text()),
                                 strip((ROOT / 'src/qemu-ngage/hw/arm' / name).read_text()), name)


if __name__ == '__main__':
    unittest.main()

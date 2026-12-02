#!/usr/bin/env python3
"""tools/hosted/arm64/insn_census.py (hosted-arm64 P0.2): classifier edge cases, recursive descent on a tiny
synthetic image, and a cross-check of the classifier against llvm-objdump (skipped when clang/llvm-objdump are
missing). Plain unittest: python3 tests/hosted_arm64_census_test.py
"""
import os
import re
import shutil
import subprocess
import struct
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'hosted', 'arm64'))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import insn_census as ic  # noqa: E402

ARM = [
    # data processing, every shifter form
    (0xE2810001, 'arm.dp.add.imm'),          # add r0, r1, #1
    (0xE0810002, 'arm.dp.add.reg'),          # add r0, r1, r2
    (0xE0810102, 'arm.dp.add.shimm'),        # add r0, r1, r2, lsl #2
    (0xE0810312, 'arm.dp.add.shreg'),        # add r0, r1, r2, lsl r3
    (0xE1A00062, 'arm.dp.mov.rrx'),          # mov r0, r2, rrx
    (0xE1B0F00E, 'arm.dp_s_pc'),             # movs pc, lr (exception return)
    (0xE3500000, 'arm.dp.cmp.imm'),
    # exclusives, swap
    (0xE1910F9F, 'arm.ldrex'), (0xE1820F91, 'arm.strex'),
    (0xE1B10F9F, 'arm.ldrexd'), (0xE1A20F90, 'arm.strexd'),
    (0xE1D10F9F, 'arm.ldrexb'), (0xE1E20F91, 'arm.strexh'),
    (0xF57FF01F, 'arm.clrex'),
    (0xE1020091, 'arm.swp'), (0xE1420091, 'arm.swpb'),
    # VFP
    (0xEC900B04, 'vfp.vldm'), (0xED2D0A02, 'vfp.vstm'), (0xED900B00, 'vfp.vldr'), (0xED800A01, 'vfp.vstr'),
    (0xEE000A10, 'vfp.vmov.core_s'), (0xEC510B10, 'vfp.vmov.2core'), (0xEEF1FA10, 'vfp.vmrs'),
    (0xEEE10A10, 'vfp.vmsr'), (0xEE300A81, 'vfp.vadd'), (0xEE210B02, 'vfp.vmul'), (0xEEB10BC1, 'vfp.vsqrt'),
    (0xEEB70A00, 'vfp3.vmov_imm'), (0xEEB40AC1, 'vfp.vcmp'), (0xEEB80AC0, 'vfp.vcvt.int2f'),
    # CLZ, odd SBO bits
    (0xE16F0F11, 'arm.clz'), (0xE1600F11, 'arm.clz_oddsbo'), (0xE12FFF1E, 'arm.bx'), (0xE120001E, 'arm.bx_oddsbo'),
    # svc, bkpt, udf
    (0xEF000001, 'arm.svc'), (0xEF800010, 'arm.svc'), (0xE1200070, 'arm.bkpt'), (0xE7F000F0, 'arm.udf'),
    # NEON and ARMv7-only
    (0xF2220844, 'neon.dp'), (0xF420078F, 'neon.ldst'),
    (0xE3010234, 'arm.movw'), (0xE3410234, 'arm.movt'), (0xE7E10052, 'arm.ubfx'), (0xE7C10012, 'arm.bfi'),
    (0xF57FF05F, 'arm.dmb'), (0xF57FF04F, 'arm.dsb'), (0xF57FF06F, 'arm.isb'), (0xE0610392, 'arm.mls'),
    # v5TE / v6
    (0xF5D0F000, 'arm.pld'), (0xE1C200D8, 'arm.ldrd.imm'), (0xE1C200F8, 'arm.strd.imm'), (0xE1600380, 'arm.smul_xy'),
    (0xE1010050, 'arm.qaddsub'), (0xE6EF0071, 'arm.media.extend'), (0xE6BF0F31, 'arm.media.rev'),
    (0xE0410392, 'arm.umaal'), (0xE320F000, 'arm.hint'), (0xE320F003, 'arm.hint'),
    # privileged / mode
    (0xF1080080, 'arm.cps'), (0xE128F000, 'arm.msr.flags'), (0xE121F000, 'arm.msr.ctl'), (0xE12FF004, 'arm.msr.ctl'),
    (0xE14F0000, 'arm.mrs.spsr'), (0xE10F0000, 'arm.mrs.cpsr'), (0xE8FD8000, 'arm.ldm.excret'),
    (0xE8DD0003, 'arm.ldm.user'), (0xE8BD8010, 'arm.ldm'), (0xE92D4010, 'arm.stm'), (0xF1010200, 'arm.setend'),
    # CP15
    (0xEE070FBA, 'cp15.barrier.dmb'), (0xEE070F9A, 'cp15.barrier.dsb'), (0xEE070F95, 'cp15.barrier.isb'),
    (0xEE1D0F70, 'cp15.tpidr.mrc3'), (0xEE110F10, 'cp15.mrc.c1.c0.0.0'),
    # loads/stores
    (0xE59F0008, 'arm.ldr.imm'), (0xE7910102, 'arm.ldr.regsh'), (0xE5D10000, 'arm.ldrb.imm'),
    (0xE4B10004, 'arm.ldrt.imm'), (0xE1D100B2, 'arm.ldrh.imm'),
    (0xEA000000, 'arm.b'), (0xEB000000, 'arm.bl'), (0xFA000000, 'arm.blx_imm'), (0xE12FFF30, 'arm.blx_reg'),
    (0xF0000000, 'arm.undef'),
]

THUMB = [
    (0x1C08, 'thumb.addsub_imm3'), (0x1888, 'thumb.addsub_reg'), (0x0088, 'thumb.shift_imm'),
    (0x2001, 'thumb.mov_imm8'), (0x2800, 'thumb.cmp_imm8'), (0x4008, 'thumb.alu.and'), (0x4348, 'thumb.alu.mul'),
    (0x4608, 'thumb.hi.mov_lolo'), (0x46F7, 'thumb.hi.mov'), (0x4770, 'thumb.bx'), (0x4780, 'thumb.blx_reg'),
    (0x4771, 'thumb.bx_oddsbz'), (0x4508, 'thumb.hi.cmp_lolo'), (0x4800, 'thumb.ldr_lit'), (0x5808, 'thumb.ldr.reg'),
    (0x6808, 'thumb.ldr.imm5'), (0x7808, 'thumb.ldrb.imm5'), (0x8808, 'thumb.ldrh.imm5'), (0x9801, 'thumb.ldr.sp'),
    (0xA001, 'thumb.add_pc'), (0xB082, 'thumb.adjust_sp'), (0xB510, 'thumb.push'), (0xBD10, 'thumb.pop'),
    (0xB2C0, 'thumb.extend'), (0xBA00, 'thumb.rev'), (0xBA40, 'thumb.rev16'), (0xBAC0, 'thumb.revsh'),
    (0xB650, 'thumb.setend'), (0xB662, 'thumb.cps'), (0xBE00, 'thumb.bkpt'), (0xC803, 'thumb.ldmia'),
    (0xD001, 'thumb.bcond'), (0xDE00, 'thumb.udf'), (0xDF01, 'thumb.svc'), (0xE000, 'thumb.b'),
    (0xB100, 'thumb.cbz'), (0xBF00, 'thumb.hint'), (0xBF18, 'thumb.it'),
]


class Classifier(unittest.TestCase):
    def test_arm(self):
        for w, want in ARM:
            self.assertEqual(ic.arm_class(w), want, '%08x' % w)

    def test_thumb16(self):
        for h, want in THUMB:
            self.assertEqual(ic.thumb_class(h)[0], want, '%04x' % h)

    def test_thumb_pairs(self):
        self.assertEqual(ic.thumb_class(0xF000, 0xF800), ('thumb.bl', 4))
        self.assertEqual(ic.thumb_class(0xF7FF, 0xEFFE), ('thumb.blx_imm', 4))
        self.assertEqual(ic.thumb_class(0xF000, 0xE801)[0], 'thumb2.32')     # BLX suffix with bit 0 set
        self.assertEqual(ic.thumb_class(0xF000, 0x8000), ('thumb2.32', 4))   # b.w / Thumb-2 branch
        self.assertEqual(ic.thumb_class(0xE92D, 0x4FF0), ('thumb2.32', 4))   # push.w
        # a lone 11111 halfword (ldr.w in Thumb-2, "bl lr+off" in v4T) counts as Thumb-2
        self.assertEqual(ic.thumb_class(0xF8D0, 0x0000), ('thumb2.32', 4))
        self.assertEqual(ic.thumb_class(0xF8D0)[0], 'thumb.bl_suffix_alone')      # at the end of the code
        self.assertTrue(ic.KEY['thumb2']('thumb.bl_suffix_alone'))

    def test_isa_groups_and_keys(self):
        self.assertEqual(ic.isa_group('vfp.vadd'), 'VFP')
        self.assertEqual(ic.isa_group('thumb.push'), 'Thumb')
        self.assertEqual(ic.isa_group('arm.swp'), 'ARM')
        self.assertEqual(ic.isa_group('neon.dp'), 'other')
        self.assertEqual(ic.isa_group('thumb2.32'), 'other')
        self.assertTrue(ic.KEY['v7_only']('arm.movw'))
        self.assertTrue(ic.KEY['v7_only']('arm.dmb'))
        self.assertFalse(ic.KEY['v7_only']('arm.ldrexb'))
        self.assertTrue(ic.implausible('arm.cps'))
        self.assertFalse(ic.implausible('arm.swp'))


def _image(words_arm, thumb_halves, base=0x1000):
    """ARM words, then Thumb halfwords"""
    return struct.pack('<%dI' % len(words_arm), *words_arm) + struct.pack('<%dH' % len(thumb_halves), *thumb_halves), base


class Descent(unittest.TestCase):
    def setUp(self):
        arm = [
            0xE59F0010,   # 00 ldr r0, [pc, #0x10]   -> literal at 0x18
            0xE3500000,   # 04 cmp r0, #0
            0x012FFF1E,   # 08 bxeq lr               conditional return: falls through
            0xFA000003,   # 0c blx 0x20 (Thumb)
            0xE8BD8010,   # 10 pop {r4, pc}          end of the path
            0xF2220844,   # 14 NEON word: nothing reaches it
            0xE7F000F0,   # 18 literal (an udf if decoded)
            0x00000000,   # 1c
        ]
        thumb = [
            0xB510,       # 20 push {r4, lr}
            0x2800,       # 22 cmp r0, #0
            0xD000,       # 24 beq 0x28
            0x2001,       # 26 movs r0, #1            fall-through of the conditional branch
            0xBD10,       # 28 pop {r4, pc}
            0xDE00,       # 2a udf: never reached
        ]
        self.code, self.base = _image(arm, thumb)

    def test_reached(self):
        r = ic.census_module(self.code, self.base, [(self.base, False)], [])
        self.assertEqual(r['reached'], {
            'arm.ldr.imm': 1, 'arm.dp.cmp.imm': 1, 'arm.bx': 1, 'arm.blx_imm': 1, 'arm.ldm': 1,
            'thumb.push': 1, 'thumb.cmp_imm8': 1, 'thumb.bcond': 1, 'thumb.mov_imm8': 1, 'thumb.pop': 1})
        self.assertEqual(r['arm_bytes'], 20)
        self.assertEqual(r['thumb_bytes'], 10)
        self.assertEqual(r['unknown_reached'], [])
        # the sweep sees what descent does not
        self.assertEqual(r['sweep_arm'].get('neon.dp'), 1)
        self.assertEqual(r['sweep_arm'].get('arm.udf'), 1)
        self.assertEqual(r['sweep_thumb'].get('thumb.udf'), 1)

    def test_literal_never_decoded_from_pointer(self):
        # a pointer root at the literal word must not decode it (it is marked as data by the ldr)
        r = ic.census_module(self.code, self.base, [(self.base, False)], [(self.base + 0x18, False)])
        self.assertNotIn('arm.udf', r['reached'])
        # an implausible pointer root (NEON word) is dropped as a whole
        r = ic.census_module(self.code, self.base, [(self.base, False)], [(self.base + 0x14, False)])
        self.assertNotIn('neon.dp', r['reached'])

    def test_arm_switch_add_pc(self):
        arm = [
            0xE3500002,   # 00 cmp r0, #2
            0x908FF100,   # 04 addls pc, pc, r0, lsl #2
            0xEA000002,   # 08 b 0x18 (default)
            0xEA000002,   # 0c b 0x1c   case 0
            0xEA000002,   # 10 b 0x20   case 1
            0xEA000002,   # 14 b 0x24   case 2
            0xE12FFF1E,   # 18 bx lr
            0xE12FFF1E,   # 1c
            0xE12FFF1E,   # 20
            0xE12FFF1E,   # 24
        ]
        code, base = _image(arm, [])
        r = ic.census_module(code, base, [(base, False)], [])
        self.assertEqual(r['reached']['arm.b'], 4)
        self.assertEqual(r['reached']['arm.bx'], 4)
        self.assertEqual(r['switch'], {'arm_add_pc': 1})
        self.assertEqual(r['unresolved_count'], 0)

    def test_gnu_thumb_case_uqi(self):
        # caller: cmp r0,#1; bhi +; bl helper; table bytes [2, 3]; cases at lr+4, lr+6
        helper = [0x4675 & 0xFFFF, 0x0000]
        # __gnu_thumb1_case_uqi: mov r12,r1; mov r1,lr; lsrs r1,#1; lsls r1,#1; ldrb r1,[r1,r0]; lsls r1,#1;
        # add lr,lr,r1; mov r1,r12; bx lr
        helper = [0x468C, 0x4671, 0x0849, 0x0049, 0x5C09, 0x0049, 0x448E, 0x4661, 0x4770, 0x46C0, 0x46C0, 0x46C0]
        caller = [
            0x2801,       # 00 cmp r0, #1
            0xD806,       # 02 bhi 0x12
            0xF000, 0xF808,   # 04 bl 0x18 (helper)
            0x0302,       # 08 table: bytes 02 03 -> 0x08+4=0x0c, 0x08+6=0x0e
            0x46C0,       # 0a pad
            0x4770,       # 0c case 0: bx lr
            0x4770,       # 0e case 1: bx lr
            0x46C0, 0x46C0,   # 10
            0x4770,       # 12 default
            0x46C0, 0x46C0,   # 14
        ]
        code, base = _image([], caller + helper)
        r = ic.census_module(code, base, [(base, True)], [])
        self.assertEqual(r['switch'], {'gnu_uqi': 1})
        self.assertEqual(r['reached']['thumb.bx'], 4)          # case 0, case 1, default, helper
        self.assertNotIn('thumb.shift_imm.table', r['reached'])
        self.assertEqual(r['unknown_reached'], [])

    def test_rvct_switch8_thumb(self):
        # Thumb caller: blx helper; table: n=1 (largest index; index > n takes entry n), offsets 3, 4 in halfwords
        # from the table start
        thumb = [
            0xF000, 0xE808,   # 00 blx 0x14 (ARM helper)
            0x0301,           # 04 table: n=1, entry0=3
            0x0504,           # 06 entry1=4, then a byte nobody reads
            0x46C0,           # 08 pad
            0x4770,           # 0a case 0 (0x04 + 2*3)
            0x4770,           # 0c case 1
            0x4770,           # 0e not reached
            0x46C0, 0x46C0,   # 10
        ]
        helper = [0xE55EC001, 0xE153000C, 0x37DE3003, 0x27DE300C, 0xE08EC083, 0xE12FFF1C]
        code = struct.pack('<10H', *thumb) + struct.pack('<6I', *helper)
        r = ic.census_module(code, 0x1000, [(0x1000, True)], [])
        self.assertEqual(r['switch'], {'rvct_switch8': 1})
        self.assertEqual(r['reached']['thumb.bx'], 2)
        self.assertNotIn('thumb2.32', r['reached'])
        self.assertEqual(r['reached']['arm.bx'], 1)        # bx r12 of the helper: an unresolved jump
        self.assertEqual(r['unresolved_count'], 1)

    def test_arm_veneer_constant(self):
        arm = [
            0xE59FC000,   # 00 ldr r12, [pc]  -> 0x08
            0xE12FFF1C,   # 04 bx r12
            0x00001011,   # 08 .word 0x1010 | 1 (Thumb)
            0x00000000,   # 0c
            0x47704770,   # 10 Thumb: bx lr
        ]
        code, base = _image(arm, [])
        r = ic.census_module(code, base, [(base, False)], [])
        self.assertEqual(r['notes'].get('jump_local'), 1)
        self.assertEqual(r['reached'].get('thumb.bx'), 1)


class Summary(unittest.TestCase):
    def test_worker_isa_tags_reach_the_summary(self):
        # bug 2026-12-01: refined class names (arm.dp.<op>.<form>, vfp.*) were tagged only in the worker processes,
        # so the parent's summary put 1.3 M plain ARM instructions of the N95 under "other"
        name = 'arm.dp.zzz_only_in_worker.imm'
        m = ic.census_module(struct.pack('<2I', 0xE12FFF1E, 0), 0x1000, [(0x1000, False)], [])
        m.update({'name': 'x.dll', 'origin': 'xip@0x1000', 'kind': 'xip', 'side': 'user', 'text_bytes': 8})
        m['reached'][name] = 1
        m['examples'][name] = [[0, 's']]
        m['isa'][name] = 'v4'
        s = ic.summarize([m], {}, [], 0, 'test')
        self.assertEqual(s['by_isa'], {'ARM': 2})


class Encodings(unittest.TestCase):
    """--encodings (P2 decoder coverage): distinct reached encodings per class, user side only"""

    def test_distinct_encodings_per_class(self):
        # Thumb: movs r0, #1; movs r0, #1; bl +0; bx lr  (the bl pair is one T32 raw value)
        code = struct.pack('<6H', 0x2001, 0x2001, 0xF000, 0xF800, 0x4770, 0)
        ic.COLLECT_ENCODINGS = True
        try:
            m = ic.census_module(code, 0x1000, [(0x1000, True)], [])
        finally:
            ic.COLLECT_ENCODINGS = False
        enc = {c: (i, v) for c, (i, v) in m['enc'].items()}
        self.assertEqual(enc['thumb.mov_imm8'], ('T', [0x2001]))
        self.assertEqual(enc['thumb.bl'], ('T32', [0xF000F800]))
        k = ic.census_module(struct.pack('<2I', 0xE12FFF1E, 0), 0x1000, [(0x1000, False)], [])
        self.assertNotIn('enc', k)                  # off by default: the census JSON keeps its shape
        m.update(side='user')
        kern = dict(m, side='kernel', enc={'arm.kernel_only': ['A', [1]]})
        out = ic.merge_encodings([m, kern], 'test')
        self.assertNotIn('arm.kernel_only', out['classes'])
        self.assertEqual(out['classes']['thumb.bl'], {'isa': 'T32', 'enc': [0xF000F800]})
        self.assertNotIn('enc', m)


class LlvmCrossCheck(unittest.TestCase):
    """the classifier against llvm-objdump on code assembled by clang (a disassembler as test oracle)"""

    SRC = {
        ('armv6k-none-eabi', '-mfpu=vfpv2'): '''.syntax unified
.arm
add r0, r1, #1
add r0, r1, r2, lsl r3
mov r0, r2, rrx
swp r0, r1, [r2]
swpb r0, r1, [r2]
ldrex r0, [r1]
strexd r0, r2, r3, [r1]
ldrexh r0, [r1]
clrex
clz r0, r1
svc #0x800010
bkpt #1
ldrd r0, r1, [r2, #8]
smulbb r0, r0, r3
uxtb r0, r1
rev r0, r1
umaal r0, r1, r2, r3
cpsid i
setend be
pld [r0]
mcr p15, 0, r0, c7, c10, 5
mrc p15, 0, r0, c13, c0, 3
vldmia r0, {d0-d1}
vpush {s0-s1}
vldr d0, [r0]
vmov s0, r0
vmov r0, r1, d0
vmrs APSR_nzcv, fpscr
vadd.f32 s0, s1, s2
vmul.f64 d0, d1, d2
vsqrt.f64 d0, d1
vcvt.f32.s32 s0, s0
.thumb
adds r0, r1, #0
mov r0, r1
push {r4, lr}
bl 1f
1: blx 2f
.arm
2: nop
.thumb
svc #1
uxtb r0, r0
rev16 r0, r1
bkpt #0
''',
        ('armv7a-none-eabi', '-mfpu=neon'): '''.syntax unified
.arm
movw r0, #0x1234
movt r0, #0x1234
ubfx r0, r2, #0, #2
dmb ish
vadd.i32 q0, q1, q2
vld1.32 {d0}, [r0]
vmov.f32 s0, #1.0
.thumb
cbz r0, 1f
1: ldr.w r0, [r0]
it eq
moveq r0, r0
push.w {r4-r11, lr}
''',
    }

    EXPECT = {   # llvm mnemonic prefix -> our class
        'add': 'arm.dp.add', 'mov': None, 'movs': None, 'rrx': 'arm.dp.mov.rrx', 'swp': 'arm.swp', 'swpb': 'arm.swpb', 'ldrex': 'arm.ldrex',
        'strexd': 'arm.strexd', 'ldrexh': 'arm.ldrexh', 'clrex': 'arm.clrex', 'clz': 'arm.clz', 'svc': None,
        'bkpt': None, 'ldrd': 'arm.ldrd.imm', 'smulbb': 'arm.smul_xy', 'uxtb': None, 'rev': 'arm.media.rev',
        'umaal': 'arm.umaal', 'cpsid': 'arm.cps', 'setend': 'arm.setend', 'pld': 'arm.pld',
        'mcr': 'cp15.barrier.dmb', 'mrc': 'cp15.tpidr.mrc3', 'vldmia': 'vfp.vldm', 'vpush': 'vfp.vstm',
        'vldr': 'vfp.vldr', 'vmrs': 'vfp.vmrs', 'vadd.f32': 'vfp.vadd', 'vmul.f64': 'vfp.vmul',
        'vsqrt.f64': 'vfp.vsqrt', 'vcvt.f32.s32': 'vfp.vcvt.int2f', 'adds': 'thumb.addsub_imm3', 'push': None,
        'bl': 'thumb.bl', 'blx': 'thumb.blx_imm', 'nop': None, 'rev16': 'thumb.rev16',
        'movw': 'arm.movw', 'movt': 'arm.movt', 'ubfx': 'arm.ubfx', 'dmb': 'arm.dmb', 'vadd.i32': 'neon.dp',
        'vld1.32': 'neon.ldst', 'vmov.f32': 'vfp3.vmov_imm', 'cbz': 'thumb.cbz', 'ldr.w': 'thumb2.32',
        'it': 'thumb.it', 'moveq': None, 'push.w': 'thumb2.32', 'vmov': 'vfp.vmov',
    }

    @unittest.skipUnless(shutil.which('clang') and shutil.which('llvm-objdump'), 'clang/llvm-objdump missing')
    def test_against_llvm(self):
        seen = 0
        with tempfile.TemporaryDirectory() as d:
            for (triple, fpu), src in self.SRC.items():
                s, o = os.path.join(d, 'x.s'), os.path.join(d, 'x.o')
                with open(s, 'w') as f:
                    f.write(src)
                subprocess.run(['clang', '--target=' + triple, '-mfloat-abi=softfp', fpu, '-c', s, '-o', o], check=True)
                out = subprocess.run(['llvm-objdump', '-d', '--triple=' + triple.split('-')[0], o],
                                     capture_output=True, text=True, check=True).stdout
                # objdump switches to Thumb by the mapping symbols ($t/$a) of the object
                for line in out.splitlines():
                    m = re.match(r'\s*[0-9a-f]+:\s+((?:[0-9a-f]{8})|(?:[0-9a-f]{4}(?: [0-9a-f]{4})?))\s+(\S+)', line)
                    if not m:
                        continue
                    enc, mn = m.group(1), m.group(2)
                    if len(enc) == 8:
                        cls = ic.arm_class(int(enc, 16))
                    else:
                        hs = [int(x, 16) for x in enc.split()]
                        cls = ic.thumb_class(hs[0], hs[1] if len(hs) > 1 else None)[0]
                    want = self.EXPECT.get(mn, self.EXPECT.get(mn.split('.')[0], 'missing:' + mn))
                    self.assertFalse(str(want).startswith('missing'), line)
                    if want is None:      # mnemonics shared by several of our classes: only "not undefined"
                        self.assertFalse(ic.is_undefined(cls), line)
                    else:
                        self.assertTrue(cls.startswith(want), '%s -> %s, want %s' % (line, cls, want))
                    seen += 1
        self.assertGreater(seen, 40)


if __name__ == '__main__':
    unittest.main()

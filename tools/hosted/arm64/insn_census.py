#!/usr/bin/env python3
"""insn_census: which ARM / Thumb / VFP encodings a phone's firmware really executes (hosted-arm64 P0.2).

Static, no phone. For every module of the core ROM (XIP images, read from core_flat + core_json) and every E32
image of the ROFS layers, a recursive descent from known entry points decodes only what is *reached*, so literal
pools and constant data are never counted as instructions. A linear sweep over the same code section (every
word as ARM, every halfword as Thumb) is counted beside it as "decodes", for comparison.

Roots (docs/hosted-eka2/arm64/plan.md 5.4, p0-facts.md "P0.2 instruction census"):
  strong  the module entry point and its export table (exports are validated, see below)
  pointer E32: relocated words (code and data relocations) whose value points into the code section;
          XIP: words of the data section and of the code section (vtables live in the read-only part of the
          code) that point into the code. Export and pointer roots are kept only when a straight walk from them
          reaches a terminator or known code (no zero word, no literal, no rare class), and their closure is undone
          when it reaches a rare/privileged/undefined class [inferred heuristic].
Followed: b/bl/blx imm, fall-through after conditional instructions and calls, ARM/Thumb state from bit 0 and blx,
Thumb `bx pc` veneers, `ldr pc, =target` inside the module, ARM switch tables (`addls pc, pc, rX, lsl #2` and
`ldrls pc, [pc, rX, lsl #2]` bounded by a preceding cmp), the GCC Thumb case helpers (__gnu_thumb1_case_*) and
RVCT's ARM switch8 helper called by blx from Thumb (both recognised by their code). Every other indirect jump is
counted as unresolved. Kernel-side images (ROM flags, .ldd/.pdd) are summarised apart.

  python3 tools/hosted/arm64/insn_census.py [--device ID] [--module NAME] [--json OUT] [--jobs N] [--rofs-limit N]
                                            [--encodings [OUT]]   (distinct reached encodings, decoder coverage)
Paths come from tools/device.py paths. Default JSON: build/hosted/arm64/census-<device>.json (git-ignored).
"""
import argparse
import array
import collections
import json
import multiprocessing
import os
import struct
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(ROOT, 'tools'))

# ============================================================================================ classifier
# ISA tags: v4 v4T v5 v5TE v5J v6 v6K v6T2 v7 vfp2 vfp3 neon t1 t1v5 t1v6 t2 cp undef

DP_OPS = ('and', 'eor', 'sub', 'rsb', 'add', 'adc', 'sbc', 'rsc', 'tst', 'teq', 'cmp', 'cmn', 'orr', 'mov', 'bic', 'mvn')

# (mask, value, class, isa) for cond != 1111, most specific first
ARM_COND = [
    (0x0FFFFFF0, 0x012FFF10, 'arm.bx', 'v4T'),
    (0x0FFFFFF0, 0x012FFF30, 'arm.blx_reg', 'v5'),
    (0x0FFFFFF0, 0x012FFF20, 'arm.bxj', 'v5J'),
    (0x0FF000F0, 0x01200010, 'arm.bx_oddsbo', 'v4T'),
    (0x0FF000F0, 0x01200030, 'arm.blx_reg_oddsbo', 'v5'),
    (0x0FFF0FF0, 0x016F0F10, 'arm.clz', 'v5'),
    (0x0FF000F0, 0x01600010, 'arm.clz_oddsbo', 'v5'),
    (0x0FF000F0, 0x01200070, 'arm.bkpt', 'v5'),
    (0x0FF000F0, 0x01600070, 'arm.smc', 'v6K'),
    (0x0F900FF0, 0x01000050, 'arm.qaddsub', 'v5TE'),
    (0x0FF00090, 0x01000080, 'arm.smla_xy', 'v5TE'),
    (0x0FF000B0, 0x01200080, 'arm.smlaw_y', 'v5TE'),
    (0x0FF000B0, 0x012000A0, 'arm.smulw_y', 'v5TE'),
    (0x0FF00090, 0x01400080, 'arm.smlal_xy', 'v5TE'),
    (0x0FF00090, 0x01600080, 'arm.smul_xy', 'v5TE'),
    (0x0FFF0FFF, 0x010F0000, 'arm.mrs.cpsr', 'v4'),
    (0x0FFF0FFF, 0x014F0000, 'arm.mrs.spsr', 'v4'),
    (0x0FFFFF00, 0x0320F000, 'arm.hint', 'v6K'),          # nop yield wfe wfi sev (msr with no field)
    (0x0FF3FFF0, 0x0120F000, 'arm.msr.flags', 'v4'),      # cpsr_f / cpsr_s: user mode legal
    (0x0FF3F000, 0x0320F000, 'arm.msr.flags', 'v4'),
    (0x0FB0FFF0, 0x0120F000, 'arm.msr.ctl', 'v4'),        # cpsr_c/x or spsr: mode-changing / privileged
    (0x0FB0F000, 0x0320F000, 'arm.msr.ctl', 'v4'),
    (0x0FF00FF0, 0x01000090, 'arm.swp', 'v4'),
    (0x0FF00FF0, 0x01400090, 'arm.swpb', 'v4'),
    (0x0FF00FFF, 0x01900F9F, 'arm.ldrex', 'v6'),
    (0x0FF00FF0, 0x01800F90, 'arm.strex', 'v6'),
    (0x0FF00FFF, 0x01B00F9F, 'arm.ldrexd', 'v6K'),
    (0x0FF00FF0, 0x01A00F90, 'arm.strexd', 'v6K'),
    (0x0FF00FFF, 0x01D00F9F, 'arm.ldrexb', 'v6K'),
    (0x0FF00FF0, 0x01C00F90, 'arm.strexb', 'v6K'),
    (0x0FF00FFF, 0x01F00F9F, 'arm.ldrexh', 'v6K'),
    (0x0FF00FF0, 0x01E00F90, 'arm.strexh', 'v6K'),
    (0x0FE000F0, 0x00000090, 'arm.mul', 'v4'),
    (0x0FE000F0, 0x00200090, 'arm.mla', 'v4'),
    (0x0FF000F0, 0x00400090, 'arm.umaal', 'v6'),
    (0x0FF000F0, 0x00600090, 'arm.mls', 'v6T2'),
    (0x0F8000F0, 0x00800090, 'arm.mul_long', 'v4'),
    (0x0F0000F0, 0x01000090, 'arm.undef_sync', 'undef'),
    (0x0F2000F0, 0x002000B0, 'arm.ldrsth_T', 'v6T2'),     # P=0 W=1 extra load/store: ldrht/strht/ldrsbt/ldrsht
    (0x0F2000D0, 0x002000D0, 'arm.ldrsth_T', 'v6T2'),
    (0x0E1000F0, 0x000000B0, 'arm.strh', 'v4'),
    (0x0E1000F0, 0x001000B0, 'arm.ldrh', 'v4'),
    (0x0E1000F0, 0x000000D0, 'arm.ldrd', 'v5TE'),
    (0x0E1000F0, 0x000000F0, 'arm.strd', 'v5TE'),
    (0x0E1000F0, 0x001000D0, 'arm.ldrsb', 'v4'),
    (0x0E1000F0, 0x001000F0, 'arm.ldrsh', 'v4'),
    (0x0F900010, 0x01000000, 'arm.misc_undef', 'undef'),  # opcode 10xx S=0, not one of the above
    (0x0F900090, 0x01000010, 'arm.misc_undef', 'undef'),
    (0x0E000010, 0x00000000, 'arm.dp', 'v4'),
    (0x0E000090, 0x00000010, 'arm.dp', 'v4'),
    (0x0FF00000, 0x03000000, 'arm.movw', 'v6T2'),
    (0x0FF00000, 0x03400000, 'arm.movt', 'v6T2'),
    (0x0E000000, 0x02000000, 'arm.dp', 'v4'),
    (0x0E000000, 0x04000000, 'arm.ldst', 'v4'),
    (0x0E000010, 0x06000000, 'arm.ldst', 'v4'),
    (0x0FF000F0, 0x07F000F0, 'arm.udf', 'undef'),
    (0x0F800010, 0x06000010, 'arm.media.parallel', 'v6'),
    (0x0FF00030, 0x06800010, 'arm.media.pkh', 'v6'),
    (0x0F8003F0, 0x06800070, 'arm.media.extend', 'v6'),
    (0x0FF00FF0, 0x06800FB0, 'arm.media.sel', 'v6'),
    (0x0FF00FF0, 0x06A00F30, 'arm.media.ssat16', 'v6'),
    (0x0FF00FF0, 0x06E00F30, 'arm.media.usat16', 'v6'),
    (0x0FE00030, 0x06A00010, 'arm.media.ssat', 'v6'),
    (0x0FE00030, 0x06E00010, 'arm.media.usat', 'v6'),
    (0x0FFF0FF0, 0x06BF0F30, 'arm.media.rev', 'v6'),
    (0x0FFF0FF0, 0x06BF0FB0, 'arm.media.rev16', 'v6'),
    (0x0FFF0FF0, 0x06FF0FB0, 'arm.media.revsh', 'v6'),
    (0x0FFF0FF0, 0x06FF0F30, 'arm.rbit', 'v6T2'),
    (0x0F800010, 0x07000010, 'arm.media.mul', 'v6'),
    (0x0FF000F0, 0x07800010, 'arm.media.usad8', 'v6'),
    (0x0FE00070, 0x07A00050, 'arm.sbfx', 'v6T2'),
    (0x0FE00070, 0x07E00050, 'arm.ubfx', 'v6T2'),
    (0x0FE00070, 0x07C00010, 'arm.bfi', 'v6T2'),
    (0x0E000010, 0x06000010, 'arm.media_undef', 'undef'),
    (0x0E000000, 0x08000000, 'arm.ldm', 'v4'),
    (0x0F000000, 0x0A000000, 'arm.b', 'v4'),
    (0x0F000000, 0x0B000000, 'arm.bl', 'v4'),
    (0x0E000000, 0x0C000000, 'cop', 'cp'),
    (0x0F000000, 0x0E000000, 'cop', 'cp'),
    (0x0F000000, 0x0F000000, 'arm.svc', 'v4'),
]

# cond == 1111
ARM_UNCOND = [
    (0xFFF1FE20, 0xF1000000, 'arm.cps', 'v6'),
    (0xFFFFFDFF, 0xF1010000, 'arm.setend', 'v6'),
    (0xFD70F000, 0xF550F000, 'arm.pld', 'v5TE'),
    (0xFFFFFFFF, 0xF57FF01F, 'arm.clrex', 'v6K'),
    (0xFFFFFFF0, 0xF57FF040, 'arm.dsb', 'v7'),
    (0xFFFFFFF0, 0xF57FF050, 'arm.dmb', 'v7'),
    (0xFFFFFFF0, 0xF57FF060, 'arm.isb', 'v7'),
    (0xFE000000, 0xF2000000, 'neon.dp', 'neon'),
    (0xFF100000, 0xF4000000, 'neon.ldst', 'neon'),
    (0xFE5FFFE0, 0xF84D0500, 'arm.srs', 'v6'),
    (0xFE50FFFF, 0xF8100A00, 'arm.rfe', 'v6'),
    (0xFE000000, 0xFA000000, 'arm.blx_imm', 'v5'),
    (0xFFE00000, 0xFC400000, 'arm.cp2.mcrr2', 'v6'),
    (0xFE000000, 0xFC000000, 'arm.cp2.ldc2', 'v5'),
    (0xFF000010, 0xFE000000, 'arm.cp2.cdp2', 'v5'),
    (0xFF000010, 0xFE000010, 'arm.cp2.mcr2', 'v5'),
]

CLASS_ISA = {}


def _buckets(table, cond_bits):
    out = [[] for _ in range(4096)]
    for k in range(4096):
        w = ((k >> 4) << 20) | ((k & 15) << 4) | cond_bits
        bm = 0x0FF000F0
        for m, v, name, isa in table:
            if (w & m & bm) == (v & m & bm):
                out[k].append((m, v, name, isa))
    CLASS_ISA.update({e[2]: e[3] for e in table})
    return out


_BK_COND = _buckets(ARM_COND, 0)
_BK_UNCOND = _buckets(ARM_UNCOND, 0xF0000000)


def _cop(w):
    """coprocessor space: VFP (cp10/cp11), CP15 by operation, others by number"""
    cp = (w >> 8) & 15
    top = (w >> 24) & 15
    load = (w >> 20) & 1
    if cp in (10, 11):
        if top in (0xC, 0xD):
            if (w & 0x0FE00000) == 0x0C400000:
                return ('vfp.vmov.2core', 'vfp2')        # vmov r,r <-> d / two s (mcrr/mrrc)
            if (w & 0x0E000000) == 0x0C000000 and not (w >> 21) & 0xD:   # P=0 U=0 W=0 (not mcrr): undefined
                return ('vfp.undef', 'undef')
            if (w >> 24) & 1 and not (w >> 21) & 1:
                return ('vfp.vldr' if load else 'vfp.vstr', 'vfp2')
            return ('vfp.vldm' if load else 'vfp.vstm', 'vfp2')
        if top == 0xE and not w & 0x10:
            opc = ((w >> 20) & 0xB)                    # bits 23,21,20
            if opc == 0xB:                              # extension space
                if not (w >> 6) & 1:
                    return ('vfp3.vmov_imm', 'vfp3')
                o2 = (w >> 16) & 15
                o3 = (w >> 7) & 1
                ext = {0: 'vabs' if o3 else 'vmov', 1: 'vsqrt' if o3 else 'vneg', 4: 'vcmp', 5: 'vcmp0',
                       7: 'vcvt.f64f32' if o3 else 'undef', 8: 'vcvt.int2f', 12: 'vcvt.f2int', 13: 'vcvt.f2int'}
                name = ext.get(o2)
                if name is None:
                    return ('vfp3.vcvt_fixed' if o2 in (2, 3, 10, 11, 14, 15) else 'vfp.undef',
                            'vfp3' if o2 in (2, 3, 10, 11, 14, 15) else 'undef')
                return ('vfp.' + name, 'vfp2' if name != 'undef' else 'undef')
            o = ((w >> 20) & 8) | ((w >> 19) & 6) | ((w >> 6) & 1)   # bit23, bit21, bit20, bit6
            return ('vfp.' + {0: 'vmla', 1: 'vmls', 2: 'vnmls', 3: 'vnmla', 4: 'vmul', 5: 'vnmul',
                              6: 'vadd', 7: 'vsub', 8: 'vdiv'}.get(o, 'undef'), 'vfp2' if o <= 8 else 'undef')
        if top == 0xE:
            opc1 = (w >> 21) & 7
            if cp == 10 and opc1 == 0:
                return ('vfp.vmov.core_s', 'vfp2')
            if cp == 10 and opc1 == 7:
                return ('vfp.vmrs' if load else 'vfp.vmsr', 'vfp2')
            if cp == 11 and opc1 in (0, 1) and not (w >> 5) & 3:
                return ('vfp.vmov.core_dhalf', 'vfp2')
            return ('neon.vmov_scalar', 'neon')
    if top == 0xE and w & 0x10:
        crn, crm, o1, o2 = (w >> 16) & 15, w & 15, (w >> 21) & 7, (w >> 5) & 7
        if cp == 15:
            if not load and crn == 7 and o1 == 0 and (crm, o2) in ((10, 4), (10, 5), (5, 4)):
                return ('cp15.barrier.' + {(10, 4): 'dsb', (10, 5): 'dmb', (5, 4): 'isb'}[(crm, o2)], 'v6')
            if crn == 13 and crm == 0 and o1 == 0 and o2 in (2, 3):
                return ('cp15.tpidr.%s%d' % ('mrc' if load else 'mcr', o2), 'v6K')
            return ('cp15.%s.c%d.c%d.%d.%d' % ('mrc' if load else 'mcr', crn, crm, o1, o2), 'cp')
        return ('cp%d.%s' % (cp, 'mrc' if load else 'mcr'), 'cp')
    kind = 'cdp' if top == 0xE else ('mcrr' if (w & 0x0FE00000) == 0x0C400000 else 'ldcstc')
    return ('cp%d.%s' % (cp, kind), 'cp')


_ACACHE = {}


def arm_class(w):
    """class name of one ARM word (ARMv4T..v6K, VFPv2, NEON space, coprocessors)"""
    c = _ACACHE.get(w)
    if c is not None:
        return c
    k = (((w >> 20) & 0xFF) << 4) | ((w >> 4) & 15)
    name, isa = 'arm.undef', 'undef'
    for m, v, n, i in (_BK_UNCOND[k] if (w >> 28) == 15 else _BK_COND[k]):
        if (w & m) == v:
            name, isa = n, i
            break
    if name == 'cop':
        name, isa = _cop(w)
    elif name == 'arm.dp':
        op = DP_OPS[(w >> 21) & 15]
        if (w >> 25) & 1:
            form = 'imm'
        elif (w >> 4) & 1:
            form = 'shreg'
        elif (w >> 7) & 31 == 0 and (w >> 5) & 3 == 3:
            form = 'rrx'
        elif (w >> 7) & 31 == 0 and (w >> 5) & 3 == 0:
            form = 'reg'
        else:
            form = 'shimm'
        name = 'arm.dp.%s.%s' % (op, form)
        if (w >> 12) & 15 == 15 and (w >> 20) & 1 and op not in ('tst', 'teq', 'cmp', 'cmn'):
            name = 'arm.dp_s_pc'                        # movs pc, lr: exception return (privileged)
            isa = 'v4'
    elif name == 'arm.ldst':
        L, B = (w >> 20) & 1, (w >> 22) & 1
        T = not (w >> 24) & 1 and (w >> 21) & 1
        reg = (w >> 25) & 1
        form = 'imm' if not reg else ('reg' if (w >> 4) & 0xFF == 0 else 'regsh')
        name = 'arm.%s%s%s.%s' % ('ldr' if L else 'str', 'b' if B else '', 't' if T else '', form)
    elif name in ('arm.ldrh', 'arm.strh', 'arm.ldrd', 'arm.strd', 'arm.ldrsb', 'arm.ldrsh'):
        name += '.imm' if (w >> 22) & 1 else '.reg'
    elif name == 'arm.ldm':
        L, S = (w >> 20) & 1, (w >> 22) & 1
        if S:
            name = 'arm.ldm.excret' if L and (w >> 15) & 1 else ('arm.ldm.user' if L else 'arm.stm.user')
        else:
            name = 'arm.ldm' if L else 'arm.stm'
    CLASS_ISA.setdefault(name, isa)
    _ACACHE[w] = name
    return name


def _thumb16(h):
    """(class, isa) of one 16-bit Thumb halfword (a 32-bit prefix gives the prefix's class)"""
    t = h >> 11
    if t <= 2:
        return ('thumb.shift_imm', 't1')
    if t == 3:
        return ('thumb.addsub_' + ('imm3' if (h >> 10) & 1 else 'reg'), 't1')
    if t <= 7:
        return ('thumb.' + ('mov', 'cmp', 'add', 'sub')[t - 4] + '_imm8', 't1')
    if (h >> 10) == 0x10:
        return ('thumb.alu.' + ('and', 'eor', 'lsl', 'lsr', 'asr', 'adc', 'sbc', 'ror', 'tst', 'neg', 'cmp',
                                'cmn', 'orr', 'mul', 'bic', 'mvn')[(h >> 6) & 15], 't1')
    if (h >> 10) == 0x11:
        op = (h >> 8) & 3
        if op == 3:
            if (h >> 7) & 1:
                return ('thumb.blx_reg', 't1v5') if not h & 7 else ('thumb.bx_oddsbz', 't1v5')
            return ('thumb.bx', 't1') if not h & 7 else ('thumb.bx_oddsbz', 't1')
        hi = (h >> 6) & 3
        if op == 1 and hi == 0:
            return ('thumb.hi.cmp_lolo', 'undef')      # unpredictable in v6
        name = ('add', 'cmp', 'mov')[op]
        if op == 2 and hi == 0:
            return ('thumb.hi.mov_lolo', 't1v6')
        if op == 0 and hi == 0:
            return ('thumb.hi.add_lolo', 't1v6')
        return ('thumb.hi.' + name, 't1')
    if t == 9:
        return ('thumb.ldr_lit', 't1')
    if (h >> 12) == 5:
        return ('thumb.' + ('str', 'strh', 'strb', 'ldrsb', 'ldr', 'ldrh', 'ldrb', 'ldrsh')[(h >> 9) & 7] + '.reg', 't1')
    if (h >> 13) == 3:
        return ('thumb.' + ('str', 'ldr', 'strb', 'ldrb')[(t >> 0) & 3] + '.imm5', 't1')
    if (h >> 12) == 8:
        return ('thumb.' + ('strh', 'ldrh')[(h >> 11) & 1] + '.imm5', 't1')
    if (h >> 12) == 9:
        return ('thumb.' + ('str', 'ldr')[(h >> 11) & 1] + '.sp', 't1')
    if (h >> 12) == 10:
        return ('thumb.add_' + ('pc', 'sp')[(h >> 11) & 1], 't1')
    if (h >> 12) == 11:
        b = (h >> 8) & 15
        if b == 0:
            return ('thumb.adjust_sp', 't1')
        if b == 2:
            return ('thumb.extend', 't1v6')
        if b in (4, 5):
            return ('thumb.push', 't1')
        if b in (12, 13):
            return ('thumb.pop', 't1')
        if b in (1, 3, 9, 11):
            return ('thumb.cbz', 't2')
        if b == 6:
            if (h & 0xFFF7) == 0xB650:
                return ('thumb.setend', 't1v6')
            if (h & 0xFFE8) == 0xB660:
                return ('thumb.cps', 't1v6')
            return ('thumb.undef', 'undef')
        if b == 10:
            o = (h >> 6) & 3
            return (('thumb.rev', 'thumb.rev16', 'thumb.undef', 'thumb.revsh')[o], 'undef' if o == 2 else 't1v6')
        if b == 14:
            return ('thumb.bkpt', 't1v5')
        if b == 15:
            return ('thumb.it', 't2') if h & 15 else ('thumb.hint', 't2')
        return ('thumb.undef', 'undef')
    if (h >> 12) == 12:
        return ('thumb.' + ('stmia', 'ldmia')[(h >> 11) & 1], 't1')
    if (h >> 12) == 13:
        c = (h >> 8) & 15
        if c == 14:
            return ('thumb.udf', 'undef')
        if c == 15:
            return ('thumb.svc', 't1')
        return ('thumb.bcond', 't1')
    if t == 0x1C:
        return ('thumb.b', 't1')
    if t == 0x1D:
        return ('thumb.blx_suffix_alone', 't2')       # lone 1110 1: Thumb-2 32-bit prefix (BLX suffix in v5)
    if t == 0x1E:
        return ('thumb.bl_prefix_alone', 't1')
    return ('thumb.bl_suffix_alone', 't1')            # 1111 1 alone: "bl lr+off" in v4T, 32-bit prefix in Thumb-2


THUMB_TABLE = [None] * 65536
for _h in range(65536):
    _n, _i = _thumb16(_h)
    THUMB_TABLE[_h] = _n
    CLASS_ISA.setdefault(_n, _i)
for _n, _i in (('thumb.bl', 't1'), ('thumb.blx_imm', 't1v5'), ('thumb2.32', 't2'), ('thumb.bl_suffix_alone', 't2')):
    CLASS_ISA[_n] = _i


def thumb_class(h1, h2=None):
    """(class, length) of the Thumb instruction starting with halfword h1 (h2: the next halfword or None)"""
    t = h1 >> 11
    if t in (0x1D, 0x1E, 0x1F) and h2 is not None:
        if t == 0x1E:
            if (h2 >> 11) == 0x1F:
                return 'thumb.bl', 4
            if (h2 >> 11) == 0x1D and not h2 & 1:
                return 'thumb.blx_imm', 4
            return 'thumb2.32', 4
        return 'thumb2.32', 4             # 11101 / 11111 first halfword: 32-bit Thumb-2 (a lone v4T BL suffix
    return THUMB_TABLE[h1], 2             # is never emitted by the compilers [inferred])


def isa_group(cls):
    """ARM / Thumb / VFP / other (Thumb-2, NEON, coprocessors, undefined)"""
    if cls.startswith('vfp.'):
        return 'VFP'
    isa = CLASS_ISA.get(cls, 'undef')
    if isa in ('undef', 'neon', 't2', 'vfp3', 'cp') or cls.startswith('cp15.'):
        return 'other'
    if cls.startswith('arm.'):
        return 'ARM'
    if cls.startswith('thumb.'):
        return 'Thumb'
    return 'other'


def is_undefined(cls):
    return CLASS_ISA.get(cls) == 'undef' or cls.endswith('undef')


def _sx(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def _rot_imm(w):
    r = ((w >> 8) & 15) * 2
    v = w & 0xFF
    return ((v >> r) | (v << (32 - r))) & 0xFFFFFFFF if r else v


# ============================================================================================ descent
MAX_SPEC = 2048          # speculative walk length for a pointer root [inferred]


class Census:
    """recursive descent over one module's code section [base, base + len(code))"""

    def __init__(self, code, base, name=''):
        self.name = name
        self.code = bytes(code)
        self.base = base
        self.end = base + len(self.code)
        n4 = len(self.code) // 4
        self.w = array.array('I', self.code[:n4 * 4])
        self.h = array.array('H', self.code[:(len(self.code) // 2) * 2])
        if sys.byteorder != 'little':
            self.w.byteswap(); self.h.byteswap()
        self.literal = set()             # byte addresses (word or halfword starts) that are data
        self.helper_cache = {}
        self.spec = False
        self.switch_stats = collections.Counter()
        self.reject = collections.Counter()
        self.journal = None
        self.rolled_back = collections.Counter()      # class -> instructions seen only in rejected root closures
        self.rolled_back_where = {}

    def inside(self, a):
        return self.base <= a < self.end

    def word(self, a):
        return self.w[(a - self.base) >> 2]

    def half(self, a):
        return self.h[(a - self.base) >> 1]

    def mark_lit(self, a, n):
        if self.spec:
            return
        for x in range(a & ~1, a + n, 2):
            if self.inside(x) and x not in self.literal:
                self.literal.add(x)
                if self.journal is not None:
                    self.journal[1].append(x)

    # ---------------------------------------------------------------- one instruction
    def step_arm(self, a, prev):
        """(class, succ list [(addr, thumb)], falls through, call target or None, note)"""
        w = self.word(a)
        c = arm_class(w)
        cond = w >> 28
        al = cond == 14
        cond_ok = cond != 15
        succ, ft, note = [], True, None
        if c == 'arm.b':
            succ.append((a + 8 + (_sx(w & 0xFFFFFF, 24) << 2), False))
            ft = not al
        elif c == 'arm.bl':
            succ.append((a + 8 + (_sx(w & 0xFFFFFF, 24) << 2), False))
        elif c == 'arm.blx_imm':
            succ.append((a + 8 + (_sx(w & 0xFFFFFF, 24) << 2) + ((w >> 23) & 2), True))
        elif c in ('arm.bx', 'arm.bx_oddsbo'):
            rm = w & 15
            if rm == 14:
                note = 'return'
            elif rm == 15:
                succ.append(((a + 8), False)); note = None
            else:
                note = self._const_jump(a, rm, False, succ) or (
                    'call_indirect' if self._link_set(prev) else 'jump_indirect')
            ft = not al or note == 'call_indirect'
        elif c in ('arm.blx_reg', 'arm.blx_reg_oddsbo'):
            note = 'call_indirect'
        elif c.startswith('arm.dp') and (w >> 12) & 15 == 15 and cond_ok and not c.startswith('arm.dp.t') \
                and not c.startswith('arm.dp.cm'):
            op = (w >> 21) & 15
            rn, rm = (w >> 16) & 15, w & 15
            if c == 'arm.dp_s_pc':
                note = 'exc_return'
            elif (op == 13 and c.endswith('.reg') and rm == 14) or (op not in (13, 15) and rn == 14 and c.endswith('.imm')):
                note = 'return'                         # mov pc, lr / bic pc, lr, #3 (ARMv4 style)
            elif op == 4 and rn == 15 and (w & 0x02000FF0) == 0x00000100:     # add pc, pc, rX, lsl #2
                note = self._arm_switch_add(a, w, succ)
            elif op == 13 and c.endswith('.reg') and self._link_set(prev):
                note = 'call_indirect'
            else:
                note = 'call_indirect' if self._link_set(prev) else 'jump_indirect'
            ft = not al or note == 'call_indirect'
        elif c.startswith('arm.ldr.') or c.startswith('arm.ldrb.') or c.startswith('arm.ldrt.'):
            rn, rd = (w >> 16) & 15, (w >> 12) & 15
            P, U, W = (w >> 24) & 1, (w >> 23) & 1, (w >> 21) & 1
            if rn == 15 and c == 'arm.ldr.imm' and P and not W:
                lit = a + 8 + ((w & 0xFFF) if U else -(w & 0xFFF))
                self.mark_lit(lit, 4)
                if rd == 15:
                    note = 'jump_const'
                    if self.inside(lit) and lit % 4 == 0:
                        v = self.word(lit)
                        if self.inside(v & ~1):
                            succ.append((v & ~1, bool(v & 1)))
                            note = 'jump_local'
                    if self._link_set(prev):
                        note = 'call_const'
                    ft = not al or note == 'call_const'
            elif rn == 15 and c == 'arm.ldrb.imm' and P and not W:
                self.mark_lit(a + 8 + ((w & 0xFFF) if U else -(w & 0xFFF)), 1)
            elif rd == 15:
                if (w & 0x0FFFFFF0) == 0x079FF100:     # ldr pc, [pc, rX, lsl #2]
                    note = self._arm_switch_ldr(a, w, succ)
                elif rn == 13 and c == 'arm.ldr.imm' and not P and U and (w & 0xFFF) == 4:
                    note = 'return'                     # ldr pc, [sp], #4
                else:
                    note = 'call_indirect' if self._link_set(prev) else 'jump_indirect'
                ft = not al or note == 'call_indirect'
        elif c in ('arm.ldm', 'arm.ldm.excret') and (w >> 15) & 1:
            note = 'return' if (w >> 16) & 15 == 13 else ('exc_return' if c == 'arm.ldm.excret' else
                                                         ('call_indirect' if self._link_set(prev) else 'jump_indirect'))
            ft = not al or note == 'call_indirect'
        elif c.startswith('arm.ldrh.imm') or c.startswith('arm.ldrd.imm') or c.startswith('arm.ldrsh.imm') \
                or c.startswith('arm.ldrsb.imm'):
            if (w >> 16) & 15 == 15 and (w >> 24) & 1:
                off = ((w >> 4) & 0xF0) | (w & 15)
                self.mark_lit(a + 8 + (off if (w >> 23) & 1 else -off), 8 if 'ldrd' in c else 2)
        elif c == 'vfp.vldr' and (w >> 16) & 15 == 15:
            off = (w & 0xFF) * 4
            self.mark_lit(a + 8 + (off if (w >> 23) & 1 else -off), 8 if (w >> 8) & 1 else 4)
        elif c in ('arm.udf', 'arm.bkpt') or is_undefined(c):
            ft = False
            note = 'stop'
        return c, succ, ft, note

    def _const_jump(self, a, rm, thumb, succ):
        """bx rX right after `ldr rX, =target` (a veneer): 'jump_local' with the target followed, 'jump_const' when
        the target is outside the module, None when the previous instruction is not such a load"""
        if thumb:
            if not self.inside(a - 2):
                return None
            h = self.half(a - 2)
            if (h >> 11) != 9 or ((h >> 8) & 7) != rm:
                return None
            lit = ((a - 2 + 4) & ~3) + (h & 0xFF) * 4
        else:
            if not self.inside(a - 4):
                return None
            p = self.word(a - 4)
            if (p & 0x0F7F0000) != 0x051F0000 or ((p >> 12) & 15) != rm:
                return None
            lit = a - 4 + 8 + ((p & 0xFFF) if (p >> 23) & 1 else -(p & 0xFFF))
        if not self.inside(lit) or lit & 3:
            return 'jump_const'
        v = self.word(lit)
        if self.inside(v & ~1):
            succ.append((v & ~1, bool(v & 1)))
            return 'jump_local'
        return 'jump_const'

    def _link_set(self, prev):
        """the previous ARM instruction set lr from pc (mov lr, pc / add lr, pc, #n): an indirect call"""
        if prev is None:
            return False
        return (prev & 0x0FFFFFFF) == 0x01A0E00F or (prev & 0x0FFFF000) == 0x028FE000

    def _cmp_bound(self, a, reg, thumb):
        """n+1 from the nearest preceding `cmp reg, #n` (4 instructions back at most)"""
        for k in range(1, 5):
            p = a - k * (2 if thumb else 4)
            if not self.inside(p):
                return None
            if thumb:
                h = self.half(p)
                if (h >> 11) == 5 and ((h >> 8) & 7) == reg:
                    return (h & 0xFF) + 1
            else:
                w = self.word(p)
                if (w & 0x0FFFF000) == (0x03500000 | (reg << 16)):
                    return _rot_imm(w) + 1
        return None

    def _arm_switch_add(self, a, w, succ):
        if self.spec:
            return 'switch'
        n = self._cmp_bound(a, w & 15, False)
        if n is None or n > 4096:
            self.switch_stats['unresolved'] += 1
            return 'switch_unresolved'
        for i in range(n):
            succ.append((a + 8 + 4 * i, False))
        self.switch_stats['arm_add_pc'] += 1
        return 'switch'

    def _arm_switch_ldr(self, a, w, succ):
        if self.spec:
            return 'switch'
        n = self._cmp_bound(a, w & 15, False)
        if n is None or n > 4096:
            self.switch_stats['unresolved'] += 1
            return 'switch_unresolved'
        self.mark_lit(a + 8, 4 * n)
        for i in range(n):
            t = a + 8 + 4 * i
            if self.inside(t):
                v = self.word(t)
                if self.inside(v & ~1):
                    succ.append((v & ~1, bool(v & 1)))
        self.switch_stats['arm_ldr_pc'] += 1
        return 'switch'

    def _case_helper(self, t):
        """kind of a GCC Thumb case helper (__gnu_thumb1_case_uqi/sqi/uhi/shi/si) at t, else None [inferred:
        recognised by its code: mov rX, lr + a register-offset load + lr rewritten]"""
        if t in self.helper_cache:
            return self.helper_cache[t]
        kind = None
        if self.inside(t) and self.inside(t + 24):
            hs = [self.half(t + 2 * i) for i in range(12)]
            if any((h & 0xFFC0) == 0x4640 and (h & 0x38) == 0x30 for h in hs):     # mov rX, lr
                loads = [h for h in hs if 0x5600 <= h < 0x6000 and (h >> 9) & 7 in (3, 4, 5, 6, 7)]
                if loads and any((h & 0xFF87) == 0x4486 or h == 0x4686 for h in hs):           # add lr, rX / mov lr, r0
                    kind = {6: 'uqi', 3: 'sqi', 5: 'uhi', 7: 'shi', 4: 'si'}[(loads[0] >> 9) & 7]
        self.helper_cache[t] = kind
        return kind

    def _is_rvct_switch8(self, t):
        """RVCT's ARM switch helper called by blx from Thumb (__ARM_common_switch8_thumb [inferred name]):
        ldrb r12, [lr, #-1]; cmp rX, r12; ldrblo rX, [lr, rX]; ldrbhs rX, [lr, r12]; add r12, lr, rX, lsl #1;
        bx r12. The table follows the blx: byte n (largest index), then n + 1 byte offsets in halfwords
        [verified: efile.exe and mc_useragent.exe of the 808]"""
        if not (self.inside(t) and self.inside(t + 20)) or t & 3:
            return False
        return self.word(t) == 0xE55EC001 and (self.word(t + 4) & 0xFFF0FFFF) == 0xE150000C \
            and self.word(t + 20) == 0xE12FFF1C

    def _rvct_switch8(self, a, succ):
        if self.spec:
            return 'switch'
        tb = a + 4
        if not self.inside(tb):
            return 'switch_unresolved'
        n = self.code[tb - self.base]
        self.mark_lit(tb, n + 2)
        for i in range(n + 1):
            if self.inside(tb + 1 + i):
                succ.append((tb + 2 * self.code[tb + 1 + i - self.base], True))
        self.switch_stats['rvct_switch8'] += 1
        return 'switch'

    def step_thumb(self, a):
        h1 = self.half(a)
        h2 = self.half(a + 2) if self.inside(a + 2) else None
        c, ln = thumb_class(h1, h2)
        succ, ft, note = [], True, None
        if c == 'thumb.bcond':
            succ.append((a + 4 + (_sx(h1 & 0xFF, 8) << 1), True))
        elif c == 'thumb.b':
            succ.append((a + 4 + (_sx(h1 & 0x7FF, 11) << 1), True))
            ft = False
        elif c in ('thumb.bl', 'thumb.blx_imm'):
            off = (_sx(h1 & 0x7FF, 11) << 12) | ((h2 & 0x7FF) << 1)
            t = a + 4 + off
            if c == 'thumb.blx_imm':
                succ.append((t & ~3, False))
                if self._is_rvct_switch8(t & ~3):
                    note = self._rvct_switch8(a, succ)
                    ft = False
            else:
                succ.append((t, True))
                kind = self._case_helper(t)
                if kind:
                    note = self._thumb_switch(a, kind, succ)
                    ft = False
        elif c in ('thumb.bx', 'thumb.bx_oddsbz'):
            rm = (h1 >> 3) & 15
            if rm == 14:
                note = 'return'
            elif rm == 15:
                succ.append(((a + 4) & ~3, False))       # bx pc: Thumb -> ARM veneer
            else:
                note = self._const_jump(a, rm, True, succ) or 'jump_indirect'
            ft = False
        elif c == 'thumb.blx_reg':
            note = 'call_indirect'
        elif c.startswith('thumb.hi.') and (h1 & 0x87) == 0x87 and c in ('thumb.hi.mov', 'thumb.hi.add'):
            rm = (h1 >> 3) & 15
            note = 'return' if (c == 'thumb.hi.mov' and rm == 14) else (
                'switch_unresolved' if c == 'thumb.hi.add' else 'jump_indirect')
            if c == 'thumb.hi.add':
                self.switch_stats['unresolved'] += 1
            ft = False
        elif c == 'thumb.pop' and h1 & 0x100:
            note = 'return'
            ft = False
        elif c == 'thumb.ldr_lit':
            self.mark_lit(((a + 4) & ~3) + (h1 & 0xFF) * 4, 4)
        elif c in ('thumb.udf', 'thumb.bkpt') or is_undefined(c) or c == 'thumb.bl_prefix_alone':
            ft = False
            note = 'stop'
        return c, ln, succ, ft, note

    def _thumb_switch(self, a, kind, succ):
        if self.spec:
            return 'switch'
        lr = a + 4
        n = self._cmp_bound(a, 0, True)
        if n is None or n > 1024:
            self.switch_stats['unresolved'] += 1
            return 'switch_unresolved'
        self.switch_stats['gnu_' + kind] += 1
        if kind in ('uqi', 'sqi'):
            self.mark_lit(lr, n)
            for i in range(n):
                if not self.inside(lr + i):
                    break
                b = self.code[lr + i - self.base]
                b = b - 256 if kind == 'sqi' and b > 127 else b
                succ.append((lr + 2 * b, True))
        elif kind in ('uhi', 'shi'):
            self.mark_lit(lr, 2 * n)
            for i in range(n):
                if not self.inside(lr + 2 * i):
                    break
                v = self.half(lr + 2 * i)
                v = v - 65536 if kind == 'shi' and v > 32767 else v
                succ.append((lr + 2 * v, True))
        else:
            tb = (lr + 2) & ~3
            self.mark_lit(lr, tb - lr + 4 * n)
            for i in range(n):
                if not self.inside(tb + 4 * i):
                    break
                v = self.word(tb + 4 * i)
                succ.append(((tb + v) & 0xFFFFFFFE, True))
        return 'switch'

    # ---------------------------------------------------------------- walks
    def reset(self):
        self.visited = {}                # addr -> (thumb, class, tier)
        self.switch_stats = collections.Counter()
        self.notes = collections.Counter()
        self.unresolved = []
        self.conflicts = []
        self.external = 0

    def run(self, roots, tier, tentative=False):
        """full descent from roots [(addr, thumb)]. tentative: a pointer/export root; its whole closure is undone
        when it reaches an implausible encoding (rare or privileged classes are counted only from certain code)
        [inferred heuristic]; returns False then"""
        if tentative:
            self.journal = ([], [], [])        # visited addrs, literal addrs, unresolved entries
            n_unres = len(self.unresolved)
            notes0 = collections.Counter(self.notes)
        try:
            ok = self._run(list(roots), tier, tentative)
        finally:
            j, self.journal = self.journal, None
        if tentative and not ok:
            for a in j[0]:
                del self.visited[a]
            for x in j[1]:
                self.literal.discard(x)
            del self.unresolved[n_unres:]
            self.notes = notes0
        return ok

    def _run(self, work, tier, tentative):
        while work:
            a, th = work.pop()
            prev = None
            while True:
                if not self.inside(a) or (a & (1 if th else 3)):
                    if not self.inside(a):
                        self.external += 1
                    break
                v = self.visited.get(a)
                if v is not None:
                    if v[0] != th:
                        self.conflicts.append((a - self.base, 'state'))
                    break
                if a in self.literal:
                    self.conflicts.append((a - self.base, 'literal'))
                    break
                if th:
                    if self.half(a) == 0 and self.inside(a + 2) and self.half(a + 2) == 0:
                        self.notes['zero_stop'] += 1     # two zero halfwords: padding/data, not code [inferred]
                        break
                    c, ln, succ, ft, note = self.step_thumb(a)
                else:
                    if a + 4 > self.end:
                        break
                    if self.word(a) == 0:
                        self.notes['zero_stop'] += 1     # andeq r0, r0, r0: never emitted as code [inferred]
                        break
                    c, succ, ft, note = self.step_arm(a, prev)
                    ln = 4
                    prev = self.word(a)
                if tentative and implausible(c):
                    self.rolled_back[c] += 1
                    self.rolled_back_where.setdefault(c, a - self.base)
                    return False
                self.visited[a] = (th, c, tier)
                if self.journal is not None:
                    self.journal[0].append(a)
                if note:
                    self.notes[note] += 1
                    if note in ('jump_indirect', 'switch_unresolved') and len(self.unresolved) < 4000:
                        self.unresolved.append((a - self.base, 'T' if th else 'A', note))
                work.extend(succ)
                if not ft:
                    break
                a += ln
        return True

    def speculate(self, a, th):
        """True when a straight walk from a (fall-throughs only) meets a terminator or reached code without an
        undefined encoding, a literal word or the end of the code [inferred heuristic for pointer roots]"""
        self.spec = True
        try:
            return self._speculate(a, th)
        finally:
            self.spec = False

    def _speculate(self, a, th):
        seen = 0
        prev = None
        if not th and self.inside(a) and not a & 3 and self.word(a) >> 28 != 14:
            self.reject['first_not_al'] += 1        # a function's first ARM instruction is unconditional [inferred]
            return False
        while seen < MAX_SPEC:
            if not self.inside(a) or (a & (1 if th else 3)) or a in self.literal:
                self.reject['bounds_or_literal'] += 1
                return False
            v = self.visited.get(a)
            if v is not None:
                if v[0] != th:
                    self.reject['state_clash'] += 1
                return v[0] == th
            if (not th and self.word(a) == 0) or (th and self.half(a) == 0 and self.inside(a + 2) and self.half(a + 2) == 0):
                self.reject['zero_word'] += 1
                return False
            if th:
                c, ln, succ, ft, note = self.step_thumb(a)
            else:
                if a + 4 > self.end:
                    return False
                c, succ, ft, note = self.step_arm(a, prev)
                ln = 4
                prev = self.word(a)
            if implausible(c) or c == 'thumb.bl_prefix_alone':
                self.reject['implausible:' + c.split('.')[0] + '.' + c.split('.')[1]] += 1
                return False
            if not ft:
                return True
            seen += 1
            a += ln
        self.reject['too_long'] += 1
        return False


COLLECT_ENCODINGS = False      # set by main() for --encodings before the worker pool forks
THUMB32_CLASSES = ('thumb.bl', 'thumb.blx_imm', 'thumb2.32')


def merge_encodings(mods, device):
    """user-side distinct reached encodings per class: {'device', 'classes': {cls: {'isa', 'enc': [raw]}}}
    (raw: ARM word, Thumb halfword, or a 32-bit Thumb pair as first << 16 | second). Pops 'enc' from mods."""
    out = {}
    for m in mods:
        enc = m.pop('enc', None)
        if not enc or m.get('side') == 'kernel':
            continue
        for c, (isa, raws) in enc.items():
            e = out.setdefault(c, {'isa': isa, 'enc': set()})
            e['enc'].update(raws)
    return {'device': device, 'classes': {c: {'isa': e['isa'], 'enc': sorted(e['enc'])} for c, e in sorted(out.items())}}


def _printable(w):
    bs = w.to_bytes(4, 'little')
    return all(32 <= b < 127 or b in (0, 9, 10, 13) for b in bs) and any(32 <= b < 127 for b in bs)


def census_module(code, base, strong, pointers, name='', exports=()):
    """the census of one module: strong roots (entry point), export roots and pointer roots [(addr, thumb)];
    exports and pointers are validated by a speculative walk first"""
    cs = Census(code, base, name)
    t0 = time.time()
    for _pass in range(2):           # pass 2 knows every literal word of pass 1 from the start
        lits = set(cs.literal)
        cs.reset()
        cs.reject = collections.Counter()
        cs.literal = lits
        cs.run(strong, 's')
        ptr_kept = ptr_dropped = exp_dropped = 0
        for a, th in sorted(set(exports)):
            if a in cs.visited or not cs.inside(a):
                continue
            if (th or cs.speculate(a, th)) and cs.run([(a, th)], 'x', tentative=True):
                pass
            else:
                exp_dropped += 1
        for a, th in sorted(set(pointers)):
            if a in cs.visited or not cs.inside(a):
                continue
            if not th and _printable(cs.word(a)):
                ptr_dropped += 1
                continue
            if cs.speculate(a, th) and cs.run([(a, th)], 'p', tentative=True):
                ptr_kept += 1
            else:
                ptr_dropped += 1
    reached = collections.Counter()
    reached_ptr = collections.Counter()
    examples = collections.defaultdict(list)
    unknown = []
    svc = []
    arm_bytes = thumb_bytes = 0
    encs = {}
    for a in sorted(cs.visited):
        th, c, tier = cs.visited[a]
        reached[c] += 1
        if COLLECT_ENCODINGS:          # distinct reached encodings per class (--encodings; decoder coverage, P2)
            if not th:
                isa, raw = 'A', cs.word(a)
            elif c in THUMB32_CLASSES and cs.inside(a + 2):
                isa, raw = 'T32', (cs.half(a) << 16) | cs.half(a + 2)
            else:
                isa, raw = 'T', cs.half(a)
            encs.setdefault(c, (isa, set()))[1].add(raw)
        if tier == 'p':
            reached_ptr[c] += 1
        if len(examples[c]) < 3:
            examples[c].append([a - base, tier])
        if th:
            thumb_bytes += 4 if c in ('thumb.bl', 'thumb.blx_imm', 'thumb2.32') else 2
        else:
            arm_bytes += 4
        if is_undefined(c) and len(unknown) < 50:
            unknown.append([a - base, 'T' if th else 'A', '%08x' % (cs.word(a) if not th else cs.half(a)), c, tier])
        if c in ('arm.svc', 'thumb.svc'):
            imm = (cs.word(a) & 0xFFFFFF) if not th else (cs.half(a) & 0xFF)
            svc.append([a - base, 'T' if th else 'A', imm])
    sweep_a = collections.Counter(arm_class(w) for w in cs.w)
    sweep_t = collections.Counter()
    hs = cs.h
    n = len(hs)
    for i in range(n):
        h1 = hs[i]
        if (h1 >> 11) >= 0x1D and i + 1 < n:
            sweep_t[thumb_class(h1, hs[i + 1])[0]] += 1
        else:
            sweep_t[THUMB_TABLE[h1]] += 1
    return {
        'code_bytes': len(code), 'arm_bytes': arm_bytes, 'thumb_bytes': thumb_bytes,
        'reached': dict(reached), 'reached_ptr': dict(reached_ptr),
        'isa': {c: CLASS_ISA.get(c, 'undef') for c in set(reached) | set(sweep_a) | set(cs.rolled_back)},
        'examples': {k: v for k, v in examples.items()},
        'sweep_arm': dict(sweep_a), 'sweep_thumb': dict(sweep_t),
        'unknown_reached': unknown, 'svc': svc,
        'notes': dict(cs.notes), 'switch': dict(cs.switch_stats), 'unresolved': cs.unresolved[:20],
        'unresolved_count': cs.notes.get('jump_indirect', 0) + cs.notes.get('switch_unresolved', 0),
        'conflicts': len(cs.conflicts), 'root_rejects': dict(cs.reject),
        'rolled_back': dict(cs.rolled_back), 'rolled_back_where': cs.rolled_back_where, 'conflict_examples': cs.conflicts[:5],
        'roots_strong': len(strong), 'roots_ptr': len(set(pointers)), 'ptr_kept': ptr_kept,
        'ptr_dropped': ptr_dropped, 'exports': len(set(exports)), 'exports_dropped': exp_dropped,
        'external_targets': cs.external,
        'literal_words': len(cs.literal) // 2, 'seconds': round(time.time() - t0, 2),
        **({'enc': {c: [i, sorted(v)] for c, (i, v) in encs.items()}} if COLLECT_ENCODINGS else {}),
    }


# ============================================================================================ inputs
def device_paths(dev):
    env = dict(os.environ)
    if dev:
        env['SYBORG_DEVICE'] = dev
    out = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'paths'], env=env,
                         capture_output=True, text=True, check=True).stdout
    p = {}
    for line in out.splitlines():
        k, _, v = line.partition(' ')
        p[k] = v.strip()
    return p


def xip_job(img, base, f):
    """(name, origin, code, code base, strong roots, pointer roots) of one XIP module"""
    im = f['image']
    code_a, csize = im['code'], im['codesize']
    code = img[code_a - base:code_a - base + csize]
    end = code_a + csize
    strong = []
    if code_a <= im['entry'] < end:
        strong.append(_entry_state(code, code_a, im['entry']))
    ptrs, exps = [], []
    if im['expcount'] and base <= im['expdir'] < base + len(img):
        for e in struct.unpack_from('<%dI' % im['expcount'], img, im['expdir'] - base):
            if code_a <= (e & ~1) < end:
                exps.append(((e & ~1), bool(e & 1)))
    # data section words (vtables of writable data, function pointer tables) and code-section words
    # (read-only vtables live in the code) that point into the code
    words = []
    if im['datasize'] and base <= im['data'] < base + len(img):
        words += struct.unpack_from('<%dI' % (im['datasize'] // 4), img, im['data'] - base)
    words += struct.unpack_from('<%dI' % (len(code) // 4), code, 0)
    for v in words:
        if code_a <= (v & ~1) < end and (v & 3) in (0, 1):
            ptrs.append(((v & ~1), bool(v & 1)))
    return code, code_a, strong, ptrs, exps


def _entry_state(code, cb, ent):
    """(addr, thumb) of an entry point; an even entry whose first word is implausible as ARM but whose halfwords
    are plain Thumb is taken as Thumb (RVCT Thumb EXEs with the entry at offset 0) [inferred]"""
    a, th = ent & ~1, bool(ent & 1)
    o = a - cb
    if not th and o + 4 <= len(code):
        w = struct.unpack_from('<I', code, o)[0]
        if implausible(arm_class(w)) and not implausible(thumb_class(w & 0xFFFF, w >> 16)[0]):
            th = True
    return a, th


def is_kernel_side(path, flags):
    """kernel-side images (not run by the translator): ROM image flags primary/variant/extension/device, or a
    device driver by name"""
    return bool(flags & 0xF0000000) or path.lower().endswith(('.ldd', '.pdd'))


def e32_job(blob):
    import e32load
    h, img = e32load.parse_bytes(blob)
    cb, cs = h['codebase'], h['codesize']
    code = img[h['codeoff']:h['codeoff'] + cs]
    end = cb + cs
    ent = h['entry'] + (cb if h['entry'] < cs else 0)
    strong = [_entry_state(code, cb, ent)] if cb <= ent < end else []
    ptrs, exps = [], []
    if h['expdircount'] and h['expdiroff']:
        for e in struct.unpack_from('<%dI' % h['expdircount'], img, h['expdiroff']):
            if cb <= (e & ~1) < end:
                exps.append((e & ~1, bool(e & 1)))
    data = img[h['dataoff']:h['dataoff'] + h['datasize']] if h['datasize'] else b''
    for sec, off in ((code, h['codereloff']), (data, h['datareloff'])):
        for o, typ in e32load.relocs(img, off):
            if o + 4 <= len(sec):
                v = struct.unpack_from('<I', sec, o)[0]
                if cb <= (v & ~1) < end:
                    ptrs.append((v & ~1, bool(v & 1)))
    return code, cb, strong, ptrs, exps, h['textsize']


def _work(job):
    kind, name, origin = job[0], job[1], job[2]
    try:
        if kind == 'xip':
            code, cb, strong, ptrs, exps = job[3]
            text = job[4]
        else:
            code, cb, strong, ptrs, exps, text = e32_job(job[3])
        r = census_module(code, cb, strong, ptrs, name, exps)
        r['text_bytes'] = text
    except Exception as e:      # an image we cannot read: reported, not fatal
        r = {'error': '%s: %s' % (type(e).__name__, e)}
    r['name'], r['origin'], r['kind'] = name, origin, kind
    r['side'] = 'kernel' if is_kernel_side(name, job[-1] if kind == 'xip' else 0) else 'user'
    return r


def collect_jobs(p, module=None, rofs_limit=0):
    import rofs
    import import_index
    idx = json.load(open(p['core_json']))
    img = open(p['core_flat'], 'rb').read()
    base = idx['base']
    xip = import_index.Xip(p['core_flat'], p['core_json'])
    jobs = {}
    for f in xip.files:
        im = f['image']
        if not im.get('codesize') or im['code'] < base or im['code'] + im['codesize'] > base + len(img):
            continue
        jobs[f['path'].lower()] = ('xip', f['path'], 'xip@0x%x' % im['code'], f, im['textsize'] or im['codesize'],
                                   im['flags'])
    for path, origin, blob in xip.e32_blobs():
        jobs[path.lower()] = ('e32', path, origin, blob)
    rofs_jobs = {}
    for n, ri in enumerate(p.get('rofs', '').split(), 1):
        d = open(ri, 'rb').read()
        try:
            rb, entries = rofs.files(d)
        except SystemExit:
            continue
        for fa, fs, path in entries:
            if fa < rb:
                continue
            blob = d[fa - rb:fa - rb + fs]
            if not import_index.is_e32(blob):
                continue
            key = path.lower()
            rofs_jobs[key] = ('e32', path, 'rofs%d@0x%x' % (n, fa - rb), blob)   # later layer wins
    shadowed = [k for k in rofs_jobs if k in jobs]
    if rofs_limit:
        keep = sorted(rofs_jobs, key=lambda k: -len(rofs_jobs[k][3]))[:rofs_limit]
        rofs_jobs = {k: rofs_jobs[k] for k in keep}
    jobs.update(rofs_jobs)
    if module:
        jobs = {k: v for k, v in jobs.items() if k.endswith(module.lower())}
    out = []
    for k, j in jobs.items():
        if j[0] == 'xip':
            out.append(('xip', j[1], j[2], xip_job(img, base, j[3]), j[4], j[5]))
        else:
            out.append(j)
    return out, shadowed


def runtime_codegen_imports(p):
    """modules importing RChunk::CreateLocalCode / User::IMB_Range (imports.json)"""
    try:
        j = json.load(open(p['imports']))
    except (OSError, KeyError, ValueError):
        return {}
    names = j.get('dlls', {}).get('euser.dll', {})
    want = {int(k): v for k, v in names.items() if v and ('CreateLocalCode' in v or 'IMB_Range' in v)}
    out = collections.defaultdict(list)
    for m, e in j.get('modules', {}).items():
        for dll, ordn, off, kind in e.get('imports', []):
            if dll.lower() == 'euser.dll' and ordn in want:
                out[want[ordn]].append(m)
    return {k: sorted(set(v)) for k, v in out.items()}


# ============================================================================================ report
KEY = {
    'thumb2': lambda c: c == 'thumb2.32' or CLASS_ISA.get(c) == 't2',
    'neon': lambda c: c.startswith('neon.'),
    'v7_only': lambda c: CLASS_ISA.get(c) in ('v7', 'v6T2', 'vfp3'),
    'cp_not_vfp': lambda c: (c.startswith('cp') or c.startswith('arm.cp2')) and not c.startswith('cp15.barrier') and not c.startswith('cp15.tpidr'),
    'cp15_barrier': lambda c: c.startswith('cp15.barrier'),
    'cp15_tpidr': lambda c: c.startswith('cp15.tpidr'),
    'swp': lambda c: c in ('arm.swp', 'arm.swpb'),
    'exclusive': lambda c: c.startswith('arm.ldrex') or c.startswith('arm.strex') or c == 'arm.clrex',
    'clz_oddsbo': lambda c: c in ('arm.clz_oddsbo', 'arm.bx_oddsbo', 'arm.blx_reg_oddsbo', 'thumb.bx_oddsbz'),
    'privileged': lambda c: c in ('arm.cps', 'arm.srs', 'arm.rfe', 'arm.msr.ctl', 'arm.mrs.spsr', 'arm.ldm.user',
                                  'arm.stm.user', 'arm.ldm.excret', 'arm.dp_s_pc', 'thumb.cps', 'arm.smc'),
    'svc': lambda c: c in ('arm.svc', 'thumb.svc'),
    'bkpt_udf': lambda c: c in ('arm.bkpt', 'arm.udf', 'thumb.bkpt', 'thumb.udf'),
    'align_sensitive': lambda c: c.startswith(('arm.ldrd', 'arm.strd', 'arm.ldm', 'arm.stm', 'vfp.vld', 'vfp.vst')) or
    c in ('thumb.ldmia', 'thumb.stmia', 'thumb.push', 'thumb.pop'),
    'undefined': lambda c: is_undefined(c),
    'setend': lambda c: c in ('arm.setend', 'thumb.setend'),
}


def implausible(c):
    """classes that end the validation of a pointer/export root: rare or privileged encodings are counted only
    where code that is certainly code reaches them (entry points, branch targets, fall-through)"""
    return any(KEY[k](c) for k in ('privileged', 'cp_not_vfp', 'neon', 'thumb2', 'bkpt_udf', 'undefined', 'v7_only',
                                   'clz_oddsbo', 'setend'))


def summarize(mods, codegen, shadowed, secs, device):
    for m in mods:                       # refined class names were made in the worker processes
        for c, i in m.get('isa', {}).items():
            CLASS_ISA.setdefault(c, i)
    s = summarize_side([m for m in mods if m.get('side') != 'kernel'], codegen, shadowed, secs, device)
    k = summarize_side([m for m in mods if m.get('side') == 'kernel'], {}, [], 0, device)
    s['kernel_side'] = {x: k[x] for x in ('modules', 'code_bytes_core', 'code_bytes_rofs', 'reached_total',
                                          'by_isa', 'classes', 'class_where', 'svc_by_module')}
    s['kernel_side']['key'] = {x: {'reached': v['reached'], 'classes': v['classes']} for x, v in k['key'].items()}
    s['modules_all'] = len(mods)
    return s


def summarize_side(mods, codegen, shadowed, secs, device):
    ok = [m for m in mods if 'error' not in m]
    tot = collections.Counter()
    ptr = collections.Counter()
    sweep = collections.Counter()
    where = collections.defaultdict(list)
    for m in ok:
        for c, n in m['reached'].items():
            tot[c] += n
            if len(where[c]) < 3:
                where[c].append('%s+0x%x%s' % (os.path.basename(m['name']), m['examples'][c][0][0],
                                               '' if m['examples'][c][0][1] == 's' else '/' + m['examples'][c][0][1]))
        for c, n in m['reached_ptr'].items():
            ptr[c] += n
        sweep.update(m['sweep_arm'])
        sweep.update(m['sweep_thumb'])
    groups = collections.Counter()
    for c, n in tot.items():
        groups[isa_group(c)] += n
    key = {}
    for k, f in KEY.items():
        cls = {c: n for c, n in tot.items() if f(c)}
        key[k] = {'reached': sum(cls.values()), 'from_pointer_roots': sum(ptr.get(c, 0) for c in cls),
                  'classes': cls, 'where': {c: where[c] for c in cls}}
    svc_mods = collections.Counter()
    svc_t = 0
    for m in ok:
        for s in m['svc']:
            svc_mods[os.path.basename(m['name'])] += 1
            svc_t += s[1] == 'T'
    def bytes_of(kind):
        return sum(m.get('text_bytes', m['code_bytes']) for m in ok if (m['origin'].startswith('rofs')) == kind)
    return {
        'device': device, 'modules': len(mods), 'errors': [(m['name'], m['error']) for m in mods if 'error' in m],
        'code_bytes_core': bytes_of(False), 'code_bytes_rofs': bytes_of(True),
        'reached_bytes': sum(m['arm_bytes'] + m['thumb_bytes'] for m in ok),
        'reached_total': sum(tot.values()), 'by_isa': dict(groups),
        'classes': dict(tot.most_common()), 'classes_from_pointer_roots': dict(ptr),
        'sweep': dict(sweep.most_common()), 'class_where': dict(where), 'key': key,
        'svc_by_module': dict(svc_mods.most_common()), 'svc_thumb': svc_t,
        'unresolved_indirect': sum(m['unresolved_count'] for m in ok),
        'switch': dict(sum((collections.Counter(m['switch']) for m in ok), collections.Counter())),
        'notes': dict(sum((collections.Counter(m['notes']) for m in ok), collections.Counter())),
        'conflicts': sum(m['conflicts'] for m in ok),
        'rolled_back': dict(sum((collections.Counter(m['rolled_back']) for m in ok), collections.Counter())),
        'rolled_back_where': {c: ['%s+0x%x' % (os.path.basename(m['name']), m['rolled_back_where'][c])
                                  for m in ok if c in m['rolled_back_where']][:3]
                              for c in set(c for m in ok for c in m['rolled_back_where'])},
        'root_rejects': dict(sum((collections.Counter(m['root_rejects']) for m in ok), collections.Counter())),
        'unknown_reached': [[m['name']] + u for m in ok for u in m['unknown_reached']][:300],
        'runtime_codegen_imports': codegen, 'rofs_shadowing_xip': shadowed, 'seconds': round(secs, 1),
    }


def print_summary(s):
    print('user side only (kernel side: %d modules, %d reached, key %s)' % (
        s['kernel_side']['modules'], s['kernel_side']['reached_total'],
        {k: v['reached'] for k, v in s['kernel_side']['key'].items() if v['reached']}))
    print('device %s: %d modules (%d errors), code bytes core %d rofs %d, reached %d instructions (%d bytes), %.1f s'
          % (s['device'], s['modules'], len(s['errors']), s['code_bytes_core'], s['code_bytes_rofs'],
             s['reached_total'], s['reached_bytes'], s['seconds']))
    print('by ISA: ' + '  '.join('%s %d' % kv for kv in sorted(s['by_isa'].items())))
    print('%-34s %10s %8s %10s  %s' % ('class', 'reached', 'ptr', 'sweep', 'examples'))
    for c, n in s['classes'].items():
        print('%-34s %10d %8d %10s  %s' % (c, n, s['classes_from_pointer_roots'].get(c, 0),
                                          s['sweep'].get(c, ''), ' '.join(s['class_where'][c]) if n < 2000 else ''))
    print('key questions:')
    for k, v in s['key'].items():
        print('  %-16s %8d (pointer roots %d) %s' % (k, v['reached'], v['from_pointer_roots'],
                                                    ', '.join('%s=%d' % kv for kv in sorted(v['classes'].items()))[:200]))
    print('svc sites by module:', ', '.join('%s %d' % kv for kv in list(s['svc_by_module'].items())[:15]),
          '(Thumb %d)' % s['svc_thumb'])
    print('unresolved indirect jumps:', s['unresolved_indirect'], ' switches:', s['switch'], ' conflicts:', s['conflicts'])
    print('notes:', s['notes'])
    print('pointer/export roots rejected (straight walk):', s['root_rejects'])
    print('root closures undone at an implausible class:', s['rolled_back'])
    print('reached undefined encodings: %d' % len(s['unknown_reached']))
    for u in s['unknown_reached'][:25]:
        print('   ', u)
    print('run-time code imports:', {k: len(v) for k, v in s['runtime_codegen_imports'].items()})


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--device', default=os.environ.get('SYBORG_DEVICE'))
    ap.add_argument('--module', help='only modules whose path ends with this name')
    ap.add_argument('--json', help='output JSON (default build/hosted/arm64/census-<device>.json)')
    ap.add_argument('--jobs', type=int, default=max(1, (os.cpu_count() or 2) - 2))
    ap.add_argument('--rofs-limit', type=int, default=0, help='only the N largest ROFS images')
    ap.add_argument('--encodings', nargs='?', const='', metavar='OUT',
                    help='also write the distinct reached user-side encodings per class (default '
                         'build/hosted/arm64/encodings-<device>.json; firmware bytes: never commit)')
    a = ap.parse_args()
    global COLLECT_ENCODINGS
    COLLECT_ENCODINGS = a.encodings is not None
    t0 = time.time()
    p = device_paths(a.device)
    dev = a.device or 'default'
    jobs, shadowed = collect_jobs(p, a.module, a.rofs_limit)
    jobs.sort(key=lambda j: -len(j[3][0]) if j[0] == 'xip' else -len(j[3]))
    if len(jobs) > 1 and a.jobs > 1:
        with multiprocessing.Pool(a.jobs) as pool:
            mods = pool.map(_work, jobs, chunksize=1)
    else:
        mods = [_work(j) for j in jobs]
    if COLLECT_ENCODINGS:
        enc = merge_encodings(mods, dev)
        eout = a.encodings or os.path.join(ROOT, 'build', 'hosted', 'arm64', 'encodings-%s%s.json' % (
            dev, '-' + os.path.basename(a.module) if a.module else ''))
        os.makedirs(os.path.dirname(eout), exist_ok=True)
        with open(eout, 'w') as f:
            json.dump(enc, f)
        print('encodings: %s (%d classes, %d distinct)' % (eout, len(enc['classes']),
                                                          sum(len(e['enc']) for e in enc['classes'].values())))
    s = summarize(mods, runtime_codegen_imports(p), shadowed, time.time() - t0, dev)
    print_summary(s)
    out = a.json or os.path.join(ROOT, 'build', 'hosted', 'arm64', 'census-%s%s.json' % (
        dev, '-' + os.path.basename(a.module) if a.module else ''))
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, 'w') as f:
        json.dump({'summary': s, 'modules': mods}, f, indent=1)
    print('json:', out)


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""hosted-arm64 P4b: relocatable persistent units (src/hosted/xlat/unit, rt, a64 XB_OPT_RELOC), bounded open unit
files, unit file names that spell out the configuration. Runs the rt harness (src/hosted/xlat/rt/tests/xr_harness.c)
with the RAM program as a relocatable module (reloc=1: its identity is its "file", whatever its base) linked and
mapped at different addresses run after run, as Symbian's loader places a RAM-loaded EXE/DLL where there is room:
instruction bytes are the same, literal pools hold the addresses for that base.
  python3 tests/xlat_unit_reloc_test.py     (XU_REPORT=1 prints load times: same base, other base, translation)
"""
import os
import shutil
import struct
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xlat_rt_test as T  # noqa: E402
import xlat_unit_test as U  # noqa: E402

A, B, C = 0x10000000, 0x10020000, 0x1003c000      # three load addresses (page aligned, not 64 KB aligned: C)
ALL = U.ALL
LAZY, RSTACK, TRACE, LAZYLINKS = 0x200, 0x400, 0x800, 0x1000
SVCFAST, CTRACE = 0x2000, 0x4000     # speed round 3
SWITCHES = (0, 0xf, ALL, ALL | LAZY, ALL | RSTACK, ALL | TRACE, ALL | LAZY | RSTACK | TRACE,
            ALL | LAZY | RSTACK | TRACE | LAZYLINKS, ALL | CTRACE, ALL | LAZY | RSTACK | TRACE | SVCFAST | CTRACE)

# address-derived values: each printed one is base-independent only if every pc-relative address (adr, pc reads, return
# addresses, literal addresses) and every loader-relocated literal agree at the base the program runs at
ADDRS = r'''
_start:
    mov r0, #0
    adr r1, _start
    ldr r2, =_start
    sub r0, r1, r2
    svc #1                  @ 0: adr (a constant from the pc) = the loader's word
    mov r1, pc
    ldr r2, =here
here:
    sub r0, r1, r2
    svc #1                  @ 0: a pc read (here, the instruction after the ldr)
    bl f
ret1:
    svc #1                  @ 0: the return address (lr) = the loader's word
    ldr r5, =tf
    blx r5
    svc #1                  @ 0: Thumb adr, Thumb bl return address
    ldr r0, val
    svc #1                  @ 1234: a literal that is no address
    ldr r1, =table
    ldr r0, [r1, #4]
    svc #1                  @ 22: through a loader-relocated pointer
    mov r0, #0
    ldr r4, =150
1:  bl g                    @ calls and returns: inline caches, the shadow return stack
    ldr r5, =tg
    blx r5
    tst r4, #1
    addne r0, r0, #5        @ a conditional (traces go on across it)
    subs r4, r4, #1
    bne 1b
    svc #1                  @ 150 * 3 + 75 * 5 = 825
    svc #0
f:  ldr r2, =ret1
    sub r0, lr, r2
    bx lr
g:  add r0, r0, #1
    bx lr
val: .word 1234
table: .word 11, 22, 33
    .ltorg
.thumb
.thumb_func
tf: push {lr}
    adr r1, tdata
    ldr r2, =tdata
    subs r0, r1, r2
    bl tsub
tret:
    adds r0, r0, r1
    pop {pc}
.thumb_func
tsub:
    mov r1, lr
    ldr r2, =tret + 1
    subs r1, r1, r2
    bx lr
.thumb_func
tg: adds r0, #2
    bx lr
    .balign 4
tdata: .word 0
    .ltorg
.arm
'''
ADDRS_OUT = [0, 0, 0, 0, 1234, 22, 825]

# guest faults inside the relocated module (mode 'faults': each is reported, then skipped): exact pc and address
RFAULTS = r'''
_start:
    mov r0, #0x10
    ldr r2, =0x40000010
f1: ldr r3, [r2]            @ a data abort at 0x40000010
    ldr r2, =0x3000fff8
    ldr r4, =0x30000000
    ldm r4, {r5, r6}
f2: stm r2, {r4-r7}         @ crosses into the unmapped page at its third access
    bl romfn
    ldr r2, =romfn
f3: str r1, [r2]            @ a write to ROM code
f4: .word 0xe7f000f0        @ udf: an undefined instruction at its own address
    ldr r2, =f1
    ldr r0, [r2]            @ the module's own code, read through a loader-relocated pointer
    svc #1
    svc #0
    .ltorg
.section .rom, "ax"
romfn:
    add r0, r0, #1
    bx lr
.text
'''

# a literal fold in ROM (fixed addresses: folding stays on) and one in the relocatable module (off)
LITMIX = r'''
_start:
    bl romlit
    svc #1                  @ 7
    ldr r0, lit
    svc #1                  @ 5
    svc #0
lit: .word 5
.section .rom, "ax"
romlit:
    ldr r0, rlit
    bx lr
rlit: .word 7
.text
'''


# a module per page (idpage=1): pages visited in turn and then again for other blocks (a unit read again after the
# handle budget closed its file)
PAGES = '''
_start:
    mov r0, #0
    bl p1a
    bl p2a
    bl p3a
    bl p1b
    bl p2b
    bl p3b
    svc #1                  @ 1+2+3+10+20+30 = 66
    svc #0
''' + ''.join('''
    .balign 4096
p%da: add r0, r0, #%d
    bx lr
p%db: add r0, r0, #%d
    bx lr
''' % (k, k, k, 10 * k) for k in (1, 2, 3))


def R(name, src, link, d, **kw):
    kw.setdefault('reloc', 1)
    return U.R(name, src, store=d, link=link, **kw)


def strip_base(line, base):
    """main_regs line with every register inside the module made base-relative"""
    v = [int(x, 16) for x in line.split()]
    return [x - base if base <= x < base + 0x10000 else x for x in v]


@unittest.skipUnless(T.HAVE, 'needs aarch64-suse-linux-gcc, qemu-aarch64, llvm-mc, ld.lld')
class Relocatable(unittest.TestCase):
    def test_other_base_loads_everything(self):
        """stored at one base, loaded at two others: no translation, the same results, every switch set (chaining,
        inline caches, lazy metadata, the shadow return stack, traces); a unit keyed by the file identity only"""
        for o in SWITCHES:
            d = U.store('addrs_%x' % o)
            a = R('addrs', ADDRS, A, d, opts=o)
            self.assertEqual(a['out'], ADDRS_OUT, o)
            self.assertEqual(a['st_literal_blocks'], 0, o)
            self.assertEqual(a['st_reloc_blocks'], a['st_translations'], o)
            self.assertEqual(a['st_unit_appends'], a['st_translations'], o)
            for base in (B, C):
                b = R('addrs', ADDRS, base, d, opts=o)
                self.assertEqual(b['out'], ADDRS_OUT, (o, base))
                self.assertEqual(b['st_translations'], 0, (o, base))
                self.assertEqual(b['st_unit_loads'], a['st_translations'], (o, base))
                self.assertEqual(b['st_unit_reloc_loads'], b['st_unit_loads'], (o, base))
                self.assertGreater(b['st_unit_relocs'], 0, (o, base))
                self.assertEqual(b['st_unit_rejects'] + b['st_unit_bad_records'] + b['st_unit_bad_files'], 0, (o, base))
            # the same base again: loaded, nothing patched
            s = R('addrs', ADDRS, A, d, opts=o)
            self.assertEqual(s['st_translations'], 0, o)
            self.assertEqual(s['st_unit_reloc_loads'], 0, o)
            self.assertEqual(len(U.units(d)), 1, o)
            self.assertIn('-rel-', U.units(d)[0])
            hdr, recs = U.read_unit(U.units(d)[0])
            self.assertTrue(hdr['ok'])
            self.assertEqual((hdr['base'], hdr['kind'], hdr['flags']), (0, 2, 1))
            self.assertTrue(all(rc['pc'] < 0x10000 and rc['rbase'] == A and rc['eopts'] & 0x400 for rc in recs))
            if o & CTRACE:      # speed round 3: blocks with an inlined callee stored, loaded and moved like the rest
                self.assertGreater(a['st_ctrace_blocks'], 0, o)
                self.assertTrue(any(rc['clen'] and rc['ckey'] < 0x10000 for rc in recs), o)
            if o == ALL:
                self.assertGreater(b['st_links'], 0)
                self.assertGreater(b['st_ic_fills'] + b['st_jtab_fills'], 0)

    def test_records_from_several_bases_in_one_unit(self):
        """run 1 at A runs part of the module, run 2 at B loads it (moved) and translates the rest (records made at B),
        run 3 at C loads both kinds, every block moved from its own base"""
        src = ADDRS.replace('_start:\n', '_start:\n    b part2\npart1:\n', 1).replace('    svc #0\nf:', '    svc #0\npart2:\n'
                                                                                         '    bl g\n    svc #0\nf:', 1)
        for o in (0, ALL | LAZY | RSTACK | TRACE):
            d = U.store('several_%x' % o)
            a = R('several', src, A, d, opts=o)
            b = R('several', src, B, d, opts=o, entry='part1')
            c = R('several', src, C, d, opts=o, entry='part1')
            self.assertEqual(b['out'], ADDRS_OUT, o)
            self.assertEqual(c['out'], ADDRS_OUT, o)
            self.assertGreater(b['st_translations'], 0, o)
            self.assertGreater(b['st_unit_reloc_loads'], 0, o)
            self.assertEqual(c['st_translations'], 0, o)
            self.assertEqual(c['st_unit_reloc_loads'], c['st_unit_loads'], o)
            bases = {rc['rbase'] for rc in U.read_unit(U.units(d)[0])[1]}
            self.assertEqual(bases, {A, B}, o)
            self.assertGreater(a['st_translations'], 0)

    def test_faults_exact_at_the_new_base(self):
        """guest faults from moved blocks: the same exceptions and addresses, the faulting pc at the new base (data
        aborts, a multiple, a write to ROM code, an undefined instruction reported at its own address); with and
        without lazy metadata (tables rebuilt from the moved block), shared checks (rechecks), the guest view"""
        for o in (0, ALL, ALL | LAZY, ALL | LAZY | RSTACK | TRACE):
            for g in (0, 1):
                d = U.store('rfaults_%x_%d' % (o, g))
                a = R('rfaults', RFAULTS, A, d, opts=o, mode='faults', gbase=g)
                b = R('rfaults', RFAULTS, B, d, opts=o, mode='faults', gbase=g)
                self.assertEqual(b['st_translations'], 0, (o, g))
                self.assertGreater(b['st_unit_reloc_loads'], 0, (o, g))
                self.assertEqual(len(a['main_exit']), 4, (o, g))
                self.assertEqual(a['main_exit'][:3], b['main_exit'][:3], (o, g))
                self.assertEqual(a['main_exit'][:3], ['fault 1 40000010 0', 'fault 1 30010000 0',
                                                      'fault 1 %08x 0' % a['syms']['romfn']], (o, g))
                ua, ub = a['main_exit'][3].split(), b['main_exit'][3].split()
                self.assertEqual((ua[0], ua[1], ub[1]), ('fault', ub[1], ua[1]), (o, g))
                self.assertEqual((int(ua[2], 16), int(ub[2], 16)), (a['syms']['f4'], b['syms']['f4']), (o, g))
                for k, f in enumerate(('f1', 'f2', 'f3', 'f4')):
                    self.assertEqual(int(b['main_regs'][k].split()[15], 16), b['syms'][f], (o, g, f))
                    self.assertEqual(strip_base(a['main_regs'][k], A), strip_base(b['main_regs'][k], B), (o, g, f))
                self.assertEqual(a['out'], [0xe5923000])            # ldr r3, [r2] (f1's word, through a pointer)
                self.assertEqual(b['out'], a['out'])
                self.assertEqual(b['h_conv_bad'], 0)
                if o & LAZY:
                    self.assertEqual(b['st_meta_misses'], 0, (o, g))

    def test_stop_exact_at_the_new_base(self):
        for o in (0, ALL, ALL | LAZY | RSTACK | TRACE):
            d = U.store('rstop_%x' % o)
            R('rstop', T.STOP, A, d, opts=o, mode='stop', exit='exit')
            b = R('rstop', T.STOP, B, d, opts=o, mode='stop', exit='exit')
            self.assertEqual(b['st_translations'], 0, o)
            self.assertEqual(b['stop_more'], [1, 1, 1])
            for ex, line in zip(b['stop_exit'], b['stop_regs']):
                self.assertEqual(ex, 'stop 0 00000000 0')
                self.assertEqual(T.regs(line)[0][15], b['syms']['loop'], o)
            self.assertEqual(b['early_stop'][0].split()[2], '%08x' % B, o)

    def test_invalidation_and_smc_at_the_new_base(self):
        """IMB, unload/reload, page chain collisions and a write into a moved block's page (rocode=0 in the second
        run: write fault, drop, retry) at another base"""
        for o in (0, ALL, ALL | LAZY | RSTACK | TRACE):
            for name, src, out in (('imb', T.IMB, [1, 3, 3]), ('reload', T.RELOAD, [3, 203, 205, 256, 307]),
                                   ('collide', T.COLLIDE, [69])):
                d = U.store('r%s_%x' % (name, o))
                a = R(name, src, A, d, opts=o)
                b = R(name, src, B, d, opts=o)
                self.assertEqual(a['out'], out, (name, o))
                self.assertEqual(b['out'], out, (name, o))
                self.assertGreater(b['st_unit_reloc_loads'], 0, (name, o))
            d = U.store('rsmcload_%x' % o)
            a = R('smcload', U.SMCLOAD, A, d, opts=o, rocode=1)
            b = R('smcload', U.SMCLOAD, B, d, opts=o, rocode=0, entry='smc')
            self.assertEqual(b['out'], [1, 6], o)
            self.assertGreaterEqual(b['st_unit_reloc_loads'], 1, o)
            self.assertGreaterEqual(b['st_write_faults'], 1, o)

    def test_cache_full_with_moved_blocks(self):
        for o in (0, ALL | LAZY):
            d = U.store('rlife_%x' % o)
            R('life', T.LIFETIME, A, d, opts=o, cache=0x10000, filler='filler')
            b = R('life', T.LIFETIME, B, d, opts=o, cache=0x10000, filler='filler')
            self.assertEqual(b['out'], [1])
            self.assertEqual(T.regs(b['second_regs'][0])[0][0], 1600)
            self.assertGreaterEqual(b['st_cache_full'], 1)
            self.assertGreater(b['st_unit_reloc_loads'], 600)

    def test_literal_folding_on_for_rom_off_for_relocatable(self):
        """counters: literal_blocks counts the ROM block only; the relocatable module's literal load stays a load. A
        fixed RAM module (reloc=0, the identity of its bytes and base) still folds"""
        for o in (0x40, ALL):
            d = U.store('litmix_%x' % o)
            a = R('litmix', LITMIX, A, d, opts=o)
            self.assertEqual(a['out'], [7, 5])
            self.assertEqual(a['st_literal_blocks'], 1, o)       # romlit
            b = R('litmix', LITMIX, B, d, opts=o)
            self.assertEqual(b['out'], [7, 5])
            self.assertEqual(b['st_translations'], 0, o)
            e = U.store('litmix_fixed_%x' % o)
            f = R('litmix', LITMIX, A, e, opts=o, reloc=0)
            self.assertGreaterEqual(f['st_literal_blocks'], 2, o)     # romlit and the module's load
            self.assertEqual(f['st_reloc_blocks'], 0, o)
        # persistence off: everything folds as before P4b
        g = U.R('litmix', LITMIX, opts=ALL, reloc=1)
        self.assertGreaterEqual(g['st_literal_blocks'], 2)
        self.assertEqual(g['st_reloc_blocks'], 0)

    def test_changed_file_new_unit_changed_bytes_rejected(self):
        """another file identity: another unit (the old one unused); the same identity with another instruction (a
        loader that gave the same identity to other bytes): the record is refused against memory, translated again"""
        s = T.assemble('poke', U.POKE)[2]
        d = U.store('rpoke')
        a = R('poke', U.POKE, A, d)
        b = R('poke', U.POKE, B, d, fileid=0x77)
        self.assertEqual(b['st_unit_loads'], 0)
        self.assertEqual(len(U.units(d)), 2)
        c = R('poke', U.POKE, B, d, pokea=B + s['f'] - A, pokev=0xe2800005)
        self.assertEqual(c['out'], [6, 22])
        self.assertEqual(c['st_unit_rejects'], 1)
        self.assertEqual(c['st_translations'], 1)
        self.assertEqual(c['st_unit_reloc_loads'], a['st_translations'] - 1)

    def forge_reloc(self, path, change):
        """rewrite the first record with relocations: change(bytearray record, its dict, offset of its relocations)"""
        hdr, recs = U.read_unit(path)
        with open(path, 'r+b') as fh:
            b = bytearray(fh.read())
            for rc in recs:
                if rc['nrelocs']:
                    rec = bytearray(b[rc['off']:rc['off'] + rc['len']])
                    at = U.REC_HEAD + ((rc['gend'] - rc['pc'] + 3) & ~3) + rc['code'] + 16 * rc['nfaults'] + \
                        16 * rc['nsites']
                    change(rec, rc, at)
                    struct.pack_into('<Q', rec, rc['len'] - 8, U.checksum(bytes(rec[:rc['len'] - 8])))
                    b[rc['off']:rc['off'] + rc['len']] = rec
                    fh.seek(0)
                    fh.write(b)
                    return rc
        self.fail('no record with relocations')

    def test_forged_relocations_refused(self):
        def not_movw(rec, rc, at):
            # the first relocation moved to an earlier word that is no movz (still in order): the back end refuses it
            code = U.REC_HEAD + ((rc['gend'] - rc['pc'] + 3) & ~3)
            first = struct.unpack_from('<I', rec, at)[0]
            for o in range(0, first, 4):
                if struct.unpack_from('<I', rec, code + o)[0] & 0xffe00000 != 0x52800000:
                    struct.pack_into('<IB', rec, at, o, 0)
                    return
            self.fail('no word before the first relocation')

        """valid checksums, wrong relocations: a form or kind that does not exist, an offset beyond the code (format
        checks: bad record), an offset at an instruction that is not the form (the back end refuses to patch it at
        another base: rejected). At the base it was made at, the record needs no patching and still runs right"""
        cases = (('form', lambda rec, rc, at: struct.pack_into('<B', rec, at + 4, 7), 'st_unit_bad_records'),
                 ('kind', lambda rec, rc, at: struct.pack_into('<B', rec, at + 5, 9), 'st_unit_bad_records'),
                 ('beyond', lambda rec, rc, at: struct.pack_into('<I', rec, at, rc['code']), 'st_unit_bad_records'),
                 ('order', lambda rec, rc, at: struct.pack_into('<I', rec, at + 8, struct.unpack_from('<I', rec, at)[0])
                  if rc['nrelocs'] > 1 else struct.pack_into('<B', rec, at + 4, 7), 'st_unit_bad_records'),
                 ('notmovw', not_movw, 'st_unit_rejects'))
        for name, change, counter in cases:
            for o in (0, ALL):
                d = U.store('rforge_%s_%x' % (name, o))
                a = R('addrs', ADDRS, A, d, opts=o)
                self.forge_reloc(U.units(d)[0], change)
                b = R('addrs', ADDRS, B, d, opts=o)
                self.assertEqual(b['out'], ADDRS_OUT, (name, o))
                self.assertEqual(b[counter], 1, (name, o))
                self.assertEqual(b['st_translations'], 1, (name, o))
                self.assertEqual(a['out'], ADDRS_OUT)

    def test_corrupt_and_old_format_units(self):
        """a cut file, a flipped code byte, a garbled unit: refused, no crash, translated again; a format-2 unit under
        its old name is never opened; one under the current name is refused by its header and rewritten"""
        d = U.store('rdmg')
        a = R('addrs', ADDRS, A, d)
        u = U.units(d)[0]
        _, recs = U.read_unit(u)
        with open(u, 'r+b') as fh:
            fh.truncate(recs[-1]['off'] + recs[-1]['len'] // 2)
        b = R('addrs', ADDRS, B, d)
        self.assertEqual(b['out'], ADDRS_OUT)
        self.assertEqual(b['st_translations'], 1)
        with open(u, 'r+b') as fh:
            g = bytearray(fh.read())
            for i in range(U.HDR_BYTES, len(g)):
                g[i] ^= 0x5a
            fh.seek(0)
            fh.write(g)
        c = R('addrs', ADDRS, C, d)
        self.assertEqual(c['out'], ADDRS_OUT)
        self.assertEqual(c['st_unit_loads'], 0)
        # format 2: the same bytes with version 2 in the header (checksum valid), under the current name and the old
        e = U.store('rold')
        R('addrs', ADDRS, A, e)
        u = U.units(e)[0]
        with open(u, 'r+b') as fh:
            h = bytearray(fh.read(U.HDR_BYTES))
            struct.pack_into('<I', h, 4, 2)
            struct.pack_into('<Q', h, 72, U.checksum(bytes(h[:72])))
            fh.seek(0)
            fh.write(h)
        # the name is built: GitHub's secret scanner reads the literal (32 zeros + -hex-hex) as a Mailgun key
        shutil.copy(u, os.path.join(e, '0' * 32 + '-10000000-1234abcd.xu'))
        f = R('addrs', ADDRS, B, e)
        self.assertEqual(f['out'], ADDRS_OUT)
        self.assertEqual(f['st_unit_bad_files'], 1)
        self.assertEqual(f['st_unit_loads'], 0)
        self.assertEqual(R('addrs', ADDRS, C, e)['st_translations'], 0)

    def test_regression_switch_sets_never_share_a_unit_name(self):
        """bug 2026-12-02 (Pixel: 538 bad unit files after switching XLAT_OPTS): the name's 8-hex tag was a mix in
        which the lazy bit (bit 31 of the unit's options << 48) fell off, so XR_OPT_LAZY on and off shared every file
        name and each run emptied the other's units as foreign. Names now spell out options, format, code version,
        build id: alternating configurations never meet a bad file and each run after the first loads everything"""
        d = U.store('rnames')
        sets = (0, LAZY, ALL, ALL | LAZY, ALL | RSTACK, ALL | TRACE, ALL | LAZY | LAZYLINKS)
        for o in sets:
            R('addrs', ADDRS, A, d, opts=o)
        names = U.units(d)
        self.assertEqual(len(names), len(sets) - 1)           # LAZYLINKS writes the very records of LAZY
        for o in sets:
            r = R('addrs', ADDRS, B, d, opts=o)
            self.assertEqual(r['st_unit_bad_files'], 0, o)
            self.assertEqual(r['st_translations'], 0, o)
        e = U.store('rnames_build')
        R('addrs', ADDRS, A, e, build=1)
        R('addrs', ADDRS, A, e, build=2)
        self.assertEqual(len(U.units(e)), 2)
        r = R('addrs', ADDRS, A, e, build=1)
        self.assertEqual((r['st_unit_bad_files'], r['st_translations']), (0, 0))

    def test_open_file_budget(self):
        """more units than open handles (a module per page: BIG spans 7 units with ROM; uopen=2): every unit still
        loads, at most two store handles were open at once, handles were closed and reopened; fixed and relocatable"""
        for reloc in (0, 1):
            for o in (0, ALL):
                d = U.store('budget_%d_%x' % (reloc, o))
                # the smallest write buffer: runs are written (handles opened) during the run, not only at its end
                a = R('big', U.BIG, A, d, opts=o, idpage=1, uopen=2, reloc=reloc, ubuf=96 * 1024 + 8)
                self.assertGreaterEqual(a['st_unit_files'], 6)
                self.assertLessEqual(a['h_store_open_max'], 2)
                self.assertEqual(a['h_store_open_left'], 0)
                self.assertGreater(a['st_unit_handle_closes'], 0)
                b = R('big', U.BIG, B if reloc else A, d, opts=o, idpage=1, uopen=2, reloc=reloc)
                self.assertEqual(b['out'], [1500])
                self.assertLessEqual(b['h_store_open_max'], 2)
                self.assertEqual(b['st_unit_loads'], a['st_unit_appends'])
                self.assertLessEqual(b['st_translations'], 8)     # blocks across a page (no single module) only
                c = R('big', U.BIG, A, d, opts=o, idpage=1, nomap=1, uopen=2, reloc=reloc)   # reads, not mappings
                self.assertEqual(c['st_unit_loads'], a['st_unit_appends'])
                self.assertLessEqual(c['h_store_open_max'], 2)
                e = U.store('budget_pages_%d_%x' % (reloc, o))
                R('pages', PAGES, A, e, opts=o, idpage=1, uopen=2, reloc=reloc)
                f = R('pages', PAGES, B if reloc else A, e, opts=o, idpage=1, nomap=1, uopen=2, reloc=reloc)
                self.assertEqual(f['out'], [66])
                self.assertEqual(f['st_translations'], 0)
                self.assertGreater(f['st_unit_reopens'], 0)       # a unit read again after its handle was closed
                self.assertLessEqual(f['h_store_open_max'], 2)
        # the default budget (64) is not reached here: no handle closed
        d = U.store('budget_default')
        a = R('big', U.BIG, A, d, idpage=1)
        self.assertEqual(a['st_unit_handle_closes'], 0)

    def test_numbers(self):
        """load at the same base vs another base vs translating (XU_REPORT=1 prints them)"""
        rows = []
        for o in (0, ALL | LAZY | RSTACK | TRACE):
            d = U.store('rnum_%x' % o)
            a = R('num', U.BIG, A, d, opts=o)
            s = R('num', U.BIG, A, d, opts=o)
            b = R('num', U.BIG, B, d, opts=o)
            for r in (s, b):
                self.assertEqual(r['out'], [1500])
                self.assertEqual(r['st_translations'], 0)
            self.assertEqual(b['st_unit_reloc_loads'], b['st_unit_loads'])
            rows.append((o, a['st_translations'], a['st_translate_ticks'], s['st_unit_loads'], s['st_unit_load_ticks'],
                         b['st_unit_load_ticks'], b['st_unit_relocs'], a['st_host_bytes']))
        if os.environ.get('XU_REPORT'):
            for o, tr, tt, ld, st, bt, nr, hb in rows:
                print('\nopts %x: %d blocks; translate %.1f us each, load same base %.1f us, other base %.1f us '
                      '(%d relocations, %.2f per block); host bytes %d' % (o, tr, tt / 1e3 / tr, st / 1e3 / ld,
                                                                            bt / 1e3 / ld, nr, nr / ld, hb))


if __name__ == '__main__':
    unittest.main()

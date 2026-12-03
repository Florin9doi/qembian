#!/usr/bin/env python3
"""hosted-arm64 P4: the persistent translation cache (src/hosted/xlat/unit: unit files of stored blocks; rt: the load
path on a lookup miss and the append after a translation). Runs the rt harness (src/hosted/xlat/rt/tests/xr_harness.c,
static LP64 under qemu-aarch64) twice or more over one store directory (XR_STORE) and checks that the later runs load
instead of translating, give the same results, and that nothing stale, damaged, foreign or volatile is ever used.
Builds through tests/xlat_rt_test.py (same objects, same programs).
  python3 tests/xlat_unit_test.py        (XU_REPORT=1 prints the numbers: translations, loads, ticks)
"""
import atexit
import os
import shutil
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xlat_rt_test as T  # noqa: E402

HDR_MAGIC, REC_MAGIC, HDR_BYTES, REC_HEAD = 0x00554c58, 0x31525558, 80, 48     # format 4 (speed round 3)
M64 = (1 << 64) - 1
ALL = 0xff
RAM = 0x10000000
_tmp = tempfile.mkdtemp(prefix='xu_test_')
atexit.register(shutil.rmtree, _tmp, True)     # the suites filled the tmpfs once (2026-12-02)


def checksum(b):
    """xu_checksum (unit/xu_unit.c), the same function"""
    n = len(b)
    h = 0x9e3779b97f4a7c15 ^ n
    for i in range(0, n - n % 8, 8):
        h = ((h ^ struct.unpack_from('<Q', b, i)[0]) * 0xbf58476d1ce4e5b9) & M64
        h ^= h >> 29
    h = (h * 0x94d049bb133111eb) & M64
    return h ^ (h >> 32)


def read_unit(path):
    """(header dict, [record dict]) of a unit file; records as a reader that trusts nothing finds them"""
    with open(path, 'rb') as fh:
        b = fh.read()
    magic, ver, hb, tag, build, beh, eopts, base, size, kind, flags, id0, id1, dsize = \
        struct.unpack_from('<4IQ2I4I2QI', b, 0)
    hdr = dict(magic=magic, version=ver, tag=tag, build=build, eopts=eopts, base=base, size=size, kind=kind,
               flags=flags, data_size=dsize,
               ok=magic == HDR_MAGIC and checksum(b[:72]) == struct.unpack_from('<Q', b, 72)[0])
    recs, o = [], HDR_BYTES
    while o + REC_HEAD + 8 <= len(b):
        m, ln, key, gend, code, nfs, eo, meta, nrel, rbase, rdbase, ckey = struct.unpack_from('<12I', b, o)
        if m != REC_MAGIC or ln < REC_HEAD + 8 or ln % 8 or o + ln > len(b) or \
                checksum(b[o:o + ln - 8]) != struct.unpack_from('<Q', b, o + ln - 8)[0]:
            o += 8
            continue
        pc = key & ~1
        clen = ((meta >> 8) & 0xff) * 2     # format 4 (speed round 3): an inlined callee's bytes after the main range's
        recs.append(dict(off=o, len=ln, key=key, pc=pc, gend=gend, code=code, nfaults=nfs & 0xffff, nsites=nfs >> 16,
                         eopts=eo, meta=meta, nrelocs=nrel, rbase=rbase, rdbase=rdbase, ckey=ckey, clen=clen,
                         guest=b[o + REC_HEAD:o + REC_HEAD + gend - pc + clen]))
        o += ln
    return hdr, recs


def R(name, src, **kw):
    """a harness run; the RAM program is a read-only code segment (rocode=1, as a loaded image on the phone: only
    code the guest cannot write is stored) unless the case says otherwise"""
    kw.setdefault('rocode', 1)
    if os.environ.get('XU_LAZY'):     # speed round 2: every case with lazy metadata (XR_OPT_LAZY)
        kw['opts'] = kw.get('opts', 0) | 0x200
    return T.run(name, src, **kw)


def store(name):
    d = os.path.join(_tmp, name)
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    return d


def units(d):
    return sorted(os.path.join(d, n) for n in os.listdir(d) if n.endswith('.xu'))


def same_state(a, b):
    """the observable results of two runs: outputs, exits, final registers"""
    return (a['out'], a.get('exited'), a.get('main_exit'), a.get('main_regs'), a.get('final_regs')) == \
           (b['out'], b.get('exited'), b.get('main_exit'), b.get('main_regs'), b.get('final_regs'))


POKE = r'''
_start:
    mov r0, #1
    bl f
    svc #1                  @ 2 (f: + 1); a poked f: add r0, r0, #5 -> 6
    bl g
    svc #1                  @ + 16
    svc #0
f:  add r0, r0, #1
    bx lr
g:  add r0, r0, #16
    bx lr
'''

# XR_OPT_LITERAL: f folds its literal; a poked literal (same identity, idfix=1) must reject f's stored record
LITPOKE = r'''
_start:
    bl f
    svc #1                  @ 5; poked: 9
    svc #0
f:  ldr r0, lit
    bx lr
lit: .word 5
'''

RELAUNCH = r'''
_start:
    mov r0, #0
    bl f                    @ + 1: translated, stored
    adr r2, f
    mov r3, #8
    svc #3                  @ IMB: f's block dropped ("the app closed")
    bl f                    @ + 1 again: loaded from its unit in this very run
    svc #1                  @ 2
    svc #0
f:  add r0, r0, #1
    bx lr
'''

# calls through an inline cache (bx lr) and interworking, then a filler outside the module's identity (idlimit)
REL = r'''
_start:
    mov r0, #0
    ldr r4, =200
1:  add r0, r0, #3
    bl f
    ldr r5, =tf
    blx r5
    subs r4, r4, #1
    bne 1b
    svc #1
    svc #0
f:  eor r0, r0, #2
    bx lr
    .ltorg
.thumb
.thumb_func
tf: adds r0, #1
    bx lr
.arm
    .balign 4096
filler:
    .rept 300
    add r0, r0, #1
    b 1f
1:
    .endr
    svc #0
'''

# generated code in the module's own (identity-carrying) RAM: rewritten 20 times without IMB (write faults, then
# volatile with vol=4), then a ROM call
VOLRAM = r'''
_start:
    mov r0, #0
    ldr r2, =buf
    ldr r5, =0xe2800000
    ldr r6, =0xe12fff1e
    str r6, [r2, #4]
    mov r4, #1
1:  orr r1, r5, r4
    str r1, [r2]
    blx r2
    add r4, r4, #1
    cmp r4, #21
    bne 1b
    svc #1                  @ 210
    bl romfn
    svc #1                  @ 211
    svc #0
    .ltorg
    .balign 4096
buf: .word 0, 0
    .balign 4096
.section .rom, "ax"
romfn:
    add r0, r0, #1
    bx lr
.text
'''


# the stored run enters at _start (target only called); the second enters at smc: target is loaded, then written
SMCLOAD = r'''
_start:
    mov r0, #0
    bl target               @ + 1
    svc #1                  @ 1
    svc #0
smc:
    mov r0, #0
    bl target               @ + 1 (a loaded block)
    svc #1                  @ 1
    ldr r1, =0xe2800005     @ add r0, r0, #5
    adr r2, target
    str r1, [r2]            @ a write into the loaded block's page: fault, drop, retry
    bl target               @ + 5
    svc #1                  @ 6
    svc #0
target:
    add r0, r0, #1
    bx lr
    .ltorg
'''


# many distinct blocks (one add and a branch each, some loads, a call) for the buffer and the numbers
BIG = r'''
_start:
    mov r0, #0
    ldr r2, =0x30000000
    .rept 1500
    add r0, r0, #1
    ldr r1, [r2]
    str r0, [r2]
    b 1f
1:
    .endr
    svc #1                  @ 1500
    svc #0
    .ltorg
'''


def rel_expect(n):
    r0 = 0
    for _ in range(n):
        r0 = (((r0 + 3) ^ 2) + 1) & 0xffffffff
    return r0


@unittest.skipUnless(T.HAVE, 'needs aarch64-suse-linux-gcc, qemu-aarch64, llvm-mc, ld.lld')
class Persist(unittest.TestCase):
    def twice(self, name, src, opts=0, mode='run', **keys):
        d = store('%s_%x' % (name, opts))
        a = R(name, src, mode=mode, store=d, opts=opts, **keys)
        b = R(name, src, mode=mode, store=d, opts=opts, **keys)
        return d, a, b

    def test_second_run_loads_everything(self):
        """every block of the second run comes from the unit (0 translations), same results; each switch set"""
        for o in (0, 1, 5, 9, 0xf, 0x10, 0x20, 0x40, 0x80, ALL, ALL | 0x200, ALL | 0x400, ALL | 0x800, ALL | 0xe00,
                  ALL | 0x1e00):     # + XR_OPT_LAZYLINKS (no refs)
            d, a, b = self.twice('basic', T.BASIC, opts=o)
            self.assertEqual(a['out'], [55, 165, 3172, 8172, 8173, 8174], o)
            self.assertTrue(same_state(a, b), o)
            self.assertEqual(a['st_unit_appends'], a['st_translations'], o)
            self.assertEqual(a['st_unit_loads'], 0, o)
            self.assertEqual(b['st_translations'], 0, o)
            self.assertEqual(b['st_unit_loads'], a['st_translations'], o)
            self.assertEqual(b['st_unit_appends'], 0, o)
            self.assertEqual(b['st_unit_rejects'] + b['st_unit_bad_records'], 0, o)
            self.assertEqual(len(units(d)), 1, o)
            hdr, recs = read_unit(units(d)[0])
            self.assertTrue(hdr['ok'])
            self.assertEqual(len(recs), a['st_translations'])
            if o == ALL:
                self.assertGreater(b['st_links'], 0)       # loaded blocks link and cache like translated ones
                self.assertGreater(b['st_ic_fills'] + b['st_jtab_fills'], 0)

    def test_read_path_without_mapping(self):
        d, a, b = self.twice('basic_nomap', T.BASIC, opts=ALL, nomap=1)
        self.assertTrue(same_state(a, b))
        self.assertEqual(b['st_translations'], 0)
        self.assertEqual(b['h_store_maps'], 0)
        self.assertGreater(b['h_store_reads'], 0)

    def test_rom_and_ram_modules_are_separate_units(self):
        """FAULTS calls into ROM: two units (a ROM module, the RAM program); guest faults from loaded blocks are exact"""
        for o in (0, ALL):
            d, a, b = self.twice('faults', T.FAULTS, opts=o, mode='faults')
            self.assertEqual(len(units(d)), 2, o)
            kinds = sorted(read_unit(u)[0]['kind'] for u in units(d))
            self.assertEqual(kinds, [1, 2])
            self.assertTrue(same_state(a, b), o)
            self.assertEqual(b['main_exit'][0], 'fault 1 40000010 0')
            self.assertEqual(b['st_translations'], 0, o)
            self.assertEqual(b['st_guest_faults'], 5, o)
            self.assertEqual(b['h_conv_bad'], 0)

    def test_lazy_units_carry_no_fault_tables_and_fault_exactly(self):
        """speed round 2 (XR_OPT_LAZY 0x200): ROM records (rocode=2) hold no fault table but the meta word (instruction
        bytes / 2, literal window); the unit's options word has the lazy bits (another configuration never opens it);
        loaded blocks rebuild their tables on a fault, exactly as translated ones, with and without the guest view.
        Review 2026-12-02 (finding 4): records of loaded code segments (rocode=1) carry their tables (code there can be
        replaced under a running block), so their faults need no rebuild"""
        for o in (0x200, ALL | 0x200, ALL | 0x1200):     # 0x1200: + XR_OPT_LAZYLINKS (the same records)
            for g in (0, 1):
                for ro in (2, 1):
                    d, a, b = self.twice('lzf_%d_%d' % (g, ro), T.FAULTS, opts=o, mode='faults', gbase=g, rocode=ro)
                    self.assertTrue(same_state(a, b), o)
                    self.assertEqual(b['st_translations'], 0, o)
                    self.assertEqual(b['st_guest_faults'], 5, o)
                    self.assertEqual(b['st_meta_misses'], 0, o)
                    if ro == 2:
                        self.assertGreater(b['st_meta_rebuilds'], 0, o)
                    else:
                        self.assertEqual(b['st_meta_rebuilds'], 0, o)
                    nf = 0
                    for u in units(d):
                        hdr, recs = read_unit(u)
                        self.assertEqual(hdr['eopts'] & 0xc0000000, 0xc0000000)
                        self.assertTrue(recs)
                        for rc in recs:
                            nf += rc['nfaults']
                            self.assertGreater(rc['meta'] & 0xff, 0)
                            self.assertLessEqual(2 * (rc['meta'] & 0xff), rc['gend'] - rc['pc'])
                    if ro == 2:
                        self.assertEqual(nf, 0, o)
                    else:
                        self.assertGreater(nf, 0, o)

    def test_changed_module_new_identity(self):
        """one instruction changed between runs and the identity with it (a new build of the module): a new unit, the
        old one untouched and unused"""
        d = store('poke_id')
        s = T.assemble('poke', POKE)[2]
        a = R('poke', POKE, store=d)
        b = R('poke', POKE, store=d, pokea=s['f'], pokev=0xe2800005)
        self.assertEqual(a['out'], [2, 18])
        self.assertEqual(b['out'], [6, 22])
        self.assertEqual(b['st_unit_loads'], 0)
        self.assertEqual(len(units(d)), 2)

    def test_changed_literal_rejects_the_record(self):
        """XR_OPT_LITERAL: a stored block covers the literal it folded (its guest bytes include it): the same module
        identity with another literal value rejects the record and translates again"""
        for opts in (0x40, ALL):
            d = store('litpoke_%x' % opts)
            s = T.assemble('litpoke', LITPOKE)[2]
            a = R('litpoke', LITPOKE, store=d, idfix=1, opts=opts)
            self.assertEqual(a['out'], [5])
            self.assertGreater(a['st_literal_blocks'], 0)
            b = R('litpoke', LITPOKE, store=d, idfix=1, opts=opts, pokea=s['lit'], pokev=9)
            self.assertEqual(b['out'], [9], opts)
            self.assertEqual(b['st_unit_rejects'], 1, opts)
            self.assertEqual(b['st_translations'], 1, opts)
            c = R('litpoke', LITPOKE, store=d, idfix=1, opts=opts)
            self.assertEqual(c['out'], [5], opts)
            self.assertEqual(c['st_translations'], 0, opts)

    def test_changed_bytes_same_identity_rejected(self):
        """same identity, changed bytes (idfix=1): the stored f is rejected against memory and translated again; both
        versions are kept and each later run loads the matching one"""
        d = store('poke_fix')
        s = T.assemble('poke', POKE)[2]
        a = R('poke', POKE, store=d, idfix=1)
        b = R('poke', POKE, store=d, idfix=1, pokea=s['f'], pokev=0xe2800005)
        self.assertEqual(b['out'], [6, 22])
        self.assertEqual(b['st_unit_rejects'], 1)
        self.assertEqual(b['st_translations'], 1)
        self.assertEqual(b['st_unit_loads'], a['st_translations'] - 1)
        c = R('poke', POKE, store=d, idfix=1)
        self.assertEqual(c['out'], [2, 18])
        self.assertEqual(c['st_translations'], 0)
        e = R('poke', POKE, store=d, idfix=1, pokea=s['f'], pokev=0xe2800005)
        self.assertEqual(e['out'], [6, 22])
        self.assertEqual(e['st_translations'], 0)
        self.assertEqual(len(units(d)), 1)
        self.assertEqual(len(read_unit(units(d)[0])[1]), a['st_translations'] + 1)

    def test_unit_of_previous_emitter_ignored(self):
        """code size work (2026-12-01): units of an older emitter (code version 1, the P3b switches without
        XB_OPT_COMPACT) are never opened by the current one, whatever their configuration: their blocks are translated
        again and stored in a unit of their own; a unit forged under the current name is refused by its header"""
        for o in (0, 0xf, ALL):
            d = store('cver_%x' % o)
            old = R('basic', T.BASIC, store=d, opts=o, cver=1)
            self.assertEqual(R('basic', T.BASIC, store=d, opts=o, cver=1)['st_translations'], 0, o)   # it loads itself
            new = R('basic', T.BASIC, store=d, opts=o)
            self.assertEqual(new['out'], old['out'], o)
            self.assertEqual(new['st_unit_loads'], 0, o)
            self.assertEqual(new['st_translations'], old['st_translations'], o)
            self.assertEqual(len(units(d)), 2, o)
        # the phone's previous configuration (P3b, 0xf) under the current one (ALL = 0xf + COMPACT): never opened
        d = store('cver_opts')
        R('basic', T.BASIC, store=d, opts=0xf, cver=1)
        n = R('basic', T.BASIC, store=d, opts=ALL)
        self.assertEqual(n['st_unit_loads'], 0)
        # forged: the old emitter's unit under the current emitter's name
        e, f = store('cver_forge_old'), store('cver_forge_new')
        R('basic', T.BASIC, store=e, opts=ALL, cver=1)
        R('basic', T.BASIC, store=f, opts=ALL)
        shutil.copy(units(e)[0], units(f)[0])
        g = R('basic', T.BASIC, store=f, opts=ALL)
        self.assertEqual(g['st_unit_loads'], 0)
        self.assertEqual(g['st_unit_bad_files'], 1)
        self.assertEqual(g['out'], n['out'])

    def test_other_emitter_options_and_builds_ignored(self):
        """the key holds the emitter options and the build id: other units are never opened; a unit forged under
        another configuration's name is refused by its header, emptied and written again"""
        d = store('eopts')
        a = R('basic', T.BASIC, store=d, opts=ALL)
        b = R('basic', T.BASIC, store=d, opts=0)
        self.assertEqual(b['st_unit_loads'], 0)
        self.assertEqual(len(units(d)), 2)
        c = R('basic', T.BASIC, store=d, opts=ALL, build=7)
        self.assertEqual(c['st_unit_loads'], 0)
        self.assertEqual(len(units(d)), 3)
        self.assertEqual(a['out'], b['out'])
        self.assertEqual(a['out'], c['out'])
        # forge: the ALL unit's bytes under the plain configuration's name
        e = store('forge')
        R('basic', T.BASIC, store=e, opts=0)
        plain = units(e)[0]
        f = store('forge_all')
        R('basic', T.BASIC, store=f, opts=ALL)
        shutil.copy(units(f)[0], plain)
        g = R('basic', T.BASIC, store=e, opts=0)
        self.assertEqual(g['out'], a['out'])
        self.assertEqual(g['st_unit_loads'], 0)
        self.assertEqual(g['st_unit_bad_files'], 1)
        self.assertTrue(read_unit(plain)[0]['ok'])
        # the plain configuration's emitter options: 0, or XB_OPT_GBASE when every run goes through the guest view
        self.assertEqual(read_unit(plain)[0]['eopts'], (0x80 if int(os.environ.get('XR_GBASE', '0'), 16) else 0) |
                         (0xc0000000 if os.environ.get('XU_LAZY') else 0))
        h = R('basic', T.BASIC, store=e, opts=0)
        self.assertEqual(h['st_translations'], 0)

    def test_regression_cut_tail_is_cut_not_counted_every_run(self):
        """a unit cut in its last record (the Pixel: a hang during an append) kept the cut bytes for ever: every run
        skipped them and counted a bad record again (158 on the Pixel at every boot). Now the run's first write
        shortens the file to its last good record, and the runs after see no bad record"""
        for o in (0, ALL, 0x6eff):
            d, a, b = self.twice('cut%x' % o, T.BASIC, opts=o)
            u = units(d)[0]
            _, recs = read_unit(u)
            good_end = recs[-2]['off'] + recs[-2]['len']
            with open(u, 'r+b') as fh:
                fh.truncate(recs[-1]['off'] + recs[-1]['len'] // 2)
            r = R('cut%x' % o, T.BASIC, store=d, opts=o)
            self.assertTrue(same_state(a, r), o)
            self.assertEqual(r['st_unit_cut_tails'], 1, o)
            self.assertLessEqual(r['st_unit_bad_records'], 1, o)   # 0 when the cut left less than a record head
            self.assertEqual(r['st_translations'], 1, o)
            _, recs2 = read_unit(u)
            self.assertEqual(len(recs2), len(recs), o)
            self.assertEqual(recs2[-1]['off'], good_end, o)     # the new record starts where the good ones ended
            self.assertEqual(os.path.getsize(u), recs2[-1]['off'] + recs2[-1]['len'], o)
            r = R('cut%x' % o, T.BASIC, store=d, opts=o)
            self.assertEqual((r['st_unit_bad_records'], r['st_unit_cut_tails'], r['st_translations']), (0, 0, 0), o)
            self.assertTrue(same_state(a, r), o)

    def test_cut_tail_of_header_only_bytes(self):
        """bytes after the header that no record claims (a record cut before its head was whole): cut too"""
        d, a, b = self.twice('cuthead', T.BASIC, opts=ALL)
        u = units(d)[0]
        _, recs = read_unit(u)
        with open(u, 'r+b') as fh:
            fh.truncate(recs[-1]['off'] + 12)
        r = R('cuthead', T.BASIC, store=d, opts=ALL)
        self.assertEqual(r['st_unit_cut_tails'], 1)
        self.assertEqual(r['st_translations'], 1)
        r = R('cuthead', T.BASIC, store=d, opts=ALL)
        self.assertEqual((r['st_unit_bad_records'], r['st_unit_cut_tails'], r['st_translations']), (0, 0, 0))

    def test_damaged_units(self):
        """truncated in a record, a flipped byte in code, a flipped header: records rejected, never run, no crash; the
        lost blocks are translated and stored again, the run after loads everything"""
        for o in (0, ALL):
            d, a, b = self.twice('dmg', T.BASIC, opts=o)
            u = units(d)[0]
            _, recs = read_unit(u)
            n = len(recs)
            # 1: cut the file in the middle of its last record
            with open(u, 'r+b') as fh:
                fh.truncate(recs[-1]['off'] + recs[-1]['len'] // 2)
            r = R('dmg', T.BASIC, store=d, opts=o)
            self.assertTrue(same_state(a, r), o)
            self.assertEqual(r['st_translations'], 1)
            self.assertEqual(r['st_unit_loads'], n - 1)
            r = R('dmg', T.BASIC, store=d, opts=o)
            self.assertEqual(r['st_translations'], 0, 'regression: records appended after a cut-off one are found')
            self.assertTrue(same_state(a, r), o)
            # 2: a flipped byte in the code of a record
            _, recs = read_unit(u)
            victim = recs[3]
            with open(u, 'r+b') as fh:
                fh.seek(victim['off'] + REC_HEAD + ((victim['gend'] - victim['pc'] + 3) & ~3) + 4)
                c = fh.read(1)
                fh.seek(-1, 1)
                fh.write(bytes([c[0] ^ 0x40]))
            r = R('dmg', T.BASIC, store=d, opts=o)
            self.assertTrue(same_state(a, r), o)
            self.assertEqual(r['st_unit_bad_records'], 1)      # the flipped record (the cut one's remains were cut off)
            self.assertEqual(r['st_translations'], 1)
            # 3: a flipped header: the whole unit is emptied and written again
            with open(u, 'r+b') as fh:
                fh.seek(20)
                fh.write(b'\x55')
            r = R('dmg', T.BASIC, store=d, opts=o)
            self.assertTrue(same_state(a, r), o)
            self.assertEqual(r['st_unit_bad_files'], 1)
            self.assertEqual(r['st_unit_loads'], 0)
            r = R('dmg', T.BASIC, store=d, opts=o)
            self.assertEqual(r['st_translations'], 0)
            # 4: garbage everywhere after the header (every byte flipped)
            with open(u, 'r+b') as fh:
                b2 = bytearray(fh.read())
                for i in range(HDR_BYTES, len(b2)):
                    b2[i] ^= 0xa5
                fh.seek(0)
                fh.write(b2)
            r = R('dmg', T.BASIC, store=d, opts=o)
            self.assertTrue(same_state(a, r), o)
            self.assertEqual(r['st_unit_loads'], 0)
            self.assertEqual(r['st_translations'], a['st_translations'])

    def forge(self, path, pick, change):
        """rewrite the first record pick() accepts with change(bytearray record, its dict), checksum made valid again"""
        hdr, recs = read_unit(path)
        with open(path, 'r+b') as fh:
            b = bytearray(fh.read())
            for rc in recs:
                if pick(rc, b):
                    rec = bytearray(b[rc['off']:rc['off'] + rc['len']])
                    change(rec, rc)
                    struct.pack_into('<Q', rec, rc['len'] - 8, checksum(bytes(rec[:rc['len'] - 8])))
                    b[rc['off']:rc['off'] + rc['len']] = rec
                    fh.seek(0)
                    fh.write(b)
                    return rc
        self.fail('no record to forge')

    def test_forged_records_with_valid_checksums_refused(self):
        """the checksum protects against damage only (plan 6 "Trust"); records are still checked: an inline cache's
        jump-table sequence that is not the emitter's (refused by the back end's relocate), a fault entry beyond the
        code (refused by the format checks), other emitter options in a record. Each is translated instead"""
        def sites_at(rc):
            return REC_HEAD + ((rc['gend'] - rc['pc'] + rc['clen'] + 3) & ~3) + rc['code'] + 16 * rc['nfaults']

        def has_ic(rc, b):
            o = rc['off'] + sites_at(rc)
            return any(b[o + 16 * k + 14] == 1 for k in range(rc['nsites']))

        def bad_jtab(rec, rc, at=0):
            o = sites_at(rc)
            for k in range(rc['nsites']):
                host, stub, _, _, kind, _ = struct.unpack_from('<3IHBB', rec, o + 16 * k)
                if kind == 1:   # XB_OPT_COMPACT: the miss path is `ldr x16, [x28, #ic_miss]; blr x16` (at 0); without
                    # it the jump table's adrp + add are 12 bytes into the miss path
                    struct.pack_into('<I', rec, REC_HEAD + ((rc['gend'] - rc['pc'] + 3) & ~3) + stub + at, 0xd503201f)
                    return

        def bad_fault(rec, rc):
            struct.pack_into('<I', rec, sites_at(rc) - 16 * rc['nfaults'], rc['code'] + 64)

        def bad_eopts(rec, rc):
            struct.pack_into('<I', rec, 24, 0)

        cases = (('jtab', has_ic, bad_jtab, 'st_unit_rejects', ALL),
                 ('jtab_p3b', has_ic, lambda rec, rc: bad_jtab(rec, rc, 12), 'st_unit_rejects', 0xf),
                 ('fault', lambda rc, b: rc['nfaults'] > 0, bad_fault, 'st_unit_bad_records', ALL),
                 ('eopts', lambda rc, b: True, bad_eopts, 'st_unit_bad_records', ALL))
        for name, pick, change, counter, opts in cases:
            if name == 'fault' and os.environ.get('XU_LAZY'):
                continue        # lazy metadata: records carry no fault table
            d, a, b = self.twice('forge_' + name, T.BASIC, opts=opts)
            self.forge(units(d)[0], pick, change)
            r = R('forge_' + name, T.BASIC, store=d, opts=opts)
            self.assertTrue(same_state(a, r), name)
            self.assertEqual(r[counter], 1, name)
            self.assertEqual(r['st_translations'], 1, name)

    def test_regression_records_after_cut_off_record_found(self):
        """bug 2026-12-01 (design review, before the first run): a unit cut inside a record (a crash during an append)
        and appended to afterwards (after alignment padding): the cut record's length field spans into the new
        records, so the scan jumped over the first one and that block was translated again on every run. Now a record
        not followed by another record's start is accepted only if its checksum holds. Each switch set, the phone's
        among them (every run of one case with the same options: test bug 2026-12-02, the later runs took XR_OPTS
        while the first two used 0, so they opened another unit and it looked as if the cut lost 18 of 21 records)"""
        for o in (0, ALL, ALL | 0x200, 0xeff, 0x6eff):
            d, a, b = self.twice('cut', T.BASIC, opts=o)
            u = units(d)[0]
            _, recs = read_unit(u)
            with open(u, 'r+b') as fh:
                fh.truncate(recs[-1]['off'] + recs[-1]['len'] // 2 + 3)     # unaligned too: padding before the new record
            r = R('cut', T.BASIC, store=d, opts=o)
            self.assertEqual((r['st_translations'], r['st_unit_loads']), (1, len(recs) - 1), o)
            r = R('cut', T.BASIC, store=d, opts=o)
            self.assertEqual(r['st_translations'], 0, o)
            self.assertEqual(r['st_unit_loads'], len(recs), o)
            self.assertTrue(same_state(a, r), o)
            self.assertEqual(len(units(d)), 1, o)

    def test_regression_generated_code_in_writable_module_page_not_stored(self):
        """bug 2026-12-01 (first run of these tests): code a program generated into a writable page of its own module
        before running it was stored (its page was not yet watched, so no write had been seen). Correct on load (the
        bytes are checked), but plan 5.7 stores only code in a read-only state: now only code-ro pages are stored"""
        d = store('genwr')
        a = R('genwr', VOLRAM, store=d, rocode=0, vol=4)
        self.assertEqual(a['out'], [210, 211])
        self.assertEqual(a['st_unit_appends'], 1)                       # romfn (the ROM module) only
        self.assertEqual([read_unit(u)[0]['kind'] for u in units(d)], [1])

    def test_code_that_changes_is_never_stored(self):
        """a module whose pages the guest may write (rocode=0): SMC in its own page, generated code turned volatile,
        a kernel write: nothing of it is stored (only code-ro pages are), only the ROM module's block; the next runs
        are correct"""
        for o in (0, ALL):
            for name, src, out, keys in (('smc', T.SMC, [1, 6, 106], {}), ('tsmc', T.THUMB_SMC, [1, 10], {}),
                                         ('volram', VOLRAM, [210, 211], {'vol': 4}), ('kwrite', T.KWRITE, [17], {})):
                d = store('%s_%x' % (name, o))
                a = R(name, src, store=d, opts=o, rocode=0, **keys)
                b = R(name, src, store=d, opts=o, rocode=0, **keys)
                self.assertEqual(a['out'], out, (name, o))
                self.assertEqual(b['out'], out, (name, o))
                for u in units(d):
                    hdr, recs = read_unit(u)
                    self.assertEqual(hdr['kind'], 1, (name, o))       # the ROM module's unit only
                self.assertEqual(b['st_unit_loads'], 1 if name == 'volram' else 0, (name, o))
                self.assertEqual(b['st_translations'], a['st_translations'] - b['st_unit_loads'], (name, o))
                if name == 'volram':
                    self.assertEqual(a['st_volatile_pages'], 1)
                    self.assertEqual(b['st_volatile_pages'], 1)

    def test_loaded_block_then_its_page_written(self):
        """a block stored from a read-only code segment, loaded in a run where its page is writable and the program
        writes it: the write faults, the loaded block is dropped and the instruction retried, exactly as for a
        translated block; nothing from that run is stored"""
        for o in (0, ALL):
            d = store('smcload_%x' % o)
            a = R('smcload', SMCLOAD, store=d, opts=o, rocode=1)
            self.assertEqual(a['out'], [1])
            b = R('smcload', SMCLOAD, store=d, opts=o, rocode=0, entry='smc')
            self.assertEqual(b['out'], [1, 6])
            self.assertGreaterEqual(b['st_unit_loads'], 1)
            self.assertGreaterEqual(b['st_write_faults'], 1)
            self.assertEqual(b['st_unit_appends'], 0)

    def test_loaded_blocks_stop_invalidate_and_write_fault_like_translated(self):
        for o in (0, ALL):
            d, a, b = self.twice('stop', T.STOP, opts=o, mode='stop', exit='exit')
            self.assertEqual(b['st_translations'], 0, o)
            self.assertEqual(b['stop_more'], [1, 1, 1])
            for ex, line in zip(b['stop_exit'], b['stop_regs']):
                self.assertEqual(ex, 'stop 0 00000000 0')
                self.assertEqual(T.regs(line)[0][15], b['syms']['loop'])
            for name, src, out in (('imb', T.IMB, [1, 3, 3]), ('reload', T.RELOAD, [3, 203, 205, 256, 307]),
                                   ('collide', T.COLLIDE, [69])):
                d, a, b = self.twice(name, src, opts=o)
                self.assertEqual(a['out'], out, (name, o))
                self.assertTrue(same_state(a, b), (name, o))
                self.assertGreater(b['st_unit_loads'], 0, (name, o))
            self.assertEqual(b['st_write_faults'], 2)

    def test_cache_full_and_retire_with_loaded_blocks(self):
        """LIFETIME's filler through a 64 KB cache (flushes / region retires) with loaded blocks; parked-thread fills
        in the epoch configuration"""
        for o in (0, ALL):
            d, a, b = self.twice('life', T.LIFETIME, opts=o, cache=0x10000, filler='filler')
            self.assertEqual(b['out'], [1])
            self.assertEqual(b['second_exit'], ['stop 0 00000000 0'])
            self.assertEqual(T.regs(b['second_regs'][0])[0][0], 1600)
            self.assertGreaterEqual(b['st_cache_full'], 1)
            self.assertGreater(b['st_unit_loads'], 600)
            self.assertEqual(b['st_unit_rejects'], 0)
            # the longest stalls (2026-12-02, the Pixel's unexplained 406 ms): timed where they happen
            self.assertGreater(a['st_translate_max_ticks'], 0, o)
            self.assertGreater(b['st_unit_open_max_ticks'], 0, o)
            self.assertGreater(b['st_unit_load_max_ticks'], 0, o)
            if o:   # the epoch configuration's make_room (the plain one's flush_all is not timed)
                self.assertGreater(b['st_flush_max_ticks'], 0, o)
        n = 4000
        src = T.PARK.replace('ITER', str(n))
        d, a, b = self.twice('parkfill', src, opts=ALL | 0x100, mode='park', act=6, n=8, wait=1, cache=0x10000,
                             filler='filler')
        for r in (a, b):
            self.assertEqual(r['out'], [T.park_expect(n)])
            self.assertEqual(r['st_cache_held'], 0)
        self.assertGreater(b['st_unit_loads'], 0)

    def test_relocated_to_other_cache_offsets(self):
        """the second run's blocks land elsewhere (another thread translates 300 blocks outside the module first):
        inline caches and jump tables work from the relocated code; units are byte-identical however the cache was
        laid out (reproducible: no host address in a unit)"""
        s = T.assemble('rel', REL)[2]
        for o in (0, ALL):
            d = store('rel_%x' % o)
            a = R('rel', REL, store=d, opts=o, idlimit=s['filler'], probe='f')
            b = R('rel', REL, store=d, opts=o, idlimit=s['filler'], probe='f', warm=s['filler'])
            self.assertEqual(a['out'], [rel_expect(200)])
            self.assertEqual(b['out'], [rel_expect(200)])
            self.assertEqual(b['st_translations'], 301)        # the filler (no identity) only
            self.assertEqual(b['st_unit_no_id'], 301)
            self.assertEqual(b['st_unit_loads'], a['st_translations'])
            pa, pb = a['probe'][0].split(), b['probe'][0].split()
            self.assertEqual((pa[0], pb[0]), ('0', '1'))
            self.assertNotEqual(int(pa[1], 16) >> 12, int(pb[1], 16) >> 12)
            if o == ALL:
                self.assertGreater(b['st_ic_fills'] + b['st_jtab_fills'], 0)
            e = store('rel2_%x' % o)
            R('rel', REL, store=e, opts=o, idlimit=s['filler'], warm=s['filler'])
            with open(units(d)[0], 'rb') as f1, open(units(e)[0], 'rb') as f2:
                self.assertEqual(f1.read(), f2.read(), o)

    def test_block_needed_again_in_the_same_run(self):
        """an app closed and started again within one run: its blocks come back from the unit (the write buffer)"""
        for o in (0, ALL):
            d = store('relaunch_%x' % o)
            a = R('relaunch', RELAUNCH, store=d, opts=o)
            self.assertEqual(a['out'], [2])
            self.assertEqual(a['st_unit_loads'], 1)
            self.assertEqual(a['st_unit_appends'], a['st_translations'])

    def test_small_tables_and_buffer(self):
        """one unit file allowed (the ROM module is not stored, counted), the smallest write buffer (flushed many times
        during the run), a 4096-entry index"""
        d, a, b = self.twice('faults_full', T.FAULTS, opts=ALL, mode='faults', ufiles=1)
        self.assertTrue(same_state(a, b))
        self.assertGreaterEqual(a['st_unit_full'], 1)
        self.assertEqual(len(units(d)), 1)
        d, a, b = self.twice('big_buf', BIG, opts=ALL, ubuf=96 * 1024 + 8, ibits=12)
        self.assertEqual(b['out'], [1500])
        self.assertGreater(a['st_unit_append_bytes'], 96 * 1024 + 8)
        self.assertGreaterEqual(a['h_store_appends'], 3)             # the header, then a run per buffer flush
        self.assertEqual(b['st_translations'], 0)
        self.assertEqual(b['st_unit_rejects'], 0)

    def test_unwritable_store(self):
        """a store that cannot be written: counted write errors, the run is correct"""
        d = os.path.join(_tmp, 'missing', 'dir')
        r = R('basic', T.BASIC, store=d)
        self.assertEqual(r['out'], [55, 165, 3172, 8172, 8173, 8174])
        self.assertGreater(r['fini_unit_write_errors'], 0)

    def test_persistence_off_is_unchanged(self):
        """no store: no identity calls, no unit counters (today's behaviour)"""
        r = R('basic', T.BASIC)
        self.assertEqual(r['h_id_calls'], 0)
        self.assertEqual(r['st_unit_misses'] + r['st_unit_no_id'] + r['st_unit_files'], 0)

    def test_numbers(self):
        """translation work saved: the same program's first and second runs (XU_REPORT=1 prints them)"""
        rows = []
        for o in (0, ALL):
            d, a, b = self.twice('num', BIG, opts=o)
            self.assertEqual(b['out'], [1500])
            self.assertEqual(b['st_translations'], 0)
            rows.append((o, a['st_translations'], a['st_translate_ticks'], b['st_unit_loads'], b['st_unit_load_ticks'],
                         a['st_unit_append_bytes']))
        if os.environ.get('XU_REPORT'):
            for o, tr, tt, ld, lt, ab in rows:
                print('\nopts %x: run 1 %d translations %.2f ms (%.1f us each), unit %d bytes; run 2 %d loads %.2f ms '
                      '(%.1f us each, open + index included)' % (o, tr, tt / 1e6, tt / 1e3 / tr, ab, ld, lt / 1e6,
                                                                 lt / 1e3 / ld))


if __name__ == '__main__':
    unittest.main()

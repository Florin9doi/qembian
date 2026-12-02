#!/usr/bin/env python3
"""hosted-arm64 decoder (src/hosted/xlat/decode, P2): generated files fresh, freestanding builds (host cc and
aarch64 LP64), every enumerated encoding of arm.isa decodes to its form with the expected fields, llvm-mc as a
disassembly oracle over the same encodings (known llvm vs ARM1176 differences listed below with the reason),
edge cases, firmware regression words and the module's include rule (plan.md 5.8).
Plain unittest: python3 tests/xlat_decode_test.py   (XD_VERBOSE=1 lists oracle mismatches;
XD_CENSUS_SAMPLE=0 runs the oracle over every reached encoding of the census, not a 15000-per-ISA sample)
"""
import atexit
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'xlat'))
import gen_decoder as gd  # noqa: E402

DEC = gd.DEC
CFLAGS = ['-std=c11', '-ffreestanding', '-Wall', '-Wextra', '-Werror']
LLVM_MC = shutil.which('llvm-mc')
A64CC = shutil.which('aarch64-suse-linux-gcc') or shutil.which('aarch64-linux-gnu-gcc')

_tmp = tempfile.mkdtemp(prefix='xd_test_')
atexit.register(shutil.rmtree, _tmp, True)     # the suites filled the tmpfs once (2026-12-02)
_state = {}


def dump_exe():
    if 'exe' not in _state:
        obj = os.path.join(_tmp, 'xd_decode.o')
        subprocess.run(['cc'] + CFLAGS + ['-O1', '-I', DEC, '-c', os.path.join(DEC, 'xd_decode.c'), '-o', obj],
                       check=True)
        exe = os.path.join(_tmp, 'xd_dump')
        subprocess.run(['cc', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-I', DEC, '-o', exe, obj,
                        os.path.join(DEC, 'tests', 'xd_dump.c')], check=True)
        _state['exe'] = exe
    return _state['exe']


def forms():
    if 'forms' not in _state:
        _state['forms'] = gd.parse()
    return _state['forms']


def enumeration():
    if 'enum' not in _state:
        res, dead = gd.enumerate_all(forms())
        _state['enum'], _state['dead'] = res, dead
        items = [(e['isa'], bytes.fromhex(e['bytes']), e['addr'], e['opts']) for e in res]
        _state['dumped'] = gd.run_dump(dump_exe(), items)
    return _state['enum'], _state['dumped']


def dec(isa, data, addr=0x8000, opts=0, avail=None):
    """decode one instruction through the C decoder (xd_dump)"""
    if isinstance(data, int):
        data = data.to_bytes(4 if isa == 'A' else 2, 'little')
    if avail is not None:
        data = data[:avail]
    return gd.run_dump(dump_exe(), [(isa, data, addr, opts)])[0]


def thumb_pair(h1, h2):
    return h1.to_bytes(2, 'little') + h2.to_bytes(2, 'little')


def flags(d):
    return set(filter(None, d.get('flags', '').split(',')))


# ============================================================================================ asm rendering
COND = ['eq', 'ne', 'hs', 'lo', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le', '', '']
SH = {1: 'lsl', 2: 'lsr', 3: 'asr', 4: 'ror'}


def reg(n):
    n = int(n)
    return {13: 'sp', 14: 'lr', 15: 'pc'}.get(n, 'r%d' % n)


def vreg(d, key, bit):
    return ('d%d' if int(d['vdbl']) & bit else 's%d') % int(d[key])


def u32(x):
    return int(x) & 0xFFFFFFFF


def render(t, d):
    g = {k: int(v) if re.fullmatch(r'\d+', v) else v for k, v in d.items()}
    fl = flags(d)

    def shift(pfx):
        ty, am, rs = g[pfx + '.type'], g[pfx + '.amount'], g[pfx + '.rs']
        if ty == 5:
            return ', rrx'
        if ty == 0 or (rs == 255 and am == 0):
            return ''
        if rs != 255:
            return ', %s %s' % (SH[ty], reg(rs))
        return ', %s #%d' % (SH[ty], am)

    def mem():
        b = reg(g['mem.base'])
        sign = '' if g['mem.add'] else '-'
        if g['mem.kind'] == 2:
            off = '%s%s%s' % (sign, reg(g['mem.index']), shift('mem.ishift'))
        else:
            off = '#%s%d' % (sign, g['mem.offset'])
            if g['mem.pre'] and g['mem.offset'] == 0 and g['mem.add'] and not g['mem.wback']:
                return '[%s]%s' % (b, '!' if g['mem.wback'] else '')
        if g['mem.pre']:
            return '[%s, %s]%s' % (b, off, '!' if g['mem.wback'] else '')
        return '[%s], %s' % (b, off)

    def rlist(prefix='r', start=None, count=None):
        if start is None:
            return '{%s}' % ', '.join(reg(i) for i in range(16) if g['reglist'] >> i & 1)
        return '{%s}' % ', '.join('%s%d' % (prefix, start + i) for i in range(count))

    def target():
        base = g['pc_read']
        if g['op'] == 'BLX_IMM' and g['isa'] == 1:
            base &= ~3
        return '#%d' % ((g['target'] - base + 0x80000000) % 0x100000000 - 0x80000000)

    def cps():
        imod = (g['imm'] >> 6) & 3
        s = 'cps' + {2: 'ie', 3: 'id'}.get(imod, '')
        aif = ''.join(c for c, b in (('a', 4), ('i', 2), ('f', 1)) if g['imm'] & b)
        if imod >= 2:
            s += ' ' + (aif or 'none')
        if g['imm2'] != 255:
            s += (',' if imod >= 2 else '') + ' #%d' % g['imm2']
        return s

    def msrmask():
        m, r = g['imm'], g['imm2']
        if not r and m in (8, 4, 12):
            return 'apsr_' + {8: 'nzcvq', 4: 'g', 12: 'nzcvqg'}[m]
        if not m:
            return 'spsr' if r else 'cpsr'
        return ('spsr_' if r else 'cpsr_') + ''.join(c for c, b in (('f', 8), ('s', 4), ('x', 2), ('c', 1)) if m & b)

    def vldm():
        mn = ('vldm' if g['op'] == 'VLDM' else 'vstm') + ('db' if g['mem.pre'] else 'ia')
        dbl = 'FLDMX' not in fl and g['mem.size'] == 8
        if 'FLDMX' in fl:
            mn = ('fldm' if g['op'] == 'VLDM' else 'fstm') + ('db' if g['mem.pre'] else 'ia') + 'x'
            dbl = True
        lst = rlist('d' if dbl else 's', g['vd'], g['mem.count'])
        return '%s%s %s%s, %s' % (mn, COND[g['cond']], reg(g['mem.base']), '!' if g['mem.wback'] else '', lst)

    def vmov64():
        c = COND[g['cond']]
        if g['op'] == 'VMOV_DRR':
            return 'vmov%s d%d, %s, %s' % (c, g['vm'], reg(g['rd']), reg(g['rn']))
        if g['op'] == 'VMOV_RRD':
            return 'vmov%s %s, %s, d%d' % (c, reg(g['rd']), reg(g['rn']), g['vm'])
        if g['op'] == 'VMOV_SSRR':
            return 'vmov%s s%d, s%d, %s, %s' % (c, g['vm'], g['vm'] + 1, reg(g['rd']), reg(g['rn']))
        return 'vmov%s %s, %s, s%d, s%d' % (c, reg(g['rd']), reg(g['rn']), g['vm'], g['vm'] + 1)

    def vmovlane():
        c = COND[g['cond']]
        if g['op'] == 'VMOV_DLANE_R':
            return 'vmov%s.32 d%d[%d], %s' % (c, g['vn'], g['imm'], reg(g['rd']))
        return 'vmov%s.32 %s, d%d[%d]' % (c, reg(g['rd']), g['vn'], g['imm'])

    def ph(m):
        k = m.group(1)
        if k == 'c':
            return COND[g['cond']]
        if k == 's':
            return 's' if 'S' in fl else ''
        if k == 'op':
            return g['op'].lower()
        if k in ('rd', 'rn', 'rm', 'rs', 'ra', 'rdhi', 'rdlo', 'shift.rs', 'mem.base'):
            if k == 'rd' and g['op'] == 'VMRS' and g['rd'] == 15:
                return 'apsr_nzcv'
            return reg(g[k])
        if k in ('imm', 'imm3'):
            return '#%d' % g[k]
        if k == 'sh':
            return shift('shift')
        if k == 'op2':
            return reg(g['rm']) if g['rm'] != 255 else '#%d' % g['imm']
        if k == 'mem':
            return mem()
        if k == 'list':
            return rlist()
        if k == 'wb':
            return '!' if g['mem.wback'] else ''
        if k == 'target':
            return target()
        if k in ('vd', 'vn', 'vm'):
            return vreg(d, k, {'vd': 1, 'vn': 2, 'vm': 4}[k])
        if k == 'psr':
            return 'spsr' if g['imm'] else 'apsr'
        if k == 'msrmask':
            return msrmask()
        if k == 'endian':
            return 'be' if g['imm'] else 'le'
        if k == 'hint':
            c = COND[g['cond']]
            n = {0: 'nop', 1: 'yield', 2: 'wfe', 3: 'wfi', 4: 'sev'}.get(g['imm'])
            return n + c if n else 'hint%s #%d' % (c, g['imm'])
        if k in ('ldm', 'stm'):
            return k + {(1, 0): '', (1, 1): 'ib', (0, 0): 'da', (0, 1): 'db'}[(g['mem.add'], g['mem.pre'])]
        if k == 'vldm':
            return vldm()
        if k == 'vmov64':
            return vmov64()
        if k == 'vmovlane':
            return vmovlane()
        if k == 'fpreg':
            return {0: 'fpsid', 1: 'fpscr', 8: 'fpexc'}.get(g['imm'], 'fpreg%d' % g['imm'])
        if k == 'cpopc2':
            return str(g['cp.opc2'])
        if k == 'cpcrm':
            return str(g['cp.crm'])
        if k == 'adr':
            return '#%d' % g['imm2']
        if k == 'b':
            return 'b' if g['mem.size'] == 1 else ''
        if k == 'cps':
            return cps()
        if k == 'pair':
            return ', ' + reg(g['rt2']) if g['rt2'] != 255 else ''
        if k == 'pair2':
            return ', ' + reg(g['rt2']) if g['rt2'] != 255 else ''
        raise KeyError(k)
    return re.sub(r'\{([a-z0-9.]+)\}', ph, t)


_CC = r'(eq|ne|hs|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le)?'


def norm(s):
    s = s.split('@')[0].strip().lower()
    s = re.sub(r'\s+', ' ', s).replace(', ', ',').replace(' ,', ',')
    s = re.sub(r'#(-?(?:0x[0-9a-f]+|\d+))', lambda m: '#-0' if m.group(1) == '-0' else '#%d' % u32(int(m.group(1), 0)),
               s)
    s = s.replace(',#0]', ']')
    s = re.sub(r'^(lsl|lsr|asr|ror)(s?)' + _CC + r' (\w+),(\w+),(#\d+|\w+)$', r'mov\2\3 \4,\5,\1 \6', s)
    s = re.sub(r'^rrx(s?)' + _CC + r' (\w+),(\w+)$', r'mov\1\2 \3,\4,rrx', s)
    s = re.sub(r'^push' + _CC + r' \{', r'stmdb\1 sp!,{', s)
    s = re.sub(r'^pop' + _CC + r' \{', r'ldm\1 sp!,{', s)
    s = re.sub(r'^ldr' + _CC + r' (\w+),\[sp\],#4$', r'ldm\1 sp!,{\2}', s)
    s = re.sub(r'^str' + _CC + r' (\w+),\[sp,#4294967292\]!$', r'stmdb\1 sp!,{\2}', s)
    s = re.sub(r'^vpush' + _CC + r' \{', r'vstmdb\1 sp!,{', s)
    s = re.sub(r'^vpop' + _CC + r' \{', r'vldmia\1 sp!,{', s)
    s = re.sub(r'^(ldm|stm)ia', r'\1', s)
    s = s.replace('lsl #0', '')
    s = re.sub(r'^add (\w+),sp,\1$', r'add \1,sp', s)
    # llvm prints a non-canonical rotated immediate as "#imm8, #rot": fold it to the value
    s = re.sub(r'#(\d+),#(\d+)$', lambda m: '#%d' % ((int(m.group(1)) >> int(m.group(2)) |
                                                        int(m.group(1)) << (32 - int(m.group(2)))) & 0xFFFFFFFF), s)
    s = s.replace('cpsr_fsxc', 'cpsr_fsxc')
    return s


# llvm names for particular udf immediates (same encoding)
LLVM_ALIASES = {('T', 'trap'): 'udf #254', ('T', '__brkdiv0'): 'udf #249', ('A', 'trap'): 'udf #65006'}

# known llvm-mc (armv6k/thumbv6k + vfp2) vs ARM1176/our decoder differences: (predicate, reason)
ORACLE_EXCEPTIONS = [
    ('lone-bl-half', 'a lone Thumb BL/BLX half: llvm only knows the 32-bit pair (Thumb-2 view); ARM1176 runs halves '
                     'separately [verified: ARM DDI 0100I A7.1.17 note]'),
    ('undef-privileged', 'privileged in User mode (rfe/srs/smc, ldm^, movs pc, other CP15): llvm decodes the '
                         'instruction, the translator stops (plan 4: user mode only)'),
    ('undef-coproc', 'coprocessor the guest lacks (cdp/ldc/mcr p0-p14): llvm decodes generic coprocessor ops'),
    ('undef-thumb2', 'Thumb-2 32-bit forms: llvm thumbv6k still decodes bl/blx with J1/J2 != 1 as a branch; '
                     'on ARM1176 such a pair is a BL prefix + another 16-bit instruction'),
    ('undef-armv7-llvm', 'llvm decodes a few ARMv7 hint/ldrht/strht encodings even for armv6k'),
    ('undef-vfpv3-llvm', 'VFPv3 forms (fixed-point vcvt, vmov immediate): llvm decodes them even with +vfp2'),
    ('unpredictable-llvm-differs', 'UNPREDICTABLE encoding (odd ldrexd/strexd register, pc as Rt, register lists '
                                   'past s31/d15): llvm prints a different reading; ARM1176 result unknown, flagged'),
    ('unpredictable-llvm-rejects', 'UNPREDICTABLE / SBO mismatch: ARM1176 executes it, llvm rejects the encoding'),
    ('llvm-alias', 'hint numbers above 4: llvm names ARMv8 hints (csdb, ...); ARM1176 runs every hint as a nop'),
]


def classify_difference(e, d, text):
    fl = flags(d)
    if e['asm'] in ('blprefix', 'blsuffix', 'blxsuffix'):
        return 'lone-bl-half'
    if d['op'] == 'UNDEFINED':
        u = d['undef']
        if text is None:
            return None
        return {'PRIVILEGED': 'undef-privileged', 'COPROC': 'undef-coproc', 'THUMB2': 'undef-thumb2',
                'ARMV7': 'undef-armv7-llvm', 'VFPV3': 'undef-vfpv3-llvm'}.get(u, 'MISMATCH')
    if text is None:
        return 'unpredictable-llvm-rejects' if fl & {'UNPREDICTABLE', 'SBO_IGNORED'} else 'MISMATCH'
    if 'UNPREDICTABLE' in fl:
        return 'unpredictable-llvm-differs'
    if d['op'] == 'HINT' and int(d['imm']) > 4:
        return 'llvm-alias'
    return 'MISMATCH'


def _llvm_run(triple, items, marker, mtext):
    inp = ''.join('%s\n%s\n' % (' '.join('0x%02x' % x for x in marker), ' '.join('0x%02x' % x for x in b))
                  for b in items)
    r = subprocess.run([LLVM_MC, '--disassemble', '-show-encoding', '-triple=' + triple, '-mattr=+vfp2'],
                       input=inp, capture_output=True, text=True)
    res = [None] * len(items)
    i, want_marker = -1, True
    for line in r.stdout.splitlines():
        m = re.search(r'@ encoding: \[([^\]]*)\]', line)
        if not m:
            continue
        enc = bytes(int(x, 16) for x in m.group(1).split(','))
        is_marker = enc == marker and re.sub(r'\s+', ' ', line.split('@')[0].strip()) == mtext
        if not want_marker and 0 <= i < len(items) and enc == items[i]:
            res[i] = line.split('@')[0].strip()           # (an item may equal the marker)
            want_marker = True
        elif is_marker:
            i += 1                                        # after a rejected item the marker comes next too
            want_marker = False
        elif len(enc) > len(marker) and enc.endswith(marker):
            i += 1              # a Thumb halfword paired with the next marker: that marker is gone
            want_marker = False
    bad = [int(x) for x in re.findall(r'<stdin>:(\d+):\d+: warning: invalid instruction encoding', r.stderr)]
    return res, bad


def llvm_disasm(triple, items):
    """items: [bytes] -> [text or None] (None: llvm rejects the encoding). Every item follows a marker
    instruction (mov r12, r12 / Thumb mov r8, r8). llvm-mc skips 4 bytes after a rejected ARM word but only ONE
    byte after a rejected Thumb halfword, so in Thumb the stream is re-run after each first rejection."""
    arm = triple.startswith('arm')
    marker = bytes.fromhex('0cc0a0e1' if arm else 'c046')
    mtext = 'mov r12, r12' if arm else 'mov r8, r8'
    if arm:
        return _llvm_run(triple, items, marker, mtext)[0]
    out = [None] * len(items)
    start = 0
    while start < len(items):
        res, bad = _llvm_run(triple, items[start:], marker, mtext)
        first = min(bad) if bad else None
        k = len(res) if first is None else (first - 1) // 2      # item lines are 2, 4, ...; marker lines odd
        out[start:start + k] = res[:k]
        if first is not None and first % 2 == 0:
            k += 1                                                # the rejected item itself stays None
        start += max(k, 1)
    return out


# ============================================================================================ tests
class Generated(unittest.TestCase):
    def test_gen_files_fresh(self):
        r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'xlat', 'gen_decoder.py'), '--check'],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_no_dead_forms(self):
        enumeration()
        self.assertEqual(_state['dead'], [])

    def test_arm_table_ends_in_catch_all(self):
        self.assertEqual([f for f in forms() if f.isa == 'arm'][-1].mask, 0)

    def test_every_thumb_halfword_c_equals_model(self):
        """all 65536 halfwords: the C tables (buckets) and the Python model of arm.isa agree on every field"""
        items = [('T', h.to_bytes(2, 'little'), 0x4002, gd.OPT_SPLIT_BL) for h in range(0x10000)]
        self._compare(items)

    def test_random_arm_words_c_equals_model(self):
        import random
        rnd = random.Random(7)
        items = [('A', rnd.getrandbits(32).to_bytes(4, 'little'), 0x8000, 0) for _ in range(30000)]
        items += [('T', rnd.getrandbits(32).to_bytes(4, 'little'), 0x4002, 0) for _ in range(5000)]
        self._compare(items)

    def _compare(self, items):
        got = gd.run_dump(dump_exe(), items)
        fs = forms()
        bad = []
        for (isa, data, addr, opts), d in zip(items, got):
            st, x = gd.py_decode(fs, isa, data, addr, opts)
            if st != d['status']:
                bad.append((data.hex(), st, d['status']))
                continue
            if x is None:
                continue
            x = dict(x, form=fs[x['form']].name, isa=str(x['isa']))
            for k, v in x.items():
                mine = sorted(flags(d)) if k == 'flags' else d[k]
                if (v if k == 'flags' else str(v)) != mine:
                    bad.append((data.hex(), k, mine, v))
        self.assertEqual(bad[:10], [], '%d differences' % len(bad))

    def test_octal_literal_rejected(self):
        with self.assertRaises(SystemExit):
            gd.pyexpr('x == 0101')

    def test_pattern_width_checked(self):
        f = gd.Form('t', 'thumb', 'X', 0)
        f.bits = ['0110 imm5:5 Rn:3 Rd:3']
        with self.assertRaises(SystemExit):
            gd.compile_pattern(f)


class Build(unittest.TestCase):
    def test_host_freestanding(self):
        dump_exe()

    @unittest.skipUnless(A64CC, 'no aarch64 cross compiler')
    def test_aarch64_lp64(self):
        subprocess.run([A64CC] + CFLAGS + ['-I', DEC, '-c', os.path.join(DEC, 'xd_decode.c'), '-o',
                                           os.path.join(_tmp, 'a64.o')], check=True)

    def test_include_rule(self):
        """decode includes only its own headers and <stdint.h> (plan 5.8: the include graph)"""
        for n in os.listdir(DEC):
            if n.endswith(('.c', '.h')):
                with open(os.path.join(DEC, n)) as fh:
                    text = fh.read()
                for inc in re.findall(r'#\s*include\s*([<"][^>"]+[>"])', text):
                    self.assertIn(inc, ('<stdint.h>', '"xd.h"', '"gen/xd_ops.h"', '"gen/xd_gen.inc"'), n)


class Enumerated(unittest.TestCase):
    def test_every_encoding_decodes_to_its_form(self):
        res, got = enumeration()
        self.assertGreater(len(res), 5000)
        bad = []
        for e, d in zip(res, got):
            x = e['expect']
            if d.get('status') != 'OK' or d['form'] != e['form']:
                bad.append((e['form'], e['bytes'], d.get('status'), d.get('form')))
                continue
            for k, v in x.items():
                if k == 'flags':
                    if sorted(flags(d)) != v:
                        bad.append((e['form'], e['bytes'], k, sorted(flags(d)), v))
                elif k == 'form':
                    continue
                elif str(v) != d[k]:
                    bad.append((e['form'], e['bytes'], k, d[k], v))
        self.assertEqual(bad[:20], [], '%d mismatches' % len(bad))


@unittest.skipUnless(LLVM_MC, 'llvm-mc missing')
class Oracle(unittest.TestCase):
    def test_llvm_agrees(self):
        res, got = enumeration()
        stats = {}
        mism = []
        for isa, triple in (('A', 'armv6k-none-eabi'), ('T', 'thumbv6k-none-eabi')):
            idx = [i for i, e in enumerate(res) if e['isa'] == isa]
            texts = llvm_disasm(triple, [bytes.fromhex(res[i]['bytes']) for i in idx])
            for i, text in zip(idx, texts):
                e, d = res[i], got[i]
                if d['op'] != 'UNDEFINED' and text is not None and e['asm'] not in ('blprefix', 'blsuffix',
                                                                                       'blxsuffix'):
                    mine = render(e['asm'], d)
                    text = LLVM_ALIASES.get((isa, text.strip()), text)
                    if norm(mine) == norm(text):
                        stats['agree'] = stats.get('agree', 0) + 1
                        continue
                    cls = classify_difference(e, d, text)
                else:
                    cls = classify_difference(e, d, text)
                    if cls is None:
                        stats['both-undefined'] = stats.get('both-undefined', 0) + 1
                        continue
                    mine = d['op'] if d['op'] == 'UNDEFINED' else render(e['asm'], d)
                stats[cls] = stats.get(cls, 0) + 1
                if cls == 'MISMATCH':
                    mism.append('%s %s %s: mine "%s" llvm "%s"' % (e['form'], isa, e['bytes'], mine, text))
        _state['oracle'] = stats
        if os.environ.get('XD_VERBOSE'):
            print('\noracle:', json.dumps(stats, sort_keys=True))
            for m in mism[:400]:
                print('  ' + m)
        self.assertEqual(mism[:30], [], '%d oracle mismatches; stats %s' % (len(mism), stats))
        self.assertGreater(stats.get('agree', 0), 10000)


def census_encodings_path():
    dev = os.environ.get('SYBORG_DEVICE') or 'nokia-808-rm807'
    return os.path.join(ROOT, 'build', 'hosted', 'arm64', 'encodings-%s.json' % dev)


@unittest.skipUnless(LLVM_MC and os.path.exists(census_encodings_path()),
                     'needs llvm-mc and insn_census.py --encodings output (firmware, build/ only)')
class CensusOracle(unittest.TestCase):
    """the llvm oracle over a fixed sample of the encodings the phone's firmware really reaches"""

    def test_llvm_agrees_on_reached_code(self):
        import random
        with open(census_encodings_path()) as fh:
            data = json.load(fh)
        rnd = random.Random(11)
        pool = {'A': [], 'T': []}
        for cls, ent in sorted(data['classes'].items()):
            for x in ent['enc']:
                if ent['isa'] == 'A':
                    pool['A'].append(x.to_bytes(4, 'little'))
                elif ent['isa'] == 'T32':
                    pool['T'].append((x >> 16).to_bytes(2, 'little') + (x & 0xFFFF).to_bytes(2, 'little'))
                else:
                    pool['T'].append(x.to_bytes(2, 'little'))
        fs = {f.name: f for f in forms()}
        stats, mism, other = {}, [], []
        for isa, triple in (('A', 'armv6k-none-eabi'), ('T', 'thumbv6k-none-eabi')):
            n = int(os.environ.get('XD_CENSUS_SAMPLE', '15000'))          # 0: every reached encoding
            items = pool[isa] if n <= 0 else rnd.sample(pool[isa], min(n, len(pool[isa])))
            got = gd.run_dump(dump_exe(), [(isa, b, 0x10000, 0) for b in items])
            texts = llvm_disasm(triple, items)
            for b, d, text in zip(items, got, texts):
                e = {'asm': fs[d['form']].asm}
                if d['op'] != 'UNDEFINED' and text is not None and e['asm'] not in ('blprefix', 'blsuffix',
                                                                                       'blxsuffix'):
                    mine = render(e['asm'], d)
                    text = LLVM_ALIASES.get((isa, text.strip()), text)
                    cls = 'agree' if norm(mine) == norm(text) else classify_difference(e, d, text)
                else:
                    cls = classify_difference(e, d, text) or 'both-undefined'
                    mine = d['op']
                stats[cls] = stats.get(cls, 0) + 1
                if cls != 'agree':
                    (mism if cls == 'MISMATCH' else other).append(
                        '%s %s %s %s: mine "%s" llvm "%s"' % (cls, d['form'], isa, b.hex(), mine, text))
        if os.environ.get('XD_VERBOSE'):
            print('\ncensus oracle:', json.dumps(stats, sort_keys=True))
            for m in other[:100]:
                print('  known: ' + m)
            for m in mism[:200]:
                print('  ' + m)
        self.assertEqual(mism[:30], [], '%d mismatches; %s' % (len(mism), stats))


class EdgeCases(unittest.TestCase):
    # ---- Thumb BL pair
    def test_bl_pair(self):
        d = dec('T', thumb_pair(0xF000, 0xF802), addr=0x1000)
        self.assertEqual((d['op'], d['size'], int(d['target'])), ('BL', '4', 0x1008))
        self.assertIn('LINK', flags(d))

    def test_bl_pair_across_4k(self):
        """the pair straddles a 4 KB boundary: the caller passes both halves (two pages)"""
        d = dec('T', thumb_pair(0xF7FF, 0xFFFE), addr=0x1FFE)
        self.assertEqual((d['op'], int(d['target'])), ('BL', 0x1FFE))

    def test_bl_prefix_at_end_of_buffer(self):
        self.assertEqual(dec('T', 0xF000, addr=0x1FFE)['status'], 'NEED_MORE')
        d = dec('T', 0xF001, addr=0x1FFE, opts=gd.OPT_SPLIT_BL)
        self.assertEqual((d['op'], d['size'], int(d['imm'])), ('BL_PREFIX', '2', 0x1FFE + 4 + 0x1000))

    def test_bl_prefix_without_suffix(self):
        d = dec('T', thumb_pair(0xF000, 0x4770))
        self.assertEqual((d['op'], d['undef'], d['size']), ('UNDEFINED', 'THUMB2', '4'))
        d = dec('T', thumb_pair(0xF000, 0x4770), opts=gd.OPT_SPLIT_BL)
        self.assertEqual((d['op'], d['size']), ('BL_PREFIX', '2'))
        self.assertIn('SPLIT_BL', flags(d))

    def test_lone_bl_suffix(self):
        d = dec('T', 0xF804)
        self.assertEqual((d['op'], int(d['imm'])), ('BL_SUFFIX', 8))
        self.assertTrue({'BRANCH', 'INDIRECT', 'LINK', 'SPLIT_BL'} <= flags(d))

    def test_blx_pair_aligns_target(self):
        d = dec('T', thumb_pair(0xF000, 0xE802), addr=0x1002)
        self.assertEqual((d['op'], int(d['target'])), ('BLX_IMM', 0x1008))
        self.assertIn('ISA_SWITCH', flags(d))
        self.assertEqual(dec('T', thumb_pair(0xF000, 0xE801))['undef'], 'UNALLOCATED')

    def test_blx_pair_offset_regression(self):
        """bug: the BLX suffix field (bits 10:1) was scaled by 2, not 4 (found by the llvm oracle)"""
        d = dec('T', thumb_pair(0xF3F7, 0xEEC0), addr=0x1000)
        self.assertEqual(int(d['target']), 0x1004 + 0x3F7D80)

    def test_thumb_setend_regression(self):
        """bug: Thumb SETEND's E bit is bit 3 (was read from bit 2)"""
        self.assertEqual(dec('T', 0xB658)['imm'], '1')       # setend be
        self.assertEqual(dec('T', 0xB650)['imm'], '0')       # setend le
        self.assertIn('SBO_IGNORED', flags(dec('T', 0xB654)))

    def test_need_more_arm(self):
        self.assertEqual(dec('A', 0xE1A00000, avail=3)['status'], 'NEED_MORE')

    def test_bad_alignment(self):
        self.assertEqual(dec('A', 0xE1A00000, addr=0x8002)['status'], 'BAD_ARGUMENT')
        self.assertEqual(dec('T', 0x4770, addr=0x8001)['status'], 'BAD_ARGUMENT')

    # ---- ARM cond = 1111
    def test_arm_blx_imm(self):
        d = dec('A', 0xFB000000, addr=0x8000)           # blx with H = 1
        self.assertEqual((d['op'], int(d['target'])), ('BLX_IMM', 0x800A))
        self.assertTrue({'ISA_SWITCH', 'LINK', 'BRANCH'} <= flags(d))
        self.assertEqual(d['cond'], '14')

    def test_unconditional_space(self):
        self.assertEqual(dec('A', 0xF5D1F004)['op'], 'PLD')          # pld [r1, #4]
        d = dec('A', 0xF10C0080)                                       # cpsid i
        self.assertEqual(d['op'], 'CPS')
        self.assertIn('USER_NOP', flags(d))
        self.assertEqual((dec('A', 0xF1010200)['op'], dec('A', 0xF1010200)['imm']), ('SETEND', '1'))
        self.assertEqual(dec('A', 0xF57FF01F)['op'], 'CLREX')
        for w in (0xF8BD0A00, 0xF96D0513):                             # rfeia sp!, srsdb sp!, #19
            self.assertEqual(dec('A', w)['undef'], 'PRIVILEGED', hex(w))
        self.assertEqual(dec('A', 0xF57FF04F)['undef'], 'ARMV7')       # dsb sy
        self.assertEqual(dec('A', 0xF2000000)['undef'], 'NEON')

    # ---- Thumb pc writers
    def test_thumb_bx_pc(self):
        d = dec('T', 0x4778, addr=0x1000)
        self.assertEqual((d['op'], int(d['target'])), ('BX', 0x1004))
        self.assertTrue({'EXCHANGE', 'READS_PC', 'WRITES_PC'} <= flags(d))
        self.assertNotIn('INDIRECT', flags(d))
        self.assertIn('UNPREDICTABLE', flags(dec('T', 0x4778, addr=0x1002)))

    def test_thumb_mov_add_pc(self):
        for h, op in ((0x468F, 'MOV'), (0x448F, 'ADD')):           # mov pc, r1 / add pc, r1
            d = dec('T', h)
            self.assertEqual(d['op'], op)
            self.assertTrue({'WRITES_PC', 'BRANCH', 'INDIRECT'} <= flags(d))
            self.assertNotIn('EXCHANGE', flags(d))

    def test_thumb_bx_sbz_bits(self):
        self.assertIn('SBO_IGNORED', flags(dec('T', 0x4771)))

    # ---- load/store multiple
    def test_ldm_with_pc_interworks(self):
        d = dec('A', 0xE8BD8010)                                     # pop {r4, pc}
        self.assertTrue({'WRITES_PC', 'EXCHANGE', 'MEM_READ'} <= flags(d))
        self.assertEqual((d['mem.wback'], d['mem.count']), ('1', '2'))

    def test_ldm_base_in_list(self):
        self.assertIn('UNPREDICTABLE', flags(dec('A', 0xE8B00003)))   # ldmia r0!, {r0, r1}
        self.assertNotIn('UNPREDICTABLE', flags(dec('A', 0xE8900003)))  # ldmia r0, {r0, r1}

    def test_stm_base_in_list(self):
        self.assertNotIn('UNPREDICTABLE', flags(dec('A', 0xE8A00003)))  # stmia r0!, {r0, r1}: lowest
        self.assertIn('UNPREDICTABLE', flags(dec('A', 0xE8A10003)))     # stmia r1!, {r0, r1}: not lowest

    def test_thumb_ldm_writeback_rule(self):
        self.assertEqual(dec('T', 0xC803)['mem.wback'], '0')          # ldmia r0, {r0, r1}: no writeback
        self.assertEqual(dec('T', 0xC806)['mem.wback'], '1')          # ldmia r0!, {r1, r2}
        self.assertEqual(dec('T', 0xC003)['mem.wback'], '1')          # stmia r0!, {r0, r1}

    def test_push_pop_lr_pc(self):
        d = dec('T', 0xB510)                                         # push {r4, lr}
        self.assertEqual((d['op'], int(d['reglist'])), ('STM', 0x4010))
        d = dec('T', 0xBD10)                                         # pop {r4, pc}
        self.assertEqual((d['op'], int(d['reglist'])), ('LDM', 0x8010))
        self.assertTrue({'EXCHANGE', 'WRITES_PC'} <= flags(d))

    def test_ldr_pc_interworks(self):
        d = dec('A', 0xE49DF004)                                     # ldr pc, [sp], #4
        self.assertTrue({'EXCHANGE', 'WRITES_PC', 'BRANCH'} <= flags(d))
        self.assertEqual((d['mem.pre'], d['mem.wback']), ('0', '1'))

    # ---- shifter
    def test_shift_by_zero_means_32(self):
        for w, ty in ((0xE1A00021, 2), (0xE1A00041, 3)):            # mov r0, r1, lsr #32 / asr #32
            d = dec('A', w)
            self.assertEqual((d['shift.type'], d['shift.amount']), (str(ty), '32'))
        d = dec('A', 0xE1A00061)                                     # rrx
        self.assertEqual((d['shift.type'], d['shift.amount']), ('5', '1'))
        d = dec('T', 0x0808)                                         # lsrs r0, r1, #32
        self.assertEqual((d['op'], d['shift.type'], d['shift.amount']), ('MOV', '2', '32'))

    def test_rotated_immediate(self):
        d = dec('A', 0xE3A004FF)                                     # mov r0, #0xff000000
        self.assertEqual(int(d['imm']), 0xFF000000)
        self.assertIn('IMM_CARRY', flags(d))
        d = dec('A', 0xE3A000FF)
        self.assertEqual(int(d['imm']), 0xFF)
        self.assertNotIn('IMM_CARRY', flags(d))

    def test_literal_addresses(self):
        d = dec('T', 0x4801, addr=0x1002)                            # ldr r0, [pc, #4]
        self.assertEqual(int(d['mem.addr']), 0x1008)
        self.assertIn('LITERAL', flags(d))
        d = dec('A', 0xE51F0004, addr=0x2000)                        # ldr r0, [pc, #-4]
        self.assertEqual(int(d['mem.addr']), 0x2004)
        d = dec('T', 0xA001, addr=0x1002)                            # adr r0, #4
        self.assertEqual(int(d['imm']), 0x1008)

    # ---- exclusives, swp, system
    def test_exclusives(self):
        for w, op in ((0xE1910F9F, 'LDREX'), (0xE1D10F9F, 'LDREXB'), (0xE1F10F9F, 'LDREXH'), (0xE1B12F9F, 'LDREXD'),
                      (0xE1820F91, 'STREX'), (0xE1C20F91, 'STREXB'), (0xE1E20F91, 'STREXH'),
                      (0xE1A30F92, 'STREXD')):
            d = dec('A', w)
            self.assertEqual(d['op'], op, hex(w))
            self.assertIn('EXCLUSIVE', flags(d))
        self.assertEqual(dec('A', 0xE1B12F9F)['rt2'], '3')

    def test_swp(self):
        d = dec('A', 0xE1010092)                                     # swp r0, r2, [r1]
        self.assertEqual((d['op'], d['mem.size']), ('SWP', '4'))
        self.assertEqual(dec('A', 0xE1410092)['mem.size'], '1')       # swpb

    def test_cp15_user(self):
        d = dec('A', 0xEE1D0F70)                                     # mrc p15, 0, r0, c13, c0, 3
        self.assertEqual((d['op'], d['imm']), ('MRC_TPIDR', '3'))
        self.assertEqual(dec('A', 0xEE0D0F50)['op'], 'MCR_TPIDRURW')
        self.assertEqual(dec('A', 0xEE070F9A)['op'], 'DSB')
        self.assertEqual(dec('A', 0xEE070FBA)['op'], 'DMB')
        self.assertEqual(dec('A', 0xEE070F95)['op'], 'ISB')
        self.assertEqual(dec('A', 0xEE010F10)['undef'], 'PRIVILEGED')  # mcr p15, 0, r0, c1, c0, 0 (SCTLR)

    def test_sbo_ignored(self):
        d = dec('A', 0xE12F0F1E)                                     # bx lr with SBO bits 19:8 = 0xf0f
        self.assertEqual(d['op'], 'BX')
        self.assertIn('SBO_IGNORED', flags(d))
        d = dec('A', 0xE16F0F11)                                     # clz r0, r1 with SBO bits 19:16 = 0xf? 11:8 = 0xf
        self.assertEqual(d['op'], 'CLZ')

    def test_svc_bkpt_udf(self):
        self.assertEqual(dec('A', 0xEF9F0001)['imm'], str(0x9F0001))
        self.assertEqual(dec('T', 0xDFAB)['imm'], str(0xAB))
        self.assertEqual(dec('A', 0xE1200071)['op'], 'BKPT')
        self.assertEqual(dec('A', 0xE7F000F0)['op'], 'UDF')
        self.assertEqual(dec('T', 0xDE01)['op'], 'UDF')

    def test_movs_pc_is_privileged(self):
        self.assertEqual(dec('A', 0xE1B0F00E)['undef'], 'PRIVILEGED')

    def test_vfp_register_numbering(self):
        d = dec('A', 0xEE300A81)                                     # vadd.f32 s0, s1, s2
        self.assertEqual((d['op'], d['vd'], d['vn'], d['vm'], d['vdbl']), ('VADD', '0', '1', '2', '0'))
        d = dec('A', 0xEE310B02)                                     # vadd.f64 d0, d1, d2
        self.assertEqual((d['vd'], d['vn'], d['vm'], d['vdbl']), ('0', '1', '2', '7'))
        self.assertEqual(dec('A', 0xEE710B02)['undef'], 'VFPV3')       # vadd.f64 d16, d1, d2
        self.assertEqual(dec('A', 0xEEB00A00)['undef'], 'VFPV3')       # vmov.f32 s0, #2.0


class FirmwareRegressions(unittest.TestCase):
    """reduced cases from the 808 census (module+offset; owner allows a few words, plan 8.2)"""

    def test_ldr_scaled_register_not_bitfield_regression(self):
        """bug: the ARMv7 sbfx/ubfx catch matched bits 6:4 = 10x, so `ldr rX, [rY, rZ, asr #n]!`-style words
        (bit 4 = 0) decoded as UNDEFINED; found by the 808 census coverage report"""
        for w in (0xE7B020C2, 0xE7F311C1, 0xE7FEA1CC):
            d = dec('A', w)
            self.assertIn(d['op'], ('LDR', 'LDRB'), hex(w))
            self.assertEqual(d['mem.kind'], '2')
        self.assertEqual(dec('A', 0xE7E00050)['undef'], 'ARMV7')     # ubfx r0, r0, #0, #1

    def test_exe_entry_stub_msr(self):
        d = dec('A', 0xE12FF004)        # every EXE +0x54: msr cpsr_fsxc, r4 (P0.2)
        self.assertEqual((d['op'], d['imm'], d['rm']), ('MSR', '15', '4'))
        self.assertNotIn('UNPREDICTABLE', flags(d))

    def test_euser_tpidr_and_dsb(self):
        # euser.dll +0x2718 / +0x5a08 (mrc c13, c0, 2/3), +0x5a20 (mcr c7, c10, 4) [operand registers inferred]
        self.assertEqual(dec('A', 0xEE1D0F50)['op'], 'MRC_TPIDR')
        self.assertEqual(dec('A', 0xEE070F9A)['op'], 'DSB')


if __name__ == '__main__':
    unittest.main()

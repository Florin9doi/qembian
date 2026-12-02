#!/usr/bin/env python3
"""gen_decoder: the hosted-arm64 decoder generator (plan.md 5.8.5).

One description file of the guest instruction set (src/hosted/xlat/decode/arm.isa) produces:
  - gen/xd_ops.h   the op enum with each op's operand contract, XD_FORM_COUNT
  - gen/xd_gen.inc the match tables (mask/value per form, bucket candidate lists) and the per-form field fill
  - the test enumerator (--enumerate OUT.json): canonical encodings of every form, edge field values, with
    the expected xd_insn fields from a Python model of the same description
  - the coverage report against the P0.2 census (--coverage ENCODINGS.json)

  python3 tools/xlat/gen_decoder.py              regenerate src/hosted/xlat/decode/gen/
  python3 tools/xlat/gen_decoder.py --check      exit 1 if the committed gen/ files are stale
  python3 tools/xlat/gen_decoder.py --enumerate OUT.json
  python3 tools/xlat/gen_decoder.py --coverage build/hosted/arm64/encodings-<device>.json [--device ID]

Generated files are committed (tests/xlat_decode_test.py fails when they are stale) so every C build of the
translator (phone process, symxlat, tests) compiles without running Python. Stdlib only.
"""
import argparse
import collections
import json
import os
import random
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DEC = os.path.join(ROOT, 'src', 'hosted', 'xlat', 'decode')
ISA_FILE = os.path.join(DEC, 'arm.isa')
GEN_DIR = os.path.join(DEC, 'gen')

WIDTH = {'arm': 32, 'thumb': 16, 'thumb32': 32}
UNDEF = ['NONE', 'UNALLOCATED', 'THUMB2', 'NEON', 'ARMV7', 'VFPV3', 'PRIVILEGED', 'COPROC']
FLAGS = ['S', 'COND', 'WRITES_PC', 'READS_PC', 'BRANCH', 'LINK', 'EXCHANGE', 'ISA_SWITCH', 'INDIRECT', 'MEM_READ',
         'MEM_WRITE', 'EXCLUSIVE', 'UNPREDICTABLE', 'SBO_IGNORED', 'IMM_CARRY', 'LITERAL', 'SPLIT_BL', 'USER_NOP',
         'VFP', 'SETS_Q', 'SETS_GE', 'MSR_IMM', 'IMM_OPERAND', 'FLDMX']
SH = {'XD_SH_NONE': 0, 'XD_SH_LSL': 1, 'XD_SH_LSR': 2, 'XD_SH_ASR': 3, 'XD_SH_ROR': 4, 'XD_SH_RRX': 5}
MEMK = {'XD_MEM_NONE': 0, 'XD_MEM_IMM': 1, 'XD_MEM_REG': 2, 'XD_MEM_MULTI': 3}
CONSTS = dict(SH, **MEMK, XD_REG_NONE=0xFF)
OPT_SPLIT_BL = 1

# xd_insn members a description may set: key -> bit width (the C type of the member)
KEYS = collections.OrderedDict([
    ('imm', 32), ('imm2', 32), ('imm3', 32), ('target', 32), ('reglist', 16), ('cond', 8),
    ('rd', 8), ('rn', 8), ('rm', 8), ('rs', 8), ('ra', 8), ('rdhi', 8), ('rdlo', 8), ('rt2', 8),
    ('vd', 8), ('vn', 8), ('vm', 8), ('vdbl', 8),
    ('shift.type', 8), ('shift.amount', 8), ('shift.rs', 8),
    ('mem.kind', 8), ('mem.base', 8), ('mem.index', 8), ('mem.size', 8), ('mem.sign', 8), ('mem.add', 8),
    ('mem.pre', 8), ('mem.wback', 8), ('mem.user', 8), ('mem.count', 8),
    ('mem.ishift.type', 8), ('mem.ishift.amount', 8), ('mem.ishift.rs', 8), ('mem.offset', 32), ('mem.addr', 32),
    ('cp.num', 8), ('cp.opc1', 8), ('cp.crn', 8), ('cp.crm', 8), ('cp.opc2', 8),
])
REGKEYS = ('rd', 'rn', 'rm', 'rs', 'ra', 'rdhi', 'rdlo', 'rt2', 'shift.rs', 'mem.base', 'mem.index', 'mem.ishift.rs')
READS_PC_KEYS = ('rn', 'rm', 'rs', 'ra', 'shift.rs', 'mem.base', 'mem.index')


def default_insn():
    d = {k: 0 for k in KEYS}
    for k in REGKEYS:
        d[k] = 0xFF
    d['cond'] = 14
    return d


# ============================================================================================ parser
class Form:
    def __init__(self, name, isa, op, line):
        self.name, self.isa, self.op, self.line = name, isa, op, line
        self.bits = []          # pattern token strings
        self.when = []
        self.sets = []          # (key, expr)
        self.flags = []         # (flag, expr or None)
        self.undef = []         # (reason, expr or None)
        self.asm = None
        self.partasm = ''
        self.sem = ''
        self.examples = []      # extra canonical encodings for the enumerator (catch-all forms)


def _subst(line, b):
    for k, v in b.items():
        line = line.replace('{%s}' % k, v)
    return line


def parse(path=ISA_FILE):
    with open(path) as fh:
        raw = fh.read().split('\n')
    parts, body, i = {}, [], 0
    while i < len(raw):                       # pass 1: parts out
        ln = raw[i]
        if ln.startswith('part '):
            name = ln.split()[1]
            j = i + 1
            while j < len(raw) and raw[j].startswith('  '):
                j += 1
            parts[name] = raw[i + 1:j]
            i = j
            continue
        body.append((i + 1, ln))
        i += 1

    def expand(lines, b):
        out, k = [], 0
        while k < len(lines):
            no, ln = lines[k]
            s = ln.strip()
            if s.startswith('foreach '):
                head, _, vals = s[len('foreach '):].partition(' in ')
                names = head.strip().split('/')
                depth, j = 1, k + 1
                while j < len(lines):
                    t = lines[j][1].strip()
                    depth += t.startswith('foreach ')
                    depth -= t == 'end'
                    if depth == 0:
                        break
                    j += 1
                if depth:
                    raise SystemExit('arm.isa:%d: foreach without end' % no)
                for v in vals.split():
                    vs = v.split('/')
                    if len(vs) != len(names):
                        raise SystemExit('arm.isa:%d: foreach value %s does not fit %s' % (no, v, head))
                    out += expand(lines[k + 1:j], dict(b, **dict(zip(names, vs))))
                k = j + 1
                continue
            s2 = _subst(ln, b)
            if s2.strip().startswith('include '):
                pn = s2.split()[1]
                if pn not in parts:
                    raise SystemExit('arm.isa:%d: unknown part %s' % (no, pn))
                for pl in parts[pn]:
                    pl = _subst(pl, b)
                    if pl.strip().startswith('asm '):
                        pl = '  partasm ' + pl.strip()[4:]
                    out.append((no, pl))
            else:
                out.append((no, s2))
            k += 1
        return out

    forms = []
    cur = None
    for no, ln in expand(body, {}):
        s = ln.split('#', 1)[0].rstrip() if not ln.strip().startswith(('asm', 'partasm', 'sem')) else ln.rstrip()
        if not s.strip():
            continue
        if s.startswith('form '):
            _, name, isa, op = s.split()
            if isa not in WIDTH:
                raise SystemExit('arm.isa:%d: bad ISA %s' % (no, isa))
            cur = Form(name, isa, op, no)
            forms.append(cur)
            continue
        if not s.startswith('  ') or cur is None:
            raise SystemExit('arm.isa:%d: unexpected line: %s' % (no, s))
        kw, _, rest = s.strip().partition(' ')
        rest = rest.strip()
        if kw == 'bits':
            cur.bits.append(rest)
        elif kw == 'when':
            cur.when.append(rest)
        elif kw == 'set':
            for a in filter(None, (x.strip() for x in rest.split(';'))):
                k, _, e = a.partition('=')
                if k.strip() not in KEYS:
                    raise SystemExit('arm.isa:%d: unknown member %s' % (no, k))
                cur.sets.append((k.strip(), e.strip()))
        elif kw == 'flags':
            for a in filter(None, (x.strip() for x in rest.split(';'))):
                f, eq, e = a.partition('=')
                if f.strip() not in FLAGS:
                    raise SystemExit('arm.isa:%d: unknown flag %s' % (no, f))
                cur.flags.append((f.strip(), e.strip() if eq else None))
        elif kw == 'undef':
            r, _, e = rest.partition(' if ')
            if r.strip() not in UNDEF:
                raise SystemExit('arm.isa:%d: unknown undef reason %s' % (no, r))
            cur.undef.append((r.strip(), e.strip() or None))
        elif kw == 'asm':
            cur.asm = rest
        elif kw == 'partasm':
            cur.partasm = rest
        elif kw == 'example':
            cur.examples += [int(x, 16) for x in rest.split()]
        elif kw == 'sem':
            cur.sem = rest
        else:
            raise SystemExit('arm.isa:%d: unknown keyword %s' % (no, kw))
    names = set()
    for f in forms:
        if f.name in names:
            raise SystemExit('arm.isa:%d: duplicate form %s' % (f.line, f.name))
        names.add(f.name)
        compile_pattern(f)
        if f.op == 'UNDEFINED' and not any(e is None for _, e in f.undef):
            raise SystemExit('arm.isa:%d: UNDEFINED form without an unconditional undef' % f.line)
        if f.asm and f.partasm:
            f.asm = f.asm.replace('{part}', f.partasm)
        elif f.partasm:
            f.asm = f.partasm
    return forms


def compile_pattern(f):
    w = WIDTH[f.isa]
    bits = [None] * w           # per bit (index = bit number): ('L', v) | ('B', v) | None; fields separately
    fields = {}
    for pat in f.bits:
        pos = w
        for tok in pat.split():
            m = re.fullmatch(r'([A-Za-z_][A-Za-z0-9_]*):(\d+)', tok)
            if m:
                n = int(m.group(2))
                pos -= n
                if m.group(1) in fields and fields[m.group(1)] != (pos, n):
                    raise SystemExit('arm.isa:%d: field %s twice' % (f.line, m.group(1)))
                fields[m.group(1)] = (pos, n)
                continue
            sb = tok.startswith('{')
            t = tok.strip('{}')
            if not re.fullmatch(r'[01-]+', t) or (sb and '-' in t):
                raise SystemExit('arm.isa:%d: bad token %s' % (f.line, tok))
            for c in t:
                pos -= 1
                if c == '-':
                    continue
                kind = 'B' if sb else 'L'
                old = bits[pos]
                if old and old[0] == 'L' and kind == 'B':
                    continue
                if old and old[0] == 'L' and old[1] != int(c):
                    raise SystemExit('arm.isa:%d: conflicting bit %d' % (f.line, pos))
                bits[pos] = (kind, int(c))
        if pos != 0:
            raise SystemExit('arm.isa:%d: pattern is %d bits, not %d: %s' % (f.line, w - pos, w, pat))
    f.mask = sum(1 << i for i, b in enumerate(bits) if b and b[0] == 'L')
    f.value = sum(b[1] << i for i, b in enumerate(bits) if b and b[0] == 'L')
    f.sbmask = sum(1 << i for i, b in enumerate(bits) if b and b[0] == 'B')
    f.sbval = sum(b[1] << i for i, b in enumerate(bits) if b and b[0] == 'B')
    f.fields = fields
    f.conds = list(f.when)
    if 'cond' in fields:
        f.conds.insert(0, 'cond != 15')


# ============================================================================================ Python model
def _sext(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


def _ror(v, n):
    v &= 0xFFFFFFFF
    n &= 31
    return ((v >> n) | (v << (32 - n))) & 0xFFFFFFFF if n else v


def _sh_type(t, imm5):
    return [1, 2, 3, 5 if imm5 == 0 else 4][t]


def _sh_amt(t, imm5):
    if t == 0:
        return imm5
    if t in (1, 2):
        return 32 if imm5 == 0 else imm5
    return 1 if imm5 == 0 else imm5


PYENV = {'xd_sext': lambda v, b: _sext(v, b) & 0xFFFFFFFF, 'xd_ror': _ror,
         'xd_sel': None, 'xd_align4': lambda x: (x & 0xFFFFFFFF) & ~3, 'xd_popcount': lambda x: bin(x & 0xFFFF).count('1'),
         'xd_sh_type': _sh_type, 'xd_sh_amt': _sh_amt}
PYENV.update(CONSTS)
_pycache = {}


def pyexpr(e):
    c = _pycache.get(e)
    if c is None:
        if re.search(r'(?<![\w.])0\d', e):
            raise SystemExit('arm.isa: number with a leading zero (octal in C) in expression: %s' % e)
        s = e.replace('&&', ' and ').replace('||', ' or ')
        s = re.sub(r'!(?!=)', ' not ', s)
        s = re.sub(r'xd_sel\(', '_sel(', s).strip()
        c = _pycache[e] = compile(s, e, 'eval')
    return c


def _sel(c, a, b):
    return a if c else b


PYENV['_sel'] = _sel


def py_eval(e, env):
    v = eval(pyexpr(e), PYENV, env)
    return int(v) if isinstance(v, bool) else v


def py_env(f, w, addr):
    env = {n: (w >> p) & ((1 << k) - 1) for n, (p, k) in f.fields.items()}
    env['w'] = w
    env['addr'] = addr
    env['pc'] = addr + (8 if f.isa == 'arm' else 4)
    return env


def py_match(forms, isa, w):
    for i, f in enumerate(forms):
        if f.isa != isa or (w & f.mask) != f.value:
            continue
        env = py_env(f, w, 0)
        if all(py_eval(c, env) for c in f.conds):
            return i
    return None


def py_fill(f, idx, w, addr):
    d = default_insn()
    env = py_env(f, w, addr)
    flags = set()
    if 'cond' in f.fields:
        d['cond'] = env['cond']
    for k, e in f.sets:
        d[k] = py_eval(e, env) & ((1 << KEYS[k]) - 1)
    for fl, e in f.flags:
        if e is None or py_eval(e, env):
            flags.add(fl)
    if (w & f.sbmask) != f.sbval:
        flags.add('SBO_IGNORED')
    op, undef = f.op, 'NONE'
    for r, e in f.undef:
        if e is None or py_eval(e, env):
            op, undef = 'UNDEFINED', r
            break
    if op == 'UNDEFINED':
        cond = d['cond']
        d = default_insn()
        d['cond'] = cond
        flags = set()
    if d['cond'] != 14:
        flags.add('COND')
    if op != 'UNDEFINED' and any(d[k] == 15 for k in READS_PC_KEYS):
        flags.add('READS_PC')
    d.update(op=op, form=idx, undef=undef, flags=sorted(flags))
    return d


def py_decode(forms, isa, data, addr, opts=0):
    """mirror of xd_decode(): (status, dict) for raw bytes"""
    if isa == 'A':
        if addr & 3:
            return 'BAD_ARGUMENT', None
        if len(data) < 4:
            return 'NEED_MORE', None
        w = int.from_bytes(data[:4], 'little')
        i = py_match(forms, 'arm', w)
        d = py_fill(forms[i], i, w, addr)
        d.update(size=4, raw=w, pc_read=(addr + 8) & 0xFFFFFFFF, isa=0)
        return 'OK', d
    if addr & 1:
        return 'BAD_ARGUMENT', None
    if len(data) < 2:
        return 'NEED_MORE', None
    h1 = int.from_bytes(data[:2], 'little')
    tbl, w, size = 'thumb', h1, 2
    if h1 >> 11 == 0x1E:
        if len(data) >= 4:
            h2 = int.from_bytes(data[2:4], 'little')
            if h2 >> 11 in (0x1F, 0x1D) or not opts & OPT_SPLIT_BL:
                tbl, w, size = 'thumb32', (h1 << 16) | h2, 4
        elif not opts & OPT_SPLIT_BL:
            return 'NEED_MORE', None
    i = py_match(forms, tbl, w)
    d = py_fill(forms[i], i, w, addr)
    d.update(size=size, raw=w, pc_read=(addr + 4) & 0xFFFFFFFF, isa=1)
    return 'OK', d


# ============================================================================================ C output
def cexpr(e):
    return '(' + e + ')'


def ops_of(forms):
    ops = ['UNDEFINED']
    for f in forms:
        if f.op not in ops:
            ops.append(f.op)
    return ops


def gen_ops_h(forms):
    ops = ops_of(forms)
    by = collections.defaultdict(list)
    for f in forms:
        by[f.op].append(f)
    L = ['/* GENERATED by tools/xlat/gen_decoder.py from src/hosted/xlat/decode/arm.isa: do not edit. */',
         '#ifndef XD_OPS_H', '#define XD_OPS_H', '',
         '/* Each op: the forms that produce it, the xd_insn members they set (all others keep their defaults:',
         ' * registers XD_REG_NONE, numbers 0, cond AL), the flags they may set, and the semantics. */',
         'typedef enum xd_op {']
    for n, op in enumerate(ops):
        fs = by.get(op, [])
        keys = []
        flg = []
        for f in fs:
            for k, _ in f.sets:
                if k not in keys:
                    keys.append(k)
            for fl, _ in f.flags:
                if fl not in flg:
                    flg.append(fl)
        L.append('    XD_OP_%s = %d,' % (op, n))
        if op == 'UNDEFINED':
            L.append('    /* no operation: `undef` says why, `form` names the entry; operands are defaults */')
            continue
        L.append('    /*   sets: %s' % (' '.join(keys) or '-'))
        L.append('     *   flags: %s' % (' '.join(flg) or '-'))
        L.append('     *   forms: %s' % ' '.join(f.name for f in fs))
        sems = []
        for f in fs:
            if f.sem and f.sem not in sems:
                sems.append(f.sem)
        for s in sems[:3]:
            L.append('     *   %s' % s.replace('*/', '* /'))
        L.append('     */')
    L += ['    XD_OP_COUNT = %d' % len(ops), '} xd_op;', '',
          '#define XD_FORM_COUNT %d' % len(forms), '', '#endif /* XD_OPS_H */', '']
    return '\n'.join(L)


def bucket_key(isa, w):
    if isa == 'arm':
        return (((w >> 28) == 0xF) << 12) | (((w >> 20) & 0xFF) << 4) | ((w >> 4) & 0xF)
    if isa == 'thumb':
        return w >> 6
    return (w >> 22) & 0x3FF


BUCKETS = {'arm': 8192, 'thumb': 1024, 'thumb32': 1024}


def bucket_bits(isa, key):
    """(mask, value) of the instruction bits a bucket fixes"""
    if isa == 'arm':
        m = (0xFF << 20) | (0xF << 4)
        v = (((key >> 4) & 0xFF) << 20) | ((key & 0xF) << 4)
        return m, v, (key >> 12) & 1
    if isa == 'thumb':
        return 0xFFC0, key << 6, None
    return 0xFFC00000, key << 22, None


def candidates(forms, isa, key):
    m, v, cf = bucket_bits(isa, key)
    out = []
    for i, f in enumerate(forms):
        if f.isa != isa:
            continue
        common = f.mask & m
        if (f.value & common) != (v & common):
            continue
        if isa == 'arm':
            cm = f.mask >> 28
            cv = f.value >> 28
            if cm == 0xF and (cv == 0xF) != bool(cf):
                continue
            if 'cond' in f.fields and cf:
                continue
        out.append(i)
        if (f.mask & ~m & 0xFFFFFFFF) == 0 and not f.conds:
            break          # this form always matches inside the bucket: later forms are unreachable here
    return out


def gen_inc(forms):
    ops = ops_of(forms)
    L = ['/* GENERATED by tools/xlat/gen_decoder.py from src/hosted/xlat/decode/arm.isa: do not edit.',
         ' * Included by xd_decode.c only. */', '']
    L.append('static const char *const xd_op_names[XD_OP_COUNT] = {')
    L += ['    "%s",' % o for o in ops] + ['};', '']
    L.append('static const char *const xd_form_names[XD_FORM_COUNT] = {')
    L += ['    "%s",' % f.name for f in forms] + ['};', '']
    L.append('static const uint32_t xd_form_mask[XD_FORM_COUNT] = {')
    L += ['    0x%08xu, /* %s */' % (f.mask, f.name) for f in forms] + ['};', '']
    L.append('static const uint32_t xd_form_value[XD_FORM_COUNT] = {')
    L += ['    0x%08xu,' % f.value for f in forms] + ['};', '']
    flat, index = [], {}
    for isa in ('arm', 'thumb', 'thumb32'):
        starts = []
        for key in range(BUCKETS[isa]):
            c = tuple(candidates(forms, isa, key))
            if c not in index:
                index[c] = len(flat)
                flat.extend(list(c) + [0xFFFF])
            starts.append(index[c])
        L.append('static const uint16_t xd_bucket_%s[%d] = {' % (isa, BUCKETS[isa]))
        for k in range(0, len(starts), 16):
            L.append('    ' + ', '.join(str(x) for x in starts[k:k + 16]) + ',')
        L += ['};', '']
    L.append('static const uint16_t xd_cand[%d] = {' % len(flat))
    for k in range(0, len(flat), 16):
        L.append('    ' + ', '.join(str(x) for x in flat[k:k + 16]) + ',')
    L += ['};', '']
    # match conditions
    L += ['static int xd_form_when(uint32_t form, uint32_t w)', '{', '    (void)w;', '    switch (form) {']
    for i, f in enumerate(forms):
        if not f.conds:
            continue
        L.append('    case %d: { /* %s */' % (i, f.name))
        used = [n for n in f.fields if any(re.search(r'\b%s\b' % n, c) for c in f.conds)]
        for n in used:
            p, k = f.fields[n]
            L.append('        const uint32_t %s = (w >> %d) & 0x%xu;' % (n, p, (1 << k) - 1))
        L.append('        return %s;' % ' && '.join(cexpr(c) for c in f.conds))
        L.append('    }')
    L += ['    default:', '        return 1;', '    }', '}', '']
    # fill
    L += ['static void xd_form_fill(uint32_t form, uint32_t w, uint32_t addr, uint32_t pc, xd_insn *o)', '{',
          '    (void)addr; (void)pc;', '    switch (form) {']
    for i, f in enumerate(forms):
        L.append('    case %d: { /* %s: %s */' % (i, f.name, f.sem.replace('*/', '* /')))
        for n, (p, k) in f.fields.items():
            L.append('        const uint32_t %s = (w >> %d) & 0x%xu; (void)%s;' % (n, p, (1 << k) - 1, n))
        L.append('        o->op = XD_OP_%s;' % (f.op if f.op != 'UNDEFINED' else 'UNDEFINED'))
        if 'cond' in f.fields:
            L.append('        o->cond = (uint8_t)cond;')
        for k, e in f.sets:
            typ = {32: 'uint32_t', 16: 'uint16_t', 8: 'uint8_t'}[KEYS[k]]
            L.append('        o->%s = (%s)%s;' % (k, typ, cexpr(e)))
        for fl, e in f.flags:
            if e is None:
                L.append('        o->flags |= XD_F_%s;' % fl)
            else:
                L.append('        if %s o->flags |= XD_F_%s;' % (cexpr(e), fl))
        if f.sbmask:
            L.append('        if ((w & 0x%08xu) != 0x%08xu) o->flags |= XD_F_SBO_IGNORED;' % (f.sbmask, f.sbval))
        for r, e in f.undef:
            if e is None:
                L.append('        o->undef = XD_UNDEF_%s;' % r)
                break
            L.append('        if %s { o->undef = XD_UNDEF_%s; break; }' % (cexpr(e), r))
        L += ['        break;', '    }']
    L += ['    default:', '        break;', '    }', '}', '']
    return '\n'.join(L)


def generate(forms):
    return {'xd_ops.h': gen_ops_h(forms), 'xd_gen.inc': gen_inc(forms)}


# ============================================================================================ enumerator
def field_values(name, n, rnd):
    top = (1 << n) - 1
    if name == 'cond':
        return [0, 14, 13, 1]
    vals = {0, top, 1 & top, top >> 1, int('01' * 16, 2) & top, int('10' * 16, 2) & top, rnd.randrange(top + 1)}
    if n == 4:
        vals |= {13, 14, 15}
    return sorted(vals)


def enumerate_form(forms, i, rnd, limit=24):
    """canonical encodings of form i: (isa letter, bytes, addr, opts) whose full decode lands on form i"""
    f = forms[i]
    w = WIDTH[f.isa]
    free = ((1 << w) - 1) & ~f.mask & ~f.sbmask
    for (p, k) in f.fields.values():
        free &= ~(((1 << k) - 1) << p)

    def build(fv, dc, sbflip=False):
        x = f.value | (f.sbval ^ (f.sbmask if sbflip else 0)) | (dc & free)
        for n, v in fv.items():
            p, k = f.fields[n]
            x = (x & ~(((1 << k) - 1) << p)) | ((v & ((1 << k) - 1)) << p)
        return x & ((1 << w) - 1)

    cands = list(f.examples)
    base = {n: rnd.randrange(1 << k) for n, (p, k) in f.fields.items()}
    if 'cond' in base:
        base['cond'] = 14
    for n, (p, k) in f.fields.items():          # a field over should-be bits (tst's Rd) takes the canonical value
        fm = ((1 << k) - 1) << p
        if fm & f.sbmask == fm:
            base[n] = (f.sbval & fm) >> p
    cands.append(build(base, 0))
    cands.append(build({n: 0 for n in f.fields} | ({'cond': 14} if 'cond' in f.fields else {}), 0))
    for n, (p, k) in f.fields.items():
        for v in field_values(n, k, rnd):
            cands.append(build(dict(base, **{n: v}), 0))
    if f.sbmask:
        cands.append(build(base, 0, sbflip=True))
    for _ in range(400):
        cands.append(build({n: rnd.randrange(1 << k) for n, (p, k) in f.fields.items()}, rnd.getrandbits(32)))
    out, seen = [], set()
    for x in cands:
        if x in seen:
            continue
        seen.add(x)
        for isa, data, opts in _containers(f, x):
            for addr in _addrs(f, rnd):
                st, d = py_decode(forms, isa, data, addr, opts)
                if st == 'OK' and d['form'] == i:
                    out.append((isa, data, addr, opts, d))
                    break
            else:
                continue
            break
        if len(out) >= limit and any(o[1] == data for o in out[:2]) or len(out) >= limit * 2:
            break
    return out[:limit * 2]


def _containers(f, x):
    if f.isa == 'arm':
        return [('A', x.to_bytes(4, 'little'), 0)]
    if f.isa == 'thumb':
        if x >> 11 == 0x1E:
            return [('T', x.to_bytes(2, 'little'), OPT_SPLIT_BL)]
        return [('T', x.to_bytes(2, 'little'), 0)]
    return [('T', (x >> 16).to_bytes(2, 'little') + (x & 0xFFFF).to_bytes(2, 'little'), 0)]


def _addrs(f, rnd):
    base = 0x80001000 + (rnd.randrange(0x1000) << 4)
    return [base, base + 2] if f.isa != 'arm' else [base]


def enumerate_all(forms, seed=0x5A1):
    rnd = random.Random(seed)
    res, dead = [], []
    for i, f in enumerate(forms):
        encs = enumerate_form(forms, i, rnd)
        if not encs:
            dead.append(f.name)
        for isa, data, addr, opts, d in encs:
            res.append({'form': f.name, 'isa': isa, 'bytes': data.hex(), 'addr': addr, 'opts': opts,
                        'asm': f.asm, 'expect': d})
    return res, dead


# ============================================================================================ coverage
def build_dump(out_dir):
    """build the decoder dump tool (src/hosted/xlat/decode/tests/xd_dump.c) with the host cc"""
    os.makedirs(out_dir, exist_ok=True)
    exe = os.path.join(out_dir, 'xd_dump')
    cc = os.environ.get('CC', 'cc')
    cmd = [cc, '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-I', DEC, '-o', exe,
           os.path.join(DEC, 'xd_decode.c'), os.path.join(DEC, 'tests', 'xd_dump.c')]
    subprocess.run(cmd, check=True)
    return exe


def run_dump(exe, items):
    """items: [(isa 'A'/'T', bytes, addr, opts)] -> [dict]"""
    inp = ''.join('%s %x %s %d %d\n' % (i, a, b.hex(), len(b), o) for i, b, a, o in items)
    out = subprocess.run([exe], input=inp, capture_output=True, text=True, check=True).stdout
    res = []
    for line in out.splitlines():
        d = {}
        for tok in line.split():
            k, _, v = tok.partition('=')
            d[k] = v
        res.append(d)
    if len(res) != len(items):
        raise SystemExit('xd_dump: %d results for %d inputs' % (len(res), len(items)))
    return res


# census classes whose reached encodings are not instructions the decoder must run [reason in the value]
KNOWN_NON_CODE = {
    'thumb.bl_prefix_alone': 'a BL prefix whose next halfword is no suffix: the census reached data [inferred]; '
                             'decoded as XD_OP_BL_PREFIX only with XD_OPT_SPLIT_BL',
}


# reached encodings that are code but correctly UNDEFINED on the ARM1176: (census class, raw) -> reason
KNOWN_UNDEFINED_REACHED = {
    ('vfp.vstm', 0xECC00B20): 'vstmia r0, {d16-d31}: exported VFP-D32 save helper of the RVCT runtime, reached from '
                              'the export table; d16-d31 exist only on VFPv3-D32, so it is never called on the '
                              'ARM1176 [inferred]',
    ('vfp.vldm', 0xECD00B20): 'vldmia r0, {d16-d31}: the matching restore helper [inferred: never called]',
}


def coverage(path, device=None):
    data = json.load(open(path))
    exe = build_dump(os.path.join(ROOT, 'build', 'xlat'))
    rep = collections.Counter()
    missing = []
    known = collections.Counter()
    by_op = collections.Counter()
    total = 0
    for cls, ent in sorted(data['classes'].items()):
        isa = ent['isa']
        items = []
        for x in ent['enc']:
            if isa == 'A':
                items.append(('A', x.to_bytes(4, 'little'), 0x10000, 0))
            elif isa == 'T32':
                items.append(('T', (x >> 16).to_bytes(2, 'little') + (x & 0xFFFF).to_bytes(2, 'little'), 0x10000, 0))
            else:
                items.append(('T', x.to_bytes(2, 'little'), 0x10000, 0))
        res = run_dump(exe, items)
        for x, d in zip(ent['enc'], res):
            total += 1
            if d['status'] == 'OK' and d['op'] != 'UNDEFINED':
                rep['decoded'] += 1
                by_op[d['op']] += 1
            elif cls in KNOWN_NON_CODE:
                known[cls] += 1
            elif (cls, x) in KNOWN_UNDEFINED_REACHED:
                known['%s %08x' % (cls, x)] += 1
            else:
                missing.append((cls, isa, '%08x' % x, d.get('status'), d.get('undef'), d.get('form')))
    print('census encodings (distinct): %d, decoded %d, known exceptions %d, NOT decoded %d' % (
        total, rep['decoded'], sum(known.values()), len(missing)))
    for c, n in known.items():
        why = KNOWN_NON_CODE.get(c) or KNOWN_UNDEFINED_REACHED[(c.split()[0], int(c.split()[1], 16))]
        print('  known %s: %d (%s)' % (c, n, why))
    for m in missing[:200]:
        print('  MISSING class=%s isa=%s raw=%s status=%s undef=%s form=%s' % m)
    print('ops reached: %d distinct' % len(by_op))
    return 0 if not missing else 1


# ============================================================================================ main
def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--check', action='store_true', help='fail if gen/ is stale')
    ap.add_argument('--out', default=GEN_DIR, help='output directory for the generated C')
    ap.add_argument('--enumerate', metavar='OUT', help='write the test enumeration (JSON)')
    ap.add_argument('--coverage', metavar='ENCODINGS', help='coverage report against a census encodings JSON')
    ap.add_argument('--device', help='unused label for the report')
    a = ap.parse_args()
    forms = parse()
    if a.coverage:
        sys.exit(coverage(a.coverage, a.device))
    if a.enumerate:
        res, dead = enumerate_all(forms)
        if dead:
            raise SystemExit('forms no encoding reaches (shadowed by earlier forms): %s' % ', '.join(dead))
        with open(a.enumerate, 'w') as fh:
            json.dump(res, fh)
        print('%d forms, %d encodings -> %s' % (len(forms), len(res), a.enumerate))
        return
    files = generate(forms)
    if a.check:
        stale = [n for n, t in files.items()
                 if not os.path.exists(os.path.join(a.out, n)) or open(os.path.join(a.out, n)).read() != t]
        if stale:
            print('stale generated files: %s (run tools/xlat/gen_decoder.py)' % ', '.join(stale))
            sys.exit(1)
        print('gen/ up to date (%d forms)' % len(forms))
        return
    os.makedirs(a.out, exist_ok=True)
    for n, t in files.items():
        with open(os.path.join(a.out, n), 'w') as fh:
            fh.write(t)
    print('%d forms, %d ops -> %s' % (len(forms), len(ops_of(forms)), a.out))


if __name__ == '__main__':
    main()

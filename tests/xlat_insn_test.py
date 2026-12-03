#!/usr/bin/env python3
"""hosted-arm64 IR lifter + evaluator (src/hosted/xlat/ir, eval, helpers; P2): the instruction-level differential test
(plan.md 8.1 level 1). Every op the Nokia 808 reaches (insn_census.py --encodings) and the decoder's enumerated
encodings run from many random states (r0-r14, NZCVQ/GE, FPSCR, d0-d15, TPIDR, a scratch page) both
  (a) natively as ARM code: src/hosted/xlat/tests/xt_oracle.c under qemu-arm -cpu arm1176 (the same static EABI
      binary runs on an ARMv8 AArch32 CPU later), and
  (b) through decode -> lift -> eval on the PC (xt_eval.c),
and the end states are compared (registers, flags, VFP, memory, how and where the run trapped). Known CPU-dependent
outcomes are explicit exceptions below with their source; kept regression cases in xt_regress.txt. Also: block-level
tests, the coverage report over the census, freestanding/LP64 builds and the include graph (plan 5.8).
  python3 tests/xlat_insn_test.py      XT_STATES=n (random states per encoding, default 2), XT_PER_CLASS=n (census
  encodings per class, default 60), XT_VERBOSE=1 (list mismatches), XT_REPORT=1 (print the coverage report)
"""
import atexit
import collections
import json
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'xlat'))
import gen_decoder as gd  # noqa: E402

X = os.path.join(ROOT, 'src', 'hosted', 'xlat')
DEC, IR, EV, HL, TS = (os.path.join(X, n) for n in ('decode', 'ir', 'eval', 'helpers', 'tests'))
GUEST = os.path.join(ROOT, 'src', 'hosted', 'guest')
CFLAGS = ['-std=c11', '-ffreestanding', '-Wall', '-Wextra', '-Werror']
A64CC = shutil.which('aarch64-suse-linux-gcc') or shutil.which('aarch64-linux-gnu-gcc')
ARMLD = shutil.which('aarch64-suse-linux-ld') or shutil.which('arm-linux-gnueabi-ld')
QEMU = os.path.join(ROOT, 'build', 'hosted', 'qemu', 'build-user', 'qemu-arm')
CLANG = shutil.which('clang')
LLD = shutil.which('ld.lld') or 'ld.lld'
HAVE_ORACLE = bool(CLANG and ARMLD and os.path.exists(QEMU))
MODULE_SRC = [os.path.join(DEC, 'xd_decode.c'), os.path.join(IR, 'xi.c'), os.path.join(IR, 'xi_lift.c'),
              os.path.join(HL, 'xh_int.c'), os.path.join(HL, 'xh_vfp.c'), os.path.join(EV, 'xe_eval.c')]
INC = ['-I', DEC, '-I', IR, '-I', EV, '-I', HL, '-I', GUEST, '-I', TS]
REGRESS = os.path.join(TS, 'xt_regress.txt')

_tmp = tempfile.mkdtemp(prefix='xt_test_')
atexit.register(shutil.rmtree, _tmp, True)     # the suites filled the tmpfs once (2026-12-02)
_state = {}

CASE = struct.Struct('<IIII64s15IIIIII16Q1024s')
RES = struct.Struct('<IIIII15IIIII16Q1024s')
assert CASE.size == 1312 and RES.size == 1248
ARM_REGION, THUMB_REGION, REGION_SIZE, SCRATCH = 0x30000000, 0x30100000, 0x4000, 0x31000c00
PAGE_END = 0x31001000      # the next page is unmapped
ARM_UDF, THUMB_UDF = 0xe7f000f0, 0xdede
KIND = ['SIGILL', 'SIGSEGV', 'SIGBUS', 'SIGTRAP', 'OTHER', 'RUNAWAY']
FPSCR_CUMUL = 0         # IOC DZC OFC UFC IXC IDC are compared (helpers model them; 0 = mask nothing)
VEC_OPS = {'VADD', 'VSUB', 'VMUL', 'VNMUL', 'VDIV', 'VMLA', 'VMLS', 'VNMLA', 'VNMLS', 'VSQRT', 'VMOV', 'VABS', 'VNEG'}


def eval_exe():
    if 'eval' not in _state:
        exe = os.path.join(_tmp, 'xt_eval')
        subprocess.run(['cc', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror'] + INC + ['-o', exe] + MODULE_SRC +
                       [os.path.join(TS, 'xt_eval.c')], check=True)
        _state['eval'] = exe
    return _state['eval']


def oracle_exe():
    if 'oracle' not in _state:
        obj, exe = os.path.join(_tmp, 'xt_oracle.o'), os.path.join(_tmp, 'xt_oracle')
        subprocess.run([CLANG, '--target=armv6k-linux-gnueabi', '-marm', '-mfloat-abi=soft', '-O1', '-ffreestanding',
                        '-fno-stack-protector', '-fno-pic', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
                        '-nostdlib', '-Wall', '-Werror', '-I', TS, '-c', os.path.join(TS, 'xt_oracle.c'), '-o', obj],
                       check=True)
        subprocess.run([ARMLD, '-m', 'armelf_linux_eabi', '-static', '-Ttext=0x10000', '-e', '_start', '-o', exe, obj],
                       check=True)
        _state['oracle'] = exe
    return _state['oracle']


def dump_exe():
    if 'dump' not in _state:
        exe = os.path.join(_tmp, 'xd_dump')
        subprocess.run(['cc', '-std=c11', '-O1', '-I', DEC, '-o', exe, os.path.join(DEC, 'xd_decode.c'),
                        os.path.join(DEC, 'tests', 'xd_dump.c')], check=True)
        _state['dump'] = exe
    return _state['dump']


def decode(items):
    """items: [(isa, bytes, addr)] -> decoded dicts (ints where numeric)"""
    out = gd.run_dump(dump_exe(), [(i, b, a, 0) for i, b, a in items])
    for d in out:
        for k, v in list(d.items()):
            if k not in ('status', 'op', 'form', 'undef', 'flags'):
                d[k] = int(v)
        d['flags'] = set(d.get('flags', '').split(',')) - {''}
    return out


def census_path():
    dev = os.environ.get('SYBORG_DEVICE') or 'nokia-808-rm807'
    return os.path.join(ROOT, 'build', 'hosted', 'arm64', 'encodings-%s.json' % dev)


def census_pool():
    """{class: (isa 'A'/'T', [bytes])} of the 808's reached encodings"""
    if 'census' not in _state:
        with open(census_path()) as fh:
            data = json.load(fh)
        pool = {}
        for cls, ent in sorted(data['classes'].items()):
            encs = []
            for x in ent['enc']:
                if ent['isa'] == 'A':
                    encs.append(('A', x.to_bytes(4, 'little')))
                elif ent['isa'] == 'T32':
                    encs.append(('T', (x >> 16).to_bytes(2, 'little') + (x & 0xFFFF).to_bytes(2, 'little')))
                else:
                    encs.append(('T', x.to_bytes(2, 'little')))
            pool[cls] = encs
        _state['census'] = pool
    return _state['census']


# ------------------------------------------------------------------ random states

NICE_F32 = [0.0, -0.0, 1.0, -1.0, 0.5, 2.0, 3.0, 1e10, -1e-10, 1.5, 65536.0, 0.1, 4294967296.0, 2147483648.0,
            -2147483649.0, 1e38, 3.4e38]
NICE_F64 = NICE_F32 + [1e300, -1e-300, 2.0 ** 52 + 0.5, 4294967295.5, -0.5, 0.49999999999999994]
SPECIAL32 = [0x7f800000, 0xff800000, 0x7fc00000, 0x7f800001, 0xffc12345, 0x00000001, 0x80400000, 0x00800000,
             0x007fffff]
SPECIAL64 = [0x7ff0000000000000, 0xfff0000000000000, 0x7ff8000000000000, 0x7ff0000000000001, 0xfff8000012345678,
             0x0000000000000001, 0x8008000000000000, 0x0010000000000000, 0x000fffffffffffff]


def rnd_reg(rnd):
    c = rnd.random()
    if c < 0.45:
        return rnd.getrandbits(32)
    if c < 0.75:
        return rnd.randrange(0, 256)
    return rnd.choice([0, 1, 2, 31, 32, 33, 0xffffffff, 0x80000000, 0x7fffffff, 0xffff, 0x8000, 0x7fff, 0xff, 0x80,
                       0xfffffffe, 0x20000000, 0xffff8000])   # nothing in the oracle's image (0x10000..)


def f32bits(x):
    if abs(x) > 3.4028234663852886e38:
        return 0x7f800000 | (0x80000000 if x < 0 else 0)
    return struct.unpack('<I', struct.pack('<f', x))[0]


def f64bits(x):
    return struct.unpack('<Q', struct.pack('<d', x))[0]


def rnd_single(rnd):
    c = rnd.random()
    if c < 0.5:
        return f32bits(rnd.choice(NICE_F32) * rnd.choice([1, 1, 3, 0.25, 7.5, -1]))
    if c < 0.65:
        return rnd.choice(SPECIAL32)
    if c < 0.8:
        return rnd.getrandbits(32)
    return rnd_reg(rnd)       # integers for the conversions


def rnd_double(rnd):
    c = rnd.random()
    if c < 0.4:
        return f64bits(rnd.choice(NICE_F64) * rnd.choice([1, 1, 3, 0.25, 7.5, -1, 1e-5]))
    if c < 0.55:
        return rnd.choice(SPECIAL64)
    if c < 0.7:
        return rnd.getrandbits(64)
    return rnd_single(rnd) | (rnd_single(rnd) << 32)     # two singles


def rnd_fpscr(rnd):
    """NZCV, DN, FZ, every rounding mode, random sticky cumulative flags; no trap enables, LEN/STRIDE 0"""
    return ((rnd.getrandbits(4) << 28) | (rnd.getrandbits(2) << 24) | (rnd.getrandbits(2) << 22) |
            (rnd.getrandbits(8) & 0x9f if rnd.random() < 0.5 else 0))


def rnd_vector(rnd, dbl):
    """a legal FPSCR LEN/STRIDE pair (VFPv2: len * stride within one bank: 8 singles / 4 doubles)"""
    stride = rnd.choice([1, 2])
    length = rnd.randrange(1, (4 if dbl else 8) // stride + 1)
    return ((length - 1) << 16) | ((3 if stride == 2 else 0) << 20)


def landing(rnd, thumb):
    if thumb:
        return THUMB_REGION + 0x400 + 2 * rnd.randrange(0, 0x300) | 1
    return ARM_REGION + 0x400 + 4 * rnd.randrange(0, 0x180)


class Case:
    def __init__(self, isa, code, code_addr, regs, cpsr, fpscr, tpidr, d, mem):
        self.isa, self.code, self.code_addr = isa, code, code_addr
        self.regs, self.cpsr, self.fpscr, self.tpidr, self.d, self.mem = regs, cpsr, fpscr, tpidr, d, mem

    def pack(self):
        return CASE.pack(0x31435458, 1 if self.isa == 'T' else 0, self.code_addr, len(self.code),
                         self.code.ljust(64, b'\0'), *self.regs, self.cpsr, self.fpscr, self.tpidr[0], self.tpidr[1],
                         0, *self.d, self.mem)

    @staticmethod
    def unpack(raw):
        v = CASE.unpack(raw)
        isa = 'T' if v[1] & 1 else 'A'
        return Case(isa, v[4][:v[3]], v[2], list(v[5:20]), v[20], v[21], (v[22], v[23]), list(v[25:41]), v[41])


def trap(isa):
    return ARM_UDF.to_bytes(4, 'little') if isa == 'A' else (THUMB_UDF | THUMB_UDF << 16).to_bytes(4, 'little')


SKIP_OPS = {'SVC'}      # a real exec call natively: block tests run svc through the evaluator only


def make_case(rnd, isa, enc, d0):
    """a case for one instruction (encoding enc, decoded d0 at a provisional address); None = not runnable natively"""
    if d0['status'] != 'OK' or d0['op'] in SKIP_OPS:
        return None
    switch = 'ISA_SWITCH' in d0['flags']
    target_thumb = (isa == 'T') != switch
    region = THUMB_REGION if target_thumb else ARM_REGION
    code_addr = region + 0x1000 + rnd.randrange(0, 0x400) * 4 + (2 * rnd.randrange(2) if isa == 'T' else 0)
    return code_addr, switch


def fill_state(rnd, isa, d, code_addr, code):
    regs = [rnd_reg(rnd) for _ in range(15)]
    fl = d['flags']
    # memory: random words, half of them landing addresses (ldr pc / pop pc land in a filled region)
    mem = bytearray(rnd.randbytes(1024))
    for i in range(0, 1024, 4):
        if rnd.random() < 0.3:
            mem[i:i + 4] = landing(rnd, rnd.random() < 0.5).to_bytes(4, 'little')
    if ('MEM_READ' in fl or 'MEM_WRITE' in fl) and 'LITERAL' not in fl and d['mem.base'] != 15:
        align = 8 if d['op'] in ('LDRD', 'STRD', 'LDREXD', 'STREXD') or d['mem.size'] == 8 else 4
        base = SCRATCH + 0x200 + rnd.randrange(-16, 16) * align
        plain = d['op'] in ('LDR', 'STR', 'LDRH', 'STRH', 'LDRSH', 'LDRB', 'STRB', 'LDRSB', 'LDRT', 'STRT')
        if plain and rnd.random() < 0.15:
            base += rnd.randrange(1, 4)
        regs[d['mem.base']] = base
        if d['mem.index'] != 255 and d['mem.index'] != 15 and d['mem.index'] != d['mem.base']:
            regs[d['mem.index']] = rnd.randrange(0, 32) * (1 if rnd.random() < 0.8 else 4)
    if d['op'] in ('BL_SUFFIX', 'BLX_SUFFIX'):
        # lr such that the branch (lr + imm; BLX: & ~3) lands on a landing address in the filler. Was: lr a landing
        # itself, so lr + imm (up to 4 KB on) could hit the case's own code, run as the other state (found by
        # tools/xlat/fuzz/xfuzz.py, 2026-12-03: an UNPREDICTABLE ldrsh with writeback to pc there)
        regs[14] = (landing(rnd, d['op'] == 'BL_SUFFIX') - d['imm']) & 0xfffffffe
    if d['op'] in ('BX', 'BLX_REG', 'BXJ') and d['rm'] != 15:
        regs[d['rm']] = landing(rnd, rnd.random() < 0.5)
    if 'WRITES_PC' in fl and d['op'] in DP_OPS:
        th = isa == 'T'
        if d['rn'] not in (255, 15):
            regs[d['rn']] = landing(rnd, th) & ~1
        if d['rm'] not in (255, 15) and d['rm'] != d['rn']:
            regs[d['rm']] = 4 * rnd.randrange(0, 8)
        if d['shift.rs'] not in (255, 15):
            regs[d['shift.rs']] = rnd.randrange(0, 4)
    if d['op'] == 'MSR' and d['rm'] < 15:
        regs[d['rm']] &= ~0x200        # CPSR.E: big-endian data is not modelled (README doubt)
    if d['op'] == 'VMSR' and d['rd'] < 15:
        regs[d['rd']] = rnd_fpscr(rnd)
    cpsr = (rnd.getrandbits(5) << 27) | (rnd.getrandbits(4) << 16)
    fpscr = rnd_fpscr(rnd)
    if d['op'] in VEC_OPS and rnd.random() < float(os.environ.get('XT_VEC_P', '0.35')):
        fpscr |= rnd_vector(rnd, d.get('vdbl', 0) & 1)
    dregs = [rnd_double(rnd) for _ in range(16)]
    tp = (rnd.getrandbits(32), rnd.getrandbits(32))
    return Case(isa, code + trap(isa), code_addr, regs, cpsr, fpscr, tp, dregs, bytes(mem))


DP_OPS = {'AND', 'EOR', 'SUB', 'RSB', 'ADD', 'ADC', 'SBC', 'RSC', 'ORR', 'MOV', 'BIC', 'MVN'}


def build_cases(encs, states, seed):
    """encs: [(isa, bytes)] -> [(Case, decoded)]"""
    rnd = random.Random(seed)
    placed = []
    first = decode([(i, b, 0x30001000 if i == 'A' else 0x30101000) for i, b in encs])
    for (isa, b), d0 in zip(encs, first):
        p = make_case(rnd, isa, b, d0)
        if p:
            for _ in range(states):
                placed.append((isa, b, p[0] if not placed or rnd.random() < 1 else p[0]))
    # decode again at the real address (branch targets, literals)
    dec = decode([(i, b, a) for i, b, a in placed])
    out = []
    for (isa, b, a), d in zip(placed, dec):
        if d['status'] != 'OK':
            continue
        if (d['op'] == 'SETEND' and d['imm']) or (d['op'] == 'MSR' and 'MSR_IMM' in d['flags'] and d['imm'] & 2 and
                                                    d['imm3'] & 0x200) or (d['op'] == 'MSR' and d['rm'] == 15):
            continue        # CPSR.E = 1: big-endian data (not modelled; the harness itself would run big-endian)
        if d['form'] == 'thumb.blx_suffix_odd':
            continue        # [doubt] UNDEFINED for the decoder; qemu-arm runs it as a BLX suffix through a random lr
        if d['undef'] == 'PRIVILEGED' and 'cp' not in d['form'] and not d['form'].startswith('arm.vm'):
            continue        # exception returns (movs pc / ldm^ / rfe): qemu-arm aborts ("unhandled CPU exception 0x9")
        if 'UNPREDICTABLE' in d['flags'] and 'WRITES_PC' not in d['flags'] and 15 in (d['rd'], d['rdhi'], d['rdlo'],
                                                                                     d['rt2']):
            continue        # an UNPREDICTABLE write to r15 (e.g. uasx pc): qemu-arm aborts ("unhandled CPU exception");
            #               ldrd r14, [r1], -pc (rt2 = pc) trips qemu-arm's translate.c:266 assertion (2026-12-03)
        if 'BRANCH' in d['flags'] and 'INDIRECT' not in d['flags'] and a <= d['target'] < a + len(b) + 4:
            continue        # a branch to itself or its own trap word: would loop natively
        if 'BRANCH' in d['flags'] and 'INDIRECT' not in d['flags'] and 0x8000 <= d['target'] < 0x200000:
            continue        # into the oracle's own image (0x10000..): would run the harness
        out.append((fill_state(rnd, isa, d, a, b), d))
    return out


def run_both(cases):
    raw = b''.join(c.pack() for c, _ in cases)
    ev = subprocess.run([eval_exe()], input=raw, capture_output=True, check=True, timeout=600).stdout
    nat = subprocess.run([QEMU, '-cpu', 'arm1176', oracle_exe()], input=raw, capture_output=True, timeout=600)
    if nat.returncode != 0:
        raise AssertionError('oracle exit %d: %s' % (nat.returncode, nat.stderr[-500:]))
    nat = nat.stdout
    n = len(cases)
    assert len(ev) == n * RES.size and len(nat) == n * RES.size, (len(ev), len(nat), n)
    return [(RES.unpack_from(nat, i * RES.size), RES.unpack_from(ev, i * RES.size)) for i in range(n)]


def res_dict(v):
    return {'kind': KIND[v[1]] if v[1] < len(KIND) else v[1], 'pc': v[2], 'cpsr': v[3], 'fault': v[4],
            'r': list(v[5:20]), 'fpscr': v[20], 'tpidrurw': v[21], 'tpidruro': v[22], 'd': list(v[24:40]),
            'mem': v[40]}


def differences(nat, ev):
    a, b = res_dict(nat), res_dict(ev)
    if a['kind'] == 'RUNAWAY' and b['kind'] == 'RUNAWAY':
        return []       # both loop (a pc write back into the code): the end state is arbitrary
    diffs = []
    for k in ('kind', 'pc', 'cpsr', 'tpidrurw', 'tpidruro'):
        if a[k] != b[k]:
            diffs.append((k, a[k], b[k]))
    if a['kind'] in ('SIGSEGV', 'SIGBUS') and a['fault'] != b['fault']:
        diffs.append(('fault', a['fault'], b['fault']))
    if (a['fpscr'] & ~FPSCR_CUMUL) != (b['fpscr'] & ~FPSCR_CUMUL):
        diffs.append(('fpscr', a['fpscr'], b['fpscr']))
    for i in range(15):
        if a['r'][i] != b['r'][i]:
            diffs.append(('r%d' % i, a['r'][i], b['r'][i]))
    for i in range(16):
        if a['d'][i] != b['d'][i]:
            diffs.append(('d%d' % i, a['d'][i], b['d'][i]))
    if a['mem'] != b['mem']:
        off = next(i for i in range(len(a['mem'])) if a['mem'][i] != b['mem'][i])
        diffs.append(('mem+%#x' % off, a['mem'][off:off + 8].hex(), b['mem'][off:off + 8].hex()))
    return diffs


def known_exception(d, case, diffs):
    """explicit, sourced exceptions: a mismatch here is a permitted outcome, not a bug (returns the class or None)"""
    fl = d['flags']
    if 'UNPREDICTABLE' in fl:
        return 'UNPREDICTABLE encoding: ARM DDI 0100I permits any outcome; ours is the decoder\'s ARM1176 reading'
    if 'SBO_IGNORED' in fl and res_dict_kind_undef(diffs):
        # [inferred] the ARM1176 ignores should-be bits (decoder README); QEMU's decoder treats them as UNDEFINED
        return 'should-be bits mismatch: QEMU raises UNDEFINED, the ARM1176 executes the instruction'
    if d['op'] in VEC_OPS and (case.fpscr >> 16) & 7 and ((case.fpscr >> 20) & 3 == 3 or
                                                          (d['op'] in ('VMOV', 'VABS', 'VNEG', 'VSQRT') and d['vdbl'] & 1)):
        # qemu-arm 11.1.3 (arm1176) short vectors deviate from ARM DDI 0100I C5.1 here [observed, tests probe in
        # eval/README.md]: STRIDE 0b11 steps singles by 4 (the ARM ARM: by 2), and a vmov.f64 vector writes its
        # advanced source register (vmov.f64 d11, d11 with LEN 3 changed d8; vabs/vneg.f64 the same; vsqrt.f64 d8, d15
        # with LEN 2 changed d12, found by tools/xlat/fuzz/xfuzz.py 2026-12-03). Our model follows the ARM ARM.
        return 'short vector: qemu-arm STRIDE=2 and vmov/vabs/vneg.f64 vectors differ from the ARM ARM'
    if d['op'] in VEC_OPS and (case.fpscr >> 16) & 7 and vector_overlap(d, case.fpscr):
        # ARM DDI 0100I C5.1 [inferred: from the VFPv2 short-vector rules]: a destination vector that overlaps a source
        # vector without being identical to it is UNPREDICTABLE (qemu-arm and our sequential model differ there)
        return 'short vector: destination overlaps a source vector (UNPREDICTABLE)'
    if d['form'] in ('arm.LDRH_t', 'arm.LDRSH_t', 'arm.LDRSB_t', 'arm.STRH_t'):
        # qemu-arm runs the ARMv6T2 LDRHT/LDRSHT/LDRSBT/STRHT forms; on the ARM1176 (no T2) these encodings are not
        # allocated (decoder: UNDEFINED ARMV7) [inferred: ARM DDI 0100I A5.3 lists no T forms for halfwords]
        return 'ARMv6T2 halfword T form: qemu-arm executes it, the ARM1176 does not have it'
    if d['form'].startswith('arm.cp') and d['undef'] == 'COPROC':
        # [doubt] qemu-arm executes the base writeback of LDC2/STC2-like forms of an absent coprocessor. For
        # coprocessors 1 and 2 [verified, qemu-11.1.3 linux-user/arm/cpu_loop.c emulate_arm_fpa11]: qemu-arm emulates
        # the FPA (Linux NWFPE) on the trap, with per-process state (tools/xlat/fuzz/xfuzz.py fpa_space)
        return 'absent coprocessor: qemu-arm runs part of it'
    if d['op'] == 'VMRS' and d['imm'] == 0:
        # vmrs fpsid: XI_UNSUPPORTED on purpose (a CPU constant; qemu-arm arm1176 gives 0x410120b5); not reached
        return 'vmrs fpsid: not lowered'
    if d['op'] == 'UDF' and d['isa'] == 1 and d['imm'] == 1:
        # Linux (and qemu-arm) reserve Thumb udf #1 (0xde01) as the breakpoint instruction: SIGTRAP, not SIGILL
        return 'Thumb udf #1 = the Linux breakpoint: SIGTRAP'
    if d['op'] == 'UNDEFINED' and all(k in ('kind', 'pc', 'fault') for k, _, _ in diffs):
        # [doubt] an undefined encoding with a failing condition: QEMU skips it as a conditional no-op
        return 'conditional UNDEFINED encoding: QEMU tests the condition first (decoder gives no cond for UNDEFINED)'
    return None


def vector_regs(base, dbl, length, stride, scalar_ok):
    bank = 4 if dbl else 8
    if scalar_ok and base < bank:
        return [base]
    return [(base & ~(bank - 1)) | ((base + i * stride) & (bank - 1)) for i in range(length)]


def vector_overlap(d, fpscr):
    dbl = d['vdbl'] & 1
    bank = 4 if dbl else 8
    if d['vd'] < bank:
        return False        # scalar
    length, stride = ((fpscr >> 16) & 7) + 1, 2 if (fpscr >> 20) & 3 == 3 else 1
    vd = vector_regs(d['vd'], dbl, length, stride, False)
    srcs = [vector_regs(d['vm'], dbl, length, stride, True)]
    if d['op'] not in ('VMOV', 'VABS', 'VNEG', 'VSQRT'):
        srcs.append(vector_regs(d['vn'], dbl, length, stride, False))
    return any(set(vd) & set(sr) and sr != vd for sr in srcs)


def res_dict_kind_undef(diffs):
    return any(k == 'kind' and x == 'SIGILL' for k, x, _ in diffs) or any(k == 'pc' for k, _, _ in diffs)


class Differential:
    """shared runner: returns (stats, failures)"""

    @staticmethod
    def run(cases):
        res = run_both(cases)
        stats = collections.Counter()
        fails, excepted = [], collections.Counter()
        for (c, d), (nat, ev) in zip(cases, res):
            df = differences(nat, ev)
            stats[d['op']] += 1
            if not df:
                continue
            k = known_exception(d, c, df)
            if k:
                excepted[k] += 1
                continue
            fails.append((c, d, df))
        return stats, fails, excepted


def describe(c, d, df):
    return '%s %s @%08x (%s) %s' % (d['op'], c.code[:-4].hex(), c.code_addr, d['form'],
                                    ', '.join('%s nat=%s ev=%s' % (k, hex(x) if isinstance(x, int) else x,
                                                                    hex(y) if isinstance(y, int) else y)
                                              for k, x, y in df[:6]))


def keep_failures(fails, limit=20):
    """write new mismatches as regression cases (the encoding + the state), once per op/form"""
    have = set()
    if os.path.exists(REGRESS):
        with open(REGRESS) as fh:
            have = {ln.split()[0] for ln in fh if ln.strip() and not ln.startswith('#')}
    new = []
    for c, d, df in fails:
        name = 'mismatch-%s-%s' % (d['form'], c.code[:-4].hex())
        if name in have or len(new) >= limit:
            continue
        have.add(name)
        new.append('%s %s\n' % (name, c.pack().hex()))
    if new and os.environ.get('XT_KEEP'):
        with open(REGRESS, 'a') as fh:
            fh.writelines(new)


@unittest.skipUnless(HAVE_ORACLE and os.path.exists(census_path()), 'needs clang, an ARM ld, qemu-arm and the census')
class CensusDifferential(unittest.TestCase):
    """every op the 808 reaches: a sample of its reached encodings per census class x random states"""

    def test_reached_encodings_agree_with_qemu_arm(self):
        per = int(os.environ.get('XT_PER_CLASS', '60'))
        states = int(os.environ.get('XT_STATES', '2'))
        rnd = random.Random(808)
        encs = []
        for cls, lst in census_pool().items():
            encs += rnd.sample(lst, min(per, len(lst)))
        # top up: every reached op with at least 20 encodings (or all it has), whatever class it sits in
        have = collections.Counter(r[0] for r in lift_all(encs))
        allenc = [e for lst in census_pool().values() for e in lst]
        byop = collections.defaultdict(list)
        for e, r in zip(allenc, census_lift_rows()):
            if have[r[0]] < 20 and len(byop[r[0]]) < 20 - have[r[0]]:
                byop[r[0]].append(e)
        for lst in byop.values():
            encs += lst
        cases = build_cases(encs, states, 1)
        stats, fails, exc = Differential.run(cases)
        _state['census_checked'] = stats
        if os.environ.get('XT_VERBOSE'):
            print('\ncensus differential: %d cases, %d ops, %d mismatches, exceptions %s' %
                  (len(cases), len(stats), len(fails), dict(exc)))
            for f in fails[:80]:
                print('  ' + describe(*f))
        keep_failures(fails)
        self.assertEqual([describe(*f) for f in fails[:25]], [], '%d mismatches of %d cases' % (len(fails), len(cases)))


@unittest.skipUnless(HAVE_ORACLE, 'needs clang, an ARM ld and qemu-arm')
class EnumeratedDifferential(unittest.TestCase):
    """the decoder's enumerated encodings (every form, edge field values), one random state each"""

    def test_enumerated_encodings_agree_with_qemu_arm(self):
        res, _ = gd.enumerate_all(gd.parse())
        encs = [(e['isa'], bytes.fromhex(e['bytes'])) for e in res if e['opts'] == 0]
        cases = build_cases(encs, int(os.environ.get('XT_ENUM_STATES', '1')), 2)
        stats, fails, exc = Differential.run(cases)
        if os.environ.get('XT_VERBOSE'):
            print('\nenumerated differential: %d cases, %d mismatches, exceptions %s' % (len(cases), len(fails),
                                                                                          dict(exc)))
            for f in fails[:80]:
                print('  ' + describe(*f))
        keep_failures(fails)
        self.assertEqual([describe(*f) for f in fails[:25]], [], '%d mismatches of %d cases' % (len(fails), len(cases)))


def loaded_before_abort(d, nat, diffs):
    """ARM DDI 0100I A2.6 (data abort): an aborted load multiple restores its base, the other registers of its list
    are UNKNOWN. qemu-arm keeps the words loaded before the fault, our IR restores them: both permitted."""
    if res_dict(nat)['kind'] != 'SIGSEGV':
        return False
    if d['op'] in ('VSTM', 'STRD', 'VSTR') and d['mem.size'] == 8:
        # an aborted store: the memory it addresses is UNKNOWN (A2.6); qemu-arm stores a VFP double as one 64-bit
        # access (nothing of it written), our IR as two words, low first (the decoder contract: ARM11 word accesses)
        return all(k.startswith('mem+') for k, _, _ in diffs)
    if d['op'] not in ('LDM', 'VLDM', 'LDRD', 'VLDR'):
        return False
    if d['op'] == 'LDM':
        ok = {'r%d' % i for i in range(15) if (d['reglist'] >> i) & 1 and i != d['mem.base']}
    elif d['op'] == 'LDRD':
        ok = {'r%d' % d['rd'], 'r%d' % d['rt2']}
    else:
        dbl = d['mem.size'] == 8
        n = d['mem.count'] if d['op'] == 'VLDM' else 1
        regs = range(d['vd'], d['vd'] + n) if dbl else range(d['vd'] // 2, (d['vd'] + n - 1) // 2 + 1)
        ok = {'d%d' % i for i in regs}
    return all(k in ok for k, _, _ in diffs)


def multi_layout(d):
    """(offset of the lowest address from the base, number of word accesses) of a multi-access transfer, or None"""
    op, m = d['op'], d
    if op in ('LDM', 'STM'):
        n = bin(d['reglist']).count('1')
        add, pre = m['mem.add'], m['mem.pre']
        return (4 if pre else 0) if add else (-4 * n if pre else -4 * n + 4), n
    if op in ('VLDM', 'VSTM'):
        words = m['mem.count'] * (2 if m['mem.size'] == 8 else 1) + (1 if 'FLDMX' in d['flags'] else 0)
        return (0 if m['mem.add'] else -4 * words), words
    if op in ('LDRD', 'STRD', 'VLDR', 'VSTR') and m['mem.kind'] == 1 and m['mem.size'] == 8 and \
            'LITERAL' not in d['flags'] and m['mem.pre'] == 1:
        return (m['mem.offset'] if m['mem.add'] else -m['mem.offset']), 2
    return None


@unittest.skipUnless(HAVE_ORACLE and os.path.exists(census_path()), 'needs clang, an ARM ld, qemu-arm and the census')
class FaultBoundary(unittest.TestCase):
    """plan 5.5: every multi-access lowering (ldm/stm/push/pop, vldm/vstm, ldrd/strd, vldr/vstr d) with the transfer
    crossing into an unmapped page at each access: the aborted instruction leaves registers and base as before it,
    earlier stores stay written, the fault address is the first unmapped access (compared with qemu-arm)"""

    def test_abort_at_each_access(self):
        pool = census_pool()
        rnd = random.Random(55)
        encs = []
        for cls in ('arm.ldm', 'arm.stm', 'thumb.push', 'thumb.pop', 'thumb.ldmia', 'thumb.stmia', 'vfp.vldm',
                    'vfp.vstm', 'arm.ldrd.imm', 'arm.strd.imm', 'vfp.vldr', 'vfp.vstr'):
            lst = pool.get(cls, [])
            encs += rnd.sample(lst, min(40, len(lst)))
        cases = []
        for (c, d) in build_cases(encs, 1, 9):
            lay = multi_layout(d)
            if not lay or lay[1] < 2:
                continue
            start, n = lay
            for k in range(1, n):          # accesses 0..k-1 succeed, access k is the first one past the page
                c2 = Case.unpack(c.pack())
                c2.regs[d['mem.base']] = (PAGE_END - 4 * k - start) & 0xffffffff
                cases.append((c2, d))
        self.assertGreater(len(cases), 100)
        res = run_both(cases)
        bad, kinds = [], collections.Counter()
        for (c, d), (nat, ev) in zip(cases, res):
            kinds[res_dict(nat)['kind']] += 1
            df = differences(nat, ev)
            if df and not known_exception(d, c, df) and not loaded_before_abort(d, nat, df):
                bad.append(describe(c, d, df))
        if os.environ.get('XT_VERBOSE'):
            print('\nfault boundary: %d cases %s, %d mismatches' % (len(cases), dict(kinds), len(bad)))
            print('\n'.join(bad[:30]))
        self.assertEqual(bad[:20], [], '%d of %d' % (len(bad), len(cases)))
        self.assertGreater(kinds['SIGSEGV'], len(cases) // 2)


def regress_cases():
    out = []
    if os.path.exists(REGRESS):
        with open(REGRESS) as fh:
            for ln in fh:
                if ln.strip() and not ln.startswith('#'):
                    name, hx = ln.split()
                    out.append((name, Case.unpack(bytes.fromhex(hx))))
    return out


@unittest.skipUnless(HAVE_ORACLE, 'needs clang, an ARM ld and qemu-arm')
class Regressions(unittest.TestCase):
    """every mismatch once found and fixed: the encoding + the state, against qemu-arm"""

    def test_kept_cases(self):
        rc = regress_cases()
        if not rc:
            self.skipTest('no kept cases')
        dec = decode([(c.isa, c.code[:-4], c.code_addr) for _, c in rc])
        res = run_both([(c, d) for (_, c), d in zip(rc, dec)])
        bad = []
        for (name, c), d, (nat, ev) in zip(rc, dec, res):
            df = differences(nat, ev)
            if df and not known_exception(d, c, df):
                bad.append(name + ': ' + describe(c, d, df))
        self.assertEqual(bad, [])

    @unittest.skipUnless(HAVE_ORACLE, 'needs clang, an ARM ld and qemu-arm')
    def test_regression_oracle_reservation_does_not_leak_between_cases(self):
        """bug (found by tools/xlat/fuzz/xfuzz.py, 2026-12-03): the oracle never cleared the exclusive monitor, so a
        case's ldrex made the next case's strex succeed (r3 = 0) where a case on its own fails it (r3 = 1)"""
        rnd = random.Random(3)
        cases = []
        for asm in ('ldrex r0, [r1]', 'strex r3, r2, [r1]'):
            fake = {'flags': set(), 'op': 'EXCL', 'mem.base': 15, 'form': asm}
            c = fill_state(rnd, 'A', fake, ARM_REGION + 0x1000, assemble('A', asm))
            c.regs[1] = SCRATCH + 0x100
            c.regs[3] = 0x55
            c.mem = c.mem[:0x100] + b'\x11\x22\x33\x44' + c.mem[0x104:]    # qemu's strex compares the value too
            cases.append((c, fake))
        nat, ev = run_both(cases)[1]
        self.assertEqual(res_dict(ev)['r'][3], 1)
        self.assertEqual(res_dict(nat)['r'][3], 1)

    def test_regression_oracle_region_store_does_not_leak_between_cases(self):
        """bug (found by tools/xlat/fuzz/xfz.c, 2026-12-03): the oracle restored only a case's own code bytes, so a
        case's store into a code region (a computed address: registers hold landing addresses) changed the filler for
        every later case of the same process; the next case's branch there ran the stored word instead of trapping"""
        rnd = random.Random(5)
        land = ARM_REGION + 0x400
        cases = []
        for asm in ('str r1, [r0]', 'bx r2'):
            fake = {'flags': set(), 'op': 'X', 'mem.base': 15, 'form': asm}
            c = fill_state(rnd, 'A', fake, ARM_REGION + 0x1000, assemble('A', asm))
            c.regs[0], c.regs[1], c.regs[2] = land, 0xe1a00000, land     # mov r0, r0 into the filler; then jump there
            cases.append((c, fake))
        nat, ev = run_both(cases)[1]
        self.assertEqual((res_dict(ev)['kind'], res_dict(ev)['pc']), ('SIGILL', land))
        self.assertEqual((res_dict(nat)['kind'], res_dict(nat)['pc']), ('SIGILL', land))


    def test_regression_oracle_hidden_s32_does_not_leak_between_cases(self):
        """bug (found by tools/xlat/fuzz/xfz.c, 2026-12-03): vmov s31, s32, rt, rt2 (Sm = 31: UNPREDICTABLE) writes a
        register beyond VFPv2's file that qemu-arm keeps (its d16 storage) and the oracle never loaded, so a case's
        write changed what a later case read there"""
        rnd = random.Random(7)
        cases = []
        for asm in ('vmov s31, s32, r1, r2', 'vmov r3, r4, s31, s32'):
            fake = {'flags': set(), 'op': 'X', 'mem.base': 15, 'form': asm}
            raw = assemble('A', '.inst 0xec421a3f' if asm.startswith('vmov s31') else '.inst 0xec543a3f')
            c = fill_state(rnd, 'A', fake, ARM_REGION + 0x1000, raw)
            c.regs[1], c.regs[2] = 0x11111111, 0x12345678
            cases.append((c, fake))
        after = res_dict(run_both(cases)[1][0])
        alone = res_dict(run_both(cases[1:])[0][0])
        self.assertEqual(after['r'][4], alone['r'][4])

# ------------------------------------------------------------------ block level

def assemble(isa, text):
    src = os.path.join(_tmp, 'blk.s')
    obj = os.path.join(_tmp, 'blk.o')
    binf = os.path.join(_tmp, 'blk.bin')
    with open(src, 'w') as fh:
        fh.write(('.syntax unified\n.arm\n' if isa == 'A' else '.syntax unified\n.thumb\n') + text + '\n')
    subprocess.run(['llvm-mc', '--triple=%s' % ('armv6k-none-eabi' if isa == 'A' else 'thumbv6k-none-eabi'),
                    '-mattr=+vfp2', '-filetype=obj', '-o', obj, src], check=True)
    # bug 2026-12-02 (speed round 3): llvm-mc leaves `bl`/`blx label` as a relocation (R_ARM_CALL / R_ARM_THM_CALL) and
    # objcopy does not apply it, so every call to a label became `bl .` (an endless recursion: those block cases ran to
    # the runaway limit in both runners). Linked now (calls are pc-relative: any 4 KB-aligned address gives the bytes)
    elf = os.path.join(_tmp, 'blk.elf')
    subprocess.run([LLD, '-Ttext=0x30001000', '--no-warn-mismatch', '-o', elf, obj], check=True,
                   stderr=subprocess.DEVNULL)
    subprocess.run(['llvm-objcopy', '-O', 'binary', '--only-section=.text', elf, binf], check=True)
    with open(binf, 'rb') as fh:
        return fh.read()


BLOCKS = [
    # name, isa, asm, region (thumb?)
    ('cond-skips', 'A', 'cmp r0, r1\nmovgt r2, #1\nmovle r2, #2\naddeq r3, r3, #5\nsubsne r4, r4, r5\nadc r6, r6, r7'),
    ('flags-chain', 'A', 'adds r0, r0, r1\nadcs r2, r2, r3\nsbcs r4, r4, r5\nrscs r6, r6, r7\nmovs r8, r9, lsl r10\n'
                         'tst r0, r1, ror #7\nmrs r11, apsr'),
    ('interwork-bx', 'A', 'adr r0, 1f + 1\nbx r0\n.thumb\n1: adds r1, r1, #1\nmovs r2, r2\nbx pc\nnop\n.arm\n'
                          'add r3, r3, #7\nudf #0'),
    ('blx-thumb-to-arm', 'T', 'adds r0, #1\nblx 1f\n.align 2\n.arm\n1: add r1, r1, #9\nbx lr'),
    ('ldm-pc', 'A', 'ldr r0, =0x31000e00\nadr r1, 1f\nstr r1, [r0, #8]\nstmia r0, {r2, r3}\nldmia r0!, {r4, r5, pc}\n'
                    'nop\n1: add r6, r6, #1\nudf #0\n.ltorg'),
    ('push-pop-thumb', 'T', 'ldr r0, =0x31000f00\nmov sp, r0\nadr r1, 1f\nadds r1, #1\npush {r1}\npush {r2, r3, lr}\n'
                            'pop {r4, r5, r6}\npop {pc}\n.align 2\n1: adds r7, #3\nudf #0\n.ltorg'),
    ('ldrex-strex', 'A', 'ldr r0, =0x31000d00\nldrex r1, [r0]\nadd r1, r1, #1\nstrex r2, r1, [r0]\nstrex r3, r1, [r0]\n'
                         'ldrexd r4, r5, [r0]\nstrexd r6, r4, r5, [r0]\nclrex\nldrexb r7, [r0]\nudf #0\n.ltorg'),
    ('vfp-mix', 'A', 'vmov s0, r0\nvcvt.f64.s32 d1, s0\nvadd.f64 d2, d1, d1\nvmul.f32 s6, s0, s0\nvcmp.f64 d2, d1\n'
                     'vmrs APSR_nzcv, fpscr\nmovgt r1, #1\nvmov r2, r3, d2\nvsqrt.f64 d4, d2'),
    ('swp-tpidr', 'A', 'ldr r0, =0x31000c40\nswp r1, r2, [r0]\nswpb r3, r4, [r0]\nmcr p15, 0, r5, c13, c0, 2\n'
                       'mrc p15, 0, r6, c13, c0, 2\nmrc p15, 0, r7, c13, c0, 3\nmsr cpsr_fsxc, r8\nudf #0\n.ltorg'),
]


@unittest.skipUnless(HAVE_ORACLE and shutil.which('llvm-mc') and shutil.which('llvm-objcopy'), 'needs llvm-mc')
class Blocks(unittest.TestCase):
    """multi-instruction blocks: conditional skips, interworking branches, ldm/pop with pc, exclusives, VFP"""

    def test_blocks_agree(self):
        rnd = random.Random(7)
        cases, names = [], []
        for name, isa, asm in BLOCKS:
            code = assemble(isa, asm)
            base = (THUMB_REGION if isa == 'T' else ARM_REGION) + 0x1000
            for k in range(20):
                fake = {'flags': set(), 'op': 'BLOCK', 'mem.base': 15, 'form': name}
                c = fill_state(rnd, isa, fake, base, code)
                c.regs[8] &= ~0x200
                cases.append((c, fake))
                names.append(name)
        res = run_both(cases)
        bad = []
        for (c, d), name, (nat, ev) in zip(cases, names, res):
            df = differences(nat, ev)
            if df:
                bad.append(describe(c, d, df))
        if os.environ.get('XT_VERBOSE'):
            print('\n'.join(bad[:40]))
        self.assertEqual(bad[:10], [], '%d block mismatches' % len(bad))

    def test_regression_calls_to_labels_assemble_to_their_targets(self):
        """bug 2026-12-02 (speed round 3): `bl 1f` assembled as `bl .` (the relocation was dropped by objcopy), so the
        block cases with calls recursed until the runaway limit in both runners and compared nothing"""
        self.assertEqual(assemble('A', 'bl 1f\nnop\n1: nop')[:4], bytes.fromhex('000000eb'))          # bl +8
        self.assertEqual(assemble('T', 'bl 1f\nnop\n1: nop')[:4], bytes.fromhex('00f001f8'))          # bl +6
        self.assertEqual(assemble('A', 'blx 1f\nudf #1\n.thumb\n1: bx lr')[:4], bytes.fromhex('000000fa'))

    def test_svc_in_the_middle(self):
        """svc ends the block after the exec call; evaluator only (natively it would be a Linux syscall)"""
        code = assemble('A', 'add r0, r0, #1\nsvc #0x42\nadd r1, r0, #0')
        rnd = random.Random(3)
        c = fill_state(rnd, 'A', {'flags': set(), 'op': 'X', 'mem.base': 15}, ARM_REGION + 0x1000, code)
        c.regs[0] = 5
        out = subprocess.run([eval_exe()], input=c.pack(), capture_output=True, check=True).stdout
        r = res_dict(RES.unpack(out))
        self.assertEqual(r['kind'], 'SIGILL')
        self.assertEqual(r['pc'], ARM_REGION + 0x1000 + 12)
        self.assertEqual(r['r'][0], (5 + 1) ^ 0x42)   # the test exec call: r0 ^= n
        self.assertEqual(r['r'][1], r['r'][0])


# ------------------------------------------------------------------ coverage, builds, include graph

def lift_all(encs):
    inp = ''.join('%s %s\n' % (i, b.hex()) for i, b in encs)
    out = subprocess.run([eval_exe(), '--lift'], input=inp, capture_output=True, text=True, check=True).stdout
    return [ln.split() for ln in out.splitlines()]


def census_lift_rows():
    if 'rows' not in _state:
        _state['rows'] = lift_all([e for lst in census_pool().values() for e in lst])
    return _state['rows']


def coverage_report():
    rows = census_lift_rows()
    per = collections.defaultdict(collections.Counter)
    for op, st, helper, _ in rows:
        per[op]['helper' if st == 'OK' and helper == '1' else 'lifted' if st == 'OK' else st.lower()] += 1
    return per


@unittest.skipUnless(os.path.exists(census_path()), 'needs the census (insn_census.py --encodings)')
class Coverage(unittest.TestCase):
    def test_every_reached_op_lifts(self):
        per = coverage_report()
        unsup = {op: c for op, c in per.items() if c['unsupported'] or c['bad'] or c['need_more']}
        tot = collections.Counter()
        for c in per.values():
            tot.update(c)
        checked = _state.get('census_checked', collections.Counter())
        lines = ['# xlat coverage of the reached encodings (%s): op, lifted inline, via helper, unsupported, '
                 'differential cases run against qemu-arm in this test run' % os.path.basename(census_path()),
                 'TOTAL %d ops: lifted %d helper %d unsupported %d; ops checked %d' %
                 (len(per), tot['lifted'], tot['helper'], tot['unsupported'], len(set(checked) & set(per)))]
        for op in sorted(per):
            c = per[op]
            lines.append('%-14s %8d %6d %4d %6d' % (op, c['lifted'], c['helper'], c['unsupported'], checked[op]))
        lines.append('reached, not checked: %s' % ' '.join(sorted(set(per) - set(checked))) if checked else
                     '(run with CensusDifferential for the checked column)')
        out = os.path.join(ROOT, 'build', 'hosted', 'arm64', 'xlat-coverage-%s.txt' %
                           (os.environ.get('SYBORG_DEVICE') or 'nokia-808-rm807'))
        with open(out, 'w') as fh:
            fh.write('\n'.join(lines) + '\n')
        if os.environ.get('XT_REPORT'):
            print('\n' + '\n'.join(lines[:2] + lines[-1:]) + '\n(written to %s)' % out)
        # the two VFP-D32 helpers of drtaeabi.dll are UNDEFINED VFPV3 (decode README): XI_FAULT, i.e. lifted
        self.assertEqual(unsup, {})


class Build(unittest.TestCase):
    def test_host_freestanding(self):
        for f in MODULE_SRC:
            subprocess.run(['cc'] + CFLAGS + INC + ['-c', f, '-o', os.path.join(_tmp, 'h.o')], check=True)

    @unittest.skipUnless(A64CC, 'no aarch64 cross compiler')
    def test_aarch64_lp64(self):
        for f in MODULE_SRC:
            subprocess.run([A64CC] + CFLAGS + INC + ['-c', f, '-o', os.path.join(_tmp, 'a.o')], check=True)

    def test_include_graph(self):
        """plan 5.8: ir includes only decode's public header (+ its own); eval: ir, guest.h, helpers; helpers: none"""
        allowed = {
            IR: {'<stdint.h>', '<stddef.h>', '"xi.h"', '"xd.h"'},
            EV: {'<stdint.h>', '"xe.h"', '"xi.h"', '"guest.h"', '"xh.h"'},
            HL: {'<stdint.h>', '"xh.h"'},
        }
        for d, ok in allowed.items():
            for n in os.listdir(d):
                if n.endswith(('.c', '.h')):
                    with open(os.path.join(d, n)) as fh:
                        for inc in re.findall(r'#\s*include\s*([<"][^>"]+[>"])', fh.read()):
                            self.assertIn(inc, ok, '%s/%s' % (os.path.basename(d), n))


VFP_CORNERS = [
    # (name, asm, fpscr, {s/d register: bits}) - regression cases for the VFP gaps closed on 2026-12-01
    ('fz-tiny-before-rounding', 'vmul.f32 s2, s0, s1', 1 << 24, {'s0': 0x3f7fffff, 's1': 0x00800000}),
    ('fz-tiny-negative-signed-zero', 'vmul.f32 s2, s0, s1', 1 << 24, {'s0': 0xbf7fffff, 's1': 0x00800000}),
    ('no-fz-tiny-before-rounding-ufc', 'vmul.f32 s2, s0, s1', 0, {'s0': 0x3f7fffff, 's1': 0x00800000}),
    ('fz-denormal-input-idc', 'vadd.f32 s2, s0, s1', 1 << 24, {'s0': 0x00000001, 's1': 0x3f800000}),
    ('rn-inexact-add', 'vadd.f32 s2, s0, s1', 0 << 22, {'s0': 0x3f800000, 's1': 0x33800001}),
    ('rp-inexact-add', 'vadd.f32 s2, s0, s1', 1 << 22, {'s0': 0x3f800000, 's1': 0x33800001}),
    ('rm-inexact-add-neg', 'vadd.f32 s2, s0, s1', 2 << 22, {'s0': 0xbf800000, 's1': 0xb3800001}),
    ('rz-inexact-add', 'vadd.f32 s2, s0, s1', 3 << 22, {'s0': 0x3f800000, 's1': 0x337fffff}),
    ('rm-exact-zero-is-negative', 'vsub.f64 d2, d0, d1', 2 << 22, {'d0': 0x3ff0000000000000, 'd1': 0x3ff0000000000000}),
    ('rz-overflow-max-finite', 'vmul.f64 d2, d0, d1', 3 << 22, {'d0': 0x7fe0000000000000, 'd1': 0x4000000000000000}),
    ('rp-overflow-negative', 'vmul.f32 s2, s0, s1', 1 << 22, {'s0': 0xff000000, 's1': 0x40000000}),
    ('div-by-zero-dzc', 'vdiv.f64 d2, d0, d1', 0, {'d0': 0x3ff0000000000000, 'd1': 0}),
    ('sqrt-rp', 'vsqrt.f64 d2, d0', 1 << 22, {'d0': 0x4000000000000000}),
    ('sqrt-rm-single', 'vsqrt.f32 s2, s0', 2 << 22, {'s0': 0x40000000}),
    ('vcvtr-half-rp', 'vcvtr.s32.f64 s4, d0', 1 << 22, {'d0': 0x4004000000000000}),
    ('vcvtr-half-rm-neg', 'vcvtr.s32.f32 s4, s0', 2 << 22, {'s0': 0xc0200000}),
    ('vcvt-rz-ignores-rmode', 'vcvt.u32.f64 s4, d0', 1 << 22, {'d0': 0x4004000000000000}),
    ('vcvt-overflow-ioc-not-ixc', 'vcvt.s32.f32 s4, s0', 0, {'s0': 0x4f000001}),
    ('uito-inexact-rm', 'vcvt.f32.u32 s4, s0', 2 << 22, {'s0': 0xffffffff}),
    ('d2s-underflow-fz', 'vcvt.f32.f64 s4, d0', 1 << 24, {'d0': 0x3800000000000000}),
    ('vector-len3-singles', 'vadd.f32 s8, s16, s24', 2 << 16, {}),
    ('vector-mixed-scalar-m', 'vmul.f64 d4, d8, d1', 3 << 16, {}),
    ('vector-dest-bank0-scalar', 'vadd.f32 s2, s16, s24', 3 << 16, {}),
]


def corner_case(rnd, asm, fpscr, regs):
    code = assemble('A', asm)
    fake = {'flags': set(), 'op': 'X', 'mem.base': 15, 'form': asm}
    c = fill_state(rnd, 'A', fake, ARM_REGION + 0x1000, code)
    c.fpscr = fpscr
    c.d = [f64bits(1.0 + i) if i < 4 else (f32bits(1.0 + 2 * i) | f32bits(2.0 + 2 * i) << 32) for i in range(16)]
    for k, v in regs.items():
        n = int(k[1:])
        if k[0] == 'd':
            c.d[n] = v
        else:
            old = c.d[n // 2]
            c.d[n // 2] = (old & 0xffffffff) | (v << 32) if n & 1 else (old & ~0xffffffff) | v
    return c, fake


@unittest.skipUnless(HAVE_ORACLE and shutil.which('llvm-mc') and shutil.which('llvm-objcopy'), 'needs llvm-mc')
class VfpCorners(unittest.TestCase):
    """rounding modes, cumulative flags, flush-to-zero (tininess before rounding), short vectors: hand-made cases
    against qemu-arm, no exception allowed"""

    def test_corners_agree(self):
        rnd = random.Random(21)
        cases = [corner_case(rnd, asm, fp, regs) for _, asm, fp, regs in VFP_CORNERS]
        bad = []
        for (name, _, _, _), (c, d), (nat, ev) in zip(VFP_CORNERS, cases, run_both(cases)):
            df = differences(nat, ev)
            if df:
                bad.append(name + ': ' + describe(c, d, df))
        self.assertEqual(bad, [])

    def test_fz_flushes_a_result_that_rounds_up_to_the_smallest_normal(self):
        """[verified against qemu-arm] tininess is judged before rounding: (1 - 2^-24) * 2^-126 -> +0, UFC"""
        rnd = random.Random(1)
        c, d = corner_case(rnd, 'vmul.f32 s2, s0, s1', 1 << 24, {'s0': 0x3f7fffff, 's1': 0x00800000})
        (nat, ev), = run_both([(c, d)])
        self.assertEqual(res_dict(ev)['d'][1] & 0xffffffff, 0)
        self.assertEqual(res_dict(ev)['fpscr'] & 0x9f, 0x08)
        self.assertEqual(differences(nat, ev), [])

    def test_vector_stride2_per_arm_arm(self):
        """STRIDE 0b11 = step 2 (ARM DDI 0100I C5.1), evaluator only (qemu-arm steps by 4: an exception class)"""
        rnd = random.Random(2)
        c, d = corner_case(rnd, 'vadd.f32 s8, s16, s24', (2 << 16) | (3 << 20), {})
        out = subprocess.run([eval_exe()], input=c.pack(), capture_output=True, check=True).stdout
        r = res_dict(RES.unpack(out))
        sreg = lambda dl, n: (dl[n // 2] >> (32 * (n & 1))) & 0xffffffff
        for k in range(3):    # s8, s10, s12 = s16 + s24, s18 + s26, s20 + s28 (exact small values)
            want = struct.unpack('<f', struct.pack('<I', sreg(c.d, 16 + 2 * k)))[0] + \
                struct.unpack('<f', struct.pack('<I', sreg(c.d, 24 + 2 * k)))[0]
            self.assertEqual(sreg(r['d'], 8 + 2 * k), f32bits(want))
        for n in (9, 11, 13):
            self.assertEqual(sreg(r['d'], n), sreg(c.d, n))


class Unit(unittest.TestCase):
    """small direct checks of the IR core through xt_eval --lift"""

    def test_lift_status(self):
        rows = lift_all([('A', bytes.fromhex('0100a0e3')),       # mov r0, #1
                         ('A', bytes.fromhex('420000ef')),       # svc #0x42
                         ('A', bytes.fromhex('f000f0e7')),       # udf
                         ('A', bytes.fromhex('10ff2fe1')),       # bx r0
                         ('A', bytes.fromhex('110f14e6')),       # sadd16 r0, r4, r1
                         ('T', bytes.fromhex('00f000f8')),       # bl pair
                         ('A', bytes.fromhex('049093e7'))])      # ldr r9, [r3, r4]
        self.assertEqual([r[1] for r in rows], ['OK'] * 7)
        self.assertEqual(rows[4][2], '1')     # through a helper

    def test_regression_register_offset_load_verifies(self):
        """bug: xi_verify counted one source for XI_LOAD, so every register-offset load was a BAD block"""
        rows = lift_all([('A', bytes.fromhex('049093e7')), ('A', bytes.fromhex('0251b0e7')),
                         ('T', bytes.fromhex('8858'))])        # ldr r9,[r3,r4]; ldr r5,[r0,r2,lsl #2]!; ldr r0,[r1,r2]
        self.assertEqual([r[1] for r in rows], ['OK'] * 3)

    def test_regression_literal_writeback_lifts(self):
        """bug: ldrsh r14, [pc, #0x1e]! (UNPREDICTABLE writeback to pc, reached once on the 808) set slot 15: BAD"""
        self.assertEqual(lift_all([('A', bytes.fromhex('fee1ffe1'))])[0][1], 'OK')

    def test_regression_vldm_past_register_file_unsupported(self):
        """bug (found by tools/xlat/fuzz/xfuzz.py, 2026-12-03): a VLDM/VSTM list running past s63/d31 (UNPREDICTABLE,
        d+regs > 32) lifted into SETS/SET slots beyond the register file: xi_verify said BAD. Now UNSUPPORTED (the block
        ends before it); lists that stay inside the 64 S slots still lift"""
        def w(x):
            return ('A', x.to_bytes(4, 'little'))
        rows = lift_all([w(0xEC90AA3C),     # vldmia r0, {s20 + 60 regs}  (past s63)
                         w(0xEC80AA3C),     # vstmia r0, {s20 + 60 regs}
                         w(0xEC9FAA3C),     # the same, literal (pc base), as the fuzzer found it
                         w(0xEC90FBFE),     # vldmia r0, {d15 + 127 regs}
                         w(0xEC90AA14),     # vldmia r0, {s20 + 20 regs}: s20-s39, inside the slots
                         w(0xEC90FB22)])    # vldmia r0, {d15 + 17 regs}: d15-d31, inside the slots
        self.assertEqual([r[1] for r in rows], ['UNSUPPORTED'] * 4 + ['OK'] * 2)

    def test_regression_ldm_stm_pc_writeback_lifts(self):
        """bug (found by tools/xlat/fuzz/xfuzz.py, 2026-12-03): LDM/STM with base pc and writeback (UNPREDICTABLE) set
        slot 15 with the written-back base: xi_verify said BAD (on the phone a kernel fault). Now a jump to it, as the
        single transfer's pc writeback (test_regression_literal_writeback_lifts)"""
        rows = lift_all([('A', bytes.fromhex('0300bfe8')),     # ldmia pc!, {r0, r1}
                         ('A', bytes.fromhex('01803fe9')),     # ldmdb pc!, {r0, pc}
                         ('A', bytes.fromhex('0100afe8'))])    # stmia pc!, {r0}
        self.assertEqual([r[1] for r in rows], ['OK'] * 3)

    def test_regression_vfp_transfer_to_pc_unsupported(self):
        """bug (found by tools/xlat/fuzz/xfuzz.py, 2026-12-03): VMOV r10, pc, d14 (UNPREDICTABLE, rn = pc) set slot 15:
        xi_verify said BAD, and inside a trace the whole block failed. Now any GET/SET of a slot outside the register
        file is UNSUPPORTED (the block ends before the instruction)"""
        rows = lift_all([('A', bytes.fromhex('1eab5f6c')),     # vmovvs r10, pc, d14
                         ('A', bytes.fromhex('10fa1eee'))])    # vmov pc, s28
        self.assertEqual([r[1] for r in rows], ['UNSUPPORTED'] * 2)

    def test_sqrt_helper_exact(self):
        """xh_sqrt64 is exactly rounded: compare with Python's correctly rounded math.sqrt on many doubles"""
        import math
        src = os.path.join(_tmp, 'sq.c')
        with open(src, 'w') as fh:
            fh.write('#include <stdio.h>\n#include "xh.h"\nint main(void){unsigned long long x;'
                     'while(scanf("%llx",&x)==1)printf("%016llx\\n",(unsigned long long)xh_sqrt64(x));return 0;}\n')
        exe = os.path.join(_tmp, 'sq')
        subprocess.run(['cc', '-std=c11', '-I', HL, '-o', exe, src, os.path.join(HL, 'xh_vfp.c')], check=True)
        rnd = random.Random(5)
        xs = [rnd.getrandbits(63) for _ in range(3000)] + [1, 2, 0x000fffffffffffff, 0x0010000000000000,
                                                            0x7fefffffffffffff, f64bits(2.0), f64bits(1e-310)]
        out = subprocess.run([exe], input=''.join('%x\n' % x for x in xs), capture_output=True, text=True,
                             check=True).stdout.split()
        for x, y in zip(xs, out):
            v = struct.unpack('<d', struct.pack('<Q', x))[0]
            if v != v or v == float('inf'):
                continue
            self.assertEqual(int(y, 16), f64bits(math.sqrt(v)), hex(x))


if __name__ == '__main__':
    unittest.main()

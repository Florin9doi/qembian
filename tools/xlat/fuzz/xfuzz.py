#!/usr/bin/env python3
"""xfuzz: differential fuzzing of the hosted-arm64 translator (src/hosted/xlat). Original work for qembian.

Every generated case runs through several implementations of the same ARM semantics, and they must agree:
  oracle   real ARM execution: xt_oracle under qemu-arm -cpu arm1176 (the 808's CPU)
  eval     decode -> lift -> the IR evaluator, built for the PC (xt_eval) and for arm64 (inside xj_harness)
  jit      decode -> lift -> the arm64 back end -> run (xj_harness under qemu-aarch64), with a random option set
Comparisons: jit vs eval (strict: every register, flag, FPSCR bit, memory byte, fault, reservation), eval on the PC vs
eval on arm64 (strict), oracle vs eval (with the sourced exceptions of tests/xlat_insn_test.py: UNPREDICTABLE, qemu-arm
deviations, permitted abort outcomes). Where qemu-arm is no ARM1176 (the FPA it emulates for coprocessors 1/2, HLT
semihosting) cases are compared jit vs eval only (fpa_space, semihosting).
Documentation: docs/hosted-eka2/arm64/fuzzing.md. Triaged findings are logged in docs/hosted-eka2/arm64/fuzz-findings.md: add a row for each one.

Modes insn and block run in xfz.c, one native process per worker: the generator (the rules below, ported), the PC
evaluator in-process, xj_harness --stream and xt_oracle as long-lived runners (a runner that dies is started again, the
results read name the case), the comparisons; Python gets only the candidates (it recomputes the differences, applies the
excuses that need the decoded instructions, shrinks, records). XFUZZ_PYGEN=1: the Python generators instead (slow).

Modes (weights: --modes):
  insn   one instruction per case, the state built for it (bases into the scratch window, branch targets that land)
  block  up to 15 ARM / 24 Thumb instructions per case, random registers biased into the scratch window (stores with
         base pc, pc-reading data ops and state-switching branches become NOPs: block_unsafe)
  atomic xj_harness --preempt-random: random atomics (swp, swpb, ldrex*/add/strex*) on two threads, A stopped at every
         host instruction while B runs its whole atomic; the result must be one of the two serial orders
  rt     the runtime tests' programs (tests/xlat_rt_test.py) under random configurations (code cache size, block
         length, host page shift, hash bits, regions, XR_OPT_* switches, the guest view) against the plain one
  store  persistent units damaged between runs (bit flips, truncation, garbage, duplicated slices, swapped files,
         zeroed ranges): the same results, no crash (no forged records: plan.md 6 "Trust", MUTATIONS)

Inputs: the 808's reached encodings (census, build/hosted/arm64/encodings-<device>.json), the decoder's enumerated forms,
bit-flipped census encodings and random words. Every batch is generated from a seed (run seed, worker, batch number):
a finding records its seed and the case itself, `xfuzz.py replay FINDING.json` runs it again.

Findings are shrunk (instructions dropped or made NOPs, state fields zeroed while the mismatch stays), deduplicated by a
signature (which comparison, option set, the shrunk case's operations, which state differs) and at most --keep examples
per signature are written. The run stops at --max-out bytes written (default 10 GB), at --time, or on SIGINT/SIGTERM,
and writes summary.json / summary.txt.

  python3 tools/xlat/fuzz/xfuzz.py run [--out DIR] [-j N] [--max-out 10G] [--time 8h] [--seed S] [--modes insn=1,block=2]
  python3 tools/xlat/fuzz/xfuzz.py replay FINDING.json      (insn/block findings)
  python3 tools/xlat/fuzz/xfuzz.py recheck DIR               (every signature again on tools built from the sources now)
  python3 tools/xlat/fuzz/xfuzz.py summary DIR
Overnight: run -j 8 --modes insn=3,block=6,atomic=1,rt=0.3,store=0.25 (weights per batch; an rt or store batch costs
many insn/block batches: about an eighth of the time each). tests/xlat_fuzz_test.py covers the machinery.
"""
import argparse
import collections
import glob
import hashlib
import json
import os
import random
import shutil
import signal
import struct
import subprocess
import sys
import time
import traceback

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'xlat'))

import gen_decoder as gd  # noqa: E402
import xlat_insn_test as xt  # noqa: E402
import xlat_a64_emit_test as xj  # noqa: E402
import xlat_rt_test as rt  # noqa: E402
import xlat_unit_test as xu  # noqa: E402

GEN_VERSION = 5         # 5: insn/block cases from xfz.c; bump when the generator changes what a seed produces (a finding names its version)
REGIONS = ((xt.ARM_REGION, xt.REGION_SIZE), (xt.THUMB_REGION, xt.REGION_SIZE), (0x31000000, 0x1000))
SCRATCH_WIN = xt.SCRATCH            # the compared window: 0x31000c00 .. 0x31001000
ARM_NOP, THUMB_NOP = bytes.fromhex('0000a0e1'), bytes.fromhex('c046')     # mov r0, r0 / mov r8, r8
MULTI_OPS = {'LDM', 'STM', 'VLDM', 'VSTM', 'LDRD', 'STRD', 'VLDR', 'VSTR', 'PUSH', 'POP'}
# the emitter option sets a JIT run picks from (tests/xlat_a64_emit_test.py: every switch, traces, call traces, csel,
# the svc fast path with and without epoch moves, without the guest view)
OPTS_SETS = [0x0, 0x1ff, 0x17f, 0x200, 0x1ff | 0x200, 0x17f | 0x200, 0x1000, 0x1200, 0x1ff | 0x1a00, 0x17f | 0x1a00,
             0x2000, 0x2200, 0x1ff | 0x3a00, 0x17f | 0x3a00, 0x804, 0x805, 0x1ff | 0x800, 0x1ff | 0xa00,
             1, 2, 4, 8, 0x10, 0x20, 0x40, 0x80, 0x100]


# [inferred] the FPSCR bits qemu's ARM1176 keeps on a VMSR (N Z C V, DN FZ RMode Stride Len, the trap enables and
# cumulative flags it models); our evaluator keeps the written word, so only these bits are compared after a VMSR of a
# computed value (single-instruction cases write valid values, tests/xlat_insn_test.py rnd_fpscr)
FPSCR_KEPT = 0xf7f7009f


def in_code(a):
    return any(b <= a < b + xt.REGION_SIZE for b in (xt.ARM_REGION, xt.THUMB_REGION))


def in_regions(a):
    return any(b <= a < b + n for b, n in REGIONS)


def parse_size(s):
    s = str(s).strip().upper()
    mul = {'K': 1 << 10, 'M': 1 << 20, 'G': 1 << 30, 'T': 1 << 40}
    if s and s[-1] in mul:
        return int(float(s[:-1]) * mul[s[-1]])
    return int(s)


def parse_time(s):
    if not s:
        return 0
    s = str(s).strip().lower()
    mul = {'s': 1, 'm': 60, 'h': 3600, 'd': 86400}
    if s[-1] in mul:
        return float(s[:-1]) * mul[s[-1]]
    return float(s)


# ------------------------------------------------------------------ tools (built once per run, shared by workers)

def build_tools(bindir):
    """the PC evaluator, the ARM oracle, the decoder dump and the arm64 harness, copied into bindir"""
    os.makedirs(bindir, exist_ok=True)
    out = {}
    for name, fn in (('eval', xt.eval_exe), ('oracle', xt.oracle_exe), ('dump', xt.dump_exe), ('xj', xj.harness),
                     ('xr', rt.harness)):
        dst = os.path.join(bindir, name)
        shutil.copy2(fn(), dst)
        out[name] = dst
    out['xfz'] = build_xfz(bindir)
    return out


XFZ_SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'xfz.c')


def build_xfz(bindir):
    """the native core (modes insn and block): generator, evaluator, runners, comparisons"""
    exe = os.path.join(bindir, 'xfz')
    subprocess.run(['cc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror'] + xt.INC + ['-o', exe, XFZ_SRC] +
                   xt.MODULE_SRC + ['-lm'], check=True)
    return exe


def write_pools(path, pools):
    """the encoding pools for xfz.c: "XFP1", then per ISA (ARM, Thumb): classes (count, encodings), enumerated"""
    out = [struct.pack('<I', 0x31504658)]
    for isa in ('A', 'T'):
        out.append(struct.pack('<I', len(pools.census[isa])))
        for cls in pools.census[isa]:
            out.append(struct.pack('<I', len(cls)))
            for _, b in cls:
                out.append(bytes([len(b)]) + b)
        out.append(struct.pack('<I', len(pools.enum[isa])))
        for b in pools.enum[isa]:
            out.append(bytes([len(b)]) + b)
    tmp = path + '.tmp'
    with open(tmp, 'wb') as fh:
        fh.write(b''.join(out))
    os.replace(tmp, path)


def use_tools(tools):
    xt._state['eval'] = tools['eval']
    xt._state['oracle'] = tools['oracle']
    xt._state['dump'] = tools['dump']
    xj._state['exe'] = tools['xj']
    if 'xr' in tools:
        rt._state['exe'] = tools['xr']


# ------------------------------------------------------------------ runners (raise RunError on a crash or hang)

def err_text(b):
    """a runner's stderr for a record: the start (qemu says why it aborted there; its register and map dump follows)
    and the end. Was the end only: qemu's own aborts were not recognised (crash_record)"""
    t = b.decode(errors='replace')
    return t if len(t) <= 800 else t[:400] + '\n...\n' + t[-400:]


class RunError(Exception):
    def __init__(self, who, code, tail):
        Exception.__init__(self, '%s exit %s: %s' % (who, code, tail))
        self.who, self.code, self.tail = who, code, tail


CHILD_CPU = 300          # seconds of CPU a runner may use even when its worker is gone (a runaway case)


def _die_with_parent():
    import ctypes
    ctypes.CDLL(None, use_errno=True).prctl(1, signal.SIGKILL, 0, 0, 0)       # PR_SET_PDEATHSIG


def _child_guard():
    """in each runner: die with the worker (a stopped worker left qemu-arm spinning for hours) and never use more
    than CHILD_CPU seconds of CPU"""
    import resource
    _die_with_parent()
    resource.setrlimit(resource.RLIMIT_CPU, (CHILD_CPU, CHILD_CPU))


def run_child(args, **kw):
    return subprocess.run(args, preexec_fn=_child_guard, **kw)


TIMEOUT = 120           # a batch of 200 cases takes well under a second; a translator-side hang is a finding
ORACLE_TIMEOUT = 60     # qemu-arm running a case that hangs it (its environment, not the translator): counted, skipped


def run_eval_pc(cases):
    raw = b''.join(c.pack() for c in cases)
    try:
        p = run_child([xt._state['eval']], input=raw, capture_output=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        raise RunError('eval', 'timeout', '')
    if p.returncode != 0 or len(p.stdout) != len(cases) * xt.RES.size:
        raise RunError('eval', p.returncode, err_text(p.stderr))
    return [xt.RES.unpack_from(p.stdout, i * xt.RES.size) for i in range(len(cases))]


ORACLE_SEQ = 23        # xt_result.pad: the oracle writes its result sequence number there (xt_oracle.c g_seq)


def run_oracle(cases):
    raw = b''.join(c.pack() for c in cases)
    try:
        p = run_child([xt.QEMU, '-cpu', 'arm1176', xt._state['oracle']], input=raw, capture_output=True,
                           timeout=ORACLE_TIMEOUT)
    except subprocess.TimeoutExpired:
        raise RunError('oracle', 'timeout', '')
    if p.returncode != 0 or len(p.stdout) != len(cases) * xt.RES.size:
        raise RunError('oracle', p.returncode, err_text(p.stderr))
    res = [xt.RES.unpack_from(p.stdout, i * xt.RES.size) for i in range(len(cases))]
    for i, r in enumerate(res):         # each result is the oracle's next one (pad = its sequence number)
        if r[0] != 0x31525458 or r[ORACLE_SEQ] != i:
            raise RunError('oracle', 'desync', 'result %d' % i)
    return res


def run_jit(cases, opts, bump):
    """[(eval res, jit res, eval extra, jit extra)] from xj_harness"""
    raw = b''.join(c.pack() for c in cases)
    env = dict(os.environ, XJ_OPTS='%x' % opts)
    env.pop('XJ_EPOCH_BUMP', None)
    if bump:
        env['XJ_EPOCH_BUMP'] = '1'
    try:
        p = run_child([xj.QEMU64, xj._state['exe']], input=raw, capture_output=True, timeout=TIMEOUT, env=env)
    except subprocess.TimeoutExpired:
        raise RunError('jit', 'timeout', '')
    rec = 2 * xt.RES.size + 2 * xj.EXTRA.size
    if p.returncode != 0 or len(p.stdout) != len(cases) * rec:
        raise RunError('jit', p.returncode, err_text(p.stderr))
    out = []
    for i in range(len(cases)):
        o = i * rec
        out.append((xt.RES.unpack_from(p.stdout, o), xt.RES.unpack_from(p.stdout, o + xt.RES.size),
                    xj.EXTRA.unpack_from(p.stdout, o + 2 * xt.RES.size),
                    xj.EXTRA.unpack_from(p.stdout, o + 2 * xt.RES.size + xj.EXTRA.size)))
    return out


# ------------------------------------------------------------------ comparisons

def strict_res(a, b):
    """every field of two xt_result records (eval on the PC vs eval on arm64)"""
    da, db = xt.res_dict(a), xt.res_dict(b)
    diffs = []
    for k in ('kind', 'pc', 'cpsr', 'fault', 'fpscr', 'tpidrurw', 'tpidruro'):
        if da[k] != db[k]:
            diffs.append((k, da[k], db[k]))
    for i in range(15):
        if da['r'][i] != db['r'][i]:
            diffs.append(('r%d' % i, da['r'][i], db['r'][i]))
    for i in range(16):
        if da['d'][i] != db['d'][i]:
            diffs.append(('d%d' % i, da['d'][i], db['d'][i]))
    if da['mem'] != db['mem']:
        off = next(i for i in range(len(da['mem'])) if da['mem'][i] != db['mem'][i])
        diffs.append(('mem+%#x' % off, da['mem'][off:off + 8].hex(), db['mem'][off:off + 8].hex()))
    return diffs


def runaway(*res):
    return any(xt.res_dict(r)['kind'] == 'RUNAWAY' for r in res)


def in_scratch(a):
    return 0x31000000 <= a < 0x31001000


def jit_diffs(r, case=None):
    """jit vs eval; None when not comparable: a run that hit the block limit (traces count blocks differently), or both
    ended in the scratch page (data run as code that the case's own stores change: without an IMB the old or the new
    code may run, the JIT's self-checks see new code where the evaluator's lifted block is stale), or a side ran a
    block from the scratch page (xj_extra data_blocks) and the case wrote the scratch memory (case given): a trace
    lifted the data's old words before an STM/STRD over them, the evaluator's next block read the new ones
    (jit-751c80d7f3ea, jit-79a78ff6e24d, night2) [inferred: a write below the compared 1 KiB is not seen]"""
    ev, jt, xe, xjx = r
    if runaway(ev, jt):
        return None
    de, dj = xt.res_dict(ev), xt.res_dict(jt)
    if in_scratch(de['pc']) and in_scratch(dj['pc']):
        return None
    if (case is not None and (xe[9] or xjx[9]) and
            (de['mem'] != case.mem or dj['mem'] != case.mem)):
        return None
    return xj.strict_differences(ev, jt, xe, xjx)


def host_mapping_diff(a, b):
    """PC eval vs arm64 eval: a side faulted outside the case memory (what is mapped there, and so where a run stops,
    is the harness process's: qemu-aarch64's own pages, the x86 process's layout)"""
    da, db = xt.res_dict(a), xt.res_dict(b)
    fa = da['kind'] in ('SIGSEGV', 'SIGBUS') and not in_regions(da['fault'])
    fb = db['kind'] in ('SIGSEGV', 'SIGBUS') and not in_regions(db['fault'])
    return fa or fb


def left_regions(res):
    """the run ended on an access (or a jump) outside the case's memory: the oracle's process has other mappings there
    (its image, its stack, qemu's own pages), so a mismatch says nothing about the translator"""
    d = xt.res_dict(res)
    return d['kind'] in ('SIGSEGV', 'SIGBUS') and not in_regions(d['fault'])


def in_block(case, a):
    return case.code_addr <= a < case.code_addr + len(case.code)


def exclusive_size_mismatch(decs, ex_sizes):
    """a STREX* whose size differs from the nearest LDREX* before it in the block (program order; a whole-block size
    set missed LDREXD, STREXB, LDREXB: night3 oracle-8b5dd2359f4f)"""
    last = None
    for d in decs:
        if d['op'].startswith('LDREX'):
            last = ex_sizes[d['op']]
        elif d['op'].startswith('STREX') and last is not None and ex_sizes[d['op']] != last:
            return True
    return False


def block_excuse(decs, case, diffs, nat, ev, block=False):
    """a permitted oracle/eval difference for a case of one or more instructions (the sourced single-instruction
    exceptions of tests/xlat_insn_test.py, applied to every instruction of the case); None = a real mismatch"""
    if runaway(nat, ev):
        return 'runaway'
    if block and not (in_block(case, xt.res_dict(nat)['pc']) and in_block(case, xt.res_dict(ev)['pc'])):
        # a block's branch left its code: it runs the regions' filler, read in either state (Thumb 0xdede as ARM is a
        # conditional cp14 MRC: qemu tests the condition first, known_exception), or the harnesses' fetch rules
        # differ. Branch targets are checked by the insn mode (landings, against qemu) and jit vs eval (exact)
        return 'left the block\'s code (filler run in either state)'
    if left_regions(ev) or left_regions(nat):
        return 'outside the case memory (oracle process mappings)'
    if in_scratch(xt.res_dict(nat)['pc']) and in_scratch(xt.res_dict(ev)['pc']):
        # [inferred] both ran the scratch page's data as code (a computed branch there): the data holds encodings the
        # two models read differently on purpose (conditional UNDEFINED, FPA space: known_exception, fpa_space); the
        # branch that got there is compared (both arrived), jit vs eval excuses the same (jit_diffs)
        return 'both ran data in the scratch page as code'
    if len(decs) > 1 and any(not in_code(xt.res_dict(r)['pc']) for r in (nat, ev)):
        return 'ran outside the code regions (a computed branch into data)'
    if (block and [k for k, _, _ in diffs] == ['fpscr'] and any(d['op'] == 'VMSR' for d in decs) and
            not (diffs[0][1] ^ diffs[0][2]) & FPSCR_KEPT):
        # block mode, a lone VMSR included (vmsr fpscr, sp: night5 oracle-30fd23393570, 0xf60 dropped by qemu);
        # insn mode writes valid FPSCR values (rnd_fpscr) and stays compared
        return 'FPSCR reserved bits written by a VMSR of a computed value'
    if any(stores_own_code(d, case) for d in decs):
        # [inferred] a pc-relative store over the case's own code or its trap word (str r5, [pc, #-4]: night4
        # oracle-681c0f58c024): without an IMB the old or the new word may run (qemu runs the new one, our lifted
        # block the old one); block mode leaves such stores out (block_unsafe)
        return 'pc-relative store into its own instruction stream (no IMB)'
    for d in decs:
        k = xt.known_exception(d, case, diffs)
        if k:
            return k
        if d['op'] in xt.VEC_OPS and len(decs) > 1:
            return 'VFP op in a block (an earlier VMSR may have set vector LEN/STRIDE)'
        if d['op'] in ('VMSR',) and len(decs) > 1:
            return 'VMSR in a block (vector mode for later VFP ops)'
        if 'SBO_IGNORED' in d['flags']:
            return 'should-be bits in a block'
        if d['op'] in ('UNDEFINED', 'UDF'):
            return 'UNDEFINED encoding in a block (qemu tests the condition first)'
    pa, pb = xt.res_dict(nat)['pc'], xt.res_dict(ev)['pc']
    if any(d['op'] in ('BL_SUFFIX', 'BLX_SUFFIX') for d in decs) and pa != pb:
        # [inferred] a lone BL/BLX suffix runs with an odd LR (a real pair's prefix leaves LR even; a BL pair before
        # it leaves next | 1): qemu-arm interworks on that bit (to ARM state: night7 oracle-9b9b3bafe119, SIGBUS 4
        # bytes away), the ARM ARM's PC = LR + offset stays in Thumb. Any pc difference, not only 2 bytes
        return 'lone BL suffix run with an odd LR'
    ex_sizes = {'LDREX': 4, 'LDREXB': 1, 'LDREXH': 2, 'LDREXD': 8, 'STREX': 4, 'STREXB': 1, 'STREXH': 2, 'STREXD': 8}
    if exclusive_size_mismatch(decs, ex_sizes):
        # [inferred] ARM DDI 0406 A3.4.5: a store-exclusive of another size than the load-exclusive before it is
        # IMPLEMENTATION DEFINED (may succeed or not); qemu-arm fails it (its monitor keeps the size), our model
        # [verified night3 oracle-8b5dd2359f4f] lets an LDREXD's reservation pass an STREXB at the same address
        return 'exclusive store of another size than the load (IMPLEMENTATION DEFINED)'
    if len(decs) == 1 and xt.loaded_before_abort(decs[0], nat, diffs):
        return 'aborted multiple transfer (A2.6: UNKNOWN registers/memory)'
    if len(decs) > 1 and xt.res_dict(nat)['kind'] == 'SIGSEGV' and any(d['op'] in MULTI_OPS for d in decs):
        return 'aborted multiple transfer in a block'
    return None


# ------------------------------------------------------------------ the generator

class Pools:
    """encoding sources, loaded once per worker"""

    def __init__(self):
        cen = xt.census_pool()
        self.census = {'A': [], 'T': []}
        for cls, lst in sorted(cen.items()):
            if lst:
                self.census[lst[0][0]].append(lst)
        res, _ = gd.enumerate_all(gd.parse())
        self.enum = {'A': [], 'T': []}
        for e in res:
            if e['opts'] == 0:
                self.enum[e['isa']].append(bytes.fromhex(e['bytes']))

    def pick(self, rnd, isa):
        """one encoding (bytes) for isa 'A' or 'T'"""
        c = rnd.random()
        if c < 0.45 and self.census[isa]:
            cls = rnd.choice(self.census[isa])          # a class uniformly: rare classes as often as common ones
            return rnd.choice(cls)[1]
        if c < 0.75 and self.enum[isa]:
            return rnd.choice(self.enum[isa])
        if c < 0.88 and self.census[isa]:               # a census encoding with 1-3 bits flipped
            b = bytearray(rnd.choice(rnd.choice(self.census[isa]))[1])
            for _ in range(rnd.randint(1, 3)):
                bit = rnd.randrange(8 * len(b))
                b[bit // 8] ^= 1 << (bit % 8)
            return thumb_fix(rnd, bytes(b)) if isa == 'T' else bytes(b)
        if isa == 'A':                                  # a random word, mostly always-executed
            w = rnd.getrandbits(32)
            if rnd.random() < 0.7:
                w = (w & 0x0fffffff) | 0xe0000000
            return w.to_bytes(4, 'little')
        return thumb_fix(rnd, rnd.getrandbits(16).to_bytes(2, 'little'))


def thumb_fix(rnd, b):
    """a Thumb item is whole: a 32-bit prefix gets its second halfword, a lone halfword stays 2 bytes"""
    first = b[0] | b[1] << 8
    if first >> 11 in (0x1d, 0x1e, 0x1f):
        if len(b) >= 4:
            return b[:4]
        return b[:2] + rnd.getrandbits(16).to_bytes(2, 'little')
    return b[:2]


def fpa_space(d):
    """qemu-arm's linux-user emulates the FPA (as Linux's NWFPE) for a trapping ARM word in coprocessor space with
    coprocessor 1 or 2 (qemu-11.1.3 linux-user/arm/cpu_loop.c emulate_arm_fpa11, nwfpe/fpa11.c EmulateAll), with state
    kept per process: the ARM1176 has no FPA, so the oracle is no reference there, and one case's FPA load changed
    whether a later case's FPA instruction trapped (found by xfz.c, 2026-12-03)"""
    cp = (d['raw'] >> 8) & 0xf
    return d['isa'] == 0 and (d['raw'] >> 26) & 3 == 3 and cp in (1, 2) and d['op'] != 'SVC'     # SVC never traps


def semihosting(d):
    """qemu-arm takes HLT #0x3c (Thumb 0xbabc) and HLT #0xf000 (ARM) as semihosting calls and aborts ("Unsupported
    SemiHosting SWI"); the ARM1176 has no HLT (found as oracle crashes, 2026-12-03)"""
    if d['isa'] == 1:
        return d['size'] == 2 and d['raw'] & 0xffff == 0xbabc
    return d['raw'] & 0x0fffffff == 0x010f0070      # cond 0001 0000 imm12=0xf00 0111 imm4=0


def oracle_safe(d, addr, size):
    """may this decoded instruction run natively in the oracle's process (and be compared)? (tests/xlat_insn_test.py
    build_cases' filters, plus what a block can reach)"""
    if d['status'] != 'OK':
        return False
    if fpa_space(d) or semihosting(d):
        return False
    if d['op'] in ('SVC',):
        return False        # a real Linux system call natively
    if d['op'] == 'SETEND' and d['imm']:
        return False        # big-endian data (not modelled; the harness itself would run big-endian)
    if d['op'] == 'MSR' and (d['imm'] & 2 or d['rm'] == 15):
        return False        # the x field holds CPSR.E (any value a block computed); MSR from pc
    if d['form'] == 'thumb.blx_suffix_odd':
        return False
    if d['undef'] == 'PRIVILEGED' and 'cp' not in d['form'] and not d['form'].startswith('arm.vm'):
        return False        # exception returns: qemu-arm aborts
    if 'UNPREDICTABLE' in d['flags'] and 'WRITES_PC' not in d['flags'] and 15 in (d['rd'], d['rdhi'], d['rdlo'],
                                                                                 d['rt2']):
        return False
    if 'BRANCH' in d['flags'] and 'INDIRECT' not in d['flags'] and 0x8000 <= d['target'] < 0x200000:
        return False        # into the oracle's own image
    if d['size'] != size:
        return False
    return True


def stores_own_code(d, case):
    """a store with base pc whose bytes overlap the case's code (its trap word included)"""
    if 'MEM_WRITE' not in d['flags'] or d['mem.base'] != 15:
        return False
    lo, hi = d['mem.addr'], d['mem.addr'] + max(d['mem.size'], 4) * max(d['mem.count'], 1)
    return lo < case.code_addr + len(case.code) and hi > case.code_addr


def block_unsafe(d):
    """an instruction a block leaves out (a NOP; the insn mode covers it): a store with base pc or a data instruction
    reading pc (ADR: a code address a later store may use) writes the block's own code (no IMB: old or new code may
    run, the JIT's self-checks and the evaluator differ); a branch to a fixed or pc-relative target in the other state
    (BX pc, BLX imm) runs the block's bytes or the filler read in the other state"""
    fl = d['flags']
    if 'MEM_WRITE' in fl and d['mem.base'] == 15:
        return True
    if 'READS_PC' in fl and 'BRANCH' not in fl and 'MEM_READ' not in fl:
        return True
    if d['op'] in ('BLX_IMM', 'BLX_SUFFIX') or d['form'] in ('thumb.blx_suffix', 'thumb32.blx'):
        return True
    if d['op'] in ('BX', 'BLX_REG', 'BXJ') and d['rm'] == 15:
        return True
    return False


def bias_state(rnd, case, nregs=13):
    """registers into the scratch window (loads/stores land in compared memory), sp near its top, some at the page end"""
    for r in range(nregs):
        c = rnd.random()
        if c < 0.35:
            case.regs[r] = SCRATCH_WIN + 4 * rnd.randrange(0, 256)
        elif c < 0.42:
            case.regs[r] = SCRATCH_WIN + rnd.randrange(0, 1024)
        elif c < 0.45:
            case.regs[r] = 0x31001000 - rnd.choice([4, 8, 12, 16, 2, 1])
    if rnd.random() < 0.8:
        case.regs[13] = SCRATCH_WIN + 0x300 + 8 * rnd.randrange(0, 16)


def seed_operands(rnd, case, decs):
    """the operands build_cases gives a lone instruction, for the first instruction of the block that reads them: an
    indirect branch's register is a landing address (else it jumps into the scratch page and runs data), a VMSR
    source a valid FPSCR (reserved bits are kept differently by qemu and us)"""
    done = set()
    for d in decs:
        r = None
        if d['op'] in ('BX', 'BLX_REG', 'BXJ') and d['rm'] not in (13, 15):
            r, v = d['rm'], xt.landing(rnd, rnd.random() < 0.5)
        elif d['op'] == 'VMSR' and d['rd'] not in (13, 15):
            r, v = d['rd'], xt.rnd_fpscr(rnd)
        if r is not None and r not in done:
            case.regs[r] = v
            done.add(r)


class Item:
    """one generated case: the record, the decoded instructions (for exceptions and signatures), whether the oracle
    may run it"""
    __slots__ = ('case', 'decs', 'oracle', 'mode')

    def __init__(self, case, decs, oracle, mode):
        self.case, self.decs, self.oracle, self.mode = case, decs, oracle, mode


def gen_insn(pools, rnd, n):
    """mode insn: tests/xlat_insn_test.py's single-instruction cases over the mixed pools"""
    encs = []
    for _ in range(n):
        isa = 'A' if rnd.random() < 0.55 else 'T'
        encs.append((isa, pools.pick(rnd, isa)))
    built = xt.build_cases(encs, 1, rnd.getrandbits(32))
    return [Item(c, [d], not fpa_space(d) and not semihosting(d), 'insn') for c, d in built]


def gen_block(pools, rnd, n):
    """mode block: sequences of instructions at their real addresses"""
    plans = []
    items = []
    for _ in range(n):
        isa = 'A' if rnd.random() < 0.5 else 'T'
        limit = 60
        k = rnd.randint(2, 15 if isa == 'A' else 24)
        code = []
        size = 0
        while len(code) < k:
            b = pools.pick(rnd, isa)
            if size + len(b) > limit:
                break
            code.append(b)
            size += len(b)
        region = xt.THUMB_REGION if isa == 'T' else xt.ARM_REGION
        base = region + 0x1000 + 4 * rnd.randrange(0, 0x300) + (2 * rnd.randrange(2) if isa == 'T' else 0)
        plans.append((isa, base, code))
        a = base
        for b in code:
            items.append((isa, b, a))
            a += len(b)
    decs = xt.decode(items) if items else []
    out = []
    k = 0
    for isa, base, code in plans:
        cd = decs[k:k + len(code)]
        k += len(code)
        nop = ARM_NOP if isa == 'A' else THUMB_NOP
        final, kept, safe, has_svc = [], [], True, False
        for b, d in zip(code, cd):
            if d['status'] == 'OK' and d['op'] == 'SVC':
                has_svc = True
            if (not oracle_safe(d, 0, len(b)) and not (d['status'] == 'OK' and d['op'] == 'SVC')) or block_unsafe(d):
                # not runnable natively: a NOP of the same size (Thumb 32-bit: two NOPs), addresses unchanged
                final.append(nop * (len(b) // len(nop)))
                continue
            final.append(b)
            kept.append(d)
        if not kept:
            continue
        codeb = b''.join(final)
        fake = {'flags': set(), 'op': 'BLOCK', 'mem.base': 15, 'form': 'block'}
        c = xt.fill_state(rnd, isa, fake, base, codeb)
        bias_state(rnd, c)
        seed_operands(rnd, c, kept)
        out.append(Item(c, kept, safe and not has_svc, 'block'))
    return out


GENERATORS = {'insn': gen_insn, 'block': gen_block}
MODES = set(GENERATORS) | {'rt', 'store', 'atomic', 'canary'}     # canary: tests only (a finding every batch)


# ------------------------------------------------------------------ mode rt: the runtime under random configurations

# the runtime test's programs (tests/xlat_rt_test.py) with the keys they need; each runs under a random configuration
# (cache size, block length, host page shift, hash bits, regions, XR_OPT_* switches, the guest view) and must print
# what it prints under the plain one: the same `out` values, the same final registers, an exit
RT_PROGS = {'BASIC': {}, 'SMC': {}, 'IMB': {}, 'DROPSTORM': {}, 'VOLATILE': {'vol': 4}, 'SAMEPAGE': {'vol': 8},
            'THUMB_SMC': {}, 'COLLIDE': {}, 'LITERAL': {'rocode': 2}, 'RS': {}, 'ICFILL': {},
            'LIFETIME': {'filler': 'filler'}, 'FAULTS': {'mode': 'faults'}, 'CT': {'mode': 'faults'}, 'KWRITE': {},
            'STALE': {}}
RT_KNOBS = {'cache': [0x10000, 0x18000, 0x20000, 0x40000, 0x100000], 'insns': [0, 1, 2, 3, 5, 8, 64],
            'shift': [12, 14, 16], 'hash': [0, 8, 9, 12], 'regions': [0, 2, 3, 4], 'gbase': [0, 1]}
_rt = {}


def rt_prog(name):
    """(ram, rom, syms, base keys) of a runtime test program, assembled once per process"""
    if name not in _rt:
        try:
            ram, rom, syms = rt.assemble('fz_' + name.lower(), getattr(rt, name))
            _rt[name] = (ram, rom, syms, dict(RT_PROGS[name]))
        except (subprocess.CalledProcessError, AttributeError):
            _rt[name] = None        # a template (.rept of a parameter) or gone from the test: not used
    return _rt[name]


def rt_run(name, cfg, store_dir=None):
    """-> (exit code, {'out': [...], 'final': line, 'exited': v}, tail of the output); store_dir: persistent units
    (XR_STORE)"""
    prog = rt_prog(name)
    if prog is None:
        return 'unusable', {}, ''
    ram, rom, syms, keys = prog
    keys = dict(keys)
    mode = keys.pop('mode', 'run')
    keys.update(cfg)
    args = [rt.QEMU64, rt.harness(), mode, ram, rom]
    for k, v in sorted(keys.items()):
        v = syms[v] if isinstance(v, str) else v
        args.append('%s=%x' % (k, v))
    env = dict(os.environ)
    env.pop('XR_STORE', None)
    if store_dir:
        env['XR_STORE'] = store_dir
    try:
        p = run_child(args, capture_output=True, text=True, timeout=120, env=env)
    except subprocess.TimeoutExpired:
        return 'timeout', {}, ''
    res = {'out': [], 'final': [], 'exited': None}
    for ln in p.stdout.splitlines():
        k, _, v = ln.partition(' ')
        if k == 'out':
            res['out'].append(v)
        elif k == 'final_regs' or ln.startswith('final_regs'):
            res['final'].append(ln)
        elif k == 'exited':
            res['exited'] = v
    return p.returncode, res, (p.stderr[-600:] + p.stdout[-600:])


def rt_cfg(rnd):
    cfg = {k: rnd.choice(v) for k, v in RT_KNOBS.items() if rnd.random() < 0.6}
    cfg['opts'] = rnd.getrandbits(16) if rnd.random() < 0.8 else rnd.choice([0, 0x200f, 0xffff, 0x7eff])
    if cfg.get('regions', 0) > 1:
        cfg['opts'] |= 1        # several code regions need XR_OPT_EPOCH (config_ok)
    return cfg


def rt_diff(ref, got):
    rc0, r0, _ = ref
    rc1, r1, _ = got
    if rc1 != rc0:
        return [('exit', rc0, rc1)]
    return [(k, str(r0[k])[:200], str(r1[k])[:200]) for k in ('out', 'final', 'exited') if r0[k] != r1[k]]


def rt_shrink(name, cfg, diffs):
    """the configuration with every knob that does not matter back at its default"""
    ref = rt_run(name, {})
    for k in sorted(cfg):
        if k == 'opts':
            continue
        c = dict(cfg)
        del c[k]
        if rt_diff(ref, rt_run(name, c)):
            cfg = c
    o = cfg.get('opts', 0)
    for b in range(16):
        if o >> b & 1:
            c = dict(cfg, opts=o & ~(1 << b))
            if rt_diff(ref, rt_run(name, c)):
                o = c['opts']
                cfg = c
    return cfg


# ------------------------------------------------------------------ mode atomic: preemption inside atomics

def atomic_batch(rnd, n, store, stats, seed):
    """xj_harness --preempt-random: random atomics on two threads, A stopped at every host instruction of its block
    while B runs its whole atomic; the result must be a serial order"""
    opts = rnd.choice(OPTS_SETS)
    count = max(4, n // 10)
    env = dict(os.environ, XJ_OPTS='%x' % opts)
    env.pop('XJ_EPOCH_BUMP', None)
    try:
        p = run_child([xj.QEMU64, xj._state['exe'], '--preempt-random', str(seed), str(count)],
                           capture_output=True, text=True, timeout=TIMEOUT, env=env)
        rc, outp, err = p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        rc, outp, err = 'timeout', '', ''
    stats['cases'] += count
    stats['cases_atomic'] += count
    fails = [ln for ln in outp.splitlines() if ln.startswith('FAIL')]
    summary = [ln for ln in outp.splitlines() if ln.startswith('preempt-random')]
    if summary:
        stats['atomic_stops'] += int(summary[-1].split()[-1])
    if not fails and rc == 0 and summary:
        return
    stats['found_atomic'] += 1
    if fails:
        kinds = fails[0].split('kinds ')[1].split()[:2] if 'kinds ' in fails[0] else ['?']
        kind = 'atomic'
    else:
        kinds, kind = [str(rc)], 'crash-atomic'
    sig = '%s-%s' % (kind, hashlib.sha1(json.dumps(['%x' % opts, kinds]).encode()).hexdigest()[:12])
    rec = {'kind': kind, 'pair': 'atomic', 'mode': 'atomic', 'gen_version': GEN_VERSION, 'seed': seed, 'count': count,
           'opts': '%x' % opts, 'fails': fails[:10], 'exit': str(rc), 'stderr': err[-800:], 'signature': sig,
           'ops': ['kinds'] + kinds, 'replay': 'XJ_OPTS=%x qemu-aarch64 xj_harness --preempt-random %d %d' %
           (opts, seed, count)}
    if store.add(sig, rec):
        stats['findings_written'] += 1


# ------------------------------------------------------------------ mode store: damaged unit files

STORE_PROGS = ['BASIC', 'SMC', 'IMB', 'LITERAL', 'RS', 'CT', 'ICFILL', 'THUMB_SMC', 'COLLIDE', 'FAULTS', 'KWRITE']
# No forged records (header changed, checksum made valid again): plan.md 6 "Trust", a checksum protects against damage,
# not forgery; a record holds native code anyway. Was a mutation until 2026-12-03: its first finding was a well-formed
# forgery (nfaults 0 / nsites 1 made 1 / 0: the same length, the site read as a fault entry) the runtime trusted by
# design [verified: build/fuzz/xfuzz-20261203b store-9ab35b8ef2f6]. The format checks it could reach are
# tests/xlat_unit_test.py test_forged_records_with_valid_checksums_refused
MUTATIONS = ['flip', 'flip', 'trunc', 'garbage', 'dup', 'swap', 'zero']


def unit_files(d):
    return sorted(os.path.join(d, n) for n in os.listdir(d) if n.endswith('.xu'))


def mutate(rnd, files):
    """damage the store's unit files; -> (kind, what was done, only a crash counts)"""
    kind = rnd.choice(MUTATIONS)
    if kind == 'swap' and len(files) < 2:
        kind = 'zero'       # one unit: nothing to swap it with (that changed nothing, a run compared for nothing)
    f = rnd.choice(files)
    b = bytearray(open(f, 'rb').read())
    desc = {'kind': kind, 'file': os.path.basename(f), 'size': len(b)}
    loose = False
    if kind == 'flip':
        desc['at'] = []
        for _ in range(rnd.randint(1, 8)):
            i = rnd.randrange(len(b))
            m = 1 << rnd.randrange(8)
            b[i] ^= m
            desc['at'].append([i, m])
    elif kind == 'trunc':
        n = rnd.randrange(len(b))
        b = b[:n]
        desc['to'] = n
    elif kind == 'garbage':
        g = bytes(rnd.getrandbits(8) for _ in range(rnd.randint(1, 4096)))
        b += g
        desc['added'] = len(g)
    elif kind == 'dup':
        a, ln = rnd.randrange(len(b)), rnd.randint(8, 2048)
        t = rnd.randrange(len(b))
        piece = b[a:a + ln]
        b[t:t + len(piece)] = piece
        desc.update(src=a, len=len(piece), dst=t)
    elif kind == 'swap' and len(files) > 1:
        g = rnd.choice([x for x in files if x != f])
        b = bytearray(open(g, 'rb').read())
        desc['from'] = os.path.basename(g)
    elif kind == 'zero':
        a, ln = rnd.randrange(len(b)), rnd.randint(1, 4096)
        b[a:a + ln] = bytes(len(b[a:a + ln]))
        desc.update(at=a, len=ln)
    with open(f, 'wb') as fh:
        fh.write(b)
    return kind, desc, loose


def store_batch(rnd, n, store, stats, seed, out, wid):
    base = os.path.join(out, 'tmp', 'w%d' % wid)
    for i in range(max(1, n // 100)):
        name = rnd.choice(STORE_PROGS)
        cfg = rt_cfg(rnd)
        cfg.setdefault('rocode', RT_PROGS[name].get('rocode', 1))      # loaded code: what is stored
        if rnd.random() < 0.4:
            cfg['uopen'] = rnd.choice([1, 2, 3])
        d = os.path.join(base, 'u%d' % i)
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d)
        try:
            ref = rt_run(name, cfg, d)
            if ref[0] != 0:
                stats['store_ref_failed'] += 1
                continue
            files = unit_files(d)
            if not files:
                stats['store_no_units'] += 1
                continue
            kind, desc, loose = mutate(rnd, files)
            got = rt_run(name, cfg, d)
            again = rt_run(name, cfg, d)
            stats['cases'] += 1
            stats['cases_store'] += 1
            stats['store_' + kind] += 1
            if loose:
                df = [('exit', ref[0], x[0]) for x in (got, again) if x[0] != 0]
            else:
                df = rt_diff(ref, got) + [('again ' + k, a, b) for k, a, b in rt_diff(ref, again)]
            if not df:
                continue
            stats['found_store'] += 1
            sig = 'store-%s' % hashlib.sha1(json.dumps([name, kind, [k for k, _, _ in df]]).encode()).hexdigest()[:12]
            rec = {'kind': 'store', 'pair': 'store', 'mode': 'store', 'gen_version': GEN_VERSION, 'seed': seed,
                   'index': i, 'program': name, 'config': {k: ('%x' % v) for k, v in cfg.items()}, 'mutation': desc,
                   'diffs': [list(map(str, x)) for x in df], 'tail': (got[2] + again[2])[-1200:], 'signature': sig,
                   'ops': [name, kind]}
            if store.add(sig, rec):
                stats['findings_written'] += 1
        finally:
            shutil.rmtree(d, ignore_errors=True)


def rt_batch(rnd, n, store, stats, seed):
    names = sorted(RT_PROGS)
    for i in range(max(1, n // 40)):
        name = rnd.choice(names)
        cfg = rt_cfg(rnd)
        key = ('ref', name)
        if key not in _rt:
            _rt[key] = rt_run(name, {})
        ref = _rt[key]
        if ref[0] != 0:
            stats['rt_ref_failed_' + name] += 1
            continue
        got = rt_run(name, cfg)
        stats['cases'] += 1
        stats['cases_rt'] += 1
        df = rt_diff(ref, got)
        if not df:
            continue
        stats['found_rt'] += 1
        small = rt_shrink(name, cfg, df)
        sd = rt_diff(ref, rt_run(name, small)) or df
        kind = 'rt-crash' if sd[0][0] == 'exit' else 'rt'
        sig = '%s-%s' % (kind, hashlib.sha1(json.dumps([name, sorted(small), [k for k, _, _ in sd]]).encode())
                         .hexdigest()[:12])
        rec = {'kind': kind, 'pair': 'rt', 'mode': 'rt', 'gen_version': GEN_VERSION, 'seed': seed, 'index': i,
               'program': name, 'config': {k: ('%x' % v) for k, v in small.items()},
               'original_config': {k: ('%x' % v) for k, v in cfg.items()}, 'diffs': [list(map(str, d)) for d in sd],
               'tail': got[2][-800:], 'signature': sig, 'ops': [name]}
        if store.add(sig, rec):
            stats['findings_written'] += 1


# ------------------------------------------------------------------ checking a batch

class XfzDied(Exception):
    pass


XFZ_WATCHDOG = 900      # s: xfz's own runner timeouts are 120 s (jit) and 60 s (oracle); this only catches xfz hanging


CAND = struct.Struct('<4I')
CAND_SIZE = CAND.size + xt.CASE.size + 2 * xt.RES.size + 2 * xj.EXTRA.size
PAIRS = ('jit', 'evalhost', 'oracle')


class Xfz:
    """xfz.c, one per worker: modes insn and block without Python in the loop (see xfz.c for the protocol)"""

    def __init__(self, tools, pools_path):
        self.args = [tools['xfz'], pools_path, xt.QEMU, tools['oracle'], xj.QEMU64, tools['xj']]
        self.p = None

    def start(self):
        self.stop()
        self.p = subprocess.Popen(self.args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, preexec_fn=_die_with_parent)

    def stop(self):
        if self.p:
            try:
                self.p.kill()
                self.p.wait(timeout=30)
            except Exception:
                pass
            self.p = None

    def _ask(self, line):
        if not self.p or self.p.poll() is not None:
            self.start()
        try:
            self.p.stdin.write(line.encode() + b'\n')
            self.p.stdin.flush()
            head = self.p.stdout.readline()
        except (BrokenPipeError, OSError):
            head = b''
        if not head:
            self.stop()
            raise XfzDied(line)
        return head.decode().split()

    def _read(self, n):
        data = self.p.stdout.read(n) if n else b''
        if len(data) != n:
            self.stop()
            raise XfzDied('short read')
        return data

    def batch(self, mode, seed, n, opts, bump, want_oracle=True):
        """-> (counters, [(pair, index, case bytes, a, b, extra a, extra b, oracle flag)], [(who, code, index)] runner
        crashes located by xfz, error or None (too many crashes: the batch given up)"""
        head = self._ask('batch %s %d %d %x %d %d' % (mode, seed, n, opts, int(bump), int(want_oracle)))
        if head[0] != 'done':
            self.stop()
            raise XfzDied(' '.join(head))
        kv = dict(t.split('=', 1) for t in head[1:])
        err = kv.pop('err')
        crashes = []
        for c in kv.pop('crashes').split(','):
            if c != '-':
                who, code, index = c.split(':')
                crashes.append((who, int(code) if code.lstrip('-').isdigit() else code, int(index)))
        ncand = int(kv.pop('cands'))
        counters = {k: int(v) for k, v in kv.items()}
        raw = self._read(ncand * CAND_SIZE)
        cands = []
        for i in range(ncand):
            o = i * CAND_SIZE
            magic, pair, index, orc = CAND.unpack_from(raw, o)
            if magic != 0x31434658:
                self.stop()
                raise XfzDied('bad candidate record')
            o += CAND.size
            case = raw[o:o + xt.CASE.size]
            o += xt.CASE.size
            a = xt.RES.unpack_from(raw, o)
            b = xt.RES.unpack_from(raw, o + xt.RES.size)
            o += 2 * xt.RES.size
            ea = xj.EXTRA.unpack_from(raw, o)
            eb = xj.EXTRA.unpack_from(raw, o + xj.EXTRA.size)
            cands.append((PAIRS[pair], index, case, a, b, ea, eb, orc))
        return counters, cands, crashes, (None if err == '-' else err)

    def gen(self, mode, seed, n):
        """the batch's cases (as xfz generated them): [(case bytes, oracle flag)]"""
        head = self._ask('gen %s %d %d' % (mode, seed, n))
        if head[0] != 'gen':
            self.stop()
            raise XfzDied(' '.join(head))
        k = int(head[1])
        raw = self._read(k * (xt.CASE.size + 1))
        rec = xt.CASE.size + 1
        return [(raw[i * rec:i * rec + xt.CASE.size], raw[i * rec + xt.CASE.size]) for i in range(k)]


def body_parts(isa, body):
    """instruction byte ranges of code (Thumb 32-bit pairs whole): [(offset, size)]"""
    out, i = [], 0
    while i < len(body):
        n = 4 if isa == 'A' or (i + 4 <= len(body) and (body[i] | body[i + 1] << 8) >> 11 in (0x1d, 0x1e, 0x1f)) else 2
        out.append((i, n))
        i += n
    return out


def items_from_cases(cases, mode):
    """Items for xfz's cases: [(case bytes, oracle flag)] -> [Item]; the decoded instructions in one decoder call
    (block mode: the NOPs xfz put in for left-out instructions are not listed, as gen_block's kept list)"""
    objs = [xt.Case.unpack(c) for c, _ in cases]
    flat, spans = [], []
    for c in objs:
        body = c.code[:-4]
        start = len(flat)
        for off, n in body_parts(c.isa, body):
            flat.append((c.isa, body[off:off + n], c.code_addr + off))
        spans.append((start, len(flat)))
    decs = xt.decode(flat) if flat else []
    out = []
    for c, (s, e), (_, orc) in zip(objs, spans, cases):
        ds = []
        for (isa, b, _), d in zip(flat[s:e], decs[s:e]):
            nop = ARM_NOP if isa == 'A' else THUMB_NOP
            if mode == 'block' and b == nop * (len(b) // len(nop)):
                continue
            ds.append(d)
        out.append(Item(c, ds, bool(orc), mode))
    return out


def xfz_check(cands, mode, stats, errlog):
    """Python's half of a batch: the differences recomputed from the results xfz sent, the excuses that need the decoded
    instructions -> found list [(pair, item, diffs)]"""
    if not cands:
        return []
    items = items_from_cases([(c[2], c[7]) for c in cands], mode)
    found = []
    for (pair, index, _, a, b, ea, eb, _), it in zip(cands, items):
        if pair == 'jit':
            df = jit_diffs((a, b, ea, eb), it.case)
        elif pair == 'evalhost':
            df = [] if host_mapping_diff(a, b) else strict_res(a, b)
        else:
            df = xt.differences(a, b)
        if not df:     # xfz and Python disagree on whether these results differ: a fuzzer bug, kept for analysis
            stats['xfz_disagree_' + pair] += 1
            errlog(pair, index, it)
            continue
        if pair == 'oracle':
            if block_excuse(it.decs, it.case, df, a, b, mode == 'block'):
                stats['excused'] += 1
                continue
        found.append((pair, index, it, df))
    return found


def check_items(items, opts, bump, want_oracle=True):
    """-> list of (pair, index, diffs, excuse) mismatches (excuse None = real) and counters"""
    cases = [it.case for it in items]
    found = []
    stats = collections.Counter()
    jr = run_jit(cases, opts, bump)
    ep = run_eval_pc(cases)
    for i, r in enumerate(jr):
        df = jit_diffs(r, cases[i])
        if df is None:
            stats['jit_runaway'] += 1
        elif df:
            found.append(('jit', i, df, None))
        sd = strict_res(ep[i], r[0])
        if sd and host_mapping_diff(ep[i], r[0]):
            stats['evalhost_excused'] += 1
        elif sd:
            found.append(('evalhost', i, sd, None))
    stats['jit_compared'] += len(cases)
    if want_oracle:
        idx = [i for i, it in enumerate(items) if it.oracle]
        if idx:
            nat = run_oracle([cases[i] for i in idx])
            for i, n in zip(idx, nat):
                df = xt.differences(n, ep[i])
                if not df:
                    continue
                ex = block_excuse(items[i].decs, cases[i], df, n, ep[i], items[i].mode == 'block')
                if ex:
                    stats['excused'] += 1
                    continue
                found.append(('oracle', i, df, None))
            stats['oracle_compared'] += len(idx)
    return found, stats


def mismatch_many(pair, cases, decs_list, opts, bump, block=False):
    """[bool] per case: the pair still disagrees"""
    out = []
    if pair in ('jit', 'evalhost'):
        jr = run_jit(cases, opts, bump)
        if pair == 'jit':
            for c, r in zip(cases, jr):
                df = jit_diffs(r, c)
                out.append(bool(df))
        else:
            ep = run_eval_pc(cases)
            out = [bool(strict_res(e, r[0])) and not host_mapping_diff(e, r[0]) for e, r in zip(ep, jr)]
        return out
    ep = run_eval_pc(cases)
    nat = run_oracle(cases)
    for c, d, n, e in zip(cases, decs_list, nat, ep):
        df = xt.differences(n, e)
        out.append(bool(df) and not block_excuse(d, c, df, n, e, block))
    return out


def split_code(case, decs):
    """the instruction byte ranges of a case's code (without the trap word): [(offset, size)]"""
    out, off = [], 0
    body = len(case.code) - 4
    unit = 4 if case.isa == 'A' else 2
    while off < body:
        n = unit
        if case.isa == 'T':
            h = case.code[off] | case.code[off + 1] << 8
            if h >> 11 in (0x1d, 0x1e, 0x1f) and off + 4 <= body:
                n = 4
        out.append((off, n))
        off += n
    return out


def clone(case):
    return xt.Case.unpack(case.pack())


def shrink(pair, item, opts, bump, rounds=8):
    """a smaller case with the same pair still disagreeing: instructions dropped from the end, made NOPs, state zeroed"""
    cur = clone(item.case)
    decs = item.decs
    nop = ARM_NOP if cur.isa == 'A' else THUMB_NOP
    trap = xt.trap(cur.isa)
    for _ in range(rounds):
        cands = []
        body = cur.code[:-4]
        parts = split_code(cur, decs)
        for k in range(1, len(parts)):          # truncate after instruction k
            c = clone(cur)
            c.code = body[:parts[k][0]] + trap
            cands.append(c)
        for off, n in parts:                    # one instruction made NOP(s)
            if body[off:off + n] == nop * (n // len(nop)):
                continue
            c = clone(cur)
            c.code = body[:off] + nop * (n // len(nop)) + body[off + n:] + trap
            cands.append(c)
        for r in range(15):
            if cur.regs[r]:
                c = clone(cur)
                c.regs[r] = 0
                cands.append(c)
        for r in range(16):
            if cur.d[r]:
                c = clone(cur)
                c.d[r] = 0
                cands.append(c)
        for f in ('cpsr', 'fpscr'):
            if getattr(cur, f):
                c = clone(cur)
                setattr(c, f, 0)
                cands.append(c)
        if any(cur.mem):
            c = clone(cur)
            c.mem = bytes(len(cur.mem))
            cands.append(c)
        if cur.tpidr != (0, 0):
            c = clone(cur)
            c.tpidr = (0, 0)
            cands.append(c)
        if not cands:
            break
        try:
            ok = mismatch_many(pair, cands, [decs] * len(cands), opts, bump, item.mode == 'block')
        except RunError:
            break
        good = [c for c, o in zip(cands, ok) if o]
        if not good:
            break
        # the smallest: shortest code, then most NOPs, then most zero fields
        def weight(c):
            b = c.code[:-4]
            nops = sum(1 for off, n in split_code(c, decs) if b[off:off + n] == nop * (n // len(nop)))
            zeros = sum(1 for v in c.regs if not v) + sum(1 for v in c.d if not v) + (not c.cpsr) + (not c.fpscr) + \
                (not any(c.mem))
            return (len(b), -nops, -zeros)
        best = min(good, key=weight)
        if weight(best) >= weight(cur):
            break
        cur = best
    return cur


def describe_ops(case):
    """the operations of a case's code (decoded at its addresses), NOPs left out"""
    parts = split_code(case, [])
    body = case.code[:-4]
    nop = ARM_NOP if case.isa == 'A' else THUMB_NOP
    items = [(case.isa, body[o:o + n], case.code_addr + o) for o, n in parts if body[o:o + n] != nop * (n // len(nop))]
    if not items:
        return [], []
    decs = xt.decode(items)
    return [d.get('op', '?') if d.get('status') == 'OK' else 'BAD' for d in decs], decs


def diff_class(diffs):
    out = set()
    for k, _, _ in diffs:
        k = str(k)
        if k.startswith('mem'):
            out.add('mem')
        elif k[0] in 'rd' and k[1:].isdigit():
            out.add(k[0])
        else:
            out.add(k)
    return sorted(out)


# ------------------------------------------------------------------ the findings store

class Store:
    def __init__(self, out, keep, wid):
        self.out, self.keep, self.wid = out, keep, wid
        self.dir = os.path.join(out, 'findings')
        os.makedirs(self.dir, exist_ok=True)
        self.bytes = 0
        self.seq = 0                           # names stay unique within one millisecond
        self.sigs = collections.Counter()      # this worker's hits per signature

    def write(self, path, data):
        tmp = path + '.tmp%d' % self.wid
        with open(tmp, 'w') as fh:
            fh.write(data)
        os.replace(tmp, path)
        self.bytes += len(data)

    def add(self, sig, record):
        self.sigs[sig] += 1
        d = os.path.join(self.dir, sig)
        os.makedirs(d, exist_ok=True)
        have = len(os.listdir(d))
        if have >= self.keep:
            return False
        self.seq += 1
        self.write(os.path.join(d, 'w%d-%d-%d.json' % (self.wid, int(time.time() * 1000) % 10 ** 10, self.seq)),
                   json.dumps(record, indent=1, sort_keys=True))
        return True


def signature(pair, opts, ops, diffs, extra=''):
    key = json.dumps([pair, '%x' % opts if pair == 'jit' else '', sorted(set(ops)), diff_class(diffs), extra])
    return '%s-%s' % (pair, hashlib.sha1(key.encode()).hexdigest()[:12])


def hx(v):
    return hex(v) if isinstance(v, int) else v


# ------------------------------------------------------------------ a worker

def worker_main(args):
    out, wid = args.out, args.worker
    tools = json.load(open(os.path.join(out, 'tools.json')))
    use_tools(tools)
    modes = json.load(open(os.path.join(out, 'run.json')))['modes']
    names = sorted(modes)
    weights = [modes[n] for n in names]
    pools_path = os.path.join(out, 'pools.bin')
    xfz = None
    if tools.get('xfz') and os.path.exists(pools_path) and not os.environ.get('XFUZZ_PYGEN'):
        xfz = Xfz(tools, pools_path)     # modes insn and block in C (xfz.c)
        pools = None
    else:
        pools = Pools()
    store = Store(out, args.keep, wid)
    stats = collections.Counter()
    statpath = os.path.join(out, 'workers', '%d.json' % wid)
    try:        # a restarted worker goes on from its predecessor's counts (the output cap counts every byte written)
        prev = json.load(open(statpath))
        stats.update(prev['stats'])
        store.bytes = prev['bytes']
        store.sigs.update(prev['sigs'])
        stats['restarts'] += 1
    except (OSError, ValueError, KeyError):
        pass
    os.makedirs(os.path.dirname(statpath), exist_ok=True)
    errdir = os.path.join(out, 'errors')
    os.makedirs(errdir, exist_ok=True)
    stop = {'now': False}
    signal.signal(signal.SIGTERM, lambda *a: stop.__setitem__('now', True))
    signal.signal(signal.SIGINT, lambda *a: stop.__setitem__('now', True))

    def hung(*a):
        raise XfzDied('no answer in %d s' % XFZ_WATCHDOG)
    signal.signal(signal.SIGALRM, hung)

    def errlog(pair, index, it):
        if stats['xfz_disagree_logged'] < 50:
            stats['xfz_disagree_logged'] += 1
            store.write(os.path.join(errdir, 'w%d-b%d-disagree-%s-%d.txt' % (wid, batch, pair, index)),
                        'seed %d mode %s opts %x pair %s index %d\ncase %s\n' % (seed, mode, opts, pair, index,
                                                                                 it.case.pack().hex()))
    consecutive = 0
    batch = 0
    t_last = 0
    while not stop['now']:
        seed = (args.seed * 1000003 + wid * 7919 + batch * 104729) & 0xffffffffffff
        batch += 1
        t_b = time.time()
        rnd = random.Random(seed)
        mode = rnd.choices(names, weights)[0]
        opts = rnd.choice(OPTS_SETS)
        bump = (opts & 0x800) != 0 and rnd.random() < 0.5
        items = []
        try:
            if mode in ('rt', 'store', 'atomic', 'canary'):
                if mode == 'canary':
                    stats['cases'] += 1
                    store.add('canary-%d' % (batch % 50), {'kind': 'canary', 'pair': 'canary', 'seed': seed,
                                                          'pad': 'x' * 4000, 'ops': ['canary']})
                elif mode == 'rt':
                    rt_batch(rnd, args.batch, store, stats, seed)
                elif mode == 'atomic':
                    atomic_batch(rnd, args.batch, store, stats, seed)
                else:
                    store_batch(rnd, args.batch, store, stats, seed, out, wid)
                consecutive = 0
                stats['batches'] += 1
                stats['seconds_' + mode] += time.time() - t_b
                if time.time() - t_last > 10 or stop['now']:
                    write_stats(statpath, stats, store, batch, 'running')
                    t_last = time.time()
                continue
            if xfz is not None:
                try:
                    signal.alarm(XFZ_WATCHDOG)
                    try:
                        counters, cands, crashes, err = xfz.batch(mode, seed, args.batch, opts, bump)
                    finally:
                        signal.alarm(0)
                except XfzDied as e:
                    # the process died in the batch: the evaluator runs inside it (or xfz itself failed): the batch
                    # again from its seed, the case located with the one-shot evaluator
                    stats['xfz_deaths'] += 1
                    xfz.stop()
                    items = items_from_cases(xfz.gen(mode, seed, args.batch), mode)
                    raise RunError('eval', 'xfz died', str(e))
                stats.update(counters)
                stats['cases_' + mode] += counters['cases']
                if err:
                    who, _, code = err.partition(':')
                    items = items_from_cases(xfz.gen(mode, seed, args.batch), mode)
                    raise RunError(who, int(code) if code.lstrip('-').isdigit() else code, '')
                if crashes:
                    batch_items = items_from_cases(xfz.gen(mode, seed, args.batch), mode)
                    for who, code, index in crashes:
                        stats['run_errors_' + who] += 1
                        crash_one(store, stats, who, code, batch_items[index], opts, bump, seed, mode)
                found = xfz_check(cands, mode, stats, errlog)
                for pair, i, it, diffs in found[:20]:
                    triage(store, stats, pair, it, diffs, opts, bump, seed, mode, i)
                stats['mismatch_raw'] += len(found)
                consecutive = 0
            else:
                items = GENERATORS[mode](pools, rnd, args.batch)
            if xfz is None and items:
                found, st = check_items(items, opts, bump)
                stats.update(st)
                stats['cases'] += len(items)
                stats['cases_' + mode] += len(items)
                for pair, i, diffs, _ in found[:20]:
                    triage(store, stats, pair, items[i], diffs, opts, bump, seed, mode, i)
                stats['mismatch_' + 'raw'] += len(found)
            consecutive = 0
        except RunError as e:
            stats['run_errors_' + e.who] += 1
            crash_triage(store, stats, e, items, opts, bump, seed, mode)
            consecutive = 0
        except Exception:
            consecutive += 1
            stats['internal_errors'] += 1
            store.write(os.path.join(errdir, 'w%d-b%d.txt' % (wid, batch)),
                        'seed %d mode %s opts %x\n%s' % (seed, mode, opts, traceback.format_exc()))
            if consecutive >= 10:
                write_stats(statpath, stats, store, batch, 'failed: 10 internal errors in a row')
                sys.exit(3)
        stats['batches'] += 1
        stats['seconds_' + mode] += time.time() - t_b
        if time.time() - t_last > 10 or stop['now']:
            write_stats(statpath, stats, store, batch, 'running')
            t_last = time.time()
    if xfz is not None:
        xfz.stop()
    write_stats(statpath, stats, store, batch, 'stopped')


def write_stats(path, stats, store, batch, state):
    rec = {'state': state, 'batch': batch, 'stats': dict(stats), 'bytes': store.bytes, 'sigs': dict(store.sigs),
           'time': time.time()}
    tmp = path + '.tmp'
    with open(tmp, 'w') as fh:
        json.dump(rec, fh)
    os.replace(tmp, path)


def triage(store, stats, pair, item, diffs, opts, bump, seed, mode, index):
    stats['found_' + pair] += 1
    try:
        small = shrink(pair, item, opts, bump)
        ops, _ = describe_ops(small)
        ok = mismatch_many(pair, [small], [item.decs], opts, bump, item.mode == 'block')[0]
        if not ok:          # flaky: the shrunk case does not reproduce: keep the original
            small, ops = item.case, [d.get('op', '?') for d in item.decs]
            stats['shrink_lost'] += 1
        sd = recheck_diffs(pair, small, item.decs, opts, bump) or diffs
    except RunError:
        small, ops, sd = item.case, [d.get('op', '?') for d in item.decs], diffs
    sig = signature(pair, opts, ops, sd)
    rec = {'kind': 'mismatch', 'pair': pair, 'mode': mode, 'gen_version': GEN_VERSION, 'seed': seed, 'index': index,
           'opts': '%x' % opts, 'bump': bump, 'ops': ops, 'isa': small.isa, 'code_addr': '%08x' % small.code_addr,
           'code': small.code[:-4].hex(), 'diffs': [[str(k), hx(a), hx(b)] for k, a, b in sd[:12]],
           'case': small.pack().hex(), 'original': item.case.pack().hex(),
           'original_ops': [d.get('op', '?') for d in item.decs], 'signature': sig}
    if store.add(sig, rec):
        stats['findings_written'] += 1


def recheck_diffs(pair, case, decs, opts, bump):
    if pair in ('jit', 'evalhost'):
        r = run_jit([case], opts, bump)[0]
        if pair == 'jit':
            return jit_diffs(r, case)
        e = run_eval_pc([case])[0]
        return [] if host_mapping_diff(e, r[0]) else strict_res(e, r[0])
    n, e = run_oracle([case])[0], run_eval_pc([case])[0]
    return xt.differences(n, e)


def crash_triage(store, stats, err, items, opts, bump, seed, mode):
    """a runner died or hung on a batch: find the case (halving), record it"""
    who = err.who
    if who == 'oracle' and err.code == 'timeout':
        stats['oracle_timeouts'] += 1       # bisecting a hang costs minutes; the oracle is not under test
        return
    cases = [it.case for it in items if who != 'oracle' or it.oracle]
    sub = [it for it in items if who != 'oracle' or it.oracle]
    lo = list(range(len(cases)))
    runner = {'jit': lambda cs: run_jit(cs, opts, bump), 'eval': run_eval_pc, 'oracle': run_oracle}[who]
    culprit = None
    for _ in range(16):
        if len(lo) <= 1:
            culprit = lo[0] if lo else None
            break
        half = lo[:len(lo) // 2]
        try:
            runner([cases[i] for i in half])
            lo = lo[len(lo) // 2:]
        except RunError:
            lo = half
    if culprit is None:
        stats['crash_unlocated_' + who] += 1
        return
    try:
        runner([cases[culprit]])
        stats['crash_not_alone_' + who] += 1      # only in company: a state leak between cases
        extra = 'not-alone'
    except RunError as e2:
        err = e2
        extra = 'alone'
    crash_record(store, stats, who, err, sub[culprit], extra, opts, bump, seed, mode)


def crash_one(store, stats, who, code, it, opts, bump, seed, mode):
    """a runner crash xfz located (the case it died on): run it alone (its stderr, whether it crashes alone), record"""
    if who == 'oracle' and code == 'timeout':
        stats['oracle_timeouts'] += 1
        return
    runner = {'jit': lambda cs: run_jit(cs, opts, bump), 'oracle': run_oracle}[who]
    try:
        runner([it.case])
        stats['crash_not_alone_' + who] += 1      # only after other cases: a state leak between cases
        err, extra = RunError(who, code, ''), 'not-alone'
    except RunError as e2:
        err, extra = e2, 'alone'
    crash_record(store, stats, who, err, it, extra, opts, bump, seed, mode)


def crash_env(who, err, it):
    """a runner crash that is the oracle's environment, not a finding (crash_record, recheck)"""
    if who == 'oracle' and any(left_regions(r) for r in safe_eval(it.case)):
        return True     # the case ran into the oracle's own memory (eval: outside the case's)
    # xt_oracle die(9): a fault with the pc in the harness image: the case's code jumped into the oracle's own code
    # (after an instruction the two models read differently on purpose, e.g. a conditional UNDEFINED encoding qemu
    # skips: the evaluator traps before that jump). The oracle runs natively, our translator is not in it.
    # Exit 0 before the batch's last result: the same jump landed in code that returned or exited normally
    # (night3 crash-oracle-0320e77c96e3: CDP p11 GT skipped, BXJ sp to 0xffff). 'desync': a result out of
    # sequence, a case's own system call on the oracle's pipes (a fork: night3 worker 2, xt_oracle.c g_seq)
    # Any other exit (not a signal) located at one case: the case's code ran harness code past every guard (a jump
    # into the middle of die() printed "die 3" from the case's stack, a jump onto its exit call gave exit 86: night5
    # crash-oracle-cfb6783df16d) or made its own exit system call. A real harness failure fails every case, not one.
    # Exit 7 (a case record with a bad magic) stays a crash: it is what XFZ_TEST_CRASH injects
    if who == 'oracle' and isinstance(err.code, int) and err.code >= 0 and err.code != 7:
        return True
    return who == 'oracle' and err.code == 'desync'


def crash_record(store, stats, who, err, it, extra, opts, bump, seed, mode):
    if crash_env(who, err, it):
        stats['oracle_env_crash'] += 1
        return
    ops = [d.get('op', '?') for d in it.decs]
    pair = 'crash-' + who
    if who == 'oracle' and 'qemu' in (err.tail or ''):
        pair = 'crash-oracle-qemu'      # qemu-arm's own abort (an assertion, semihosting): the oracle, not ours
        stats['oracle_qemu_crash'] += 1
    sig = signature(pair, opts, ops, [], str(err.code))
    rec = {'kind': 'crash', 'pair': pair, 'mode': mode, 'gen_version': GEN_VERSION, 'seed': seed,
           'opts': '%x' % opts, 'bump': bump, 'ops': ops, 'isa': it.case.isa, 'code': it.case.code[:-4].hex(),
           'code_addr': '%08x' % it.case.code_addr, 'exit': str(err.code), 'stderr': err.tail, 'located': extra,
           'case': it.case.pack().hex(), 'signature': sig}
    stats['found_crash_' + who] += 1
    if store.add(sig, rec):
        stats['findings_written'] += 1


def safe_eval(case):
    try:
        return run_eval_pc([case])
    except RunError:
        return []


# ------------------------------------------------------------------ the driver

def du_findings(out):
    total = 0
    for dp, _, fs in os.walk(out):
        for f in fs:
            try:
                total += os.path.getsize(os.path.join(dp, f))
            except OSError:
                pass
    return total


def gather(out):
    agg = collections.Counter()
    sigs = collections.Counter()
    states = {}
    nbytes = 0
    for f in sorted(os.listdir(os.path.join(out, 'workers'))) if os.path.isdir(os.path.join(out, 'workers')) else []:
        if not f.endswith('.json'):
            continue
        try:
            rec = json.load(open(os.path.join(out, 'workers', f)))
        except (OSError, ValueError):
            continue
        agg.update(rec['stats'])
        sigs.update(rec['sigs'])
        states[f[:-5]] = rec['state']
        nbytes += rec['bytes']
    return agg, sigs, states, nbytes


def write_summary(out, reason, t0):
    agg, sigs, states, nbytes = gather(out)
    fdir = os.path.join(out, 'findings')
    rows = []
    for s in sorted(sigs, key=lambda k: -sigs[k]):
        ex = None
        d = os.path.join(fdir, s)
        if os.path.isdir(d):
            fs = sorted(os.listdir(d))
            if fs:
                try:
                    ex = json.load(open(os.path.join(d, fs[0])))
                except (OSError, ValueError):
                    ex = None
        rows.append({'signature': s, 'hits': sigs[s], 'example': fs[0] if ex else None,
                     'pair': ex and ex.get('pair'), 'ops': ex and ex.get('ops'), 'opts': ex and ex.get('opts'),
                     'diffs': ex and ex.get('diffs', [])[:4], 'exit': ex and ex.get('exit')})
    summ = {'reason': reason, 'seconds': int(time.time() - t0), 'stats': dict(agg), 'workers': states,
            'bytes_written': nbytes, 'signatures': rows}
    with open(os.path.join(out, 'summary.json'), 'w') as fh:
        json.dump(summ, fh, indent=1)
    lines = ['xfuzz run %s: %s after %d s' % (out, 'running' if reason == 'running' else 'stopped (%s)' % reason,
                                              summ['seconds']),
             'cases %d (insn %d, block %d, rt %d, store %d), jit compared %d, oracle compared %d, excused %d, '
             'runaway %d, oracle timeouts %d' %
             (agg['cases'], agg['cases_insn'], agg['cases_block'], agg['cases_rt'], agg['cases_store'],
              agg['jit_compared'], agg['oracle_compared'], agg['excused'], agg['jit_runaway'], agg['oracle_timeouts']),
             'rt mismatches %d, store mismatches %d, atomic failures %d (cases %d, %d preemption points)' %
             (agg['found_rt'], agg['found_store'], agg['found_atomic'], agg['cases_atomic'], agg['atomic_stops']),
             'mismatches: jit %d, evalhost %d, oracle %d; crashes: jit %d, eval %d, oracle %d (oracle env %d)' %
             (agg['found_jit'], agg['found_evalhost'], agg['found_oracle'], agg['found_crash_jit'],
              agg['found_crash_eval'], agg['found_crash_oracle'], agg['oracle_env_crash']),
             'internal errors %d, run errors %s, findings written %d, bytes %d' %
             (agg['internal_errors'], {k: v for k, v in agg.items() if k.startswith('run_errors')},
              agg['findings_written'], nbytes),
             'qemu-arm own aborts %d (crash-oracle-qemu), xfz deaths %d, xfz/Python disagreements %s' %
             (agg['oracle_qemu_crash'], agg['xfz_deaths'],
              {k: v for k, v in agg.items() if k.startswith('xfz_disagree_') and k != 'xfz_disagree_logged'}),
             'worker time per mode: %s' % ', '.join('%s %.0f%%' % (k[8:], 100.0 * v / max(1e-9, sum(
                 w for q, w in agg.items() if q.startswith('seconds_'))))
                 for k, v in sorted(agg.items()) if k.startswith('seconds_')),
             '%d signatures:' % len(rows)]
    for r in rows[:200]:
        lines.append('  %6d  %s  %s  opts %s  ops %s  %s' % (r['hits'], r['signature'], r['pair'], r['opts'],
                                                           ','.join(r['ops'] or [])[:80], r['diffs'] or r['exit']))
    with open(os.path.join(out, 'summary.txt'), 'w') as fh:
        fh.write('\n'.join(lines) + '\n')
    return summ


def run_main(args):
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)
    log = open(os.path.join(out, 'driver.log'), 'a')

    def say(msg):
        line = time.strftime('%Y-%m-%d %H:%M:%S ') + msg
        log.write(line + '\n')
        log.flush()
        print(line, flush=True)

    modes = {}
    for part in args.modes.split(','):
        k, _, v = part.partition('=')
        if k not in MODES:
            raise SystemExit('unknown mode %r (have %s)' % (k, ', '.join(sorted(MODES))))
        modes[k] = float(v or 1)
    cap = parse_size(args.max_out)
    limit = parse_time(args.time)
    say('building the runners')
    tools = build_tools(os.path.join(out, 'bin'))
    with open(os.path.join(out, 'tools.json'), 'w') as fh:
        json.dump(tools, fh)
    write_pools(os.path.join(out, 'pools.bin'), Pools())
    seed = args.seed if args.seed is not None else random.SystemRandom().getrandbits(31)
    with open(os.path.join(out, 'run.json'), 'w') as fh:
        json.dump({'seed': seed, 'modes': modes, 'jobs': args.jobs, 'max_out': cap, 'time': limit,
                   'gen_version': GEN_VERSION, 'batch': args.batch, 'keep': args.keep,
                   'git': subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=ROOT, capture_output=True,
                                         text=True).stdout.strip()}, fh)
    say('run seed %d, %d workers, modes %s, cap %d bytes, time %s' % (seed, args.jobs, modes, cap, limit or 'none'))
    me = os.path.abspath(__file__)
    procs = {}
    restarts = collections.Counter()

    def spawn(w):
        procs[w] = subprocess.Popen([sys.executable, me, 'worker', '--out', out, '--worker', str(w), '--seed', str(seed),
                                     '--batch', str(args.batch), '--keep', str(args.keep)],
                                    stdout=open(os.path.join(out, 'worker%d.log' % w), 'a'), stderr=subprocess.STDOUT,
                                    preexec_fn=_die_with_parent)
    for w in range(args.jobs):
        spawn(w)
    stop = {'reason': None}
    signal.signal(signal.SIGTERM, lambda *a: stop.__setitem__('reason', 'SIGTERM'))
    signal.signal(signal.SIGINT, lambda *a: stop.__setitem__('reason', 'SIGINT'))
    t0 = time.time()
    last_report = 0
    while not stop['reason']:
        time.sleep(2)
        for w, p in list(procs.items()):
            rc = p.poll()
            if rc is not None:
                restarts[w] += 1
                say('worker %d exited %d (restart %d)' % (w, rc, restarts[w]))
                if restarts[w] > 3:
                    stop['reason'] = 'worker %d died %d times (exit %d)' % (w, restarts[w], rc)
                    break
                spawn(w)
        agg, sigs, _, nbytes = gather(out)
        if nbytes >= cap:
            stop['reason'] = 'output cap: %d bytes of findings' % nbytes
        if limit and time.time() - t0 >= limit:
            stop['reason'] = 'time limit'
        if time.time() - last_report >= 60:
            last_report = time.time()
            say('%d s: %d cases (%.0f/s), %d signatures, jit %d evalhost %d oracle %d crash %d/%d/%d, rt %d store %d '
                'atomic %d, errors %d, %d bytes' %
                (time.time() - t0, agg['cases'], agg['cases'] / max(1, time.time() - t0), len(sigs), agg['found_jit'],
                 agg['found_evalhost'], agg['found_oracle'], agg['found_crash_jit'], agg['found_crash_eval'],
                 agg['found_crash_oracle'], agg['found_rt'], agg['found_store'], agg['found_atomic'],
                 agg['internal_errors'], nbytes))
            write_summary(out, 'running', t0)
    say('stopping: %s' % stop['reason'])
    for p in procs.values():
        if p.poll() is None:
            p.send_signal(signal.SIGTERM)
    deadline = time.time() + 120
    for p in procs.values():
        try:
            p.wait(timeout=max(1, deadline - time.time()))
        except subprocess.TimeoutExpired:
            p.kill()
    summ = write_summary(out, stop['reason'], t0)
    say('summary: %s' % os.path.join(out, 'summary.txt'))
    bad = stop['reason'].startswith('worker')
    return 2 if bad else 0


def replay_main(args):
    rec = json.load(open(args.finding))
    out = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(args.finding))))
    tj = os.path.join(out, 'tools.json')
    if os.path.exists(tj):
        use_tools(json.load(open(tj)))
    case = xt.Case.unpack(bytes.fromhex(rec['case']))
    opts = int(rec['opts'], 16)
    bump = rec.get('bump', False)
    print('%s %s, opts %x%s, %s code %s at %s' % (rec['kind'], rec['pair'], opts, ' bump' if bump else '', case.isa,
                                                  rec['code'], rec['code_addr']))
    try:
        jr = run_jit([case], opts, bump)[0]
        ep = run_eval_pc([case])[0]
        print('jit vs eval:', jit_diffs(jr, case))
        print('eval pc vs arm64:', strict_res(ep, jr[0]))
        if rec['pair'] == 'oracle' or rec['pair'] == 'crash-oracle':
            n = run_oracle([case])[0]
            print('oracle vs eval:', xt.differences(n, ep))
    except RunError as e:
        print('run error:', e)
        return 1
    return 0


def decode_code(isa, code, addr):
    """the decoded instructions of a finding's code bytes (Thumb: 32-bit pairs kept whole)"""
    items, i = [], 0
    while i < len(code):
        n = 4 if isa == 'A' or (i + 4 <= len(code) and (code[i] | code[i + 1] << 8) >> 11 in (0x1d, 0x1e, 0x1f)) else 2
        items.append((isa, code[i:i + n], addr + i))
        i += n
    return xt.decode(items)


def recheck_main(args):
    """every signature's first example run again on tools built from the current sources (fixes applied): which
    still fail, which are fixed"""
    use_tools(build_tools(os.path.join(args.dir, 'bin-recheck')))
    still, fixed, errs, other, qemu = [], [], [], [], []
    for sig in sorted(os.listdir(os.path.join(args.dir, 'findings'))):
        fs = sorted(glob.glob(os.path.join(args.dir, 'findings', sig, '*.json')))
        if not fs:
            continue
        rec = json.load(open(fs[0]))
        if rec['pair'].startswith('crash') and 'case' in rec:
            # run alone again: no crash = fixed; an environment crash (crash_env) = excused; qemu-arm's own aborts
            # stay (they are the oracle's, listed so they are seen)
            who = 'oracle' if rec['pair'].startswith('crash-oracle') else 'jit'
            case = xt.Case.unpack(bytes.fromhex(rec['case']))
            it = items_from_cases([(case.pack(), True)], rec.get('mode', 'insn'))[0]
            try:
                (run_oracle if who == 'oracle' else lambda cs: run_jit(cs, int(rec['opts'], 16),
                                                                       rec.get('bump', False)))([case])
                fixed.append((sig, rec['ops'], []))
            except RunError as e:
                if crash_env(who, e, it):
                    fixed.append((sig, rec['ops'], []))
                elif rec['pair'] == 'crash-oracle-qemu':
                    qemu.append((sig, rec['ops'], e.code))
                else:
                    still.append((sig, rec['ops'], ['%s exit %s' % (who, e.code)]))
            continue
        if 'case' not in rec:       # modes rt, store, atomic: their record says how to run them again
            other.append((sig, rec['pair'], rec.get('replay') or rec.get('ops')))
            continue
        case = xt.Case.unpack(bytes.fromhex(rec['case']))
        decs = decode_code(case.isa, bytes.fromhex(rec['code']), int(rec['code_addr'], 16))
        try:
            df = recheck_diffs(rec['pair'], case, decs, int(rec['opts'], 16), rec.get('bump', False))
            if df and rec['pair'] == 'oracle':
                n, e = run_oracle([case])[0], run_eval_pc([case])[0]
                if block_excuse(decs, case, df, n, e, rec.get('mode') == 'block'):
                    df = []
        except RunError as e:
            errs.append((sig, str(e)[:200]))
            continue
        (still if df else fixed).append((sig, rec['ops'], df))
    for sig, ops, df in still:
        print('STILL %s %s %s' % (sig, ' '.join(ops), str(df)[:200]))
    for sig, e in errs:
        print('ERROR %s %s' % (sig, e))
    for sig, pair, how in other:
        print('BY HAND %s %s %s' % (sig, pair, str(how)[:200]))
    for sig, ops, code in qemu:
        print('QEMU %s %s exit %s' % (sig, ' '.join(ops), code))
    print('%d still failing, %d fixed or now excused, %d errors, %d to check by hand (rt/store/atomic), %d qemu-arm\'s '
          'own aborts' % (len(still), len(fixed), len(errs), len(other), len(qemu)))
    return 0


def summary_main(args):
    print(open(os.path.join(args.dir, 'summary.txt')).read())
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = ap.add_subparsers(dest='cmd', required=True)
    r = sub.add_parser('run')
    r.add_argument('--out', default=os.path.join(ROOT, 'build', 'fuzz', time.strftime('xfuzz-%Y%m%d-%H%M%S')))
    r.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 4)
    r.add_argument('--max-out', default='10G', help='stop when findings and errors reach this size (default 10G)')
    r.add_argument('--time', default='', help='stop after this long (e.g. 8h); default: until the cap or a signal')
    r.add_argument('--seed', type=int, default=None)
    r.add_argument('--modes', default='insn=1,block=2')
    r.add_argument('--batch', type=int, default=200, help='cases per batch')
    r.add_argument('--keep', type=int, default=3, help='examples kept per signature')
    w = sub.add_parser('worker')
    w.add_argument('--out', required=True)
    w.add_argument('--worker', type=int, required=True)
    w.add_argument('--seed', type=int, required=True)
    w.add_argument('--batch', type=int, default=200)
    w.add_argument('--keep', type=int, default=3)
    p = sub.add_parser('replay')
    p.add_argument('finding')
    c = sub.add_parser('recheck', help='run every signature again on tools built from the current sources')
    c.add_argument('dir')
    s = sub.add_parser('summary')
    s.add_argument('dir')
    args = ap.parse_args()
    if args.cmd == 'run':
        return run_main(args)
    if args.cmd == 'worker':
        return worker_main(args) or 0
    if args.cmd == 'replay':
        return replay_main(args)
    if args.cmd == 'recheck':
        return recheck_main(args)
    return summary_main(args)


if __name__ == '__main__':
    sys.exit(main())

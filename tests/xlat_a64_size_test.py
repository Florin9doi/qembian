#!/usr/bin/env python3
"""hosted-arm64: the a64 back end's code size (src/hosted/xlat/a64/README.md "Code size"). Host bytes per guest byte and
per guest instruction, broken down by where the host instructions go (xb_size_cat: the operation, address, access
check, alignment check, access, flags, spills, calls, inline exits, out-of-line fault stubs, link stubs, inline-cache
parts, padding) plus the metadata a block keeps next to its code in a code region (rt's block header, fault table,
sites). Workloads, each lifted block by block as the runtime does (64 instructions at most) and emitted by the harness
src/hosted/xlat/a64/tests/xj_harness.c --blocks (qemu-aarch64):
  808      real 808 code: a set of user-side ROM modules (tools/hosted/arm64/insn_census.py's recursive descent gives the
           reached instructions; leaders = roots, branch and call targets, the instruction after a block end)
  captures the two kn_efile captures (build/hosted/htest/vmout/cortex-a55-smp4-kn_efile/*.xgc), their block
  synthetic a Thumb block mix shaped like the 808 (push/pop, ldr/str sp and pc-relative, bl, cmp+b<c>, bx lr)
  python3 tests/xlat_a64_size_test.py      XJ_REPORT=1 prints the tables; XJ_OPTS=<hex> other emitter options
  (default ff: every switch with the guest view, the phone's; 7f = every switch without the view (speed round 2's
  before); 7 = the P3b switches before the code-size work); XSIZE_MODULES=a,b,c other 808 modules
"""
import os
import shutil
import struct
import subprocess
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import xlat_a64_emit_test as E  # noqa: E402

CACHE = os.path.join(ROOT, 'build', 'hosted', 'arm64', 'xsize')
CAPTURES = os.path.join(ROOT, 'build', 'hosted', 'htest', 'vmout', 'cortex-a55-smp4-kn_efile')
MODULES = ['euser.dll', 'avkon.dll', 'eikcore.dll', 'cone.dll', 'ws32.dll', 'bafl.dll', 'efsrv.dll', 'estor.dll',
           'gdi.dll', 'fbscli.dll', 'eikcoctl.dll', 'aknskins.dll', 'apgrfx.dll', 'charconv.dll', 'etext.dll']
CATS = ['op', 'addr', 'check', 'align', 'access', 'flags', 'spill', 'call', 'exit', 'ool_fault', 'ool_exit', 'ool_ic',
        'pad']


def _census():
    sys.path.insert(0, os.path.join(ROOT, 'tools', 'hosted', 'arm64'))
    sys.path.insert(0, os.path.join(ROOT, 'tools'))
    import insn_census as C
    return C


DEFAULT_OPTS = '3ff'    # the phone's emitter options (the guard below is for these): + RSTACK, TRACE
CALLS = ('arm.bl', 'arm.blx_imm', 'arm.blx_reg', 'arm.blx_reg_oddsbo', 'thumb.bl', 'thumb.blx_imm', 'thumb.blx_reg')


def _leaders(C, code, base, strong, pointers, exports, trace=False):
    """the census's reached instructions of one module, and the block leaders among them. trace (speed round 2,
    XB_OPT_TRACE): a conditional branch, return or jump does not end a block (no leader after it), and a forward
    conditional branch at most 256 bytes ahead is an internal jump (its target a leader only if something else
    targets it)"""
    cs = C.Census(code, base)
    for _pass in range(2):
        lits = set(cs.literal)
        cs.reset()
        cs.literal = lits
        cs.run(strong, 's')
        for a, th in sorted(set(exports)):
            if a not in cs.visited and cs.inside(a) and (th or cs.speculate(a, th)):
                cs.run([(a, th)], 'x', tentative=True)
        for a, th in sorted(set(pointers)):
            if a in cs.visited or not cs.inside(a) or (not th and C._printable(cs.word(a))):
                continue
            if cs.speculate(a, th):
                cs.run([(a, th)], 'p', tentative=True)
    lead = set((a, th) for a, th in strong) | set(exports) | set(pointers)
    prev = None
    for a in sorted(cs.visited):
        th = cs.visited[a][0]
        if th:
            c, ln, succ, ft, note = cs.step_thumb(a)
            cond = c == 'thumb.bcond'
        else:
            w = cs.word(a)
            c, succ, ft, note = cs.step_arm(a, prev)
            ln, prev = 4, w
            cond = (w >> 28) not in (14, 15)
        if succ or not ft or c.endswith('.svc') or note:
            call = c in CALLS or (note or '').startswith('call')
            if trace and cond and ft and not call and not c.endswith('.svc'):
                # a trace goes on: no leader after it; a short forward branch is a jump inside the block
                lead.update(t for t in succ if not (t[1] == th and 0 < t[0] - a <= 256))
                continue
            lead.update(succ)
            lead.add((a + ln, th))
    return [(a, th) for a, th in sorted(lead) if a in cs.visited and cs.visited[a][0] == th]


def workload_808(trace=False):
    """[(base, code path, [(addr, thumb)])] of the 808 modules (cached under build/hosted/arm64/xsize); trace: the
    leaders of XB_OPT_TRACE blocks"""
    mods = os.environ.get('XSIZE_MODULES', ','.join(MODULES)).split(',')
    os.makedirs(CACHE, exist_ok=True)
    out, todo = [], []
    ext = '.tlead' if trace else '.lead'
    for m in mods:
        lf = os.path.join(CACHE, m + ext)
        if os.path.exists(lf):
            with open(lf) as fh:
                base = int(fh.readline(), 16)
                lead = [(int(a, 16), int(t)) for a, t in (ln.split() for ln in fh)]
            out.append((base, os.path.join(CACHE, m + '.code'), lead))
        else:
            todo.append(m)
    if todo:
        C = _census()
        p = C.device_paths('nokia-808-rm807')
        jobs, _ = C.collect_jobs(p)
        byname = {j[1].lower().replace('\\', '/').rsplit('/', 1)[-1]: j for j in jobs}
        for m in todo:
            j = byname.get(m.lower())
            if not j:
                continue
            if j[0] == 'xip':
                code, cb, strong, ptrs, exps = j[3]
            else:
                code, cb, strong, ptrs, exps, _ = C.e32_job(j[3])
            lead = _leaders(C, code, cb, strong, ptrs, exps, trace)
            with open(os.path.join(CACHE, m + '.code'), 'wb') as fh:
                fh.write(code)
            with open(os.path.join(CACHE, m + ext), 'w') as fh:
                fh.write('%x\n' % cb)
                fh.writelines('%x %d\n' % (a, int(t)) for a, t in lead)
            out.append((cb, os.path.join(CACHE, m + '.code'), lead))
    return out


def workload_captures():
    """[(base, path, [(addr, thumb)])]: every code page of each capture, the captured block as the leader"""
    sys.path.insert(0, os.path.join(ROOT, 'tools', 'xlat'))
    import capture
    out = []
    os.makedirs(CACHE, exist_ok=True)
    for f in sorted(os.listdir(CAPTURES)) if os.path.isdir(CAPTURES) else []:
        if not f.endswith('.xgc'):
            continue
        cap = capture.Capture(os.path.join(CAPTURES, f))
        for pa, (rights, data) in cap.pages.items():
            if pa <= cap.addr < pa + 4096:
                path = os.path.join(CACHE, f + '.page')
                with open(path, 'wb') as fh:
                    fh.write(data)
                out.append((pa, path, [(cap.addr, cap.thumb)]))
    return out


SYNTH = [
    # (thumb halfwords) shaped like the 808's Thumb: prologues, sp/pc-relative loads, calls, compares, returns
    'b570 4605 6828 2800 d001 f000 f800',      # push {r4-r6,lr}; mov r5,r0; ldr r0,[r5]; cmp r0,#0; beq; bl
    '9801 6840 1c40 9001 bd70',                # ldr r0,[sp,#4]; ldr r0,[r0,#4]; adds; str r0,[sp,#4]; pop {r4-r6,pc}
    '4a03 6812 4290 d200 4770',                # ldr r2,[pc]; ldr r2,[r2]; cmp r0,r2; bcs; bx lr
    'b510 2100 f000 f800',                     # push {r4,lr}; movs r1,#0; bl
    '6861 2900 d1fa',                          # ldr r1,[r4,#4]; cmp r1,#0; bne (back)
    '0089 5840 bd10',                          # lsls r1,r1,#2; ldr r0,[r0,r1]; pop {r4,pc}
    'b5f8 b082 4604 460d 4616 9600 a901 f000 f800',  # push; sub sp; movs; str [sp]; add r1,sp; bl
    '7820 2803 d803 e000',                     # ldrb r0,[r4]; cmp r0,#3; bhi; b
    'c803 1840 4770',                          # ldmia r0!,{r0,r1}; adds; bx lr
    '8820 8061 2001 b002 bdf8',                # ldrh; strh; movs; add sp; pop
]


def workload_synth():
    path = os.path.join(CACHE, 'synth.code')
    os.makedirs(CACHE, exist_ok=True)
    base, blob, lead = 0x70000000, b'', []
    for s in SYNTH:
        lead.append((base + len(blob), 1))
        blob += b''.join(struct.pack('<H', int(h, 16)) for h in s.split())
        blob += b'\xfe\xe7' * 2                     # b . (the block's end if it falls through)
    with open(path, 'wb') as fh:
        fh.write(blob)
    return [(base, path, lead)]


# the region's block metadata per block: header, per fault entry, per site (bytes). Default: the phone's runtime,
# XR_OPT_LAZY alone (speed round 2: no fault table, a 4-byte guest-byte hash after the header, site 8 + ref 16).
# META_LAZYLINKS: + XR_OPT_LAZYLINKS (no refs: the hash in the header; site 8). META_KEPT: tables kept (fault 8, site
# 8 + ref 16). Not counted: XR_OPT_LAZY's guest-byte copy of blocks from pages the guest may write (none in ROM code)
META_LAZY = {'XJ_META_HDR': '44', 'XJ_META_FAULT': '0', 'XJ_META_SITE': '24'}
META_LAZYLINKS = {'XJ_META_HDR': '40', 'XJ_META_FAULT': '0', 'XJ_META_SITE': '8'}
META_KEPT = {'XJ_META_HDR': '40', 'XJ_META_FAULT': '8', 'XJ_META_SITE': '24'}


def measure(work, opts=None, env_extra=None):
    """{key: value} totals of the harness's --blocks mode over a workload"""
    lines = []
    for base, path, lead in work:
        lines.append('M %x %d %s 0' % (base, os.path.getsize(path), path))
        lines.extend('L %x %d' % (a, t) for a, t in lead)
    env = dict(os.environ, XJ_OPTS='%x' % (opts if opts is not None else int(os.environ.get('XJ_OPTS', DEFAULT_OPTS), 16)))
    for k, v in META_LAZY.items():
        env.setdefault(k, v)
    env.update(env_extra or {})
    p = subprocess.run([E.QEMU64, E.harness(), '--blocks'], input='\n'.join(lines) + '\n', capture_output=True,
                       text=True, timeout=3600, env=env)
    if p.returncode != 0:
        raise AssertionError('xj_harness --blocks exit %d: %s' % (p.returncode, p.stderr[-500:]))
    return {k: int(v) for k, v in (ln.split() for ln in p.stdout.splitlines())}


def table(name, r):
    gb, gi = r['guest_bytes'], r['guest_insns']
    host = sum(r['sz_' + c] for c in CATS)
    rows = ['%s: %d blocks, %d guest insns (%.1f per block), %d guest bytes; %d lift / %d emit failures' %
            (name, r['blocks'], gi, gi / max(1, r['blocks']), gb, r['lift_failed'], r['emit_failed']),
            '  %-10s %10s %8s %8s' % ('category', 'host insn', '/g.insn', '/g.byte')]
    for c in CATS:
        v = r['sz_' + c]
        rows.append('  %-10s %10d %8.2f %8.2f' % (c, v, v / gi, 4.0 * v / gb))
    rows.append('  %-10s %10d %8.2f %8.2f   (bytes per guest byte, code)' % ('total', host, host / gi, 4.0 * host / gb))
    meta = r['region_bytes'] - r['code_bytes']
    rows.append('  code region incl. metadata: %.2f bytes per guest byte (metadata %.2f; %d fault entries, %d sites)' %
                (r['region_bytes'] / gb, meta / gb, r['faults'], r['sites']))
    return '\n'.join(rows)


def code_ratio(r):
    return r['code_bytes'] / r['guest_bytes']


@unittest.skipUnless(E.HAVE, 'needs aarch64 gcc and qemu-aarch64')
class Size(unittest.TestCase):
    def report(self, name, r):
        if os.environ.get('XJ_REPORT'):
            print('\n' + table(name, r))

    def test_synthetic(self):
        r = measure(workload_synth())
        self.report('synthetic Thumb (808-shaped)', r)
        self.assertEqual(r['emit_failed'], 0)
        self.assertEqual(r['blocks'], len(SYNTH))

    @unittest.skipUnless(os.path.isdir(CAPTURES), 'needs the kn_efile captures')
    def test_captures(self):
        r = measure(workload_captures())
        self.report('kn_efile captures', r)
        self.assertEqual(r['emit_failed'], 0)

    def test_808(self):
        opts = int(os.environ.get('XJ_OPTS', DEFAULT_OPTS), 16)
        try:
            work = workload_808(trace=bool(opts & 0x200))
        except (OSError, SystemExit, subprocess.CalledProcessError) as e:
            self.skipTest('no 808 ROM: %s' % e)
        if not work:
            self.skipTest('no 808 modules')
        r = measure(work)
        self.report('808 ROM modules (%d)' % len(work), r)
        self.assertEqual(r['emit_failed'], 0)
        self.assertGreater(r['blocks'], 1000)
        if 'XJ_OPTS' not in os.environ and 'XSIZE_MODULES' not in os.environ:
            # speed round 2 (2026-12-01), guest-base addressing: code 10.20 -> 8.06 bytes per guest byte, region
            # 20.24 -> 18.08; lazy metadata (no fault tables, no refs): region 18.08 -> 14.16; the shadow return stack
            # (a bl to the region's push routine and a landing per call, the pop per return): code 8.06 -> 9.12, region
            # 14.16 -> 15.69; traces (blocks 3.5 -> 4.9 instructions, trace leaders): code 8.81, region 13.59. A guard
            # with a little room
            self.assertLess(code_ratio(r), 9.1)
            # lazy links split (2026-12-02): XR_OPT_LAZY keeps the refs again (drops cost the dropped blocks' links, not
            # a scan of the region): region 13.59 -> 16.88 bytes per guest byte; + XR_OPT_LAZYLINKS 13.59; kept 17.72
            self.assertLess(r['region_bytes'] / r['guest_bytes'], 17.3)
            rl = measure(work, env_extra=META_LAZYLINKS)
            self.report('808 ROM modules, XR_OPT_LAZYLINKS (no refs)', rl)
            self.assertLess(rl['region_bytes'] / rl['guest_bytes'], 14.0)
            rk = measure(work, env_extra=META_KEPT)
            self.report('808 ROM modules, metadata kept (no XR_OPT_LAZY)', rk)
            self.assertLess(rk['region_bytes'] / rk['guest_bytes'], 21.0)     # 20.54 with the shadow stack's sites
            # without the guest view (the phone with NUCLEUS_NOMIRROR=1): the code-size work's result (code 10.20, region
            # 20.24 bytes per guest byte with every switch; 25.87 and 54.11 before)
            # speed round 3, traces across calls (XB_OPT_CTRACE 0x1000 with SVC_FAST 0x800: the phone's options now):
            # 35% of the blocks inline a short callee (instructions per block 4.95 -> 7.16). Leaders that are an
            # inlined call's continuation are reached inline at run time [inferred]; without them: code +2%, region
            # -13% (14.49 -> 14.79 MB code, 27.77 -> 24.14 MB region, 2026-12-02)
            rc = measure(work, opts | 0x1800)
            self.assertGreater(rc['callee_blocks'], rc['blocks'] // 4)
            self.assertGreater(rc['guest_insns'] / rc['blocks'], 1.3 * r['guest_insns'] / r['blocks'])
            self.assertLess(rc['code_bytes'] - rc['cont_code_bytes'], r['code_bytes'] * 1.05)
            self.assertLess(rc['region_bytes'] - rc['cont_region_bytes'], r['region_bytes'])
            r7 = measure(workload_808(trace=False), 0x7f, META_KEPT)     # the code-size round's leaders and options
            # 2026-12-03: an access that may be unaligned checks its last byte against 0xC0000000 too (4 instructions
            # instead of 2; the fuzzer found ldr at 0xbffffffe reading kernel bytes): 10.20 -> 11.00 [measured]. Only
            # without XB_OPT_GBASE (the phone's fallback); the guest view leaves the boundary to the MMU
            self.assertLess(code_ratio(r7), 11.2)
            self.assertLess(r7['region_bytes'] / r7['guest_bytes'], 21.3)     # 20.24 -> 21.03 with the same checks


if __name__ == '__main__':
    unittest.main()

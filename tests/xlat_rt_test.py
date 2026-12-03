#!/usr/bin/env python3
"""hosted-arm64 P3a step 3: the translator's run time (src/hosted/xlat/rt: dispatcher, code cache, page states, write
faults, invalidation, volatile pages, block lifetime, stops, host signals) and the a64 additions it needs (signal-frame
converter, I-cache flush, retry resume). Small ARM/Thumb programs (assembled here with llvm-mc + ld.lld) run in
src/hosted/xlat/rt/tests/xr_harness.c, a static LP64 arm64 program under qemu-aarch64 (build/hosted/qemu/build-user64:
an arm64 runner only) that plays the kernel: exec calls, a kernel copy into user memory, a SIGSEGV handler converting the
real signal frame and calling xr_signal. Also: the module builds with the nucleus's flags and needs no libc symbol;
the include graph (plan 5.8).
  python3 tests/xlat_rt_test.py      (XR_VERBOSE=1 prints the harness output; XR_OPTS=hex the switches, XR_GBASE=1 every
                                      program through the guest view: guest-base addressing)
"""
import atexit
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
X = os.path.join(ROOT, 'src', 'hosted', 'xlat')
RT = os.path.join(X, 'rt')
A64 = os.path.join(X, 'a64')
UNIT = os.path.join(X, 'unit')
QEMU64 = os.path.join(ROOT, 'build', 'hosted', 'qemu', 'build-user64', 'qemu-aarch64')
GCC = shutil.which('aarch64-suse-linux-gcc')
NM = shutil.which('aarch64-suse-linux-nm') or shutil.which('llvm-nm')
LLVM_MC = shutil.which('llvm-mc')
LLD = shutil.which('ld.lld')
LLVM_NM = shutil.which('llvm-nm')
OBJCOPY = shutil.which('llvm-objcopy')
HAVE = bool(GCC and os.path.exists(QEMU64) and LLVM_MC and LLD and OBJCOPY and LLVM_NM)

INC = ['-I', RT, '-I', UNIT, '-I', A64, '-I', os.path.join(X, 'ir'), '-I', os.path.join(X, 'decode'),
       '-I', os.path.join(X, 'helpers'), '-I', os.path.join(ROOT, 'src', 'hosted', 'guest')]
# the phone nucleus's flags (main session, 2026-12-01) + -mgeneral-regs-only (a kernel diversion saves only x0-x30)
NUCLEUS = ['-std=c11', '-O2', '-ffreestanding', '-fPIE', '-fno-stack-protector', '-fno-builtin', '-nostdlib', '-Wall',
           '-Wextra', '-Werror', '-mno-outline-atomics', '-ffixed-x18', '-mgeneral-regs-only']
RT_SRC = [os.path.join(RT, 'xr_rt.c'), os.path.join(UNIT, 'xu_unit.c')]
A64_SRC = [os.path.join(A64, f) for f in ('xb_a64_emit.c', 'xb_a64_helpers.c', 'xb_a64_ucontext.c')]
FRONT = [os.path.join(X, 'decode', 'xd_decode.c'), os.path.join(X, 'ir', 'xi.c'), os.path.join(X, 'ir', 'xi_lift.c'),
         os.path.join(X, 'helpers', 'xh_int.c'), os.path.join(X, 'helpers', 'xh_vfp.c')]
STUBS = os.path.join(A64, 'xb_a64_stubs.S')
_tmp = tempfile.mkdtemp(prefix='xr_test_')
atexit.register(shutil.rmtree, _tmp, True)     # the suites filled the tmpfs once (2026-12-02)
_state = {}

LDS = """SECTIONS { . = 0x10000000; .text : { *(.text) } . = 0x20000000; .rom : { *(.rom) } /DISCARD/ : { *(.ARM.*) } }
"""
HEAD = '.syntax unified\n.arch armv6k\n.arm\n.text\n.global _start\n'


def objects():
    """every module source compiled with the nucleus's flags (the harness links these very objects)"""
    if 'objs' not in _state:
        objs = []
        for src in RT_SRC + A64_SRC + FRONT:
            o = os.path.join(_tmp, os.path.basename(src) + '.o')
            subprocess.run([GCC] + NUCLEUS + INC + ['-c', src, '-o', o], check=True)
            objs.append(o)
        o = os.path.join(_tmp, 'stubs.o')
        subprocess.run([GCC, '-c', STUBS, '-I', A64, '-I', os.path.join(ROOT, 'src', 'hosted', 'guest'), '-o', o],
                       check=True)
        objs.append(o)
        _state['objs'] = objs
    return _state['objs']


def harness():
    if 'exe' not in _state:
        exe = os.path.join(_tmp, 'xr_harness')
        subprocess.run([GCC, '-std=c11', '-O2', '-static', '-Wall', '-Wextra', '-Werror', '-pthread',
                        '-Wl,-Ttext-segment=0x7000000000'] + INC +
                       ['-o', exe, os.path.join(RT, 'tests', 'xr_harness.c')] + objects(), check=True)
        _state['exe'] = exe
    return _state['exe']


def assemble(name, src, base=0x10000000):
    """ARM/Thumb source -> (ram.bin, rom.bin, symbols); base: where the RAM program is linked (P4b: a module the guest's
    loader placed elsewhere; its literal pools hold the addresses for that base)"""
    d = os.path.join(_tmp, name if base == 0x10000000 else '%s@%x' % (name, base))
    os.makedirs(d, exist_ok=True)
    s, o, elf, lds = (os.path.join(d, n) for n in ('p.s', 'p.o', 'p.elf', 'p.lds'))
    with open(s, 'w') as fh:
        fh.write(HEAD + src + '\n.section .rom, "ax"\nrom_pad: .word 0\n')
    with open(lds, 'w') as fh:
        fh.write(LDS.replace('0x10000000', '0x%x' % base))
    subprocess.run([LLVM_MC, '--triple=armv6k-none-eabi', '-filetype=obj', s, '-o', o], check=True)
    subprocess.run([LLD, '-T', lds, '--no-warn-mismatch', '-e', '_start', o, '-o', elf], check=True,
                   capture_output=True)
    ram, rom = os.path.join(d, 'ram.bin'), os.path.join(d, 'rom.bin')
    subprocess.run([OBJCOPY, '-O', 'binary', '--only-section=.text', elf, ram], check=True)
    subprocess.run([OBJCOPY, '-O', 'binary', '--only-section=.rom', elf, rom], check=True)
    syms = {}
    for ln in subprocess.run([LLVM_NM, elf], capture_output=True, text=True, check=True).stdout.splitlines():
        p = ln.split()
        if len(p) == 3:
            syms[p[2]] = int(p[0], 16)
    return ram, rom, syms


def run(name, src, mode='run', store=None, link=None, **keys):
    """XR_OPTS (hex, the environment) or opts=: the runtime's XR_OPT_* switches (P3b; 0 = the plain configuration).
    store: a directory: persistence on (P4, XR_STORE). link: the RAM program linked and mapped at that address (P4b)"""
    if 'opts' not in keys and os.environ.get('XR_OPTS'):
        keys['opts'] = int(os.environ['XR_OPTS'], 16)
    if 'gbase' not in keys and os.environ.get('XR_GBASE'):     # speed round 2: every test through the guest view
        keys['gbase'] = int(os.environ['XR_GBASE'], 16)
    ram, rom, syms = assemble(name, src) if link is None else assemble(name, src, link)
    if link is not None:
        keys['rambase'] = link
    args = [QEMU64, harness(), mode, ram, rom]
    for k, v in keys.items():
        v = syms[v] if isinstance(v, str) else v
        args.append('%s=%x' % (k, v))
    env = dict(os.environ)
    env.pop('XR_STORE', None)
    if store:
        env['XR_STORE'] = store
    p = subprocess.run(args, capture_output=True, text=True, timeout=120, env=env)
    if os.environ.get('XR_VERBOSE'):
        print('\n--- %s\n%s%s' % (name, p.stdout, p.stderr))
    if p.returncode != 0:
        raise AssertionError('xr_harness %s exit %d: %s\n%s' % (name, p.returncode, p.stderr[-800:], p.stdout[-1500:]))
    out = {'out': [], 'lines': p.stdout.splitlines()}
    for ln in p.stdout.splitlines():
        k, _, v = ln.partition(' ')
        if k == 'out':
            out['out'].append(int(v, 16))
        elif k.startswith(('st_', 'h_', 'fini_')) or k in ('exited', 'life_dead', 'life_flushes', 'life_intact', 'life_skips',
                                                  'vanish_pinned_before', 'vanish_pinned_after', 'stop_more',
                                                  'park_count', 'park_in_code', 'park_in_helper'):
            out.setdefault(k, [])
            out[k].append(int(v))
        else:
            out.setdefault(k, []).append(v)
    for k in list(out):
        if k.startswith(('st_', 'h_', 'fini_')) or k == 'exited':
            out[k] = out[k][-1]
    out['syms'] = syms
    return out


def epoch_on():
    """the run's switches include XR_OPT_EPOCH (any P3b switch turns it on)"""
    return int(os.environ.get('XR_OPTS') or '0', 16) & 0xf != 0     # (an empty XR_OPTS counts as unset)


def regs(line):
    v = [int(x, 16) for x in line.split()]
    return v[:16], v[16]


@unittest.skipUnless(GCC and NM, 'needs aarch64-suse-linux-gcc')
class Build(unittest.TestCase):
    def test_builds_with_nucleus_flags_and_needs_no_libc(self):
        """rt and every xlat module with the nucleus's flags (+ -mgeneral-regs-only); rt and the converter need no
        undefined symbol outside the translator; the whole translator needs only memcpy/memset"""
        defined, undefined = set(), set()
        for o in objects():
            for ln in subprocess.run([NM, o], capture_output=True, text=True, check=True).stdout.splitlines():
                p = ln.split()
                if len(p) == 2 and p[0] == 'U':
                    undefined.add(p[1])
                elif len(p) == 3 and p[1] in 'TDRBtdrb':
                    defined.add(p[2])
        self.assertEqual(sorted(undefined - defined), ['memcpy', 'memset'])
        for o in objects()[:2] + [x for x in objects() if 'ucontext' in x]:   # rt, unit, the converter
            und = [ln.split()[1] for ln in subprocess.run([NM, o], capture_output=True, text=True).stdout.splitlines()
                   if ln.split()[0] == 'U']
            self.assertFalse([u for u in und if u.startswith(('mem', 'str'))], o)

    def test_include_graph(self):
        """plan 5.8: rt includes the back end's public header (xb_a64.h, which brings xi.h, xd.h, guest.h), its own
        xr.h, xl_host.h and the unit module's xu.h (P4: backend -> unit -> rt); unit includes only xb_a64.h, xl_host.h
        and its own xu.h; xl_host.h includes only <stdint.h>"""
        ok = {'<stdint.h>', '"xr.h"', '"xl_host.h"', '"xb_a64.h"', '"xu.h"'}
        for n in os.listdir(RT):
            if n.endswith(('.c', '.h')):
                with open(os.path.join(RT, n)) as fh:
                    for inc in re.findall(r'#\s*include\s*([<"][^>"]+[>"])', fh.read()):
                        self.assertIn(inc, ok, n)
        for n in os.listdir(UNIT):
            if n.endswith(('.c', '.h')):
                with open(os.path.join(UNIT, n)) as fh:
                    for inc in re.findall(r'#\s*include\s*([<"][^>"]+[>"])', fh.read()):
                        self.assertIn(inc, {'<stdint.h>', '"xu.h"', '"xl_host.h"', '"xb_a64.h"'}, n)
        with open(os.path.join(RT, 'xl_host.h')) as fh:
            self.assertEqual(re.findall(r'#\s*include\s*([<"][^>"]+[>"])', fh.read()), ['<stdint.h>'])


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc, qemu-aarch64, llvm-mc, ld.lld')
class Converter(unittest.TestCase):
    def test_layout_matches_glibc(self):
        p = subprocess.run([QEMU64, harness(), 'layout'], capture_output=True, text=True, check=True)
        self.assertIn('uc_mcontext 176 176', p.stdout)
        self.assertIn('regs 8 sp 256 pc 264 pstate 272 reserved 288', p.stdout)
        self.assertIn('fpsimd vregs 16 magic 46508001', p.stdout)


BASIC = r'''
_start:
    mov r0, #0
    mov r4, #10
1:  add r0, r0, r4
    subs r4, r4, #1
    bne 1b
    svc #1                  @ 55
    bl func                 @ r0 * 3
    svc #1                  @ 165
    ldr r5, =thumbfn        @ a Thumb symbol: bit 0 set by the linker
    blx r5                  @ Thumb: + 7, then 3 x exec 2
    svc #1                  @ 3172
    mov r6, #5
2:  svc #2                  @ exec in a loop: + 1000 each, seen by the guest
    subs r6, r6, #1
    bne 2b
    svc #1                  @ 8172
    ldr r1, =0x30000100
    str r0, [r1]
    ldr r2, [r1]
    add r0, r2, #1
    push {r0, r4-r6, lr}
    mov r0, #0
    pop {r0, r4-r6, lr}
    svc #1                  @ 8173
    blx thumb2              @ immediate blx to Thumb, back with pop {pc}
    svc #1                  @ 8174
    svc #0
func:
    add r1, r0, r0
    add r0, r0, r1
    bx lr
    .ltorg
.thumb
.thumb_func
thumbfn:
    movs r3, #7
    adds r0, r0, r3
    movs r7, #3
3:  svc #2
    subs r7, #1
    bne 3b
    bx lr
.thumb_func
thumb2:
    push {lr}
    adds r0, #1
    pop {pc}
'''

SMC = r'''
_start:
    mov r0, #0
    bl target               @ + 1
    svc #1                  @ 1
    ldr r1, =0xe2800005     @ add r0, r0, #5
    adr r2, target
    str r1, [r2]            @ a write into the running block's own (watched) page: fault, drop, retry
    bl target               @ + 5
    svc #1                  @ 6
    ldr r1, =0xe2800064     @ add r0, r0, #100
    str r1, [pc, #-4]       @ the very next instruction, in the same block
    add r0, r0, #1
    svc #1                  @ 106
    svc #0
target:
    add r0, r0, #1
    bx lr
    .ltorg
'''

IMB = r'''
_start:
    mov r0, #0
    ldr r2, =0x30002000     @ a code buffer in data memory
    ldr r1, =0xe2800001     @ add r0, r0, #1
    str r1, [r2]
    ldr r1, =0xe12fff1e     @ bx lr
    str r1, [r2, #4]
    mov r3, #8
    svc #3                  @ IMB before the first run
    blx r2
    svc #1                  @ 1
    ldr r1, =0xe2800002     @ add r0, r0, #2: the page is watched now
    str r1, [r2]
    mov r3, #8
    svc #3                  @ IMB after the write (the write fault dropped the block already)
    blx r2
    svc #1                  @ 3
    mov r2, #0
    mvn r3, #0
    svc #3                  @ IMB over the whole 4 GB (our own block included): must terminate
    ldr r2, =0xfffff000
    mov r3, #0x1000
    svc #3                  @ the last page
    svc #1                  @ 3
    svc #0
    .ltorg
'''

DROPSTORM = r'''
_start:
    mov r0, #0
    mov r4, #2
outer:
chain:
    .rept 2000
    add r0, r0, #1
    b 1f
1:
    .endr
chain_end:
    svc #1                  @ 2000, then 4000
    ldr r2, =chain
    ldr r3, =(chain_end - chain)
    svc #3                  @ IMB over the 2000 chained blocks: one invalidation, 2000 drops
    subs r4, r4, #1
    bne outer
    svc #0
    .ltorg
'''

VOLATILE = r'''
_start:
    mov r0, #0
    ldr r2, =0x30003000     @ generated code: add r0, r0, #i; bx lr, rewritten 20 times
    ldr r5, =0xe2800000
    ldr r6, =0xe12fff1e
    str r6, [r2, #4]
    mov r4, #1
1:  orr r1, r5, r4
    str r1, [r2]            @ no IMB: write faults until the page turns volatile, then the self-check
    blx r2
    add r4, r4, #1
    cmp r4, #21
    bne 1b
    svc #1                  @ 210
    mov r4, #1
2:  orr r1, r5, r4
    str r1, [r2]
    mov r3, #8
    svc #3                  @ with IMB
    blx r2
    add r4, r4, #1
    cmp r4, #21
    bne 2b
    svc #1                  @ 420
    svc #0
    .ltorg
'''

SAMEPAGE = r'''
_start:
    mov r0, #0
    adr r2, counter
    mov r4, #50
1:  ldr r1, [r2]
    add r1, r1, #1
    str r1, [r2]            @ data beside the running loop, in its page
    subs r4, r4, #1
    bne 1b
    ldr r0, [r2]
    svc #1                  @ 50
    svc #0
counter: .word 0
'''

KWRITE = r'''
_start:
    mov r0, #0
    bl target               @ + 1 (the page is watched now)
    ldr r2, =target
    ldr r3, =0xe2800010     @ add r0, r0, #16
    svc #4                  @ the kernel writes it (its write faults: xr_write_fault, retry); our block is dropped
    bl target               @ + 16
    svc #1                  @ 17
    svc #6                  @ two writers fault on the page: the first releases it, the second is stale: both retry
    ldr r2, =0x30005000
    svc #6                  @ a writable page we never watched: not ours
    ldr r2, =0x31000000
    svc #6                  @ a page the guest may not write: not ours
    ldr r2, =0x31000000     @ a kernel write the guest may not do: a real fault for the kernel
    svc #4
    svc #0
target:
    add r0, r0, #1
    bx lr
    .ltorg
'''

FAULTS = r'''
_start:
    mov r0, #0x10
    mov r1, #0x11
    ldr r2, =0x40000010
    ldr r3, [r2]            @ 1: read of an unmapped page
    ldr r2, =0x3000fffe
    ldr r3, [r2]            @ 2: a word crossing into the unmapped page: the first missing byte
    ldr r2, =0x31000000
    str r1, [r2]            @ 3: write to a page the guest may only read
    bl romfn                @ ROM code: translated, page not watched
    ldr r2, =romfn
    str r1, [r2]            @ 4: write to ROM code: a guest fault, not a retry
    ldr r2, =0x30000000
    ldm r2, {r4, r5}
    ldr r2, =0x3000fff8
    stm r2, {r4-r7}         @ 5: a multiple crossing into the unmapped page at its third access
    svc #0
    .ltorg
.section .rom, "ax"
romfn:
    add r0, r0, #1
    bx lr
.text
'''

STOP = r'''
_start:
    mov r0, #0
loop:
    add r0, r0, #1
    b loop
exit:
    svc #0
'''

STOP_IND = r'''
_start:
    mov r0, #0
    adr r5, loop
loop:
    add r0, r0, #1
    bx r5                   @ the loop's only edge: an indirect jump that hits its own inline cache
exit:
    svc #0
'''

THUMB_SMC = r'''
_start:
    ldr r5, =tstart
    bx r5
    .ltorg
.thumb
.thumb_func
tstart:
    movs r0, #0
    bl ttarget              @ + 1
    svc #1                  @ 1
    ldr r1, =0x3009         @ adds r0, #9
    adr r2, ttarget
    strh r1, [r2]           @ Thumb write into its own watched page: retry key carries the Thumb bit
    bl ttarget              @ + 9
    svc #1                  @ 10
    svc #0
    .balign 4
.thumb_func
ttarget:
    adds r0, #1
    bx lr
    .ltorg
'''

COLLIDE = r'''
_start:
    mov r0, #0
    ldr r5, =0xe12fff1e     @ bx lr
    ldr r2, =0x50000000     @ pages 0x50000 and 0x500e9 share a bucket of 256 (hash_bits 8)
    ldr r3, =0x500e9000
    ldr r1, =0xe2800001
    str r1, [r2]
    str r5, [r2, #4]
    ldr r1, =0xe2800002
    str r1, [r3]
    str r5, [r3, #4]
    blx r2                  @ + 1
    blx r3                  @ + 2 (now both blocks are on one page chain: [0x500e9, 0x50000])
    ldr r1, =0xe2800010
    str r1, [r2]            @ drop page 0x50000: its block sits behind the other page's on the chain
    blx r2                  @ + 16
    blx r3                  @ + 2
    ldr r1, =0xe2800020
    str r1, [r3]
    blx r3                  @ + 32
    blx r2                  @ + 16
    svc #1                  @ 69
    svc #0
    .ltorg
'''

LIFETIME = r'''
_start:
    mov r0, #0
    svc #5                  @ our page invalidated, cache flushed and refilled by another thread; we return into our block
    add r0, r0, #1
    svc #1                  @ 1
    svc #0
    .balign 4096
filler:
    .rept 1600              @ past a 64 KB cache (the code-size work made blocks smaller: 700 no longer filled it)
    add r0, r0, #1
    b 1f
1:
    .endr
    svc #0
'''

VANISH = r'''
_start:
    mov r0, #7
    svc #1
    svc #0
second:
    mov r0, #1
    svc #7                  @ the host thread dies inside this exec call
    svc #0
'''


PARK = r'''
_start:
    mov r0, #0
    mov r7, #0
    ldr r4, =ITER
1:  add r0, r0, #3
    bl f                    @ ARM call, return through bx lr (an inline cache)
    ldr r5, =tf
    blx r5                  @ interworking call through a register
    qadd r0, r0, r7         @ a helper call (r7 = 0): the helper variant parks Main here
    subs r4, r4, #1
    bne 1b                  @ a backward link: the stop check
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
    .rept 1600              @ past a 64 KB cache (the code-size work made blocks smaller: 700 no longer filled it)
    add r0, r0, #1
    b 1f
1:
    .endr
    svc #0
'''


def park_expect(n):
    r0 = 0
    for _ in range(n):
        r0 = (((r0 + 3) ^ 2) + 1) & 0xffffffff
    return r0


LOOP = r'''
_start:
    mov r0, #0
    ldr r4, =ITER
1:  add r0, r0, #3
    bl f
    tst r0, #1
    addne r0, r0, #1
    subs r4, r4, #1
    bne 1b
    svc #1
    svc #0
f:  eor r0, r0, #2
    bx lr
    .ltorg
'''

RELOAD = r'''
_start:
    mov r0, #0
    ldr r2, =0x30004000     @ "a loaded module": f = add r0, r0, #1; bx lr
    ldr r1, =0xe2800001
    str r1, [r2]
    ldr r1, =0xe12fff1e
    str r1, [r2, #4]
    mov r3, #8
    svc #3
    mov r4, #3
1:  blx r2                  @ one call site: its inline cache holds f's block
    subs r4, r4, #1
    bne 1b
    svc #1                  @ 3
    ldr r1, =0xe2800064     @ unload, another module at the same address: add r0, r0, #100
    str r1, [r2]
    mov r3, #8
    svc #3
    mov r4, #2
2:  blx r2                  @ the old cache must not run the old block
    subs r4, r4, #1
    bne 2b
    svc #1                  @ 203
    ldr r6, =back           @ a caller in that module returns through g's inline cache (bx lr)
    ldr r1, =0xe12fff35     @ blx r5 (g)
    str r1, [r2]
    ldr r1, =0xe2800001     @ add r0, r0, #1   (the return site)
    str r1, [r2, #4]
    ldr r1, =0xe12fff16     @ bx r6
    str r1, [r2, #8]
    mov r3, #12
    svc #3
    ldr r5, =g
    bx r2
back:
    svc #1                  @ 205 (g +1, return site +1)
    ldr r1, =0xe2800032     @ the return site reloaded: add r0, r0, #50
    str r1, [r2, #4]
    mov r3, #12
    svc #3
    ldr r6, =back2
    bx r2
back2:
    svc #1                  @ 256: g's bx lr cache must not return into the old block
    svc #8                  @ a flush with every block chained (from an exec call)
    ldr r6, =back3
    bx r2
back3:
    svc #1                  @ 307
    svc #0
g:  add r0, r0, #1
    bx lr
    .ltorg
'''

ALL = 0xff   # every switch: EPOCH 1, LOCKFREE 2, CHAIN 4, IC 8, COMPACT 0x10, FLAGS 0x20, LITERAL 0x40, CHECKS 0x80

# XR_OPT_CHECKS: a multiple whose shared check fails (it reaches 0xC0000000, or straddles 0x80000000: a needless recheck)
# runs again checked per access; every fault stays exact at its instruction with the base not written back
KCHECK = r'''
_start:
    mov r0, #0x10
    ldr r2, =0xbffffff8
    ldm r2, {r4-r7}         @ 1: shared check fails (0xc0000004); per access: the first one, unmapped
    ldr r2, =0xfffffff0
    ldm r2!, {r4, r5}       @ 2: per access: the kernel check of the first
    ldr r2, =0x7ffffffc
    stmdb r2!, {r4, r5}     @ 3: straddles nothing (0x7ffffff4..0x7ffffff8): unmapped, signal path
    ldr r2, =0x7ffffffc
    ldm r2, {r4, r5}        @ 4: 0x7ffffffc | 0x80000000: a needless recheck, then the unmapped first access
    add r0, r0, #1
    svc #1
    svc #0
    .ltorg
'''

# XR_OPT_LITERAL: literal loads (ARM word, signed byte, Thumb word) from read-only code fold to constants; the loader
# rewrites a literal and invalidates it (exec 9): the block that folded it is dropped and the new value is seen
LITERAL = r'''
_start:
    bl f
    svc #1                  @ 5
    mov r0, r1
    svc #1                  @ ffffff80 (ldrsb)
    ldr r2, =lit
    ldr r3, =7
    svc #9                  @ the loader rewrites lit and invalidates it
    bl f
    svc #1                  @ 7
    blx tf
    svc #1                  @ 80001234
    svc #0
    .ltorg
f:  ldr r0, lit
    ldrsb r1, lb
    bx lr
lit: .word 5
lb: .byte 0x80, 0, 0, 0
.thumb
.thumb_func
tf: ldr r0, tlit
    bx lr
    .align 2
tlit: .word 0x80001234
'''


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc, qemu-aarch64, llvm-mc, ld.lld')
class Optimised(unittest.TestCase):
    """P3b: the switches (XR_OPT_EPOCH 1, LOCKFREE 2, CHAIN 4, IC 8; 0x100 poisons reused regions) and the lifetime
    orders of plan 5.5 with chaining"""

    def test_loop_passes_per_switch(self):
        src = LOOP.replace('ITER', '20000')
        want = [park_expect(0)]
        r0 = 0
        for _ in range(20000):
            r0 = ((r0 + 3) ^ 2) & 0xffffffff
            if r0 & 1:
                r0 += 1
        res = {}
        for o in (0, 1, 3, 5, 9, 0xf, 0x10, 0x20, ALL):
            r = run('loop%x' % o, src, opts=o)
            self.assertEqual(r['out'], [r0], o)
            res[o] = r
        self.assertEqual(res[0]['st_passes'], 3 * 20000 + 2)
        self.assertEqual(res[1]['st_svc_exits'], 2)
        self.assertEqual(res[3]['st_lockfree_hits'], res[3]['st_passes'] - res[3]['st_translations'])
        self.assertEqual(res[5]['st_links'], 4)
        self.assertEqual(res[5]['st_passes'], 20000 + 6)          # only the bx lr returns still pass
        self.assertEqual(res[9]['st_ic_fills'], 1)
        self.assertLess(res[0xf]['st_passes'], 10)
        self.assertEqual(res[0x10]['st_passes'], res[0]['st_passes'])     # COMPACT alone: the plain exits, smaller
        self.assertEqual(res[ALL]['st_passes'], res[0xf]['st_passes'])
        self.assertEqual(res[ALL]['st_links'], res[0xf]['st_links'])
        del want

    def test_literal_folding_and_reload(self):
        """XR_OPT_LITERAL: same results with and without it; it folds only from read-only code (rocode=1), never from
        a writable page; a loader write + invalidation of a folded literal is seen at once"""
        want = [5, 0xffffff80, 7, 0x80001234]
        for opts, ro, folds in ((0, 1, False), (0x40, 1, True), (ALL, 1, True), (ALL, 0, False), (0x40, 0, False)):
            r = run('lit_%x_%d' % (opts, ro), LITERAL, opts=opts, rocode=ro)
            self.assertEqual(r['out'], want, (opts, ro))
            self.assertEqual(r['st_literal_blocks'] > 0, folds, (opts, ro))

    def test_regression_indirect_loop_stops_with_merged_stop_check(self):
        """code size (2026-12-01): XB_OPT_COMPACT folds an inline cache's stop check into its key compare (a stop
        request is a miss) and the shared miss stub checks the stop word; a loop whose only edge is an indirect jump
        hitting its own inline cache must still stop (without that check the miss went on to the jump table, which
        found the block again: the thread never stopped)"""
        for o in (ALL, 0x19, 0x9):
            r = run('stop_ind_%x' % o, STOP_IND, mode='stop', exit='exit', opts=o)
            s = r['syms']
            for ex, line in zip(r['stop_exit'], r['stop_regs']):
                self.assertEqual(ex, 'stop 0 00000000 0', o)
                self.assertEqual(regs(line)[0][15], s['loop'], o)
            self.assertEqual(r['stop_more'], [1, 1, 1], o)
            self.assertGreaterEqual(r['st_ic_fills'], 1, o)

    def test_chained_loop_still_stops(self):
        """plan 5.5: a two-instruction loop of one self-linked block stops at its backward link's check"""
        r = run('stop_all', STOP, mode='stop', exit='exit', opts=ALL)
        s = r['syms']
        for ex, line in zip(r['stop_exit'], r['stop_regs']):
            self.assertEqual(ex, 'stop 0 00000000 0')
            self.assertEqual(regs(line)[0][15], s['loop'])
        self.assertEqual(r['stop_more'], [1, 1, 1])
        self.assertGreaterEqual(r['st_links'], 1)

    def test_unload_reload_same_address_through_old_caches(self):
        """plan 5.5: code at one address replaced (IMB = unload + load): call-site and return inline caches and links
        into the old blocks are undone at the drop; a flush with everything chained"""
        for o in (0, 1, 5, 9, ALL, ALL | 0x100):
            r = run('reload%x' % o, RELOAD, opts=o)
            self.assertEqual(r['out'], [3, 203, 205, 256, 307], o)
            self.assertEqual(r['exited'], 1)
            if o & 8:
                self.assertGreater(r['st_unlinks'], 0)

    def test_drop_and_flush_while_parked_in_translated_code(self):
        """a timer diversion parks Main anywhere in xr_run (its blocks, the stubs, the lock-free dispatcher) and another
        thread invalidates Main's page / flushes the cache under it: Main runs on correctly (reused regions are
        poisoned with udf: running one would trap)"""
        n = 40000
        src = PARK.replace('ITER', str(n))
        for opts, act in ((0, 1), (0, 2), (ALL | 0x100, 1), (ALL | 0x100, 2), (ALL | 0x100, 3), (3 | 0x100, 3),
                          (5 | 0x100, 3), (9 | 0x100, 3)):
            r = run('park%x_%d' % (opts, act), src, mode='park', act=act, n=30, opts=opts)
            self.assertEqual(r['out'], [park_expect(n)], (opts, act))
            self.assertEqual(r['exited'], 1)
            self.assertGreater(r['park_count'][0] if isinstance(r['park_count'], list) else r['park_count'], 0)

    def test_regression_cache_full_while_parked_regions_reused(self):
        """another thread fills a 64 KB cache while Main is parked: the region Main may be in is retired, not reused
        until Main passed a quiescent point (wait=1: an intrusion only after Main announced a newer epoch).
        Bug 2026-12-01 (first P3b draft): a parked thread was taken to hold every region retired after its epoch, so
        a filler running while Main was parked used up all four regions (XR_E_CACHE_HELD); now a thread holds only the
        region active at its epoch (region-local jump tables, the dispatcher's epoch re-check)"""
        n = 40000
        src = PARK.replace('ITER', str(n))
        r = run('parkfill', src, mode='park', act=6, n=8, wait=1, cache=0x10000, filler='filler', opts=ALL | 0x100)
        self.assertEqual(r['out'], [park_expect(n)])
        self.assertEqual(r['exited'], 1)
        self.assertGreaterEqual(r['st_retires'], 2)
        self.assertGreaterEqual(r['st_region_maps'], 2)
        self.assertGreaterEqual(r['st_region_reuses'], 1)
        self.assertEqual(r['st_cache_held'], 0)
        self.assertNotIn('park_second_exit', r)
        # the longest flush is reported with its parts (2026-12-02: the Pixel's 168 ms flush had no breakdown)
        self.assertGreater(r['st_flush_max_ticks'], 0)
        parts = r['st_flush_max_blocks_ticks'] + r['st_flush_max_pages_ticks'] + r['st_flush_max_pick_ticks']
        self.assertGreater(parts, 0)
        self.assertLessEqual(parts, r['st_flush_max_ticks'])
        self.assertLessEqual(r['st_flush_max_protect_calls'], r['st_flush_max_protect_pages'])

    def test_regression_retire_asks_threads_to_leave_instead_of_unlinking(self):
        """Bug 2026-12-02 (Pixel, the 808, 128 MB cache): every cache full undid every link of the retired region (one
        code patch and its I-cache maintenance per site, ~590k) with the lock held: a 398 ms stall ("XLAT: longest
        stalls: cache flush 398530 us"). Now a retire only marks the blocks dead and sets XR_STOP_LEAVE in the stop word
        of each thread that may still be in the region; Main, parked in its chained loop while another thread fills a
        64 KB cache over and over, leaves at its next backward exit. Reused regions are poisoned (0x100): stale code would
        trap. No link is undone, no XR_STOP reaches the caller for a leave, the regions are reused"""
        n = 40000
        src = PARK.replace('ITER', str(n))
        for opts in (ALL | 0x100, 0x6eff | 0x100):
            r = run('leave%x' % opts, src, mode='park', act=6, n=8, wait=1, cache=0x10000, filler='filler', opts=opts)
            self.assertEqual(r['out'], [park_expect(n)], hex(opts))
            self.assertEqual(r['exited'], 1)
            self.assertGreaterEqual(r['st_retires'], 2, hex(opts))
            self.assertEqual(r['st_unlinks'], 0, hex(opts))
            self.assertGreater(r['st_links'], 0, hex(opts))
            self.assertGreaterEqual(r['st_region_leaves'], 1, hex(opts))
            self.assertGreaterEqual(r['st_region_reuses'], 1, hex(opts))
            self.assertEqual(r['st_cache_held'], 0, hex(opts))
            self.assertLessEqual(r['st_stops'], 9, hex(opts))   # n + 1 park stop requests at most: a leave is no XR_STOP
            self.assertNotIn('park_second_exit', r)

    def test_drop_flush_and_refill_while_inside_a_helper(self):
        """plan 5.5: Main parked inside a helper (qadd) while another thread invalidates its page, flushes and fills
        the cache, every intrusion at a later qadd after Main announced a newer epoch"""
        n = 3000
        src = PARK.replace('ITER', str(n))
        r = run('parkhelper', src, mode='park', act=7, n=6, helper=1, cache=0x10000, filler='filler',
                opts=ALL | 0x100)
        self.assertEqual(r['out'], [park_expect(n)])
        self.assertEqual(r['park_in_helper'], [6])
        self.assertGreaterEqual(r['st_region_reuses'], 1)

    def test_every_region_held_is_an_error_not_a_crash(self):
        """one region, Main parked in a helper (so in that region) while a second thread fills the cache: no region is
        free (XR_E_CACHE_HELD for the filler, counted, no crash); Main itself finishes correctly"""
        n = 3000
        src = PARK.replace('ITER', str(n))
        r = run('parkheld', src, mode='park', act=4, n=1, helper=1, cache=0x10000, filler='filler', regions=1,
                opts=ALL | 0x100)
        self.assertEqual(r['out'], [park_expect(n)])
        self.assertIn('error 0 00000000 7', ' '.join(r.get('park_second_exit', [])))
        self.assertGreaterEqual(r['st_cache_held'], 1)


LAZY = 0x200     # speed round 2: XR_OPT_LAZY (no fault tables in the region; rebuilt on demand)
LAZYLINKS = 0x1000   # + no link refs (links into dropped blocks found by region scans); turns LAZY on

# drop cost: NBIG chained blocks run once and stay live (unrelated code of the region), then a loop of 4 chained blocks
# invalidated (IMB) 200 times: every pass drops 4 blocks and translates them again
DROPCOST = r'''
_start:
    mov r0, #0
    b big
big:
    .rept NBIG
    add r0, r0, #1
    b 1f
1:
    .endr
    mov r4, #200
    b small
outer:
small:
    .rept 4
    add r0, r0, #1
    b 1f
1:
    .endr
small_end:
    ldr r2, =small
    ldr r3, =(small_end - small)
    svc #3                  @ IMB over the 4 small blocks: they drop, nothing else does
    subs r4, r4, #1
    bne outer
    svc #1                  @ NBIG + 800
    svc #0
    .ltorg
'''

# a block faults after its bytes changed and it was dropped (the loader rewrites the nop at pw while Main is inside the
# qadd helper, act 8), or after it was only dropped (act 1): XR_OPT_LAZY rebuilds its fault table from memory (hash
# checked) or from its copy (pages the guest may write)
STALE = r'''
_start:
    ldr r9, =0x40000000     @ unmapped
    mov r7, #0
pw: nop
    qadd r0, r0, r7         @ the helper parks Main: the loader rewrites pw / invalidates the page
    ldr r0, [r9]            @ a guest fault inside the dropped block
    svc #0
    .ltorg
'''


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc, qemu-aarch64, llvm-mc, ld.lld')
class Lazy(unittest.TestCase):
    """speed round 2, lazy metadata (XR_OPT_LAZY): fault tables rebuilt by emitting the block again, links into dropped
    blocks found by a scan; every result the same as with the tables kept"""

    def test_faults_exact_from_rebuilt_tables(self):
        for o in (0, ALL, ALL | 0xc00):     # + the shadow stack and traces (0xc00): rebuilt traces too
            for g in (0, 1):
                for name, src in (('faults', FAULTS), ('kcheck', KCHECK)):
                    a = run('lz_%s_%x_%d' % (name, o, g), src, mode='faults', opts=o, gbase=g)
                    self.assertEqual(a['st_meta_rebuilds'], 0)
                    for lz in (LAZY, LAZYLINKS):    # the hash in its own word (refs kept) / in the header
                        b = run('lz_%s_%x_%d_%x' % (name, o, g, lz), src, mode='faults', opts=o | lz, gbase=g)
                        self.assertEqual(b['main_exit'], a['main_exit'], (name, o, g, lz))
                        self.assertEqual(b['main_regs'], a['main_regs'], (name, o, g, lz))
                        self.assertEqual(b['st_meta_misses'], 0)
                        self.assertGreaterEqual(b['st_meta_rebuilds'], b['st_signal_faults'])
                        self.assertGreater(b['st_signal_faults'], 0)

    def test_regression_write_fault_unlinks_inline_caches_before_the_lock_goes(self):
        """bug 2026-12-01 (speed round 2): a write fault in translated code (xr_signal) dropped the rewritten block but
        did not undo the inline cache into it (the scan for links ran only in xr_invalidate/xr_write_fault): the next
        blx ran the old instruction (VOLATILE printed 71 instead of 210)"""
        for o in (LAZY | 9, LAZY | ALL, LAZYLINKS | 9, LAZYLINKS | ALL):
            for vol in (0, 4):
                r = run('lz_vol_%x_%d' % (o, vol), VOLATILE, opts=o, vol=vol)
                self.assertEqual(r['out'], [210, 420], (o, vol))
                if o & LAZYLINKS:
                    self.assertGreater(r['st_unlink_scans'], 0)
                else:
                    self.assertEqual(r['st_unlink_scans'], 0)      # refs kept: no scan
                    self.assertGreater(r['st_unlinks'], 0)

    def test_regression_drop_storm_one_scan(self):
        """bug 2026-12-02 (Pixel, the 808's device manager closing): dropped blocks were batched 64 per scan and each scan
        compared every site with every pending block: 22k drops = ~400 scans of a 100 MB region, the phone pegged for
        minutes. An invalidation of 2000 chained blocks must cost one or two scans, and run again correctly"""
        for o in (LAZY | ALL, LAZY | ALL | 0xc00, LAZYLINKS | ALL, LAZYLINKS | ALL | 0xc00):
            r = run('lz_storm_%x' % o, DROPSTORM, opts=o)
            self.assertEqual(r['out'], [2000, 4000], o)
            self.assertGreaterEqual(r['st_drops'], 2000, o)
            self.assertLessEqual(r['st_unlink_scans'], 3, (o, r['st_unlink_scans']))

    def test_regression_drop_cost_independent_of_region(self):
        """bug 2026-12-02 (Pixel, the 808 opening and closing apps): with XR_OPT_LAZY the links into a dropped block were
        found by reading every site of its region, so a drop cost O(region): 71k drops and 118k invalidations over a
        780k-block region put 26% of the CPU in the scans, 12% in translated code. XR_OPT_LAZY now keeps the refs
        (XR_OPT_LAZYLINKS is the scan): the sites and refs read per drop must not grow with the rest of the region"""
        for o in (ALL, LAZY | ALL, LAZY | ALL | 0xc00):
            v = {}
            for nbig in (500, 4000):
                r = run('lz_cost_%x_%d' % (o, nbig), DROPCOST.replace('NBIG', str(nbig)), opts=o, cache=0x400000)
                self.assertEqual(r['out'], [nbig + 800], (o, nbig))
                self.assertGreaterEqual(r['st_drops'], 800, (o, nbig))
                self.assertEqual(r['st_unlink_scans'], 0, (o, nbig))
                visited = r['st_unlink_sites_visited']
                # each dropped block: its own sites (a handful) + the refs into it (= links undone)
                self.assertLessEqual(visited, 4 * (r['st_unlinks'] + r['st_drops']), (o, nbig, visited))
                v[nbig] = visited
            self.assertLessEqual(v[4000], v[500] + 16, (o, v))      # the same work with 8x the unrelated blocks
        # the scan (XR_OPT_LAZYLINKS): every pass reads every site of the region, so the work grows with it
        v = {}
        for nbig in (500, 4000):
            r = run('lz_cost_ll_%d' % nbig, DROPCOST.replace('NBIG', str(nbig)), opts=LAZYLINKS | ALL, cache=0x400000)
            self.assertEqual(r['out'], [nbig + 800])
            self.assertGreaterEqual(r['st_unlink_scans'], 200)
            v[nbig] = r['st_unlink_sites_visited']
        self.assertGreater(v[4000], 4 * v[500], v)

    def test_region_holds_no_fault_tables_or_refs(self):
        # rocode: code-ro pages (the phone's ROM and code segments), else XR_OPT_LAZY keeps a copy of every block's bytes
        # rocode=2: the program is the ROM (XG_PAGE_ROM): only ROM blocks go without a table (review 2026-12-02)
        a = run('lz_basic', BASIC, opts=ALL, rocode=2)
        b = run('lz_basic_l', BASIC, opts=ALL | LAZY, rocode=2)
        c = run('lz_basic_ll', BASIC, opts=ALL | LAZYLINKS, rocode=2)
        d = run('lz_basic_lram', BASIC, opts=ALL | LAZY, rocode=1)     # a loaded code segment: tables kept
        self.assertEqual(d['out'], a['out'])
        self.assertGreater(d['st_cache_used'], b['st_cache_used'])
        self.assertEqual(b['out'], a['out'])
        self.assertEqual(c['out'], a['out'])
        # no fault tables but a hash word per block (with shared checks a block of this program has few fault entries:
        # about even here; the 808's numbers are in xlat_a64_size_test.py)
        self.assertLessEqual(b['st_cache_used'], a['st_cache_used'] + 8 * b['st_translations'])
        self.assertLess(c['st_cache_used'], b['st_cache_used'])        # and no refs
        self.assertEqual(b['st_translations'], a['st_translations'])
        self.assertEqual(c['st_translations'], a['st_translations'])

    def test_stale_block_fault(self):
        """a block whose page is invalidated while Main is inside it (a helper call) faults later. Exact when its bytes
        are unchanged (rebuilt from memory), kept (a page the guest may write: the copy) or when it is a loaded code
        segment rewritten under it (its fault table is kept: regression for the review of 2026-12-02, finding 4, which
        before was reported at the block's first instruction with registers from later on). Only the ROM rebuilds from
        memory; ROM rewritten under a running block (impossible on the phone) is still a counted miss"""
        nop2 = 0xe1a01001       # mov r1, r1: another nop
        for g, ro, act, exact, lz in ((g, ro, act, exact, lz) for g in (0, 1) for lz in (LAZY, LAZYLINKS)
                                      for ro, act, exact in ((1, 1, True), (0, 8, True), (1, 8, True), (2, 1, True),
                                                             (2, 8, False))):
            r = run('lz_stale_%d_%d_%d_%x' % (g, ro, act, lz), STALE, mode='park', act=act, n=1, helper=1, rocode=ro,
                    pw='pw', pv=nop2, opts=ALL | lz, gbase=g)
            s = r['syms']
            self.assertEqual(r['park_in_helper'], [1])
            self.assertEqual(r['main_exit'], ['fault 1 40000000 0'], (g, ro, act))
            pc = regs(r['main_regs'][0])[0][15]
            if exact:
                self.assertEqual(pc, s['pw'] + 8, (g, ro, act))      # the ldr after the qadd
                self.assertEqual(r['st_meta_misses'], 0, (g, ro, act))
            else:
                self.assertEqual(pc, s['_start'], (g, ro, act))
                self.assertEqual(r['st_meta_misses'], 1)

RSTACK = 0x400   # speed round 2: XR_OPT_RSTACK (the shadow return stack)

# calls and returns that keep the shadow stack in step and out of it: recursion deeper than its 63 entries (pop {pc}
# returns), calls that never return (a longjmp-style jump back: pushes pile up and overflow), a callee that changes its
# return address, Thumb push/pop with bl pairs
RS = r'''
_start:
    mov r0, #0
    mov r1, #300
    bl rec                  @ 300 nested calls, 300 returns
    svc #1                  @ 300
    mov r4, #1000
    ldr r6, =back
1:  bl nore                 @ never returns: jumps back through r6
back:
    subs r4, r4, #1
    bne 1b
    svc #1                  @ 1300
    bl skip                 @ returns one instruction further
    add r0, r0, #1000       @ skipped
    svc #1                  @ 1301
    ldr r5, =tmain
    blx r5
    svc #1                  @ 1301 + 3 * 7 = 1322
    svc #0
rec:
    push {r4, lr}
    add r0, r0, #1
    subs r1, r1, #1
    blne rec
    pop {r4, pc}
nore:
    add r0, r0, #1
    bx r6
skip:
    add lr, lr, #4
    add r0, r0, #1
    bx lr
    .ltorg
.thumb
.thumb_func
tmain:
    push {r4, lr}
    movs r4, #3
2:  bl tleaf
    subs r4, #1
    bne 2b
    pop {r4, pc}
.thumb_func
tleaf:
    adds r0, #7
    bx lr
.arm
'''


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc, qemu-aarch64, llvm-mc, ld.lld')
class ShadowStack(unittest.TestCase):
    """speed round 2, the shadow return stack (XR_OPT_RSTACK): results never depend on it (a hit goes to the landing of
    the very key it compared), overflow and mismatches empty it, a landing of a dropped block is an unlinked exit"""

    def test_in_and_out_of_step(self):
        for o in (ALL, ALL | RSTACK, ALL | RSTACK | LAZY, 1 | RSTACK):
            for g in (0, 1):
                r = run('rs_%x_%d' % (o, g), RS, opts=o, gbase=g)
                self.assertEqual(r['out'], [300, 1300, 1301, 1322], (o, g))
                self.assertEqual(r['exited'], 1)

    def test_programs_equal_with_and_without(self):
        for name, src, kw in (('basic', BASIC, {}), ('loop', LOOP.replace('ITER', '500'), {}),
                              ('park', PARK.replace('ITER', '300'), {})):
            a = run('rse_%s' % name, src, opts=ALL, **kw)
            b = run('rse_%s_rs' % name, src, opts=ALL | RSTACK, **kw)
            self.assertEqual(b['out'], a['out'], name)
            self.assertEqual(b['final_regs'], a['final_regs'], name)

    def test_drop_while_inside_the_callee(self):
        """Main parked in a helper inside a callee (PARK's f -> qadd is after the bl/blx) while its page is invalidated,
        the cache flushed and filled: the return's entry may name a landing in a dropped or retired block; results
        exact (the landing is an unlinked exit; a retired region is not reused while Main holds its epoch)"""
        n = 2000
        src = PARK.replace('ITER', str(n))
        for act in (1, 7):
            r = run('rspark%d' % act, src, mode='park', act=act, n=6, helper=1, cache=0x10000, filler='filler',
                    opts=ALL | RSTACK | 0x100)
            self.assertEqual(r['out'], [park_expect(n)], act)
            self.assertEqual(r['park_in_helper'], [6])

    def test_stop_still_reached_through_hits(self):
        """a loop whose only exits are calls and hit returns still stops (its backward branch checks)"""
        r = run('rsstop', STOP, mode='stop', exit='exit', opts=ALL | RSTACK)
        self.assertEqual(r['stop_more'], [1, 1, 1])
        self.assertEqual(r['exited'], 1)


SVCFAST = 0x2000     # speed round 3: XR_OPT_SVCFAST (the exec fast path)
P3B_NOW = ALL | LAZY | RSTACK | 0x800    # XR_OPT_P3B before speed round 3 (TRACE 0x800)

# speed round 3, the exec fast path: svc in loops and in a callee (fast), an svc that invalidates its own page every time
# (the block it returns into is dropped: its exit leads to the dispatcher), a flush inside exec (a region retired: the
# slow path), diversions (exec moves r15, ARM -> ARM, ARM -> Thumb, Thumb -> ARM), XG_CTX_DIRTY (the dispatcher clears
# it), a state flip with r15 kept (the next word runs as Thumb)
SVCF = r'''
_start:
    mov r0, #0
    mov r4, #40
1:  svc #2                  @ +1000 x 40
    subs r4, r4, #1
    bne 1b
    svc #1                  @ 40000
    bl callee               @ +2001
    svc #1                  @ 42001
    ldr r2, =2f
    bic r2, r2, #0xff
    bic r2, r2, #0xf00
    mov r3, #4096
    mov r4, #5
2:  svc #3                  @ invalidates the page of this very block
    add r0, r0, #1
    subs r4, r4, #1
    bne 2b
    svc #1                  @ 42006
    svc #8                  @ a flush inside exec: a region retired while offline
    add r0, r0, #1
    svc #1                  @ 42007
    ldr r2, =handler
    svc #10                 @ diverted: never comes back here
    ldr r0, =0xbad
    svc #1
    svc #0
handler:
    svc #1                  @ 42007
    mov r4, #0
    svc #11                 @ r0 + 1, r4 = 0x44, dirty
    add r0, r0, r4
    svc #13                 @ dirty 0
    svc #1                  @ 42076
    ldr r2, =thumbh
    svc #10                 @ into Thumb
    ldr r0, =0xbad
    svc #1
    svc #0
callee:
    push {r4, lr}
    svc #2
    svc #2
    add r0, r0, #1
    pop {r4, pc}
    .ltorg
.thumb
.thumb_func
thumbh:
    adds r0, #2
    svc #2                  @ a Thumb svc
    svc #1                  @ 43078
    ldr r2, =armt
    svc #10                 @ back to ARM
    svc #0
    .ltorg
.arm
.balign 4
armt:
    svc #12                 @ T flips, r15 stays: the next word runs as Thumb
    .word 0xdf012009        @ movs r0, #9; svc #1
    .word 0xdf0046c0        @ mov r8, r8; svc #0
    .ltorg
'''
SVCF_OUT = [40000, 42001, 42006, 42007, 42007, 42076, 43078, 9]


CTRACE = 0x4000      # speed round 3: XR_OPT_CTRACE (traces across calls)

# speed round 3, traces across calls: callees on another page inlined (ARM, Thumb, ARM <-> Thumb, ROM), a fault inside an
# inlined callee (exact: its pc, lr = the return address), the callee rewritten by a store in the very block that inlined
# it (a write fault: the block is on the callee's page chain), a Thumb caller of an ARM callee
CT = r'''
_start:
    mov r0, #0
    mov r4, #0
    ldr r6, =0x40000010
    bl leaf
    svc #1                  @ 1
    bl faulty               @ the callee's load faults (faults mode skips it)
    svc #1                  @ 2
    bl romfn
    svc #1                  @ 3
    ldr r2, =leaf
    ldr r3, =0xe2800064     @ add r0, r0, #100: leaf rewritten (no IMB: a write fault on its page)
    str r3, [r2]
    bl leaf
    svc #1                  @ 103
    blx tleaf
    svc #1                  @ 108
    ldr r2, =tcaller
    blx r2
    svc #1                  @ 117
    svc #0
    .ltorg
.thumb
.thumb_func
tcaller:
    push {r4, lr}
    blx aleaf
    adds r0, #2
    pop {r4, pc}
.thumb_func
tleaf:
    adds r0, #5
    bx lr
.arm
    .balign 4096
leaf:
    add r0, r0, #1
    bx lr
faulty:
    add r0, r0, #1
    ldr r1, [r6]            @ unmapped
    bx lr
aleaf:
    add r0, r0, #7
    bx lr
.section .rom, "ax"
romfn:
    add r0, r0, #1
    bx lr
.text
'''
CT_OUT = [1, 2, 3, 103, 108, 117]


# the caller's block (it inlined leaf, on another page) runs again after leaf changed: by a guest store (a write fault on
# leaf's page drops every block with bytes there, the caller's through its callee link) and by a loader write of exactly
# leaf's word in read-only code + xr_invalidate of that range (exec 9: the callee's range must overlap, not the page)
CT_WF = r'''
_start:
    mov r0, #0
    mov r4, #3
1:  bl leaf
    svc #1                  @ 1, 49, 81
    ldr r2, =leaf
    ldr r3, =0xe2800000
    orr r3, r3, r4, lsl #4  @ add r0, r0, #(r4 * 16): another word every time
    str r3, [r2]
    subs r4, r4, #1
    bne 1b
    svc #0
    .ltorg
    .balign 4096
leaf:
    add r0, r0, #1
    bx lr
'''
CT_LOADER = r'''
_start:
    mov r0, #0
    mov r4, #3
1:  bl leaf
    svc #1                  @ 1, 49, 81
    ldr r2, =leaf
    ldr r3, =0xe2800000
    orr r3, r3, r4, lsl #4  @ add r0, r0, #(r4 * 16): another word every time
    svc #9
    subs r4, r4, #1
    bne 1b
    svc #0
    .ltorg
    .balign 4096
other:
    .rept 16
    nop
    .endr
leaf:
    add r0, r0, #1
    bx lr
'''


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc, qemu-aarch64, llvm-mc, ld.lld')
class CallTraces(unittest.TestCase):
    """speed round 3 (XR_OPT_CTRACE): results, faults and stops never depend on whether a callee was inlined"""

    def test_exact_faults_smc_and_states(self):
        ref = run('ct_ref', CT, mode='faults', opts=P3B_NOW | SVCFAST)
        self.assertEqual(ref['out'], CT_OUT)
        self.assertEqual(ref['st_ctrace_blocks'], 0)
        s = ref['syms']
        self.assertEqual(ref['main_exit'], ['fault 1 40000010 0'])
        rg = regs(ref['main_regs'][0])[0]
        self.assertEqual(rg[15], s['faulty'] + 4)
        for o in (ALL | CTRACE, P3B_NOW | SVCFAST | CTRACE, CTRACE | 1, ALL | LAZY | CTRACE):
            for g in (0, 1):
                for insns in (0, 6):    # 6: blocks end inside callees (an exit at the callee's next instruction)
                    kw = {'insns': insns} if insns else {}
                    r = run('ct_%x_%d_%d' % (o, g, insns), CT, mode='faults', opts=o, gbase=g, **kw)
                    tag = (hex(o), g, insns)
                    self.assertEqual(r['out'], CT_OUT, tag)
                    self.assertEqual(r['main_exit'], ref['main_exit'], tag)
                    self.assertEqual(r['main_regs'], ref['main_regs'], tag)    # pc = faulty + 4, lr = the return
                    self.assertEqual(r['final_regs'], ref['final_regs'], tag)
                    self.assertGreaterEqual(r['st_ctrace_blocks'], 5, tag)
                    self.assertGreaterEqual(r['st_write_faults'], 1, tag)     # the store into leaf's page
                    if o & LAZY:
                        self.assertGreaterEqual(r['st_meta_rebuilds'], 1, tag)
                        self.assertEqual(r['st_meta_misses'], 0, tag)

    def test_callee_changed_under_its_caller(self):
        for o in (ALL | CTRACE, P3B_NOW | SVCFAST | CTRACE, ALL | LAZY | CTRACE):
            for g in (0, 1):
                r = run('ctwf_%x_%d' % (o, g), CT_WF, opts=o, gbase=g)
                self.assertEqual(r['out'], [1, 49, 81], (hex(o), g))
                self.assertGreaterEqual(r['st_ctrace_blocks'], 2, (hex(o), g))
                r = run('ctld_%x_%d' % (o, g), CT_LOADER, opts=o, gbase=g, rocode=1)
                self.assertEqual(r['out'], [1, 49, 81], (hex(o), g))
                self.assertGreaterEqual(r['st_ctrace_blocks'], 2, (hex(o), g))
                self.assertGreaterEqual(r['st_drops'], 2, (hex(o), g))

    def test_programs_equal_with_and_without(self):
        for name, src, kw in (('basic', BASIC, {}), ('loop', LOOP.replace('ITER', '300'), {}), ('rs', RS, {}),
                              ('park', PARK.replace('ITER', '300'), {}), ('svcf', SVCF, {}), ('icfill', ICFILL, {}),
                              ('vol', VOLATILE, {}), ('smc', SMC, {}), ('reload', RELOAD, {})):
            a = run('cte_%s' % name, src, opts=P3B_NOW | SVCFAST, **kw)
            for g in (0, 1):
                b = run('cte_%s_c%d' % (name, g), src, opts=P3B_NOW | SVCFAST | CTRACE, gbase=g, **kw)
                self.assertEqual(b['out'], a['out'], name)
                self.assertEqual(b['final_regs'], a['final_regs'], name)
                self.assertEqual(b['exited'], a['exited'], name)

    def test_stop_inside_an_inlined_callee_loop(self):
        """a loop whose backward branch is inside an inlined callee still stops"""
        src = '_start:\n    mov r0, #0\nloop:\n    bl body\n    b loop\nbody:\n    add r0, r0, #1\n' \
              '1:  subs r1, r1, #1\n    bpl 1b\n    mov r1, #3\n    bx lr\nexit:\n    svc #0\n'
        r = run('ctstop', src, mode='stop', exit='exit', opts=P3B_NOW | CTRACE)
        self.assertEqual(r['stop_more'], [1, 1, 1])
        self.assertEqual(r['exited'], 1)


# bug 2026-12-02 (Pixel, the 808's SettingsUtility.dll, XR_OPT_P3B 0x6eff): the back end refused a block (XB_BAD for a
# code window too small for it: tests/xlat_a64_emit_test.py FullWindows) and rt stopped the phone with XR_E_EMIT. Now a
# refused block is lifted again smaller (no traces or inlined callees, then half the instructions, down to one:
# st_emit_shrinks); only a one-instruction refusal is an error. The harness keys efail=N efst=S make the back end refuse
# every block of more than N instructions with status S
XB_FULL, XB_BAD, XB_TOO_MANY_TEMPS, XB_UNSUPPORTED = 1, 3, 4, 5
P3B_PHONE = P3B_NOW | SVCFAST | CTRACE      # 0x6eff, the phone's switches when the bug was found


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc, qemu-aarch64, llvm-mc, ld.lld')
class EmitFallback(unittest.TestCase):
    def test_regression_settingsutility_block_refused_lifts_smaller(self):
        progs = (('basic', BASIC, 'run', {}), ('loop', LOOP.replace('ITER', '300'), 'run', {}),
                 ('rs', RS, 'run', {}), ('smc', SMC, 'run', {}), ('ct', CT, 'faults', {}))
        for name, src, mode, kw in progs:
            for o in (P3B_PHONE, P3B_PHONE | LAZYLINKS, ALL):
                ref = run('ef_%s_%x' % (name, o), src, mode=mode, opts=o, **kw)
                self.assertEqual(ref['st_emit_shrinks'], 0, name)
                for efail, efst in ((1, XB_TOO_MANY_TEMPS), (3, XB_BAD), (2, XB_UNSUPPORTED), (5, XB_FULL)):
                    for g in (0, 1):
                        tag = (name, hex(o), efail, efst, g)
                        r = run('ef_%s_%x_%d_%d_%d' % (name, o, efail, efst, g), src, mode=mode, opts=o, gbase=g,
                                efail=efail, efst=efst, **kw)
                        self.assertEqual(r['out'], ref['out'], tag)
                        self.assertEqual(r['final_regs'], ref['final_regs'], tag)
                        self.assertEqual(r.get('main_exit'), ref.get('main_exit'), tag)
                        self.assertEqual(r.get('main_regs'), ref.get('main_regs'), tag)    # exact faults
                        if efail <= 2:
                            self.assertGreaterEqual(r['h_emit_refusals'], 1, tag)
                        self.assertEqual(r['st_emit_shrinks'], r['h_emit_refusals'], tag)   # one lift per refusal
                        self.assertEqual(r['st_meta_misses'], 0, tag)    # a shrunk block's fault table rebuilds exactly

    def test_one_instruction_refusal_is_an_error(self):
        for efst, reason in ((XB_TOO_MANY_TEMPS, 1 | XB_TOO_MANY_TEMPS << 8), (XB_BAD, 1 | XB_BAD << 8),
                             (XB_FULL, 3)):     # XR_E_EMIT | status << 8; XB_FULL in a whole window: XR_E_BLOCK_TOO_BIG
            r = run('ef_one_%d' % efst, BASIC, opts=P3B_PHONE, efail=0, efst=efst)
            self.assertEqual(r['main_exit'], ['error 0 00000000 %d' % reason], efst)
            self.assertGreaterEqual(r['st_emit_shrinks'], 1, efst)


# bug 2026-12-02 (speed round 3): an inline cache first reached after its target was translated was never filled (its
# misses went to the jump table, whose hits never reach the dispatcher): site B below paid the miss stub and the table on
# every call. Found through call traces (they duplicate call sites)
ICFILL = r'''
_start:
    mov r0, #0
    ldr r5, =g
    blx r5                  @ site A: g translated here
    mov r4, #200
1:  ldr r5, =g
    blx r5                  @ site B: g exists already
    subs r4, r4, #1
    bne 1b
    svc #1
    svc #0
g:  add r0, r0, #1
    bx lr
    .ltorg
'''


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc, qemu-aarch64, llvm-mc, ld.lld')
class InlineCaches(unittest.TestCase):
    def test_regression_cache_filled_when_its_target_exists(self):
        for o in (ALL, P3B_NOW, ALL & ~0x10):
            r = run('icfill_%x' % o, ICFILL, opts=o)
            self.assertEqual(r['out'], [201], hex(o))
            # site A, site B, g's return (to A's landing, then B's): B's fill is the one that was missing
            self.assertGreaterEqual(r['st_ic_fills'], 3, hex(o))


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc, qemu-aarch64, llvm-mc, ld.lld')
class SvcFast(unittest.TestCase):
    """speed round 3, the exec fast path (XR_OPT_SVCFAST): after exec the thread goes on in translated code only when
    the context still continues at the next instruction, it is not XG_CTX_DIRTY, no stop is pending and no region was
    retired meanwhile; results equal the dispatcher path (EPOCH alone) in every configuration"""

    def test_results_equal_dispatcher_path(self):
        ref = run('svcf_ref', SVCF, opts=1)
        self.assertEqual(ref['out'], SVCF_OUT)
        self.assertEqual(ref['dirty'], ['0'])
        self.assertEqual(ref['st_svc_fasts'], 0)
        for o in (1 | SVCFAST, ALL | SVCFAST, P3B_NOW | SVCFAST, SVCFAST | 0x100 | 4):
            for g in (0, 1):
                r = run('svcf_%x_%d' % (o, g), SVCF, opts=o, gbase=g)
                self.assertEqual(r['out'], SVCF_OUT, (hex(o), g))
                self.assertEqual(r['exited'], 1)
                self.assertEqual(r['dirty'], ['0'], (hex(o), g))
                self.assertEqual(r['final_regs'], ref['final_regs'], (hex(o), g))
                # 40 + 2 + 1 (Thumb) at least went on; the slow ones: flush, 3 diversions, dirty, flip, exits
                self.assertGreaterEqual(r['st_svc_fasts'], 43, (hex(o), g))
                self.assertGreaterEqual(r['st_svc_exits'], 6, (hex(o), g))
                self.assertGreater(r['st_drops'], 0)

    def test_dirty_context_goes_through_the_dispatcher(self):
        """XG_CTX_DIRTY set by exec: that svc leaves to the dispatcher (which clears the flag); the next one goes on"""
        src = '_start:\n    mov r0, #5\n    svc #11\n    svc #13\n    svc #1\n    svc #0\n'
        r = run('svcf_dirty', src, opts=ALL | SVCFAST)
        self.assertEqual(r['out'], [6])
        self.assertEqual(r['dirty'], ['0'])
        self.assertEqual(r['st_svc_fasts'], 2)      # svc #13 and svc #1; #11 (dirty) and #0 (stop) did not
        self.assertEqual(r['st_svc_exits'], 2)

    def test_fewer_passes(self):
        """the loop of 40 svc calls: without the fast path one pass per svc (at least), with it none once linked"""
        a = run('svcf_p_a', SVCF, opts=P3B_NOW)
        b = run('svcf_p_b', SVCF, opts=P3B_NOW | SVCFAST)
        self.assertEqual(a['out'], b['out'])
        self.assertLess(b['st_passes'] + 35, a['st_passes'])

    def test_lifetime_program_with_fast_path(self):
        """exec 5 invalidates the caller's block, flushes the cache and fills it from a second thread: the epoch moved,
        so the svc never returns into the retired region, which was reused (and poisoned with udf: 0x100) meanwhile"""
        for o in (ALL | SVCFAST | 0x100, P3B_NOW | SVCFAST | 0x100):
            r = run('svcf_life_%x' % o, LIFETIME, filler='filler', cache=0x10000, opts=o)
            self.assertEqual(r['exited'], 1, hex(o))
            self.assertEqual(r['out'], [1], hex(o))
            self.assertEqual(r['life_intact'], [0], hex(o))     # its memory was reused: returning there would crash
            self.assertGreaterEqual(r['st_region_reuses'], 1, hex(o))
            self.assertEqual(r['st_svc_fasts'], 1, hex(o))     # svc #1 only: svc #5 came back after a retire


@unittest.skipUnless(HAVE, 'needs aarch64-suse-linux-gcc, qemu-aarch64, llvm-mc, ld.lld')
class Run(unittest.TestCase):
    def test_straight_loops_calls_interworking_svc(self):
        r = run('basic', BASIC)
        self.assertEqual(r['exited'], 1)
        self.assertEqual(r['out'], [55, 165, 3172, 8172, 8173, 8174])
        self.assertEqual(r['st_guest_faults'], 0)
        self.assertGreater(r['st_translations'], 10)
        self.assertGreater(r['st_passes'], r['st_translations'])      # loops reuse their blocks
        self.assertEqual(r['st_lookup_misses'], r['st_translations'])

    def test_short_blocks_and_page_shift_16k(self):
        """one instruction per block, 16 KB host pages (protection granule of four guest pages)"""
        r = run('basic1', BASIC, insns=1, shift=14)
        self.assertEqual(r['out'], [55, 165, 3172, 8172, 8173, 8174])

    def test_smc_write_then_branch_without_imb(self):
        """write an instruction then call it; the write in the running block's page; the write right before the
        modified instruction in one block (we run the new one: ARM asks for an IMB there, README)"""
        r = run('smc', SMC)
        self.assertEqual(r['out'], [1, 6, 106])
        self.assertEqual(r['exited'], 1)
        self.assertGreaterEqual(r['st_write_faults'], 2)
        self.assertEqual(r['st_write_faults'], r['h_sig_retry'])
        self.assertGreaterEqual(r['st_oneshots'], 2)
        self.assertEqual(r['h_conv_bad'], 0)
        self.assertGreater(r['h_conv_checks'], 0)

    def test_regression_failed_protect_makes_page_volatile_not_watched(self):
        """review 2026-12-02: watch() ignored protect()'s result and marked the page watched; the guest's write then did
        not fault and the old translation ran (output 1, 2). Now the page turns volatile (self-checking blocks). The
        last write, into the running block without an IMB, may run the old or the new instruction (ARM asks for an IMB)"""
        for keys in ({'pfail': 1}, {'pfail': 1, 'mfail': 1}, {'pfail': 1, 'mfail': 1, 'gbase': 1}):
            r = run('smc', SMC, **keys)
            self.assertEqual(r['out'][:2], [1, 6], keys)
            self.assertIn(r['out'][2], (7, 106), keys)
            self.assertEqual(r['exited'], 1, keys)
            self.assertGreaterEqual(r['st_protect_failures'], 1, keys)
            self.assertGreaterEqual(r['st_volatile_pages'], 1, keys)

    def test_regression_failed_restore_faults_instead_of_retrying(self):
        """review 2026-12-02: a write fault released the page but ignored a failed restore and claimed a retry; the write
        faulted again (the stale-release path retried it forever). Now the guest gets the data abort at the store"""
        r = run('smc', SMC, rfail=1)
        self.assertEqual(r['out'], [1])
        self.assertGreaterEqual(r['st_protect_failures'], 1)
        self.assertEqual(r['st_write_faults'], 0)
        self.assertIn('main_exit fault 1', '\n'.join(r['lines']))

    def test_smc_thumb(self):
        r = run('tsmc', THUMB_SMC)
        self.assertEqual(r['out'], [1, 10])
        self.assertEqual(r['st_write_faults'], 1)
        self.assertEqual(r['st_oneshots'], 1)

    def test_regression_page_chain_collision(self):
        """bug 2026-12-01 (review, before the first run): the page chains followed the link of the slot whose page
        equals the walked page, not the slot that put the block on this bucket's chain, so two pages sharing a bucket
        could cross chains. 256 buckets: two code pages on one chain (COLLIDE: with the bug the first drop missed the
        block behind the other page's and its stale code ran: 39 instead of 69, checked); block chains collide (1600 filler
        blocks, drops from shared chains)"""
        r = run('collide', COLLIDE, hash=8)
        self.assertEqual(r['out'], [69])
        self.assertEqual(r['st_write_faults'], 2)
        r = run('life8', LIFETIME, cache=0x10000, filler='filler', hash=8)
        self.assertEqual(r['life_intact'], [0 if epoch_on() else 1])
        self.assertEqual(r['out'], [1])
        for name, src, out in (('smc8', SMC, [1, 6, 106]), ('vol8', VOLATILE, [210, 420]), ('basic8', BASIC, None)):
            r = run(name, src, hash=8, vol=4)
            if out:
                self.assertEqual(r['out'], out)
            self.assertEqual(r['exited'], 1)

    def test_smc_with_imb(self):
        r = run('imb', IMB)
        self.assertEqual(r['out'], [1, 3, 3])
        self.assertEqual(r['st_invalidates'], 4)

    def test_invalidate_whole_space_and_top_page(self):
        """IMB's last two calls: all of 4 GB (the running block included) and the last page"""
        r = run('imb_all', IMB)
        self.assertEqual(r['exited'], 1)
        self.assertEqual(r['st_live_blocks'], 3)          # everything dropped; three blocks translated since

    def test_volatile_promotion(self):
        """a page rewritten 40 times: 4 write faults, then volatile (no more faults), the self-check catches the
        rewrites without IMB; with IMB the drops come from xr_invalidate"""
        r = run('vol', VOLATILE, vol=4)
        self.assertEqual(r['out'], [210, 420])
        self.assertEqual(r['st_volatile_pages'], 1)
        self.assertEqual(r['st_write_faults'], 4)
        self.assertGreaterEqual(r['st_selfcheck_fails'], 15)

    def test_volatile_off_fault_and_drop_every_time(self):
        """the documented fallback (volatile_after 0): every rewrite is a write fault, always correct"""
        r = run('vol0', VOLATILE, vol=0)
        self.assertEqual(r['out'], [210, 420])
        self.assertEqual(r['st_volatile_pages'], 0)
        self.assertGreaterEqual(r['st_write_faults'], 38)
        self.assertEqual(r['st_selfcheck_fails'], 0)

    def test_data_beside_running_loop(self):
        r = run('same', SAMEPAGE, vol=8)
        self.assertEqual(r['out'], [50])
        self.assertEqual(r['st_write_faults'], 8)
        self.assertEqual(r['st_volatile_pages'], 1)
        r = run('same0', SAMEPAGE, vol=0)
        self.assertEqual(r['out'], [50])
        self.assertEqual(r['st_write_faults'], 50)

    def test_kernel_write_into_translated_page(self):
        """the kernel's own write (an IPC copy) faults, xr_write_fault drops and releases the page, the write runs
        again; the block that made the exec call is dropped while the thread is inside it and returns into it"""
        r = run('kwrite', KWRITE)
        self.assertEqual(r['out'], [17])
        self.assertEqual(r['h_kernel_retries'], 1)
        self.assertEqual(r['kernel_fault'], ['31000000'])
        s = r['syms']
        self.assertEqual(r['wf'], ['%08x 1 1' % s['target'], '30005000 0 0', '31000000 0 0'])
        self.assertEqual(r['st_stale_write_faults'], 1)
        self.assertEqual(r['st_kernel_write_faults'], 3)
        self.assertEqual(r['exited'], 1)

    def test_shared_checks_recheck_exact(self):
        """XR_OPT_CHECKS: faults after a failed shared check are those of the plain configuration"""
        res = {}
        for o in (0, 0x80, ALL):
            r = run('kcheck_%x' % o, KCHECK, mode='faults', opts=o)
            res[o] = r
            self.assertEqual(r['main_exit'][:4], ['fault 1 bffffff8 0', 'fault 1 fffffff0 0', 'fault 1 7ffffff4 0',
                                                  'fault 1 7ffffffc 0'], o)
            self.assertEqual([regs(x)[0][2] for x in r['main_regs'][:4]], [0xbffffff8, 0xfffffff0, 0x7ffffffc,
                                                                            0x7ffffffc], o)
            self.assertEqual(r['out'], [0x11], o)
        self.assertEqual(res[0]['st_rechecks'], 0)
        gview = int(os.environ.get('XR_GBASE', '0'), 16) != 0    # the guest view: the MMU checks, nothing to recheck
        self.assertEqual(res[0x80]['st_rechecks'], 0 if gview else 3)
        self.assertEqual(res[ALL]['st_rechecks'], 0 if gview else 3)

    def test_guest_view_faults_exact(self):
        """speed round 2, guest-base addressing (gbase=1: accesses through the guest view, no kernel check emitted): the
        guest faults of FAULTS and KCHECK are exactly those without the view (kernel addresses, a word crossing into an
        unmapped page, read-only pages, a multiple at its third access), at every switch, with no recheck"""
        for o in (0, 0x80, ALL):
            base = run('kc_nv_%x' % o, KCHECK, mode='faults', opts=o, gbase=0)
            view = run('kc_v_%x' % o, KCHECK, mode='faults', opts=o, gbase=1)
            self.assertEqual(view['main_exit'], base['main_exit'], o)
            self.assertEqual(view['main_regs'], base['main_regs'], o)
            self.assertEqual(view['out'], [0x11], o)
            self.assertEqual(view['st_rechecks'], 0, o)
            self.assertGreaterEqual(view['st_signal_faults'], 4, o)    # every one through the MMU and the signal path
            fb = run('f_nv_%x' % o, FAULTS, mode='faults', opts=o, gbase=0)
            fv = run('f_v_%x' % o, FAULTS, mode='faults', opts=o, gbase=1)
            self.assertEqual(fv['main_exit'], fb['main_exit'], o)
            self.assertEqual(fv['main_regs'], fb['main_regs'], o)
            self.assertEqual(fv['st_guest_faults'], 5, o)
            self.assertEqual(fv['st_write_faults'], 0, o)
            self.assertEqual(fv['h_conv_bad'], 0, o)

    def test_guest_faults_exact(self):
        r = run('faults', FAULTS, mode='faults')
        ex = r['main_exit']
        rg = [regs(x) for x in r['main_regs']]
        s = r['syms']
        self.assertEqual(ex[0], 'fault 1 40000010 0')
        self.assertEqual(rg[0][0][:4], [0x10, 0x11, 0x40000010, 0x33])
        self.assertEqual(rg[0][0][15], s['_start'] + 12)
        self.assertEqual(ex[1], 'fault 1 30010000 0')                     # the first byte that is not there
        self.assertEqual(rg[1][0][3], 0x33)
        self.assertEqual(ex[2], 'fault 1 31000000 0')                     # read-only for the guest: no retry
        self.assertEqual(ex[3], 'fault 1 %08x 0' % s['romfn'])            # ROM code: no retry
        self.assertEqual(rg[3][0][0], 0x11)                               # romfn ran once
        self.assertEqual(ex[4], 'fault 1 30010000 0')                     # stm: third access
        self.assertEqual(rg[4][0][2], 0x3000fff8)                         # base not written back
        self.assertEqual(r['exited'], 1)
        self.assertEqual(r['st_write_faults'], 0)
        self.assertEqual(r['st_guest_faults'], 5)
        self.assertEqual(r['h_conv_bad'], 0)
        self.assertGreaterEqual(r['h_conv_checks'], 5)

    def test_stop_exact_and_resume(self):
        r = run('stop', STOP, mode='stop', exit='exit')
        s = r['syms']
        self.assertEqual(r['early_stop'], ['1 0 %08x' % s['_start']])
        self.assertEqual(len(r['stop_exit']), 3)
        for ex, line in zip(r['stop_exit'], r['stop_regs']):
            self.assertEqual(ex, 'stop 0 00000000 0')
            rr, _ = regs(line)
            self.assertEqual(rr[15], s['loop'])
        self.assertEqual(r['stop_more'], [1, 1, 1])
        self.assertEqual(r['exited'], 1)

    def test_lifetime_drop_while_inside_and_cache_full(self):
        """exec 5: our block's page is invalidated (block dead), the cache flushed and refilled past full by a second
        thread (counted flushes, the allocation steps over our block), then we return into our block unharmed"""
        r = run('life', LIFETIME, cache=0x10000, filler='filler')
        self.assertEqual(r['life_dead'], [1])
        self.assertGreaterEqual(r['life_flushes'][0], 2)
        if epoch_on():
            # epoch lifetime: the thread is offline inside its exec call and returns through the dispatcher, so the
            # flushes may reuse its block's memory at once (and do: no other thread is online)
            self.assertEqual(r['life_intact'], [0])
            self.assertGreaterEqual(r['st_region_reuses'], 1)
            self.assertEqual(r['st_pinned_skips'], 0)
        else:
            self.assertEqual(r['life_intact'], [1])
            self.assertGreaterEqual(r['life_skips'][0], 1)
        self.assertEqual(r['second_exit'], ['stop 0 00000000 0'])
        self.assertEqual(regs(r['second_regs'][0])[0][0], 1600)   # the filler's blocks
        self.assertEqual(r['out'], [1])
        self.assertEqual(r['exited'], 1)
        self.assertGreaterEqual(r['st_cache_full'], 1)

    def test_thread_vanishes_inside_exec_fini_from_another_thread(self):
        r = run('vanish', VANISH, mode='vanish', second='second')
        self.assertEqual(r['vanish_pinned_before'], [1])
        self.assertEqual(r['vanish_pinned_after'], [0])
        self.assertEqual(r['out'], [7])
        self.assertEqual(r['exited'], 1)


if __name__ == '__main__':
    unittest.main()

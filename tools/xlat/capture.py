#!/usr/bin/env python3
"""capture: guest block captures (hosted-arm64 P2, plan 8.2) on the PC.

A capture (.xgc) is written by the hosted kernel's CAPTURE probe (htest --env CAPTURE=addr[:nth], nkern/linux/arm/
lxprobe.cpp): the inputs of one execution of one guest block. This tool runs it:

  capture.py info FILE.xgc                 what the capture holds
  capture.py native FILE.xgc [--json OUT]  the block run as real ARM code: src/hosted/xlat/replay/replay_native under
                                           qemu-arm's gdb stub, single-stepped to the block's end (our decoder says
                                           where a block ends: after a branch or pc write, before an svc)
  capture.py ir FILE.xgc [--json OUT]      the block through decode -> lift -> the IR evaluator
                                           (src/hosted/xlat/replay/replay_ir, a host program)
  capture.py replay FILE.xgc ...           native and IR, compared (exit 1 on a difference)
  capture.py jit FILE.xgc [--json OUT]     decode + lift + the a64 back end (src/hosted/xlat/replay/replay_jit, run
                                           under qemu-aarch64 from build/hosted/qemu/build-user64)
  capture.py compare A.json B.json         two results (native, the IR evaluator, later the JIT): registers, flags,
                                           VFP, memory writes, the exit

qemu-arm is an oracle program on the PC (plan 8): no QEMU code is used. Results are JSON:
  {"exit": addr, "thumb": 0/1, "reason": "branch|svc|undefined|limit", "insns": n, "r": [16], "cpsr": x,
   "d": [16], "fpscr": x, "writes": [[addr, "hex bytes"], ...]}
Original work for qembian.
"""
import argparse
import ctypes
import json
import os
import socket
import struct
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = os.path.join(ROOT, 'build', 'xlat', 'replay')
QEMU_ARM = os.path.join(ROOT, 'build', 'hosted', 'qemu', 'build-user', 'qemu-arm')
HDR = struct.Struct('<8s4I16I4I4I32Q')     # magic, version addr thumb nth, r[16], cpsr fpscr has_vfp npages, code_addr code_size pad pad, d[32]
MAX_INSNS = 64


class Capture:
    def __init__(self, path):
        data = open(path, 'rb').read()
        f = HDR.unpack_from(data, 0)
        if not f[0].startswith(b'XGCAP1') or f[1] != 1:
            raise SystemExit('capture: %s is not a version 1 capture' % path)
        self.addr, self.thumb, self.nth = f[2], f[3], f[4]
        self.r = list(f[5:21])
        self.cpsr, self.fpscr, self.has_vfp, npages = f[21:25]
        self.code_addr, self.code_size = f[25], f[26]
        self.d = list(f[29:61])
        self.pages = {}
        off = HDR.size
        for _ in range(npages):
            pa, rights = struct.unpack_from('<II', data, off)
            self.pages[pa] = (rights, data[off + 8:off + 8 + 4096])
            off += 8 + 4096

    def read(self, addr, n):
        pa = addr & ~0xfff
        if pa not in self.pages or (addr & 0xfff) + n > 4096:
            return None
        return self.pages[pa][1][addr & 0xfff:(addr & 0xfff) + n]


# ---- helpers built on demand ----
def build_xdw():
    """the decoder as a host library (src/hosted/xlat/replay/xdw.c)"""
    os.makedirs(OUT, exist_ok=True)
    lib = os.path.join(OUT, 'libxdw.so')
    srcs = [os.path.join(ROOT, 'src/hosted/xlat/replay/xdw.c'), os.path.join(ROOT, 'src/hosted/xlat/decode/xd_decode.c')]
    deps = srcs + [os.path.join(ROOT, 'src/hosted/xlat/decode', p) for p in ('xd.h', 'gen/xd_gen.inc', 'gen/xd_ops.h')]
    if not os.path.exists(lib) or any(os.path.getmtime(s) > os.path.getmtime(lib) for s in deps):
        subprocess.run(['cc', '-std=c11', '-O2', '-shared', '-fPIC', '-o', lib] + srcs, check=True)
    x = ctypes.CDLL(lib)
    x.xdw_decode.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint32,
                             ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_uint32)]
    return x


def build_native():
    """replay_native: a 32-bit ARM program on the hosted runtime, built with htest's ARM32 flags"""
    sys.path.insert(0, os.path.join(ROOT, 'tools', 'hosted'))
    import htest
    os.makedirs(OUT, exist_ok=True)
    # the oracle CPU is the phone's (qemu-arm -cpu arm1176: ARMv6K, no ARMv7 instructions): helper and runtime for armv6k
    cc = [x if x != '-march=armv7ve' else '-march=armv6k' for x in htest.CC32]
    cc = [x if x != '--target=armv7a-linux-gnueabihf' else '--target=armv6k-linux-gnueabihf' for x in cc]
    exe = os.path.join(OUT, 'replay_native')
    src = os.path.join(ROOT, 'src/hosted/xlat/replay/replay_native.c')
    rt = []
    for s in sorted(os.listdir(os.path.join(htest.SRC, 'rt'))) + ['arm/' + n for n in sorted(os.listdir(os.path.join(htest.SRC, 'rt', 'arm')))]:
        p = os.path.join(htest.SRC, 'rt', s)
        if s.endswith(('.c', '.S')):
            o = os.path.join(OUT, 'rt_' + s.replace('/', '_') + '.o')
            if not os.path.exists(o) or os.path.getmtime(p) > os.path.getmtime(o):
                subprocess.run(cc + ['-c', p, '-o', o], check=True)
            rt.append(o)
    o = os.path.join(OUT, 'replay_native.o')
    if not os.path.exists(exe) or os.path.getmtime(src) > os.path.getmtime(exe):
        subprocess.run(cc + ['-c', src, '-o', o], check=True)
        subprocess.run(['aarch64-suse-linux-ld', '-m', 'armelf_linux_eabi', '-static', '-e', '_start',
                        '-Ttext-segment=0x10000', '-o', exe, o] + rt, check=True, capture_output=True)
    return exe


# ---- a minimal gdb remote protocol client (qemu-arm -g PORT) ----
class Gdb:
    def __init__(self, port):
        for _ in range(100):
            try:
                self.s = socket.create_connection(('127.0.0.1', port))
                break
            except OSError:
                time.sleep(0.05)
        else:
            raise SystemExit('capture: no gdb stub on port %d' % port)
        self.buf = b''
        self.ack = True     # qemu-arm's stub has no QStartNoAckMode (empty reply) and re-sends unacknowledged packets

    def _recv_packet(self):
        while True:
            i = self.buf.find(b'$')
            j = self.buf.find(b'#', i + 1) if i >= 0 else -1
            if i >= 0 and j >= 0 and len(self.buf) >= j + 3:
                body = self.buf[i + 1:j]
                self.buf = self.buf[j + 3:]
                if getattr(self, 'ack', True):
                    self.s.sendall(b'+')
                return body.decode('latin-1')
            chunk = self.s.recv(65536)
            if not chunk:
                raise SystemExit('capture: gdb stub closed the connection')
            self.buf += chunk

    def cmd(self, c):
        pkt = c.encode()
        self.s.sendall(b'$' + pkt + b'#%02x' % (sum(pkt) & 0xff))
        return self._recv_packet()

    def regs(self):
        """r0-r15 (the 'g' packet's first 16 words)"""
        g = self.cmd('g')
        return [struct.unpack('<I', bytes.fromhex(g[8 * i:8 * i + 8]))[0] for i in range(16)]

    def reg(self, n):
        v = self.cmd('p%x' % n)
        return int.from_bytes(bytes.fromhex(v), 'little') if v and not v.startswith('E') else None

    def mem(self, addr, n):
        out = b''
        while n:
            k = min(n, 1024)
            v = self.cmd('m%x,%x' % (addr, k))
            if v.startswith('E'):
                return None
            out += bytes.fromhex(v)
            addr += k
            n -= k
        return out


def target_regs(g):
    """register numbers of cpsr, fpscr and d0.. from the stub's target description"""
    xml = ''
    for name in ('target.xml',):
        off = 0
        while True:
            r = g.cmd('qXfer:features:read:%s:%x,fff' % (name, off))
            if not r or r[0] not in 'lm':
                break
            xml += r[1:]
            off += len(r) - 1
            if r[0] == 'l':
                break
    import re
    files = re.findall(r'<xi:include href="([^"]+)"', xml)
    regs, num = {}, 0
    for f in files or []:
        off, part = 0, ''
        while True:
            r = g.cmd('qXfer:features:read:%s:%x,fff' % (f, off))
            if not r or r[0] not in 'lm':
                break
            part += r[1:]
            off += len(r) - 1
            if r[0] == 'l':
                break
        for m in re.finditer(r'<reg ([^>]*)/>', part):
            attrs = dict(re.findall(r'(\w+)="([^"]*)"', m.group(1)))
            if 'regnum' in attrs:
                num = int(attrs['regnum'])
            regs[attrs['name']] = num
            num += 1
    return regs


def run_native(cap_path, cap):
    xdw = build_xdw()
    exe = build_native()
    port = 20000 + os.getpid() % 20000
    q = subprocess.Popen([QEMU_ARM, '-cpu', 'arm1176', '-g', str(port), exe, cap_path],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        g = Gdb(port)
        tr = target_regs(g)
        g.cmd('Z0,%x,%d' % (cap.addr, 2 if cap.thumb else 4))
        stop = g.cmd('c')
        g.cmd('z0,%x,%d' % (cap.addr, 2 if cap.thumb else 4))
        r = g.regs()
        if r[15] != cap.addr:
            raise SystemExit('capture: the helper did not reach the block (stop %s, pc %08x)' % (stop, r[15]))
        # the helper's jump slot below sp (replay_jump) is not the block's: put the captured bytes back before it runs
        slot = cap.read(r[13] - 4, 4)
        if slot is not None:
            g.cmd('M%x,4:%s' % (r[13] - 4, slot.hex()))
        insns, reason = 0, 'limit'
        kind, op = ctypes.c_uint32(), ctypes.c_uint32()
        while insns < MAX_INSNS:
            pc = g.regs()[15]
            cpsr = g.reg(tr.get('cpsr', 25))
            thumb = 1 if (cpsr or 0) & 0x20 else 0
            code = g.mem(pc, 4) or b''
            size = xdw.xdw_decode(pc, thumb, code, len(code), ctypes.byref(kind), ctypes.byref(op))
            if not size:
                reason = 'undecodable'
                break
            if kind.value == 2:
                reason = 'svc'
                break
            if kind.value == 3:
                reason = 'undefined'
                break
            g.cmd('s')
            insns += 1
            if kind.value == 1:
                reason = 'branch'
                break
        r = g.regs()
        cpsr = g.reg(tr.get('cpsr', 25)) or 0
        d = []
        if 'd0' in tr:
            d = [g.reg(tr['d0'] + i) for i in range(16)]
        fpscr = g.reg(tr['fpscr']) if 'fpscr' in tr else None
        writes = []
        for pa, (rights, data) in sorted(cap.pages.items()):
            now = g.mem(pa, 4096)
            if now is None or now == data:
                continue
            i = 0
            while i < 4096:
                if now[i] != data[i]:
                    j = i
                    while j < 4096 and now[j] != data[j]:
                        j += 1
                    writes.append([pa + i, now[i:j].hex()])
                    i = j
                else:
                    i += 1
        res = {'exit': r[15] & ~1, 'thumb': 1 if cpsr & 0x20 else 0, 'reason': reason, 'insns': insns, 'r': r,
               'cpsr': cpsr & 0xf80f0220, 'd': d, 'fpscr': fpscr, 'writes': writes, 'engine': 'native(qemu-arm)'}
        return res
    finally:
        q.kill()
        q.wait()


def build_ir():
    """replay_ir: decode + lift + IR evaluator on the host (src/hosted/xlat/replay/replay_ir.c)"""
    os.makedirs(OUT, exist_ok=True)
    x = os.path.join(ROOT, 'src/hosted/xlat')
    srcs = [os.path.join(x, 'replay/replay_ir.c'), os.path.join(x, 'decode/xd_decode.c'), os.path.join(x, 'ir/xi.c'),
            os.path.join(x, 'ir/xi_lift.c'), os.path.join(x, 'helpers/xh_int.c'), os.path.join(x, 'helpers/xh_vfp.c'),
            os.path.join(x, 'eval/xe_eval.c')]
    deps = srcs + [os.path.join(dp, f) for dp in (os.path.join(x, d) for d in ('decode', 'decode/gen', 'ir', 'helpers', 'eval'))
                   for f in os.listdir(dp) if f.endswith(('.h', '.inc'))]
    exe = os.path.join(OUT, 'replay_ir')
    if not os.path.exists(exe) or any(os.path.getmtime(d) > os.path.getmtime(exe) for d in deps):
        inc = []
        for d in ('decode', 'ir', 'helpers', 'eval'):
            inc += ['-I', os.path.join(x, d)]
        inc += ['-I', os.path.join(ROOT, 'src/hosted/guest')]
        subprocess.run(['cc', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror'] + inc + ['-o', exe] + srcs, check=True)
    return exe


def run_ir(cap_path):
    out = subprocess.run([build_ir(), cap_path], capture_output=True, text=True)
    if out.returncode:
        raise SystemExit('capture: replay_ir failed: %s%s' % (out.stdout, out.stderr))
    return json.loads(out.stdout)


QEMU_A64 = os.path.join(ROOT, 'build', 'hosted', 'qemu', 'build-user64', 'qemu-aarch64')
A64CC = shutil.which('aarch64-suse-linux-gcc') or shutil.which('aarch64-linux-gnu-gcc')


def have_jit():
    return bool(A64CC and os.path.exists(QEMU_A64))


def build_jit():
    """replay_jit: decode + lift + the a64 back end, an LP64 arm64 program run under qemu-aarch64
    (src/hosted/xlat/replay/replay_jit.c; hosted-arm64 P3a step 2)"""
    os.makedirs(OUT, exist_ok=True)
    x = os.path.join(ROOT, 'src/hosted/xlat')
    srcs = [os.path.join(x, 'replay/replay_jit.c'), os.path.join(x, 'decode/xd_decode.c'), os.path.join(x, 'ir/xi.c'),
            os.path.join(x, 'ir/xi_lift.c'), os.path.join(x, 'helpers/xh_int.c'), os.path.join(x, 'helpers/xh_vfp.c'),
            os.path.join(x, 'a64/xb_a64_emit.c'), os.path.join(x, 'a64/xb_a64_helpers.c'),
            os.path.join(x, 'a64/xb_a64_stubs.S')]
    deps = srcs + [os.path.join(dp, f) for dp in (os.path.join(x, d) for d in ('decode', 'decode/gen', 'ir', 'helpers', 'a64'))
                   for f in os.listdir(dp) if f.endswith(('.h', '.inc'))]
    exe = os.path.join(OUT, 'replay_jit')
    if not os.path.exists(exe) or any(os.path.getmtime(d) > os.path.getmtime(exe) for d in deps):
        inc = []
        for d in ('decode', 'ir', 'helpers', 'a64'):
            inc += ['-I', os.path.join(x, d)]
        inc += ['-I', os.path.join(ROOT, 'src/hosted/guest')]
        subprocess.run([A64CC, '-std=c11', '-O2', '-static', '-Wall', '-Wextra', '-Werror',
                        '-Wl,-Ttext-segment=0x7000000000'] + inc + ['-o', exe] + srcs, check=True)
    return exe


def run_jit(cap_path):
    out = subprocess.run([QEMU_A64, build_jit(), cap_path], capture_output=True, text=True)
    if out.returncode and not out.stdout.startswith('{'):
        raise SystemExit('capture: replay_jit failed: %s%s' % (out.stdout, out.stderr))
    return json.loads(out.stdout)


def compare(a, b):
    diffs = []
    for k in ('exit', 'thumb', 'reason', 'cpsr', 'fpscr'):
        if a.get(k) != b.get(k) and a.get(k) is not None and b.get(k) is not None:
            diffs.append('%s %s != %s' % (k, a.get(k), b.get(k)))
    for i in range(15):
        if a['r'][i] != b['r'][i]:
            diffs.append('r%d %08x != %08x' % (i, a['r'][i], b['r'][i]))
    if a.get('d') and b.get('d') and a['d'] != b['d']:
        diffs.append('VFP registers differ')
    if sorted(map(tuple, a['writes'])) != sorted(map(tuple, b['writes'])):
        diffs.append('memory writes differ: %s vs %s' % (a['writes'][:4], b['writes'][:4]))
    return diffs


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('info'); p.add_argument('file')
    p = sub.add_parser('native'); p.add_argument('file'); p.add_argument('--json')
    p = sub.add_parser('compare'); p.add_argument('a'); p.add_argument('b')
    p = sub.add_parser('ir'); p.add_argument('file'); p.add_argument('--json')
    p = sub.add_parser('jit'); p.add_argument('file'); p.add_argument('--json')
    p = sub.add_parser('replay'); p.add_argument('files', nargs='+')
    a = ap.parse_args()
    if a.cmd == 'info':
        c = Capture(a.file)
        print('block %08x %s, hit %d; cpsr %08x; VFP %s; %d pages: %s' % (c.addr, 'Thumb' if c.thumb else 'ARM', c.nth,
              c.cpsr, 'yes' if c.has_vfp else 'no', len(c.pages), ' '.join('%08x/%x' % (p, r) for p, (r, _) in sorted(c.pages.items()))))
        print(' '.join('r%d=%08x' % (i, v) for i, v in enumerate(c.r)))
        return 0
    if a.cmd == 'native':
        c = Capture(a.file)
        res = run_native(a.file, c)
        text = json.dumps(res)
        if a.json:
            open(a.json, 'w').write(text + '\n')
        print(text)
        return 0
    if a.cmd in ('ir', 'jit'):
        res = run_ir(a.file) if a.cmd == 'ir' else run_jit(a.file)
        text = json.dumps(res)
        if a.json:
            open(a.json, 'w').write(text + '\n')
        print(text)
        return 0 if 'error' not in res else 1
    if a.cmd == 'replay':
        bad = 0
        for fpath in a.files:
            c = Capture(fpath)
            n, i = run_native(fpath, c), run_ir(fpath)
            d = ['IR: ' + i['error']] if 'error' in i else compare(n, i)
            if i.get('uncaptured'):
                d.append('the block touched %08x outside the capture' % i['uncaptured'])
            line = '%s %s: %d instructions, %s; native vs IR: %s' % (os.path.basename(fpath), '%08x' % c.addr,
                   n['insns'], n['reason'], 'same' if not d else '; '.join(d))
            if have_jit():      # the third opinion: the a64 back end (P3a)
                j = run_jit(fpath)
                dj = ['JIT: ' + j['error']] if 'error' in j else compare(n, j)
                line += '; native vs JIT: %s' % ('same' if not dj else '; '.join(dj))
                d += dj
            print(line)
            bad += bool(d)
        return 1 if bad else 0
    if a.cmd == 'compare':
        d = compare(json.load(open(a.a)), json.load(open(a.b)))
        print('\n'.join(d) if d else 'same')
        return 1 if d else 0


if __name__ == '__main__':
    sys.exit(main())

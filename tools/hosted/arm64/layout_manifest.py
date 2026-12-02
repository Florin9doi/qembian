#!/usr/bin/env python3
"""layout_manifest: the layout of every structure the hosted kernel shares, under the ARM32 build and the arm64 ILP32
build, compared (hosted-arm64 P0.5, docs/hosted-eka2/arm64/p0-facts.md).

Method: header-only translation units (the user-side API headers; the kernel and driver headers) are compiled with
full debug types (-g -fno-eliminate-unused-debug-types -fstandalone-debug) by the ARM32 compiler of tools/hosted/htest.py
and by GCC 14 -mabi=ilp32 with the flags the ILP32 kernel uses. llvm-dwarfdump gives every struct/class/union with
its size, its bases and every data member's offset (bit-fields included). The two manifests are compared by
qualified name.

  python3 tools/hosted/arm64/layout_manifest.py                 # both TUs, report on stdout
  python3 tools/hosted/arm64/layout_manifest.py --json OUT.json  # + the full comparison
  python3 tools/hosted/arm64/layout_manifest.py --tu user        # one TU

A difference in a structure the user side and the kernel share (descriptors, RMessage2, SThreadCreateInfo, HAL and
driver capability packages, TRawEvent ...) would break the ILP32 kernel; kernel-internal ones only matter where a
binary we do not build uses them (none on hosted boots: p0-facts.md P0.3 B1).
"""
import argparse
import json
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
OUT = os.path.join(ROOT, 'build', 'hosted', 'arm64', 'layout')

# user-side API headers: what EUSER and the phone's user code see (structures passed to execs, IPC, drivers, HAL)
USER_HEADERS = [
    'e32def.h', 'e32cmn.h', 'e32std.h', 'e32base.h', 'e32des8.h', 'e32des16.h', 'e32capability.h', 'e32const.h',
    'e32err.h', 'e32event.h', 'e32hal.h', 'e32keys.h', 'e32ldr.h', 'e32ldr_private.h', 'e32lmsg.h', 'e32math.h',
    'e32msgqueue.h', 'e32property.h', 'e32power.h', 'e32rom.h', 'e32shbuf.h', 'e32svr.h', 'e32uid.h', 'e32ver.h',
    'e32debug.h', 'e32ktran.h', 'e32notif.h', 'e32btrace.h', 'u32std.h', 'u32hal.h', 'u32property.h',
    'd32comm.h', 'd32locd.h', 'd32soundsc.h', 'd32btrace.h', 'd32public.h', 'd32ethernet.h', 'd32video.h',
    'd32fir.h', 'd32camerasc.h', 'd32resmanus.h', 'dispchannel.h', 'rpipe.h', 'pixelformats.h', 'videodriver.h',
]
# kernel and driver headers (kernel mode)
KERNEL_HEADERS = [
    'nkern.h', 'kernel/kernel.h', 'kernel/kern_priv.h', 'kernel/kpower.h', 'kernel/kbma.h', 'kernel/kernboot.h',
    'kernel/klib.h', 'kernel/sproperty.h', 'kernel/sshbuf.h', 'kernel/cache.h',
    'drivers/locmedia.h', 'drivers/comm.h', 'drivers/soundsc.h', 'drivers/display.h', 'drivers/dpipe.h',
    'drivers/btrace.h', 'drivers/pbus.h',	# not ethernet.h (TStopMode clashes with comm.h), binpower.h (needs mconf.h)
]

# our board's shared structures (C): the GL channel (shared with the 64-bit glserver), the modem core, light and host
# bridge devices, the board config and host-bridge protocol of the stand-ins
BOARD_HEADERS = [
    'src/hosted/include/board/syborg_glchan.h', 'src/qemu-syborg/hw/arm/syborg_modem_core.h',
    'src/qemu-syborg/hw/arm/syborg_light.h', 'src/qemu-syborg/hw/arm/syborg_hostbridge.h',
    'src/qemu-syborg/hw/arm/syborg_ccpu.h', 'src/standins/_shared/hostbridge_proto.h',
]

GCCDECL = '''#define __declspec(x) __hosted_declspec_##x
#define __hosted_declspec_noreturn __attribute__((noreturn))
#define __hosted_declspec_dllexport
#define __hosted_declspec_dllimport
#define __hosted_declspec_notshared
'''

# differences by design: the runtime's per-CPU Linux structures (rt/<cpu>/hrt_cpu.h describe each CPU's Linux ABI)
# and the compiler's va_list (kernel-internal, never in a shared structure: a containing structure would differ too)
EXPECTED = {'__va_list', 'hsigcontext', 'hucontext', 'hsiginfo', 'htimespec'}

DEBUG_TYPES = ['-g', '-O0', '-fno-eliminate-unused-debug-types']


def htest():
    sys.path.insert(0, os.path.join(ROOT, 'tools', 'hosted'))
    import htest as h
    if not h.DEVICE:
        h.DEVICE = os.environ.get('SYBORG_DEVICE', 'nokia-808-rm807')
    return h


def flags(h, kernel):
    """(ARM32 command, ILP32 command) for one TU; kernel=False drops __KERNEL_MODE__ (the user side's view)"""
    kf = h.kernel_flags()
    if not kernel:
        kf = [f for f in kf if f != '-D__KERNEL_MODE__']
    extra = ['-I', os.path.join(h.SRC, 'kernel/linux'), '-I', os.path.join(h.SRC, 'memmodel/linux'),
             '-I', os.path.join(h.EKA, 'include/kernel'), '-I', os.path.join(h.EKA, 'include/drivers'),
             '-I', os.path.join(h.EKA, 'common'), '-I', os.path.join(h.SRC, 'include', 'board'),
             '-I', os.path.join(ROOT, 'src', 'qemu-syborg', 'hw', 'arm'), '-I', os.path.join(ROOT, 'src', 'standins', '_shared')]
    arm = h.CC32 + kf + extra + DEBUG_TYPES + ['-fstandalone-debug']
    os.makedirs(OUT, exist_ok=True)
    decl = os.path.join(OUT, 'gccdecl.h')
    if not os.path.exists(decl) or open(decl).read() != GCCDECL:
        open(decl, 'w').write(GCCDECL)
    gkf = [f for f in kf if f not in ('-fdeclspec',)]
    i = gkf.index('-include')               # the GCC prefix first: gcce.h includes symcpp.h itself
    gkf[i:i] = ['-include', decl]
    ilp = ['aarch64-suse-linux-gcc', '-mabi=ilp32', '-ffreestanding', '-fpermissive', '-fno-exceptions', '-w',
           '-I', os.path.join(h.SRC, 'rt'), '-I', os.path.join(h.SRC, 'rt', 'a64')] + gkf + extra + DEBUG_TYPES + \
        ['-femit-class-debug-always']     # GCC emits a class with virtual functions only beside its vtable otherwise
    return arm, ilp


def write_tu(name, headers, h):
    """a TU including every header that exists; returns its path"""
    lines = ['// generated by tools/hosted/arm64/layout_manifest.py']
    if name == 'board':
        lines += ['#define SYBMODEM_HOSTED 1', '#include <e32def.h>']
        lines += ['#include "%s"' % os.path.join(ROOT, hd) for hd in headers]
        headers = []
    for hd in headers:
        for base in (os.path.join(h.EKA, 'include'), h.EINC):
            if os.path.exists(os.path.join(base, hd)):
                lines.append('#include <%s>' % hd)
                break
    os.makedirs(OUT, exist_ok=True)
    path = os.path.join(OUT, "tu_%s.cpp" % name)
    text = '\n'.join(lines) + '\n'
    if not os.path.exists(path) or open(path).read() != text:
        open(path, 'w').write(text)
    return path


def compile_tu(cmd, src, obj):
    r = subprocess.run(cmd + ['-c', src, '-o', obj], capture_output=True, text=True)
    if r.returncode:
        errs = [l for l in r.stderr.splitlines() if 'error' in l]
        raise SystemExit('layout_manifest: %s failed:\n%s' % (cmd[0], '\n'.join(errs[:20])))


# ---- DWARF (llvm-dwarfdump text) -> {qualified name: {size, members: [(name, offset_bits, size_bits)], bases}} ----
ATTR = re.compile(r'^\s*(DW_AT_\w+)\s+\((.*)\)\s*$')
TAG = re.compile(r'^(0x[0-9a-f]+):(\s+)(DW_TAG_\w+)')
AGG = ('DW_TAG_structure_type', 'DW_TAG_class_type', 'DW_TAG_union_type')
SCOPE = AGG + ('DW_TAG_namespace',)


def attr_value(v):
    v = v.strip()
    m = re.match(r'^"(.*)"$', v)
    if m:
        return m.group(1)
    m = re.match(r'^(0x[0-9a-f]+)', v)
    if m:
        return int(m.group(1), 16)
    m = re.match(r'^(-?\d+)', v)
    if m:
        return int(m.group(1))
    return v


def parse_dwarf(text):
    """the aggregates of one compile unit's dump"""
    dies = []                   # (depth, tag, attrs)
    cur = None
    for line in text.splitlines():
        m = TAG.match(line)
        if m:
            cur = {'tag': m.group(3), 'depth': len(m.group(2)), 'attrs': {}, 'off': int(m.group(1), 16)}
            dies.append(cur)
            continue
        if line.strip() == 'NULL' or not line.strip():
            continue
        m = ATTR.match(line)
        if m and cur is not None:
            cur['attrs'][m.group(1)] = attr_value(m.group(2))
    out = {}
    anon = {}                   # DIE offset -> record of an unnamed aggregate (named by a typedef below)
    typedefs = []               # (name, target DIE offset)
    stack = []                  # (depth, name or None, record or None)
    for d in dies:
        while stack and stack[-1][0] >= d['depth']:
            stack.pop()
        tag, a = d['tag'], d['attrs']
        parent = stack[-1] if stack else None
        if tag in SCOPE:
            name = a.get('DW_AT_name')
            rec = None
            if tag in AGG and name and not a.get('DW_AT_declaration') and 'DW_AT_byte_size' in a:
                q = '::'.join([s[1] for s in stack if s[1]] + [name])
                rec = out.setdefault(q, {'kind': tag[7:-5], 'size': a['DW_AT_byte_size'], 'members': [], 'bases': []})
                if rec['members'] or rec['bases']:
                    rec = None  # already seen in this unit
            elif tag in AGG and not name and 'DW_AT_byte_size' in a:
                rec = anon[d['off']] = {'kind': tag[7:-5], 'size': a['DW_AT_byte_size'], 'members': [], 'bases': []}
            stack.append((d['depth'], name if name else None, rec))
            continue
        if parent and parent[2] is not None and d['depth'] == parent[0] + 2:
            rec = parent[2]
            if tag == 'DW_TAG_member' and not a.get('DW_AT_external') and 'DW_AT_data_member_location' in a or \
                    tag == 'DW_TAG_member' and 'DW_AT_data_bit_offset' in a:
                off = a.get('DW_AT_data_member_location', 0)
                bits = a['DW_AT_data_bit_offset'] if 'DW_AT_data_bit_offset' in a else (off * 8 if isinstance(off, int) else -1)
                rec['members'].append((a.get('DW_AT_name', '?'), bits, a.get('DW_AT_bit_size', 0)))
            elif tag == 'DW_TAG_member' and rec['kind'] == 'union':
                rec['members'].append((a.get('DW_AT_name', '?'), 0, a.get('DW_AT_bit_size', 0)))
            elif tag == 'DW_TAG_inheritance':
                off = a.get('DW_AT_data_member_location', 0)
                rec['bases'].append((str(a.get('DW_AT_type', '?')).split('"')[-2] if '"' in str(a.get('DW_AT_type', '')) else '?',
                                     off if isinstance(off, int) else -1))
        if tag == 'DW_TAG_typedef' and isinstance(a.get('DW_AT_type'), int) and a.get('DW_AT_name'):
            typedefs.append(('::'.join([s[1] for s in stack if s[1]] + [a['DW_AT_name']]), a['DW_AT_type']))
        if tag not in SCOPE:
            stack.append((d['depth'], None, None))
    for name, target in typedefs:
        if target in anon and name not in out:
            out[name] = anon[target]
    return out


def normalize(name):
    """template arguments spelled differently by the two compilers for the same types"""
    name = re.sub(r'\bunsigned long\b', 'unsigned int', name).replace('long int', 'int')
    return re.sub(r'\s+\*', '*', name).replace('std::__va_list', '__va_list')


def manifest(obj):
    text = subprocess.run(['llvm-dwarfdump', '--debug-info', obj], capture_output=True, text=True, check=True).stdout
    return {normalize(k): v for k, v in parse_dwarf(text).items()}


def compare(a, b):
    """differences between two manifests: {name: [what]}; plus names only in one"""
    diffs = {}
    for n in sorted(set(a) & set(b)):
        x, y, d = a[n], b[n], []
        if x['size'] != y['size']:
            d.append('size %d -> %d' % (x['size'], y['size']))
        vp = lambda k: k.replace('_vptr$', '_vptr.')
        mx = {vp(m[0]): m for m in x['members']}
        my = {vp(m[0]): m for m in y['members']}
        for k in mx:
            if k in my and (mx[k][1] != my[k][1] or mx[k][2] != my[k][2]):
                d.append('%s at %s -> %s' % (k, off(mx[k]), off(my[k])))
            elif k not in my:
                d.append('%s only in ARM32' % k)
        for k in my:
            if k not in mx:
                d.append('%s only in ILP32' % k)
        if [o for _, o in x['bases']] != [o for _, o in y['bases']]:
            d.append('bases %s -> %s' % (x['bases'], y['bases']))
        if d:
            diffs[n] = d
    return diffs, sorted(set(a) - set(b)), sorted(set(b) - set(a))


def off(m):
    return '%d' % (m[1] // 8) if m[1] % 8 == 0 and not m[2] else 'bit %d:%d' % (m[1], m[2])


def run_tu(name, headers, kernel, h):
    src = write_tu(name, headers, h)
    arm, ilp = flags(h, kernel)
    oa, oi = os.path.join(OUT, name + '-arm32.o'), os.path.join(OUT, name + '-ilp32.o')
    compile_tu(arm, src, oa)
    compile_tu(ilp, src, oi)
    # linked, so that the debug sections' relocations are applied (llvm-dwarfdump cannot apply ILP32 ones in a .o)
    ea, ei = oa[:-2] + '.elf', oi[:-2] + '.elf'
    for emu, o, e in (('armelf_linux_eabi', oa, ea), ('aarch64linux32', oi, ei)):
        subprocess.run(['aarch64-suse-linux-ld', '-m', emu, '-e', '0', '--unresolved-symbols=ignore-all',
                        '--noinhibit-exec', '-o', e, o], capture_output=True, check=True)
    return manifest(ea), manifest(ei)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--tu', choices=('user', 'kernel', 'board'), action='append')
    ap.add_argument('--json', help='write manifests and differences here')
    a = ap.parse_args()
    h = htest()
    tus = a.tu or ['user', 'kernel', 'board']
    report = {}
    for t in tus:
        ma, mi = run_tu(t, {'user': USER_HEADERS, 'kernel': KERNEL_HEADERS, 'board': BOARD_HEADERS}[t], t != 'user', h)
        diffs, only_a, only_i = compare(ma, mi)
        expected = {n: d for n, d in diffs.items() if n in EXPECTED}
        diffs = {n: d for n, d in diffs.items() if n not in EXPECTED}
        report[t] = {'expected': expected, 'types': len(set(ma) & set(mi)), 'diffs': diffs, 'only_arm32': only_a, 'only_ilp32': only_i,
                     'arm32': ma, 'ilp32': mi}
        print('== %s TU: %d types in both, %d differ (+%d by design: %s), %d only in ARM32, %d only in ILP32' %
              (t, len(set(ma) & set(mi)), len(diffs), len(expected), ' '.join(sorted(expected)), len(only_a), len(only_i)))
        for n, d in sorted(diffs.items()):
            print('  %-50s %s' % (n, '; '.join(d[:4]) + (' ...' if len(d) > 4 else '')))
    if a.json:
        json.dump(report, open(a.json, 'w'), indent=1, default=list)
    return 1 if any(r['diffs'] for r in report.values()) else 0


if __name__ == '__main__':
    sys.exit(main())

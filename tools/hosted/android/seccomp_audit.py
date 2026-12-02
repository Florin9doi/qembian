#!/usr/bin/env python3
"""Seccomp audit of the hosted-arm64 phone against Android's app filter (project android-app, M0;
docs/hosted-eka2/android/seccomp-audit.md).

Android's zygote installs a seccomp filter in every app process (and so in every program an app execs). bionic
generates it (libc/tools/genseccomp.py) from five lists, for arm64:

    allowed = (SYSCALLS.TXT - SECCOMP_BLOCKLIST_COMMON - SECCOMP_BLOCKLIST_APP)
              | SECCOMP_ALLOWLIST_COMMON | SECCOMP_ALLOWLIST_APP

matching on the system call number only (no argument checks in the app filter; app_zygote has its own). A call
outside the set gets SIGSYS. This tool finds what our arm64 build calls, two ways:

  * sources: every SYS_<name> / NU_SYS_<name> used in the files the a64 kn_efile is built from (A64_SOURCES), with the
    file and line; raw numbers (`mov x8, #N` in .S, hsys(N, ...)) too;
  * binaries: every `svc #0` in the nucleus (LP64) and the kernel image (ILP32) and the constant moved into x8/w8
    before it (aarch64 objdump), so a call made through a wrapper the source scan misses still shows.

    tools/hosted/android/seccomp_audit.py --fetch [TAG ...]   download the lists (default: android-13..16 + main) into
                                                            build/android-hosted/aosp/TAG/
    tools/hosted/android/seccomp_audit.py --snapshot         write tools/hosted/android/aosp-app-allowlist.json from
                                                            the downloaded lists (the tests use it offline)
    tools/hosted/android/seccomp_audit.py [--tag TAG] [--markdown]   the audit (exit 1 if a used call is not allowed)
"""
import argparse
import base64
import glob
import json
import os
import re
import subprocess
import sys
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
AOSP = os.path.join(ROOT, 'build', 'android-hosted', 'aosp')
SNAPSHOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'aosp-app-allowlist.json')
LISTS = ('SYSCALLS.TXT', 'SECCOMP_ALLOWLIST_COMMON.TXT', 'SECCOMP_ALLOWLIST_APP.TXT', 'SECCOMP_BLOCKLIST_COMMON.TXT',
         'SECCOMP_BLOCKLIST_APP.TXT')
TAGS = ('android-13.0.0_r1', 'android-14.0.0_r1', 'android-15.0.0_r1', 'android-16.0.0_r1', 'main')
GITILES = 'https://android.googlesource.com/platform/bionic/+/%s/libc/%s?format=TEXT'
UNISTD = 'kernel/uapi/asm-generic/unistd.h'

# the files the a64 phone (nucleus + kn_efile image) is built from (tools/hosted/htest.py build_a64 / kernel build)
A64_SOURCES = (
    'src/hosted/nucleus/*.[chS]',
    'src/hosted/rt/*.[ch]', 'src/hosted/rt/a64/*.[chS]',
    'src/hosted/nkern/linux/*.cpp', 'src/hosted/nkern/linux/*.h', 'src/hosted/nkern/linux/a64/*',
    'src/hosted/kernel/linux/*.cpp', 'src/hosted/kernel/linux/*.h', 'src/hosted/kernel/linux/a64/*',
    'src/hosted/memmodel/linux/*', 'src/hosted/guest/*.cpp', 'src/hosted/guest/*.h', 'src/hosted/guest/xlat/*',
    'src/hosted/variant/*', 'src/hosted/include/*.h', 'src/hosted/include/board/*.h',
    'src/hosted/xlat/decode/*.[chS]', 'src/hosted/xlat/ir/*.[chS]', 'src/hosted/xlat/helpers/*.[chS]',
    'src/hosted/xlat/a64/*.[chS]', 'src/hosted/xlat/unit/*.[chS]', 'src/hosted/xlat/rt/*.[chS]',
    'src/hosted/tests/kn_efile.cpp', 'src/hosted/tests/romload.h',
    'src/qemu-syborg/hw/arm/syborg_modem_core.c',
)
NAME_ENUMS = ('src/hosted/rt/a64/hrt_cpu.h', 'src/hosted/nucleus/nu_sys.h')

# What the filter cannot see: flags and kernel features our calls depend on, and where Android may still say no
# (SELinux, kernel version). Each: (what, where it is used: a regex over A64_SOURCES, what it needs, how M1 checks it).
FLAG_NOTES = (
    ('mmap MAP_FIXED_NOREPLACE (0x100000)', r'MAP_FIXED_NOREPLACE',
     'Linux 4.17+; older kernels ignore the flag and treat the address as a hint',
     'the nucleus compares the returned address (reservation, image segments): probe step 2'),
    ('memfd_create MFD_CLOEXEC, ftruncate to 3 GB, mmap MAP_SHARED of it with PROT_EXEC', r'memfd_create',
     'Linux 3.17+; SELinux: execute on the app\'s tmpfs file (memfd) [doubt: allowed for untrusted_app?]',
     'probe step 3 maps the user memfd RWX in both views'),
    ('fallocate FALLOC_FL_PUNCH_HOLE | KEEP_SIZE on the memfd', r'NU_SYS_fallocate|SYS_fallocate',
     'shmem hole punching (Linux 3.5+)', 'probe step 3 (unmap punches the test range)'),
    ('anonymous mmap/mprotect with PROT_EXEC (code cache, kernel image, ROM)', r'PROT_EXEC',
     'SELinux execmem: AOSP grants it to app domains [inferred: system/sepolicy app.te]', 'probe step 6'),
    ('clone VM|FS|FILES|SIGHAND|THREAD|SYSVSEM|SETTLS|PARENT_SETTID|CHILD_CLEARTID (raw, no libc)', r'CLONE_THREAD',
     'clone is in SECCOMP_ALLOWLIST_COMMON; flags are not filtered', 'probe step 4'),
    ('futex FUTEX_WAIT/FUTEX_WAKE, shared (0/1) and private (128/129: the scheduler\'s Park), with timeouts',
     r'FUTEX_WAIT', 'none (ops are not filtered)', 'probe step 4 (shared); the boot (private)'),
    ('rt_sigaction SA_SIGINFO|SA_RESTORER|SA_ONSTACK (own restorer), sigaltstack, tgkill SIGUSR2',
     r'SA_RESTORER|hsigaltstack', 'none', 'probe step 5'),
    ('prctl PR_SET_NAME (15, thread names), PR_SET_PTRACER (0x59616d61, hgl.cpp: lets the GL server read this process)', r'SYS_prctl',
     'prctl is allowed and options are not filtered; PR_SET_PTRACER fails with EINVAL without Yama, and the result '
     'is ignored [inferred]', 'the boot'),
    ('process_vm_readv on its own pid (hgl.cpp: the GL channel)', r'SYS_process_vm_readv',
     'allowed by the filter; on the own process no ptrace access check is needed [inferred]', 'only with GLCHAN (M3)'),
    ('open /dev/net/tun + ioctl TUNSETIFF (hmodem.cpp, packet data)', r'/dev/net/tun',
     'SELinux denies tun_device to untrusted apps [inferred]; only with HOST_NET_*, which the app does not set',
     'not used in M1; M4 uses VpnService'),
    ('socket/connect AF_UNIX (host bridge)', r'SYS_socket\b', 'allowed; paths in the app\'s files dir', 'M4'),
    ('execve (hexecve, rt/a64)', r'SYS_execve', 'allowed; exec of app data files is refused by SELinux (W^X, '
     'targetSdk 29+): the native library dir only', 'not used by the phone'),
)


# ---- the AOSP lists ----
def fetch(tags):
    for tag in tags:
        ref = 'refs/heads/main' if tag == 'main' else 'refs/tags/' + tag
        d = os.path.join(AOSP, tag)
        os.makedirs(d, exist_ok=True)
        for f in LISTS + (UNISTD,):
            data = base64.b64decode(urllib.request.urlopen(GITILES % (ref, f), timeout=60).read())
            open(os.path.join(d, os.path.basename(f)), 'wb').write(data)
        print('fetched', tag)


ARCH_MATCH = {'all', 'lp64', 'arm64'}


def parse_syscalls_txt(text, arch='arm64'):
    """bionic's SYSCALLS.TXT format -> the set of kernel call names for arch. Line: `type func[|alias...][:name[,name]]
    (args) archs`; the kernel name is after ':', else the function's name before any '|'."""
    names = set()
    for raw in text.splitlines():
        ln = raw.split('#', 1)[0].strip()
        if not ln or '(' not in ln or ')' not in ln:
            continue
        head, rest = ln.split('(', 1)
        archs = rest.rsplit(')', 1)[1].strip()
        if not archs:
            continue
        want = {a.strip() for a in archs.split(',')}
        if not (want & ARCH_MATCH) or (arch != 'arm64'):
            continue
        func = head.split()[-1]
        if ':' in func:
            calls = func.split(':', 1)[1].split(',')
        else:
            calls = [func.split('|', 1)[0]]
        names.update(c.strip() for c in calls if c.strip())
    return names


def app_allowed(lists):
    """the five lists' texts -> the arm64 app filter's names (genseccomp.py merge_names)"""
    base = parse_syscalls_txt(lists['SYSCALLS.TXT'])
    allow = parse_syscalls_txt(lists['SECCOMP_ALLOWLIST_COMMON.TXT']) | parse_syscalls_txt(lists['SECCOMP_ALLOWLIST_APP.TXT'])
    block = parse_syscalls_txt(lists['SECCOMP_BLOCKLIST_COMMON.TXT']) | parse_syscalls_txt(lists['SECCOMP_BLOCKLIST_APP.TXT'])
    return (base - block) | allow, base, allow, block


def parse_unistd(text):
    """asm-generic/unistd.h -> {nr: name} for a 64-bit process (__NR3264_x is x; fstatat is newfstatat)"""
    out = {}
    for name, nr in re.findall(r'#define __NR_(\w+) (\d+)', text):
        out.setdefault(int(nr), name)
    for name, nr in re.findall(r'#define __NR3264_(\w+) (\d+)', text):
        out[int(nr)] = {'fstatat': 'newfstatat'}.get(name, name)
    return out


def load_tag(tag):
    d = os.path.join(AOSP, tag)
    lists = {f: open(os.path.join(d, f)).read() for f in LISTS}
    nrs = parse_unistd(open(os.path.join(d, 'unistd.h')).read())
    return lists, nrs


def snapshot():
    snap = {'source': 'android.googlesource.com/platform/bionic libc/{%s}; generated by seccomp_audit.py --snapshot'
                      % ','.join(LISTS), 'tags': {}}
    nrs = {}
    for tag in TAGS:
        if not os.path.isdir(os.path.join(AOSP, tag)):
            continue
        lists, n = load_tag(tag)
        allowed, base, allow, block = app_allowed(lists)
        # app_compat: allowed to apps only by SECCOMP_ALLOWLIST_APP (old calls libc no longer makes: renameat, ...);
        # a later Android may drop them, so our code must not need them
        app_only = parse_syscalls_txt(lists['SECCOMP_ALLOWLIST_APP.TXT'])
        snap['tags'][tag] = {'allowed': sorted(allowed), 'blocked': sorted(block - allow),
                             'app_compat': sorted(app_only - base - parse_syscalls_txt(lists['SECCOMP_ALLOWLIST_COMMON.TXT']))}
        nrs.update(n)
    snap['arm64_nr'] = {str(k): v for k, v in sorted(nrs.items())}
    json.dump(snap, open(SNAPSHOT, 'w'), indent=0, sort_keys=True)
    print('wrote', SNAPSHOT, ', '.join(snap['tags']))


# ---- what we call ----
def our_names():
    """{name: nr} from our enums (SYS_x / NU_SYS_x)"""
    out = {}
    for f in NAME_ENUMS:
        for name, nr in re.findall(r'\b(?:NU_)?SYS_(\w+) = (\d+)', open(os.path.join(ROOT, f)).read()):
            out[name] = int(nr)
    return out


def a64_files():
    fs = []
    for g in A64_SOURCES:
        fs += sorted(glob.glob(os.path.join(ROOT, g)))
    return [f for f in fs if os.path.isfile(f)]


ENUM_LINE = re.compile(r'^\s*(?:enum\s*\{)?\s*(?:NU_)?SYS_\w+ = \d+')


def source_uses(files=None):
    """{name or '#nr': [file:line, ...]} of system calls named or numbered in the a64 sources (enum lines excluded)"""
    uses = {}
    for f in files or a64_files():
        rel = os.path.relpath(f, ROOT)
        for i, ln in enumerate(open(f, errors='replace'), 1):
            code = ln.split('//', 1)[0]
            if rel in NAME_ENUMS and ENUM_LINE.match(code):
                continue
            for name in re.findall(r'\b(?:NU_)?SYS_([a-z]\w*)\b', code):
                uses.setdefault(name, []).append('%s:%d' % (rel, i))
            for nr in re.findall(r'\bhsys(?:64)?\(\s*(\d+)\s*,', code):
                uses.setdefault('#' + nr, []).append('%s:%d' % (rel, i))
            if f.endswith('.S'):
                for nr in re.findall(r'mov\s+[xw]8,\s*#(\d+)', code):
                    uses.setdefault('#' + nr, []).append('%s:%d' % (rel, i))
    return uses


INSN = re.compile(r'^\s*([0-9a-f]+):\s+[0-9a-f]{8}\s+(\S+)\s*(.*)$')
FUNC = re.compile(r'^[0-9a-f]+ <([^>]+)>:')


def binary_svcs(path, objdump='aarch64-suse-linux-objdump'):
    """[(function, nr or None)] for every svc #0 in an aarch64 ELF (LP64 or ILP32): the constant last moved into
    x8/w8 before it in the same function (in listing order). svc keeps x8, so a loop or a later call that reuses the
    number without a new mov (the kernel's Park: futex; nu_main: mmap) still resolves. None: x8 came from elsewhere"""
    out = subprocess.run([objdump, '-d', path], capture_output=True, text=True, check=True).stdout
    res, fn, x8, consts, start = [], '?', None, set(), 0

    def close():
        # a loop that sets x8 below its svc (the kernel's Park: futex): the function's only constant
        for i in range(start, len(res)):
            if res[i][1] is None and len(consts) == 1:
                res[i] = (res[i][0], next(iter(consts)))
    for ln in out.splitlines():
        m = FUNC.match(ln)
        if m:
            close()
            fn, x8, consts, start = m.group(1), None, set(), len(res)
            continue
        m = INSN.match(ln)
        if not m:
            continue
        op, args = m.group(2), m.group(3)
        if op == 'svc':
            res.append((fn, x8))
        elif re.match(r'[xw]8,', args) and op not in ('str', 'stp', 'stur', 'cmp', 'cbz', 'cbnz', 'tbz', 'tbnz'):
            mm = re.match(r'[xw]8,\s*#(0x[0-9a-f]+|\d+)$', args.split('//')[0].strip())
            x8 = int(mm.group(1), 0) if op == 'mov' and mm else None
            if x8 is not None:
                consts.add(x8)
    close()
    return res


# svc sites whose number the scan cannot resolve, read by hand (objdump -d) [verified 2026-12-02]; a new unresolved site
# fails the audit until it is read and added here
HAND_CHECKED = {
    'nucleus:nu_main': ('mmap', 'the guest view\'s 8 GB reservation: x8 = 222 from the reservation mmap just before, '
                        'on another branch of the listing'),
}


def default_binaries():
    d = os.path.join(ROOT, 'build', 'hosted', 'htest', 'a64', 'nokia-808-rm807')
    return [p for p in (os.path.join(d, 'nucleus'), os.path.join(d, 'obj', 'kn_efile.img')) if os.path.exists(p)]


# ---- the audit ----
def audit(allowed, nr_names, binaries=None, files=None):
    """-> dict(rows, unresolved, problems): one row per call: name, nr, allowed, source sites, binary sites"""
    names = our_names()
    by_nr = {v: k for k, v in names.items()}
    by_nr.update({k: v for k, v in nr_names.items() if k not in by_nr})
    rows = {}

    def row(name):
        return rows.setdefault(name, {'name': name, 'nr': names.get(name), 'src': [], 'bin': [], 'allowed': None})
    for key, sites in source_uses(files).items():
        name = by_nr.get(int(key[1:]), key) if key.startswith('#') else key
        row(name)['src'] += sites
    unresolved = []
    for b in binaries if binaries is not None else default_binaries():
        for fn, nr in binary_svcs(b):
            site = '%s:%s' % (os.path.basename(b), fn)
            if nr is None and site in HAND_CHECKED:
                name = HAND_CHECKED[site][0]
                row(name)['bin'].append(site + ' (by hand)')
                continue
            if nr is None:
                unresolved.append(site)
                continue
            name = by_nr.get(nr, '#%d' % nr)
            r = row(name)
            r['nr'] = nr
            r['bin'].append('%s:%s' % (os.path.basename(b), fn))
    for r in rows.values():
        if r['nr'] is None and r['name'] in names:
            r['nr'] = names[r['name']]
        r['allowed'] = r['name'] in allowed
    problems = sorted(r['name'] for r in rows.values() if not r['allowed']) + ['unresolved:' + u for u in sorted(set(unresolved))]
    return {'rows': sorted(rows.values(), key=lambda r: (r['nr'] is None, r['nr'] or 0, r['name'])),
            'unresolved': sorted(set(unresolved)), 'problems': problems}


def flag_notes(files=None):
    text = {os.path.relpath(f, ROOT): open(f, errors='replace').read() for f in files or a64_files()}
    out = []
    for what, rx, needs, check in FLAG_NOTES:
        where = sorted(f for f, t in text.items() if re.search(rx, t))
        out.append((what, where, needs, check))
    return out


def markdown(tag, res, notes):
    lines = ['| nr | call | allowed (%s) | where (sources) | svc sites (binaries) |' % tag, '|---|---|---|---|---|']
    for r in res['rows']:
        src = ', '.join(sorted({s.split(':')[0].replace('src/hosted/', '') for s in r['src']})) or '-'
        bins = len(r['bin'])
        lines.append('| %s | `%s` | %s | %s | %d |' % (r['nr'] if r['nr'] is not None else '?', r['name'],
                                                    'yes' if r['allowed'] else '**NO**', src, bins))
    lines.append('')
    if res['unresolved']:
        lines.append('svc sites with no constant x8 (checked by hand): ' + ', '.join(res['unresolved']))
        lines.append('')
    lines += ['| flag / feature | used in | needs | checked by |', '|---|---|---|---|']
    for what, where, needs, check in notes:
        cells = (what, ', '.join(w.replace('src/hosted/', '') for w in where) or '(not found)', needs, check)
        lines.append('| %s | %s | %s | %s |' % tuple(c.replace('|', '\\|') for c in cells))
    return '\n'.join(lines)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--fetch', nargs='*', metavar='TAG')
    ap.add_argument('--snapshot', action='store_true')
    ap.add_argument('--tag', default='android-15.0.0_r1', help='AOSP tag of the lists (default %(default)s)')
    ap.add_argument('--markdown', action='store_true')
    a = ap.parse_args()
    if a.fetch is not None:
        fetch(a.fetch or TAGS)
        return 0
    if a.snapshot:
        snapshot()
        return 0
    snap = json.load(open(SNAPSHOT))
    if a.tag not in snap['tags']:
        sys.exit('seccomp_audit: no %s in %s (--fetch %s, then --snapshot)' % (a.tag, SNAPSHOT, a.tag))
    allowed = set(snap['tags'][a.tag]['allowed'])
    nr_names = {int(k): v for k, v in snap['arm64_nr'].items()}
    res = audit(allowed, nr_names)
    if a.markdown:
        print(markdown(a.tag, res, flag_notes()))
    else:
        for r in res['rows']:
            print('%4s %-20s %-4s src %d bin %d' % (r['nr'], r['name'], 'ok' if r['allowed'] else 'NO', len(r['src']),
                                                   len(r['bin'])))
        if res['unresolved']:
            print('unresolved svc sites:', ', '.join(res['unresolved']))
        print('%d calls, %d not allowed for apps (%s)%s' % (len(res['rows']), len(res['problems']), a.tag,
                                                           ': ' + ' '.join(res['problems']) if res['problems'] else ''))
    return 1 if res['problems'] else 0


if __name__ == '__main__':
    sys.exit(main())

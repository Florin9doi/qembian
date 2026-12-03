#!/usr/bin/env python3
"""htest: build and run the hosted-EKA2 kernel tests on the QEMU aarch64 `virt` machine.

The tests are 32-bit ARM Linux programs (src/hosted/tests/t_*.c, built freestanding on the hrt runtime in
src/hosted/rt with clang + the aarch64 binutils' armelf linker); an aarch64 init (src/hosted/init) runs
them in the guest and prints HTEST-* lines; this tool packs an initramfs, boots
build/hosted/linux (scripts/build-hosted-kernel.sh) on build/hosted/qemu (scripts/build-hosted-qemu.sh),
parses the console and exits non-zero when a test fails. docs/hosted-eka2/tests.md.

  python3 tools/hosted/htest.py                 # build all, run all
  python3 tools/hosted/htest.py t_svc t_tls     # only these
  python3 tools/hosted/htest.py --build-only
  python3 tools/hosted/htest.py -v              # the whole console
  python3 tools/hosted/htest.py -j 4            # the tests split over 4 QEMUs in parallel
  python3 tools/hosted/htest.py --matrix -j 2   # every machine config (1/2/4 CPUs, a55/max) in parallel
  options: --cpu cortex-a55|max  --smp N  --timeout S (per test)  --cp15 0|1|2  --append 'k=v ...'
"""
import argparse
import json
import glob
import os
import re
import shutil
import stat
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = os.path.join(ROOT, 'src/hosted')
OUT = os.path.join(ROOT, 'build/hosted/htest')
QEMU = os.path.join(ROOT, 'build/hosted/qemu/install/bin/qemu-system-aarch64')
KERNEL = os.path.join(ROOT, 'build/hosted/linux/arch/arm64/boot/Image')
# --arch a64 (hosted-arm64, docs/hosted-eka2/arm64/): the kernel as native arm64 ILP32 code under the nucleus, in a VM
# whose Linux cannot run 32-bit code at all (scripts/build-hosted-kernel.sh --nocompat)
KERNEL_NOCOMPAT = os.path.join(ROOT, 'build/hosted/linux-nocompat/arch/arm64/boot/Image')

EKA = os.path.join(ROOT, 'build/epocroot/sf/os/kernelhwsrv/kernel/eka')
EINC = os.path.join(ROOT, 'build/epocroot/epoc32/include')
NKLINUX = os.path.join(SRC, 'nkern', 'linux')
# the unmodified generic EKA2 nanokernel (EPL tree, scripts/setup-epocroot.sh) + our Linux platform layer
NKERN_GENERIC = ['nkern', 'nklib', 'nkerns', 'sched', 'dfcs', 'nk_timer']
# built-in kernel modules: (name for the renamed symbols, ROM file name it replaces, sources (relative to
# the EKA2 tree, or absolute)); the hosted kernel uses them where the ROM has the ARM image of the module
MODEM_CORE_DIR = os.path.join(ROOT, 'src/qemu-syborg/hw/arm')   # syborg_modem_core.c/.h (QEMU and hosted)
# the baseport's copies of our stand-ins (src/standins/<name>, relative includes resolve there)
STANDINS = os.path.join(ROOT, 'build/epocroot/sf/adapt/qemu/baseport/syborg/standins') + '/'
KMODULES = [
    ('Exstart', 'EXSTART.DLL', ['kernel/exstart.cpp']),
    ('Elocd', 'ELOCD.LDD', ['drivers/locmedia/locmedia.cpp', 'drivers/locmedia/dmasupport.cpp']),
    ('Medint', 'MEDINT.PDD', ['drivers/medint/iram.cpp']),
    ('Mednvmem', 'MEDNVMEMORY.PDD', [os.path.join(ROOT, 'build/epocroot/sf/adapt/qemu/baseport/syborg/mednvmemory/syborg_mednvmemory.cpp')]),
    # the device's stand-ins (src/standins) come from its profile's [[standins]]: device_standins()
    # EPL drivers
    ('Pipelib', 'PIPELIB.LDD', 'drivers/pipe/pipe.mmp'),
    ('Ecomm', 'ECOMM.LDD', 'drivers/ecomm/ecomm.mmp'),
    ('Ekeyb', 'EKEYB.DLL', os.path.join(ROOT, 'build/epocroot/sf/adapt/qemu/baseport/syborg/keyboard/keyboard.mmp')),
    ('Epointer', 'EPOINTER.DLL', os.path.join(ROOT, 'build/epocroot/sf/adapt/qemu/baseport/syborg/pointer/pointer.mmp')),
    ('Euart', 'EUART1.PDD', os.path.join(ROOT, 'build/epocroot/sf/adapt/qemu/baseport/syborg/serial/serial.mmp')),
    # the board's display: LCD.DLL (screen HAL, video RAM) on the framebuffer model; which build is the
    # device's ([kernel.lcd] target: lcd_n95 for the N95's native-landscape panel), see device_kmodules
    ('Lcd', 'LCD.DLL', 'device:kernel.lcd'),
]


def mmp_sources(mmp):
    """the source files of a Symbian .mmp (SOURCEPATH/SOURCE lines, relative to the .mmp)"""
    mmp = mmp if os.path.isabs(mmp) else os.path.join(EKA, mmp)
    here, out = os.path.dirname(mmp), []
    path = here
    for line in open(mmp, errors='ignore'):
        w = line.split('//')[0].split()
        if len(w) >= 2 and w[0].lower() == 'sourcepath':
            path = os.path.normpath(os.path.join(here, w[1]))
        elif len(w) >= 2 and w[0].lower() == 'source':
            out += [os.path.join(path, x) for x in w[1:]]
        elif len(w) >= 2 and w[0].lower() == 'userinclude':
            MMP_INCLUDES.setdefault(mmp, []).extend(os.path.normpath(os.path.join(here, x)) for x in w[1:])
        elif len(w) >= 2 and w[0].lower() == 'macro':
            MMP_MACROS.setdefault(mmp, []).extend(w[1:])
    return out


MMP_MACROS = {}        # .mmp -> its MACRO definitions
SRC_MACROS = {}        # source -> -D flags from its module's .mmp
DEVICE = None          # the device the kernel's per-device modules are built for (htest --rom)
# Everything compiled with kernel flags goes to a directory of its own per device: the kernel's CPU flavour
# (thread-ID registers) and the per-device modules (LCD.DLL from the profile) differ. Bug 2026-11-12: one shared
# kmod/Lcd.o was rebuilt only when its sources were newer, so another device's LCD.DLL could be reused.
BOUT = os.path.join(OUT, 'dev', 'generic')

# CPUs with the CP15 user thread-ID registers (cpudefs.h: ARMv6K and later): their EUSER keeps the thread's
# local data (TLS, heap) in a block TPIDRURW points at, and the kernel must reserve and fill it
# (__USERSIDE_THREAD_DATA__, u32std.h). The ARM kernels get it from the CPU type (the N8/808's syborgfx = ARM1176).
THREAD_ID_CPUS = {'arm1176', 'arm11mp', 'cortex-a8', 'cortex-a9'}


def device_get(key):
    """a value of the device profile (tools/device.py get), or None"""
    if not DEVICE:
        return None
    try:
        return subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'get', key],
                              env=dict(os.environ, SYBORG_DEVICE=DEVICE), capture_output=True, text=True,
                              check=True).stdout.strip() or None
    except subprocess.CalledProcessError:
        return None


_CPU = []
def device_cpu():
    """the device's CPU (board.cpu: arm1136 when the profile does not say)"""
    if not _CPU:
        _CPU.append((device_get('board.cpu') or 'arm1136').lower())
    return _CPU[0]


STANDIN_EXT = {'ldd': 'ldd', 'pdd': 'pdd', 'extension': 'pdd', 'kext': 'dll', 'kext-ldd': 'ldd'}


def sync_standins(src=os.path.join(ROOT, 'src/standins'), dst=STANDINS):
    """refresh the baseport's copy of src/standins (what the hosted build compiles). Bug 2026-11-28: only an ARM
    build for the syborg baseport (scripts/build-standins.sh on the N95) refreshed it, so a new stand-in (the
    808's nfcdrv) was missing from the hosted build and an edited one was built stale."""
    if not os.path.isdir(os.path.dirname(dst.rstrip('/'))):
        return
    shutil.copytree(src, dst, dirs_exist_ok=True)


def device_standins():
    """the profile's [[standins]] as built-in modules: (module name, ROM file name, .mmp), resolved as the ARM
    ROM build does (tools/device.py standin_mmp / standins_oby). Until 2026-11-12 the list was the N95's,
    written out here; the 808's ISA modem driver (isaaccessldd) had no hosted build and every IscApi client
    panicked IADUserApiPanic."""
    if not DEVICE:
        return []
    raw = device_get('standins')
    if not raw:
        return []
    sys.path.insert(0, os.path.join(ROOT, 'tools'))
    import device as devmodel
    sync_standins()
    out = []
    for st in json.loads(raw):
        if st.get('baseport'):          # a baseport binary under another ROM name: no stand-in source
            continue
        name = st['name']
        mod = 'S' + ''.join(p.capitalize() for p in re.split(r'[^A-Za-z0-9]+', name) if p)
        rom = '%s.%s' % (st.get('file', name), STANDIN_EXT[st['kind']])
        out.append((mod, rom, os.path.join(STANDINS, devmodel.standin_mmp(name))))
    return out


def device_kmodules():
    """KMODULES with the per-device entries resolved from the profile ('device:KEY') and its stand-ins"""
    out = []
    for mname, romname, msrcs in KMODULES:
        if isinstance(msrcs, str) and msrcs == 'device:kernel.lcd':
            target = device_get('kernel.lcd.target')
            mmp = os.path.join(STANDINS, 'lcd', '%s.mmp' % target) if target else None
            msrcs = mmp if mmp and os.path.exists(mmp) else \
                os.path.join(ROOT, 'build/epocroot/sf/adapt/qemu/baseport/syborg/fb/fb.mmp')
        out.append((mname, romname, msrcs))
    have = {r.lower() for _, r, _ in out}
    out += [m for m in device_standins() if m[1].lower() not in have]
    return out


MMP_INCLUDES = {}      # .mmp -> its USERINCLUDE dirs (mmp_sources fills it)

# EPL sources that clang does not accept as they are: compiled from a generated copy with the same meaning
# (source -> [(text, replacement)]). Each replacement must be what the phone's compiler made of it.
# the dynamic tick (src/hosted/nkern/linux/nkhost.cpp, N9 2026-12-02): NTimerQ's count is brought up to the clock
# before a timer starts from it or anything reads it, and a newly queued timer may wake the tick thread early
DYNAMIC_TICK_DECLS = 'void HostedTimerSync();\nvoid HostedTimerAdded();\nTUint32 HostedTickCount();\n'
SOURCE_FIXES = {
    # `a1<0` on a TAny*: GCC/RVCT compare pointers unsigned, never true; clang refuses ordered
    # pointer/zero comparisons
    'drivers/ecomm/d_comm.cpp': [('if (a1<0)', 'if ((TUint)a1<0u)')],
    'nkern/nk_timer.cpp': [
        ('#include "nk_priv.h"\n', '#include "nk_priv.h"\n' + DYNAMIC_TICK_DECLS),
        # OneShot(aTime, aDfc) and OneShot(aTime, TDfc&): from the count as of now
        ('\tiTriggerTime=TheTimerQ.iMsCount+(TUint32)aTime;\n\tTheTimerQ.Add(this);',
         '\tHostedTimerSync();\n\tiTriggerTime=TheTimerQ.iMsCount+(TUint32)aTime;\n\tTheTimerQ.Add(this);\n\tHostedTimerAdded();'),
        # Again: the "requested time is in the past" check against the count as of now
        ('\tTUint32 nextTick=TheTimerQ.iMsCount;', '\tHostedTimerSync();\n\tTUint32 nextTick=TheTimerQ.iMsCount;'),
        ('\tiTriggerTime=trigger;\n\tTheTimerQ.Add(this);', '\tiTriggerTime=trigger;\n\tTheTimerQ.Add(this);\n\tHostedTimerAdded();'),
        # the timer DFC's transfers into the final queues (from the ordered and holding queues) may bring work closer
        # than the tick thread's plan
        ('\tiPresent |= (1<<i);\n\taTimer->iState=NTimer::EFinal;\n\tpQ->Add(aTimer);',
         '\tiPresent |= (1<<i);\n\taTimer->iState=NTimer::EFinal;\n\tpQ->Add(aTimer);\n\tHostedTimerAdded();'),
        ],
    'nkern/nkerns.cpp': [
        ('EXPORT_C TUint32 NKern::TickCount()\n\t{\n\treturn NTickCount();',
         'TUint32 HostedTickCount();\nEXPORT_C TUint32 NKern::TickCount()\n\t{\n\treturn HostedTickCount();'),
        ],
    'kernel/stimer.cpp': [
        ('#include "execs.h"\n', '#include "execs.h"\n' + DYNAMIC_TICK_DECLS),
        ('NTickCount()', 'HostedTickCount()'),
        ('void msCallBack(TAny* aPtr)', 'TUint32 DiagMs, DiagMsAdded, DiagTickDfc, DiagSetTime;\nvoid msCallBack(TAny* aPtr)'),
        ('''	TTickQ& q=*(TTickQ*)aPtr;
	q.iTickDfc.Add();''', '''	TTickQ& q=*(TTickQ*)aPtr;
	TBool added = q.iTickDfc.Add();
	extern TUint32 DiagMs, DiagMsAdded; ++DiagMs; DiagMsAdded += added;'''),
        ('''	TTickQ& q=*(TTickQ*)aPtr;
	__ASSERT_DEBUG(q.iMsTimer.i_NTimer_iState==NTimer::EIdle, *(TInt*)0xdfc01bad=0);''', '''	TTickQ& q=*(TTickQ*)aPtr;
	extern TUint32 DiagTickDfc; ++DiagTickDfc;
	__ASSERT_DEBUG(q.iMsTimer.i_NTimer_iState==NTimer::EIdle, *(TInt*)0xdfc01bad=0);'''),
        ('''		tq.iMsTimer.iTriggerTime=tq.iLastMs;
		tq.iTickDfc.Cancel();''', '''		tq.iMsTimer.iTriggerTime=tq.iLastMs;
		{ extern TUint32 DiagSetTime; ++DiagSetTime; }
		tq.iTickDfc.Cancel();'''),
        ],
}


def fixed_source(src):
    """src itself, or a generated copy with SOURCE_FIXES applied (OUT/fixed/...)"""
    rel = os.path.relpath(src, EKA)
    fixes = SOURCE_FIXES.get(rel)
    if not fixes:
        return src
    out = os.path.join(OUT, 'fixed', rel)
    text = open(src).read()
    for a, b in fixes:
        if a not in text:
            sys.exit('htest: source fix %r no longer applies to %s' % (a, src))
        text = text.replace(a, b)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    if not os.path.exists(out) or open(out).read() != text:
        open(out, 'w').write(text)
    return out
SRC_INCLUDES = {}      # source -> extra include dirs (from its module's .mmp)
# entries: (module name, ROM file name, sources)

# the unmodified generic EKA2 kernel layer (kernel/ekern.mmp's generic sources, klib, common)
KERNEL_GENERIC = ['kernel/' + n for n in (
    'sglobals', 'device', 'eventq', 'sexec', 'sinit', 'skernel', 'sexecpers', 'scodeseg', 'sipc', 'notifier',
    'object', 'power', 'server', 'sha256', 'securerng', 'stimer', 'sutils', 'random', 'sprocess', 'sthread',
    'smqueue', 'sproperty', 'ssharedio', 'ssecure', 'emi', 'objectix', 'sbtrace', 'stest', 'sshbuf', 'smap',
    'srandombuff', 'kerncorestats', 'array_eabi', 'byte_pair')] + \
    ['klib/dbase', 'klib/kdes8', 'klib/kheap', 'klib/bma', 'common/alloc', 'common/array', 'common/des8',
     'common/mem', 'common/heap_hybrid', 'common/debugfunction', 'common/secure', 'nkern/nk_old',
     'common/gcchelp']     # the kernel's global operator new/delete (kernel heap); ekern.mmp builds it for MARM

KCPU = 'arm'           # the CPU directory of the platform layer (nkern/linux/<cpu>): arm, or a64 (--arch a64)
# the kernel side's base (src/hosted/include/hosted_layout.h) and our image's link address; --host-arm32 lowers both
IMAGE_BASE = '0xd0000000'
CC32 = ['clang', '--target=armv7a-linux-gnueabihf', '-march=armv7ve', '-marm', '-mfloat-abi=soft',
        '-O2', '-g', '-fno-omit-frame-pointer', '-Wall', '-Wno-unused-parameter', '-ffreestanding', '-fno-stack-protector', '-fno-pic',
        '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '-fno-exceptions',
        '-I', os.path.join(SRC, 'rt'), '-I', os.path.join(SRC, 'rt', 'arm')]


def nk_headers():
    """the platform layer's headers (generic and the CPU's): a change rebuilds what includes them"""
    return glob.glob(os.path.join(NKLINUX, '*.h')) + glob.glob(os.path.join(NKLINUX, KCPU, '*.h'))


def kernel_flags():
    """C++ flags for kernel code on the hosted platform (__HOSTED__): EKA2 headers, our nk_plat.h first"""
    return ['-x', 'c++', '-std=gnu++11', '-fno-rtti', '-fdeclspec', '-fms-extensions', '-w',
            '-include', os.path.join(EINC, 'gcce/gcce.h'),
            '-include', os.path.join(NKLINUX, 'hosted_prefix.h'),
            '-D__PRODUCT_INCLUDE__=<%s>' % os.path.join(EINC, 'variant/Symbian_OS.hrh'),
            '-D__SYMBIAN32__', '-D__EPOC32__', '-D__EABI__', '-D__GCCE__', '-D__KERNEL_MODE__',
            '-D__HOSTED__', '-D__DEBUGGER_SUPPORT__', '-D__OPERATOR_NEW_DECLARED__', '-D_DEBUG', '-D_UNICODE',
            # as the ARM GCCE kernel build: User::Leave/TRAP are C++ exceptions (__LEAVE_EQUALS_THROW__,
            # Symbian_OS.hrh) only with this; without it ExecHandler::LeaveStart is the invalid-exec
            # handler and the phone's EUSER panics on its first Leave (bug 2026-11-12, kn_efile)
            '-D__SUPPORT_CPP_EXCEPTIONS__',
            ] + (['-D__CPU_HAS_CP15_THREAD_ID_REG'] if device_cpu() in THREAD_ID_CPUS else []) + [
            '-I', os.path.join(SRC, 'include'), '-I', NKLINUX, '-I', os.path.join(NKLINUX, KCPU),
            '-I', os.path.join(EKA, 'include/nkern'), '-I', os.path.join(EKA, 'include'),
            '-I', EINC, '-I', os.path.join(EINC, 'platform')]


def tool(*names):
    for n in names:
        p = shutil.which(n)
        if p:
            return p
    sys.exit('htest: none of %s found' % ', '.join(names))


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit('htest: %s\n%s%s' % (' '.join(cmd), r.stdout, r.stderr))


def newer(out, srcs):
    """out is missing or older than a source, or than this script (compile and link flags live here)"""
    srcs = list(srcs) + [os.path.abspath(__file__)]
    return not os.path.exists(out) or any(os.path.getmtime(s) > os.path.getmtime(out) for s in srcs)


# ---- hosted-arm64: the ILP32 build (GCC 14 -mabi=ilp32; clang's ELF ILP32 emits the LP64 layout). Always
# -ffreestanding: without it <stdint.h> comes from the LP64 sysroot and uint64_t is a 4-byte `unsigned long`
# (docs/hosted-eka2/arm64/hacks.md). No libgcc exists for ILP32: -mno-outline-atomics keeps __atomic inline.
GCC_A64 = 'aarch64-suse-linux-gcc'
CC_A64 = [GCC_A64, '-mabi=ilp32', '-march=armv8-a', '-mno-outline-atomics', '-O2', '-g', '-ffreestanding',
          '-fno-stack-protector', '-fno-pic', '-fno-builtin', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
          '-fno-omit-frame-pointer', '-ffixed-x18', '-Wall', '-Wno-unused-parameter', '-Wno-misleading-indentation',
          '-I', os.path.join(SRC, 'rt'), '-I', os.path.join(SRC, 'rt', 'a64')]
# the nucleus: LP64 static PIE, C11 freestanding, -Werror (plan section 5.8)
CC_NUCLEUS = [GCC_A64, '-std=c11', '-O2', '-g', '-ffreestanding', '-fPIE', '-fno-stack-protector', '-fno-builtin',
              '-nostdlib', '-Wall', '-Wextra', '-Werror', '-mno-outline-atomics', '-ffixed-x18', '-static-pie',
              # no FP/SIMD in nucleus (and translator) C: a kernel diversion can interrupt translated code, save only the
              # general registers and reach the nucleus; guest d0-d15 live in v8-v23 (jit-abi.md)
              '-mgeneral-regs-only',
              '-Wl,--no-dynamic-linker', '-Wl,-z,noexecstack', '-Wl,-e,_start']


# the kernel and everything linked with it: no FP/SIMD in kernel code (the diversion and exception stubs then need not
# save it), x18 never used (the stubs branch through it: a64/ncthrd_cpu.cpp)
CC_A64_KERNEL = CC_A64 + ['-mgeneral-regs-only', '-ffixed-x18', '-fno-exceptions']


def kernel_flags_a64():
    """kernel_flags() for GCC: the GCC prefix before gcce.h, no clang-only flags, -fpermissive for Symbian's
    operator new(TUint) (GCC's ILP32 size_t is unsigned long: docs/hosted-eka2/arm64/p0-facts.md P0.1)"""
    kf = [f for f in kernel_flags() if f != '-fdeclspec']
    i = kf.index('-include')
    kf[i:i] = ['-include', os.path.join(NKLINUX, 'gcc_prefix.h')]
    return kf + ['-fpermissive']


def combine(nucleus, image, out):
    """one executable: [nucleus][ILP32 image][trailer "NUIMAGE1" + u64 image offset] (nucleus.c nu_find_image)"""
    import struct
    n = open(nucleus, 'rb').read()
    pad = (-len(n)) % 16
    data = n + b'\0' * pad + open(image, 'rb').read() + b'NUIMAGE1' + struct.pack('<Q', len(n) + pad)
    if not os.path.exists(out) or open(out, 'rb').read() != data:
        open(out, 'wb').write(data)
        os.chmod(out, 0o755)


def build_a64():
    """--arch a64: the nucleus, rt/a64 and the ILP32 tests (tests/a64/t_*.c), each as nucleus + image"""
    out = os.path.join(OUT, 'a64', DEVICE or 'generic')		# the built-in modules are the device's
    os.makedirs(os.path.join(out, 'obj'), exist_ok=True)
    os.makedirs(os.path.join(out, 't'), exist_ok=True)
    ld = tool('aarch64-suse-linux-ld', 'aarch64-linux-gnu-ld')
    gcc64 = tool('aarch64-suse-linux-gcc', 'aarch64-linux-gnu-gcc')
    ndir = os.path.join(SRC, 'nucleus')
    nsrcs = sorted(glob.glob(os.path.join(ndir, '*.[cSh]')))
    # the translator (src/hosted/xlat), LP64 code in the nucleus (nucleus/nu_xlat.c): every module but the evaluator
    # HTEST_XLAT_DIR: another translator tree (a snapshot while someone changes src/hosted/xlat: git archive HEAD)
    xdir = os.environ.get('HTEST_XLAT_DIR') or os.path.join(SRC, 'xlat')
    xmods = ('decode', 'ir', 'helpers', 'a64', 'unit', 'rt')
    xsrcs = [f for d in xmods for f in sorted(glob.glob(os.path.join(xdir, d, '*.[cS]')))]
    xdeps = xsrcs + [f for d in xmods for f in glob.glob(os.path.join(xdir, d, '*.h')) + glob.glob(os.path.join(xdir, d, 'gen', '*'))] + \
        [os.path.join(SRC, 'guest', 'guest.h')]
    xinc = [a for d in xmods for a in ('-I', os.path.join(xdir, d))] + ['-I', os.path.join(SRC, 'guest')]
    nucleus = os.path.join(out, 'nucleus')
    if newer(nucleus, nsrcs + xdeps):
        # the translator build's identity: persistent units of another build are ignored (rt/xr.h unit_build_id)
        import hashlib
        bid = hashlib.sha1(b''.join(open(f, 'rb').read() for f in sorted(xdeps) if os.path.isfile(f))).hexdigest()[:16]
        run(CC_NUCLEUS + xinc + ['-DNU_XLAT_BUILD_ID=0x%sull' % bid, '-o', nucleus] + [x for x in nsrcs if not x.endswith('.h')] + xsrcs)
    hdrs = glob.glob(os.path.join(SRC, 'rt', '*.h')) + glob.glob(os.path.join(SRC, 'rt', 'a64', '*.h')) + \
        [os.path.join(ndir, 'nu.h')]
    rt = []
    for s in sorted(glob.glob(os.path.join(SRC, 'rt', '*.c'))) + sorted(glob.glob(os.path.join(SRC, 'rt', 'a64', '*.[cS]'))):
        o = os.path.join(out, 'obj', 'rt_' + os.path.relpath(s, os.path.join(SRC, 'rt')).replace('/', '_') + '.o')
        if newer(o, [s] + hdrs):
            run(CC_A64_KERNEL + ['-c', s, '-o', o])
        rt.append(o)
    # the nanokernel: generic EPL sources + nkern/linux + nkern/linux/a64, with the kernel's flags made GCC's
    nk = []
    kf = kernel_flags_a64()
    khdrs = hdrs + nk_headers() + [os.path.join(NKLINUX, 'gcc_prefix.h')]
    if os.path.isdir(EKA):
        for src in [os.path.join(EKA, 'nkern', n + '.cpp') for n in NKERN_GENERIC] + \
                sorted(glob.glob(os.path.join(NKLINUX, '*.cpp'))) + sorted(glob.glob(os.path.join(NKLINUX, 'a64', '*.cpp'))):
            o = os.path.join(out, 'nkobj', os.path.relpath(src, os.path.dirname(NKLINUX) if src.startswith(NKLINUX) else EKA).replace('/', '_') + '.o')
            os.makedirs(os.path.dirname(o), exist_ok=True)
            fs = fixed_source(src) if src.startswith(EKA) else src
            if newer(o, [fs] + khdrs):
                run(CC_A64_KERNEL + kf + ['-c', fs, '-o', o])
            nk.append(o)
    tests = []
    # the kernel layer and the kn_* tests (P3a step 4): ILP32 images combined with the nucleus
    def link_kn(o, name, objs):
        img = os.path.join(out, 'obj', name + '.img')
        exe = os.path.join(out, 't', name)
        if newer(img, [o] + objs):
            run([ld, '-m', 'aarch64linux32', '-static', '-e', '_start', '-Ttext-segment=' + IMAGE_BASE, '-z', 'noexecstack',
                 '-o', img, o] + objs)
        combine(nucleus, img, exe)
        return exe
    if nk and os.environ.get('HTEST_A64_KERNEL', '1') != '0':
        tests += kernel_layer(out, rt, nk, hdrs, link_kn)[1]
    # tests: the portable ones of tests/ (no `// htest-arch: arm` first line) and tests/a64/
    srcs = [x for x in sorted(glob.glob(os.path.join(SRC, 'tests', 't_*.c')) + glob.glob(os.path.join(SRC, 'tests', 't_*.cpp')) +
                              glob.glob(os.path.join(SRC, 'tests', 'nk_*.cpp')))
            if not open(x).readline().startswith('// htest-arch: arm')]
    srcs += sorted(glob.glob(os.path.join(SRC, 'tests', 'a64', '[tn][_k]*.c')) + glob.glob(os.path.join(SRC, 'tests', 'a64', 'nk_*.cpp')))
    for s in srcs:
        name = os.path.splitext(os.path.basename(s))[0]
        o = os.path.join(out, 'obj', name + '.o')
        img = os.path.join(out, 'obj', name + '.img')
        exe = os.path.join(out, 't', name)
        kernel = os.path.basename(s).startswith('nk_')
        if kernel and not nk:
            continue
        if newer(o, [s] + hdrs + (khdrs if kernel else [])):
            if kernel:
                run(CC_A64_KERNEL + kf + ['-c', s, '-o', o])
            else:
                run(CC_A64 + (['-x', 'c++', '-fno-rtti', '-fno-exceptions'] if s.endswith('.cpp') else []) + ['-c', s, '-o', o])
        if newer(img, [o] + rt + (nk if kernel else [])):
            # the image at 0xD0000000, as the 32-bit build links the kernel (outside every Symbian region)
            run([ld, '-m', 'aarch64linux32', '-static', '-e', '_start', '-Ttext-segment=' + IMAGE_BASE, '-z', 'noexecstack',
                 '-o', img, o] + (nk if kernel else []) + rt)
        combine(nucleus, img, exe)
        tests.append(exe)
    # LP64 programs of the translator's arm64 back end (src/hosted/xlat/a64/tests/l_*.c: plain static arm64 programs, no
    # nucleus; the translator runs LP64 in the nucleus process)
    a64dir = os.path.join(SRC, 'xlat', 'a64')
    stubs = sorted(glob.glob(os.path.join(a64dir, '*.S')))
    for s in sorted(glob.glob(os.path.join(a64dir, 'tests', 'l_*.c'))):
        exe = os.path.join(out, 't', os.path.splitext(os.path.basename(s))[0])
        deps = [s] + stubs + glob.glob(os.path.join(a64dir, '*.h')) + [os.path.join(SRC, 'guest', 'guest.h')]
        if newer(exe, deps):
            run([GCC_A64, '-std=c11', '-O2', '-g', '-ffreestanding', '-nostdlib', '-static', '-fno-pie', '-no-pie',
                 '-fno-stack-protector', '-mno-outline-atomics', '-ffixed-x18', '-Wall', '-Wextra', '-Werror',
                 '-I', a64dir, '-o', exe, s] + stubs)
        tests.append(exe)
    init = os.path.join(out, 'init')
    isrc = os.path.join(SRC, 'init', 'init.c')
    if newer(init, [isrc]):
        run([gcc64, '-static', '-O2', '-Wall', '-o', init, isrc])
    return init, tests


def kernel_layer(bout, rt, nk, hdrs, link):
    """the kernel layer (generic EPL kernel sources + our memory model, kernel platform, test variant, built-in
    kernel modules) and the kn_* tests, for the CPU of KCPU: arm (clang, ARM32) or a64 (GCC 14 ILP32, hosted-arm64
    P3a). link(o, name, objs) links one kn_* test and returns its executable."""
    a64 = KCPU == 'a64'
    cc = CC_A64_KERNEL if a64 else CC32
    kfl = kernel_flags_a64() if a64 else kernel_flags()
    emul = 'aarch64linux32' if a64 else 'armelf_linux_eabi'
    ld = tool('aarch64-suse-linux-ld', 'aarch64-linux-gnu-ld', 'ld.lld')
    objcopy = tool('aarch64-suse-linux-objcopy', 'aarch64-linux-gnu-objcopy', 'llvm-objcopy')
    # the kernel layer: generic sources + our memory model, kernel platform and test variant
    kern = []
    kflags = ['-I', os.path.join(SRC, 'kernel/linux'), '-I', os.path.join(SRC, 'memmodel/linux'),
              '-I', os.path.join(EKA, 'include/kernel'), '-I', os.path.join(EKA, 'common'),
              '-I', os.path.join(EKA, 'include/drivers'), '-D__EXPORT_MEMCPY__']
    if nk:
        khdrs = hdrs + nk_headers() + glob.glob(os.path.join(SRC, 'kernel/linux/*.h')) + [os.path.join(SRC, 'guest', 'guest.h')] + \
            glob.glob(os.path.join(SRC, 'memmodel/linux/*.h')) + glob.glob(os.path.join(SRC, 'include/*.h')) + \
            glob.glob(os.path.join(SRC, 'include/board/*.h')) + [os.path.join(ROOT, 'src/standins/_shared/iscpeer.inl'), os.path.join(ROOT, 'src/standins/_shared/iscrx.h'), os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_modem_core.h'), os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_ccpu.h'), os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_light.h'), os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_hostbridge.h')]
        # array_eabi: the ARM EABI's __cxa_vec_*/__aeabi_vec_* helpers; GCC for arm64 emits array new/delete inline and
        # never calls them [inferred: no reference in the a64 objects], and its operator new[] address does not compile
        # with GCC's ILP32 size_t (unsigned long) - hosted-arm64 hacks.md P3a
        ksrcs = [os.path.join(EKA, n + '.cpp') for n in KERNEL_GENERIC if not (a64 and n == 'kernel/array_eabi')] + \
            sorted(glob.glob(os.path.join(SRC, 'memmodel/linux/*.cpp'))) + \
            sorted(glob.glob(os.path.join(SRC, 'kernel/linux/*.cpp'))) + \
            sorted(glob.glob(os.path.join(SRC, 'kernel/linux', KCPU, '*.cpp'))) + \
            [os.path.join(SRC, 'guest', 'guest.cpp')] + \
            sorted(glob.glob(os.path.join(SRC, 'guest', 'native' if KCPU == 'arm' else 'xlat', '*.cpp'))) + \
            sorted(glob.glob(os.path.join(SRC, 'variant/*.cpp')))
        # built-in kernel modules (src/hosted/kernel/linux/kmodules.cpp): each defines KernelModuleEntry
        # (and CreateLogicalDevice / CreatePhysicalDevice), so each gets its own names; a generated table
        # maps the ROM file name to them
        kmods = {}
        modules = device_kmodules()
        for mname, romname, msrcs in modules:
            if isinstance(msrcs, str):
                mmp = msrcs if os.path.isabs(msrcs) else os.path.join(EKA, msrcs)
                msrcs = mmp_sources(mmp)
                for m in msrcs:
                    SRC_INCLUDES[m] = MMP_INCLUDES.get(mmp, [])
                    SRC_MACROS[m] = ['-D' + d for d in MMP_MACROS.get(mmp, [])]
            for m in msrcs:
                kmods[m if os.path.isabs(m) else os.path.join(EKA, m)] = mname
        ksrcs += list(kmods)
        table = os.path.join(bout, 'kmodules_table.cpp')
        lines = ['// generated by tools/hosted/htest.py from KMODULES', '#include <e32def.h>',
                 'struct SHostedModule { const char* iName; TInt (*iEntry)(TInt); TAny* (*iFactory)(); '
                 'void (**iCtors)(); void (**iCtorsEnd)(); TUint8* iData; TUint8* iDataEnd; TUint8* iBss; TUint8* iBssEnd; };']
        for mname, romname, msrcs in modules:
            lines.append('TInt %s_KernelModuleEntry(TInt) __attribute__((weak));' % mname)
            lines.append('TAny* %s_CreateLogicalDevice() __attribute__((weak));' % mname)
            lines.append('TAny* %s_CreatePhysicalDevice() __attribute__((weak));' % mname)
            lines.append('extern "C" void (*__start_kmodinit_%s[])() __attribute__((weak));' % mname)
            lines.append('extern "C" void (*__stop_kmodinit_%s[])() __attribute__((weak));' % mname)
            for sec in ('kmoddata', 'kmodbss'):
                lines.append('extern "C" TUint8 __start_%s_%s[] __attribute__((weak)), __stop_%s_%s[] __attribute__((weak));'
                             % (sec, mname, sec, mname))
        lines.append('extern const SHostedModule HostedModules[] = {')
        for mname, romname, msrcs in modules:
            lines.append('\t{ "%s", %s_KernelModuleEntry, %s_CreateLogicalDevice ? %s_CreateLogicalDevice : %s_CreatePhysicalDevice, '
                         '__start_kmodinit_%s, __stop_kmodinit_%s, __start_kmoddata_%s, __stop_kmoddata_%s, '
                         '__start_kmodbss_%s, __stop_kmodbss_%s },'
                         % (romname, mname, mname, mname, mname, mname, mname, mname, mname, mname, mname))
        lines.append('\t{ 0, 0, 0, 0, 0, 0, 0, 0, 0 } };')
        lines.append('extern const TInt HostedModuleCount = %d;' % len(modules))
        text = '\n'.join(lines) + '\n'
        if not os.path.exists(table) or open(table).read() != text:
            open(table, 'w').write(text)
        ksrcs.append(table)
        modobjs = {}
        for s in ksrcs:
            o = os.path.join(bout, 'kobj', s.replace(EKA + '/', '').replace(SRC + '/', '').replace('/', '_') + '.o')
            if SRC_MACROS.get(s):      # per-device builds of one source (lcd_n95 vs fb): own objects
                import hashlib
                o = o[:-2] + '-' + hashlib.md5(' '.join(SRC_MACROS[s]).encode()).hexdigest()[:8] + '.o'
            os.makedirs(os.path.dirname(o), exist_ok=True)
            extra = []
            if s in kmods:
                n = kmods[s]
                extra = ['-D%s=%s_%s' % (f, n, f) for f in
                         ('KernelModuleEntry', 'InitExtension', 'CreateLogicalDevice', 'CreatePhysicalDevice')]
                # board/ before everything, the module's own USERINCLUDEs too: its syborg.h routes register
                # access to the hosted I/O bus. Bug 2026-11-12: d_display's .mmp names baseport specific/
                # first, got the real syborg.h (plain memory) and read the framebuffer's refresh rate as 0.
                extra += ['-I', os.path.join(SRC, 'include/board')]
                for d in SRC_INCLUDES.get(s, []):
                    extra += ['-I', d]
                extra += SRC_MACROS.get(s, [])
                extra += ['-I', os.path.dirname(s), '-I', os.path.join(os.path.dirname(s), 'traces'),
                          # our board's headers (syborg.h, boardconfig.h) and the N95's memory model (mmboot.h)
                          '-I', os.path.join(ROOT, 'src/standins/_shared'),
                          # board/ first: its syborg.h routes register access to the hosted I/O bus, then #include_next
                          '-I', os.path.join(SRC, 'include/board'),
                          '-I', os.path.join(ROOT, 'build/epocroot/sf/adapt/qemu/baseport/syborg/specific')]
            if s.endswith(('variant/hmodem.cpp', 'variant/hhw.cpp', 'variant/hlight.cpp', 'variant/hhostbridge.cpp')):
                extra = extra + ['-I', MODEM_CORE_DIR, '-I', os.path.join(SRC, 'include/board')]
            if s.endswith('kernel/scodeseg.cpp'):
                # its code segment lookups pass a tagged (odd) pointer as a DCodeSeg& and test bit 0 in the
                # comparator (undefined behaviour); clang -O2 assumes the reference aligned and folds the test
                # away: no code segment is ever found by address or name. Bug 2026-11-12 (kn_boot checks).
                extra = extra + ['-O0']
            if newer(o, [s] + khdrs):
                run(cc + kfl + kflags + extra + ['-c', fixed_source(s), '-o', o])
                if s in kmods:
                    # its static constructors run when the kernel starts the module (as the kernel's
                    # loader runs a kernel DLL's), not before main: own section, run by HostedAddExtension
                    run([objcopy, '--rename-section', '.init_array=kmodinit_%s' % kmods[s], o])
            if s in kmods:
                modobjs.setdefault(kmods[s], []).append(o)
            else:
                kern.append(o)
        # the fake modem's core and the P1i's fake CCPU, shared with the QEMU device (C, built for the hosted runtime)
        chdrs = [os.path.join(MODEM_CORE_DIR, h) for h in ('syborg_modem_core.h', 'syborg_ccpu.h')] + \
            [os.path.join(SRC, 'include/board/syborg_modem_env.h')]
        for cname in ('syborg_modem_core.c', 'syborg_ccpu.c'):
            core = os.path.join(MODEM_CORE_DIR, cname)
            o = os.path.join(bout, 'kobj', cname + '.o')
            if newer(o, [core] + chdrs):
                run(cc + ['-x', 'c', '-std=gnu11', '-DSYBMODEM_HOSTED', '-I', MODEM_CORE_DIR,
                            '-I', os.path.join(SRC, 'include/board'), '-c', core, '-o', o])
            kern.append(o)
        # each module is a separate DLL on the phone: one partial link per module with only its entry
        # points left global, so modules built from shared sources (iscpeer.inl, tablestub.h, the NVMemory
        # driver) keep their own classes and data. Weak (inline/template) definitions stay shared.
        # A module's "exports" are the symbols other modules or the kernel use (media drivers import
        # ELOCD's LocDrv/DMediaDriver, as their DLLs do on the phone).
        nmtool = tool('aarch64-suse-linux-nm', 'aarch64-linux-gnu-nm', 'llvm-nm')
        def undefined(objs):
            out = subprocess.run([nmtool, '-u'] + objs, capture_output=True, text=True, check=True).stdout
            return {l.split()[-1] for l in out.splitlines() if l.strip() and not l.endswith(':')}
        for mname, objs in sorted(modobjs.items()):
            mo = os.path.join(bout, 'kmod', mname + '.o')
            os.makedirs(os.path.dirname(mo), exist_ok=True)
            others = kern + [o for n, os_ in modobjs.items() if n != mname for o in os_]
            if newer(mo, objs) or newer(mo, others) or newer(mo, [os.path.abspath(__file__)]):
                # its writable data in sections of its own: a reloaded module starts with fresh .data/.bss,
                # as a kernel DLL the ARM kernel loads again (kmodules.cpp)
                lds = mo + '.lds'
                open(lds, 'w').write('SECTIONS {\n  kmoddata_%s : { *(.data .data.*) }\n'
                                     '  kmodbss_%s : { *(.bss .bss.* COMMON) }\n}\n' % (mname, mname))
                run([ld, '-m', emul, '-r', '-T', lds, '-o', mo] + objs)
                keep = {'%s_%s' % (mname, f) for f in ('KernelModuleEntry', 'CreateLogicalDevice', 'CreatePhysicalDevice')}
                keep |= undefined(others)
                nm = subprocess.run([nmtool, mo], capture_output=True, text=True, check=True).stdout
                # weak (inline, template) definitions too: modules built from one source differ in their
                # constants (iscpeer.inl's port), and a shared COMDAT copy would serve both. Bug 2026-11-12:
                # NokiaISCDriverExtension ran NokiaISCDriver's inline Install() (port 0's interrupt, in use).
                # The COMDAT groups go first, so the final link does not fold the module's copies away.
                loc = [l.split()[2] for l in nm.splitlines()
                       if len(l.split()) == 3 and l.split()[1] in 'TDBRWV' and l.split()[2] not in keep]
                lf = mo + '.localize'
                open(lf, 'w').write('\n'.join(loc) + '\n')
                run([objcopy, '--remove-section=.group', '--localize-symbols=' + lf, mo])
        kern += [os.path.join(bout, 'kmod', n + '.o') for n in sorted(modobjs)]
    tests = []
    for s in sorted(glob.glob(os.path.join(SRC, 'tests', 'kn_*.cpp'))):
        if not kern:
            continue
        name = os.path.splitext(os.path.basename(s))[0]
        o = os.path.join(bout, 'obj', name + '.o')
        # khdrs too: the tests read kernel structures (memmodel.h). Bug 2026-12-02: kn_efile kept an old DWin32CodeSeg layout
        # after memmodel.h gained fields, read iRamCodeRun as 0x238 and failed its query-page checks
        if newer(o, [s] + hdrs + khdrs + glob.glob(os.path.join(SRC, 'tests', '*.h')) + [os.path.join(MODEM_CORE_DIR, h) for h in ('syborg_light.h', 'syborg_hostbridge.h')]):
            # MODEM_CORE_DIR: the board headers shared with QEMU (syborg_light.h for kn_light)
            run(cc + kfl + kflags + ['-I', os.path.join(SRC, 'tests'), '-I', MODEM_CORE_DIR,
                       '-I', os.path.join(SRC, 'include/board'), '-c', s, '-o', o])
        tests.append(link(o, name, kern + nk + rt))
    return kern, tests


def build():
    os.makedirs(BOUT, exist_ok=True)
    os.makedirs(os.path.join(BOUT, 'obj'), exist_ok=True)
    ld = tool('aarch64-suse-linux-ld', 'aarch64-linux-gnu-ld', 'ld.lld')
    gcc64 = tool('aarch64-suse-linux-gcc', 'aarch64-linux-gnu-gcc')
    objcopy = tool('aarch64-suse-linux-objcopy', 'aarch64-linux-gnu-objcopy', 'llvm-objcopy')
    hdrs = glob.glob(os.path.join(SRC, 'rt', '*.h')) + glob.glob(os.path.join(SRC, 'rt', 'arm', '*.h'))
    rt = []
    # the runtime: portable part + the CPU's part (rt/arm; rt/a64 is the ILP32 kernel's, build_a64)
    for s in sorted(glob.glob(os.path.join(SRC, 'rt', '*.[cS]'))) + sorted(glob.glob(os.path.join(SRC, 'rt', 'arm', '*.[cS]'))):
        o = os.path.join(BOUT, 'obj', os.path.relpath(s, os.path.join(SRC, 'rt')).replace('/', '_') + '.o')
        if newer(o, [s] + hdrs):
            run(CC32 + ['-c', s, '-o', o])
        rt.append(o)
    # the nanokernel
    nk = []
    if os.path.isdir(EKA):
        khdrs = hdrs + nk_headers()
        srcs = [os.path.join(EKA, 'nkern', n + '.cpp') for n in NKERN_GENERIC] + \
            sorted(glob.glob(os.path.join(NKLINUX, '*.cpp'))) + sorted(glob.glob(os.path.join(NKLINUX, 'arm', '*.cpp')))
        for s in srcs:
            o = os.path.join(BOUT, 'nkobj', os.path.basename(s) + '.o')
            os.makedirs(os.path.dirname(o), exist_ok=True)
            fs = fixed_source(s) if s.startswith(EKA) else s
            if newer(o, [fs] + khdrs):
                run(CC32 + kernel_flags() + ['-c', fs, '-o', o])
            nk.append(o)
    def link_kn(o, name, objs):
        exe = os.path.join(BOUT, 't', name)
        os.makedirs(os.path.dirname(exe), exist_ok=True)
        if newer(exe, [o] + objs):
            # the hosted kernel's own image lives outside every Symbian region (user data 0x00400000+,
            # ROM 0x80000000+, kernel data 0xC8000000-0xC9200000): at 0xD0000000. Bug 2026-11-12: at
            # 0x10000 its .bss covered 0x00400000 and efile.exe's data area could not be mapped.
            run([ld, '-m', 'armelf_linux_eabi', '-static', '-e', '_start', '-Ttext-segment=' + IMAGE_BASE,
                 '-o', exe, o] + objs)
        return exe
    kern, tests = kernel_layer(BOUT, rt, nk, hdrs, link_kn) if nk else ([], [])
    # Symbian's standalone nanokernel suite (kerneltest/e32test/nkernsa) on the hosted platform: nk_sa
    sa = os.path.join(ROOT, 'build/epocroot/sf/os/kernelhwsrv/kerneltest/e32test/nkernsa')
    if nk and os.path.isdir(sa):
        inc = os.path.join(BOUT, 'nkinc')
        os.makedirs(inc, exist_ok=True)
        if not os.path.islink(os.path.join(inc, 'nktest')):
            os.symlink(sa, os.path.join(inc, 'nktest'))
        skip = {'nirqx.cpp', 'tlsf.cpp'}          # SMP interrupt controller; TLSF heap from a ROM super page
        srcs = [os.path.join(sa, f) for f in sorted(os.listdir(sa)) if f.endswith('.cpp') and f not in skip]
        srcs.append(os.path.join(SRC, 'nkern', 'nksa', 'nksa_hosted.cpp'))
        objs = []
        for s in srcs:
            o = os.path.join(BOUT, 'saobj', os.path.basename(s) + '.o')
            os.makedirs(os.path.dirname(o), exist_ok=True)
            if newer(o, [s] + hdrs + nk_headers()):
                run(CC32 + kernel_flags() + ['-I', inc, '-I', os.path.join(EKA, 'include/kernel'),
                                             '-D__STANDALONE_NANOKERNEL__', '-c', s, '-o', o])
            objs.append(o)
        exe = os.path.join(BOUT, 't', 'nk_sa')
        os.makedirs(os.path.dirname(exe), exist_ok=True)
        if newer(exe, objs + nk + rt):
            run([ld, '-m', 'armelf_linux_eabi', '-static', '-e', '_start', '-Ttext-segment=0x10000',
                 '-o', exe] + objs + nk + rt)
        tests.append(exe)
    for s in sorted(glob.glob(os.path.join(SRC, 'tests', 'nk_*.cpp'))):
        if not nk:
            print('htest: no EKA2 tree (scripts/setup-epocroot.sh): skipping %s' % os.path.basename(s))
            continue
        name = os.path.splitext(os.path.basename(s))[0]
        o = os.path.join(BOUT, 'obj', name + '.o')
        exe = os.path.join(BOUT, 't', name)
        os.makedirs(os.path.dirname(exe), exist_ok=True)
        if newer(o, [s] + hdrs + nk_headers()):
            run(CC32 + kernel_flags() + ['-c', s, '-o', o])
        if newer(exe, [o] + rt + nk):
            run([ld, '-m', 'armelf_linux_eabi', '-static', '-e', '_start', '-Ttext-segment=0x10000',
                 '-o', exe, o] + nk + rt)
        tests.append(exe)
    plain = sorted(glob.glob(os.path.join(SRC, 'tests', 't_*.c')) + glob.glob(os.path.join(SRC, 'tests', 't_*.cpp')))
    for s in plain:
        name = os.path.splitext(os.path.basename(s))[0]
        o = os.path.join(BOUT, 'obj', name + '.o')
        exe = os.path.join(BOUT, 't', name)
        os.makedirs(os.path.dirname(exe), exist_ok=True)
        if newer(o, [s] + hdrs):
            cxx = ['-x', 'c++', '-fno-rtti'] if s.endswith('.cpp') else []
            run(CC32 + cxx + ['-c', s, '-o', o])
        if newer(exe, [o] + rt):
            lflag = ['-m', 'armelf_linux_eabi'] if 'lld' not in ld else []
            run([ld] + lflag + ['-static', '-e', '_start', '-Ttext-segment=0x10000', '--gc-sections',
                                '-o', exe, o] + rt)
        tests.append(exe)
    init = os.path.join(BOUT, 'init')
    isrc = os.path.join(SRC, 'init', 'init.c')
    if newer(init, [isrc]):
        run([gcc64, '-static', '-O2', '-Wall', '-o', init, isrc])
    return init, tests


def cpio(path, entries):
    """newc cpio: entries = [(name, mode, data or None for a directory)]"""
    out = bytearray()

    def add(name, mode, data, ino):
        name_b = name.encode() + b'\0'
        hdr = '070701' + ''.join('%08x' % v for v in (
            ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name_b), 0))
        out.extend(hdr.encode() + name_b)
        out.extend(b'\0' * (-len(out) % 4))
        out.extend(data)
        out.extend(b'\0' * (-len(out) % 4))
    for i, (name, mode, data) in enumerate(entries):
        add(name, mode, data or b'', i + 1)
    add('TRAILER!!!', 0, b'', 0)
    with open(path, 'wb') as f:
        f.write(out)


SEED_SHARE = None


def seed_dir(dev):
    """build/seeds/<dev>; a firmware overlay without its own seed (a device id of the same model, e.g. the 808's
    resolution experiment nokia-808-res30) uses its model's seed: the same firmware's drives past first boot.
    Bug 2026-11-27: the res30 bundle for the Pixel came out without drives."""
    own = os.path.join(ROOT, 'build/seeds', dev)
    if os.path.isdir(own):
        return own
    try:
        sys.path.insert(0, os.path.join(ROOT, 'tools'))
        import device as devmodel
        model = devmodel.load(dev).get('_model')
    except Exception:
        model = None
    base = os.path.join(ROOT, 'build/seeds', model) if model else own
    return base if os.path.isdir(base) else own


def hosted_seed(src, dev):
    """the device's drive seed with every SQLite log checkpointed (tools/hosted/cleanseed.py: hosted boots replay
    the logs a running QEMU phone left, and the 808's SQL server took those databases for corrupt); rebuilt when
    the seed changes"""
    if not os.path.exists(os.path.join(src, 'nvmemory.img')):
        return src
    out = os.path.join(ROOT, 'build/hosted/seeds', dev)
    stamp = os.path.join(out, '.from')
    want = '%s %d' % (src, os.path.getmtime(os.path.join(src, 'nvmemory.img')))
    if not os.path.exists(stamp) or open(stamp).read() != want:
        r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/hosted/cleanseed.py'), src, out],
                           capture_output=True, text=True)
        if r.returncode:
            print('htest: cleanseed failed, using the seed as it is: %s' % (r.stdout + r.stderr).strip()[-300:])
            return src
        open(stamp, 'w').write(want)
    return out


# Fake-modem table replies the hosted board holds back (QEMU keeps them); none today. 8C 21 (UICC power control, the
# 808's NFC server) was held 2026-11-13..28: with it the state manager's command thread panicked USER 11 on hosted
# only. Cause: no ROM DLL's entry point ran on hosted (DataInit flag dropped, mcodeseg.cpp), so dscstore.dll formatted
# its SQL into a zero-length buffer. Fixed; 8C 21 is now answered in code (syborg_modem_core.c), by service.
HOSTED_HOLD_REPLIES = ()


def rom_setup(dev, variant=None):
    """the phone ROM for the ROM tests (nk_rom): (share dir, args text) or (None, None).
    Only addresses go into the initramfs; the ROM itself is shared read-only over 9p from its build dir.
    variant: a ROM variant of the profile ([rom.variants.V], built by tools/device.py build --variant V) instead of
    the default hybrid.img (the Pixel bundle: the host profile's [bundle] rom_variant)."""
    if not dev:
        return None, None
    env = dict(os.environ, SYBORG_DEVICE=dev)
    try:
        out = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'paths'], env=env,
                             capture_output=True, text=True, check=True).stdout
    except subprocess.CalledProcessError:
        return None, None
    paths = dict(l.split(None, 1) for l in out.splitlines() if ' ' in l)
    # the composed (hybrid) ROM, as the ARM machine boots it: the phone's user side at its own addresses,
    # our kernel-side modules (the hosted kernel substitutes its own builds of them by name) and our
    # header (personality bits). EUSER is the phone's: its exports/stubs come from the stock index.
    flat, cj = paths.get('rom', '').strip(), paths.get('core_json', '').strip()
    if variant:
        img = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'get',
                              'rom.variants.%s.image' % variant], env=env, capture_output=True, text=True).stdout.strip()
        flat = os.path.join(os.path.dirname(flat), img or 'hybrid-%s.img' % variant)
    if not (os.path.exists(flat) and os.path.exists(cj)):
        return None, None
    real = os.path.realpath(flat)
    idx = json.load(open(cj))
    eu = [f for f in idx['files'] if f['path'].lower().endswith('/euser.dll')]
    if not eu:
        return None, None
    sys.path.insert(0, os.path.join(ROOT, 'tools/hosted'))
    import romscan
    img = open(real, 'rb').read()
    im = eu[0]['image']
    stubs = romscan.scan(img, idx['base'], im['code'], im['textsize'] & ~3)['stubs']
    if not stubs:
        return None, None      # EUSER not where the stock index says: not a hybrid of this firmware
    lo, hi = min(a for a, _ in stubs), max(a for a, _ in stubs) + 8
    # the exec personality the device's user side needs (registry id; the kernel picks its tables by it)
    pers = 0
    try:
        name = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'get', 'platform.personality'],
                              env=env, capture_output=True, text=True, check=True).stdout.strip()
        reg = open(os.path.join(ROOT, 'personalities/registry.toml')).read()
        m = re.search(r'^%s\s*=\s*(\d+)' % re.escape(name), reg, re.M)
        pers = int(m.group(1)) if m else 0
    except (subprocess.CalledProcessError, OSError):
        pass
    args = 'rom /rom/%s\nbase %x\nsize %x\neuser_expdir %x\nstubs %x %x\npersonality %x\n' % (
        os.path.basename(real), idx['base'], len(img), im['expdir'], lo, hi, pers)
    # the fast exec numbers nk_rom's EUSER calls use, from the personality's exec map (sym92: F0f/F10, Belle's sym102:
    # F0d/F0e). Bug 2026-12-01: nk_rom had the 9.2 numbers built in and failed on the 808
    try:
        emap = open(os.path.join(ROOT, 'personalities', name, 'exec.map')).read()
        for nm, key in (('FastCounter', 'fastexec_fastcounter'), ('NTickCount', 'fastexec_ntickcount')):
            m = re.search(r'^F([0-9a-fA-F]+)\s+%s\b' % nm, emap, re.M)
            if m:
                args += '%s %s\n' % (key, m.group(1))
    except (OSError, NameError):
        pass
    # the phone's RAM (profile board.ram_mb, as QEMU's -m): the kernel's default is 128 MB (bug 2026-11-28)
    ram = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'get', 'board.ram_mb'], env=env,
                         capture_output=True, text=True).stdout.strip()
    if ram.isdigit() and int(ram) > 0:
        args += 'ram_mb %d\n' % int(ram)
    try:
        qa = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'qemu-args'], env=env,
                            capture_output=True, text=True, check=True).stdout.split()
        for x in qa:
            if x.startswith('syborg-platform.config='):
                args += 'boardconfig %s\n' % x.split('=', 1)[1]
            if x == 'syborg-pointer.input=on':
                args += 'touch 1\n'                                  # a touch phone: the pointer model (hptr.cpp)
            if x.startswith('syborg-fb.width=') or x.startswith('syborg-fb.height='):
                args += 'fb%s %s\n' % (x[10], x.split('=', 1)[1])      # fbw / fbh
            if x.startswith('syborg-modem.replies='):
                # the fake modem's reply table (generated next to the ROM: inside the /rom share). Hosted copy
                # without the replies in HOSTED_HOLD_REPLIES (docs/hacks.md: held back on the hosted board)
                tab = os.path.realpath(x.split('=', 1)[1])
                held = tab[:-4] + '-hosted.tab'
                lines = open(tab).read().splitlines(True)
                text = ''.join(l for l in lines if not any(l.startswith(h) for h in HOSTED_HOLD_REPLIES))
                if not os.path.exists(held) or open(held).read() != text:
                    open(held, 'w').write(text)
                rel = os.path.relpath(held, os.path.dirname(real))
                if not rel.startswith('..'):
                    args += 'replies /rom/%s\n' % rel
    except subprocess.CalledProcessError:
        pass
    if os.path.exists(real + '.rofs'):
        args += 'rofs /rom/%s.rofs\n' % os.path.basename(real)      # the flash window (medrofs)
    # the drives past first boot (C: and E: NVMemory images), shared read-only; tests map them private
    global SEED_SHARE
    seed = hosted_seed(seed_dir(dev), dev)
    if os.path.exists(os.path.join(seed, 'nvmemory.img')):
        SEED_SHARE = seed
        args += 'nvmem /seed/nvmemory.img\n'
        if os.path.exists(os.path.join(seed, 'nvmemory2.img')):
            args += 'nvmem2 /seed/nvmemory2.img\n'
    return os.path.dirname(real), args


def pack(init, tests, extra=()):
    d = stat.S_IFDIR | 0o755
    x = stat.S_IFREG | 0o755
    ents = [('dev', d, None), ('proc', d, None), ('sys', d, None), ('t', d, None),
            ('init', x, open(init, 'rb').read())]
    ents += [('t/' + os.path.basename(t), x, open(t, 'rb').read()) for t in tests]
    ents += [(n, stat.S_IFREG | 0o644, data.encode()) for n, data in extra]
    # --host-arm32 builds are for the N9, never the VM: their own file, so the shared VM image stays as it was
    img = os.path.join(OUT, 'initramfs-arm32.cpio' if IMAGE_BASE != '0xd0000000' else 'initramfs.cpio')
    cpio(img, ents)
    return img


# tests that need more than the default per-test time (seconds, under TCG); they run only when named
SLOW = {'nk_sa': 900}

MATRIX = [('cortex-a55', 1), ('cortex-a55', 2), ('cortex-a55', 4), ('max', 4)]


PHONE_GL_ADDR = 6           # the GL channel's ivshmem device: PCI 00:06.0 (the screen's is PHONE_SHM_ADDR)
GL_SERVERS = []


def gl_setup(a, chan):
    """--gl: the host GL server (src/hosted/glserver) on a fresh channel file, and what the VM needs for it
    (QEMU args, the env the hosted board reads). The server runs syborg_gl.c on this machine's GPU with the
    device's GL identity, EGL configs and graphics memory (its syborg-gl QEMU properties)."""
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        sys.exit('htest: glserver build failed:\n' + r.stdout + r.stderr)
    with open(chan, 'wb') as f:
        f.truncate(64 << 20)
    args = [os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', chan,
            '--frame-file', chan + '.frames']     # composed-frame counter, as QEMU's syborg-gl.frame-file (ui_compare)
    if DEVICE:
        qa = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'qemu-args'],
                            env=dict(os.environ, SYBORG_DEVICE=DEVICE), capture_output=True, text=True).stdout.split()
        for x in qa:
            for prop, opt in (('identity', '--identity'), ('egl-configs', '--egl-configs'),
                              ('gpu-memory-mb', '--gpu-memory-mb'), ('msaa', '--msaa')):
                if x.startswith('syborg-gl.%s=' % prop):
                    args += [opt, x.split('=', 1)[1]]
    args += os.environ.get('GLSERVER_ARGS', '').split()     # e.g. GLSERVER_ARGS="--vsync-hz 0" (pacing off)
    log = open(chan + '.log', 'w')
    GL_SERVERS.append(subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT))
    qemu = ['-object', 'memory-backend-file,id=glchan,size=64M,mem-path=%s,share=on' % chan,
            '-device', 'ivshmem-plain,memdev=glchan,addr=0x%x' % PHONE_GL_ADDR]
    return qemu, 'GLCHAN=/sys/bus/pci/devices/0000:00:%02x.0/resource2' % PHONE_GL_ADDR


def gl_stop():
    for p in GL_SERVERS:
        if p.poll() is None:
            p.terminate()
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()


def boot_one(img, tests, cpu, smp, a, tag):
    """one QEMU run of `tests` (all when empty); returns (results {name: (res, code, ms)}, summary, log, lines)"""
    append = 'console=ttyAMA0 panic=-1 quiet'
    if tests:
        append += ' htest=' + ','.join(tests)
    append += ' htest.timeout=%d htest.cp15=%s %s' % (a.timeout, a.cp15, a.append)
    glq, glenv = gl_setup(a, os.path.join(OUT, 'gl-%s.chan' % (tag or 'run'))) if a.gl else ([], None)
    for kv in a.env + (['KTRACE=%s' % a.trace] if a.trace else []) + (['XTRACE=%d' % a.xtrace] if a.xtrace else []) + \
            ([glenv] if glenv else []):
        append += ' htest.env.' + kv
    for n in (tests or SLOW):
        if n in SLOW and not a.timeout_given:
            append += ' htest.t.%s=%d' % (n, SLOW[n])
    cmd = [QEMU, '-M', 'virt,gic-version=3', '-accel', 'tcg', '-cpu', cpu, '-smp', str(smp), '-m', '1024',
           '-kernel', KERNEL, '-initrd', img, '-append', append.strip(),
           '-nographic', '-no-reboot', '-serial', 'stdio', '-monitor', 'none'] + glq
    if a.rom_share:
        cmd += ['-virtfs', 'local,path=%s,mount_tag=rom,security_model=none,readonly=on' % a.rom_share]
    if SEED_SHARE:
        cmd += ['-virtfs', 'local,path=%s,mount_tag=seed,security_model=none,readonly=on' % SEED_SHARE]
    # what tests produce for the host (framebuffer dumps): /out in the VM, one directory per run
    vmout = os.path.join(OUT, 'vmout', tag or 'run')
    os.makedirs(vmout, exist_ok=True)
    cmd += ['-virtfs', 'local,path=%s,mount_tag=out,security_model=mapped-xattr' % vmout]
    log = os.path.join(OUT, 'console%s.log' % ('-' + tag if tag else ''))
    total_limit = 60 + a.timeout * (len(tests) or 30) + (0 if a.timeout_given else sum(SLOW.get(n, 0) for n in (tests or SLOW)))
    t0 = time.time()
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
    results, summary, lines = {}, None, []
    with open(log, 'w') as lf:
        for raw in p.stdout:
            line = raw.decode('utf-8', 'replace').rstrip('\r\n')
            lf.write(line + '\n')
            lines.append(line)
            m = re.match(r'HTEST-RESULT (\S+) (\S+) (-?\d+) (\d+)', line)
            if m:
                results[m.group(1)] = (m.group(2), int(m.group(3)), int(m.group(4)))
            if line.startswith('HTEST-SUMMARY'):
                summary = line
            if a.live and (a.verbose or line.startswith('HTEST') or line.startswith('  ')):
                print(line, flush=True)
            if time.time() - t0 > total_limit:
                p.kill()
                lines.append('htest: overall time limit reached')
                break
    p.wait()
    gl_stop()
    return results, summary, log, lines


def test_output(lines, name):
    """the lines a test printed (between its BEGIN and RESULT)"""
    out, on = [], False
    for l in lines:
        if l == 'HTEST-BEGIN ' + name:
            on = True
            continue
        if l.startswith('HTEST-RESULT ' + name + ' '):
            break
        if on:
            out.append(l)
    return out


PHONE_SHM_BYTES = 4 << 20   # the screen (up to 1024x1000 XRGB), key and pointer rings (hdisplay.cpp)
PHONE_SHM_ADDR = 5        # the ivshmem device's PCI slot: /sys/bus/pci/devices/0000:00:05.0/resource2 in the VM


def run_phone(img, a):
    """the phone (kn_efile in PHONE mode) with its screen in host shared memory: an ivshmem device whose memory
    is the file a.shm (tools/hosted/phone.py draws it and writes keys into it); serial log in OUT/phone.log;
    returns when the VM ends"""
    shm = a.shm or os.path.join(OUT, 'phone.shm')
    serial = a.serial or os.path.join(OUT, 'phone.log')
    with open(shm, 'wb') as f:
        f.truncate(PHONE_SHM_BYTES)
    append = ('console=ttyAMA0 panic=-1 quiet htest=kn_efile htest.timeout=100000000 htest.cp15=%s '
              'htest.env.PHONE=/sys/bus/pci/devices/0000:00:%02x.0/resource2 %s' % (a.cp15, PHONE_SHM_ADDR, a.append))
    glq, glenv = gl_setup(a, os.path.join(os.path.dirname(shm), 'gl.chan')) if a.gl else ([], None)
    # every nanothread on CPU 0, the host helper threads on the others (HPIN, lxhost.cpp): 2026-11-13, the 808's
    # home page 2 drew 11.2 -> 18.1 fps (hand-overs without cross-CPU wake-ups). --env HPIN=ffffffff: off
    pin = [] if any(kv.startswith('HPIN=') for kv in a.env) or a.smp < 2 else ['HPIN=0']
    for kv in a.env + pin + ([glenv] if glenv else []):
        append += ' htest.env.' + kv
    cmd = [QEMU, '-M', 'virt,gic-version=3', '-accel', 'tcg', '-cpu', a.cpu, '-smp', str(a.smp), '-m', '1024',
           '-kernel', KERNEL, '-initrd', img, '-append', append.strip(), '-no-reboot', '-display', 'none',
           '-object', 'memory-backend-file,id=phonefb,size=%dM,mem-path=%s,share=on' % (PHONE_SHM_BYTES >> 20, shm),
           '-device', 'ivshmem-plain,memdev=phonefb,addr=0x%x' % PHONE_SHM_ADDR,
           '-name', 'hosted %s' % a.rom, '-serial', 'file:%s' % serial, '-monitor', 'none'] + glq
    if a.qmp:
        cmd += ['-qmp', 'unix:%s,server,nowait' % a.qmp]
    if a.rom_share:
        cmd += ['-virtfs', 'local,path=%s,mount_tag=rom,security_model=none,readonly=on' % a.rom_share]
    if SEED_SHARE:
        cmd += ['-virtfs', 'local,path=%s,mount_tag=seed,security_model=none,readonly=on' % SEED_SHARE]
    print('htest: phone %s, screen in %s, serial log %s' % (a.rom, os.path.relpath(shm, ROOT),
                                                           os.path.relpath(serial, ROOT)),
          flush=True)
    import signal
    q = subprocess.Popen(cmd)
    def stop(*_):
        q.terminate()       # never leave the VM behind (an interrupted or timed-out htest)
        gl_stop()
        sys.exit(130)
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    r = q.wait()
    gl_stop()
    return r


def run_all(img, names, a):
    for p, how in ((QEMU, 'scripts/build-hosted-qemu.sh'),
                   (KERNEL, 'scripts/build-hosted-kernel.sh' + (' --nocompat' if a.arch == 'a64' else ''))):
        if not os.path.exists(p):
            sys.exit('htest: %s missing: run %s' % (p, how))
    configs = MATRIX if a.matrix else [(a.cpu, a.smp)]
    jobs = max(1, a.jobs)
    shards = [names[i::jobs] for i in range(jobs)] if jobs > 1 else [list(a.tests)]
    shards = [sh for sh in shards if sh or jobs == 1]
    runs = [(cpu, smp, i, sh) for cpu, smp in configs for i, sh in enumerate(shards)]
    a.live = len(runs) == 1
    t0 = time.time()
    from concurrent.futures import ThreadPoolExecutor
    width = min(len(runs), max(1, (os.cpu_count() or 4) // 2))
    with ThreadPoolExecutor(max_workers=width) as ex:
        # a log per run, named after the config and its tests, so that concurrent htest invocations
        # (e.g. a long nk_sa run beside quick runs) do not write the same file
        def tag(r):
            names_part = '-'.join(r[3])[:60] if r[3] else 'all'
            return '%s-smp%d-%s' % (r[0], r[1], names_part) if len(runs) == 1 else '%s-smp%d-%d' % (r[0], r[1], r[2])
        futs = [(r, ex.submit(boot_one, img, r[3], r[0], r[1], a, tag(r))) for r in runs]
        done = [(r, f.result()) for r, f in futs]
    ok = True
    table = {}
    for (cpu, smp, i, sh), (results, summary, log, lines) in done:
        cfg = '%s/smp%d' % (cpu, smp)
        expect = sh or names
        for n in expect:
            res = results.get(n, ('MISSING', -1, 0))
            table.setdefault(n, {})[cfg] = res
            if res[0] not in ('PASS', 'SKIP'):
                ok = False
                if not a.live:
                    print('--- %s on %s: %s (%s)' % (n, cfg, res[0], os.path.relpath(log, ROOT)))
                    for l in test_output(lines, n)[-25:]:
                        if not l.startswith('  ok '):
                            print(l)
        if summary is None:
            ok = False
            print('htest: %s shard %d: no summary (guest died?), %s' % (cfg, i, os.path.relpath(log, ROOT)))
    if not a.live:
        cfgs = ['%s/smp%d' % c for c in configs]
        print('%-16s' % 'test' + ''.join('%-18s' % c for c in cfgs))
        for n in sorted(table):
            print('%-16s' % n + ''.join('%-18s' % ('%s %dms' % table[n][c][0::2] if c in table[n] else '-') for c in cfgs))
    npass = sum(1 for n in table for c in table[n] if table[n][c][0] in ('PASS', 'SKIP'))
    nall = sum(len(table[n]) for n in table)
    print('htest: %d/%d passed, %d QEMU runs (%d in parallel), %.1f s' % (npass, nall, len(runs), width, time.time() - t0))
    return 0 if ok and nall else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('tests', nargs='*')
    ap.add_argument('--build-only', action='store_true')
    ap.add_argument('--phone', action='store_true',
                    help='boot the device to its home screen in a window (virtio-gpu, keyboard); runs until closed')
    ap.add_argument('--gl', action='store_true',
                    help='syborg-gl on the host GL server (src/hosted/glserver, this machine\'s GPU): needed by phones '
                         'that compose on the GPU (N8, 701, 808)')
    ap.add_argument('--serial', help='--phone: the serial log file (default build/hosted/htest/phone.log; '
                    'a second phone at once needs its own --shm and --serial)')
    ap.add_argument('--shm', help='--phone: the shared screen/keys file (default build/hosted/htest/phone.shm)')
    ap.add_argument('--qmp', help='--phone: a QMP unix socket path')
    ap.add_argument('--cpu', default='cortex-a55')
    ap.add_argument('--smp', type=int, default=4)
    ap.add_argument('--timeout', type=int, default=None, help='per-test limit in seconds (default 60; SLOW tests more)')
    ap.add_argument('--cp15', default='1', choices='012')
    ap.add_argument('--append', default='')
    ap.add_argument('-v', '--verbose', action='store_true')
    ap.add_argument('--env', action='append', default=[], metavar='NAME=VALUE', help='environment for the tests')
    ap.add_argument('--trace', metavar='MASK', help='kernel trace mask for kn_* tests (hex, nk_trace.h bits: '
                    '2 KBOOT, 0x40 KPROC, 0x80 KEXEC, 0x200 KTHREAD, 0x400 KDLL)')
    ap.add_argument('--xtrace', type=int, default=0, metavar='N', help='print the first N trapped exec calls '
                    '(name them: tools/hosted/execnames.py)')
    ap.add_argument('-j', '--jobs', type=int, default=1, help='split the tests over N QEMUs run in parallel')
    ap.add_argument('--rom', default=None,
                    help='device whose composed core ROM the ROM tests map (shared read-only); "" for none')
    ap.add_argument('--arch', default='arm', choices=('arm', 'a64'),
                    help='arm: the 32-bit kernel (the reference); a64: the ILP32 kernel under the nucleus, in a VM '
                         'without 32-bit support (hosted-arm64)')
    ap.add_argument('--host-arm32', action='store_true',
                    help='for a 32-bit ARM Linux host (Nokia N9: Cortex-A8, user space below 0xBF000000): ARMv7-A '
                         'without the divide/virtualization extensions, the kernel side at 0x90000000 '
                         '(HOSTED_KSIDE_BASE), our image at 0xA0000000; output in build/hosted/htest/dev/<rom>-arm32')
    ap.add_argument('--matrix', action='store_true',
                    help='run on every machine config (%s) in parallel' % ', '.join('%s/smp%d' % c for c in MATRIX))
    a = ap.parse_args()
    a.timeout_given = a.timeout is not None
    if a.timeout is None:
        a.timeout = 60
    global DEVICE, BOUT
    if a.rom is None:	# arm: $SYBORG_DEVICE or the N95; a64 (hosted-arm64 is 808-only): none unless asked
        a.rom = os.environ.get('SYBORG_DEVICE', 'nokia-n95-8gb-rm320') if a.arch == 'arm' else ''
    DEVICE = a.rom
    BOUT = os.path.join(OUT, 'dev', a.rom or 'generic')
    if a.host_arm32:
        global IMAGE_BASE
        IMAGE_BASE = '0xa0000000'
        CC32[CC32.index('-march=armv7ve')] = '-march=armv7-a'
        CC32.append('-DHOSTED_KSIDE_BASE=0x90000000u')
        CC32.append('-DHOSTED_NO_GENERIC_TIMER')     # Cortex-A8: no CNTVCT/CNTFRQ (clock_gettime instead)
        CC32.append('-DHOSTED_DATA_NOEXEC')          # user data read/write, execute per page (memmodel.h)
        BOUT += '-arm32'
    if a.arch == 'a64':
        global KERNEL, KCPU
        KERNEL = KERNEL_NOCOMPAT
        KCPU = 'a64'
        init, tests = build_a64()
    else:
        init, tests = build()
    if a.tests:
        known = {os.path.basename(t) for t in tests}
        bad = [t for t in a.tests if t not in known]
        if bad:
            sys.exit('htest: unknown tests %s (have %s)' % (bad, sorted(known)))
    a.rom_share, rom_args = rom_setup(a.rom)
    img = pack(init, tests, [('t/nk_rom.args', rom_args)] if rom_args else [])   # read by nk_rom, kn_*
    if a.phone:
        return run_phone(img, a)
    if a.build_only:
        print('htest: built %d tests, %s' % (len(tests), os.path.relpath(img, ROOT)))
        return 0
    names = list(a.tests) or sorted(os.path.basename(t) for t in tests if os.path.basename(t) not in SLOW)
    return run_all(img, names, a)


if __name__ == '__main__':
    sys.exit(main())

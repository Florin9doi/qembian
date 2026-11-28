#!/usr/bin/env python3
"""A hosted EKA2 phone bundle for a real arm64 Linux device (the Pixel 3a under postmarketOS): everything the phone
needs without the test VM, plus the window to show it. The Symbian side runs as a native 32-bit ARM process there,
exactly as in the test VM (docs/hosted-eka2/pixel-3a.md).

    python3 tools/hosted/device-bundle.py [--rom nokia-n95-8gb-rm320] [--out DIR] [--tar FILE.tar]

The bundle (default build/hosted/bundle/<device>/; it contains firmware and drive images: never commit or
publish it):
  run.sh            starts the phone on the device as root (sysctls, /t /rom /seed links, the GL server for phones
                    that compose on the GPU, the phone program); `run.sh view` opens the window (phone.py --attach)
  t/kn_efile        the hosted kernel + board + phone (the htest program, in phone mode), and t/nk_rom.args
  rom/              the composed ROM and what its arguments name (ROFS, the fake modem's reply table)
  seed/             the drives past first boot (SQLite logs checkpointed), sparse
  src/, scripts/    the GL server's sources: built on the device (`run.sh build-gl`, needs gcc, glib, epoxy)
  tools/, models/, platform/   the phone window (tools/hosted/phone.py) and the device profile it reads
Original work for qembian.
"""
import argparse, os, re, shlex, shutil, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'tools/hosted'))


def copy_sparse(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    subprocess.run(['cp', '--sparse=always', src, dst], check=True)
    subprocess.run(['fallocate', '--dig-holes', dst], check=False)     # zero blocks become holes


def copy_tree(src, dst, ignore=None):
    if os.path.exists(dst):
        shutil.rmtree(dst)
    shutil.copytree(src, dst, ignore=ignore, symlinks=True)


RUN_SH = r'''#!/bin/sh
# qembian hosted phone on a real device (docs/hosted-eka2/pixel-3a.md). As root:
#   ./run.sh build-gl    once: build the GL server here (phones that compose on the GPU: GL=1 below)
#   ./run.sh             start the phone (serial log: $RUN/phone.log); Ctrl-C stops it
#   ./run.sh view        the window (another terminal, in the graphical session; touch = mouse)
#   ./run.sh check       what this kernel offers the 32-bit Symbian process
#   ./run.sh reset-drives  the phone's C:/E: back to the bundle's seed (factory state of this bundle)
set -e
B=$(cd "$(dirname "$0")" && pwd)
RUN=${RUN:-/tmp/qembian}
DEVICE=@DEVICE@
GL=@GL@
# the phone's own drives: copies of the bundle's seed images, written in place (NVPERSIST), outside the bundle so a
# deploy keeps them. Bug 2026-11-28: the seed was mapped private, every setting (the language) was lost at restart.
# PERSIST=0: the old behaviour (drives from the seed, changes dropped at exit)
STATE=${STATE:-/var/lib/qembian/$DEVICE}
case "$1" in
build-gl)
    cd "$B" && CC=${CC:-cc} bash scripts/build-glserver.sh
    exit ;;
view)
    exec python3 "$B/tools/hosted/phone.py" --rom "$DEVICE" --attach "$RUN/phone.shm" --serial "$RUN/phone.log" ;;
check)
    echo "kernel: $(uname -a)"
    for f in /proc/sys/abi/swp /proc/sys/abi/cp15_barrier /proc/sys/abi/setend; do
        [ -e "$f" ] && echo "$f present" || echo "$f missing (ARMv5/v6 user code needs it; Belle phones may not)"
    done
    zcat /proc/config.gz 2>/dev/null | grep -E '^CONFIG_(COMPAT|SECCOMP_FILTER|ARMV8_DEPRECATED|SWP_EMULATION|CP15_BARRIER_EMULATION|COMPAT_ALIGNMENT_FIXUPS|MEMFD_CREATE|CROSS_MEMORY_ATTACH)=' \
        || echo "no /proc/config.gz: check the kernel config by hand (docs/hosted-eka2/pixel-3a.md)"
    file "$B/t/kn_efile" 2>/dev/null || true
    exit ;;
reset-drives)
    rm -f "$STATE"/nvmemory*.img
    echo "run.sh: $STATE cleared; the next start copies the seed"
    exit ;;
esac
[ "$(id -u)" = 0 ] || { echo "run.sh: as root (sysctls, /t /rom /seed)"; exit 1; }
echo 1 > /proc/sys/abi/swp 2>/dev/null || true
echo 1 > /proc/sys/abi/cp15_barrier 2>/dev/null || true
# the phone program reads /t/nk_rom.args, /rom/... and /seed/... (the test VM's layout)
SEED="$B/seed"
if [ "${PERSIST:-1}" = 1 ]; then
    mkdir -p "$STATE"
    for f in "$B"/seed/*.img; do
        t="$STATE/$(basename "$f")"
        if [ ! -e "$t" ]; then
            echo "qembian: first start: copying $(basename "$f") to $STATE"
            # sparse copy (the 808's E: is an 8 GB file, mostly holes): rsync -S; BusyBox cp has no --sparse
            # (bug 2026-11-28, postmarketOS: the first start failed and the service stopped)
            if command -v rsync >/dev/null; then rsync -S "$f" "$t.new"; else cp "$f" "$t.new"; fi && mv -f "$t.new" "$t"
        fi
    done
    SEED="$STATE"
fi
for d in t rom seed; do
    src="$B/$d"; [ "$d" = seed ] && src="$SEED"
    if [ -L "/$d" ] || [ ! -e "/$d" ]; then ln -sfn "$src" "/$d"; else echo "run.sh: /$d exists and is not our link"; exit 1; fi
done
mkdir -p "$RUN"
# the previous run's logs are kept (a boot that failed and was restarted by the service: 2026-11-28)
for f in phone.log gl.log; do [ -f "$RUN/$f" ] && mv -f "$RUN/$f" "$RUN/$f.1"; done
rm -f "$RUN/phone.shm"; truncate -s 4M "$RUN/phone.shm"
# every nanothread on one CPU (the last: on the Pixel 3a a big Cortex-A75 core), helper threads on the others;
# HPIN=ffffffff ./run.sh turns it off (lxhost.cpp)
ENVV="HTEST=1 PHONE=$RUN/phone.shm HPIN=${HPIN:-$(printf %x $(($(nproc) - 1)))}"
# HOSTED_ENV: more KEY=VALUE pairs for the kernel process (e.g. GLSTAT=1 GLTRACE=1: docs/hosted-eka2/tests.md)
ENVV="$ENVV ${HOSTED_ENV:-}"
if [ -n "${KMS:-}" ]; then
    # the panel is the GL server's: no framebuffer mirror for a viewer window (hdisplay.cpp NOMIRROR)
    ENVV="$ENVV NOMIRROR=1"
    # the big cluster at full clock while the phone runs: its GL threads hand requests back and forth in short bursts
    # that never raise schedutil's clock (Pixel 3a night 2026-11-28: frames x3.7). Set at every start: qembian-mode set
    # it only when switching modes, and a reboot of the Pixel left schedutil (re3: 2.2 -> 3.2 fps once set again)
    for p in /sys/devices/system/cpu/cpufreq/policy*; do
        [ "$(cat "$p/cpuinfo_max_freq" 2>/dev/null || echo 0)" -ge 1900000 ] && echo performance > "$p/scaling_governor" 2>/dev/null
    done
fi
[ "${PERSIST:-1}" = 1 ] && ENVV="$ENVV NVPERSIST=1"
if [ "$GL" = 1 ]; then
    [ -x "$B/build/hosted/glserver/glserver" ] || { echo "run.sh: build the GL server first: ./run.sh build-gl"; exit 1; }
    rm -f "$RUN/gl.chan"; truncate -s 64M "$RUN/gl.chan"
    # KMS=1: the GL server draws on the panel itself (no window, nothing else may hold the panel: qembian-mode)
    # KMS=1 also gives the GL server the touchscreen and the buttons (into phone.shm's rings; gl/keys.txt: the
    # device's key scan codes); STRIP=0: no key strip under the picture
    # KMS=1: OpenVG MSAA off when the guest is shown 1:1 on the panel (H-pixel-msaa: 4x at 1080x1920 cost the Pixel 3a
    # a third of its frames), the profile's when it is scaled up (stock 808: 360x640 at 3x); MSAA=N: N in any case.
    # QEMU and the PC keep the profile's value.
    "$B/build/hosted/glserver/glserver" --chan "$RUN/gl.chan" @GLARGS@ \
        ${KMS:+--kms --phone-shm "$RUN/phone.shm" --keys "$B/gl/keys.txt" --screen @SCREEN@ --msaa-at-1x "${MSAA:-0}"} \
        ${MSAA:+--msaa "$MSAA"} \
        $( [ "$STRIP" = 0 ] && echo --no-strip ) \
        > "$RUN/gl.log" 2>&1 &
    GLPID=$!
    trap 'kill $GLPID 2>/dev/null' EXIT
    ENVV="$ENVV GLCHAN=$RUN/gl.chan"
fi
cd "$RUN"
echo "qembian: $DEVICE starting; log $RUN/phone.log; window: $0 view"
env -i $ENVV "$B/t/kn_efile" > "$RUN/phone.log" 2>&1
'''


def keys_txt(device):
    """'name 0xscan' per key of the device's keymap (tools/device.py qemu_keymap lines 'host 0xscan   # name')"""
    sys.path.insert(0, os.path.join(ROOT, 'tools'))
    import device as devmodel
    lines = []
    for line in devmodel.qemu_keymap(devmodel.load(device)):
        m = re.match(r'\S+ (0x[0-9a-fA-F]+)\s+#\s*(\S+)', line)
        if m:
            lines.append('%s %s\n' % (m.group(2), m.group(1)))
    return ''.join(lines)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--rom', default=os.environ.get('SYBORG_DEVICE', 'nokia-n95-8gb-rm320'))
    ap.add_argument('--out')
    ap.add_argument('--tar', help='also pack the bundle into this tar (sparse)')
    a = ap.parse_args()
    out = a.out or os.path.join(ROOT, 'build/hosted/bundle', a.rom)
    os.makedirs(out, exist_ok=True)
    # 1. the phone program, built for this device (htest's per-device build)
    r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/hosted/htest.py'), '--rom', a.rom, '--build-only'],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit('device-bundle: build failed:\n' + r.stdout[-2000:] + r.stderr[-2000:])
    import htest
    exe = os.path.join(htest.OUT, 'dev', a.rom, 't', 'kn_efile')
    if not os.path.exists(exe):
        sys.exit('device-bundle: no %s' % exe)
    share, args = htest.rom_setup(a.rom)
    if not share:
        sys.exit('device-bundle: no composed ROM for %s (tools/device.py build)' % a.rom)
    os.makedirs(os.path.join(out, 't'), exist_ok=True)
    shutil.copy2(exe, os.path.join(out, 't', 'kn_efile'))
    open(os.path.join(out, 't', 'nk_rom.args'), 'w').write(args)
    # 2. what the arguments name under /rom, and the drives
    for line in args.splitlines():
        for w in line.split()[1:]:
            if w.startswith('/rom/'):
                copy_sparse(os.path.join(share, w[5:]), os.path.join(out, 'rom', w[5:]))
            elif w.startswith('/seed/'):
                copy_sparse(os.path.join(htest.SEED_SHARE, w[6:]), os.path.join(out, 'seed', w[6:]))
    # 3. the GL server's sources and the flags the profile gives it (phones that compose on the GPU)
    env = dict(os.environ, SYBORG_DEVICE=a.rom)
    qa = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'qemu-args'], env=env,
                        capture_output=True, text=True).stdout.split()
    gl = any(x.startswith('syborg-gl.identity=') for x in qa)      # the phone has the syborg-gl device
    glargs = []
    # the device's keys for the GL server's panel input (glserver --keys): "name 0xSCAN" from the keymap
    os.makedirs(os.path.join(out, 'gl'), exist_ok=True)
    open(os.path.join(out, 'gl', 'keys.txt'), 'w').write(keys_txt(a.rom))
    for x in qa:
        for prop, opt in (('identity', '--identity'), ('egl-configs', '--egl-configs'),
                          ('gpu-memory-mb', '--gpu-memory-mb'), ('msaa', '--msaa')):
            if x.startswith('syborg-gl.%s=' % prop):
                v = x.split('=', 1)[1]
                if prop in ('identity', 'egl-configs'):         # files: into the bundle
                    copy_sparse(v, os.path.join(out, 'gl', os.path.basename(v)))
                    v = '"$B/gl/%s"' % os.path.basename(v)
                glargs += [opt, v]
    for d in ('src/hosted/glserver', 'src/syvg', 'src/hosted/include/board'):
        copy_tree(os.path.join(ROOT, d), os.path.join(out, d))
    if gl:
        # scripts/build-syvg.sh compiles the pinned OpenVG reference implementation and the Khronos headers;
        # without them `run.sh build-gl` on the device fails with
        # "cp: can't stat 'external/oss.FCL.sf.os.graphics/openvg/.../sfopenvg'" (bug 2026-11-14, Pixel 3a)
        g = 'external/oss.FCL.sf.os.graphics'
        for sub in ('openvg/openvgrefimplementation/sfopenvg',
                    'openvg/openvginterface/include',
                    'egl/eglinterface/include/1.4'):
            copy_tree(os.path.join(ROOT, g, sub), os.path.join(out, g, sub))
    os.makedirs(os.path.join(out, 'src/qemu-syborg/hw/arm'), exist_ok=True)
    hw = os.path.join(ROOT, 'src/qemu-syborg/hw/arm')
    for f in os.listdir(hw):
        if f.startswith('syborg_gl') or f in ('syborg.h', 'syvg.h', 'vg2_fn.h'):
            shutil.copy2(os.path.join(hw, f), os.path.join(out, 'src/qemu-syborg/hw/arm', f))
    os.makedirs(os.path.join(out, 'scripts'), exist_ok=True)
    for f in ('build-glserver.sh', 'build-syvg.sh'):
        shutil.copy2(os.path.join(ROOT, 'scripts', f), os.path.join(out, 'scripts', f))
    # 4. the window and the device profile it reads (text only)
    ign = shutil.ignore_patterns('__pycache__', '*.pyc', 'ghidra')
    copy_tree(os.path.join(ROOT, 'tools'), os.path.join(out, 'tools'), ignore=ign)
    copy_tree(os.path.join(ROOT, 'platform'), os.path.join(out, 'platform'), ignore=ign)
    copy_tree(os.path.join(ROOT, 'personalities'), os.path.join(out, 'personalities'), ignore=ign)
    model = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'get', 'device.model'], env=env,
                           capture_output=True, text=True).stdout.strip()
    os.makedirs(os.path.join(out, 'models'), exist_ok=True)
    for f in os.listdir(os.path.join(ROOT, 'models')):
        src = os.path.join(ROOT, 'models', f)
        if os.path.isfile(src):
            shutil.copy2(src, os.path.join(out, 'models', f))
        elif os.path.isdir(src) and (f == model or a.rom.startswith(f)):
            copy_tree(src, os.path.join(out, 'models', f), ignore=ign)
    fbw = next((x.split('=', 1)[1] for x in qa if x.startswith('syborg-fb.width=')), '0')
    fbh = next((x.split('=', 1)[1] for x in qa if x.startswith('syborg-fb.height=')), '0')
    sh = RUN_SH.replace('@DEVICE@', a.rom).replace('@GL@', '1' if gl else '0').replace('@SCREEN@', '%sx%s' % (fbw, fbh)) \
               .replace('@GLARGS@', ' '.join(glargs))
    open(os.path.join(out, 'run.sh'), 'w').write(sh)
    os.chmod(os.path.join(out, 'run.sh'), 0o755)
    du = subprocess.run(['du', '-sh', out], capture_output=True, text=True).stdout.split()[0]
    print('device-bundle: %s (%s on disk; GL server %s)' % (out, du, 'needed: run.sh build-gl' if gl else 'not needed'))
    if a.tar:
        subprocess.run(['tar', '--sparse', '-C', os.path.dirname(out), '-cf', a.tar, os.path.basename(out)], check=True)
        print('device-bundle: %s (%s)' % (a.tar, subprocess.run(['du', '-sh', a.tar], capture_output=True,
                                                               text=True).stdout.split()[0]))
    return 0


if __name__ == '__main__':
    sys.exit(main())

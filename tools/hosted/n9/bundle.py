#!/usr/bin/env python3
"""The 808 (Belle FP2) bundle for the Nokia N9 host (docs/research/n9-hosted-808.md; host profile
platform/hosts/nokia-n9.toml). Like tools/hosted/device-bundle.py for the Pixel 3a, with what the N9 differs in:
the phone program built for a 32-bit ARM Linux (htest.py --host-arm32), the GL server cross-built for the SGX530
user space (tools/hosted/n9/build-glserver.sh; it runs in the Leste/TI chroot at /mnt/root), the host profile's
--fit / --touch-transform, and a start script for our busybox RAM-boot system instead of run.sh + systemd.

    python3 tools/hosted/n9/bundle.py [--rom nokia-808-rm807] [--out build/n9/bundle]

Contains firmware and drive images: never commit or publish it. Original work for qembian.
"""
import argparse, importlib.util, os, shlex, shutil, subprocess, sys, tomllib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(ROOT, 'tools/hosted'))
HOST = 'nokia-n9'

_spec = importlib.util.spec_from_file_location('device_bundle', os.path.join(ROOT, 'tools/hosted/device-bundle.py'))
DB = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(DB)

START_SH = r'''#!/bin/sh
# Start the hosted 808 on the N9 (our RAM-boot busybox system, docs/research/n9-hosted-808.md). As root:
#   sh start.sh          GPU up, GL server on the panel (in the GPU chroot), then the phone; logs in $RUN. It stays
#                        the phone's parent: a restart of the 808 (exit 3) starts both again (run it in the background)
#   sh start.sh stop     stop both
# GLWRAP=/q/gdbrun: the GL server under gdb (backtrace into gl.log when it dies)
# --lit-brightness 80: the backlight while the phone's display light is on (no light service on the N9: the
#   808's light requests answer -18 and the panel stayed dark, 2026-12-02)
# PHONEENV='K=V ...': extra environment for the phone program (hex values: GLSTAT=1 GLSPINUS=0 EXEMAPMIN=...)
# GLXENV='K=V ...': extra environment for the GL server (SYBORG_GL_STATS=1: its time per command every 5 s in gl.log;
# SYBORG_GL_COUNTS=1: the counts per frame; both need the measurement build, tools/hosted/n9/build-glserver.sh DIAG=1).
# SYBORG_GL_DIAG_FILE: the mode its SIGUSR2 reads (tools/hosted/n9/uibench.sh SKIPDRAW=MODE writes it)
# MSAA=N: OpenVG multisampling (default 0: the SGX530 at 4x MSAA was not tried; the 808 profile asks for 4)
# GLRT=N: the GL server's SCHED_FIFO priority (the host profile's [glserver] rt_priority; 0 = the normal class)
# GLSURF=--window-bound | --present-thread: where the GL server swaps (the host profile's [glserver] present_thread:
#   --present-thread, the swap and page flip on a thread of their own; else --window-bound, on the server's thread)
B=$(cd "$(dirname "$0")" && pwd)
R=${R:-$B/../root}                   # the Leste/TI GPU user space, beside the bundle in the image (mkimage.sh)
R=$(cd "$R" && pwd)
RUN=$R/run/qembian                    # shared by the GL server (chroot: /run/qembian) and the phone: in RAM
stop() {    # the GL server did not always end on TERM (N9 2026-12-02: three alive, the newest without the display)
    killall kn_efile glserver 2>/dev/null
    n=0; while pidof glserver kn_efile >/dev/null && [ $n -lt 10 ]; do usleep 300000; n=$((n + 1)); done
    killall -9 kn_efile glserver 2>/dev/null
    n=0; while pidof glserver kn_efile >/dev/null && [ $n -lt 10 ]; do usleep 300000; n=$((n + 1)); done
}
if [ "$1" = stop ]; then
    stop; exit 0
fi
stop      # one GL server owns the panel: never start beside an old one
mkdir -p "$R/run" "$R/q"
mountpoint -q "$R/run" || mount -t tmpfs -o size=128m tmpfs "$R/run"
mkdir -p "$RUN"
mountpoint -q "$R/q" || mount -o bind "$B" "$R/q"
for d in proc sys dev; do mountpoint -q "$R/$d" || { mkdir -p "$R/$d"; mount -o bind "/$d" "$R/$d"; }; done
# the GL server on TI's SGX530 rev 1.2.5 user space (/opt/ti335x, mkimage.sh): Leste's rev 1.2.1 GLES drew every
# render target with a wrong layout (N9 2026-12-02). TI's libdbm accepts only a "tilcdc" display driver and allocates
# from /dev/dma_heap/system: drmname-shim.c answers "tilcdc" for omapdrm and sends the allocations to the CMA heap
# (contiguous: the OMAP3 display scans them out directly)
TI=/opt/ti335x
GLENV="MESA_LOADER_DRIVER_OVERRIDE=pvr LD_LIBRARY_PATH=$TI/lib LIBGL_DRIVERS_PATH=$TI/lib/dri LD_PRELOAD=$TI/drmname-shim.so DRMNAME_AS=tilcdc DMAHEAP_AS=default_cma_region"
# the GPU's microkernel (once per boot; pvrsrvctl from TI's ti335x build: SGX530 rev 1.2.5)
[ -e "$RUN/.pvr" ] || { chroot "$R" /usr/bin/pvrsrvctl --start --no-module && touch "$RUN/.pvr"; }
# unaligned LDM/STRD etc. from the phone's ARMv5/6 code: fixed up silently (ARM32 Linux: /proc/cpu/alignment 2)
echo 2 > /proc/cpu/alignment 2>/dev/null
# the phone program reads /t/nk_rom.args, /rom/..., /seed/... (the test VM's layout); the drives are written in place
for d in t rom seed; do ln -sfn "$B/$d" "/$d"; done
for f in phone.log gl.log; do [ -f "$RUN/$f" ] && mv -f "$RUN/$f" "$RUN/$f.1"; done
rm -f "$RUN/phone.shm" "$RUN/gl.chan"; truncate -s 4M "$RUN/phone.shm"; truncate -s 64M "$RUN/gl.chan"
# the 808 and the GL server in a memory-capped cgroup, first for the OOM killer: the rest (init, telnet, DHCP, the
# watchdog kickers, charging: -1000 in init) always keeps RESERVE_MB (N9 2026-12-02: the 808 ran the phone out of
# memory, the USB network and telnet died with it, only a forced power-off got it back)
CG=/sys/fs/cgroup/qembian
mountpoint -q /sys/fs/cgroup || mount -t cgroup2 none /sys/fs/cgroup
grep -q memory /sys/fs/cgroup/cgroup.subtree_control || echo +memory > /sys/fs/cgroup/cgroup.subtree_control
mkdir -p $CG
TOTAL_KB=$(awk '/^MemTotal/ {print $2}' /proc/meminfo)
echo $(( (TOTAL_KB - ${RESERVE_MB:-192} * 1024) * 1024 )) > $CG/memory.max
contain() { echo $1 > $CG/cgroup.procs; echo 1000 > /proc/$1/oom_score_adj; }
# the kernel's RT throttling on (this kernel came with it off: runtime = period): a real-time thread that never
# sleeps leaves 5% of each second to the rest, so telnet and the watchdog kickers live; the GL server refuses
# --rt-priority without it
echo 950000 > /proc/sys/kernel/sched_rt_runtime_us 2>/dev/null
# the panel is the GL server's: no console on it
echo 0 > /sys/class/vtconsole/vtcon1/bind 2>/dev/null
env $GLENV SYBORG_GL_DIAG_FILE=/run/qembian/gl.diag ${GLXENV:-} chroot "$R" ${GLWRAP:-} /q/glserver/glserver --chan /run/qembian/gl.chan @GLARGS@ \
    --kms /dev/dri/card0 --phone-shm /run/qembian/phone.shm --keys /q/gl/keys.txt --screen @SCREEN@ \
    --msaa-at-1x 0 @PANELARGS@ --buttons /q/gl/buttons.txt --no-strip --dummy-surface @SURFARGS@ --compose-direct --lit-brightness 80 @DISPLAYARGS@ @SCHEDARGS@ --msaa "${MSAA:-0}" > "$RUN/gl.log" 2>&1 &
GLPID=$!
echo "qembian: GL server pid $GLPID"
contain $GLPID
# the phone looks for the GL device once, at WSERV's start: a phone started before the server is up runs in software
# and alf dies (KErrNotSupported; N9 2026-12-02, the SGX start takes seconds). Wait for "device up" (60 s at most).
n=0
until grep -q "device up" "$RUN/gl.log" 2>/dev/null; do
    kill -0 $GLPID 2>/dev/null || { echo "qembian: the GL server died, see $RUN/gl.log"; exit 1; }
    n=$((n + 1)); [ $n -gt 120 ] && { echo "qembian: the GL server is not up after 60 s, see $RUN/gl.log"; exit 1; }
    usleep 500000
done
cd "$RUN"
env -i HTEST=1 PHONE="$RUN/phone.shm" HPIN=0 NOMIRROR=1 NVPERSIST=1 GLCHAN="$RUN/gl.chan" @HOSTENV@ ${PHONEENV:-} \
    "$B/t/kn_efile" > "$RUN/phone.log" 2>&1 &
PHPID=$!
contain $PHPID
echo "qembian: @DEVICE@ pid $PHPID (log $RUN/phone.log, GL $RUN/gl.log)"
# This script stays the parent of both and does what the phone asked for when it ends. PID 1 here is a shell that
# reaps no orphans: N9 2026-12-02, a language change's restart left the 808 a zombie and the screen hung, and every
# old GL server was a zombie too. Exit 3 = a reset (the 808's restart: language change, a start-up failure) -> start
# again, the drives kept; 0 = switched off -> the GL server off too; killed (start.sh stop) -> the same. Three resets
# in a row each less than RESET_MIN_S after its start: a boot loop, stop.
T0=$(cut -d. -f1 /proc/uptime)
wait $PHPID; rc=$?
up=$(( $(cut -d. -f1 /proc/uptime) - T0 ))
echo "qembian: the phone ended (exit $rc after $up s)"
kill $GLPID 2>/dev/null
n=0; while kill -0 $GLPID 2>/dev/null && [ $n -lt 10 ]; do usleep 300000; n=$((n + 1)); done
kill -9 $GLPID 2>/dev/null
wait $GLPID 2>/dev/null
if [ $rc = 3 ]; then
    [ $up -lt ${RESET_MIN_S:-120} ] && QEMBIAN_RESETS=$(( ${QEMBIAN_RESETS:-0} + 1 )) || QEMBIAN_RESETS=0
    if [ $QEMBIAN_RESETS -ge 3 ]; then
        echo "qembian: $QEMBIAN_RESETS quick resets in a row: not starting again"
        exit 1
    fi
    echo "qembian: the phone restarts"
    export QEMBIAN_RESETS
    exec sh "$B/start.sh"
fi
'''



def surf_args(prof):
    """start.sh's GL server argument for the window: [glserver] present_thread -> --present-thread (the window's swap
    and the page flip on a thread of their own, syborg_gl.c syborg_gl_present_frame), else --window-bound (the
    server's thread keeps the window bound and swaps). Neither switches the window surface per frame (PowerVR waited
    ~250 ms in eglMakeCurrent onto it). GLSURF overrides it on the phone."""
    surf = '--present-thread' if prof.get('glserver', {}).get('present_thread') else '--window-bound'
    return '${GLSURF:-%s}' % surf

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--rom', default='nokia-808-rm807')
    ap.add_argument('--out', default=os.path.join(ROOT, 'build/n9/bundle'))
    a = ap.parse_args()
    prof = tomllib.load(open(os.path.join(ROOT, 'platform/hosts', HOST + '.toml'), 'rb'))
    out = a.out
    os.makedirs(out, exist_ok=True)
    # 1. the phone program for a 32-bit ARM Linux host
    r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/hosted/htest.py'), '--rom', a.rom, '--host-arm32',
                        '--build-only'], capture_output=True, text=True)
    if r.returncode:
        sys.exit('n9 bundle: build failed:\n' + r.stdout[-2000:] + r.stderr[-2000:])
    import htest
    exe = os.path.join(htest.OUT, 'dev', a.rom + '-arm32', 't', 'kn_efile')
    variant = prof.get('bundle', {}).get('rom_variant')
    share, args = htest.rom_setup(a.rom, variant)
    if not share:
        sys.exit('n9 bundle: no ROM %s variant %s (tools/device.py build %s --variant %s)' % (a.rom, variant, a.rom, variant))
    os.makedirs(os.path.join(out, 't'), exist_ok=True)
    shutil.copy2(exe, os.path.join(out, 't', 'kn_efile'))
    open(os.path.join(out, 't', 'nk_rom.args'), 'w').write(args)
    # 2. ROM and drives (sparse)
    for line in args.splitlines():
        for w in line.split()[1:]:
            if w.startswith('/rom/'):
                DB.copy_sparse(os.path.join(share, w[5:]), os.path.join(out, 'rom', w[5:]))
            elif w.startswith('/seed/') and not os.path.exists(os.path.join(out, 'seed', w[6:])):
                DB.copy_sparse(os.path.join(htest.SEED_SHARE, w[6:]), os.path.join(out, 'seed', w[6:]))
    if os.path.isdir(os.path.join(out, 'seed')):
        sys.path.insert(0, os.path.join(ROOT, 'tools'))
        import device as devmodel
        devmodel.seed_reset_dir(devmodel.load(a.rom), os.path.join(out, 'seed'))
    # 3. the GL server (ARM32, SGX user space), its inputs, the profile's GL flags
    gls = os.path.join(ROOT, 'build/n9/glserver/glserver')
    if not os.path.exists(gls):
        sys.exit('n9 bundle: no %s (tools/hosted/n9/build-glserver.sh)' % gls)
    os.makedirs(os.path.join(out, 'glserver'), exist_ok=True)
    shutil.copy2(gls, os.path.join(out, 'glserver', 'glserver'))
    os.makedirs(os.path.join(out, 'gl'), exist_ok=True)
    open(os.path.join(out, 'gl', 'keys.txt'), 'w').write(DB.keys_txt(a.rom))
    import host_buttons, host_panel
    open(os.path.join(out, 'gl', 'buttons.txt'), 'w').write(host_buttons.buttons_txt(HOST, a.rom))
    env = dict(os.environ, SYBORG_DEVICE=a.rom)
    qa = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'qemu-args'], env=env,
                        capture_output=True, text=True).stdout.split()
    glargs = []
    for x in qa:
        for prop, opt in (('identity', '--identity'), ('egl-configs', '--egl-configs'),
                          ('gpu-memory-mb', '--gpu-memory-mb'), ('msaa', '--msaa')):
            if x.startswith('syborg-gl.%s=' % prop):
                v = x.split('=', 1)[1]
                if prop in ('identity', 'egl-configs'):
                    DB.copy_sparse(v, os.path.join(out, 'gl', os.path.basename(v)))
                    v = '/q/gl/%s' % os.path.basename(v)
                glargs += [opt, v]
    disp = prof.get('display', {})
    dargs = (['--fit'] if disp.get('fit') else []) + \
            (['--touch-transform', disp['touch_transform']] if disp.get('touch_transform') else [])
    # [glserver] rt_priority: the GL server SCHED_FIFO (one-CPU hosts, glserver.c set_rt_priority); GLRT=N overrides
    rt = int(prof.get('glserver', {}).get('rt_priority', 0))
    sargs = '--rt-priority "${GLRT:-%d}"' % rt if rt else ''
    surfargs = surf_args(prof)
    fbw = next((x.split('=', 1)[1] for x in qa if x.startswith('syborg-fb.width=')), '0')
    fbh = next((x.split('=', 1)[1] for x in qa if x.startswith('syborg-fb.height=')), '0')
    sh = START_SH.replace('@DEVICE@', a.rom).replace('@SCREEN@', '%sx%s' % (fbw, fbh)) \
        .replace('@GLARGS@', ' '.join(shlex.quote(x) for x in glargs)) \
        .replace('@PANELARGS@', ' '.join(shlex.quote(x) for x in host_panel.glserver_args(HOST))) \
        .replace('@DISPLAYARGS@', ' '.join(shlex.quote(x) for x in dargs)) \
        .replace('@SCHEDARGS@', sargs) \
        .replace('@SURFARGS@', surfargs) \
        .replace('@HOSTENV@', DB.host_env(HOST))
    open(os.path.join(out, 'start.sh'), 'w').write(sh)
    os.chmod(os.path.join(out, 'start.sh'), 0o755)
    du = subprocess.run(['du', '-sh', out], capture_output=True, text=True).stdout.split()[0]
    print('n9 bundle: %s (%s on disk), ROM variant %s, screen %sx%s, GL %s' % (out, du, variant, fbw, fbh, ' '.join(glargs + dargs)))
    return 0


if __name__ == '__main__':
    sys.exit(main())

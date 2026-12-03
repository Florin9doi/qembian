#!/usr/bin/env python3
"""Run tools/hosted/n9/uibench.sh on the N9 (in the background there, so the telnet helper's timeout does not cut it)
and print its report. The hosted kernel's counter addresses come from `nm` of the kn_efile the phone runs (pass a
local copy of it; tools/hosted/n9/pushfiles.py pulls nothing, so keep the deployed one in build/n9/deployed/).

    python3 tools/hosted/n9/uibench.py [--idle] [--skipdraw[=MODE]] [--ksample] LABEL [KN_EFILE]
--idle: no scrolling: 10 s on the menu grid without input (the background CPU, roadmap step 0)
--skipdraw: the GL server draws nothing during the measured run (roadmap step 4a: is the GPU's work the limit?);
--skipdraw=compose|fills|sblend: only the layer draws, the OpenVG fills, or the shader-blend fills (needs the
  measurement build of the GL server: tools/hosted/n9/build-glserver.sh DIAG=1)
--ksample: also tools/hosted/n9/ksample over the measured run (CPU by thread, kernel time by syscall and function;
  build it with build-ksample.sh, pushed to /mnt/q/bundle/ksample), printed after the report
"""
import os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
N9SH = [sys.executable, os.path.join(ROOT, 'tools/hosted/n9/n9sh.py')]
COUNTERS = ['HostedSwitches', 'HostedExecCalls', 'HostedExecSigsys', 'HostedExecSigsysThumb', 'HostedExecPatchFails', 'HostedTicks', 'HostedTicksSkipped', 'HostedSuspends',
            'HostedEventSleeps', 'HostedExeDataSwitches', 'HostedWsdMaps', 'HostedWsdCopied', 'HostedLocalMaps', 'HostedLocalDisplaced', 'HostedExeDataMaps', 'HostedNullIdles', 'HostedGlRequests',
            'HostedGlCallbacks', 'HostedGlRequestNs', 'HostedGlBlocked']
# 64-bit counters: read as microseconds (uibench.sh reads 32-bit words; ns in 9 s would wrap): their high word too


def sh(cmd, timeout=20):
    return subprocess.run(N9SH + [cmd], capture_output=True, text=True, timeout=timeout).stdout


def ctr_string(kn):
    """uibench.sh's CTR: the kernel counters' addresses in the deployed kn_efile (nm)"""
    syms = {}
    for line in subprocess.run(['nm', kn], capture_output=True, text=True).stdout.splitlines():
        p = line.split()
        if len(p) == 3 and (p[2] in COUNTERS or p[2] in ('HostedExecTrapSites', 'HostedGlWaitHist')):
            syms[p[2]] = p[0]
    ctr = ' '.join('%s:0x%s' % (n[6:], syms[n]) for n in COUNTERS if n in syms)
    if 'HostedGlWaitHist' in syms:          # requests by time: <50 us, <200 us, <1 ms, <5 ms, longer
        for i, b in enumerate(('lt50us', 'lt200us', 'lt1ms', 'lt5ms', 'ge5ms')):
            ctr += ' GlReq_%s:0x%x' % (b, int(syms['HostedGlWaitHist'], 16) + 4 * i)
    if 'HostedGlRequestNs' in syms:
        ctr += ' GlRequestNsHi:0x%x' % (int(syms['HostedGlRequestNs'], 16) + 4)
    return ctr


def main():
    args = sys.argv[1:]
    mode = 'idle' if '--idle' in args else ''
    skipdraw = next(('1' if a == '--skipdraw' else a.split('=', 1)[1] for a in args if a.startswith('--skipdraw')), '')
    if skipdraw not in ('', '1', 'all', 'compose', 'fills', 'sblend'):
        sys.exit('uibench: --skipdraw=all|compose|fills|sblend')
    ks = '8.5' if '--ksample' in args else ''
    args = [a for a in args if a not in ('--idle', '--ksample') and not a.startswith('--skipdraw')]
    label = args[0] if args else 'run'
    kn = args[1] if len(args) > 1 else os.path.join(ROOT, 'build/n9/deployed/kn_efile')
    ctr = ctr_string(kn)
    subprocess.run([sys.executable, os.path.join(ROOT, 'tools/hosted/n9/pushfiles.py'), '/tmp',
                    os.path.join(ROOT, 'tools/hosted/n9/uibench.sh')], capture_output=True)
    if ks:
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools/hosted/n9/pushfiles.py'), '/mnt/q/bundle',
                        os.path.join(ROOT, 'build/n9/ksample')], capture_output=True)
    sh('rm -f /tmp/uibench-%s.txt; (KSAMPLE=%s SKIPDRAW=%s MODE=%s CTR="%s" SITES=%s sh /tmp/uibench.sh %s > /dev/null 2>&1 &); echo bg'
       % (label, ks, skipdraw, mode, ctr, '0x' + syms['HostedExecTrapSites'] if 'HostedExecTrapSites' in syms else '', label))
    for _ in range(60):
        time.sleep(3)
        out = sh('cat /tmp/uibench-%s.txt 2>/dev/null' % label)
        if 'fps per step' in out or 'uibench: ' in out:
            print(out.strip())
            if ks:
                print(sh('cat /tmp/uibench-%s.ks 2>/dev/null' % label).strip())
            return 0
    print('uibench: no report after 3 minutes')
    return 1


if __name__ == '__main__':
    sys.exit(main())

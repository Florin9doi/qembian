#!/usr/bin/env python3
"""run.sh of a hosted bundle on a phone's own panel (KMS) sets what the phone needs at every start.

Bugs 2026-11-28 (re3 / GTA III on the Pixel 3a, 2-3 fps):
- the big cluster's `performance` governor was set only by qembian-mode when switching modes; after a reboot of the
  Pixel schedutil stayed and every GL round trip was slow (re3 2.2 -> 3.2 fps once set again);
- h-display mirrored the framebuffer for a viewer window nobody opens in KMS mode (206 ms/s of memcmp).
Both now happen in run.sh when KMS is set, and only then."""
import importlib.util, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main():
    spec = importlib.util.spec_from_file_location('db', os.path.join(ROOT, 'tools/hosted/device-bundle.py'))
    db = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(db)
    sh = db.RUN_SH
    fails = []
    m = re.search(r'if \[ -n "\$\{KMS:-\}" \]; then(.*?)\nfi', sh, re.S)
    if not m:
        fails.append('run.sh: no KMS-only block')
    else:
        blk = m.group(1)
        if 'NOMIRROR=1' not in blk:
            fails.append('run.sh: NOMIRROR=1 not set for KMS')
        if 'scaling_governor' not in blk or 'performance' not in blk or 'cpuinfo_max_freq' not in blk:
            fails.append('run.sh: the big cluster\'s performance governor is not set for KMS')
        # the block as a shell script on a fake sysfs: only the big cluster (max >= 1.9 GHz) changes
        with tempfile.TemporaryDirectory() as t:
            for pol, mx in (('policy0', 1708800), ('policy6', 2016000)):
                os.makedirs(os.path.join(t, pol))
                open(os.path.join(t, pol, 'cpuinfo_max_freq'), 'w').write('%d\n' % mx)
                open(os.path.join(t, pol, 'scaling_governor'), 'w').write('schedutil\n')
            script = 'set -e\nKMS=1\nENVV=x\n' + 'if [ -n "${KMS:-}" ]; then' + blk.replace(
                '/sys/devices/system/cpu/cpufreq', t) + '\nfi\necho "$ENVV"\n'
            r = subprocess.run(['sh', '-c', script], capture_output=True, text=True)
            gov = {p: open(os.path.join(t, p, 'scaling_governor')).read().strip() for p in ('policy0', 'policy6')}
            if r.returncode or gov != {'policy0': 'schedutil', 'policy6': 'performance'} or 'NOMIRROR=1' not in r.stdout:
                fails.append('KMS block on a fake sysfs: rc %d, governors %r, env %r' % (r.returncode, gov, r.stdout.strip()))
    src = open(os.path.join(ROOT, 'src/hosted/variant/hdisplay.cpp')).read()
    if 'NOMIRROR' not in src or '&& mirror' not in src:
        fails.append('hdisplay.cpp: NOMIRROR does not stop the mirror')
    for f in fails:
        print('  FAIL ' + f)
    print('pixel_runsh_test: %s' % ('FAIL' if fails else 'ok'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

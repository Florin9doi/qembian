#!/usr/bin/env python3
"""MSAA off only on the Pixel 3a (H-pixel-msaa), never in a profile.

Bug 2026-11-28: the night's speed-up turned OpenVG MSAA off in the 808's x2+ profiles (res15/res30 [gl.host] msaa = 0,
tools/res808/gen.py), so QEMU and the hosted phone on the PC lost anti-aliasing too. The owner wants MSAA in those;
only the Pixel's KMS mode drops it: the bundle's run.sh passes --msaa ${MSAA:-0} with --kms, after the profile's flags
(glserver takes the last --msaa)."""
import importlib.util, os, re, subprocess, sys
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import device as D


def main():
    fails = []
    for dev in ('nokia-808-rm807', 'nokia-808-res15', 'nokia-808-res30'):
        try:
            gl = D.GL_HOST_DEFAULTS_OF(D.load(dev))
        except Exception as e:      # a res build not generated on this checkout
            print('  skip %s: %s' % (dev, e))
            continue
        if gl.get('msaa', 4) != 4:
            fails.append('%s: profile msaa %r, want the model\'s 4' % (dev, gl.get('msaa')))
    for f in ('tools/res808/gen.py',):
        if re.search(r'msaa\s*=\s*\{?msaa|msaa=0', open(os.path.join(ROOT, f)).read()):
            fails.append('%s still writes an msaa value into the res profiles' % f)
    spec = importlib.util.spec_from_file_location('db', os.path.join(ROOT, 'tools/hosted/device-bundle.py'))
    db = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(db)
    sh = db.RUN_SH
    # 2026-11-28 (option 1, stock 808 at 3x on the Pixel): MSAA off only when the guest is shown 1:1 (glserver decides
    # from --screen and the panel), the profile's when scaled up; MSAA=N overrides both
    if '--screen @SCREEN@ --msaa-at-1x "${MSAA:-0}"' not in sh:
        fails.append('run.sh: --screen @SCREEN@ --msaa-at-1x "${MSAA:-0}" missing from the KMS options')
    if '${MSAA:+--msaa "$MSAA"}' not in sh:
        fails.append('run.sh: MSAA=N does not override the profile\'s --msaa')
    for env, want in (({}, ''), ({'MSAA': '4'}, '--msaa 4')):
        out = subprocess.run(['sh', '-c', 'echo ${MSAA:+--msaa "$MSAA"}'], env=dict(env, PATH=os.environ['PATH']),
                             capture_output=True, text=True).stdout.strip()
        if out != want:
            fails.append('MSAA override with %r: %r, want %r' % (env, out, want))
    src = open(os.path.join(ROOT, 'src/hosted/glserver/glserver.c')).read()
    if 'pl.scale == 1' not in src or '--msaa-at-1x' not in src:
        fails.append('glserver: --msaa-at-1x applied only at scale 1 not found')
    # @SCREEN@ is the profile's framebuffer size
    for dev, want in (('nokia-808-rm807', '360x640'), ('nokia-808-res30', '1080x1920')):
        qa = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'qemu-args'],
                            env=dict(os.environ, SYBORG_DEVICE=dev), capture_output=True, text=True).stdout.split()
        w = next((x.split('=', 1)[1] for x in qa if x.startswith('syborg-fb.width=')), '')
        h = next((x.split('=', 1)[1] for x in qa if x.startswith('syborg-fb.height=')), '')
        if '%sx%s' % (w, h) != want:
            fails.append('%s: screen %sx%s, want %s' % (dev, w, h, want))
    for f in fails:
        print('  FAIL ' + f)
    print('pixel_msaa_test: %s' % ('FAIL' if fails else 'ok'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

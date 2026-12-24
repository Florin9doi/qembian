#!/usr/bin/env python3
"""Nokia 7710 camera check: the viewfinder shows the board's test pattern, also when Camera is opened again.

Regression "camera_blank_after_desk" (2026-12-24): Desk key, then Camera again gave an empty viewfinder and greyed
buttons every time: the sensor took its registers in no time, the camera was ready before Camera's view was active and
the app released it (RM12_CAM_WAKE_NS in nokia9500_cam.c, H-rm12-camera). Also covers "camera_not_opened": the board
had no camera ("Unable to open Camera").

Boots a throw-away session on a COPY of a kept flash file (past the first-boot wizard; Desk with its first page). ~2 min.
  python3 tests/nokia7710-camera-check.py [--flash FILE] [--times 3] [--keep]
NGAGE_QEMU=another qemu-system-arm: check that build.
"""
import argparse, pathlib, shutil, subprocess, sys, tempfile, time

ROOT = pathlib.Path(__file__).resolve().parents[1]
NAME = 'agent-nokia7710cam'
# the colour bars of ngage_cam_pattern: yellow, cyan, green, magenta, red, blue; first bar's middle and the step, in
# photo mode (320x240 at 91,59) and in video mode (176x144 at 163,107): Camera remembers its last mode
COLOURS = ['RG', 'GB', 'G', 'RB', 'R', 'B']
MODES = {'photo': (150, 40), 'video': (196, 22)}


def sess(*a, timeout=60):
    return subprocess.run([sys.executable, str(ROOT / 'eka1/tools/ngage_sess.py'), '-s', NAME, *a],
                          capture_output=True, text=True, timeout=timeout).stdout


def viewfinder(png):
    """'photo' or 'video' if the picture shows the colour bars, else None."""
    from PIL import Image
    im = Image.open(png).convert('RGB')
    for mode, (x0, step) in MODES.items():
        px = [dict(zip('RGB', im.getpixel((x0 + i * step, 150)))) for i in range(len(COLOURS))]
        if all((p[c] > 128) == (c in on) for p, on in zip(px, COLOURS) for c in 'RGB'):
            return mode
    return None


class Qmp:
    def __init__(self):
        import json, socket
        self.json = json
        s = socket.socket(socket.AF_UNIX)
        s.connect(str(ROOT / 'build/ngage' / ('sess-' + NAME) / 'qmp'))
        self.f = s.makefile('rw')
        self.f.readline()
        self.cmd('qmp_capabilities')

    def cmd(self, name, **args):
        self.f.write(self.json.dumps({'execute': name, 'arguments': args}) + '\n')
        self.f.flush()
        while True:
            r = self.json.loads(self.f.readline())
            if 'return' in r:
                return r['return']
            if 'error' in r:
                raise RuntimeError(r['error'])

    def press(self, ev, secs=.2):
        for down in (True, False):
            ev['data']['down'] = down
            self.cmd('input-send-event', events=[ev])
            time.sleep(secs)

    def key(self, k):
        self.press({'type': 'key', 'data': {'key': {'type': 'qcode', 'data': k}}})

    def tap(self, x, y):
        self.cmd('input-send-event', events=[
            {'type': 'abs', 'data': {'axis': 'x', 'value': x * 32768 // 640}},
            {'type': 'abs', 'data': {'axis': 'y', 'value': y * 32768 // 320}}])
        self.press({'type': 'btn', 'data': {'button': 'left'}}, .6)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--flash', default=str(ROOT / 'build/ngage/phones/nokia7710.flash'))
    ap.add_argument('--times', type=int, default=3, help='how often Camera is opened again')
    ap.add_argument('--keep', action='store_true', help='leave the session running')
    a = ap.parse_args()
    if not pathlib.Path(a.flash).exists():
        sys.exit('no flash file %s (boot the phone once: eka1/tools/ngage_phone.py --model nokia7710)' % a.flash)
    fails = []
    with tempfile.TemporaryDirectory() as tmp:
        flash = pathlib.Path(tmp) / 'c.flash'
        shutil.copyfile(a.flash, flash)
        sess('--model', 'nokia7710', '--flash', str(flash), '--catch', 'fatal', 'start')
        try:
            for _ in range(80):
                time.sleep(1)
                if 'SYSTEMAMS' in sess('objects'):
                    break
            else:
                sys.exit('FAIL: the phone did not reach its Desk')
            time.sleep(4)
            q = Qmp()

            def look(what):
                png = str(pathlib.Path(tmp) / 'shot.png')
                for _ in range(8):                      # a loaded host is slower
                    time.sleep(1)
                    q.cmd('screendump', filename=png, format='png')
                    mode = viewfinder(png)
                    if mode:
                        print('ok  ', what, '(%s mode)' % mode)
                        return
                print('FAIL', what)
                fails.append(what)

            q.tap(465, 116)                             # select Camera on the Desk (third column, third row)
            time.sleep(.3)
            q.key('ret')
            look('first opening')
            for i in range(a.times):
                q.key('f2')                             # the Desk key
                time.sleep(2)
                q.key('ret')
                look('opened again, %d' % (i + 1))
            if '"frozen"' in sess('status'):
                fails.append('kernel fault')
                print('FAIL kernel fault')
        finally:
            if not a.keep:
                sess('stop')
    print('nokia7710-camera-check:', 'FAILED' if fails else 'ok')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

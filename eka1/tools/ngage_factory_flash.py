#!/usr/bin/env python3
"""Make a factory-state flash file for an EKA1 board: C: formatted, nothing else done (the phone as shipped).

  python3 eka1/tools/ngage_factory_flash.py [--model nokia6600] [--out build/ngage/phones/<model>-factory.flash]

Why (H-nos-firstboot, docs/hacks.md): with the phone's own NOS (nos=real) a factory-fresh flash cannot start: EStart
formats a blank C: only when the start-up reason is 105 ("format the user area"); the stand-in answers 105, the real
NOS finds no such record in its blank PMM (EStart prints "auxstart 100"), EStart falls back to a RAM C: and Starter
fails ("Phone start-up failed. Contact the retailer."). A real phone leaves the factory with C: formatted, so a nos=real
boot starts from a copy of this file. It is made by one stand-in first boot (which formats C:) up to the first screen
that asks for input, then a clean stop, which saves the flash.
"""
import argparse
import os
import pathlib
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
SESS = [sys.executable, str(ROOT / 'eka1/tools/ngage_sess.py')]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--model', default='nokia6600')
    ap.add_argument('--out', help='default: build/ngage/phones/<model>-factory.flash')
    ap.add_argument('--secs', type=int, default=300, help='longest first boot to wait for (default 300)')
    a = ap.parse_args()
    out = pathlib.Path(a.out or ROOT / 'build/ngage/phones' / ('%s-factory.flash' % a.model))
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_suffix('.making')
    tmp.unlink(missing_ok=True)
    name = 'factory-%s' % a.model
    subprocess.run(SESS + ['-s', name, '--model', a.model, '--flash', str(tmp), '--catch', 'fatal', 'start'],
                   check=True, capture_output=True)
    shot = ROOT / 'build/ngage' / ('sess-%s' % name) / 'factory.png'
    try:
        from PIL import Image
        t0 = time.time()
        while time.time() - t0 < a.secs:          # the first boot shows a blank screen while it formats C:
            time.sleep(20)
            subprocess.run(SESS + ['-s', name, 'shot', str(shot)], capture_output=True)
            if shot.exists() and len(set(Image.open(shot).convert('RGB').getdata())) > 3:
                time.sleep(10)
                break
        else:
            sys.exit('no first screen within %d s' % a.secs)
    finally:
        subprocess.run(SESS + ['-s', name, 'stop'], capture_output=True)
    for _ in range(50):
        if tmp.exists() and tmp.stat().st_size > 0:
            break
        time.sleep(0.2)
    os.replace(tmp, out)
    print('factory flash: %s (%d bytes)' % (out, out.stat().st_size))


if __name__ == '__main__':
    main()

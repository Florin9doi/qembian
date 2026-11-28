#!/usr/bin/env python3
"""The hosted kernel gets the phone's RAM from the profile. Regression for 2026-11-28: every hosted phone had a
hard-coded 128 MB (src/hosted/memmodel/linux/minit.cpp KHostedRamSize); the Nokia 808 (512 MB; profile ram_mb 548
as QEMU's -m) at 3x on the Pixel 3a ran out: FbsLargeChunk commits failed, alf painted with "scan error = -4", apps
were killed with -4, the UI took its low-memory paths. Checks: htest's nk_rom.args carry "ram_mb" = the profile's
board.ram_mb for the 808, its 3x overlay and the N95; the args parser reads the key; the memory model takes its
size from HostedRamBytes, not the constant; kn_efile sets it before the kernel boots (LxInit)."""
import os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools/hosted'))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
fails = 0


def check(cond, what):
    global fails
    fails += not cond
    print('  %s %s' % ('ok' if cond else 'FAIL', what))


def main():
    import htest, device
    for dev in ('nokia-808-rm807', 'nokia-808-res30', 'nokia-n95-8gb-rm320'):
        want = device.get(device.load(dev), 'board.ram_mb') if hasattr(device, 'get') else None
        if want is None:
            want = device.load(dev).get('board', {}).get('ram_mb')
        try:
            share, args = htest.rom_setup(dev)
        except Exception as e:          # no composed ROM here: the args cannot be made
            print('  skip %s (%s)' % (dev, e))
            continue
        if not args:
            print('  skip %s (no composed ROM)' % dev)
            continue
        got = re.search(r'^ram_mb (\d+)$', args, re.M)
        check(got and int(got.group(1)) == int(want), '%s: nk_rom.args ram_mb %s = profile %s' % (
            dev, got.group(1) if got else None, want))
    rl = open(os.path.join(ROOT, 'src/hosted/tests/romload.h')).read()
    check('"ram_mb"' in rl and 'iRamMb' in rl, 'romload.h parses ram_mb')
    mi = open(os.path.join(ROOT, 'src/hosted/memmodel/linux/minit.cpp')).read()
    check(re.search(r'ainfo = \{ HostedRamBytes,', mi) is not None, 'M::Init1 sizes RAM from HostedRamBytes')
    ke = open(os.path.join(ROOT, 'src/hosted/tests/kn_efile.cpp')).read()
    i, j = ke.find('HostedRamBytes = a.iRamMb'), ke.find('LxInit();')
    check(0 <= i < j, 'kn_efile sets HostedRamBytes before LxInit')
    print('hosted_ram_size_test: %s' % ('FAIL' if fails else 'ok'))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())

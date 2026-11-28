#!/usr/bin/env python3
"""Lay the N8's core flash file out as its OneNAND (logical byte addresses) for the n95-cmt probe machine.

  python3 tools/cmt/n8img.py [--fpsx FILE] [--device ID] [--out build/n8-cmt]

Every FIASCO block of the core .fpsx (partition records 0x27/0x28: the 1 KB record at its location; data
chunks 0x17 / 0x2E at theirs) is written at its flash location into OUT/onenand.img (gaps 0xff). Also
writes OUT/RAP3NAND.part (the loader's partition: record + code, as the boot stage before it leaves it in
SDRAM at 0x10010000) and OUT/partitions.txt. Docs: docs/research/n8-cmt-emulation.md.
"""
import argparse, glob, mmap, os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fiasco import blocks  # noqa: E402


def device_fpsx(device):
    """the core .fpsx of the device's firmware in the ROM store (tools/device.py paths: store)"""
    out = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'device.py'), 'paths'] + ([device] if device else []),
                         capture_output=True, text=True, check=True).stdout
    store = [l.split(None, 1)[1] for l in out.splitlines() if l.startswith('store ')][0].strip()
    core = sorted(glob.glob(os.path.join(store, '*core*.fpsx')))
    if not core:
        raise SystemExit(f'no core .fpsx in {store}')
    return core[0]


def layout(fpsx):
    """[(name, location, bytes)] for every block, in file order"""
    out, cur = [], None
    with open(fpsx, 'rb') as f:
        m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        for pos, tag, d, name, size, loc, q in blocks(m):
            if tag in (0x27, 0x28):
                cur = name
            out.append((name or cur or '_pre', loc, bytes(m[q:q + size])))
    return out


def build(fpsx):
    parts = layout(fpsx)
    end = max(loc + len(b) for _, loc, b in parts)
    img = bytearray(b'\xff') * end
    span = {}
    for name, loc, b in parts:
        img[loc:loc + len(b)] = b
        lo, hi = span.get(name, (loc, loc + len(b)))
        span[name] = (min(lo, loc), max(hi, loc + len(b)))
    return img, span


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--fpsx')
    ap.add_argument('--device', default=os.environ.get('SYBORG_DEVICE') or 'nokia-n8-rm596')
    ap.add_argument('--out', default=os.path.join(ROOT, 'build', 'n8-cmt'))
    a = ap.parse_args()
    fpsx = a.fpsx or device_fpsx(a.device)
    os.makedirs(a.out, exist_ok=True)
    img, span = build(fpsx)
    import bml                                # an empty BML format in the reservoir (tools/cmt/bml.py)
    img += b'\xff' * (bml.BLOCKS * bml.PPB * bml.PAGE - len(img))
    spare = bytearray(b'\xff') * (bml.BLOCKS * bml.PPB * bml.SPARE_PER_PAGE)
    bml.format_reservoir(img, spare)
    open(os.path.join(a.out, 'onenand.img'), 'wb').write(img)
    open(os.path.join(a.out, 'onenand.img.spare'), 'wb').write(spare)
    for part in ('ADA', 'RAP3NAND'):       # the boot stages, as one partition record + code each
        plo, phi = span[part]
        open(os.path.join(a.out, f'{part}.part'), 'wb').write(img[plo:phi])
    lo, hi = span['RAP3NAND']
    with open(os.path.join(a.out, 'partitions.txt'), 'w') as f:
        f.write(f'# {os.path.relpath(fpsx, ROOT)}\n')
        for n, (plo, phi) in sorted(span.items(), key=lambda x: x[1]):
            f.write(f'{plo:#010x} {phi:#010x} {n}\n')
    print(f'{os.path.relpath(fpsx, ROOT)} -> {a.out}/onenand.img ({len(img)} bytes), RAP3NAND.part '
          f'({hi - lo} bytes)')


if __name__ == '__main__':
    main()

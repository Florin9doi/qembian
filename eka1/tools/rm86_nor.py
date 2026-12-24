#!/usr/bin/env python3
"""The Nokia 5500's (RM-86) 96 MB NOR image from its flash files, for -M nokia5500 (run with python3 -I).

  rm86_nor.py OUT.img CORE.fpsx [VARIANT.fpsx ...]

One flash, one address space from 0 (docs/devices/nokia-5500-rm86/bring-up.md): each FIASCO partition record's payload (the
1 KB BB5 header) goes to the record's location, each chunk to its own; the first signed variant of a record wins (nor.py's rule).
Gaps stay erased (0xFF): SOS-USER (C:, 0x4000000..0x4800000) and PMM.
"""
import mmap, os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../tools'))
from fiasco import blocks  # noqa: E402
SIZE = 96 << 20


def build(paths):
    img, seen = bytearray(b'\xff') * SIZE, set()
    for path in paths:
        with open(path, 'rb') as f:
            m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
            for p, tag, d, name, size, loc, q in blocks(m):
                if tag in (0x27, 0x28):
                    if loc == 0xffffffff or loc in seen:
                        continue
                    seen.add(loc)
                if loc + size > SIZE:
                    raise SystemExit('%s: block at 0x%x outside the flash' % (path, loc))
                img[loc:loc + size] = m[q:q + size]
    return img


if __name__ == '__main__':
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    out = build(sys.argv[2:])
    open(sys.argv[1], 'wb').write(out)
    print('%s: %d MB' % (sys.argv[1], len(out) >> 20))

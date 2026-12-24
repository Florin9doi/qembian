#!/usr/bin/env python3
"""The Nokia E50's (RM-170) factory flash from its flash files, for -M nokiae50 (run with python3 -I).

  rm170_flash.py OUT.img CORE.C01 VARIANT.L14 UDA.U01

OUT.img: the 32 MB NOR, then the MuxOneNAND, page after page: 2048 bytes and 64 spare (docs/devices/nokia-e50-rm170/bring-up.md).
The flash files fill the ROFS (0) and ROFX (0x1300000) of partition 4. What the phone writes itself when it is flashed is made
here as medusii.pdd reads it (H-rm170-onenand; the same Samsung XSR tables as the E60's, rm227_nand.py): the two pool blocks at
the end with the partition table. C: (partition 8) stays blank and the driver formats it: its flash file is a bare FAT volume,
which the phone's flasher puts through the STL. A data chunk names its
device in byte 1 of its record: 0 = NOR, 3 = OneNAND [V: the ROFS, the variant's ROFX and the C: image are 3]. A partition
record's payload (the 1 KB BB5 header) goes to the record's location in the NOR; the first signed variant wins (rm86_nor.py).
Gaps stay erased (0xFF).
"""
import os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../tools'))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fiasco import blocks  # noqa: E402
from rm227_nand import pool, block_map, partitions, RO, RW_STL  # noqa: E402
NOR, ONENAND = 32 << 20, 128 << 20
BLOCK, SECTOR, USER = 0x20000, 512, 0x3600000
BLOCKS, RESERVED = ONENAND // BLOCK, 20 + 3     # the driver's chip table: 20 for bad blocks [V 0x640039c4]


def raw_onenand(main):
    """The XSR's tables, and the spare areas (a valid pool unit: byte 3 or 5 bit 0 clear [I which; both set])"""
    main[USER:] = b'\xff' * (ONENAND - USER)
    rsv, valid = BLOCKS - RESERVED, set()
    table = partitions([(4, RO, 0, USER // BLOCK), (8, RW_STL, USER // BLOCK, rsv - USER // BLOCK)])
    for blk, sig in ((BLOCKS - 1, b'LOCKPCHD'), (BLOCKS - 2, b'ULOCKPCH')):
        units = {0: pool(sig, blk), 4: block_map(), 6: block_map()}
        if sig == b'LOCKPCHD':
            units[2] = table
        for sec, d in units.items():
            for n in (sec, sec + 1):
                at = blk * BLOCK + n * SECTOR
                main[at:at + SECTOR] = d
                valid.add(at // SECTOR)
    out = bytearray()
    for p in range(ONENAND // 2048):
        out += main[p * 2048:p * 2048 + 2048]
        for n in range(p * 4, p * 4 + 4):
            out += b'\xff\xff\xff\xfe\xff\xfe' + b'\xff' * 10 if n in valid else b'\xff' * 16
    return out


def build(paths):
    nor, one, seen = bytearray(b'\xff') * NOR, bytearray(b'\xff') * ONENAND, set()
    for path in paths:
        with open(path, 'rb') as f:
            m = f.read()
        for p, tag, d, name, size, loc, q in blocks(m):
            if tag in (0x27, 0x28):
                if loc == 0xffffffff or loc in seen:
                    continue
                seen.add(loc)
                dst = nor
            elif tag == 0x17 and d[1] in (0, 3):
                dst = one if d[1] else nor
            else:
                raise SystemExit('%s: unknown block %02x for device %02x' % (path, tag, d[1]))
            if loc + size > len(dst):
                raise SystemExit('%s: block at 0x%x outside the flash' % (path, loc))
            dst[loc:loc + size] = m[q:q + size]
    return nor + raw_onenand(one)


if __name__ == '__main__':
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    out = build(sys.argv[2:])
    with open(sys.argv[1], 'wb') as f:
        f.write(out)
    print('%s: %d MB' % (sys.argv[1], len(out) >> 20))

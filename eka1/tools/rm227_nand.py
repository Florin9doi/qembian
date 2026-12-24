#!/usr/bin/env python3
"""Build the Nokia E61i's NAND image for -M nokiae61i (H-rm227-nand; docs/devices/nokia-e61i-rm227/bring-up.md).

mednand.pdd holds Samsung's XSR / UniStore II 1.2.1 (BML and STL). The chip the board models is a small-page 128 MB one
(98/78: 8192 blocks x 32 pages x (512 + 16) bytes); the file holds page after page, main then spare. Layout: the flash
files' own addresses for the ROFS and ROFX; the BML's data (written on the phone when it is flashed, not in the flash
files) as mednand reads it [V Ghidra]:
  sector 0x400            the TOC (32 records of 32 bytes): empty; only SOS-TOC and SOS-CRASH are looked up
  0x00B60000              partition 4: SOS+ROFS with its 0x400-byte header (0x809795A3: the driver then starts at +0x400)
  0x02860000              SOS+ROFX (= the ROFS's iMaxImageSize further on), with its header
  0x03D00000              partition 8: C:, blank; the driver formats it (STL_Format) when it cannot open it
  blocks 8029..8191       the reservoir: the pool control blocks LOCKPCHD (sector 2: the partition table) and ULOCKPCH, each
                          with one empty block map (logical = physical)
A valid unit of the BML is a pair of equal sectors with spare byte 3 bit 0 clear (0xF80CE554). ECC as rm1_nand.py.

  rm227_nand.py OUT.img --rofs-hdr F --rofs F --rofx-hdr F --rofx F
"""
import argparse, pathlib, struct, sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from rm1_nand import PAGE, OOB, PPB, RAW, BLOCK, ecc_pages, ecc_pack, ecc

BLOCKS, RESERVED = 8192, 0xa0 + 3
RSV = BLOCKS - RESERVED
ROFS_AT, ROFX_AT, USER_AT = 0x00b60000, 0x02860000, 0x03d00000
HDR = 0x400
SPARE_VALID = 3
BMS_SIG, RO, RW_STL = 0xfefe, 0x2, 0x1001           # attributes [I: XSR's names; mednand does not check them]


def pool(sig, blk):
    b = bytearray(b'\xff' * PAGE)
    struct.pack_into('<8sHHII', b, 0, sig, 1, blk, 0, 0)        # signature, age, the other pool block (itself)
    struct.pack_into('<I', b, 16, 0)
    return bytes(b)


def block_map():
    return struct.pack('<HH', BMS_SIG, 1) + b'\xff' * (PAGE - 4)


def partitions(parts):
    b = bytearray(b'\xff' * PAGE)
    struct.pack_into('<8sII', b, 0, b'XSRPARTI', 0x00010000, len(parts))
    for i, p in enumerate(parts):
        struct.pack_into('<IIII', b, 16 + 16 * i, *p)
    return bytes(b)


def build(rofs, rofx):
    """ROFS and ROFX: header + data as in the flash files"""
    import numpy as np
    if rofs[HDR:HDR + 4] != b'ROFS' or rofx[HDR:HDR + 4] != b'ROFx':
        raise ValueError('not a ROFS / ROFX with its 0x400-byte header')
    if struct.unpack_from('<I', rofs, HDR + 0x2c)[0] != ROFX_AT - ROFS_AT:
        raise ValueError('the ROFS iMaxImageSize does not match the ROFX address')
    if ROFS_AT + len(rofs) > ROFX_AT or ROFX_AT + len(rofx) > USER_AT:
        raise ValueError('ROFS or ROFX too large')
    main = np.full(BLOCKS * BLOCK, 0xff, dtype=np.uint8)
    valid = []
    for at, d in ((ROFS_AT, rofs), (ROFX_AT, rofx)):
        main[at:at + len(d)] = np.frombuffer(d, dtype=np.uint8)
    pi = partitions([(4, RO, ROFS_AT // BLOCK, (USER_AT - ROFS_AT) // BLOCK),
                     (8, RW_STL, USER_AT // BLOCK, RSV - USER_AT // BLOCK)])
    for blk, sig in ((BLOCKS - 1, b'LOCKPCHD'), (BLOCKS - 2, b'ULOCKPCH')):
        units = {0: pool(sig, blk), 4: block_map(), 6: block_map()}
        if sig == b'LOCKPCHD':
            units[2] = pi
        for sec, d in units.items():
            for k in (0, 1):
                pg = blk * PPB + sec + k
                main[pg * PAGE:(pg + 1) * PAGE] = np.frombuffer(d, dtype=np.uint8)
                valid.append(pg)
    m = main.reshape(-1, PAGE)
    used = np.nonzero((m != 0xff).any(axis=1))[0]
    out = np.full((BLOCKS * PPB, RAW), 0xff, dtype=np.uint8)
    out[:, :PAGE] = m
    r = ecc_pages(m[used].tobytes())
    sp = np.full((len(used), OOB), 0xff, dtype=np.uint8)
    sp[:, 6] = r & 0xff
    sp[:, 7] = (r >> 16) & 0xff
    sp[:, 8] = ((r >> 8) & 0x0f) | ((r >> 20) & 0xf0)
    sp[:, 9:11] = np.frombuffer(ecc_pack(ecc(b'\xff' * 3))[:2], dtype=np.uint8)
    out[used, PAGE:] = sp
    out[valid, PAGE + SPARE_VALID] = 0xfe
    return out.tobytes()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('out')
    for n in ('rofs-hdr', 'rofs', 'rofx-hdr', 'rofx'):
        ap.add_argument('--' + n, required=True, type=pathlib.Path)
    a = ap.parse_args()
    img = build(a.rofs_hdr.read_bytes() + a.rofs.read_bytes(), a.rofx_hdr.read_bytes() + a.rofx.read_bytes())
    pathlib.Path(a.out).write_bytes(img)
    print('%s: %d bytes' % (a.out, len(img)))


if __name__ == '__main__':
    try:
        main()
    except ValueError as e:
        sys.exit('rm227_nand: %s' % e)

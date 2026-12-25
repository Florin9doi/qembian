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
The E60 has a large-page chip (EC/A1: 1024 blocks x 64 pages x (2048 + 64)) with the same tables on its last blocks;
the E61 and E70 too. The E65, N71, N73, N75, N77, N80, N91 and N92 have the small-page one. LAYOUT holds each phone's addresses.
A valid unit of the BML is a pair of equal sectors with spare byte 3 (E60: 5) bit 0 clear (0xF80CE554). ECC as rm1_nand.py.

  rm227_nand.py OUT.img --rofs-hdr F --rofs F --rofx-hdr F --rofx F
  rm227_nand.py OUT.img --phone e60 --rofs F --rofx F      (rofs: SOS*CORE's data from flash address 0xB80000 on;
                                                          the other phones: bb5_s60v3_core.py)
"""
import argparse, pathlib, struct, sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from rm1_nand import PAGE, OOB, ecc_pages, ecc_pack, ecc

# ROFS, ROFX, C: ; the E60's ROFS is the tail of its SOS*CORE part and its ROFX is a bare variant file: no headers
LAYOUT = {
    'n80': (0x012a0000, 0x03920000, 0x04800000), 'n92': (0x012a0000, 0x03920000, 0x04800000),
    'n73': (0x012a0000, 0x03920000, 0x04a00000), 'n71': (0x00a70000, 0x02270000, 0x03000000),
    'n91': (0x00b80000, 0x01f90000, 0x03000000), 'e70': (0x00b80000, 0x02180000, 0x03d00000),
    'e61': (0x00b80000, 0x02180000, 0x03d00000), 'e65': (0x00b60000, 0x02860000, 0x03d00000),
    'n75': (0x010a0000, 0x030a0000, 0x04900000),        # C: [I: the N73's, 2022 FAT sectors larger]
    'n77': (0x01120000, 0x03e20000, 0x04d00000),        # C: [I: the end of the largest variant, rounded up]
    'e61i': (0x00b60000, 0x02860000, 0x03d00000), 'e60': (0x00b80000, 0x02180000, 0x03d00000)}
# blocks, 512-byte sectors a block and a page, reservoir blocks; in each sector's 16 spare bytes: the valid byte, the main
# ECC, the first of the three bytes with their own ECC and that ECC [V mednand.pdd's chip tables and its LLD]
SMALL = dict(blocks=8192, spb=32, spp=1, reserved=0xa0 + 3, valid=3, ecc=6, ecc2=9)
LARGE = dict(blocks=1024, spb=256, spp=4, reserved=0x14 + 3, valid=5, ecc=8, ecc2=11)
CHIP = {p: LARGE if p in ('e60', 'e61', 'e70') else SMALL for p in LAYOUT}
HDR = 0x400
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


def build(rofs, rofx, hdr=HDR, layout=LAYOUT['e61i'], chip=SMALL):
    """ROFS and ROFX: header (HDR bytes, or none) + data as in the flash files"""
    ROFS_AT, ROFX_AT, USER_AT = layout
    BLOCKS, PPB, RSV = chip['blocks'], chip['spb'], chip['blocks'] - chip['reserved']
    BLOCK = PPB * PAGE
    import numpy as np
    if rofs[hdr:hdr + 4] != b'ROFS' or rofx[hdr:hdr + 4] != b'ROFx':
        raise ValueError('not a ROFS / ROFX with a %#x-byte header' % hdr)
    if struct.unpack_from('<I', rofs, hdr + 0x2c)[0] != ROFX_AT - ROFS_AT:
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
    r = ecc_pages(m[used].tobytes())
    sp = np.full((len(used), OOB), 0xff, dtype=np.uint8)
    e = chip['ecc']
    sp[:, e] = r & 0xff
    sp[:, e + 1] = (r >> 16) & 0xff
    sp[:, e + 2] = ((r >> 8) & 0x0f) | ((r >> 20) & 0xf0)
    sp[:, chip['ecc2']:chip['ecc2'] + 2] = np.frombuffer(ecc_pack(ecc(b'\xff' * 3))[:2], dtype=np.uint8)
    spare = np.full((BLOCKS * PPB, OOB), 0xff, dtype=np.uint8)
    spare[used] = sp
    spare[valid, chip['valid']] = 0xfe
    n = chip['spp']                         # a page: its sectors, then their spares
    return np.concatenate((m.reshape(-1, n * PAGE), spare.reshape(-1, n * OOB)), axis=1).tobytes()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('out')
    ap.add_argument('--phone', choices=LAYOUT, default='e61i')
    for n in ('rofs', 'rofx', 'rofs-hdr', 'rofx-hdr'):
        ap.add_argument('--' + n, required=n[-4:] != '-hdr', type=pathlib.Path)
    a = ap.parse_args()
    if (a.rofs_hdr is None) != (a.rofx_hdr is None):
        ap.error('--rofs-hdr and --rofx-hdr go together')
    img = build(*((h.read_bytes() if h else b'') + d.read_bytes() for h, d in ((a.rofs_hdr, a.rofs), (a.rofx_hdr, a.rofx))),
                hdr=HDR if a.rofs_hdr else 0, layout=LAYOUT[a.phone], chip=CHIP[a.phone])
    pathlib.Path(a.out).write_bytes(img)
    print('%s: %d bytes' % (a.out, len(img)))


if __name__ == '__main__':
    try:
        main()
    except ValueError as e:
        sys.exit('rm227_nand: %s' % e)

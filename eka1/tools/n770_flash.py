#!/usr/bin/env python3
"""Nokia 770 (SU-18) flash file (FIASCO, SU-18_*_PR_*_ARM.bin) -> the board's inputs.

  n770_flash.py FIASCO.bin OUT_DIR

OUT_DIR gets:
  nand.img     the 128 MB large-page NAND with its spare areas (1024 blocks x 64 pages x (2048 + 64) bytes), laid out
               as NoLo (the Nokia loader) does when it flashes the same file [V secondary.bin]:
                 0x0000000  X-Loader          ECC in spare 1..12 (the boot ROM's layout)
                 0x0004000  NoLo, 2nd stage   same
                 0x0020000  config, 3 blocks  the factory's records, which no flash file has: see CAL
                 0x0080000  kernel            "NOLO img" page, then the zImage; ECC in spare 40..51
                 0x0280000  initfs (JFFS2)    ECC in spare 40..51, cleanmarkers in the first page of each block
                 0x0480000  rootfs (JFFS2)    same

FIASCO: 0xB4, big-endian header length, then blocks: 54 <n> 2E 19 01 01 00, hash16, name[12], BE32 length, BE32
address, n - 1 sub-records {type, length, data}, a checksum byte, the data [V].

Untrusted input: run with python3 -I.
"""
import argparse
import pathlib
import struct
import sys
import zlib

import numpy as np

PAGE, OOB, PPB, BLOCKS = 2048, 64, 64, 1024
BLOCK = PAGE * PPB
RAW = PAGE + OOB
PARTS = {'xloader': (0x0, 0x4000), 'secondary': (0x4000, 0x1C000), 'kernel': (0x80000, 0x200000),
         'initfs': (0x280000, 0x200000), 'rootfs': (0x480000, BLOCKS * BLOCK - 0x480000)}
CONFIG = 0x20000
# The config area ("CAL"): three erase blocks, {area, its spare, user records}. Each starts with 'ConF' records
# {magic, u8 2, u8 version, u16 flags (bit 0: user area), name[16], u32 length, u32 CRC of the data, u32 CRC of the
# header's first 32 bytes}, 4-byte aligned; CRC-32 from 0 without the final inversion [V dsme cal.c, NoLo]. A 770 has
# its tuning there. bme (the battery daemon) crashes without its record, and dsme then resets the device; this is the
# empty one that bme itself would write [V bme FUN_0001848c].
CAL = {'bme': b'BME-PMM-BLOCK01'.ljust(0x600, b'\0')}
CLEANMARKER = bytes.fromhex('8519032008000000')


def fiasco(d):
    if d[:1] != b'\xb4':
        sys.exit('not a FIASCO file (no 0xB4)')
    p, out = 5 + struct.unpack_from('>I', d, 1)[0], {}
    while p + 29 < len(d) and d[p] == 0x54:
        n, name = d[p + 1], d[p + 9:p + 21].rstrip(b'\0').decode('ascii', 'replace')
        size = struct.unpack_from('>I', d, p + 21)[0]
        q = p + 29
        for _ in range(n - 1):
            q += 2 + d[q + 1]
        q += 1
        if q + size > len(d):
            sys.exit(f'{name}: block runs past the end of the file')
        out[name] = d[q:q + size]
        p = q + size
    return out


def ecc(pages):
    """The OMAP NAND controller's ECC (not inverted), packed as both loaders and the kernel store it: N x 12 bytes."""
    col = np.array([0] * 256, dtype=np.uint16)
    par = np.array([bin(b).count('1') & 1 for b in range(256)], dtype=np.uint16)
    for b in range(256):
        for bit in range(8):
            if b >> bit & 1:
                col[b] ^= bit
    s = pages.reshape(-1, 512)
    idx = (np.arange(512, dtype=np.uint16) << 3)
    lo = np.bitwise_xor.reduce(col[s] ^ par[s] * idx, axis=1)
    hi = lo ^ (np.bitwise_xor.reduce(par[s], axis=1) * 0xfff)
    out = np.stack([lo & 0xff, hi & 0xff, (lo >> 8 & 0xf) | (hi >> 4 & 0xf0)], axis=1).astype(np.uint8)
    return out.reshape(-1, 12)


def put(nand, at, data, ecc_at, limit, jffs2=False):
    if len(data) > limit:
        sys.exit(f'{len(data):#x} bytes at {at:#x}: only {limit:#x} there')
    data = data + b'\xff' * (-len(data) % PAGE)
    a = np.frombuffer(data, dtype=np.uint8).reshape(-1, PAGE)
    first = at // PAGE
    n = len(a)
    nand[first:first + n, :PAGE] = a
    used = ~(a == 0xff).all(axis=1)                 # an all-FF page stays erased
    e = ecc(a)
    rows = np.arange(first, first + n)[used]
    nand[rows, PAGE + ecc_at:PAGE + ecc_at + 12] = e[used]
    if jffs2:
        marks = np.arange(first, (at + limit) // PAGE, PPB)
        nand[marks, PAGE + 2:PAGE + 10] = np.frombuffer(CLEANMARKER, dtype=np.uint8)


def cal_records(records, flags=0):
    def crc(b):
        return zlib.crc32(b, 0xffffffff) ^ 0xffffffff
    out = b''
    for name, data in records.items():
        h = struct.pack('<IBBH16sII', 0x466e6f43, 2, 0, flags, name.encode(), len(data), crc(data))
        out += (h + struct.pack('<I', crc(h)) + data).ljust(len(data) + 0x27 & ~3, b'\xff')
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('fiasco', type=pathlib.Path)
    ap.add_argument('out', type=pathlib.Path)
    ap.add_argument('--rd', metavar='FLAGS', help='R&D mode flags as a flasher sets them, for debugging: '
                    'master,serial-console,no-lifeguard-reset,no-omap-wd,no-retu-wd')
    a = ap.parse_args()
    f = fiasco(a.fiasco.read_bytes())
    missing = [n for n in PARTS if n not in f]
    if missing:
        sys.exit('not in the file: ' + ', '.join(missing))
    a.out.mkdir(parents=True, exist_ok=True)
    nand = np.full((BLOCKS * PPB, RAW), 0xff, dtype=np.uint8)
    kernel = (b'NOLO img' + struct.pack('<I', len(f['kernel']))).ljust(PAGE, b'\0') + f['kernel']
    for name, (at, limit) in PARTS.items():
        jffs2 = name in ('initfs', 'rootfs')
        put(nand, at, kernel if name == 'kernel' else f[name], 1 if name in ('xloader', 'secondary') else 40,
            limit, jffs2)
        print(f'{name:10} {at:#09x} {len(f[name]):#x} bytes')
    put(nand, CONFIG, cal_records(CAL), 40, BLOCK)
    if a.rd:
        put(nand, CONFIG + 2 * BLOCK, cal_records({'r&d_mode': a.rd.encode() + b'\0'}, 1), 40, BLOCK)
    (a.out / 'nand.img').write_bytes(nand.tobytes())
    print(a.out / 'nand.img', nand.size)


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""The Nokia N91's hard disk image: one FAT32 volume over the whole disk, without a partition table, which is how the
phone's MEDHDD.PDD presents it (docs/devices/nokia-n91-rm43/bring-up.md).

  python3 eka1/tools/n91_hdd.py OUT.hdd [--sectors N]

The file is sparse: 8 GB for the phone, about 100 KB on the PC until something is stored. The launchers make one next to
the phone's flash file (PHONE.flash -> PHONE.hdd) when there is none. To look at it: mdir -i PHONE.hdd ::/
"""
import argparse
import os
import struct

SECTORS = 15625000          # 8 GB, as sold
RESERVED = 32
PER_CLUSTER = 64            # 32 KB clusters
LABEL = b'NOKIA N91  '


def layout(sectors):
    """(sectors of one FAT, clusters)"""
    fat = 1
    while True:
        clusters = (sectors - RESERVED - 2 * fat) // PER_CLUSTER
        need = ((clusters + 2) * 4 + 511) // 512
        if need <= fat:
            return fat, clusters
        fat = need


def make(path, sectors=SECTORS):
    fat, clusters = layout(sectors)
    if clusters < 65525:
        raise ValueError('%d sectors: too small for FAT32' % sectors)
    boot = bytearray(512)
    boot[0:11] = b'\xeb\x58\x90MSWIN4.1'
    struct.pack_into('<HBHBHHBHHHII', boot, 11, 512, PER_CLUSTER, RESERVED, 2, 0, 0, 0xf8, 0, 63, 255, 0, sectors)
    struct.pack_into('<IHHIHH', boot, 36, fat, 0, 0, 2, 1, 6)
    struct.pack_into('<BBBI11s8s', boot, 64, 0x80, 0, 0x29, 0x4e393147, LABEL, b'FAT32   ')
    boot[510:] = b'\x55\xaa'
    info = bytearray(512)
    struct.pack_into('<I', info, 0, 0x41615252)
    struct.pack_into('<III', info, 484, 0x61417272, clusters - 1, 3)
    info[508:] = b'\x00\x00\x55\xaa'
    tmp = path + '.new'
    with open(tmp, 'wb') as f:
        f.truncate(sectors * 512)
        for copy in (0, 6):
            f.seek(copy * 512)
            f.write(boot + info)
        for n in (0, 1):
            f.seek((RESERVED + n * fat) * 512)
            f.write(struct.pack('<III', 0x0ffffff8, 0x0fffffff, 0x0fffffff))
        f.seek((RESERVED + 2 * fat) * 512)
        f.write(LABEL + b'\x08' + bytes(20))
    os.replace(tmp, path)


def beside(flash):
    """the disk that belongs to a phone's flash file, made if there is none"""
    path = os.path.splitext(flash)[0] + '.hdd'
    if not os.path.exists(path):
        make(path)
    return path


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('out')
    ap.add_argument('--sectors', type=int, default=SECTORS)
    a = ap.parse_args()
    if os.path.exists(a.out):
        raise SystemExit('%s exists' % a.out)
    make(a.out, a.sectors)

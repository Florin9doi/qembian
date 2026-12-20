#!/usr/bin/env python3
"""Nokia N800 (RX-34) and N810 (RX-44) flash file (FIASCO, RX-34_* / RX-44_*_ARM.bin) -> the board's input.

  n800_flash.py FIASCO.bin OUT_DIR

OUT_DIR gets nand.img: the 256 MB OneNAND with its spare areas (2048 blocks x 64 pages x (2048 + 64) bytes), laid out
as NoLo (the Nokia loader) has it [V secondary.bin, xloader.bin]:
  0x0000000  X-Loader          {size, load address}, then the code
  0x0004000  NoLo, 2nd stage
  0x0020000  config, 3 blocks  the factory's records, which no flash file has: see CAL
  0x0080000  kernel            "NOLO img" page, then the zImage
  then       initfs, rootfs    (JFFS2), sizes from the flash file's partition list (2008) or NoLo's default (2006, 2007)

The flash file holds boot loaders for several hardware revisions of one device. --hw is the one we are: an N800 is a
1301, an N810 a 0802, which every version of their software has.
FIASCO, CAL record and "NOLO img" formats: n770_flash.py. The OneNAND computes its ECC itself; the image has none.

Untrusted input: run with python3 -I.
"""
import argparse
import pathlib
import struct
import sys

import numpy as np

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from n770_flash import CAL, cal_records  # noqa: E402

PAGE, OOB, PPB, BLOCKS = 2048, 64, 64, 2048
BLOCK = PAGE * PPB
CONFIG, KERNEL = 0x20000, 0x80000
NAMES = {3: 'kernel', 4: 'initfs', 5: 'rootfs'}
SIZES = {3: 0x200000, 4: 0x200000, 5: 0}        # NoLo's default partitions; 0 = the rest of the flash
# JFFS2's cleanmarker in the spare bytes the kernel's OneNAND layout leaves free: 2..4, 14..15, 18..20
CLEANMARKER = bytes.fromhex('8519032008000000')
MARKER_AT = [2, 3, 4, 14, 15, 18, 19, 20]


HW = {'RX-34': '1301', 'RX-44': '0802'}


def fiasco(d, hw=None):
    """name -> data, the boot loaders of hardware revision hw (default: HW); the partition sizes the kernel block lists;
    the device and its hardware revision"""
    if d[:1] != b'\xb4':
        sys.exit('not a FIASCO file (no 0xB4)')
    p, out, sizes, device = 5 + struct.unpack_from('>I', d, 1)[0], {}, dict(SIZES), None
    while p + 29 < len(d) and d[p] == 0x54:
        n, name = d[p + 1], d[p + 9:p + 21].rstrip(b'\0').decode('ascii', 'replace')
        size = struct.unpack_from('>I', d, p + 21)[0]
        q, wanted = p + 29, True
        for _ in range(n - 1):
            kind, sub = d[q], d[q + 2:q + 2 + d[q + 1]]
            if kind == 50:                      # device[16], hardware revisions[8]
                revs = [sub[i:i + 8].rstrip(b'\0').decode('ascii', 'replace') for i in range(16, len(sub), 8)]
                device = sub[:16].rstrip(b'\0').decode('ascii', 'replace')
                if device not in HW:
                    sys.exit(f'a flash file for {device}: this tool knows ' + ', '.join(HW))
                hw = hw or HW[device]
                wanted = hw in revs
            elif kind == 47:                    # partitions: a 14-byte header, count, {id, flags, BE32 size}
                sizes.update((sub[i], struct.unpack_from('>I', sub, i + 2)[0])
                             for i in range(15, 15 + 6 * sub[14], 6))
            q += 2 + d[q + 1]
        q += 1
        if q + size > len(d):
            sys.exit(f'{name}: block runs past the end of the file')
        if wanted:
            out[name] = d[q:q + size]
        p = q + size
    return out, sizes, device, hw


def put(nand, at, data, limit, jffs2=False):
    if len(data) > limit:
        sys.exit(f'{len(data):#x} bytes at {at:#x}: only {limit:#x} there')
    a = np.frombuffer(data + b'\xff' * (-len(data) % PAGE), dtype=np.uint8).reshape(-1, PAGE)
    first = at // PAGE
    nand[first:first + len(a), :PAGE] = a
    if jffs2:
        marks = np.arange(first, (at + limit) // PAGE, PPB)
        nand[np.ix_(marks, [PAGE + i for i in MARKER_AT])] = np.frombuffer(CLEANMARKER, dtype=np.uint8)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('fiasco', type=pathlib.Path)
    ap.add_argument('out', type=pathlib.Path)
    ap.add_argument('--hw', help='hardware revision, for the choice of boot loaders (default: N800 1301, N810 0802)')
    ap.add_argument('--rd', metavar='FLAGS', help='R&D mode flags as a flasher sets them, for debugging: '
                    'master,serial-console,no-lifeguard-reset,no-omap-wd,no-retu-wd')
    a = ap.parse_args()
    f, sizes, device, hw = fiasco(a.fiasco.read_bytes(), a.hw)
    missing = [n for n in ('xloader', 'secondary', *NAMES.values()) if n not in f]
    if missing:
        sys.exit(f'not in the file (for hardware {hw}): ' + ', '.join(missing))
    print(f'{device} hardware {hw}')
    a.out.mkdir(parents=True, exist_ok=True)
    nand = np.full((BLOCKS * PPB, PAGE + OOB), 0xff, dtype=np.uint8)
    put(nand, 0, f['xloader'], 0x4000)
    put(nand, 0x4000, f['secondary'], CONFIG - 0x4000)
    f['kernel'] = (b'NOLO img' + struct.pack('<I', len(f['kernel']))).ljust(PAGE, b'\0') + f['kernel']
    # NoLo's partition table, the CAL record "part_table": {id, u32 first page, u32 bytes} [V secondary.bin]
    parts = [(0, 0, 0x4000), (1, 0x4000, CONFIG - 0x4000), (2, CONFIG, KERNEL - CONFIG)]
    at = KERNEL
    for i, name in NAMES.items():
        size = sizes[i] or BLOCKS * BLOCK - at
        put(nand, at, f[name], size, jffs2=i != 3)
        print(f'{name:8} {at:#09x} {len(f[name]):#x} of {size:#x} bytes')
        parts.append((i, at, size))
        at += size
    table = b'NOLOpart\0\1\1\3' + b''.join(struct.pack('<B3xII', i, p // PAGE, s) for i, p, s in parts)
    put(nand, CONFIG, cal_records({**CAL, 'part_table': table}), BLOCK)
    if a.rd:
        put(nand, CONFIG + 2 * BLOCK, cal_records({'r&d_mode': a.rd.encode() + b'\0'}, 1), BLOCK)
    (a.out / 'nand.img').write_bytes(nand.tobytes())
    print(a.out / 'nand.img', nand.size)


if __name__ == '__main__':
    main()

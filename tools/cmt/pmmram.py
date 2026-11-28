#!/usr/bin/env python3
"""The RAPUYAMA modem's PMM drive (ISASW's pmm_file2 on the SBIF RAM drive, hw_conf record 0x1a; on the phone the
loader's PMM Loader copies NAND partition 10 there): list its records, set one in place.

  tools/cmt/pmmram.py IMG list [GROUP]
  tools/cmt/pmmram.py IMG set GROUP INDEX HEX       (same length as the record ISASW made)
  tools/cmt/pmmram.py IMG time                      (the stand-in modem time records, below)

Directory [V: a drive ISASW formatted itself, the N8's and the 808's]: 16-byte entries from offset 0x10 of the
drive: u16 group, u16 index, u16 size, u8, u8 kind; kind 0xd1 = data inline at +8 (up to 8 bytes), kinds 0x11 /
0x21 / 0x41 = +8 ffffff01, +0xc u32 the data's offset in the drive. The parse only takes entries of that shape (the
directory also has other entry forms and data sectors), so `set` refuses a record it does not find.
Docs: docs/research/n8-cmt-emulation.md 5g; docs/hacks.md H-cmt-n8-time.
"""
import struct
import sys

DIR_SPAN = 0x1000           # the directory sectors ISASW writes at the start of the drive [V: 0x000..0x2a0 used]

# Time appl (hal_rtc_if.c / time_*.c), PMM group 8 [V: 808 ISASW FUN_c622d86e, its group table 0xc65a92e8]:
# index 1 and 2 = the stored time {u32 base, u32 elapsed, u32 0x0064003f (zone 0x3f / DST 100 = not set), u32 type},
# kept only when both are equal and the type is 3, 4 or 5 (FUN_c622e026: else "invalid", ISI 19 0B sub-block 04 = 2);
# index 8 = {u32 RTC fingerprint 0x1a5e0, u32 power chip reg 6 low byte}, ISASW writes it itself. The values are the
# N95's stand-in (n95-cmt.map "Modem time kept"): base 0x6b021aa0, elapsed 0, type 3.
TIME_GROUP = 8
TIME_RECORD = struct.pack('<IIII', 0x6b021aa0, 0, 0x0064003f, 3)


def records(img):
    """[(entry offset, group, index, size, kind, data offset)]"""
    out = []
    for o in range(0x10, min(DIR_SPAN, len(img)) - 15, 0x10):
        g, i, size, _, kind = struct.unpack_from('<HHHBB', img, o)
        if kind == 0xd1 and 0 < size <= 8:
            out.append((o, g, i, size, kind, o + 8))
        elif kind in (0x11, 0x21, 0x41) and img[o + 8:o + 12] == b'\xff\xff\xff\x01':
            off, = struct.unpack_from('<I', img, o + 12)
            if off + size <= len(img):
                out.append((o, g, i, size, kind, off))
    return out


def find(img, group, index):
    for r in records(img):
        if r[1] == group and r[2] == index:
            return r
    return None


def set_record(img, group, index, data):
    r = find(img, group, index)
    if r is None:
        raise SystemExit(f'PMM record {group:#x}/{index} not in the directory')
    if r[3] != len(data):
        raise SystemExit(f'PMM record {group:#x}/{index} is {r[3]} bytes, not {len(data)}')
    img[r[5]:r[5] + len(data)] = data


def set_time(img):
    """the stand-in stored modem time (TIME_RECORD in group 8 index 1 and 2)"""
    for index in (1, 2):
        set_record(img, TIME_GROUP, index, TIME_RECORD)


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    path, cmd = sys.argv[1], sys.argv[2]
    img = bytearray(open(path, 'rb').read())
    if cmd == 'list':
        want = int(sys.argv[3], 0) if len(sys.argv) > 3 else None
        for o, g, i, size, kind, off in records(img):
            if want is None or g == want:
                print(f'{o:#06x} group {g:#06x} index {i:3d} size {size:4d} kind {kind:#04x} '
                      f'data {off:#08x}: {bytes(img[off:off + min(size, 16)]).hex()}')
        return
    if cmd == 'set' and len(sys.argv) == 6:
        set_record(img, int(sys.argv[3], 0), int(sys.argv[4], 0), bytes.fromhex(sys.argv[5]))
    elif cmd == 'time':
        set_time(img)
    else:
        raise SystemExit(__doc__)
    open(path, 'wb').write(img)


if __name__ == '__main__':
    main()

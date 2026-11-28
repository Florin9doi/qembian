#!/usr/bin/env python3
"""An empty Samsung XSR BML format (reservoir) for the N8's OneNAND image (tools/cmt/n8img.py).

The flash files carry only logical partition data; the BML metadata is written on the phone when it is
flashed. RAP3NAND's BML open (FUN_1001d226) wants, in the reservoir at the end of the chip
(docs/research/n8-cmt-emulation.md, "BML"):
  - an unlocked pool control block (page 0: "ULOCKPCH", u16 +8 age, u16 +10 its alternate block, u32 +0xc and
    +0x10 zero) found scanning up from reservoir start + 2 (FUN_1001cdac), and a locked one ("LOCKPCHD")
    scanning down from the last block; one of pages 14 / 10 / 6 of the block must be a valid page as well
    (FUN_1001cc76);
  (all offsets in 512-byte sectors from the block start: the BML's unit, device record +0x22 = 256 per block)
  - in each, block-map slots of 4 sectors from sector 4: sectors +0 and +2 valid, u16 [0] a signature (0xfcfe,
    0xfdfe, 0xfefe, 0xfafe), u16 [1] the age, then (bad block, reservoir index) u16 pairs ending with
    0xffff 0xffff; the next slot erased (FUN_1001cf1c);
  - the locked pool's sector 2: the 512-byte partition information (FUN_1001d144);
  - every "valid" unit: two identical 512-byte sectors, spare bytes OFF + 3 and OFF + 0x13 = 0xfe, bytes 6 and
    0x16 nonzero (FUN_1001cb94; OFF = device record byte +0x2e = 2).
Geometry [V: the device record at 0x10007dbc]: +0x1c 4096 blocks, +0x1e 86 reservoir blocks, +0x22 256 sectors
per block, +0x24 64 pages, +0x28 reservoir start 4010, +0x2e spare offset 2.
"""
import struct

PAGE, PPB, SPARE_PER_PAGE = 2048, 64, 64
SECTORS_PER_BLOCK = PPB * PAGE // 512
BLOCKS = 4096
RSV_START = 4010
ULOCK_BLOCK = RSV_START + 2           # the first block the upward scan looks at
LOCK_BLOCK = BLOCKS - 1                # the first block the downward scan looks at
BMS_SIG = 0xfefe
SPARE_OFF = 2                          # device record byte +0x2e [V: gdb, 0x10007dbc + 0x2e]


def _valid_unit(main, spare, sector, sector512):
    """write a 'valid' metadata unit at SECTOR (chip-wide 512-byte sector index): the sector twice (sectors
    SECTOR and SECTOR + 1), spare markers in both sectors' 16-byte spare"""
    assert len(sector512) == 512
    o = sector * 512
    main[o:o + 1024] = sector512 + sector512
    s = sector * 16
    sp = bytearray(b'\xff' * 32)
    sp[SPARE_OFF + 3] = 0xfe; sp[SPARE_OFF + 0x13] = 0xfe     # unit type markers (first / second sector's spare)
    sp[6] = 0x01; sp[0x16] = 0x01          # nonzero [I: what they hold on a real phone]
    spare[s:s + 32] = sp


def _pch(sig, age, alt):
    b = bytearray(b'\xff' * 512)
    b[0:8] = sig
    struct.pack_into('<HHII', b, 8, age, alt, 0, 0)
    struct.pack_into('<I', b, 0x10, 0)
    return bytes(b)


def _bms(age):
    b = bytearray(b'\xff' * 512)
    struct.pack_into('<HH', b, 0, BMS_SIG, age)
    struct.pack_into('<HH', b, 4, 0xffff, 0xffff)     # no bad blocks mapped
    return bytes(b)


def partition_info(parts):
    """XSR partition information [I: the XSRPARTI layout: 8-byte signature, u32 version, u32 count, then
    16-byte entries {id, attr, first block, blocks}]"""
    b = bytearray(b'\xff' * 512)
    b[0:8] = b'XSRPARTI'
    struct.pack_into('<II', b, 8, 0x00010000, len(parts))
    for i, (pid, attr, first, n) in enumerate(parts):
        struct.pack_into('<IIII', b, 16 + 16 * i, pid, attr, first, n)
    return bytes(b)


def format_reservoir(main, spare, parts=((0, 0, 0, RSV_START),)):
    """write the pools into main (bytearray, the whole chip) and spare (bytearray, 64 B per page)"""
    for blk, sig in ((ULOCK_BLOCK, b'ULOCKPCH'), (LOCK_BLOCK, b'LOCKPCHD')):
        main[blk * PPB * PAGE:(blk + 1) * PPB * PAGE] = b'\xff' * (PPB * PAGE)
        spare[blk * PPB * SPARE_PER_PAGE:(blk + 1) * PPB * SPARE_PER_PAGE] = b'\xff' * (PPB * SPARE_PER_PAGE)
        first = blk * SECTORS_PER_BLOCK                 # BML addresses in 512-byte sectors (device +0x22 = 256)
        _valid_unit(main, spare, first + 0, _pch(sig, 1, blk))
        if sig == b'LOCKPCHD':
            _valid_unit(main, spare, first + 2, partition_info(parts))
        _valid_unit(main, spare, first + 4, _bms(1))    # block map slot 0: sectors 4 and 6 (also the one of
        _valid_unit(main, spare, first + 6, _bms(1))    # 14 / 10 / 6 that FUN_1001cc76 wants valid)

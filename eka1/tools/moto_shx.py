#!/usr/bin/env python3
"""Motorola A920 / A925 / A1000 (UIQ 2, Symbian 7.0 EKA1) super files (.shx) -> the board's inputs.

  moto_shx.py FILE.shx OUT_DIR

A .shx is a text header ("Multi-Interface PC filegen Tool", "Paragon (A920) Super File CSF"), then S-records:
every code group starts with S0 "HDR" and ends with S7; blocks that are all 0xFF are left out. Groups found [V]:
  0x10020000 first      the flash updater, a 5 MB EKA1 ROM run from SDRAM; not used
  0x08xxxxxx, 0x10xxxxxx (after it), 0x00000000   the baseband processor's (BP) code; not used
  the last ones         the application processor's (AP) NOR flash, at its physical addresses:
                          A920 / A925 21.58: 0x04020000 the EKA1 core (iRomBase 0x50020000),
                                             0x00020000 the user file system (C:), 0x00C20000 / 0x00F20000 ROLF
                          A920 11.22, A1000: 0x00020000 the core, 0x04000000 the file system, then ROLF

OUT_DIR gets:
  ROM.bin    the core ROM (rom_manifest.py and the other EKA1 tools read it)
  flash.img  64 MB: CS0's 32 MB (physical 0x00000000), then CS1's 32 MB (0x04000000); -M motoa925 / motoa1000
             ppm=OUT_DIR. Physical 0..0x20000 of CS0 is the boot loader's, which the .shx does not hold.

Untrusted input: run with python3 -I.
"""
import argparse
import pathlib
import struct
import sys

CS_SIZE = 32 << 20
CS_BASE = (0x00000000, 0x04000000)
ROM_MAGIC = b'\x86\x00\x00\xea'          # the core's first word: b to the bootstrap [V, all three sets]


def groups(data):
    """The S-record groups: lists of (address, bytes)"""
    out, cur, bad = [], None, 0
    for ln in data[data.find(b'S0'):].split(b'\n'):
        ln = ln.strip()
        if ln[:2] == b'S0':
            cur = []
            out.append(cur)
        elif ln[:2] == b'S3' and cur is not None:
            rec = bytes.fromhex(ln[2:].decode('ascii'))
            if rec[0] != len(rec) - 1:
                sys.exit(f'S-record with a wrong length: {ln[:40]!r}')
            bad += sum(rec) & 0xff != 0xff
            cur.append((int.from_bytes(rec[1:5], 'big'), rec[5:-1]))
    if bad:
        print(f'warning: {bad} S-records with a wrong checksum', file=sys.stderr)
    return [g for g in out if g]


def is_core(g):
    a, b = g[0]
    return b[:4] == ROM_MAGIC and a in (cs + 0x20000 for cs in CS_BASE)


def build(data):
    gs = groups(data)
    first = next((i for i, g in enumerate(gs) if is_core(g)), None)
    if first is None:
        sys.exit('no EKA1 core at 0x00020000 / 0x04020000 (not a full A920 / A925 / A1000 super file?)')
    flash = bytearray(b'\xff' * (2 * CS_SIZE))
    for g in gs[first:]:
        for a, b in g:
            cs = next((i for i, c in enumerate(CS_BASE) if c <= a and a + len(b) <= c + CS_SIZE), None)
            if cs is None:
                sys.exit(f'record outside the flash: {a:#x}')
            at = a - CS_BASE[cs] + cs * CS_SIZE
            flash[at:at + len(b)] = b
        print(f'  {min(a for a, _ in g):#010x}..{max(a + len(b) for a, b in g):#010x}')
    core = gs[first][0][0]
    at = core - CS_BASE[core >> 26] + (core >> 26) * CS_SIZE
    base, size = struct.unpack_from('<2I', flash, at + 0x8C)
    if base != 0x50020000 or not 0x100000 <= size <= CS_SIZE:
        sys.exit(f'TRomHeader check failed (base {base:#x}, size {size:#x})')
    end = max(a + len(b) for a, b in gs[first]) - core
    return bytes(flash), bytes(flash[at:at + end]), core


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('shx', type=pathlib.Path)
    ap.add_argument('out_dir', type=pathlib.Path)
    a = ap.parse_args(argv)
    flash, rom, core = build(a.shx.read_bytes())
    a.out_dir.mkdir(parents=True, exist_ok=True)
    (a.out_dir / 'flash.img').write_bytes(flash)
    (a.out_dir / 'ROM.bin').write_bytes(rom)
    print(f'{a.out_dir}: core at {core:#010x}, ROM.bin {len(rom)} bytes, flash.img {len(flash) >> 20} MB')


if __name__ == '__main__':
    main()

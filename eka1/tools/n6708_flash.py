#!/usr/bin/env python3
"""Nokia 6708 (BenQ P30 platform, UIQ 2.1, Symbian 7.0 EKA1) flash files -> the board's inputs.

  n6708_flash.py ROM_DIR OUT_DIR [--version KONB2A133014]

ROM_DIR holds one software version's set (BenQ names, KONB<rel>A<build>.<ext>):
  .img  the EKA1 core ROM (TRomHeader at offset 0, iRomBase 0x50000000) + a 5-byte trailer
  .cb1  LFFS blocks 0..127   (the user data area, C:) + a 5-byte trailer
  .cb2  LFFS blocks 128..255 (block numbers in the record headers continue at 0x80 [V]) + a 5-byte trailer
  .ipl, .bin  boot loaders (not run: the board starts the core's bootstrap) [I]
  .M32, .mot  the modem's firmware (another CPU; not loaded) [I]
  .run  a second, 2 MB EKA1 ROM (service / flasher image [I]); not used

OUT_DIR gets:
  ROM.bin    the core ROM without the trailer (the EKA1 tools read it: rom_manifest.py)
  flash.img  the 64 MB NOR the board maps at CS0 (-M nokia6708,ppm=OUT_DIR):
             0x00000000  .ipl (the board runs its own 2-word stub there instead, H-6708-ipl-skip)
             0x00100000  the core ROM: the bootstrap's memory table maps physical 0x00100000 + 31 MB at
                         0x50000000 [V ROM.bin 0x50000628]
             0x02000000  .cb1 + .cb2: the LFFS area [I: placement; the 32 MB after the ROM chip]

Untrusted input: run with python3 -I.
"""
import argparse
import pathlib
import struct
import sys

TRAILER = 5
FLASH_SIZE = 64 << 20
ROM_AT = 0x00100000
ROM_MAX = 0x01F00000          # the bootstrap table's ROM entry size [V]
LFFS_AT = 0x02000000
CB_SIZE = 16 << 20


def strip(data, name, size=None):
    if len(data) < TRAILER or (size is not None and len(data) != size + TRAILER):
        sys.exit(f'{name}: {len(data)} bytes, expected {size} + {TRAILER}')
    return data[:-TRAILER]


def rom_header_ok(rom):
    base, size = struct.unpack_from('<2I', rom, 0x8C)
    return rom[3] == 0xEA and base == 0x50000000 and len(rom) <= size <= ROM_MAX


def build(src, out, version):
    files = {ext: src / f'{version}.{ext}' for ext in ('img', 'cb1', 'cb2', 'ipl')}
    for ext, p in files.items():
        if not p.is_file():
            sys.exit(f'missing {p}')
    rom = strip(files['img'].read_bytes(), 'img')
    if not rom_header_ok(rom):
        sys.exit('img: not an EKA1 core ROM at 0x50000000 (TRomHeader check failed)')
    cb1 = strip(files['cb1'].read_bytes(), 'cb1', CB_SIZE)
    cb2 = strip(files['cb2'].read_bytes(), 'cb2', CB_SIZE)
    ipl = files['ipl'].read_bytes()
    flash = bytearray(b'\xff' * FLASH_SIZE)
    flash[0:len(ipl)] = ipl
    flash[ROM_AT:ROM_AT + len(rom)] = rom
    flash[LFFS_AT:LFFS_AT + CB_SIZE] = cb1
    flash[LFFS_AT + CB_SIZE:LFFS_AT + 2 * CB_SIZE] = cb2
    out.mkdir(parents=True, exist_ok=True)
    (out / 'ROM.bin').write_bytes(rom)
    (out / 'flash.img').write_bytes(flash)
    return len(rom)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('rom_dir', type=pathlib.Path)
    ap.add_argument('out_dir', type=pathlib.Path)
    ap.add_argument('--version', default='KONB2A133014')
    a = ap.parse_args(argv)
    n = build(a.rom_dir, a.out_dir, a.version)
    print(f'{a.out_dir}/ROM.bin ({n} bytes), {a.out_dir}/flash.img ({FLASH_SIZE >> 20} MB)')


if __name__ == '__main__':
    main()

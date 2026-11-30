#!/usr/bin/env python3
"""Siemens SX1 update tool (SX1_*_update.exe, "SX1 UpdateTool V. 2.04") -> its firmware files and a flash image.
Untrusted input: run with python3 -I. The .exe is only read, never run.

  sx1_extract.py UPDATE.exe OUTDIR [--base-flash DUMP.rom]

Container [V: SX1_International-uk-de-it_06/07_0001_update.exe]: a Win32 PE whose overlay (after the last
section) is a file table followed by the files:
  record 0 (0x2E4 bytes): +0x04 magic 0xABCDABCD, +0x24 "ep55k1", +0x57 "SX1", +0xD8 number of files
  records 1..n (0x2E4 bytes each): +0x000 file name, +0x100 "ep55k1", +0x134 "SX1", +0x19A type
      (O_IMG, O_ROLF, E_BIN, O_VARIANT), +0x2B0 offset (from the overlay start), +0x2B4 size
  O_IMG  core ROM: a 0x100-byte "EPOCARM ROM" header, then the EKA1 ROM (base 0x50000000) for flash 0
  O_ROLF / O_VARIANT .plf: magic 01 10 97 00, +0x10 package name, +0x40 image name (ROLF_image,
      VARI_image), +0x64 payload size, +0x68 flash address, payload from +0xC0
  E_BIN  SX1_NN.xbz: the modem (TI Calypso) firmware, "Siemens Mobile Phones Signature File" header;
      written out as is (not part of the application processor's flash)
Service tools (SX1_*_service.exe) hold the same table and files, XORed with the tool itself (overlay byte n
with exe[n % overlay offset]), plus O_IBOOT (ibootcore_*.plf, TI iBoot) and O_LFFS (a factory C: image) .plf.
Flash addresses: below 0x04000000 = the offset in the 32 MB NOR (VARI_image 0x00F00000 matches a full
dump [V]); 0x04xxxxxx = the second 16 MB, 0x04000000 -> 0x01000000 (ROLF_image 0x040A0000 is at 0x010A0000
in a full dump [V, one dump]).

Output: OUTDIR/files/<file> (each file as stored), OUTDIR/ROM.bin (the ROM as the kernel sees it: the core
without its header + the variant image in its last MB, for eka1/tools/rom_manifest.py), OUTDIR/flash.rom (32 MB: the images placed; the rest from --base-flash, or
erased 0xFF: then the TI iBoot area 0x1000000..0x10A0000 and C: (LFFS) are missing), OUTDIR/manifest.json.
"""
import argparse
import json
import pathlib
import struct
import sys

REC = 0x2E4
MAGIC = 0xABCDABCD
FLASH_SIZE = 32 << 20
PLF_MAGIC = b'\x01\x10\x97\x00'
ROM_HDR = 0x100


def cstr(b):
    return b.split(b'\0', 1)[0].decode('latin1')


def overlay(exe):
    """Offset of the PE overlay (the end of the last section's raw data)."""
    if exe[:2] != b'MZ':
        raise ValueError('not a PE file')
    pe = struct.unpack_from('<I', exe, 0x3C)[0]
    if exe[pe:pe + 4] != b'PE\0\0':
        raise ValueError('no PE header')
    nsec = struct.unpack_from('<H', exe, pe + 6)[0]
    opt = struct.unpack_from('<H', exe, pe + 20)[0]
    sec = pe + 24 + opt
    end = 0
    for i in range(nsec):
        size, off = struct.unpack_from('<II', exe, sec + 40 * i + 16)
        end = max(end, off + size)
    return end


def unscramble(exe, o):
    """The overlay as stored (update tools), or XORed back (service tools): a service tool's overlay
    (table and files) is XORed with the tool itself, byte n of the overlay with exe[n % o]
    [V: SX1_*_15_0001_service.exe; the decoded core and ROLF equal the same build's update files]."""
    if struct.unpack_from('<I', exe, o + 4)[0] == MAGIC:
        return exe
    key = exe[:o]
    if struct.unpack_from('<I', bytes(a ^ b for a, b in zip(exe[o + 4:o + 8], key[4:8])))[0] != MAGIC:
        raise ValueError('no SX1 file table at the overlay (0x%x)' % o)
    body = bytearray(exe[o:])
    whole, rest = divmod(len(body), o)
    stream = key * whole + key[:rest]
    body = (int.from_bytes(body, 'little') ^ int.from_bytes(stream, 'little')).to_bytes(len(body), 'little')
    return exe[:o] + body


def files(exe):
    """[(name, type, data)] from the overlay's file table."""
    o = overlay(exe)
    exe = unscramble(exe, o)
    n = struct.unpack_from('<I', exe, o + 0xD8)[0]
    if not 0 < n < 64:
        raise ValueError('implausible file count %d' % n)
    out = []
    for i in range(1, n + 1):
        r = exe[o + i * REC:o + (i + 1) * REC]
        off, size = struct.unpack_from('<II', r, 0x2B0)
        if o + off + size > len(exe):
            raise ValueError('record %d runs past the end of the file' % i)
        out.append((cstr(r[:0x100]), cstr(r[0x19A:0x1B0]), exe[o + off:o + off + size]))
    return out


def flash_offset(addr):
    """The NOR offset of a flasher address, None for one outside the flash (iBoot's RAM sections)."""
    if 0x04000000 <= addr < 0x05000000:
        return addr - 0x04000000 + 0x01000000
    if addr < 0x01000000:
        return addr
    return None


def plf(data):
    """[(section name, flash offset, payload)] of a .plf: a 0x40-byte header (+0x04 u16 section count), then
    per section a 0x80-byte header (+0x00 name, +0x24 size, +0x28 flash address) followed by its bytes
    [V: ibootcore_1_8.plf has 12 sections (.intvecs, .boot, ...), the ROLF/VARI/LFFS images one]."""
    if data[:4] != PLF_MAGIC:
        raise ValueError('not a .plf (magic %s)' % data[:4].hex())
    n = struct.unpack_from('<H', data, 4)[0]
    out, pos = [], 0x40
    for _ in range(n):
        size, addr = struct.unpack_from('<II', data, pos + 0x24)
        payload = data[pos + 0x80:pos + 0x80 + size]
        if len(payload) != size:
            raise ValueError('.plf section at 0x%x short: %d of %d bytes' % (pos, len(payload), size))
        out.append((cstr(data[pos:pos + 0x24]), flash_offset(addr), payload))
        pos += 0x80 + size
    if not 0 <= len(data) - pos <= 1:      # one trailing byte in every .plf seen [V] (a checksum? [I])
        raise ValueError('.plf: %d bytes after the last section' % (len(data) - pos))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('exe')
    ap.add_argument('outdir')
    ap.add_argument('--base-flash', help='a full 32 MB dump giving the parts the update does not hold')
    a = ap.parse_args(argv)
    exe = pathlib.Path(a.exe).read_bytes()
    out = pathlib.Path(a.outdir)
    (out / 'files').mkdir(parents=True, exist_ok=True)
    flash = bytearray(pathlib.Path(a.base_flash).read_bytes() if a.base_flash else b'\xff' * FLASH_SIZE)
    if len(flash) != FLASH_SIZE:
        sys.exit('--base-flash: %d bytes, want %d' % (len(flash), FLASH_SIZE))
    man = {'source': pathlib.Path(a.exe).name, 'files': []}
    rom_size = None
    for name, typ, data in files(exe):
        (out / 'files' / name).write_bytes(data)
        ent = {'name': name, 'type': typ, 'size': len(data)}
        if typ == 'O_IMG':
            if not data.startswith(b'EPOCARM ROM'):
                sys.exit('%s: no EPOCARM ROM header' % name)
            rom = data[ROM_HDR:]
            base, size = struct.unpack_from('<II', rom, 0x8C)
            if base != 0x50000000:
                sys.exit('%s: ROM base 0x%x, want 0x50000000' % (name, base))
            flash[0:len(rom)] = rom
            rom_size = size
            ent.update(flash_offset=0, length=len(rom), rom_base=base, rom_size=size)
        elif typ.startswith('O_'):
            allsecs = plf(data)
            secs = [x for x in allsecs if x[1] is not None and x[2]]
            for img, off, payload in secs:
                if off + len(payload) > FLASH_SIZE:
                    sys.exit('%s: %s at flash 0x%x + 0x%x is past 32 MB' % (name, img, off, len(payload)))
                flash[off:off + len(payload)] = payload
            ent.update(image=secs[0][0], flash_offset=min(o for _, o, _ in secs),
                       length=max(o + len(p) for _, o, p in secs) - min(o for _, o, _ in secs),
                       sections=[dict(name=i, flash_offset=o, length=len(p)) for i, o, p in allsecs])
        man['files'].append(ent)
    (out / 'flash.rom').write_bytes(flash)
    # ROM.bin: the whole ROM as the kernel sees it (its last MB, the root directory included, is VARI_image)
    (out / 'ROM.bin').write_bytes(bytes(flash[0:rom_size]))
    man['base_flash'] = a.base_flash
    (out / 'manifest.json').write_text(json.dumps(man, indent=1))
    for e in man['files']:
        where = ' -> flash 0x%07x (0x%x bytes)' % (e['flash_offset'], e['length']) if 'flash_offset' in e else ''
        print('%-36s %-10s %9d%s' % (e['name'], e['type'], e['size'], where))
    return 0


if __name__ == '__main__':
    sys.exit(main())

#!/usr/bin/env python3
"""r380_flp.py: Ericsson R380 (EPOC Release 5) *.PDA.flp firmware file -> the plain 8 MB EKA1 ROM image.

Untrusted input: run with python3 -I. Nothing in the file is executed.

  r380_flp.py IN.flp -o ROM.bin [--extract DIR] [--stream OUT.lzo]
  r380_flp.py IN.flp --info

Checked on all 18 files of roms/R380 (R380e R5C01, R380s R4A07/R4A09, R380w R5A02): each decodes to
0x800000 bytes with a valid EKA1 TRomHeader at 0x8C (base 0x80800000) and a 266-292 file ROM tree.

Container ([V] = checked on all 18 files, [I] = inferred, [doubt] = open question), little-endian:
  0x00  u32  magic 0xD083824C                                                              [V]
  0x04  u32  1                                                                             [V]
  0x08  8s   "BIN_DATA"                                                                    [V]
  0x10  u32  0x00800000: size of the unpacked image (= the decoded length)                 [I]
  0x14  u32  N = length of the LZO stream (= encrypted part - 21)                          [V]
  0x18  N+21 encrypted: 1 byte 0x93, 20 per-file bytes, then the LZO1X stream             [V]
  end-4 u32  0x00800000, not encrypted (again the image size or load address)              [I]
  - The 0x93 byte is the same in every file; the 20 bytes differ per file. They are not
    MD5/SHA-1/RIPEMD-160/SHA-256 of the ROM, the stream, the encrypted part or the file:
    a keyed digest or signature? Not needed to unpack, not checked here.                   [doubt]
    Not a timestamp + 16-byte hash either: no 4-byte group at either end (LE or BE) is a 1999-2002
    Unix time in any of the 18 files, all 20 bytes look uniformly random, and MD5 matches no 16-byte
    window of them (same inputs, plus CRC-32). Looks like a 160-bit keyed digest (HMAC-SHA1?). [inferred]

Encryption [V]: XOR with a keystream from the Borland/Delphi LCG
  x = x * 0x08088405 + 1 (mod 2^32), x = 0xEF23EC6E for encrypted byte 0 (file offset 0x18),
  key byte = low byte of abs((int32)x) (the low byte of x, negated when bit 31 is set).
  The same stream for every file. Where 0xEF23EC6E comes from (a seed run through the LCG? derived
  from a password?) is unknown.                                                            [doubt]

Compression [V]: one plain LZO1X stream (lzo1x_1 / lzo1x_999 output format, no lzop framing, no
block headers), ending with the M4 end marker 11 00 00 exactly at the end of the encrypted part.
The decoder below is written from the LZO1X format description, not from LZO's GPL code.

ROM [V]: reset vector at 0 (b 0x100), TRomHeader at 0x8C: base 0x80800000, the size field
(0x0067FFFF / 0x0069FFFF / 0x0073FFFF: size - 1?), root directory list; the tree walks with
eka1_extract.walk_tree. The header checksum word at 0xB0 is not a plain word sum over the image or
over the size field's range.                                                               [doubt]
"""
import argparse
import pathlib
import struct
import sys

MAGIC = 0xD083824C
NAME = b'BIN_DATA'
HDR_SIZE = 0x18
TAIL_SIZE = 4
PREFIX_SIZE = 21          # 0x93 + 20 per-file bytes, before the LZO stream
LCG_A, LCG_C, LCG_X0 = 0x08088405, 1, 0xEF23EC6E
ROM_HEADER = 0x8C


class FlpError(Exception):
    pass


def keystream(n, x=LCG_X0):
    """The first n key bytes."""
    out = bytearray(n)
    for i in range(n):
        lo = x & 0xFF
        out[i] = (-lo) & 0xFF if x & 0x80000000 else lo
        x = (x * LCG_A + LCG_C) & 0xFFFFFFFF
    return bytes(out)


def xor(data, key):
    return (int.from_bytes(data, 'little') ^ int.from_bytes(key, 'little')).to_bytes(len(data), 'little')


def lzo1x_decompress(src, pos=0):
    """Decode one LZO1X stream starting at src[pos]. Returns (output, position after the end marker)."""
    out = bytearray()
    n = len(src)

    def need(k):
        if pos + k > n:
            raise FlpError(f'LZO stream truncated at {pos}')

    def ext(base):
        nonlocal pos
        t = base
        while True:
            need(1)
            b = src[pos]
            pos += 1
            if b:
                return t + b
            t += 255

    def copy(dist, ln):
        start = len(out) - dist
        if dist <= 0 or start < 0:
            raise FlpError(f'LZO match distance {dist} before the start of the output (in {pos})')
        if dist >= ln:
            out.extend(out[start:start + ln])
        else:
            for k in range(ln):
                out.append(out[start + k])

    def literals(k):
        nonlocal pos
        need(k)
        out.extend(src[pos:pos + k])
        pos += k

    state = 0                       # literals after the last match (0-3), 4 = after a literal run
    need(1)
    if src[pos] > 17:               # first instruction: a literal run of t - 17
        t = src[pos] - 17
        pos += 1
        literals(t)
        state = 4 if t >= 4 else t
    while True:
        need(1)
        t = src[pos]
        pos += 1
        if t < 16:
            if state == 0:          # literal run
                literals((t if t else ext(15)) + 3)
                state = 4
                continue
            need(1)
            if state < 4:           # M1: 2 bytes, distance <= 1024
                dist, ln = 1 + (t >> 2) + (src[pos] << 2), 2
            else:                   # M1 after a literal run: 3 bytes, distance 2049..3072
                dist, ln = 2049 + (t >> 2) + (src[pos] << 2), 3
            pos += 1
            nlit = t & 3
        elif t >= 64:               # M2: 3-8 bytes, distance <= 2048
            need(1)
            ln = (t >> 5) + 1
            dist = ((t >> 2) & 7) + (src[pos] << 3) + 1
            pos += 1
            nlit = t & 3
        elif t >= 32:               # M3: distance <= 16384
            ln = (t & 31 or ext(31)) + 2
            need(2)
            w = src[pos] | src[pos + 1] << 8
            pos += 2
            dist, nlit = (w >> 2) + 1, w & 3
        else:                       # M4: distance 16385..49151, or the end marker
            ln = (t & 7 or ext(7)) + 2
            need(2)
            w = src[pos] | src[pos + 1] << 8
            pos += 2
            dist = 16384 + ((t & 8) << 11) + (w >> 2)
            if dist == 16384:
                return bytes(out), pos
            nlit = w & 3
        copy(dist, ln)
        literals(nlit)
        state = nlit


def parse(flp):
    """flp bytes -> dict(size_field, stream_len, prefix, stream) after checking the container."""
    if len(flp) < HDR_SIZE + PREFIX_SIZE + TAIL_SIZE:
        raise FlpError('file too short')
    magic, ver, name, size_field, n = struct.unpack_from('<II8sII', flp, 0)
    if magic != MAGIC or name != NAME:
        raise FlpError('not an R380 .flp (magic/BIN_DATA)')
    enc = flp[HDR_SIZE:len(flp) - TAIL_SIZE]
    if len(enc) != n + PREFIX_SIZE:
        raise FlpError(f'length field {n:#x} does not match the file ({len(enc) - PREFIX_SIZE:#x})')
    plain = xor(enc, keystream(len(enc)))
    tail = struct.unpack_from('<I', flp, len(flp) - TAIL_SIZE)[0]
    return dict(version=ver, size_field=size_field, stream_len=n, tail=tail,
                prefix=plain[:PREFIX_SIZE], stream=plain[PREFIX_SIZE:])


def unpack(flp):
    """flp bytes -> (info dict, ROM bytes). Refuses anything that is not a clean, complete stream."""
    info = parse(flp)
    rom, end = lzo1x_decompress(info['stream'])
    if end != len(info['stream']):
        raise FlpError(f'LZO end marker at {end:#x}, stream is {len(info["stream"]):#x} bytes')
    if len(rom) != info['size_field']:
        raise FlpError(f'unpacked {len(rom):#x} bytes, header says {info["size_field"]:#x}')
    base, size, root = struct.unpack_from('<3I', rom, ROM_HEADER)
    if not base or base & 0xFFF or not (base < root < base + len(rom)):
        raise FlpError(f'no EKA1 TRomHeader at {ROM_HEADER:#x} (base {base:#x} root {root:#x})')
    info.update(rom_base=base, rom_size_field=size, root_dir=root)
    return info, rom


def rom_files(rom):
    """[(path, address, data)] from the ROM's directory tree (eka1_extract's walker)."""
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    import eka1_extract as E
    base, _, root = struct.unpack_from('<3I', rom, ROM_HEADER)
    ents, _ = E.walk_tree(E.Image('rom', base, bytearray(rom), [], []), root)
    return [(e.path, e.address, rom[e.address - base:e.address - base + e.size]) for e in ents if not e.is_dir]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('flp')
    ap.add_argument('-o', '--output', help='write the 8 MB ROM image here')
    ap.add_argument('--stream', help='also write the decrypted LZO stream here')
    ap.add_argument('--extract', metavar='DIR', help='extract the ROM file tree into DIR')
    ap.add_argument('--info', action='store_true', help='print the header and ROM facts')
    a = ap.parse_args(argv)
    flp = pathlib.Path(a.flp).read_bytes()
    try:
        info, rom = unpack(flp)
    except FlpError as e:
        sys.exit(f'{a.flp}: {e}')
    files = rom_files(rom) if (a.info or a.extract) else None
    if a.info or not (a.output or a.extract or a.stream):
        print(f'{a.flp}: stream {info["stream_len"]:#x} bytes -> ROM {len(rom):#x} bytes, '
              f'base {info["rom_base"]:#010x}, size field {info["rom_size_field"]:#x}, '
              f'prefix {info["prefix"].hex()}' + (f', {len(files)} files' if files is not None else ''))
    if a.output:
        pathlib.Path(a.output).write_bytes(rom)
    if a.stream:
        pathlib.Path(a.stream).write_bytes(info['stream'])
    if a.extract:
        root = pathlib.Path(a.extract).resolve()
        for path, _, data in files:
            dst = (root / path).resolve()
            if root not in dst.parents:
                sys.exit(f'refusing path outside {root}: {path}')
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(data)
        print(f'{len(files)} files -> {root}')
    return 0


if __name__ == '__main__':
    sys.exit(main())

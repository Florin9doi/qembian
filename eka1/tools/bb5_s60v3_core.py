#!/usr/bin/env python3
"""bb5_s60v3_core.py: the plain ROM and the ROFS of an S60 3rd Edition BB5 phone with an OMAP1710 (E60, E70, N71, N73, N80,
N91, N92), from the parts tools/fiasco.py extracts. Run with python3 -I: the input is untrusted, nothing in it runs.

SOS*CORE = 0x400-byte header + data; a raw deflate stream from 0x3D0 holds the core image (its first 0x30 bytes, a loader
header, are dropped). Older firmware carries the ROFS behind the stream in the same part, at a 0x20000-aligned flash address
without a header; newer firmware has its own SOS_ROFS part [V on the seven phones].

  bb5_s60v3_core.py FIASCO_DIR OUT_DIR       writes ROM.bin and, when it is in the core part, rofs.bin; prints its address
"""
import glob, os, sys, zlib

ROM_SIZE = 0x1300000


def unpack(hdr, data, base):
    d = hdr + data
    z = zlib.decompressobj(-15)
    rom = z.decompress(d[0x3d0:])
    if not z.eof:
        raise ValueError('the deflate stream does not end')
    end = len(d) - len(z.unused_data)
    rom = rom[0x30:]
    rofs = None
    at = (base + end + 0xffff) & ~0xffff
    while at - base < len(d):
        if d[at - base:at - base + 4] == b'ROFS':
            rofs = (at, d[at - base:])
            break
        at += 0x10000
    return rom + b'\0' * max(0, ROM_SIZE - len(rom)), rofs


def main():
    src, out = sys.argv[1:3]
    h = glob.glob(glob.escape(src) + '/SOS[*]CORE@*.hdr')[0]
    base = int(h.rsplit('@', 1)[1][:8], 16)
    b = os.path.join(src, 'SOS*CORE@%08x.bin' % (base + 0x400))
    rom, rofs = unpack(open(h, 'rb').read(), open(b, 'rb').read(), base)
    os.makedirs(out, exist_ok=True)
    open(os.path.join(out, 'ROM.bin'), 'wb').write(rom)
    if rofs:
        open(os.path.join(out, 'rofs.bin'), 'wb').write(rofs[1])
    print('ROM %#x bytes%s' % (len(rom), ', ROFS at flash %#x' % rofs[0] if rofs else ', no ROFS in the core part'))


if __name__ == '__main__':
    main()

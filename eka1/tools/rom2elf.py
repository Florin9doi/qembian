#!/usr/bin/env python3
"""A flat Symbian 9.1 XIP core -> an ELF with its export names, for gdb-multiarch and Ghidra (no objdump needed).

  rom2elf.py ROM.bin core.json OUT.elf [START END]     (core.json: tools/romimg.py --json)

One section per ROM, one FUNC symbol per export: DLL_name (from the kernel's / libraries' .dso ordinals in our epocroot,
frozen since 9.1), else DLL_ORD; Thumb exports keep bit 0. Names of ekern ordinals are those of our EPL kernel.
"""
import json, os, struct, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../tools'))
import dso_ordinals  # noqa: E402
LIB = os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../build/epocroot/epoc32/release/armv5/lib')


def symbols(rom, j, lo, hi):
    base = j['base']
    libs = {n.lower(): os.path.join(LIB, n) for n in os.listdir(LIB)} if os.path.isdir(LIB) else {}
    out = []
    for f in j['files']:
        i = f.get('image')
        if not i or not lo <= i['code'] < hi:
            continue
        stem = os.path.splitext(os.path.basename(f['path']))[0]
        names = dso_ordinals.load(libs[stem.lower() + '.dso']) if stem.lower() + '.dso' in libs else {}
        out.append((stem + '_entry', i['entry']))
        for k, a in enumerate(struct.unpack_from('<%dI' % i['expcount'], rom, i['expdir'] - base)):
            if lo <= a < hi:
                n = names.get(k + 1)
                out.append(('%s_%s' % (stem, n[0] if n else k + 1), a))
    return out


def elf(data, base, syms):
    st, sy = b'\0', bytes(16)
    for n, a in syms:
        sy += struct.pack('<IIIBBH', len(st), a, 0, 0x12, 0, 1)
        st += n.encode() + b'\0'
    sh = b'\0.text\0.symtab\0.strtab\0.shstrtab\0'
    o1 = 0x1000; o2 = o1 + len(data); o3 = o2 + len(sy); o4 = o3 + len(st); o5 = (o4 + len(sh) + 3) & ~3
    eh = b'\x7fELF\x01\x01\x01' + bytes(9) + struct.pack('<HHIIIIIHHHHHH', 2, 40, 1, base, 52, o5, 0x05000200, 52, 32, 1, 40, 5, 4)
    ph = struct.pack('<8I', 1, o1, base, base, len(data), len(data), 5, 4)
    S = lambda *a: struct.pack('<10I', *a)
    secs = S(*[0] * 10) + S(1, 1, 6, base, o1, len(data), 0, 0, 4, 0) + S(7, 2, 0, 0, o2, len(sy), 3, 1, 4, 16) \
        + S(15, 3, 0, 0, o3, len(st), 0, 0, 1, 0) + S(23, 3, 0, 0, o4, len(sh), 0, 0, 1, 0)
    return ((eh + ph).ljust(o1, b'\0') + data + sy + st + sh).ljust(o5, b'\0') + secs


def main(argv):
    if len(argv) not in (4, 6):
        sys.exit(__doc__)
    rom = open(argv[1], 'rb').read()
    j = json.load(open(argv[2]))
    base = j['base']
    lo, hi = (int(argv[4], 16), int(argv[5], 16)) if len(argv) == 6 else (base, base + len(rom))
    syms = symbols(rom, j, lo, hi)
    open(argv[3], 'wb').write(elf(rom[lo - base:hi - base], lo, syms))
    print('%d symbols' % len(syms))


if __name__ == '__main__':
    main(sys.argv)

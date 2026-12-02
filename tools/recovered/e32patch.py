#!/usr/bin/env python3
"""E32 image surgery for slice swaps (tools/recovered/slicelink.py): parse an E32 image, append code to its code
section, redirect functions, rebuild the relocation table and the exception index, write the image back.

Layout assumptions (checked, a violation is an error): a DLL with no initialised data (iDataSize == 0), the export
directory inside the code section, import section right behind the code section, then the code relocations
(E32 image layout.txt of elf2e32_next). Everything here is host-side and testable without a phone.
"""
import struct, sys, os

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import e32load  # noqa: E402

KImageCrcInitialiser = 0xc90fdaa2
H = dict(sig=0x10, hdrcrc=0x14, modver=0x18, comp=0x1c, flags=0x2c, codesize=0x30, datasize=0x34, bss=0x44, entry=0x48,
         codebase=0x4c, database=0x50, dllrefcount=0x54, expdiroff=0x58, expdircount=0x5c, textsize=0x60,
         codeoff=0x64, dataoff=0x68, importoff=0x6c, codereloff=0x70, datareloff=0x74, uncomp=0x7c, exdesc=0x90)
KText, KData, KInferred = 0x1000, 0x2000, 0x3000


class E32Error(Exception):
    pass


def _make_table():
    t = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = (c >> 1) ^ 0xEDB88320 if c & 1 else c >> 1
        t.append(c)
    return t


_CRC = _make_table()


def crc32(b):
    """the loader's Crc32 (elf2e32 lib/e32/checksum.cpp): the reflected CRC-32 table, initial value 0, no final xor"""
    c = 0
    for x in b:
        c = (c >> 8) ^ _CRC[(c ^ x) & 0xff]
    return c & 0xffffffff


def header_crc(hdr):
    """iHeaderCrc: crc32 of the first iCodeOffset bytes with the CRC field = KImageCrcInitialiser"""
    b = bytearray(hdr)
    struct.pack_into('<I', b, H['hdrcrc'], KImageCrcInitialiser)
    return crc32(bytes(b))


def relocs_decode(img, off):
    """[(code offset, type)] of an E32 relocation section at `off` (0 = none)"""
    return e32load.relocs(img, off)


def relocs_encode(entries):
    """E32 relocation section for [(offset, type)] (offset within the section the table is for): header {size, count},
    then one block per 4K page {page offset, block size, 16-bit entries (type | offset in page)}, each block padded
    with 0 entries to a multiple of 4 bytes. Entries are sorted; duplicates are an error."""
    ents = sorted(entries)
    for a, b in zip(ents, ents[1:]):
        if a[0] == b[0]:
            raise E32Error('relocation at 0x%x twice' % a[0])
    pages = {}
    for off, typ in ents:
        pages.setdefault(off & ~0xfff, []).append((off & 0xfff) | typ)
    out = bytearray()
    for page in sorted(pages):
        es = pages[page]
        blk = struct.pack('<II', page, 8 + 2 * len(es)) + b''.join(struct.pack('<H', e) for e in es)
        if len(blk) & 3:
            blk += b'\0\0'
        blk = blk[:4] + struct.pack('<I', len(blk)) + blk[8:]
        out += blk
    return struct.pack('<II', len(out), len(ents)) + bytes(out)


def b_insn(frm, to, cond=0xE):
    """ARM B at address `frm` to `to` (both link-time addresses): cond|0xA<<24|imm24; error if out of range"""
    d = to - (frm + 8)
    if d & 3 or not -(1 << 25) <= d < (1 << 25):
        raise E32Error('B from 0x%x to 0x%x out of range or unaligned' % (frm, to))
    return (cond << 28) | 0x0A000000 | ((d >> 2) & 0xffffff)


def prel31(word, place):
    """target address of a prel31 word at address `place` (sign-extended 31 bits)"""
    v = word & 0x7fffffff
    if v & 0x40000000:
        v -= 0x80000000
    return place + v


def to_prel31(target, place):
    d = target - place
    if not -(1 << 30) <= d < (1 << 30):
        raise E32Error('prel31 overflow')
    return d & 0x7fffffff


def rebase_exidx(entries, old_place, new_place):
    """exception index entries (list of (w0, w1)) moved from address old_place to new_place: the two prel31 words
    (function, and the extab pointer unless it is 1 = CANTUNWIND or an inline entry, bit 31 set) keep their targets"""
    out = []
    for i, (w0, w1) in enumerate(entries):
        o = old_place + 8 * i
        n = new_place + 8 * i
        n0 = to_prel31(prel31(w0, o), n)
        if w1 == 1 or w1 & 0x80000000:
            n1 = w1
        else:
            n1 = to_prel31(prel31(w1, o + 4), n + 4)
        out.append((n0, n1))
    return out


class E32:
    """An E32 image (decompressed, as e32load.parse_bytes gives it)."""

    def __init__(self, data):
        self.h, self.img = e32load.parse_bytes(data)
        h = self.h
        if h['datasize']:
            raise E32Error('initialised data not supported (iDataSize 0x%x)' % h['datasize'])
        self.hdr = bytearray(self.img[:h['codeoff']])
        co = h['codeoff']
        self.code = bytearray(self.img[co:co + h['codesize']])
        self.base = h['codebase']
        self.relocs = relocs_decode(self.img, h['codereloff'])
        isz = struct.unpack_from('<I', self.img, h['importoff'])[0]
        self.imports = bytes(self.img[h['importoff']:h['importoff'] + isz])
        if h['importoff'] != co + h['codesize']:
            raise E32Error('import section not right behind the code section')
        if h['codereloff'] != h['importoff'] + ((isz + 3) & ~3):
            raise E32Error('code relocations not right behind the import section')
        self.import_blocks()

    def word(self, addr):
        return struct.unpack_from('<I', self.code, addr - self.base)[0]

    def import_blocks(self):
        """[(dll name, [(code offset of the import word)])] from the import section"""
        out = []
        p = 4
        for _ in range(self.h['dllrefcount']):
            noff, n = struct.unpack_from('<Ii', self.imports, p)
            nm = self.imports[noff:self.imports.index(b'\0', noff)].decode()
            offs = list(struct.unpack_from('<%dI' % n, self.imports, p + 8))
            out.append((nm, offs))
            p += 8 + 4 * n
        self.import_list = out

    def exdesc(self):
        """(code offset of the exception descriptor, its four words) or None"""
        v = struct.unpack_from('<I', self.hdr, H['exdesc'])[0]
        if not v:
            return None
        off = v & ~1
        return off, [struct.unpack_from('<I', self.code, off + 4 * i)[0] for i in range(4)]

    def exidx(self):
        """[(w0, w1)] of the original exception index (from the descriptor's base/limit words)"""
        off, w = self.exdesc()
        b, l = w[0] - self.base, w[1] - self.base
        return [struct.unpack_from('<II', self.code, b + 8 * i) for i in range((l - b) // 8)]

    def layout(self, extra_align=16):
        """address where appended code goes (aligned behind the code section)"""
        return self.base + ((len(self.code) + extra_align - 1) & ~(extra_align - 1))

    def serialize(self, extra=b'', extra_relocs=()):
        h = self.h
        pad = self.layout() - self.base - len(self.code)
        code = bytes(self.code) + b'\0' * pad + extra
        # keep the section 4-aligned
        code += b'\0' * (-len(code) & 3)
        rel = list(self.relocs) + [(a - self.base, t) for a, t in extra_relocs]
        rsec = relocs_encode(rel)
        imp = self.imports + b'\0' * (-len(self.imports) & 3)
        hdr = bytearray(self.hdr)
        co = len(hdr)
        put = lambda k, v: struct.pack_into('<I', hdr, H[k], v)
        put('codesize', len(code))
        put('textsize', len(code) - (h['codesize'] - h['textsize']) if h['textsize'] != h['codesize'] else len(code))
        put('importoff', co + len(code))
        put('codereloff', co + len(code) + len(imp))
        put('comp', 0)
        put('uncomp', len(code) + len(imp) + len(rsec))
        put('hdrcrc', 0)
        struct.pack_into('<I', hdr, H['hdrcrc'], header_crc(bytes(hdr)))
        return bytes(hdr) + code + imp + rsec


def check_roundtrip(path_or_bytes):
    """re-serialise an image with nothing appended: the relocation section must come back byte for byte"""
    d = open(path_or_bytes, 'rb').read() if isinstance(path_or_bytes, str) else path_or_bytes
    e = E32(d)
    new = e.serialize()
    o = E32(new)
    return o.relocs == e.relocs and bytes(o.code[:len(e.code)]) == bytes(e.code)


if __name__ == '__main__':
    print(check_roundtrip(sys.argv[1]))

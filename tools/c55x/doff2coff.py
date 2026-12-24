#!/usr/bin/env python3
"""Find the C55x DSP programs in a phone's ROM / ROFS image and turn them into TI COFF files.

The BB5 phones (6630, 6680, N70, N72, N90, 7710) keep their DSP programs as TI DOFF files: `baseimage` in the ROM
and the loadable nodes (`System/Libs/Plugins/*.dll55l`) in the ROFS. c55x_scan, c55x_oracle and TI's dis55 read COFF.
This writes one COFF per program with its code sections (contents before relocation: a relocated field never changes
an instruction's length or kind) and the symbols in them. Sections of a loadable node that overlap are moved apart.

DOFF as used here [verified on the 6630's base image and 14 modules: names, sizes and symbols are consistent]:
  +0 string table size, +8 01020304-style byte-order mark (00010203h), +12 number of symbols (u16), +20 number of
  sections (u16), +38h strings, then 28-byte section records, then 12-byte symbols.
  section record: name, load address, run address, size, flags (bits 16..19: 0 = code), first packet, packet count
  packet: relocation count, size, checksum, data (padded to 4), relocations (12 bytes each, the first word = the
  field's byte offset in the packet)

Usage: doff2coff.py IMAGE.. -o DIR [--prefix P]     writes DIR/P<name>-<offset>.out and prints one line per program
       doff2coff.py IMAGE.. --list"""
import argparse
import re
import struct
import sys
from pathlib import Path

MARK = b"\x03\x02\x01\x00"
HDR, SEC, SYM, PKT, REL = 0x38, 28, 12, 12, 12


def cstr(d, o):
    return d[o:d.index(b"\0", o)].decode("latin1")


def parse(d, o):
    """The DOFF file at offset o of d: {name, sections, symbols}, or None when the bytes there are not one."""
    if o < 0 or o + HDR > len(d) or d[o + 8:o + 12] != MARK:
        return None
    strsz, = struct.unpack_from("<I", d, o)
    nsym, = struct.unpack_from("<H", d, o + 12)
    nsec, = struct.unpack_from("<H", d, o + 20)
    sec0 = o + HDR + strsz
    if not 8 < strsz < 0x100000 or not 0 < nsec < 1000 or sec0 + SEC * nsec + SYM * nsym > len(d):
        return None
    secs = []
    for i in range(nsec):
        n, pa, da, size, flags, pkt, npkt = struct.unpack_from("<7I", d, sec0 + SEC * i)
        if n >= strsz:
            return None
        s = dict(name=cstr(d, o + HDR + n), addr=da, size=size, code=not (flags >> 16) & 15, data=b"", relocs=[])
        p = o + pkt
        for _ in range(npkt):
            if p + PKT > len(d):
                return None
            nrel, psz = struct.unpack_from("<II", d, p)
            if psz > 0x10000 or nrel > 0x10000:
                return None
            r = p + PKT + (psz + 3 & ~3)
            if r + REL * nrel > len(d):
                return None
            s["relocs"] += [len(s["data"]) + struct.unpack_from("<I", d, r + REL * k)[0] for k in range(nrel)]
            s["data"] += d[p + PKT:p + PKT + psz]
            p += PKT + (psz + 3 & ~3) + REL * nrel
        if npkt and len(s["data"]) != size:
            return None
        secs.append(s)
    syms = []
    for i in range(nsym):
        n, v, sec = struct.unpack_from("<IIh", d, sec0 + SEC * nsec + SYM * i)
        if n < strsz and 0 < sec <= nsec:
            syms.append((cstr(d, o + HDR + n), v, sec - 1))
    return dict(name=cstr(d, o + HDR), sections=secs, symbols=syms)


def find(d):
    """(offset, program) of every DOFF file in d."""
    for m in re.finditer(re.escape(MARK), d):
        r = parse(d, m.start() - 8)
        if r:
            yield m.start() - 8, r


def coff(prog):
    """TI COFF2 bytes with the program's code sections."""
    keep, new, used = [], {}, []
    for i, s in enumerate(prog["sections"]):
        if not s["code"] or not s["data"]:
            continue
        a = s["addr"]
        if any(a < e and b < a + s["size"] for b, e in used):
            a = max(e for _, e in used) + 0x10 & ~0xF
        used.append((a, a + s["size"]))
        new[i] = (len(keep) + 1, a - s["addr"])
        keep.append((s, a))
    strs = bytearray()

    def name(n):
        n = n.encode("latin1")
        if len(n) <= 8:
            return n.ljust(8, b"\0")
        at = 4 + len(strs)
        strs.extend(n + b"\0")
        return struct.pack("<II", 0, at)

    raw, heads, data = 22 + 48 * len(keep), b"", b""
    for s, a in keep:
        heads += name(s["name"]) + struct.pack("<9IHH", a, a, s["size"], raw + len(data), 0, 0, 0, 0, 0x20, 0, 0)
        data += s["data"]
    syms = b"".join(name(n) + struct.pack("<IhHBB", v + new[s][1], new[s][0], 0, 2, 0)
                    for n, v, s in prog["symbols"] if s in new)
    # a symbol per section: dis55 refuses a file whose long section names have no symbol table before them
    syms += b"".join(name("%s$%d" % (s["name"][:40], i)) + struct.pack("<IhHBB", a, i, 0, 3, 0)
                     for i, (s, a) in enumerate(keep, 1))
    head = struct.pack("<HHIIIHHH", 0xC2, len(keep), 0, raw + len(data), len(syms) // 18, 0, 0x02C3, 0x9C)
    return head + heads + data + syms + struct.pack("<I", 4 + len(strs)) + bytes(strs)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image", nargs="+")
    ap.add_argument("-o", "--out")
    ap.add_argument("--prefix", default="")
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()
    if not a.out and not a.list:
        ap.error("give -o DIR or --list")
    n = 0
    for img in a.image:
        for off, p in find(Path(img).read_bytes()):
            n += 1
            size = sum(s["size"] for s in p["sections"] if s["code"] and s["data"])
            print("%s %#x %s: %d sections, %d code bytes, %d symbols" % (img, off, p["name"], len(p["sections"]), size,
                                                                        len(p["symbols"])))
            if a.out:
                Path(a.out).mkdir(parents=True, exist_ok=True)
                stem = re.sub(r"[^A-Za-z0-9_]", "_", Path(p["name"].replace("\\", "/")).stem)
                (Path(a.out) / ("%s%s-%x.out" % (a.prefix, stem, off))).write_bytes(coff(p))
    return 0 if n else 1


if __name__ == "__main__":
    sys.exit(main())

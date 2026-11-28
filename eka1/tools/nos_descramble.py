#!/usr/bin/env python3
"""Descramble the NOS (cellular software) range of a DCT4 EKA1 phone's ROM image (Nokia 6600 NHL-10).

The phone's ASIC descrambles its flash on the fly; flash files hold the NOS code scrambled. The scheme, recovered
from the 6600 image itself (docs/research/dct4-nos-descrambling.md), works on 16-bit words:

    w = big-endian byte pair at ROM offset a (inside the scrambled range)
    z = w ^ A(a) ^ BASE                  A: one mask per address bit plus masks for 27 address-bit pairs
    p = D * z  over GF(2)                D: 16 rows, bit b of p = parity(ROWS[b] & z)
    p is stored little-endian (the CPU's halfword)

Verified by the bootstrap's own digest: the MD5 at ROM 0x8f18 (0x50009000..0x515FEFFF) matches the descrambled
image. Our own implementation; the constants are facts about the chip.

    python3 eka1/tools/nos_descramble.py ROM.bin OUT.bin          # 6600 defaults: range 0xA000..0x29C000
"""
import argparse
import hashlib
import struct
import sys

import numpy as np

# A(a): XOR of ADDR_MASK[k] for every set address bit k, and of PAIR_MASK[(i, j)] when bits i and j are both set
ADDR_MASK = {1: 0x6ce1, 2: 0x0b27, 3: 0x1ea2, 4: 0x1202, 5: 0x1632, 6: 0x5f77, 7: 0x4fab, 8: 0x5ebb,
             9: 0xbfa3, 10: 0xa6a2, 11: 0x6fff, 12: 0xedd5, 13: 0xbfa3, 14: 0xefff, 15: 0x1212,
             16: 0x8000, 17: 0x0154, 18: 0xf777, 19: 0xedfd, 20: 0xb6a2, 21: 0x09d5}
PAIR_MASK = {(2, 5): 0x8000, (3, 6): 0x0010, (3, 8): 0xa000, (3, 13): 0x1200, (4, 10): 0x0154,
             (4, 15): 0xeda5, (5, 11): 0x0054, (5, 13): 0x1622, (5, 14): 0xa880, (6, 10): 0xa080,
             (6, 11): 0x1222, (6, 12): 0xfff7, (6, 16): 0x0050, (7, 11): 0x1000, (7, 13): 0x0054,
             (7, 16): 0xa9d5, (7, 18): 0xa000, (8, 15): 0x0010, (8, 16): 0x1202, (8, 17): 0x0154,
             (9, 10): 0x1622, (9, 13): 0xa9d5, (9, 17): 0x1200, (10, 14): 0x1000, (11, 12): 0xa880,
             (11, 16): 0x8000, (12, 17): 0xa080}
BASE = 0x336f
# D rows: plaintext bit b = parity(ROWS[b] & z); every row has weight 2 except bit 11's (weight 1), the same
# structure as the DCT4 6610 tables (other constants)
ROWS = [0x0101, 0x0202, 0x4400, 0x0801, 0x1200, 0x2080, 0x4008, 0xa000,
        0x4001, 0x0022, 0x0104, 0x0008, 0x0050, 0x0420, 0x0044, 0x0880]

NHL10_RANGE = (0xA000, 0x29C000)      # the bootstrap's variant words (NOS start, end)
RH29_RANGE = (0xA000, 0x2AD000)       # N-Gage QD RH-29: same chip constants, its own range
PRESETS = {'nhl10': NHL10_RANGE, 'rh29': RH29_RANGE}
DIGEST_ENTRIES = (0x8f00, 0x8f18)     # {virtual start, end, MD5} records the bootstrap checks
ROM_BASE = 0x50000000

_PAR = np.zeros(65536, np.uint8)
for _i in range(1, 65536):
    _PAR[_i] = _PAR[_i >> 1] ^ (_i & 1)


def _decode_table():
    v = np.arange(65536)
    t = np.zeros(65536, np.uint32)
    for b, row in enumerate(ROWS):
        t |= _PAR[v & row].astype(np.uint32) << b
    return t.astype(np.uint16)


def _encode_table():
    dec = _decode_table()
    enc = np.zeros(65536, np.uint16)
    enc[dec] = np.arange(65536, dtype=np.uint16)
    return enc


def address_mask(addr):
    """A(a) for byte offsets a (int or numpy array)."""
    a = np.asarray(addr, dtype=np.int64)
    m = np.zeros(a.shape, np.int64)
    for k, v in ADDR_MASK.items():
        m ^= np.where((a >> k) & 1, v, 0)
    for (i, j), v in PAIR_MASK.items():
        m ^= np.where(((a >> i) & 1) & ((a >> j) & 1), v, 0)
    return m


def descramble(data, start, end):
    """Return a copy of data with [start, end) descrambled (start, end even)."""
    out = bytearray(data)
    w = np.frombuffer(bytes(data[start:end]), dtype='>u2').astype(np.int64)
    z = w ^ address_mask(np.arange(len(w)) * 2 + start) ^ BASE
    out[start:end] = _decode_table()[z].astype('<u2').tobytes()
    return out


def scramble(data, start, end):
    """Inverse of descramble (for tests and for rebuilding a flash image)."""
    out = bytearray(data)
    p = np.frombuffer(bytes(data[start:end]), dtype='<u2').astype(np.int64)
    z = _encode_table()[p].astype(np.int64)
    w = z ^ BASE ^ address_mask(np.arange(len(p)) * 2 + start)
    out[start:end] = w.astype('>u2').tobytes()
    return out


def digest_status(img):
    """[(entry, start, end, ok)] for the bootstrap's MD5 records."""
    res = []
    for e in DIGEST_ENTRIES:
        if e + 24 > len(img):
            continue
        s, en = struct.unpack_from('<II', img, e)
        if s == 0xffffffff or s < ROM_BASE or en < s or en - ROM_BASE >= len(img):
            continue
        ok = hashlib.md5(img[s - ROM_BASE:en - ROM_BASE + 1]).digest() == bytes(img[e + 8:e + 24])
        res.append((e, s, en, ok))
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('rom')
    ap.add_argument('out')
    ap.add_argument('--device', choices=sorted(PRESETS), help='range preset (default: the one whose digest matches)')
    ap.add_argument('--start', type=lambda s: int(s, 0))
    ap.add_argument('--end', type=lambda s: int(s, 0))
    a = ap.parse_args()
    img = open(a.rom, 'rb').read()
    if a.start is not None and a.end is not None:
        ranges = [(a.start, a.end)]
    elif a.device:
        ranges = [PRESETS[a.device]]
    else:
        ranges = list(PRESETS.values())
    out = None
    for start, end in ranges:
        out = descramble(img, start, end)
        if all(ok for *_, ok in digest_status(out)) and digest_status(out):
            print('range %#x-%#x' % (start, end))
            break
    open(a.out, 'wb').write(out)
    st = digest_status(out)
    for e, s, en, ok in st:
        print('digest %#x (%#x-%#x): %s' % (e, s, en, 'matches' if ok else 'does NOT match'))
    return 0 if st and all(ok for *_, ok in st) else 1


if __name__ == '__main__':
    sys.exit(main())

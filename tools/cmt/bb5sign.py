#!/usr/bin/env python3
"""Check the BB5 signature chain of an N95 modem NOR image, offline, as the phone's boot chain does.

  python3 tools/cmt/bb5sign.py verify NOR.img [--device ID | --rkh HEX]
  python3 tools/cmt/bb5sign.py verify-ape APE_FLASH.img [--device ID] [--extra OFFSET ...]

The chain (RM-320, docs/research/n95-cmt-pc-port.md "Step 5") [V unless marked]:
- OTP: the root key hash (RKH, 16 bytes) = SHA-1 of KEYS key 0 (exponent, length word, modulus), first 16 bytes.
- KEYS (a sub-TOC partition): RSA public keys, each "03 00 00 00 | 00 00 40 00 | modulus (128 bytes, little-endian)"
  (exponent 3, RSA-1024); its own signature (by key 0) over everything before it.
- BB5 images (NOLO, UPDAPP, DSP0, MCUSW; header magic 0x809795a3): +0x04 = the KEYS key that signs the header,
  +0x18 = signed header length, signature at +0x350 over header[0:+0x18]; +0x1c entry offset, +0x20 last byte,
  +0x24 = SHA-1 of the image [entry, last + 1).
- PAPUBKEYS ("UPAP", "RAP Certificate 96 v1"): +0x0c key count, the PA root key list at +0x48 (144 bytes a key; its
  SHA-1 = the PAPUB ID a phone reports in 6F/84), signed by KEYS key 1 over everything before the signature.
Signatures: PKCS#1 v1.5 with SHA-1, the signature big-endian, e = 3.
The application side (verify-ape, its flash as the PC programs it: syborg-modem's model, pc-port "Step 6") has the
same chain with its own RKH (the profile's ape_root_key_hash): KEYS (two copies), BB5 images at the C0R's APE
record locations (X-LOADER and its spare, SOS+XZIP, SOS+UPDAPP, SOS+CORE, SOS+ROFS), PAPUBKEYS. SOS+CORE's header
has no image range (+0x20 = 0): only its header signature is checked [I how the core image is hashed].
What stays [I]: that the boot ROM holds nothing more than the RKH (KEYS key 0 is trusted by its hash), and what it
does on a failure (our stand-in: that bank is not bootable).
"""
import argparse, hashlib, os, struct, sys

HDR_MAGIC = 0x809795a3
SIG_OFF = 0x350
EXP3 = b'\x03\x00\x00\x00\x00\x00\x40\x00'
DIGESTINFO_SHA1 = bytes.fromhex('3021300906052b0e03021a05000414')
PKCS1_PREFIX = b'\x00\x01' + b'\xff' * (128 - 3 - len(DIGESTINFO_SHA1) - 20) + b'\x00' + DIGESTINFO_SHA1
IMAGES = ('NOLO', 'UPDAPP', 'DSP0', 'MCUSW')


def sha1(b):
    return hashlib.sha1(bytes(b)).digest()


def rsa_digest(sig, mod_le):
    """the SHA-1 a signature carries (PKCS#1 v1.5, e = 3), or None"""
    n = int.from_bytes(bytes(mod_le), 'little')
    s = int.from_bytes(bytes(sig), 'big')
    if not n or s >= n:
        return None
    m = pow(s, 3, n).to_bytes(128, 'big')
    return m[-20:] if m[:-20] == PKCS1_PREFIX else None


def keys_moduli(blk):
    """the KEYS block's moduli, in order (key 0 first)"""
    return [bytes(blk[o + 8:o + 136]) for o in range(0, min(len(blk), 0x400) - 135, 4) if bytes(blk[o:o + 8]) == EXP3]


def keys_rkh(blk):
    """the RKH that KEYS key 0 gives (its exponent, length word and modulus: KEYS[4:140])"""
    return sha1(blk[4:140])[:16]


def keys_signature(blk, mods):
    """offset of the KEYS block's self-signature (key 0 over all bytes before it), or None"""
    for o in range(0x100, len(blk) - 127, 4):
        d = rsa_digest(blk[o:o + 128], mods[0])
        if d and d == sha1(blk[:o]):
            return o
    return None


def check_image(img, h, mods):
    """(ok, reason) for the BB5 image whose header is at h"""
    if h + 0x400 > len(img):
        return False, 'outside the image'
    magic, key = struct.unpack_from('<II', img, h)
    if magic != HDR_MAGIC:
        return False, f'no BB5 header (magic {magic:08x})'
    signed, entry, last = struct.unpack_from('<III', img, h + 0x18)
    if key >= len(mods):
        return False, f'header names KEYS key {key}, KEYS has {len(mods)}'
    if not 0x40 <= signed <= SIG_OFF:
        return False, f'signed header length {signed:#x}'
    d = rsa_digest(img[h + SIG_OFF:h + SIG_OFF + 128], mods[key])
    if d is None or d != sha1(img[h:h + signed]):
        return False, 'header signature'
    if last == 0:
        return True, 'header ok (no image range in it: not hashed)'
    if entry >= last or h + last + 1 > len(img):
        return False, f'entry {entry:#x} / last {last:#x}'
    if sha1(img[h + entry:h + last + 1]) != bytes(img[h + 0x24:h + 0x38]):
        return False, 'image hash'
    return True, 'ok'


def check_papubkeys(blk, mods):
    """(ok, reason, PAPUB ID)"""
    if bytes(blk[:4]) != b'UPAP' or len(mods) < 2:
        return False, 'no UPAP block', None
    n = struct.unpack_from('<I', blk, 0x0c)[0]
    end = 0x48 + 144 * n
    if not 1 <= n <= 16 or end + 128 > len(blk):
        return False, f'key count {n}', None
    pid = sha1(blk[0x48:end])
    d = rsa_digest(blk[end:end + 128], mods[1])
    if d is None or d != sha1(blk[:end]):
        return False, 'signature', pid
    return True, 'ok', pid


def toc_entry(img, toc, name):
    for e in range(toc, toc + 0x1000, 0x20):
        off, size = struct.unpack_from('<iI', img, e)
        if off == -1:
            return None
        if bytes(img[e + 0x14:e + 0x20]).rstrip(b'\0') == name.encode():
            return toc + off, size
    return None


def verify_bank(img, sub, rkh):
    """the chain of the bank whose sub-TOC is at sub: {item: (ok, reason)} in boot order"""
    res = {}
    k = toc_entry(img, sub, 'KEYS')
    if not k:
        return {'KEYS': (False, 'no KEYS entry')}
    blk = img[k[0]:k[0] + k[1]]
    mods = keys_moduli(blk)
    if not mods:
        return {'KEYS': (False, 'no keys (erased?)')}
    if rkh is not None and keys_rkh(blk) != rkh:
        res['KEYS'] = (False, f'RKH {keys_rkh(blk).hex()} is not the OTP {rkh.hex()}')
        return res
    res['KEYS'] = (True, 'ok') if keys_signature(blk, mods) is not None else (False, 'self-signature')
    if not res['KEYS'][0]:
        return res
    for name in IMAGES:
        e = toc_entry(img, sub, name)
        res[name] = check_image(img, e[0], mods) if e else (False, 'no TOC entry')
    e = toc_entry(img, sub, 'PAPUBKEYS')
    if e:
        ok, why, pid = check_papubkeys(img[e[0]:e[0] + e[1]], mods)
        res['PAPUBKEYS'] = (ok, why + (f' (PAPUB ID {pid.hex()})' if pid else ''))
    return res


def banks(img, root=0x1000):
    """[(bank number, sub-TOC offset, valid SWBL)] from the root TOC"""
    t = toc_entry(img, root, 'TOC')
    out = []
    if not t:
        return out
    for i in range(8):
        v = struct.unpack_from('<i', img, t[0] + 4 * i)[0]
        if v == -1:
            break
        sub = t[0] + v
        out.append((i + 1, sub, 0 <= sub < len(img) - 0x20 and bytes(img[sub + 0x14:sub + 0x18]) == b'SWBL'))
    return out


def ape_layout(device=None):
    """(APE RKH, [(name, location)]) of the C0R's application-side signed records of that RKH"""
    import mmap
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
    import nor
    from fiasco import blocks
    rkh, _ = nor.ape_info(device)
    out = []
    with open(nor.device_c0r(device), 'rb') as f:
        m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        for pos, tag, d, name, size, loc, q in blocks(m):
            if tag in (0x27, 0x28) and len(d) > 32 and d[32] == 1 and d[:16] == rkh and (name, loc) not in out:
                out.append((name, loc))
    return rkh, out


def verify_ape(img, rkh, layout, extra=()):
    """{'NAME@loc': (ok, reason)}: KEYS (every copy; the first good one checks the rest), the BB5 images, PAPUBKEYS"""
    res, mods = {}, None
    for name, loc in layout:
        if name != 'KEYS':
            continue
        blk = img[loc:loc + 0x600]
        mk = keys_moduli(blk)
        if not mk:
            res[f'KEYS@{loc:#x}'] = (False, 'no keys (erased?)')
        elif rkh is not None and keys_rkh(blk) != rkh:
            res[f'KEYS@{loc:#x}'] = (False, 'RKH is not the APE OTP value')
        elif keys_signature(blk, mk) is None:
            res[f'KEYS@{loc:#x}'] = (False, 'self-signature')
        else:
            res[f'KEYS@{loc:#x}'] = (True, 'ok')
            mods = mods or mk
    if mods is None:
        return res
    for name, loc in list(layout) + [('image', o) for o in extra]:
        if name == 'PAPUBKEYS':
            ok, why, pid = check_papubkeys(img[loc:loc + 0x600], mods)
            res[f'{name}@{loc:#x}'] = (ok, why + (f' (PAPUB ID {pid.hex()})' if pid else ''))
        elif name not in ('KEYS', 'PRIMAPP', 'PASUBTOC') and loc != 0xffffffff:
            res[f'{name}@{loc:#x}'] = check_image(img, loc, mods)
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    v = sub.add_parser('verify')
    v.add_argument('nor')
    v.add_argument('--device')
    v.add_argument('--rkh')
    va = sub.add_parser('verify-ape')
    va.add_argument('img')
    va.add_argument('--device')
    va.add_argument('--extra', type=lambda x: int(x, 0), nargs='*', default=[],
                    help='more BB5 image offsets (images from other flash files: ROFX of a variant file)')
    a = ap.parse_args()
    if a.cmd == 'verify-ape':
        import mmap
        f = open(a.img, 'rb')
        img = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        rkh, layout = ape_layout(a.device)
        print(f'APE OTP RKH {rkh.hex() if rkh else "(none)"}')
        res = verify_ape(img, rkh, layout, a.extra)
        for k, (o, why) in res.items():
            print(f'  {k:22s} {"ok  " if o else "FAIL"} {why}')
        sys.exit(0 if res and all(r[0] for r in res.values()) else 1)
    img = open(a.nor, 'rb').read()
    rkh = bytes.fromhex(a.rkh) if a.rkh else None
    if rkh is None:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import nor
        rkh = nor.device_rkh(a.device)
    print(f'OTP RKH {rkh.hex() if rkh else "(none: not checked)"}')
    good = False
    for n, s, valid in banks(img):
        if not valid:
            print(f'bank {n} (sub-TOC {s:#x}): no SWBL sub-TOC')
            continue
        res = verify_bank(img, s, rkh)
        ok = all(r[0] for r in res.values()) and len(res) > 1
        good = good or ok
        print(f'bank {n} (sub-TOC {s:#x}): {"bootable" if ok else "NOT bootable"}')
        for k, (o, why) in res.items():
            print(f'  {k:10s} {"ok  " if o else "FAIL"} {why}')
    sys.exit(0 if good else 1)


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""List / extract files from a Symbian ROFS (or ROFx extension) image, or an EKA1-era ROLF image.

  rofs.py IMG                    list "<offset> <size> <path>" (ROFx entries whose data is in ROFS1: "rofs1@<off>")
  rofs.py IMG --extract PATH OUT extract one file (path match is case-insensitive, '/' separators)

ROLF (Sony Ericsson P910i, UIQ 2.1, Symbian 7.0 [verified on EAST-EMEA_Rolf_File]): the same header
layout and TRofsDir, but entries carry no UID block (name offset right after iStructSize) and each
entry starts on a 4-byte boundary (iStructSize does not include the padding).
"""
import argparse, struct


ENTRY_FMT = {False: (18, 1), True: (2, 4)}   # rolf -> (offset of the name-offset byte, entry alignment)


def entries(d, p, end, rolf=False):
    """(attributes, size, address, name) of the TRofsEntry records in d[p:end]"""
    eoff, align = ENTRY_FMT[rolf]
    while p < end:
        es = struct.unpack_from('<H', d, p)[0]
        if es == 0:
            break
        noff, att, fs, fa, attx, nl = struct.unpack_from('<BBIIBB', d, p + eoff)
        yield att, fs, fa, d[p + noff:p + noff + 2 * nl].decode('utf-16le')
        p = (p + es + align - 1) & ~(align - 1)


def walk(d, dir_off, path='', out=None, base=0, rolf=False):
    """Offsets inside the image are relative to the partition start; a ROFx extension image is
    placed at ROFS1's iMaxImageSize, so its offsets carry that base and we subtract it."""
    out = [] if out is None else out
    dir_off -= base
    if not 0 <= dir_off <= len(d) - 12:
        return out              # a ROFx directory kept in ROFS1 (N81 8GB 21.0.010): not in this image
    size, pad, first, fblock, fsize = struct.unpack_from('<HBBII', d, dir_off)
    for att, fs, fa, name in entries(d, dir_off + first, dir_off + size, rolf):    # sub-directories
        walk(d, fa, path + name + '/', out, base, rolf)
    if fblock < base:
        return out              # the file block lives in ROFS1 too
    p = fblock - base
    for att, fs, fa, name in entries(d, p, min(p + fsize, len(d)), rolf):          # files
        out.append((fa, fs, path + name))   # partition-relative
    return out


def entry(d, want, dir_off=None, path='', base=0):
    """offset (in the image) of the directory entry (TRofsEntry) of file `want`, or None. base: a ROFx
    extension's address base (files()), whose directory addresses count from ROFS1's iMaxImageSize"""
    if dir_off is None:
        dir_off = struct.unpack_from('<I', d, 8)[0]
    want = want.lower().strip('/')
    dir_off -= base
    size, pad, first, fblock, fsize = struct.unpack_from('<HBBII', d, dir_off)
    fblock -= base
    p, end = dir_off + first, dir_off + size
    while p < end:
        es = struct.unpack_from('<H', d, p)[0]
        if es == 0:
            break
        noff, att, fs, fa, attx, nl = struct.unpack_from('<BBIIBB', d, p + 18)
        name = d[p + noff:p + noff + 2 * nl].decode('utf-16le')
        hit = entry(d, want, fa, path + name + '/', base)
        if hit is not None:
            return hit
        p += es
    p, end = fblock, fblock + fsize
    while p < end:
        es = struct.unpack_from('<H', d, p)[0]
        if es == 0:
            break
        noff, att, fs, fa, attx, nl = struct.unpack_from('<BBIIBB', d, p + 18)
        name = d[p + noff:p + noff + 2 * nl].decode('utf-16le')
        if (path + name).lower() == want:
            return p
        p += es
    return None


def files(d):
    if d[:4] == b'ROLF':
        return 0, walk(d, struct.unpack_from('<I', d, 8)[0], rolf=True)
    if d[:4] not in (b'ROFS', b'ROFx'):
        raise SystemExit('not a ROFS image')
    tree_off = struct.unpack_from('<I', d, 8)[0]
    # ROFx: offsets count from ROFS1's iMaxImageSize, the tree right after the header (iHeaderSize at +4);
    # the image may be larger than that base (N81 8GB 21.0.010: 0x21d04b0 bytes, base 0x2030000)
    hsize = d[4]
    if d[:4] == b'ROFx' and tree_off > hsize and (tree_off - hsize) & 0xfff == 0:
        base = tree_off - hsize
    else:
        base = tree_off & ~0xfff if tree_off >= len(d) else 0
    return base, walk(d, tree_off, base=base)


# ------------------------------------------------------------------ adding files (a new directory region)
#
# The directory of a ROFS image (rofsbuild r_rofs.cpp / r_build.cpp; read by f32 srofs dircache.cpp): the header's
# iDirTreeOffset/iDirTreeSize name the region of directory blocks, iDirFileEntriesOffset/iDirFileEntriesSize the
# region of file blocks. A directory block: TRofsDir {u16 iStructSize, u8 pad, u8 iFirstEntryOffset (12), u32
# iFileBlockAddress, u32 iFileBlockSize}, then its sub-directory entries (TRofsEntry, each padded to 4 bytes);
# iStructSize ends there; after it u16 dir count, u16 file count, then u16 offsets in words, the sub-directories'
# (from the directory block) sorted by name, then the files' (from the file block) sorted by name: the file server
# finds names by binary search over these, folding A-Z to a-z. A file block: the files' TRofsEntry records.
# TRofsEntry: u16 iStructSize, 16 bytes UIDs, u8 iNameOffset, u8 iAtt, u32 iFileSize, u32 iFileAddress, u8
# iAttExtra, u8 iNameLength, UTF-16 name; a sub-directory's iFileAddress/iFileSize are its block's address and
# iStructSize.
# add_files() keeps every file's data where it is, appends the new files' data, and writes a new directory region
# (tree + file blocks, the same layout) after it; the header points at the new region, the old one stays unused.

ENTRY_HDR = 30          # bytes before the name (KRofsEntryHeaderSize)
DIR_HDR = 12            # KRofsDirHeaderSize


def _fold(name):
    return ''.join(chr(ord(c) + 32) if 'A' <= c <= 'Z' else c for c in name)


def _parse_entry(d, p):
    es = struct.unpack_from('<H', d, p)[0]
    uids = d[p + 2:p + 18]
    noff, att, fs, fa, attx, nl = struct.unpack_from('<BBIIBB', d, p + 18)
    return es, {'uids': uids, 'att': att, 'size': fs, 'addr': fa, 'attx': attx,
                'name': d[p + noff:p + noff + 2 * nl].decode('utf-16le')}


def parse_tree(d):
    """the directory of a ROFS image as nested dicts {'entry', 'dirs': [...], 'files': [...]}"""
    if d[:4] != b'ROFS':
        raise ValueError('not a ROFS image (ROFx extensions are not supported here)')

    def walk(off, entry):
        size, pad, first, fblock, fsize = struct.unpack_from('<HBBII', d, off)
        node = {'entry': entry, 'dirs': [], 'files': []}
        p = off + first
        while p < off + size:
            es, e = _parse_entry(d, p)
            if es == 0:
                break
            node['dirs'].append(walk(e['addr'], e))
            p += es
        p, end = fblock, fblock + fsize
        while fsize and p < end:
            es, e = _parse_entry(d, p)
            if es == 0:
                break
            node['files'].append(e)
            p += es
        return node
    return walk(struct.unpack_from('<I', d, 8)[0], None)


def _entry_bytes(e, fill):
    name = e['name'].encode('utf-16le')
    n = ENTRY_HDR + len(name)
    n += (4 - n) & 3
    b = bytearray(fill * n)
    uids = (bytes(e['uids']) + fill * 16)[:16]
    struct.pack_into('<H', b, 0, n)
    b[2:18] = uids
    struct.pack_into('<BBIIBB', b, 18, ENTRY_HDR, e['att'], e['size'], e['addr'], e['attx'], len(e['name']))
    b[ENTRY_HDR:ENTRY_HDR + len(name)] = name
    return bytes(b)


def serialize_tree(root, at, fill=b'\xff'):
    """(bytes, tree size, files size) of a directory region placed at image offset `at`"""
    dirs = []

    def order(node):            # depth first, as rofsbuild places them
        dirs.append(node)
        for c in node['dirs']:
            order(c)
    order(root)
    def span(start, entries):   # rofsbuild: pad to a word before each entry, the last one counted unpadded
        n = start
        for e in entries:
            n += (4 - n) & 3
            n += ENTRY_HDR + 2 * len(e['name'])
        return n
    for n in dirs:              # sizes
        n['_raw'] = span(DIR_HDR, [c['entry'] for c in n['dirs']])
        offs = 4 + 2 * (len(n['dirs']) + len(n['files']))
        blk = n['_raw'] + offs + offs % 4
        n['_blk'] = blk + ((4 - blk) & 3)
        n['_fblk'] = span(0, n['files'])
    pos = at
    for n in dirs:
        n['_pos'] = pos
        pos += n['_blk']
    tree = pos - at
    for n in dirs:
        n['_fpos'] = pos if n['files'] else 0
        pos += n['_fblk'] + ((4 - n['_fblk']) & 3)
    files = pos - at - tree
    out = bytearray(fill * (pos - at))
    for n in dirs:
        o = n['_pos'] - at
        struct.pack_into('<HBBII', out, o, n['_raw'], fill[0], DIR_HDR, n['_fpos'], n['_fblk'])
        p, dir_offs = o + DIR_HDR, []
        for c in n['dirs']:
            e = _entry_bytes(dict(c['entry'], addr=c['_pos'], size=c['_raw']), fill)
            dir_offs.append((_fold(c['entry']['name']), (p - o) >> 2))
            out[p:p + len(e)] = e
            p += len(e)
        fp, file_offs = n['_fpos'] - at, []
        for f in n['files']:
            e = _entry_bytes(f, fill)
            file_offs.append((_fold(f['name']), (fp - (n['_fpos'] - at)) >> 2))
            out[fp:fp + len(e)] = e
            fp += len(e)
        arr = [len(n['dirs']), len(n['files'])] + [w for _, w in sorted(dir_offs)] + [w for _, w in sorted(file_offs)]
        if max(arr, default=0) > 0xffff:
            raise ValueError('directory too large for 16-bit offsets')
        struct.pack_into('<%dH' % len(arr), out, o + n['_raw'], *arr)
    for n in dirs:
        for k in ('_raw', '_blk', '_fblk', '_pos', '_fpos'):
            n.pop(k, None)
    return bytes(out), tree, files


def add_files(data, new_files):
    """a copy of ROFS image `data` with `new_files` ({path: bytes}) added; a path that exists is an error.
    Directories are created as needed; new entries take iAtt/iAttExtra from the image's first file entry."""
    d = bytearray(data)
    root = parse_tree(bytes(d))
    proto = None

    def first_file(n):
        if n['files']:
            return n['files'][0]
        for c in n['dirs']:
            f = first_file(c)
            if f:
                return f
    proto = first_file(root) or {'att': 0x01, 'attx': 0xff}
    dproto = (root['dirs'][0]['entry'] if root['dirs'] else {'att': 0x10, 'attx': 0xff, 'uids': b'\xff' * 16})
    for path, body in sorted(new_files.items()):
        parts = path.strip('/').split('/')
        node = root
        for part in parts[:-1]:
            hit = [c for c in node['dirs'] if _fold(c['entry']['name']) == _fold(part)]
            if hit:
                node = hit[0]
            else:
                c = {'entry': {'uids': dproto['uids'], 'att': dproto['att'], 'attx': dproto['attx'], 'size': 0,
                               'addr': 0, 'name': part}, 'dirs': [], 'files': []}
                node['dirs'].append(c)
                node = c
        leaf = parts[-1]
        if any(_fold(f['name']) == _fold(leaf) for f in node['files']):
            raise ValueError('%s is already in the image (replace it instead)' % path)
        at = (len(d) + 3) & ~3
        d += b'\0' * (at - len(d)) + body
        node['files'].append({'uids': bytes(body[:16]), 'att': proto['att'], 'attx': proto['attx'],
                              'size': len(body), 'addr': at, 'name': leaf})
    at = (len(d) + 3) & ~3
    region, tree, files = serialize_tree(root, at)
    d += b'\0' * (at - len(d)) + region
    struct.pack_into('<IIII', d, 8, at, tree, at + tree, files)
    struct.pack_into('<I', d, 36, len(d))
    if len(d) > struct.unpack_from('<I', d, 44)[0]:
        raise ValueError('the image grows past its iMaxImageSize')
    return bytes(d)


def lookup(d, path):
    """(size, address) of a file found the file server's way (binary search over the sorted offsets), or None"""
    off = struct.unpack_from('<I', d, 8)[0]
    parts = path.strip('/').split('/')

    def bsearch(n, getter, name):
        lo, hi = 0, n - 1
        while lo <= hi:
            mid = (lo + hi) >> 1
            p = getter(mid)
            _, e = _parse_entry(d, p)
            a, b = _fold(name), _fold(e['name'])
            if a == b:
                return e
            if (a > b) - (a < b) < 0:
                hi = mid - 1
            else:
                lo = mid + 1
        return None
    for i, part in enumerate(parts):
        size, pad, first, fblock, fsize = struct.unpack_from('<HBBII', d, off)
        ndir, nfile = struct.unpack_from('<HH', d, off + size)
        arr = off + size + 4
        if i < len(parts) - 1:
            e = bsearch(ndir, lambda k: off + 4 * struct.unpack_from('<H', d, arr + 2 * k)[0], part)
            if not e:
                return None
            off = e['addr']
        else:
            e = bsearch(nfile, lambda k: fblock + 4 * struct.unpack_from('<H', d, arr + 2 * (ndir + k))[0], part)
            return (e['size'], e['addr']) if e else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('img')
    ap.add_argument('--extract', nargs=2, metavar=('PATH', 'OUT'))
    a = ap.parse_args()
    d = open(a.img, 'rb').read()
    base, fl = files(d)
    if a.extract:
        want = a.extract[0].lower().strip('/')
        hit = [f for f in fl if f[2].lower() == want]
        if not hit:
            raise SystemExit('not found: ' + want)
        fa, fs, p = hit[0]
        if fa < base:
            raise SystemExit('%s: data lives in ROFS1 at 0x%x (ROFx reuses it); extract from rofs1.img' % (p, fa))
        fa -= base
        open(a.extract[1], 'wb').write(d[fa:fa + fs])
        print('%s: %d bytes from 0x%x' % (p, fs, fa))
        return
    for fa, fs, p in fl:
        where = '0x%08x' % (fa - base) if fa >= base else 'rofs1@%x' % fa
        print('%-14s %8d %s' % (where, fs, p))


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""The PC side of the N8's (RAPU, BB5) USB flash route, against the emulated boot ROM (probe.py --usb SOCK, map line
"usbrom"; docs/research/n8-usb-flash.md). Uses Nokia's BB5 flash programs from a service tool's Flash folder
(RAPUv11_2nd.fg = the secondary boot, RAPUv11_XSR17_alg.fg = the flash algorithm; not in this repository).

  n8usb.py SOCK boot [--fg-dir DIR]      boot ROM -> 2nd -> its queries -> load and start the algorithm

Transport: endpoint-0 control transfers; on the socket u16 LE length + setup packet (8) + OUT data, answered by
u16 LE length + status (0 done, 1 stall) + IN data. Requests [V ids: Phoenix ta_adl2_impl FUN_10022755 and the
2nd's USB callback]: boot ROM 0x59 wait, 0x56 configuration (IN), 0x57 load the 2nd (4 KB chunks, wValue 1 = more);
then 0x60 (OUT) and 0x61 (IN) carry the 2nd's and the algorithm's message frames.

.fg files [V: every frame's checksum]: byte 0 = B0 (2nd) / B1 (algorithm), BE32 header length, BE32, TLVs; after
5 + header length: the 2nd's image (its TOC: KEYS, SILO, ...) / the algorithm's message frames
    frame = cmd, n, n x {id, len, data}, checksum (0xff - sum of the bytes after cmd)
with raw data after a frame whose sub-block 0x17 (BE length at data+6, address at +10) or 0x27/0x28 (length at
data+0x25, address at +0x29) says so. Per root key: the 2nd's header holds a KEYS block and a SILO header for each
key; the algorithm has a PASUBTOC and an ALG header per key (sub-block data starts with the key's 20-byte hash,
whose first 16 bytes are the root key hash). The phone's root key hash comes in the 0x56 answer (type 0x14).
"""
import argparse, hashlib, os, socket, struct, sys, time

# N8USB_FG_DIR: another copy, e.g. Phoenix's files rebuilt from a capture (fg_from_capture.py)
FG_DIR = os.environ.get('N8USB_FG_DIR') or os.path.expanduser('~/Documents/nokia_tool/Flash')
SECOND, ALG = 'RAPUv11_2nd.fg', 'RAPUv11_XSR17_alg.fg'
EXP3 = bytes([3, 0, 0, 0, 0, 0, 0x40, 0])
HDR_MAGIC = struct.pack('<I', 0x809795a3)
ALIVE = bytes.fromhex('37786200')


class Dev:
    def __init__(self, path, timeout=10.0):
        self.s = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try:
                self.s.connect(path)
                break
            except OSError:
                time.sleep(0.1)
        else:
            raise SystemExit(f'no boot ROM on {path}')
        self.timeout = timeout

    def ctrl(self, rtype, req, value=0, index=0, data=b'', length=0, timeout=None):
        """one control transfer: (status, IN data); status None = no answer in time"""
        n = len(data) if not rtype & 0x80 else length
        setup = struct.pack('<BBHHH', rtype, req, value, index, n)
        self.s.sendall(struct.pack('<H', 8 + len(data)) + setup + data)
        self.s.settimeout(timeout or self.timeout)
        try:
            h = self._read(2)
            body = self._read(struct.unpack('<H', h)[0])
        except socket.timeout:
            return None, b''
        return body[0], body[1:]

    def _read(self, n):
        b = b''
        while len(b) < n:
            c = self.s.recv(n - len(b))
            if not c:
                raise SystemExit('boot ROM closed the connection')
            b += c
        return b

    def out(self, req, data=b'', value=0):
        return self.ctrl(0x40, req, value, 0, data)[0]

    def inp(self, req, length=0x1000, timeout=None, value=0):
        return self.ctrl(0xc0, req, value, 0, b'', length, timeout)

    def answer(self, timeout=60.0):
        """the algorithm's answer to the last frame: one 0x61 read, NAKed by the ROM until the algorithm sends (as a
        USB host retries a NAKed IN); None after timeout seconds"""
        st, b = self.inp(0x61, 0x1000, timeout=timeout)
        return b if st == 0 else None

    def request(self, f, data=b'', timeout=60.0):
        """a frame (and its raw data in the same transfer, after the frame padded to 4 bytes [V: FUN_1000f296]),
        then its answer"""
        if self.out(0x60, f + (b'\0' * (-len(f) % 4) + data if data else b'')) != 0:
            return None
        return self.answer(timeout)

    def send_big(self, req, data, chunk=0x1000):
        """data in chunks, wValue 1 while more follows [V: Phoenix FUN_10024326]"""
        for o in range(0, len(data), chunk) or [0]:
            st = self.out(req, data[o:o + chunk], 1 if o + chunk < len(data) else 0)
            if st != 0:
                return st
        return 0


def frame(cmd, sbs):
    b = bytes([cmd, len(sbs)]) + b''.join(bytes([i, len(d)]) + d for i, d in sbs)
    return b + bytes([(0xff - sum(b[1:])) & 0xff])


def frames(d, p):
    """[(offset, cmd, [(id, data)], checksum ok, (address, raw) or None, frame bytes)]"""
    out = []
    while p < len(d):
        n = d[p + 1]
        q = p + 2
        sbs = []
        for _ in range(n):
            sbs.append((d[q], d[q + 2:q + 2 + d[q + 1]]))
            q += 2 + d[q + 1]
        ok = (0xff - sum(d[p + 1:q])) & 0xff == d[q]
        q += 1
        fb = d[p:q]
        raw = None
        for sid, data in sbs:
            if sid == 0x17:
                ln, ad = struct.unpack_from('>II', data, 6)
            elif sid in (0x27, 0x28):
                ln, ad = struct.unpack_from('>II', data, 0x25)
            else:
                continue
            raw = (ad, d[q:q + ln])
            q += ln
        out.append((p, d[p], sbs, ok, raw, fb))
        p = q
    return out


def fg_body(d):
    return 5 + struct.unpack_from('>I', d, 1)[0]


def fg_tlvs(d):
    """the header TLVs from offset 9 (count = BE32 at 5)"""
    out, p = [], 9
    for _ in range(struct.unpack_from('>I', d, 5)[0]):
        out.append((d[p], d[p + 2:p + 2 + d[p + 1]]))
        p += 2 + d[p + 1]
    return out


def toc(img, name):
    for e in range(0, 0x1000, 0x20):
        off, size = struct.unpack_from('<II', img, e)
        if off == 0xffffffff:
            break
        if img[e + 0x14:e + 0x20].rstrip(b'\0') == name.encode():
            return off, size
    raise SystemExit(f'2nd image: no {name} in its TOC')


def key_record(d, end, tag, rkh):
    """a per-key record of the secondary boot's header: tag (0xE4 KEYS, 0xE5 SILO certificate), BE16 length, the
    key's 20-byte hash, the data [V: RAPUv11_2nd.fg]; the data for root key hash rkh, or None"""
    o = 9
    while o + 23 <= end:
        if d[o] == tag:
            ln = struct.unpack_from('>H', d, o + 1)[0]
            if 20 <= ln and o + 3 + ln <= end and d[o + 3:o + 19] == rkh:
                return d[o + 23:o + 3 + ln]
        o += 1
    return None


def second_image(d, rkh):
    """the 2nd as it sits at 0x30000300, with the KEYS and the SILO header for root key hash rkh: only the records'
    data is copied, the rest of the KEYS area stays as in the file (0xff). Bug fixed (2026-11-26, a real N8 did not
    start it): 0x580 bytes (the TOC's KEYS size) were copied, the last 0x3c of them the next key's record"""
    body = fg_body(d)
    img = bytearray(d[body:])
    ko, kn = toc(img, 'KEYS')
    so, sn = toc(img, 'SILO')
    keys, silo = key_record(d, body, 0xe4, rkh), key_record(d, body, 0xe5, rkh)
    if keys is None or silo is None:
        raise SystemExit(f'2nd: no KEYS/SILO for root key hash {rkh.hex()}')
    if len(keys) > kn or keys[4:12] != EXP3 or hashlib.sha1(keys[4:140]).digest()[:16] != rkh or silo[:4] != HDR_MAGIC:
        raise SystemExit('2nd: the key records do not look right')
    img[ko:ko + len(keys)] = keys
    img[so:so + len(silo)] = silo
    ver = [x for i, x in fg_tlvs(d) if i == 0xd8]
    if ver and struct.unpack('>H', ver[0][:2])[0] > 0x1ff:
        usb_media(img)
    return bytes(img)


def usb_media(img):
    """Phoenix's media bytes for a USB boot of ASIC 0 [V: ta_adl2_impl FUN_1000b4bb, files of version > 0x1ff]:
    "BOOT_MEDIAX" -> "BOOT_MEDIA1" (1 = USB) and the TOC name "SILO" -> "ULO\\0" (what the boot ROM starts over USB).
    Bug fixed (2026-11-26, a real N8 did not start the 2nd): both were sent as in the file"""
    for pat, new in ((b'BOOT_MEDIAX', b'BOOT_MEDIA1'), (b'SILO', b'ULO\0')):
        o = img.find(pat)
        while o >= 0:
            img[o:o + len(pat)] = new
            o = img.find(pat, o + 1)


def alg_frames(d, rkh):
    """the algorithm's frames for root key hash rkh (the per-key ones only for that key)"""
    sel = []
    for f in frames(d, fg_body(d)):
        _, cmd, sbs, ok, raw, fb = f
        if not ok:
            raise SystemExit(f'algorithm frame at {f[0]:#x}: checksum')
        keyed = [x for i, x in sbs if i in (0x27, 0x28)]
        if keyed and keyed[0][:16] != rkh:
            continue
        sel.append(f)
    return sel


def xor16(data):
    """the data check of sub-block 0x17: XOR of the big-endian 16-bit words [V: every .fpsx T-block]"""
    x = 0
    for (w,) in struct.iter_unpack('>H', data + b'\0' * (len(data) & 1)):
        x ^= w
    return x


def split_data_frame(sbs, raw, piece=0x10000):
    """a data frame (sub-block 0x17) as 'V' frames of at most piece bytes, with their address, length and check redone"""
    sid, sd = sbs[0]
    ad, data = raw
    out = []
    for o in range(0, len(data), piece):
        part = data[o:o + piece]
        nd = sd[:3] + struct.pack('>H', xor16(part)) + sd[5:6] + struct.pack('>II', len(part), ad + o)
        out.append((frame(0x56, [(sid, nd)]), part))
    return out


def status(dev, timeout=600.0):
    """STATUS ('R', 0x52) until the algorithm is idle: (ok, sub-block id, data); the algorithm runs a 'P' or data
    frame in its flash task and answers STATUS at once [V: runs]: 0x15 = done/OK, 0x16 = error (code, address)"""
    b = dev.request(frame(0x52, []), timeout=timeout)
    if not b or b[0] != 0xc2 or b[1] < 1:
        return False, None, b
    return b[2] == 0x15, b[2], b[4:4 + b[3]]


def flash_frames(path, rkh):
    """an .fpsx as the frames a flash sends: data ('T', sub-block 0x17) and the records for root key hash rkh (']',
    sub-blocks 0x27/0x28: the first 16 bytes of the key hash) [V: every frame's checksum]"""
    d = open(path, 'rb').read()
    out = []
    for f in frames(d, fg_body(d)):
        _, cmd, sbs, ok, raw, fb = f
        if not ok:
            raise SystemExit(f'{path}: frame at {f[0]:#x}: checksum')
        keyed = [x for i, x in sbs if i in (0x27, 0x28)]
        if keyed and keyed[0][:16] != rkh:
            continue
        out.append(f)
    return out


def header_records(path):
    """the records in an .fpsx header after its TLVs: [(cmd, [(sub-block id, data)])], laid out as frames (their
    last byte is not a frame checksum) [V: RM-596 111.040 core: 'R' {0x2f: partition table}, 'O' {0x12: erase
    ranges, 0x19: a partition format}]"""
    d = open(path, 'rb').read(0x10000)
    end, p = fg_body(d), 9
    for _ in range(struct.unpack_from('>I', d, 5)[0]):
        if d[p] in (0x52, 0x4f):
            break
        p += 2 + d[p + 1]
    out = []
    while p + 2 < end and d[p] in (0x52, 0x4f):
        n, q, sbs = d[p + 1], p + 2, []
        for _ in range(n):
            sbs.append((d[q], d[q + 2:q + 2 + d[q + 1]]))
            q += 2 + d[q + 1]
        out.append((d[p], sbs))
        p = q + 1
    return out


def partition_table(path):
    """the N8 partition table of an .fpsx header (sub-block 0x2f {00, dev 3, 0, global 8, count, 16-byte entries
    {id, attr, start, length} in bytes}) as XSR entries {id, attr, first block, blocks} [V layout: the 111.040 core
    file; I: that the phone's BML holds this table]"""
    for cmd, sbs in header_records(path):
        for sid, data in sbs:
            if sid == 0x2f:
                n = struct.unpack_from('>I', data, 11)[0]
                return [(i, a, s // 0x20000, ln // 0x20000)
                        for i, a, s, ln in (struct.unpack_from('>IIII', data, 15 + 16 * k) for k in range(n))]
    return None


def parse_config(b):
    """the boot ROM's 0x56 answer: a frame {0x60, n, n x {type, len, ASIC index, value}, checksum} [V: a real N8,
    2026-11-26; Phoenix FUN_10044e3b], or plain TLVs (the emulated ROM before); {type: value}"""
    if len(b) >= 3:
        t, p, ok = {}, 2, True
        for _ in range(b[1]):
            if p + 2 > len(b) or b[p + 1] < 1 or p + 2 + b[p + 1] > len(b):
                ok = False
                break
            t.setdefault(b[p], b[p + 3:p + 2 + b[p + 1]])
            p += 2 + b[p + 1]
        if ok and len(t.get(0x14, b'')) == 16:
            return t
    t, p = {}, 0
    while p + 2 <= len(b):
        t.setdefault(b[p], b[p + 2:p + 2 + b[p + 1]])
        p += 2 + b[p + 1]
    return t


def boot(dev, fg_dir, log=print):
    """boot ROM -> 2nd (ALIVE) -> its queries -> the algorithm loaded and started; returns a dict of what came back"""
    res = {}
    for _ in range(120):                        # 0x59 every 500 ms for up to 60 s [V: Phoenix]
        if dev.out(0x59) == 0:
            break
        time.sleep(0.5)
    else:
        raise SystemExit('boot ROM: no answer to 0x59')
    st, cfg = dev.inp(0x56, 0x100)
    t = parse_config(cfg)
    rkh, asic = t.get(0x14), t.get(0x01)
    log(f'boot ROM: ASIC id {asic.hex() if asic else "?"}, root key hash {rkh.hex() if rkh else "?"}')
    res['config'] = t
    d2 = open(os.path.join(fg_dir, SECOND), 'rb').read()
    da = open(os.path.join(fg_dir, ALG), 'rb').read()
    ids = [x for i, x in fg_tlvs(da) if i == 0xd4][0]
    entries = [ids[1 + k:1 + k + ids[0]] for k in range(0, len(ids) - 1, ids[0])]
    res['asic_listed'] = bool(asic) and any(e[2:] == asic or e in asic for e in entries)
    log(f'ASIC id {"in" if res["asic_listed"] else "NOT in"} the files\' list (D4)')
    img = second_image(d2, rkh)
    st = dev.send_big(0x57, img)
    log(f'2nd: {len(img)} bytes sent with 0x57: {"ok" if st == 0 else "REFUSED"}')
    res['2nd_loaded'] = st == 0
    if st != 0:
        return res
    for i in range(20):                         # 0x61 polled for ALIVE [V: Phoenix, 2nd revision >= 0x300]
        st, b = dev.inp(0x61, 0x1000, timeout=2)
        if b[:4] == ALIVE:
            log(f'2nd ALIVE after {i + 1} read(s)')
            res['alive'] = True
            break
    else:
        log('2nd: no ALIVE')
        return res

    def ask(f, what):
        if dev.out(0x60, f) != 0:
            log(f'{what}: request not taken')
            return None
        st, b = dev.inp(0x61, 0x1000, timeout=5)
        log(f'{what}: {b.hex() if b else "no answer"}')
        return b
    res['Y'] = ask(frame(0x59, [(0x3e, b'')]), "'Y' transmission types")
    # Phoenix's 'f' carries {31: 00, RAM in MB BE16} [V: USB capture of Phoenix on a real N8, 2026-11-26]
    res['f'] = ask(frame(0x66, [(0x31, b'\x00\x01\x00')]), "'f' memory configuration")
    n = 0
    for _, cmd, sbs, ok, raw, fb in alg_frames(da, rkh):
        if dev.out(0x60, fb) != 0:
            raise SystemExit(f'algorithm frame {cmd:#x}: not taken')
        if raw and dev.send_big(0x60, raw[1]) != 0:
            raise SystemExit(f'algorithm data for {raw[0]:#x}: not taken')
        n += 1
    log(f'algorithm: {n} frames loaded')
    fbt = [x for i, x in fg_tlvs(da) if i == 0xfb][0]
    # 'S' {3A: the FB start record padded to 18 bytes} [V: Phoenix's RESTART_BB5 in the real-N8 capture; the 2nd takes
    # 0x3A and 0xFB alike]
    st = dev.out(0x60, frame(0x53, [(0x3a, fbt[:18].ljust(18, b'\0'))]))
    log(f"'S' 3A (start the algorithm): {'sent' if st == 0 else 'not taken'}")
    res['started'] = st == 0
    return res


def flash(dev, paths, rkh, log=print, prepare=False):
    """the whole flash after boot(): 'P' 3C (the NAND: full erase and format), then every frame of the .fpsx files
    as 'V' frames (data in 64 KB pieces), STATUS after each; returns (frames, bytes, errors)"""
    errors = []
    if prepare:     # the dead-phone way: erase every good block and format with the algorithm's default table
        dev.out(0x60, frame(0x50, [(0x3c, bytes([0, 3, 0]))]))
        ok, sid, d = status(dev)
        log(f"'P' 3C (erase all, default format): {'ok' if ok else 'ERROR ' + (d.hex() if d else '-')}")
        if not ok:
            errors.append(('prepare', d))
    for path in paths:  # each file's erase ranges (and partition format) from its header, as a 'P' frame
        for cmd, sbs in header_records(path):
            sel = [(i, x) for i, x in sbs if i in (0x12, 0x19)]
            if sel:
                dev.out(0x60, frame(0x50, sel))
                ok, sid, d = status(dev)
                log(f"{os.path.basename(path)}: 'P' {' '.join(f'{i:02x}' for i, _ in sel)}: "
                    f"{'ok' if ok else 'ERROR ' + (d.hex() if d else '-')}")
                if not ok:
                    errors.append((path, 'header', d))
    nf = nb = 0
    for path in paths:
        t0 = time.time()
        for _, cmd, sbs, ok, raw, fb in flash_frames(path, rkh):
            parts = split_data_frame(sbs, raw) if sbs[0][0] == 0x17 else [(bytes([0x56]) + fb[1:], raw[1] if raw else b'')]
            for fv, data in parts:
                if dev.send_big(0x60, fv + (b'\0' * (-len(fv) % 4) + data if data else b'')) != 0:
                    errors.append((path, raw[0] if raw else None, 'not taken'))
                    continue
                ok, sid, d = status(dev)
                if not ok:
                    errors.append((path, raw[0] if raw else None, d.hex() if d else None))
                nf += 1
                nb += len(data)
        log(f'{os.path.basename(path)}: {nf} frames, {nb:#x} bytes so far, {time.time() - t0:.0f} s, {len(errors)} errors')
    return nf, nb, errors


def check(image, paths, rkh):
    """the saved OneNAND (probe.py --onenand-save) against the files: every data frame's bytes at its address
    (the algorithm writes NAND byte addresses one to one while there are no bad blocks [V: runs]); (same, differ)"""
    with open(image, 'rb') as f:
        img = f.read()
    same, differ = 0, []
    for path in paths:
        for _, cmd, sbs, ok, raw, fb in flash_frames(path, rkh):
            if not raw:
                continue
            ad, data = raw
            if img[ad:ad + len(data)] == data:
                same += 1
            else:
                differ.append((os.path.basename(path), ad, len(data)))
    return same, differ


def judge(image, secs=70, log=print):
    """the N8 as after a power cycle from this OneNAND image: the probe's boot chain (tools/cmt/n8-cmt.map: ADA from
    build/n8-cmt/ADA.part [the boot ROM's own load of ADA is not emulated], then NLoader and everything it loads from
    the image) until "Start SOS"; returns (verdict, the loader's last trace lines)"""
    import subprocess, tempfile, shutil
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    out = tempfile.mkdtemp(prefix='n8judge-')
    try:
        subprocess.run([sys.executable, os.path.join(root, 'tools', 'cmt', 'probe.py'), '--cpu', 'arm1176', '--boot',
                        'map', '--map', os.path.join(root, 'tools', 'cmt', 'n8-cmt.map'), '--entry', '0x300003d0',
                        '--onenand-image', os.path.abspath(image), '--out', out, '--secs', str(secs)],
                       capture_output=True, text=True, timeout=secs * 4 + 120, cwd=root)
        xti = subprocess.run([sys.executable, os.path.join(root, 'tools', 'cmt', 'xti.py'),
                              os.path.join(out, 'access.log.stream')], capture_output=True, text=True).stdout
    finally:
        shutil.rmtree(out, True)
    lines = [l for l in xti.splitlines() if l.strip()]
    if 'Start SOS at' in xti:
        v = 'starts the software (NLoader: "Start SOS")'
    elif 'Startup mode : Update' in xti:
        v = 'update mode'
    elif lines:
        v = 'stops in the loader'
    else:
        v = 'nothing runs'
    return v, lines[-6:]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('sock')
    ap.add_argument('cmd', choices=('boot', 'flash', 'check', 'image', 'judge'))
    ap.add_argument('files', nargs='*', help='flash/check: .fpsx files (core first); check: the image is SOCK')
    ap.add_argument('--fg-dir', default=FG_DIR)
    ap.add_argument('--rkh', help='check: the root key hash (flash takes it from the boot ROM)')
    a = ap.parse_args()
    if a.cmd == 'image':
        # a phone's OneNAND for the bench: SOCK = the image to start from (build/n8-cmt/onenand.img), files[0] =
        # the core .fpsx whose partition table its BML format gets, files[1] = the output
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import bml
        img = bytearray(open(a.sock, 'rb').read())
        spare = bytearray(open(a.sock + '.spare', 'rb').read())
        parts = partition_table(a.files[0])
        bml.format_reservoir(img, spare, parts=parts)
        open(a.files[1], 'wb').write(img)
        open(a.files[1] + '.spare', 'wb').write(spare)
        print(f'{a.files[1]}: partitions {parts}')
        return
    if a.cmd == 'judge':
        v, tail = judge(a.sock)
        print(v)
        print('\n'.join('  ' + l for l in tail))
        sys.exit(0 if v.startswith('starts') else 1)
    if a.cmd == 'check':
        same, differ = check(a.sock, a.files, bytes.fromhex(a.rkh))
        print(f'{same} data frames in place, {len(differ)} differ: {differ[:8]}')
        sys.exit(1 if differ else 0)
    dev = Dev(a.sock)
    res = boot(dev, a.fg_dir)
    if a.cmd == 'flash' and res.get('started'):
        print('algorithm ALIVE' if dev.answer(30) == ALIVE else 'no ALIVE from the algorithm')
        nf, nb, errors = flash(dev, a.files, res['config'][0x14])
        print(f'flash: {nf} frames, {nb:#x} bytes, errors: {errors[:8]}')


if __name__ == '__main__':
    main()

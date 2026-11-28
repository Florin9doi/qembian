#!/usr/bin/env python3
"""Rebuild the N8's secondary boot and flash algorithm files (.fg) from a USB capture of a Phoenix flash.

The capture (USBPcap .pcapng, Windows) holds everything Phoenix sends a RAPU v11 phone on endpoint 0:
  0x57 chunks  = the secondary boot image as the boot ROM gets it (key records in, media bytes set);
  0x60 OUTs between the 2nd's 'f' answer and 'S' = the algorithm's frames, each followed by its raw data.
This writes them back as .fg files in the layout nokia_flash and n8usb.py read (header TLVs from a template file of the
same kind, e.g. Infinity Best's 2012 copies; the template's key records are replaced by the captured key's):
  RAPUv11_2nd.fg          B0, template header TLVs, E4/E5 records for the captured key, image with the media bytes
                          undone ("BOOT_MEDIA1" -> "X", TOC "ULO" -> "SILO"); second_image() gives the captured bytes back
  RAPUv11_XSR17_alg.fg    B1, template header TLVs (FB start record checked against the captured 'S'), the frames
Only the captured phone's root key is in them. The files are Nokia's code: keep them out of git (build/evidence).

  fg_from_capture.py CAPTURE.pcapng TEMPLATE_DIR OUT_DIR
"""
import os, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import n8usb  # noqa: E402


def pcapng_packets(path):
    """(time, packet bytes) of each Enhanced Packet Block"""
    with open(path, 'rb') as f:
        while True:
            h = f.read(8)
            if len(h) < 8:
                return
            bt, bl = struct.unpack('<II', h)
            body = f.read(bl - 8)
            if bt == 6:
                _, th, tl, cap, _ = struct.unpack_from('<IIIII', body)
                yield ((th << 32) | tl) * 1e-6, body[20:20 + cap]


def control_transfers(path):
    """[{t, dev, setup, data}] from USBPcap control packets (stage 0 setup, 1 data, 2 status; IN data rides on the
    completion of the data stage)"""
    xs, cur = [], {}
    for t, d in pcapng_packets(path):
        hl, _, _, _, info, _, dev, ep, tt, _ = struct.unpack_from('<HQIHBHHBBI', d)
        if tt != 2:
            continue
        stage, p, out = d[27], d[hl:], not (info & 1)
        if stage == 0 and out:
            cur[dev] = {'t': t, 'dev': dev, 'setup': p[:8], 'data': b''}
            xs.append(cur[dev])
        elif dev in cur and stage in (1, 3) and p:
            cur[dev]['data'] += p
    return xs


def phoenix_session(xs):
    """the 2nd image and the algorithm stream (frames + raw data, in order) of the last boot ROM session"""
    starts = [i for i, x in enumerate(xs) if x['setup'][:2] == b'\x40\x57']
    if not starts:
        raise SystemExit('no 0x57 (secondary boot upload) in the capture')
    i = starts[0]
    while i > 0 and xs[i - 1]['setup'][:2] == b'\x40\x57':
        i -= 1
    dev = xs[i]['dev']
    s = [x for x in xs[i:] if x['dev'] == dev]
    img, k = b'', 0
    while s[k]['setup'][:2] == b'\x40\x57':
        img += s[k]['data']
        k += 1
    outs = [x for x in s[k:] if x['setup'][:2] == b'\x40\x60']
    f = next(j for j, x in enumerate(outs) if x['data'][:1] == b'\x66')        # 'f' ends the 2nd's queries
    st = next(j for j, x in enumerate(outs) if x['data'][:1] == b'\x53')       # 'S' starts the algorithm
    return img, b''.join(x['data'] for x in outs[f + 1:st]), outs[st]['data'], outs[f]['data']


def undo_media(img):
    """the image as in a .fg file: "BOOT_MEDIA1" -> "BOOT_MEDIAX", the TOC entry "ULO" -> "SILO" """
    img = bytearray(img)
    o = img.find(b'BOOT_MEDIA1')
    while o >= 0:
        img[o + 10] = ord('X')
        o = img.find(b'BOOT_MEDIA1', o + 1)
    for e in range(0, 0x1000, 0x20):
        if struct.unpack_from('<I', img, e)[0] == 0xffffffff:
            break
        if img[e + 0x14:e + 0x20] == b'ULO' + b'\0' * 9:
            img[e + 0x14:e + 0x20] = b'SILO' + b'\0' * 8
    return bytes(img)


def header(template, tlvs):
    """byte 0 of the template, BE32 header length, BE32 count, TLVs"""
    t = b''.join(bytes([i, len(v)]) + v for i, v in tlvs)
    return template[:1] + struct.pack('>II', 4 + len(t), len(tlvs)) + t


def build_second(template, img, rkh):
    tl = [(i, v) for i, v in n8usb.fg_tlvs(template)]
    body = undo_media(img)
    ko, _ = n8usb.toc(body, 'KEYS')
    so, _ = n8usb.toc(body, 'SILO')
    kt = n8usb.key_record(template, n8usb.fg_body(template), 0xe4, rkh)
    st = n8usb.key_record(template, n8usb.fg_body(template), 0xe5, rkh)
    if kt is None or st is None:
        raise SystemExit('template 2nd: no key records for this root key (needed for their lengths)')
    # the key's 20-byte hash: 16 bytes root key hash + 4 more, as the template has them for this key
    o = template.find(b'\xe4' + struct.pack('>H', 20 + len(kt)) + rkh)
    h20 = template[o + 3:o + 23]
    recs = (b'\xe4' + struct.pack('>H', 20 + len(kt)) + h20 + body[ko:ko + len(kt)] +
            b'\xe5' + struct.pack('>H', 20 + len(st)) + h20 + body[so:so + len(st)])
    h = header(template, tl)
    # the records sit after the TLVs, inside the header length (key_record scans the whole header)
    hl = struct.unpack_from('>I', h, 1)[0] + len(recs)
    return h[:1] + struct.pack('>I', hl) + h[5:] + recs + body


def main():
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    cap, tdir, out = sys.argv[1:]
    xs = control_transfers(cap)
    img, alg, start, fq = phoenix_session(xs)
    cfg = next(x['data'] for x in xs if x['setup'][:2] == b'\xc0\x56' and x['data'])
    rkh = n8usb.parse_config(cfg)[0x14]
    t2 = open(os.path.join(tdir, n8usb.SECOND), 'rb').read()
    ta = open(os.path.join(tdir, n8usb.ALG), 'rb').read()
    second = build_second(t2, img, rkh)
    if n8usb.second_image(second, rkh) != img:
        raise SystemExit('rebuilt 2nd does not give the captured image back')
    atl = n8usb.fg_tlvs(ta)
    fb = [v for i, v in atl if i == 0xfb][0]
    sb = n8usb.frames(start, 0)[0][2][0]
    if sb[1][:len(fb)].rstrip(b'\0') != fb.rstrip(b'\0'):
        raise SystemExit(f"captured 'S' {sb[1].hex()} is not the template's FB {fb.hex()}")
    algf = header(ta, atl) + alg
    fr = n8usb.frames(algf, n8usb.fg_body(algf))
    if not all(f[3] for f in fr) or sum(len(f[5]) + (len(f[4][1]) if f[4] else 0) for f in fr) != len(alg):
        raise SystemExit('captured algorithm stream does not parse as frames + data')
    if b''.join(f[5] + (f[4][1] if f[4] else b'') for f in n8usb.alg_frames(algf, rkh)) != alg:
        raise SystemExit('alg_frames() does not give the captured stream back')
    os.makedirs(out, exist_ok=True)
    for name, d in ((n8usb.SECOND, second), (n8usb.ALG, algf)):
        with open(os.path.join(out, name), 'wb') as f:
            f.write(d)
    print(f'2nd: {len(img)} bytes; algorithm: {len(fr)} frames, {len(alg)} bytes; root key hash {rkh.hex()}')
    print(f"Phoenix's 'f': {fq.hex()}  'S': {start.hex()}")
    print(f'written to {out}')


if __name__ == '__main__':
    main()

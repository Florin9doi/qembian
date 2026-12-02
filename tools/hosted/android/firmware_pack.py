#!/usr/bin/env python3
"""The 808's firmware for the android-hosted app, packed on the PC and pushed over adb (project android-app M1;
docs/hosted-eka2/android/plan.md: the firmware is never in the APK or in git).

The pack holds what the phone program reads (tools/hosted/htest.py rom_setup: the composed ROM, its ROFS, the fake
modem's reply table, the C:/E: drive seeds) as QSPARSE files, so the 8 GB E: image (mostly holes) travels as what it
holds, plus manifest.json with the arguments file (nk_rom.args) whose /rom/ and /seed/ paths are written @ROM@/ and
@SEED@/: the app puts its own directories there (src/hosted/tests/romload.h ROM_ARGS).

    tools/hosted/android/firmware_pack.py [--rom nokia-808-rm807] [--variant V] [--out DIR]
    tools/hosted/android/firmware_pack.py --push [--serial S]     pack (if needed) and adb push to the app's import dir
    tools/hosted/android/firmware_pack.py --unpack PACKDIR DEST    the app's import, on the PC (tests)

QSPARSE (little endian): "QSPARSE1", u64 apparent size, u32 block size, then records (u64 offset, u64 length, bytes)
in increasing offset order, ended by a record of length 0 at offset = apparent size. The app's reader:
android-hosted/app/src/main/java/org/qembian/hosted/Firmware.kt. Firmware bytes stay out of git (build/android-hosted/).
"""
import argparse
import json
import os
import shutil
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
OUT = os.path.join(ROOT, 'build', 'android-hosted', 'pack')
PACKAGE = 'org.qembian.hosted'
REMOTE = '/sdcard/Android/data/%s/files/import' % PACKAGE
MAGIC = b'QSPARSE1'
BLOCK = 65536
FORMAT = 1


def data_ranges(f, size):
    """[(start, end)] of the file's data (SEEK_DATA/SEEK_HOLE where the file system knows holes, else everything)"""
    out, pos = [], 0
    try:
        while pos < size:
            d = os.lseek(f.fileno(), pos, os.SEEK_DATA)
            h = os.lseek(f.fileno(), d, os.SEEK_HOLE)
            out.append((d, h))
            pos = h
    except OSError:		# ENXIO: no data after pos
        pass
    return out


def encode(src, dst):
    """src -> QSPARSE dst; zero blocks are dropped too (an image written in full). Returns (apparent, stored bytes)"""
    size = os.path.getsize(src)
    stored = 0
    with open(src, 'rb') as f, open(dst, 'wb') as o:
        o.write(MAGIC + struct.pack('<QI', size, BLOCK))
        run_off, run = None, []

        def flush():
            nonlocal run_off, run, stored
            if run:
                data = b''.join(run)
                o.write(struct.pack('<QQ', run_off, len(data)))
                o.write(data)
                stored += len(data)
            run_off, run = None, []
        done = 0				# blocks before this offset are written (data ranges need not be block aligned)
        for start, end in data_ranges(f, size):
            pos = max(start - start % BLOCK, done)
            if pos >= end:
                continue
            f.seek(pos)
            while pos < end:
                b = f.read(min(BLOCK, size - pos))
                if not b:
                    break
                if b.count(0) == len(b):
                    flush()
                else:
                    if run_off is None or run_off + sum(map(len, run)) != pos:
                        flush()
                        run_off = pos
                    run.append(b)
                    if sum(map(len, run)) >= 16 << 20:
                        flush()
                pos += len(b)
            done = pos
            flush()
        o.write(struct.pack('<QQ', size, 0))
    return size, stored


class Bad(Exception):
    pass


def decode(src, dst):
    """QSPARSE src -> dst (sparse); checks the header, the order and bounds of records and the end record"""
    with open(src, 'rb') as f, open(dst, 'wb') as o:
        h = f.read(20)
        if len(h) != 20 or h[:8] != MAGIC:
            raise Bad('not a QSPARSE file')
        size, _ = struct.unpack('<QI', h[8:])
        o.truncate(size)
        last = 0
        while True:
            r = f.read(16)
            if len(r) != 16:
                raise Bad('truncated (no end record)')
            off, n = struct.unpack('<QQ', r)
            if n == 0:
                if off != size:
                    raise Bad('end record at %d, size %d' % (off, size))
                break
            if off < last or off + n > size:
                raise Bad('record %d+%d out of order or past the end' % (off, n))
            o.seek(off)
            left = n
            while left:
                b = f.read(min(left, 1 << 20))
                if not b:
                    raise Bad('truncated record at %d' % off)
                o.write(b)
                left -= len(b)
            last = off + n
        if f.read(1):
            raise Bad('bytes after the end record')
    return size


def template(args):
    """nk_rom.args with the absolute /rom/ and /seed/ paths as @ROM@/ and @SEED@/; [(path, kind, rel)]"""
    files, out = [], []
    for line in args.splitlines():
        words = line.split(' ')
        for i, w in enumerate(words):
            for pre, tag, kind in (('/rom/', '@ROM@/', 'rom'), ('/seed/', '@SEED@/', 'seed')):
                if i > 0 and w.startswith(pre):
                    files.append((w, kind, w[len(pre):]))
                    words[i] = tag + w[len(pre):]
        out.append(' '.join(words))
    return '\n'.join(out) + '\n', files


def gl_setup(rom):
    """the GL server's settings from the device profile (tools/device.py qemu-args: syborg-gl.*, syborg-fb.*), as
    device-bundle.py gives them to the Pixel's glserver: ([(name, src)] files to pack, glserver arguments with @FW@
    for the app's firmware directory, 'WxH'); ([], [], '') for a phone without the syborg-gl device"""
    env = dict(os.environ, SYBORG_DEVICE=rom)
    qa = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'device.py'), 'qemu-args'], env=env,
                        capture_output=True, text=True, check=True).stdout.split()
    return gl_from_qemu_args(qa)


def gl_from_qemu_args(qa):
    props = dict(x.split('=', 1) for x in qa if '=' in x and x.split('=', 1)[0].count('.') == 1)
    if 'syborg-gl.identity' not in props:
        return [], [], ''
    files, args = [], []
    for prop, opt in (('identity', '--identity'), ('egl-configs', '--egl-configs'),
                      ('gpu-memory-mb', '--gpu-memory-mb'), ('msaa', '--msaa')):
        v = props.get('syborg-gl.' + prop)
        if v is None:
            continue
        if prop in ('identity', 'egl-configs'):            # profile text files (not firmware bytes): into the pack
            name = 'gl/' + os.path.basename(v)
            files.append((name, v))
            v = '@FW@/' + name
        args += [opt, v]
    screen = '%sx%s' % (props.get('syborg-fb.width', '0'), props.get('syborg-fb.height', '0'))
    return files, args, screen


def keys_list(rom):
    """the device's hardware keys for the app's key strip and menu (models/<model>/keymap.toml through tools/device.py):
    [{key, label, scan, group, style, col}]; scan = the Symbian scan code the PHONE file's key ring takes"""
    sys.path.insert(0, os.path.join(ROOT, 'tools'))
    import device as devmodel
    prof = devmodel.load(rom)
    return keys_from_keymap(devmodel.keymap(prof), devmodel.stdkeys())


def keys_from_keymap(km, std):
    out = []
    for k in km.get('keys', []):
        sc = k['scancode']
        scan = int(sc, 16) if sc.startswith('0x') else ord(sc[1]) if len(sc) == 3 and sc[0] == "'" else std[sc]
        out.append({'key': k['key'], 'label': k.get('label', k['key']), 'scan': scan, 'group': k.get('group', ''),
                    'style': k.get('style', ''), 'col': k.get('col', 0)})
    return out


def pack(rom, variant, out):
    sys.path.insert(0, os.path.join(ROOT, 'tools', 'hosted'))
    import htest
    share, args = htest.rom_setup(rom, variant)
    if not share:
        sys.exit('firmware_pack: no composed ROM for %s (tools/device.py build %s)' % (rom, rom))
    text, files = template(args)
    os.makedirs(out, exist_ok=True)
    gl_files, gl_args, screen = gl_setup(rom)
    man = {'format': FORMAT, 'rom': rom, 'variant': variant or '', 'args': text, 'files': [],
           'gl': {'args': gl_args, 'screen': screen}, 'keys': keys_list(rom)}
    todo = [(os.path.join(share if kind == 'rom' else htest.SEED_SHARE, rel), kind + '/' + rel) for _p, kind, rel in files]
    todo += [(src, name) for name, src in gl_files]
    for src, name in todo:
        dst = os.path.join(out, name + '.qsp')
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        if not os.path.exists(dst) or os.path.getmtime(dst) < os.path.getmtime(src):
            size, stored = encode(src, dst + '.new')
            os.replace(dst + '.new', dst)
        else:
            size = os.path.getsize(src)
        man['files'].append({'name': name, 'size': size, 'pack': name + '.qsp', 'pack_size': os.path.getsize(dst)})
        print('firmware_pack: %-40s %6d MB -> %5d MB' % (name, size >> 20, os.path.getsize(dst) >> 20))
    json.dump(man, open(os.path.join(out, 'manifest.json'), 'w'), indent=1)
    prune(out, man)
    return man


def prune(out, man):
    """remove pack files the manifest does not list: a pack of another ROM variant in the same directory left its
    files behind, and the bundled APK took them all (2026-12-02: 721 MB instead of 497)"""
    keep = {f['pack'] for f in man['files']}
    for d, _dirs, names in os.walk(out):
        for n in names:
            rel = os.path.relpath(os.path.join(d, n), out)
            if rel.endswith('.qsp') and rel not in keep:
                os.remove(os.path.join(d, n))
                print('firmware_pack: removed %s (not in this pack)' % rel)


def unpack(packdir, dest):
    """what the app does: every file decoded under dest/<rom|seed>/, nk_rom.args with dest's paths, gl.args, keys.json"""
    man = json.load(open(os.path.join(packdir, 'manifest.json')))
    if man.get('format') != FORMAT:
        raise Bad('pack format %s, expected %d' % (man.get('format'), FORMAT))
    os.makedirs(dest, exist_ok=True)
    for f in man['files']:
        p = os.path.join(dest, f['name'])
        os.makedirs(os.path.dirname(p), exist_ok=True)
        if decode(os.path.join(packdir, f['pack']), p) != f['size']:
            raise Bad('%s: size differs from the manifest' % f['name'])
    args = man['args'].replace('@ROM@', os.path.join(dest, 'rom')).replace('@SEED@', os.path.join(dest, 'seed'))
    open(os.path.join(dest, 'nk_rom.args'), 'w').write(args)
    gl = man.get('gl') or {}
    if gl.get('args'):
        open(os.path.join(dest, 'gl.args'), 'w').write('\n'.join(a.replace('@FW@', dest) for a in gl['args']) + '\n')
    if man.get('keys'):
        json.dump(man['keys'], open(os.path.join(dest, 'keys.json'), 'w'))
    return man


def push(out, serial):
    adb = ['adb'] + (['-s', serial] if serial else [])
    man = json.load(open(os.path.join(out, 'manifest.json')))
    dest = '%s/%s' % (REMOTE, man['rom'])
    subprocess.run(adb + ['shell', 'mkdir', '-p', dest + '/rom/gen', dest + '/seed', dest + '/gl'], check=True)
    for f in man['files']:
        subprocess.run(adb + ['push', os.path.join(out, f['pack']), '%s/%s' % (dest, f['pack'])], check=True)
    # the manifest last: the app imports a pack only once its manifest is there
    subprocess.run(adb + ['push', os.path.join(out, 'manifest.json'), dest + '/manifest.json'], check=True)
    print('firmware_pack: pushed to %s; open the app (it imports on start)' % dest)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--rom', default='nokia-808-rm807')
    ap.add_argument('--variant')
    ap.add_argument('--out')
    ap.add_argument('--push', action='store_true')
    ap.add_argument('--serial')
    ap.add_argument('--unpack', nargs=2, metavar=('PACKDIR', 'DEST'))
    a = ap.parse_args()
    if a.unpack:
        unpack(*a.unpack)
        return 0
    out = a.out or os.path.join(OUT, a.rom + ('-' + a.variant if a.variant else ''))
    pack(a.rom, a.variant, out)
    if a.push:
        push(out, a.serial)
    return 0


if __name__ == '__main__':
    sys.exit(main())

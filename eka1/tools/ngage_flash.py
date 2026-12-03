#!/usr/bin/env python3
"""ngage_flash: look at or tag a saved flash file of the ngage board's phones (build/ngage/phones/NAME.flash).

  python3 eka1/tools/ngage_flash.py show FILE...
  python3 eka1/tools/ngage_flash.py tag FILE MODEL      # MODEL = the -M machine (ngageqd, ngage, nokia6600, ...)

The board (src/qemu-ngage/hw/arm/ngage.c, flash=FILE) saves the 64 KB blocks the phone changed as
"NGFL2\\0" + the model's name (16 bytes, NUL-padded) + {u32 chip, u32 offset, 64 KB} records, and refuses a file
of another model. Files saved before 2026-12-03 are "NGFL1\\0" + records, without the model: every machine still
reads them (and saves them as NGFL2 at exit) except -M ngage, which was the N-Gage QD until then and is the
N-Gage (NEM-4) now. `tag` writes the model into such a file (a NEM-4 phone's, for -M ngage); it refuses a file
already tagged for another model. eka1/tools/ngage_migrate.py tags the files whose model it knows.
"""
import argparse, os, re, sys

V1, V2, MODEL_LEN, SECTOR = b'NGFL1\0', b'NGFL2\0', 16, 0x10000
NGAGE_C = os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../src/qemu-ngage/hw/arm/ngage.c')


def machines():
    """the ngage board's machine names (the models a flash file can belong to)"""
    t = open(NGAGE_C).read()
    return set(re.findall(r'MACHINE_TYPE_NAME\("(\w+)"\)', t))


def read(path):
    """(version, model or None, records bytes); ValueError if it is not a saved flash file"""
    b = open(path, 'rb').read()
    if b[:6] == V2 and len(b) >= 6 + MODEL_LEN:
        return 2, b[6:6 + MODEL_LEN].rstrip(b'\0').decode('ascii', 'replace'), b[6 + MODEL_LEN:]
    if b[:6] == V1:
        return 1, None, b[6:]
    raise ValueError('%s: not a saved ngage flash file' % path)


def write_tagged(path, model, records):
    tmp = path + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(V2 + model.encode('ascii').ljust(MODEL_LEN, b'\0') + records)
    os.replace(tmp, path)


def tag(path, model):
    """tag FILE for MODEL; returns a message, raises ValueError when refused"""
    if len(model.encode('ascii')) >= MODEL_LEN:
        raise ValueError('model name too long: %s' % model)
    if model not in machines():
        raise ValueError('%s is not a machine of the ngage board (%s)' % (model, ', '.join(sorted(machines()))))
    ver, cur, rec = read(path)
    if ver == 2:
        if cur != model:
            raise ValueError('%s already belongs to -M %s' % (path, cur))
        return '%s: already -M %s' % (path, model)
    write_tagged(path, model, rec)
    return '%s: tagged -M %s' % (path, model)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='op', required=True)
    s = sub.add_parser('show'); s.add_argument('files', nargs='+')
    t = sub.add_parser('tag'); t.add_argument('file'); t.add_argument('model')
    a = ap.parse_args()
    try:
        if a.op == 'show':
            bad = 0
            for p in a.files:
                try:
                    ver, model, rec = read(p)
                except ValueError as e:
                    print(e)
                    bad += 1
                    continue
                print('%s: NGFL%d, %s, %d changed blocks' % (p, ver, ('-M ' + model) if model else 'no model',
                                                           len(rec) // (8 + SECTOR)))
            return 1 if bad == len(a.files) else 0
        else:
            print(tag(a.file, a.model))
    except (ValueError, OSError) as e:
        sys.exit('ngage_flash: %s' % e)


if __name__ == '__main__':
    sys.exit(main())

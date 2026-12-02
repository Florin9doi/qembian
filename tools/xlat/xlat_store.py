#!/usr/bin/env python3
"""xlat_store.py: look after a hosted-arm64 translator store (the XLAT_STORE directory of persistent units, P4/P4b).

A unit file is named after its module and the whole translator configuration (src/hosted/xlat/unit/README.md "File
names"):
    <id 32 hex>-<base 8 hex | rel>-v<format>-o<emitter options>-c<code version>-b<build id>-h<back end>.xu
The configuration part (v..-o..-c..-b..-h..) is the unit's *tag*: units of one tag were written by one build in one
configuration. Files of format 1-2 (`<id>-<base>-<tag 8 hex>.xu`, before P4b) get the tag `old-<tag>`: the current
translator never opens them.

    xlat_store.py list DIR                      units per tag: count, bytes, newest file (the current tag first)
    xlat_store.py prune DIR --keep-tag TAG      delete every unit of another tag (TAG: a whole tag or its start)
    xlat_store.py prune DIR --older-than DAYS   delete units not written for DAYS days
    xlat_store.py prune DIR --all-but-current   delete every unit whose tag is not the current one (the tag of the
                                                most recently written unit, or --current TAG)
    xlat_store.py order DIR [--budget MB] [--top N]
                                                the units in the order the phone's disk budget deletes them
                                                (src/hosted/nucleus/nu_store.h): units no recent boot used first,
                                                least recently used first, bigger first on ties; the boot set's last;
                                                with --budget, which of them a start-up trim would delete
    prune: -n / --dry-run lists what would go. Only *.xu files whose names parse are ever touched.
Python 3 standard library only (runs on the phone over ssh). Original work for qembian.
"""
import argparse
import os
import re
import sys
import time

NEW = re.compile(r'^([0-9a-f]{32})-([0-9a-f]{8}|rel)-(v[0-9a-f]{2}-o[0-9a-f]{8}-c[0-9a-f]{8}-b[0-9a-f]{16}-h[0-9a-f]{8})'
                 r'\.xu$')
OLD = re.compile(r'^([0-9a-f]{32})-([0-9a-f]{8})-([0-9a-f]{8})\.xu$')


def parse(name):
    """(module id, base or 'rel', tag) of a unit file name, or None"""
    m = NEW.match(name)
    if m:
        return m.group(1), m.group(2), m.group(3)
    m = OLD.match(name)
    if m:
        return m.group(1), m.group(2), 'old-' + m.group(3)
    return None


def units(d):
    """[(path, tag, bytes, mtime)] of the unit files in directory d"""
    out = []
    for name in sorted(os.listdir(d)):
        p = parse(name)
        path = os.path.join(d, name)
        if not p or not os.path.isfile(path) or os.path.islink(path):
            continue
        st = os.stat(path)
        out.append((path, p[2], st.st_size, st.st_mtime))
    return out


def by_tag(us):
    """{tag: [count, bytes, newest mtime]}"""
    t = {}
    for _, tag, size, mt in us:
        e = t.setdefault(tag, [0, 0, 0.0])
        e[0] += 1
        e[1] += size
        e[2] = max(e[2], mt)
    return t


def current_tag(us):
    """the tag of the most recently written unit (None: no units)"""
    return max(us, key=lambda u: u[3])[1] if us else None


def describe(tag):
    if tag.startswith('old-'):
        return 'format 1-2 (before P4b): never opened'
    v, o, c, b, h = (x[1:] for x in tag.split('-'))
    opts = int(o, 16)
    return 'format %d, emitter options %#x%s, code version %d, build %s' % (
        int(v, 16), opts & 0x7fffffff, ' + lazy' if opts & 0x80000000 else '', int(c, 16), b)


def cmd_list(a):
    us = units(a.dir)
    tags = by_tag(us)
    cur = current_tag(us)
    order = sorted(tags, key=lambda t: (t != cur, -tags[t][2], t))
    print('%d units, %d bytes, %d tags' % (len(us), sum(u[2] for u in us), len(tags)))
    for t in order:
        n, size, mt = tags[t]
        print('%s %s  %5d units %12d bytes  newest %s  (%s)' % ('*' if t == cur else ' ', t, n, size,
                                                                time.strftime('%Y-%m-%d %H:%M', time.localtime(mt)),
                                                                describe(t)))
    return 0


BOOT_FILE = 'boot-set.txt'
PROTECT_BOOTS = 3       # nu_store.h NU_STORE_PROTECT_BOOTS


def boot_set(d):
    """{unit name: mask} from the store's boot-set.txt (bit 0 = the last boot); malformed lines skipped"""
    out = {}
    try:
        lines = open(os.path.join(d, BOOT_FILE), encoding='ascii', errors='replace').read().splitlines()
    except OSError:
        return out
    for ln in lines:
        if len(ln) > 3 and ln[2] == ' ' and re.match(r'^[0-9a-f]{2}$', ln[:2]) and int(ln[:2], 16):
            out.setdefault(ln[3:], int(ln[:2], 16))
    return out


def deletion_order(us, boots):
    """nu_store_pick's order (unprotected first, older first, bigger first): [(path, tag, bytes, mtime, mask)]"""
    rows = [u + (boots.get(os.path.basename(u[0]), 0),) for u in us]
    prot = (1 << PROTECT_BOOTS) - 1
    return sorted(rows, key=lambda r: (bool(r[4] & prot), int(r[3]), -r[2]))


def cmd_order(a):
    us = units(a.dir)
    rows = deletion_order(us, boot_set(a.dir))
    total = sum(r[2] for r in rows)
    target = None if a.budget is None else a.budget * (1 << 20) // 10 * 9
    left, now = total, time.time()
    prot = (1 << PROTECT_BOOTS) - 1
    print('%d units, %d bytes%s; %d in the boot set' % (
        len(rows), total, '' if a.budget is None else ', budget %d MB (trim to %d bytes)' % (a.budget, target),
        sum(1 for r in rows if r[4] & prot)))
    for i, (path, tag, size, mt, mask) in enumerate(rows):
        go = target is not None and left > target
        if go:
            left -= size
        if a.top is None or i < a.top:
            print('%s %12d  %8.1f h  boots %s  %s' % ('-' if go else ' ', size, (now - mt) / 3600.0,
                                                    format(mask, '08b') if mask else '--------',
                                                    os.path.basename(path)))
    if target is not None:
        print('a start-up trim would leave %d bytes' % left)
    return 0


def cmd_prune(a):
    us = units(a.dir)
    now = time.time()
    if a.keep_tag is not None:
        keep = [t for t in by_tag(us) if t == a.keep_tag or t.startswith(a.keep_tag)]
        if len(keep) > 1 and a.keep_tag not in keep:
            print('xlat_store: --keep-tag %s matches %d tags: %s' % (a.keep_tag, len(keep), ', '.join(keep)),
                  file=sys.stderr)
            return 2
        if not keep:
            print('xlat_store: no unit has tag %s (nothing deleted; `list` shows the tags)' % a.keep_tag,
                  file=sys.stderr)
            return 2
        gone = [u for u in us if u[1] not in keep]
    elif a.older_than is not None:
        if a.older_than < 0:
            print('xlat_store: --older-than must be >= 0', file=sys.stderr)
            return 2
        gone = [u for u in us if now - u[3] > a.older_than * 86400.0]
    else:
        cur = a.current or current_tag(us)
        gone = [u for u in us if u[1] != cur]
    freed = 0
    for path, tag, size, _ in gone:
        if a.dry_run:
            print('would delete %s' % os.path.basename(path))
        else:
            try:
                os.remove(path)
            except FileNotFoundError:
                continue
        freed += size
    print('%s %d units, %d bytes; %d units left' % ('would delete' if a.dry_run else 'deleted', len(gone), freed,
                                                     len(us) - len(gone)))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('list', help='units per tag')
    p.add_argument('dir')
    p.set_defaults(fn=cmd_list)
    p = sub.add_parser('order', help="the disk budget's deletion order")
    p.add_argument('dir')
    p.add_argument('--budget', type=int, metavar='MB')
    p.add_argument('--top', type=int, metavar='N')
    p.set_defaults(fn=cmd_order)
    p = sub.add_parser('prune', help='delete units')
    p.add_argument('dir')
    g = p.add_mutually_exclusive_group(required=True)
    g.add_argument('--keep-tag', metavar='TAG')
    g.add_argument('--older-than', type=float, metavar='DAYS')
    g.add_argument('--all-but-current', action='store_true')
    p.add_argument('--current', metavar='TAG', help='with --all-but-current: the tag to keep (default: the newest)')
    p.add_argument('-n', '--dry-run', action='store_true')
    p.set_defaults(fn=cmd_prune)
    a = ap.parse_args(argv)
    if not os.path.isdir(a.dir):
        print('xlat_store: %s is not a directory' % a.dir, file=sys.stderr)
        return 2
    return a.fn(a)


if __name__ == '__main__':
    sys.exit(main())

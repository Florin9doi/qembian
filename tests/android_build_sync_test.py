#!/usr/bin/env python3
"""android/native/build.sh copies our QEMU sources into its tree as scripts/build-qemu-modern.sh does.

Bugs 2026-11-28 (first Android rebuild since 2026-11-13): the desktop build had started copying
src/qemu-syborg/ui/avrec.c (patch 0010 adds it to QEMU's meson build: "File avrec.c does not exist") and the generated
hw/arm/syborg*.inc files (syborg_ccpu.c: "'syborg_ccpu_opa.inc' file not found"); the Android script copied neither.
Every src/qemu-syborg file pattern the desktop script copies must be copied by the Android one too."""
import glob, os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def copied(script):
    """the src/qemu-syborg files a script's cp lines copy (globs and {a,b} expanded)"""
    files = set()
    for line in open(os.path.join(ROOT, script)):
        line = line.split('#')[0]
        if not line.strip().startswith('cp '):
            continue
        for w in line.split()[1:]:
            if not w.startswith('src/qemu-syborg/'):
                continue
            m = re.match(r'(.*)\{([^}]*)\}(.*)', w)
            pats = [m.group(1) + x + m.group(3) for x in m.group(2).split(',')] if m else [w]
            for p in pats:
                files |= {os.path.relpath(f, ROOT) for f in glob.glob(os.path.join(ROOT, p))}
    return files


def main():
    desk, andr = copied('scripts/build-qemu-modern.sh'), copied('android/native/build.sh')
    missing = sorted(desk - andr)
    for f in missing:
        print('  FAIL android/native/build.sh does not copy %s (the desktop build does)' % f)
    if not desk:
        print('  FAIL no src/qemu-syborg copies found in scripts/build-qemu-modern.sh')
    ok = desk and not missing
    print('android_build_sync_test: %s (%d files)' % ('ok' if ok else 'FAIL', len(desk)))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())

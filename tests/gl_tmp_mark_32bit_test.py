#!/usr/bin/env python3
"""Regression, bug 2026-12-02 (Nokia N9 GL server, ARM32): syborg_gl.c's scratch-buffer mark packs the chunk index
in bits 40+ of the value. As size_t on a 32-bit host the shift overflowed (clang: shift count >= width), so every
gl_tmp_release went back to chunk 0. The mark is now uint64_t. Checks the source (both the definition and the
caller in syborg_gles.h) and, when a 32-bit compiler is there, that the pair round-trips chunk 3 / 1000 bytes."""
import os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GL = os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_gl.c')
GLES = os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_gles.h')


def main():
    bad = 0
    src = open(GL).read()
    for pat, what in ((r'static uint64_t gl_tmp_mark\(', 'gl_tmp_mark returns uint64_t'),
                      (r'static void gl_tmp_release\(SyborgGlState \*s, uint64_t mark\)', 'gl_tmp_release takes uint64_t'),
                      (r'\(uint64_t\)s->tmpcur << 40', 'the shift is done in 64 bits')):
        ok = re.search(pat, src) is not None
        bad += not ok
        print('  %s %s' % ('ok' if ok else 'FAIL', what))
    ok = 'uint64_t mark = gl_tmp_mark(s);' in open(GLES).read()
    bad += not ok
    print('  %s the caller keeps the mark in uint64_t' % ('ok' if ok else 'FAIL'))
    # the arithmetic on a 32-bit target (compile only the two functions, with a stand-in state)
    c = r'''
#include <stdint.h>
#include <stddef.h>
typedef struct { size_t used, cap; } Tmp;
typedef struct { unsigned tmpcur, ntmp; Tmp tmp[8]; } SyborgGlState;
''' + re.search(r'static uint64_t gl_tmp_mark.*?\n}\n\nstatic void gl_tmp_release.*?\n}\n', src, re.S).group(0) + r'''
int main(void) {
    SyborgGlState s = { 3, 8 }; s.tmp[3].used = 1000;
    uint64_t m = gl_tmp_mark(&s);
    s.tmpcur = 0; s.tmp[3].used = 5000;
    gl_tmp_release(&s, m);
    return !(s.tmpcur == 3 && s.tmp[3].used == 1000);
}
'''
    d = tempfile.mkdtemp(prefix='gl-mark32-')
    open(os.path.join(d, 't.c'), 'w').write(c)
    r = subprocess.run(['clang', '--target=armv7a-linux-gnueabihf', '-ffreestanding', '-nostdlib', '-c', '-Werror',
                        '-o', os.path.join(d, 't.o'), os.path.join(d, 't.c')], capture_output=True, text=True)
    ok = r.returncode == 0
    bad += not ok
    print('  %s compiles for 32-bit ARM without shift warnings%s' % ('ok' if ok else 'FAIL', '' if ok else ': ' + r.stderr[:300]))
    h = subprocess.run(['cc', '-O1', '-o', os.path.join(d, 't'), os.path.join(d, 't.c')])
    if h.returncode == 0:
        ok = subprocess.run([os.path.join(d, 't')]).returncode == 0
        bad += not ok
        print('  %s mark/release round-trip (host)' % ('ok' if ok else 'FAIL'))
    print('gl_tmp_mark_32bit_test: %s' % ('ok' if not bad else '%d failed' % bad))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())

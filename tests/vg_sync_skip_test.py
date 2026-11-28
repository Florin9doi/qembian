#!/usr/bin/env python3
"""The host read-back rule of RI images (src/syvg/patches/0017-clear-fast.patch, 0018-blit-no-readback-full.patch):
an operation that overwrites every pixel of a root image that is not a live render target does not read its host
texture back first (khrHostSync), and marks the CPU copy current; anything partial, a child image, a live target
or a copy within the same image still reads back. Regression for 2026-11-28 (Pixel 3a, the 808 at 3x): 6-27 Mpx
of texture read-backs per 5 s, mostly for clears and uploads that overwrote the whole image."""
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
B = os.path.join(ROOT, 'build/syvg')

SRC = r'''
#include "riImage.h"
#include <stdio.h>
#include <string.h>
namespace OpenVGRI {
static const Image* gSynced[64];
static int gNSync;
void khrHostSync(const Image* i) { if (gNSync < 64) gSynced[gNSync++] = i; }
void khrHostImageFree(Image*) {}
void khrHostSurfaceNew(Surface*) {}
void khrHostSurfaceFree(Surface*) {}
void khrHostImageTarget(Surface*, Image*) {}
bool khrHostImageClear(Image*, const Color&, int, int, int, int) { return false; }
bool khrHostRead(Image*, const Surface*, int, int, int, int, int, int) { return false; }
bool khrHostClear(Surface*, const Color&, int, int, int, int, const Array<Rectangle>*) { return false; }
bool khrHostBlit(Surface*, const Image*, const Surface*, int, int, int, int, int, int, const Array<Rectangle>&) { return false; }
bool isValidImageFormat(int f) { return f >= 0 && f < 256; }
}
using namespace OpenVGRI;
static int fails;
static bool synced(const Image* i) { for (int k = 0; k < gNSync; k++) if (gSynced[k] == i) return true; return false; }
static void check(bool c, const char* what) { printf("  %s %s\n", c ? "ok" : "FAIL", what); if (!c) fails++; }
int main(void) {
    Color::Descriptor d = Color::formatToDescriptor(VG_sARGB_8888_PRE);
    Image src(d, 40, 30, 7), dst(d, 40, 30, 7), big(d, 80, 60, 7);
    src.addReference(); dst.addReference(); big.addReference();
    Color red(1, 0, 0, 1, Color::sRGBA);
    gNSync = 0; dst.m_hostAhead = true; dst.blit(src, 0, 0, 0, 0, 40, 30, false);
    check(!synced(&dst) && !dst.m_hostAhead, "full upload into a root image: no read-back, the CPU copy current");
    check(synced(&src), "full upload: the source is still made current");
    gNSync = 0; dst.m_hostAhead = true; dst.blit(src, 0, 0, 5, 5, 10, 10, false);
    check(synced(&dst), "partial upload: read-back first");
    gNSync = 0; dst.m_hostAhead = true; dst.blit(big, 0, 0, 0, 0, 80, 60, false);
    check(!synced(&dst), "a larger source clipped to the whole image: no read-back");
    Image* child = new Image(&big, 0, 0, 40, 30); child->addReference();
    gNSync = 0; child->blit(src, 0, 0, 0, 0, 40, 30, false);
    check(synced(child), "a child image as destination (shares its parent's pixels): read-back");
    gNSync = 0; dst.m_hostLive = true; dst.blit(src, 0, 0, 0, 0, 40, 30, false); dst.m_hostLive = false;
    check(synced(&dst), "a live render target: read-back");
    Image* view = new Image(&dst, 0, 0, 40, 30); view->addReference();
    gNSync = 0; dst.blit(*view, 0, 0, 0, 0, 40, 30, false);
    check(synced(&dst), "a full copy within the same image: read-back");
    gNSync = 0; dst.m_hostAhead = true; dst.clear(red, 0, 0, 40, 30);
    check(!synced(&dst) && !dst.m_hostAhead, "full clear: no read-back");
    gNSync = 0; dst.m_hostAhead = true; dst.clear(red, 1, 1, 10, 10);
    check(synced(&dst), "partial clear: read-back");
    printf("vg_sync_skip: %d failing\n", fails);
    return fails ? 1 : 0;
}
'''


def main():
    lib = os.path.join(B, 'obj/riImage.o')
    if not os.path.exists(lib):
        print('vg_sync_skip_test: SKIP (no build/syvg/libsyvg.a: scripts/build-syvg.sh)')
        return 0
    d = tempfile.mkdtemp(prefix='vgsync-')
    c, exe = os.path.join(d, 't.cpp'), os.path.join(d, 't')
    open(c, 'w').write(SRC)
    cmd = ['g++', '-O1', '-std=gnu++11', '-fno-exceptions', '-Wno-deprecated', '-D__OPENVGHEADERS_USE_VG_1_1',
           '-DNDEBUG', '-ffp-contract=off', '-I' + B + '/ri', '-I' + B + '/ri/include', '-I' + B + '/inc', '-I' + B + '/inc/VG',
           '-I' + os.path.join(ROOT, 'src/syvg'), '-include', os.path.join(ROOT, 'src/syvg/syvg_shim.h'),
           c, os.path.join(B, 'obj/riImage.o'), os.path.join(B, 'obj/riMath.o'), '-o', exe, '-lm']
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        print(r.stderr[-3000:])
        print('vg_sync_skip_test: FAIL (build)')
        return 1
    r = subprocess.run([exe], capture_output=True, text=True)
    print(r.stdout.strip()[-3000:])
    print('vg_sync_skip_test: %s' % ('ok' if r.returncode == 0 else 'FAIL'))
    return r.returncode


if __name__ == '__main__':
    sys.exit(main())

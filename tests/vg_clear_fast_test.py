#!/usr/bin/env python3
"""OpenVG RI Image::clear (src/syvg/patches/0017-clear-fast.patch) gives the same bytes as the per-pixel loop for
every image format, several colours (out-of-range ones clamped), full / partial / clipped / empty rectangles, root
and child images (shared memory with storage offsets). Regression for 2026-11-28: vgClearImage of a 2 Mpx image
(the 808 at 3x on the Pixel 3a) took 100-200 ms per clear through writePixel per pixel."""
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
B = os.path.join(ROOT, 'build/syvg')

SRC = r'''
#include "riImage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
namespace OpenVGRI {
extern int riClearFastOff;
void khrHostSync(const Image*) {}
void khrHostImageFree(Image*) {}
void khrHostSurfaceNew(Surface*) {}
void khrHostSurfaceFree(Surface*) {}
void khrHostImageTarget(Surface*, Image*) {}
bool khrHostImageClear(Image*, const Color&, int, int, int, int) { return false; }
bool khrHostRead(Image*, const Surface*, int, int, int, int, int, int) { return false; }
bool khrHostClear(Surface*, const Color&, int, int, int, int, const Array<Rectangle>*) { return false; }
bool khrHostBlit(Surface*, const Image*, const Surface*, int, int, int, int, int, int, const Array<Rectangle>&) { return false; }
bool isValidImageFormat(int f) { return (f >= VG_sRGBX_8888 && f <= VG_A_4) || (f >= VG_sXRGB_8888 && f <= VG_lARGB_8888_PRE) || (f >= VG_sBGRX_8888 && f <= VG_lBGRA_8888_PRE) || (f >= VG_sXBGR_8888 && f <= VG_lABGR_8888_PRE); }
}
using namespace OpenVGRI;
int main(void) {
    int bad = 0, cases = 0, W = 33, H = 21;
    static const int base[] = { 0, 64, 128, 192 };
    static const float cols[5][4] = { {1,0,0,1}, {0.2f,0.4f,0.6f,0.5f}, {0,0,0,0}, {1.5f,-0.2f,0.3f,0.8f}, {0.5f,0.5f,0.5f,1} };
    static const int rects[6][4] = { {0,0,33,21}, {3,2,10,9}, {-5,-4,12,12}, {30,18,10,10}, {5,5,0,4}, {40,40,3,3} };
    unsigned seed = 7;
    for (int b = 0; b < 4; b++) for (int f = 0; f <= 14; f++) {
        VGImageFormat fmt = (VGImageFormat)(base[b] + f);
        if (!isValidImageFormat(fmt)) continue;
        Color::Descriptor d = Color::formatToDescriptor(fmt);
        for (int child = 0; child < 2; child++) for (int c = 0; c < 5; c++) for (int r = 0; r < 6; r++) {
            Image pa(d, W, H, 0x7), pb(d, W, H, 0x7);
            pa.addReference(); pb.addReference();
            for (int k = 0; k < pa.getStride() * H; k++) { seed = seed * 1103515245u + 12345u; pa.getData()[k] = pb.getData()[k] = seed >> 16; }
            Image *ia = &pa, *ib = &pb;
            Image *ca = 0, *cb = 0;
            if (child) { ca = new Image(&pa, 4, 3, 20, 14); cb = new Image(&pb, 4, 3, 20, 14); ca->addReference(); cb->addReference(); ia = ca; ib = cb; }
            Color col(cols[c][0], cols[c][1], cols[c][2], cols[c][3], Color::sRGBA);
            riClearFastOff = 0; ia->clear(col, rects[r][0], rects[r][1], rects[r][2], rects[r][3]);
            riClearFastOff = 1; ib->clear(col, rects[r][0], rects[r][1], rects[r][2], rects[r][3]);
            riClearFastOff = 0;
            cases++;
            if (memcmp(pa.getData(), pb.getData(), pa.getStride() * H)) {
                if (bad++ < 5) printf("format %d child %d colour %d rect %d differs\n", fmt, child, c, r);
            }
            if (ca) { ca->removeReference(); cb->removeReference(); delete ca; delete cb; }
        }
    }
    printf("cases %d, failing %d\n", cases, bad);
    return bad ? 1 : 0;
}
'''


def main():
    lib = os.path.join(B, 'obj/riImage.o')
    if not os.path.exists(lib):
        print('vg_clear_fast_test: SKIP (no build/syvg/libsyvg.a: scripts/build-syvg.sh)')
        return 0
    d = tempfile.mkdtemp(prefix='vgclear-')
    c, exe = os.path.join(d, 't.cpp'), os.path.join(d, 't')
    open(c, 'w').write(SRC)
    cmd = ['g++', '-O1', '-std=gnu++11', '-fno-exceptions', '-Wno-deprecated', '-D__OPENVGHEADERS_USE_VG_1_1',
           '-DNDEBUG', '-ffp-contract=off', '-I' + B + '/ri', '-I' + B + '/ri/include', '-I' + B + '/inc', '-I' + B + '/inc/VG',
           '-I' + os.path.join(ROOT, 'src/syvg'), '-include', os.path.join(ROOT, 'src/syvg/syvg_shim.h'),
           c, os.path.join(B, 'obj/riImage.o'), os.path.join(B, 'obj/riMath.o'), '-o', exe, '-lm']
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        print(r.stderr[-3000:])
        print('vg_clear_fast_test: FAIL (build)')
        return 1
    r = subprocess.run([exe], capture_output=True, text=True)
    print(r.stdout.strip()[-3000:])
    print('vg_clear_fast_test: %s' % ('ok' if r.returncode == 0 else 'FAIL'))
    return r.returncode


if __name__ == '__main__':
    sys.exit(main())

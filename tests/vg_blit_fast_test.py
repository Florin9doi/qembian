#!/usr/bin/env python3
"""OpenVG RI Image::blit fast conversions (src/syvg/patches/0016-blit-fast-formats.patch) give the same
pixels as the RI's float path, for every 8-bit-per-channel 32-bit format and the 16-bit sources the fast path
takes, both alpha conventions, sub-rectangles, and premultiplied colours above their alpha (the float path clamps).
Regression for 2026-11-28: vgImageSubData of a 3x full screen (2 Mpx) took over a second on the Pixel 3a through
the float path and stalled the GL server. Also checks the fast path is actually taken (pixel counters)."""
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
B = os.path.join(ROOT, 'build/syvg')

SRC = r'''
#include "riImage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
namespace OpenVGRI {
extern int riBlitFastOff;
extern unsigned long long riBlitFastPixels, riBlitSlowPixels;
/* the GL server's hooks: none here (plain CPU images) */
void khrHostSync(const Image*) {}
void khrHostImageFree(Image*) {}
void khrHostSurfaceNew(Surface*) {}
void khrHostSurfaceFree(Surface*) {}
void khrHostImageTarget(Surface*, Image*) {}
bool khrHostImageClear(Image*, const Color&, int, int, int, int) { return false; }
bool khrHostRead(Image*, const Surface*, int, int, int, int, int, int) { return false; }
bool khrHostClear(Surface*, const Color&, int, int, int, int, const Array<Rectangle>*) { return false; }
bool khrHostBlit(Surface*, const Image*, const Surface*, int, int, int, int, int, int, const Array<Rectangle>&) { return false; }
bool isValidImageFormat(int f) { return f >= VG_sRGBX_8888 && f <= VG_lABGR_8888_PRE; }
}
using namespace OpenVGRI;
static const VGImageFormat F32[] = { VG_sRGBX_8888, VG_sRGBA_8888, VG_sRGBA_8888_PRE, VG_lRGBX_8888, VG_lRGBA_8888,
    VG_lRGBA_8888_PRE, VG_sXRGB_8888, VG_sARGB_8888, VG_sARGB_8888_PRE, VG_sBGRX_8888, VG_sBGRA_8888,
    VG_sBGRA_8888_PRE, VG_sXBGR_8888, VG_sABGR_8888, VG_sABGR_8888_PRE, VG_lXRGB_8888, VG_lARGB_8888_PRE };
static const VGImageFormat F16[] = { VG_sRGB_565, VG_sRGBA_5551, VG_sRGBA_4444, VG_sBGR_565, VG_sARGB_1555 };
int main(void) {
    int bad = 0, pairs = 0, W = 37, H = 23;
    unsigned seed = 1;
    const int nsrc = sizeof(F32)/sizeof(F32[0]) + sizeof(F16)/sizeof(F16[0]);
    for (int si = 0; si < nsrc; si++) {
        VGImageFormat sf = si < (int)(sizeof(F32)/sizeof(F32[0])) ? F32[si] : F16[si - sizeof(F32)/sizeof(F32[0])];
        Color::Descriptor sd = Color::formatToDescriptor(sf);
        for (unsigned di = 0; di < sizeof(F32)/sizeof(F32[0]); di++) {
            Color::Descriptor dd = Color::formatToDescriptor(F32[di]);
            if (dd.isNonlinear() != sd.isNonlinear()) continue;
            Image s(sd, W, H, 0x7), a(dd, W, H, 0x7), b(dd, W, H, 0x7);
            s.addReference(); a.addReference(); b.addReference();
            RIuint8* sp = (RIuint8*)s.getData();
            for (int k = 0; k < s.getStride() * H; k++) { seed = seed * 1103515245u + 12345u; sp[k] = seed >> 16; }
            memset(a.getData(), 0x5a, a.getStride() * H);
            memset(b.getData(), 0x5a, b.getStride() * H);
            unsigned long long f0 = riBlitFastPixels;
            riBlitFastOff = 0; a.blit(s, 3, 2, 5, 4, 29, 17, false);
            int fast = riBlitFastPixels != f0;
            riBlitFastOff = 1; b.blit(s, 3, 2, 5, 4, 29, 17, false);
            riBlitFastOff = 0;
            pairs++;
            if (!fast && sf != F32[di]) { printf("not fast: %d -> %d\n", sf, F32[di]); bad++; continue; }   /* equal formats: the row copy */
            int diff = 0;
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++) {
                    RIuint32 pa = ((RIuint32*)(a.getData() + y * a.getStride()))[x];
                    RIuint32 pb = ((RIuint32*)(b.getData() + y * b.getStride()))[x];
                    if (pa != pb && diff++ < 2) printf("format %d -> %d at %d,%d: fast %08x float %08x\n", sf, F32[di], x, y, pa, pb);
                }
            if (diff) bad++;
        }
    }
    printf("pairs %d, failing %d\n", pairs, bad);
    return bad ? 1 : 0;
}
'''


def main():
    lib = os.path.join(B, 'obj/riImage.o')
    if not os.path.exists(lib):
        print('vg_blit_fast_test: SKIP (no build/syvg/libsyvg.a: scripts/build-syvg.sh)')
        return 0
    d = tempfile.mkdtemp(prefix='vgblit-')
    c, exe = os.path.join(d, 't.cpp'), os.path.join(d, 't')
    open(c, 'w').write(SRC)
    cmd = ['g++', '-O1', '-std=gnu++11', '-fno-exceptions', '-Wno-deprecated', '-D__OPENVGHEADERS_USE_VG_1_1',
           '-DNDEBUG', '-ffp-contract=off', '-I' + B + '/ri', '-I' + B + '/ri/include', '-I' + B + '/inc', '-I' + B + '/inc/VG',
           '-I' + os.path.join(ROOT, 'src/syvg'), '-include', os.path.join(ROOT, 'src/syvg/syvg_shim.h'),
           c, os.path.join(B, 'obj/riImage.o'), os.path.join(B, 'obj/riMath.o'), '-o', exe, '-lm']
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        print(r.stderr[-3000:])
        print('vg_blit_fast_test: FAIL (build)')
        return 1
    r = subprocess.run([exe], capture_output=True, text=True)
    print(r.stdout.strip()[-3000:])
    print('vg_blit_fast_test: %s' % ('ok' if r.returncode == 0 else 'FAIL'))
    return r.returncode


if __name__ == '__main__':
    sys.exit(main())

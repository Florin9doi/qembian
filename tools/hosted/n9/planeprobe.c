/* planeprobe (N9 measurement, 2026-12-03): can the display controller (OMAP3 DSS through mainline omapdrm) scale the
   808's 360x640 screen to the panel by itself, so the GPU does not draw the composition? Puts a 360x640 XRGB8888
   dumb buffer (a test pattern) on each overlay plane scaled to the whole mode, holds it for SECONDS, and reports what
   the kernel accepted. Watch the panel: a pattern of 8 colour bars with a white frame, stretched to the screen.
   Without a GL server running (it needs DRM master).

     planeprobe [/dev/dri/card0] [seconds] [W H]
   Build: tools/hosted/n9/build-planeprobe.sh */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

int main(int argc, char **argv)
{
    int fd = open(argc > 1 ? argv[1] : "/dev/dri/card0", O_RDWR | O_CLOEXEC);
    int secs = argc > 2 ? atoi(argv[2]) : 5;
    uint32_t w = argc > 4 ? (uint32_t)atoi(argv[3]) : 360, h = argc > 4 ? (uint32_t)atoi(argv[4]) : 640;
    if (fd < 0) {
        perror("planeprobe: card");
        return 1;
    }
    drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    drmModeRes *r = drmModeGetResources(fd);
    if (!r || !r->count_crtcs) {
        fprintf(stderr, "planeprobe: no resources\n");
        return 1;
    }
    uint32_t crtc = 0;
    drmModeModeInfo mode;
    for (int i = 0; i < r->count_crtcs && !crtc; i++) {
        drmModeCrtc *c = drmModeGetCrtc(fd, r->crtcs[i]);
        if (c && c->mode_valid) {
            crtc = c->crtc_id;
            mode = c->mode;
        }
        drmModeFreeCrtc(c);
    }
    if (!crtc) {
        fprintf(stderr, "planeprobe: no active CRTC\n");
        return 1;
    }
    printf("crtc %u mode %ux%u@%u\n", crtc, mode.hdisplay, mode.vdisplay, mode.vrefresh);
    struct drm_mode_create_dumb cd = { .width = w, .height = h, .bpp = 32 };
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) {
        perror("planeprobe: create dumb");
        return 1;
    }
    struct drm_mode_map_dumb md = { .handle = cd.handle };
    drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md);
    uint32_t *px = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, md.offset);
    static const uint32_t bars[8] = { 0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x202020 };
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t v = bars[y * 8 / h];
            if (x < 4 || y < 4 || x >= w - 4 || y >= h - 4) {
                v = 0xffffff;
            }
            px[y * (cd.pitch / 4) + x] = v;
        }
    }
    uint32_t fb = 0, hs[4] = { cd.handle }, ps[4] = { cd.pitch }, os[4] = { 0 };
    if (drmModeAddFB2(fd, w, h, DRM_FORMAT_XRGB8888, hs, ps, os, &fb, 0)) {
        perror("planeprobe: AddFB2");
        return 1;
    }
    drmModePlaneRes *pr = drmModeGetPlaneResources(fd);
    int ok_any = 0;
    for (uint32_t i = 0; pr && i < pr->count_planes; i++) {
        drmModePlane *p = drmModeGetPlane(fd, pr->planes[i]);
        if (!p) {
            continue;
        }
        int xrgb = 0;
        for (uint32_t k = 0; k < p->count_formats; k++) {
            xrgb |= p->formats[k] == DRM_FORMAT_XRGB8888;
        }
        printf("plane %u: crtcs 0x%x, %u formats, XRGB8888 %s, now on crtc %u\n", p->plane_id, p->possible_crtcs,
               p->count_formats, xrgb ? "yes" : "no", p->crtc_id);
        if (p->crtc_id == 0 && xrgb) {         /* an overlay that is free: scale the buffer to the whole mode */
            int e = drmModeSetPlane(fd, p->plane_id, crtc, fb, 0, 0, 0, mode.hdisplay, mode.vdisplay, 0, 0,
                                    w << 16, h << 16);
            printf("  SetPlane %ux%u -> %ux%u: %s\n", w, h, mode.hdisplay, mode.vdisplay, e ? strerror(errno) : "ok");
            if (!e) {
                ok_any = 1;
                sleep(secs);
                drmModeSetPlane(fd, p->plane_id, crtc, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
            }
        }
        drmModeFreePlane(p);
    }
    drmModeRmFB(fd, fb);
    return ok_any ? 0 : 1;
}

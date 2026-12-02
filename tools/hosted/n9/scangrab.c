/* scangrab: what the panel scans out right now, as a PPM (N9 bring-up, 2026-12-02: the GL server's frames showed as
   a line while flips completed; this reads the CRTC's current framebuffer through the DRM device, no GPU involved).
   Root, while another program holds the panel:  scangrab [/dev/dri/card0] > out.ppm
   Build: tools/hosted/n9/build-scangrab.sh. Prints the framebuffer's size, pitch, format and handle on stderr. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

int main(int argc, char **argv)
{
    int fd = open(argc > 1 ? argv[1] : "/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        perror("open");
        return 1;
    }
    drmModeRes *r = drmModeGetResources(fd);
    uint32_t fbid = 0;
    for (int i = 0; r && i < r->count_crtcs && !fbid; i++) {
        drmModeCrtc *c = drmModeGetCrtc(fd, r->crtcs[i]);
        if (c && c->buffer_id) {
            fbid = c->buffer_id;
        }
        drmModeFreeCrtc(c);
    }
    if (!fbid) {
        fprintf(stderr, "scangrab: no CRTC with a framebuffer\n");
        return 1;
    }
    drmModeFB2 *fb = drmModeGetFB2(fd, fbid);
    if (!fb || !fb->handles[0]) {
        fprintf(stderr, "scangrab: fb %u: no handle (not root / not master-capable?)\n", fbid);
        return 1;
    }
    fprintf(stderr, "scangrab: fb %u %ux%u pitch %u format %.4s modifier %llx handle %u\n", fbid, fb->width,
            fb->height, fb->pitches[0], (char *)&fb->pixel_format, (unsigned long long)fb->modifier, fb->handles[0]);
    struct drm_mode_map_dumb md = { .handle = fb->handles[0] };
    if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md)) {
        perror("scangrab: map");
        return 1;
    }
    size_t len = (size_t)fb->pitches[0] * fb->height;
    uint8_t *p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, md.offset);
    if (p == MAP_FAILED) {
        perror("scangrab: mmap");
        return 1;
    }
    printf("P6 %u %u 255\n", fb->width, fb->height);
    for (uint32_t y = 0; y < fb->height; y++) {
        for (uint32_t x = 0; x < fb->width; x++) {
            const uint8_t *q = p + (size_t)y * fb->pitches[0] + 4 * x;   /* XRGB8888: B, G, R, X in memory */
            uint8_t rgb[3] = { q[2], q[1], q[0] };
            fwrite(rgb, 1, 3, stdout);
        }
    }
    return 0;
}

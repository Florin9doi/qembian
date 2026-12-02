/* drmname-shim (N9 bring-up, 2026-12-02): LD_PRELOAD into the GL server so that TI's SGX530 rev 1.2.5 user space
   (ti335x, built for AM335x) accepts the N9's display driver. Its libdbm creates the "display device" only for a DRM
   driver named "tilcdc" (strings: the only name in it); ours is "omapdrm" -> PVRDRICreateScreenImpl err 19. Both are
   plain KMS drivers with dumb buffers + PRIME, which is all libdbm calls (drmIoctl, drmPrime*). drmGetVersion of an
   "omapdrm" device answers $DRMNAME_AS ("tilcdc"); nothing else changes. [inferred: libdbm needs nothing
   tilcdc-specific]
   DMAHEAP_AS=NAME: TI's libpvr_dri_support allocates from /dev/dma_heap/system (scattered pages, which the OMAP3
   display cannot scan out without a DMM); opens of it go to /dev/dma_heap/NAME instead (the CMA heap: contiguous). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

drmVersionPtr drmGetVersion(int fd)
{
    static drmVersionPtr (*real)(int);
    if (!real) {
        real = (drmVersionPtr (*)(int))dlsym(RTLD_NEXT, "drmGetVersion");
    }
    drmVersionPtr v = real(fd);
    if (v && v->name && !strcmp(v->name, "omapdrm") && getenv("DRMNAME_AS")) {
        char *n = strdup(getenv("DRMNAME_AS"));
        if (n) {
            drmFree(v->name);
            v->name = n;
            v->name_len = (int)strlen(n);
        }
    }
    return v;
}

static const char *heap_path(const char *path, char *buf, size_t n)
{
    const char *as = getenv("DMAHEAP_AS");
    if (as && path && !strcmp(path, "/dev/dma_heap/system")) {
        snprintf(buf, n, "/dev/dma_heap/%s", as);
        return buf;
    }
    return path;
}

#define OPEN_WRAP(name)                                                                     \
    int name(const char *path, int flags, ...)                                              \
    {                                                                                       \
        static int (*real)(const char *, int, ...);                                         \
        if (!real) {                                                                        \
            real = (int (*)(const char *, int, ...))dlsym(RTLD_NEXT, #name);                \
        }                                                                                   \
        mode_t mode = 0;                                                                    \
        if (flags & O_CREAT) {                                                              \
            va_list ap;                                                                     \
            va_start(ap, flags);                                                            \
            mode = va_arg(ap, mode_t);                                                      \
            va_end(ap);                                                                     \
        }                                                                                   \
        char buf[96];                                                                       \
        return real(heap_path(path, buf, sizeof(buf)), flags, mode);                        \
    }
OPEN_WRAP(open)
OPEN_WRAP(open64)

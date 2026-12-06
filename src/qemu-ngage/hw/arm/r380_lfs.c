/*
 * Ericsson R380: the file-system flash (bus 0x00EA0000..0x00FFFFFF) on the board; the command set is
 * r380_lfs_core.c. A ROM device: reads in array mode go straight to the memory, everything else to the command
 * logic. Its first contents are the image's own bytes there (the .flp carries the whole 8 MB); with
 * -M r380,lfs=FILE they come from FILE (created from the image when missing) and every change is written back,
 * so C: is kept across boots.
 * Kept apart from the rest of the 8 MB flash so that code executing in place there never reads status [I: the
 * real part may be one chip with read-while-write partitions or two chips].
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "system/memory.h"
#include "r380_lfs.h"
#include "r380_lfs_core.h"

typedef struct {
    MemoryRegion mr;
    R380Lfs core;
    int fd;
    uint32_t flush_lo, flush_hi;        /* changed while not in array mode: QEMU flushes only in array mode */
} R380LfsDev;

static void lfs_sync(R380LfsDev *d)
{
    R380Lfs *f = &d->core;

    if (f->dirty_hi > f->dirty_lo) {
        if (d->fd >= 0 &&
            pwrite(d->fd, f->mem + f->dirty_lo, f->dirty_hi - f->dirty_lo, f->dirty_lo) < 0) {
            error_report("r380: lfs write-back failed");
        }
        d->flush_lo = MIN(d->flush_lo, f->dirty_lo);
        d->flush_hi = MAX(d->flush_hi, f->dirty_hi);
        f->dirty_lo = UINT32_MAX;
        f->dirty_hi = 0;
    }
    memory_region_rom_device_set_romd(&d->mr, r380_lfs_reads_array(f));
    if (r380_lfs_reads_array(f) && d->flush_hi > d->flush_lo) {
        memory_region_flush_rom_device(&d->mr, d->flush_lo, d->flush_hi - d->flush_lo);
        d->flush_lo = UINT32_MAX;
        d->flush_hi = 0;
    }
}

static uint64_t lfs_read(void *opaque, hwaddr a, unsigned size)
{
    R380LfsDev *d = opaque;
    uint64_t v = r380_lfs_read16(&d->core, a);

    if (size == 4) {
        v |= (uint64_t)r380_lfs_read16(&d->core, a + 2) << 16;
    } else if (size == 1) {
        v = (a & 1) ? v >> 8 : v & 0xff;
    }
    return v;
}

static void lfs_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    R380LfsDev *d = opaque;

    if (size == 4) {
        r380_lfs_write16(&d->core, a, v & 0xffff);
        r380_lfs_write16(&d->core, a + 2, v >> 16);
    } else {
        r380_lfs_write16(&d->core, a, v & 0xffff);
    }
    lfs_sync(d);
}

static const MemoryRegionOps lfs_ops = {
    .read = lfs_read,
    .write = lfs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

void r380_lfs_new(MemoryRegion *bus, const uint8_t *image_part, const char *file)
{
    R380LfsDev *d = g_new0(R380LfsDev, 1);
    uint8_t *mem;

    memory_region_init_rom_device(&d->mr, NULL, &lfs_ops, d, "r380.lfs", R380_LFS_SIZE, &error_fatal);
    mem = memory_region_get_ram_ptr(&d->mr);
    memcpy(mem, image_part, R380_LFS_SIZE);
    d->fd = -1;
    d->flush_lo = UINT32_MAX;
    if (file) {
        d->fd = open(file, O_RDWR | O_CREAT, 0644);
        if (d->fd < 0) {
            error_report("r380: cannot open %s", file);
            exit(1);
        }
        if (pread(d->fd, mem, R380_LFS_SIZE, 0) != R380_LFS_SIZE) {
            memcpy(mem, image_part, R380_LFS_SIZE);
            if (pwrite(d->fd, mem, R380_LFS_SIZE, 0) != R380_LFS_SIZE) {
                error_report("r380: cannot write %s", file);
                exit(1);
            }
        }
    }
    r380_lfs_init(&d->core, mem);
    memory_region_add_subregion_overlap(bus, R380_LFS_BASE, &d->mr, 1);
}

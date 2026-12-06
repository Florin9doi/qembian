/*
 * Ericsson R380: the file-system flash's command set (r380_lfs_core.h). SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <string.h>
#include "r380_lfs_core.h"

#define SR_READY 0x80

void r380_lfs_init(R380Lfs *f, uint8_t *mem)
{
    memset(f, 0, sizeof(*f));
    f->mem = mem;
    f->mode = LFS_ARRAY;
    f->status = SR_READY;
    f->dirty_lo = UINT32_MAX;
}

static void dirty(R380Lfs *f, uint32_t lo, uint32_t hi)
{
    if (lo < f->dirty_lo) {
        f->dirty_lo = lo;
    }
    if (hi > f->dirty_hi) {
        f->dirty_hi = hi;
    }
}

static void program16(R380Lfs *f, uint32_t off, uint16_t v)
{
    off &= ~1u;
    if (off + 2 > R380_LFS_SIZE) {
        return;
    }
    f->mem[off] &= v & 0xff;
    f->mem[off + 1] &= v >> 8;
    dirty(f, off, off + 2);
}

void r380_lfs_write16(R380Lfs *f, uint32_t off, uint16_t v)
{
    switch (f->mode) {
    case LFS_ERASE_SETUP:
        if ((v & 0xff) == 0xD0) {
            uint32_t b = off & ~(R380_LFS_BLOCK - 1);
            if (b < R380_LFS_SIZE) {
                memset(f->mem + b, 0xff, R380_LFS_BLOCK);
                dirty(f, b, b + R380_LFS_BLOCK);
            }
        } else {
            f->status |= 0x30;                  /* command sequence error */
        }
        f->mode = LFS_STATUS;
        return;
    case LFS_BUF_COUNT:
        f->buf_words = (v & 0xff) + 1;
        if (f->buf_words > R380_LFS_BUF / 2) {
            f->status |= 0x30;
            f->mode = LFS_STATUS;
            return;
        }
        f->buf_got = 0;
        f->mode = LFS_BUF_DATA;
        return;
    case LFS_BUF_DATA:
        f->buf_addr[f->buf_got] = off;
        f->buf_data[f->buf_got] = v;
        if (++f->buf_got == f->buf_words) {
            f->mode = LFS_BUF_CONFIRM;
        }
        return;
    case LFS_BUF_CONFIRM:
        if ((v & 0xff) == 0xD0) {
            for (unsigned i = 0; i < f->buf_words; i++) {
                program16(f, f->buf_addr[i], f->buf_data[i]);
            }
        } else {
            f->status |= 0x30;
        }
        f->mode = LFS_STATUS;
        return;
    case LFS_PROGRAM:
        program16(f, off, v);
        f->mode = LFS_STATUS;
        return;
    default:
        break;
    }
    switch (v & 0xff) {
    case 0xFF:
        f->mode = LFS_ARRAY;
        break;
    case 0x70:
    case 0xB0:          /* suspend: the erase is already over, nothing to suspend */
    case 0xD0:          /* resume: likewise */
        f->mode = LFS_STATUS;
        break;
    case 0x50:
        f->status = SR_READY;
        break;
    case 0x20:
        f->mode = LFS_ERASE_SETUP;
        break;
    case 0xE8:
        f->mode = LFS_BUF_COUNT;    /* reads return the buffer status (ready) until the count comes */
        break;
    case 0x40:
    case 0x10:
        f->mode = LFS_PROGRAM;
        break;
    default:
        break;
    }
}

bool r380_lfs_reads_array(const R380Lfs *f)
{
    return f->mode == LFS_ARRAY;
}

uint16_t r380_lfs_read16(R380Lfs *f, uint32_t off)
{
    off &= ~1u;
    if (f->mode == LFS_ARRAY) {
        return off + 2 <= R380_LFS_SIZE ? (f->mem[off] | f->mem[off + 1] << 8) : 0xffff;
    }
    return f->status;
}

/*
 * The Nokia 770's NAND: the OMAP1710 NAND controller (0xFFFBCC00) with a Samsung large-page chip (EC A1:
 * 1024 blocks x 64 pages x (2048 + 64) bytes), as NoLo and Linux's omap-hw NAND driver drive it
 * [V secondary.bin, vmlinux]. The small-page sibling is nokia6630_nand.h, whose ECC (rm1_ecc_*) this uses.
 *
 * Differences from the small-page use: the address register holds page << 16 | column for a read or a program and the
 * page number for an erase; a read is command 00 with an address, then 30 without one; the ECC engine keeps one
 * result for each 512 bytes in 2C, 30, 34 ... 4C (nine of them); the FIFO (54) runs in blocks of FIFOCTRL bits 24..31
 * bytes, FIFOCTRL bits 0..15 of them, and raises the NAND's DMA request while prefetch / postwrite (CTRL bits 17 / 16) is
 * on and blocks are left.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA770_NAND_H
#define NOKIA770_NAND_H

#include "nokia6630_nand.h"

#define SU18_NAND_BLOCKS 1024
#define SU18_NAND_PPB    64
#define SU18_NAND_PAGE   2048
#define SU18_NAND_RAW    (2048 + 64)
#define SU18_NAND_PAGES  (SU18_NAND_BLOCKS * SU18_NAND_PPB)
#define SU18_NAND_SIZE   ((uint64_t)SU18_NAND_PAGES * SU18_NAND_RAW)   /* 138412032 */

typedef struct Su18Nand {
    uint8_t *store;
    void (*flush)(struct Su18Nand *n, uint32_t first_page, uint32_t pages);
    void (*drq)(struct Su18Nand *n, bool level);
    uint32_t reg[0x40];         /* plain registers by offset / 4 */
    uint32_t row, col;
    int mode;
    uint8_t pbuf[SU18_NAND_RAW];
    int id_pos;
    uint32_t ecc_count;         /* bytes since the ECC reset */
    uint16_t ecc_lo[9], ecc_hi[9];
    uint32_t fifo_left;         /* bytes the FIFO transfer still moves */
} Su18Nand;

static inline uint8_t *su18_nand_page(Su18Nand *n, uint32_t row)
{
    return n->store + (uint64_t)(row % SU18_NAND_PAGES) * SU18_NAND_RAW;
}

static inline void su18_ecc_reset(Su18Nand *n)
{
    n->ecc_count = 0;
    memset(n->ecc_lo, 0, sizeof(n->ecc_lo));
    memset(n->ecc_hi, 0, sizeof(n->ecc_hi));
}

static inline void su18_ecc_byte(Su18Nand *n, uint8_t v)
{
    uint32_t sector = n->ecc_count >> 9, idx = n->ecc_count & 511;

    if (sector < 9) {
        rm1_ecc_byte(&n->ecc_lo[sector], &n->ecc_hi[sector], &idx, v);
    }
    n->ecc_count++;
}

static inline uint8_t su18_nand_in(Su18Nand *n)
{
    static const uint8_t id[4] = { 0xec, 0xa1, 0x00, 0x15 };   /* K9F1G08: 2 KB pages, 64-byte spare, 128 KB blocks */
    uint8_t v = 0xff;

    switch (n->mode) {
    case RM1_NAND_ID:
        return id[n->id_pos++ & 3];
    case RM1_NAND_STATUS:
        return 0xc0;
    case RM1_NAND_READ:
        if (n->col < SU18_NAND_RAW) {
            v = su18_nand_page(n, n->row)[n->col++];
        }
        break;
    }
    su18_ecc_byte(n, v);
    return v;
}

static inline void su18_nand_out(Su18Nand *n, uint8_t v)
{
    if (n->mode == RM1_NAND_PROG && n->col < SU18_NAND_RAW) {
        n->pbuf[n->col++] &= v;
    }
    su18_ecc_byte(n, v);
}

static inline void su18_nand_command(Su18Nand *n, uint8_t cmd)
{
    uint32_t a = n->reg[0x08 / 4];

    switch (cmd) {
    case 0x00: case 0x80:
        n->row = a >> 16;
        n->col = a & 0xfff;
        n->mode = cmd ? RM1_NAND_PROG : RM1_NAND_READ;
        memset(n->pbuf, 0xff, sizeof(n->pbuf));
        break;
    case 0x05: case 0x85:                       /* random data output / input: another column */
        n->col = a & 0xfff;
        break;
    case 0x30: case 0xe0:
        break;
    case 0x10:
        if (n->mode == RM1_NAND_PROG) {
            uint8_t *p = su18_nand_page(n, n->row);

            for (int i = 0; i < SU18_NAND_RAW; i++) {
                p[i] &= n->pbuf[i];
            }
            if (n->flush) {
                n->flush(n, n->row % SU18_NAND_PAGES, 1);
            }
        }
        n->mode = RM1_NAND_IDLE;
        break;
    case 0x60:
        n->row = a;
        break;
    case 0xd0: {
        uint32_t first = (n->row % SU18_NAND_PAGES) & ~(uint32_t)(SU18_NAND_PPB - 1);

        memset(su18_nand_page(n, first), 0xff, SU18_NAND_PPB * SU18_NAND_RAW);
        if (n->flush) {
            n->flush(n, first, SU18_NAND_PPB);
        }
        n->mode = RM1_NAND_IDLE;
        break;
    }
    case 0x70:
        n->mode = RM1_NAND_STATUS;
        break;
    case 0x90:
        n->mode = RM1_NAND_ID;
        n->id_pos = 0;
        break;
    case 0xff:
        n->mode = RM1_NAND_IDLE;
        break;
    }
}

static inline void su18_nand_fifo(Su18Nand *n, uint32_t moved)
{
    n->fifo_left -= moved < n->fifo_left ? moved : n->fifo_left;
    if (n->drq) {
        n->drq(n, n->fifo_left && (n->reg[0x10 / 4] & 0x30000));
    }
}

static inline uint32_t su18_nand_read(Su18Nand *n, uint32_t off, unsigned size)
{
    uint32_t v = 0;

    switch (off) {
    case 0x00: return 0x10;                     /* revision [I] */
    case 0x04: case 0x54:
        for (unsigned i = 0; i < size; i++) {
            v |= (uint32_t)su18_nand_in(n) << (8 * i);
        }
        if (off == 0x54) {
            su18_nand_fifo(n, size);
        }
        return v;
    case 0x18: return 0x0e;                     /* FIFO has data / room, the last page operation is done */
    case 0x1c: return 1;                        /* R/B# */
    case 0x2c ... 0x4c: {
        int i = (off - 0x2c) / 4;

        return n->ecc_lo[i] | (uint32_t)n->ecc_hi[i] << 16;
    }
    case 0x68: return 1;                        /* reset done */
    }
    return off < 0x100 ? n->reg[off / 4] : 0;
}

static inline void su18_nand_write(Su18Nand *n, uint32_t off, uint32_t v, unsigned size)
{
    switch (off) {
    case 0x04: case 0x54:
        for (unsigned i = 0; i < size; i++) {
            su18_nand_out(n, v >> (8 * i));
        }
        if (off == 0x54) {
            su18_nand_fifo(n, size);
        }
        return;
    case 0x18: return;                          /* acknowledgements */
    case 0x20: case 0x24:
        su18_nand_command(n, v & 0xff);
        return;
    case 0x50:
        if (v & 1) {
            su18_ecc_reset(n);
        }
        return;
    case 0x64: v &= ~2u; break;                 /* soft reset completes at once */
    }
    if (off < 0x100) {
        n->reg[off / 4] = v;
    }
    if (off == 0x58) {
        n->fifo_left = (v >> 24) * (v & 0xffff);
    }
    if (off == 0x58 || off == 0x10) {
        su18_nand_fifo(n, 0);
    }
}

#endif

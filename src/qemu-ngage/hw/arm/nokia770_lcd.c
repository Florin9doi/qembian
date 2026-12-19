/*
 * Nokia 770 display: the OMAP1710's SoSSI (0xFFFBAC00) and LCD DMA channel (0xFFFEE3C0) feeding an Epson HWA742
 * ("Tornado" in NoLo) with its own frame memory, and the 800x480 panel's MIPI DCS command port on uWire CS 3.
 *
 * The HWA742 register file, window transfer and window-relative update follow QEMU's hw/display/blizzard.c (the
 * S1D13744 of the N800, removed with the n8x0 boards in 9.2; Copyright (C) 2008 Nokia Corporation, written by
 * Andrzej Zaborowski), the panel's command set its hw/arm/nseries.c (struct mipid_s, same copyright). Register numbers:
 * [V secondary.bin, vmlinux: both drive the chip].
 *
 * SoSSI: 00 ID (after a write: 0x55555555, 0xAAAAAAAA, then the revision), 04 INIT1 (bit 18: data / command), 08 INIT2
 * (bit 3: writes done), 0C INIT3 (bits 0..4: bus width - 1), 10 FIFO. The LCD DMA, when enabled (CCR bit 7) with the
 * external-controller bit (CTRL bit 8), moves one plane into the FIFO and interrupts (CTRL bit 3, level-1 line 25).
 *
 * This program is free software; you can redistribute it and/or modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either version 2 of the License, or (at your option) any
 * later version.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev.h"
#include "system/memory.h"
#include "system/physmem.h"
#include "system/reset.h"
#include "ui/console.h"
#include "nokia770.h"

#define W N770_LCD_W
#define H N770_LCD_H

/* HWA742 registers */
enum {
    HWA_REV = 0x00, HWA_CONFIG = 0x02, HWA_PLL_DIV = 0x04, HWA_INPUT_MODE = 0x2a, HWA_WINDOW_TYPE = 0x36,
    HWA_WINDOW = 0x38, HWA_WINDOW_LAST = 0x46, HWA_MEM_WRITE = 0x48, HWA_MEM_READ0 = 0x4a, HWA_MEM_READ2 = 0x4e,
};

typedef struct {
    MemoryRegion sossi_mr, dma_mr;
    QemuConsole *con;
    bool invalidate;

    uint32_t sossi[0x40 / 4];
    int id_reads;

    uint8_t reg[0x80];
    uint8_t cur;                        /* the register the next data cycle reaches */
    uint16_t pixel[H][W];
    unsigned wx, wy;                    /* pixel position in the window */
    uint8_t chunk[6];                   /* a pixel group that is not complete yet */
    unsigned nchunk;
    bool dirty;
    bool read_second;

    uint16_t dma[0x40 / 2];
    QEMUTimer *dma_timer;
    qemu_irq dma_irq;

    /* the panel */
    bool on, asleep;
    uint32_t resp;                      /* reply bytes still to shift out, first in bits 24..31 */
    uint8_t selfcheck;
    unsigned logged;
} N770Lcd;

static N770Lcd n770_lcd;

/* ---- HWA742 -------------------------------------------------------------------------------- */

static unsigned hwa_le(N770Lcd *s, int r)
{
    return s->reg[r] | (s->reg[r + 2] & 3) << 8;
}

static void hwa_put(N770Lcd *s, unsigned x, unsigned y, uint16_t rgb)
{
    if (x < W && y < H) {
        s->pixel[y][x] = rgb;
    }
}

/* one input pixel at the window position; the window's doubling makes it 2 x 2 [inferred: from the window's start] */
static void hwa_pixel(N770Lcd *s, uint16_t rgb)
{
    unsigned x0 = hwa_le(s, 0x38), y0 = hwa_le(s, 0x3c), x1 = hwa_le(s, 0x40), y1 = hwa_le(s, 0x44);

    if (s->wy > y1 - y0 || y1 < y0 || x1 < x0) {
        return;                                 /* past the window's end */
    }
    if (s->reg[HWA_WINDOW_TYPE] & 1) {
        for (int i = 0; i < 4; i++) {
            hwa_put(s, x0 + s->wx * 2 + (i & 1), y0 + s->wy * 2 + (i >> 1), rgb);
        }
    } else {
        hwa_put(s, x0 + s->wx, y0 + s->wy, rgb);
    }
    if (++s->wx > x1 - x0) {
        s->wx = 0;
        s->wy++;
    }
    s->dirty = true;
}

static uint16_t hwa_yuv(int y, int u, int v)
{
    int c = (y - 16) * 298, d = u - 128, e = v - 128;
    int r = (c + 409 * e + 128) >> 8, g = (c - 100 * d - 208 * e + 128) >> 8, b = (c + 516 * d + 128) >> 8;

    r = MIN(MAX(r, 0), 255);
    g = MIN(MAX(g, 0), 255);
    b = MIN(MAX(b, 0), 255);
    return (r >> 3) << 11 | (g >> 2) << 5 | b >> 3;
}

/*
 * A byte of the pixel stream (memory order, 16-bit bus). RGB565 little-endian; YUV 4:2:2 as Y0 U Y1 V; YUV 4:2:0 as
 * Y0 C0 C1 Y1 Y3 Y2 for four pixels, C = U on even lines and V on odd ones [inferred: bus order U0 Y0 Y1 U1 Y2 Y3].
 */
static void hwa_stream(N770Lcd *s, uint8_t v)
{
    static uint8_t chroma[W / 2 + 2];           /* the even line's U, for the odd line (and its V the other way) */
    uint8_t *c = s->chunk;
    unsigned mode = s->reg[HWA_INPUT_MODE] & 0x0f;

    c[s->nchunk++] = v;
    if (mode == 0x08) {
        if (s->nchunk == 4) {
            s->nchunk = 0;
            hwa_pixel(s, hwa_yuv(c[0], c[1], c[3]));
            hwa_pixel(s, hwa_yuv(c[2], c[1], c[3]));
        }
    } else if (mode == 0x09) {
        if (s->nchunk == 6) {
            unsigned at = MIN(s->wx / 2, W / 2);
            bool odd = s->wy & 1;
            uint8_t a0 = chroma[at], a1 = chroma[at + 1], y[4] = { c[0], c[3], c[5], c[4] };

            s->nchunk = 0;
            chroma[at] = c[1];
            chroma[at + 1] = c[2];
            for (int i = 0; i < 4; i++) {
                uint8_t mine = c[1 + (i >> 1)], other = i >> 1 ? a1 : a0;

                hwa_pixel(s, odd ? hwa_yuv(y[i], other, mine) : hwa_yuv(y[i], mine, other));
            }
        }
    } else if (s->nchunk == 2) {
        s->nchunk = 0;
        hwa_pixel(s, c[0] | c[1] << 8);
    }
}

static void hwa_data(N770Lcd *s, uint32_t v, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; i++, v >>= 8) {
        if (s->cur >= HWA_MEM_WRITE && s->cur < HWA_MEM_READ0) {
            hwa_stream(s, v);
            continue;
        }
        s->reg[s->cur & 0x7f] = v;
        if (s->cur >= HWA_WINDOW && s->cur <= HWA_WINDOW_LAST) {
            s->wx = s->wy = s->nchunk = 0;
        }
        s->cur += 2;                            /* 0x46 -> 0x48: the pixels follow the window without a command */
    }
}

static uint8_t hwa_reg_read(N770Lcd *s)
{
    uint8_t r = s->cur & 0x7f;

    switch (r) {
    case HWA_REV: return 0x80;                  /* revision 0 [inferred] */
    case HWA_CONFIG: return 0x04;               /* CNF pins; NoLo reads bit 2 for an old panel only */
    case HWA_PLL_DIV: return s->reg[r] | 0x80;  /* the PLL is stable */
    }
    return s->reg[r];
}

/*
 * The frame memory read back at register 0x48 from the byte address in 0x4A..0x4E. NoLo's memory test reads 16 pixels
 * as 32 half-words and looks at every other one [V 0x10406b60]: a pixel takes two bus cycles here [inferred].
 */
static uint32_t hwa_read(N770Lcd *s, unsigned bytes)
{
    uint32_t v = 0;

    if (s->cur != HWA_MEM_WRITE) {
        return hwa_reg_read(s);
    }
    for (unsigned i = 0; i < bytes; i += 2) {
        uint32_t a = s->reg[HWA_MEM_READ0] | s->reg[HWA_MEM_READ0 + 2] << 8 | (s->reg[HWA_MEM_READ2] & 0xf) << 16;
        uint32_t p = a / 2;

        v |= (uint32_t)(p < W * H ? s->pixel[p / W][p % W] : 0) << (8 * i);
        if (s->read_second) {
            a += 2;
            s->reg[HWA_MEM_READ0] = a;
            s->reg[HWA_MEM_READ0 + 2] = a >> 8;
            s->reg[HWA_MEM_READ2] = a >> 16;
        }
        s->read_second = !s->read_second;
    }
    return v;
}

/* ---- SoSSI --------------------------------------------------------------------------------- */

static uint64_t sossi_read(void *opaque, hwaddr addr, unsigned size)
{
    N770Lcd *s = opaque;
    uint32_t v = s->sossi[(addr & 0x3c) >> 2];

    switch (addr & ~3) {
    case 0x00:
        switch (s->id_reads++) {
        case 0: return 0x55555555;
        case 1: return 0xaaaaaaaa;
        default: return 0x00010000;             /* version 1.0 [inferred] */
        }
    case 0x08:
        v |= 1 << 3;                            /* no write in progress */
        break;
    case 0x10: case 0x20:
        return hwa_read(s, size);
    }
    return v >> (8 * (addr & 3));
}

static void sossi_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    N770Lcd *s = opaque;

    switch (addr & ~3) {
    case 0x00:
        s->id_reads = 0;
        return;
    case 0x10: case 0x20:
        if (s->sossi[1] & (1 << 18)) {
            hwa_data(s, val, size);
        } else {
            s->cur = val;
            s->read_second = false;
        }
        return;
    }
    if (size == 4) {
        s->sossi[(addr & 0x3c) >> 2] = val;
    } else {
        unsigned sh = 8 * (addr & 3);
        uint32_t m = MAKE_64BIT_MASK(sh, size * 8);

        s->sossi[(addr & 0x3c) >> 2] = (s->sossi[(addr & 0x3c) >> 2] & ~m) | (((uint32_t)val << sh) & m);
    }
}

static const MemoryRegionOps sossi_ops = {
    .read = sossi_read,
    .write = sossi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- the LCD DMA channel --------------------------------------------------------------------- */

enum { D_CSDP = 0x00, D_CCR = 0x02, D_CTRL = 0x04, D_TOP = 0x08, D_EI = 0x18, D_FI_L = 0x1a, D_EN = 0x20,
       D_FN = 0x24, D_FI_U = 0x34 };

static void lcd_dma_done(void *opaque)
{
    N770Lcd *s = opaque;

    s->dma[D_CTRL / 2] |= 1 << 3;
    if (s->dma[D_CTRL / 2] & 2) {
        qemu_irq_raise(s->dma_irq);
    }
}

static void lcd_dma_run(N770Lcd *s)
{
    uint32_t at = s->dma[D_TOP / 2] | (uint32_t)s->dma[D_TOP / 2 + 1] << 16;
    unsigned es = 1 << (s->dma[D_CSDP / 2] & 3), en = s->dma[D_EN / 2], fn = s->dma[D_FN / 2];
    unsigned mode = (s->dma[D_CCR / 2] >> 12) & 3;
    int32_t ei = mode >= 2 ? (int16_t)s->dma[D_EI / 2] - 1 : 0;
    int32_t fi = mode == 3 ? (int32_t)(s->dma[D_FI_L / 2] | (uint32_t)s->dma[D_FI_U / 2] << 16) - 1 : ei;
    uint64_t total = (uint64_t)en * fn * es;
    g_autofree uint8_t *row = g_malloc(en * es + 4);

    if (s->logged < 40) {
        s->logged++;
        qemu_log_mask(LOG_UNIMP, "n770-lcd: dma %08x %u x %u x %u ei %d fi %d -> window %u,%u..%u,%u mode %02x/%02x\n",
                      at, en, fn, es, ei, fi, hwa_le(s, 0x38), hwa_le(s, 0x3c), hwa_le(s, 0x40), hwa_le(s, 0x44),
                      s->reg[HWA_INPUT_MODE], s->reg[HWA_WINDOW_TYPE]);
    }
    if (total <= 4 * 1024 * 1024) {
        for (unsigned f = 0; f < fn; f++) {
            if (!ei) {
                physical_memory_read(at, row, en * es);
                at += en * es;
            } else {
                for (unsigned e = 0; e < en; e++, at += es + ei) {
                    physical_memory_read(at, row + e * es, es);
                }
                at -= ei;
            }
            at += fi;
            for (unsigned i = 0; i < en * es; i++) {
                hwa_data(s, row[i], 1);
            }
        }
    }
    timer_mod(s->dma_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000 + total * 10);    /* ~100 MB/s [inferred] */
}

static uint64_t lcd_dma_read(void *opaque, hwaddr addr, unsigned size)
{
    N770Lcd *s = opaque;
    uint32_t v = s->dma[addr / 2];

    if (size == 4 && addr / 2 + 1 < ARRAY_SIZE(s->dma)) {
        v |= (uint32_t)s->dma[addr / 2 + 1] << 16;
    }
    return v;
}

static void lcd_dma_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    N770Lcd *s = opaque;
    uint16_t old = s->dma[addr / 2], v = val;

    switch (addr) {
    case D_CTRL:
        s->dma[addr / 2] = (v & ~8) | (old & ~v & 8);       /* bit 3: write 1 to clear */
        if (!(s->dma[addr / 2] & 8)) {
            qemu_irq_lower(s->dma_irq);
        }
        return;
    case D_CCR:
        s->dma[addr / 2] = v;
        if ((v & ~old & 0x80) && (s->dma[D_CTRL / 2] & 0x100)) {
            lcd_dma_run(s);
        } else if (!(v & 0x80)) {
            timer_del(s->dma_timer);
        }
        return;
    }
    s->dma[addr / 2] = v;
}

static const MemoryRegionOps lcd_dma_ops = {
    .read = lcd_dma_read,
    .write = lcd_dma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 2, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

/* ---- the panel: MIPI DCS over uWire -------------------------------------------------------------- */

#define N770_PANEL_ID 0x450000          /* "Moscow" for NoLo, lph8923 for Linux [V: 0x45 in the first byte] */

void n770_panel_send(void *opaque, uint16_t w, int nbits)
{
    N770Lcd *s = &n770_lcd;

    if (nbits == 10) {                  /* NoLo's multi-byte reads: one more clock before the reply [V 0x10408750] */
        w >>= 1;
    }
    if (w & 0x100) {
        return;                         /* a parameter: none matters here */
    }
    s->resp = 0;
    switch (w & 0xff) {
    case 0x01: s->on = false; s->asleep = true; break;
    case 0x04: s->resp = N770_PANEL_ID << 8; break;
    case 0x09: s->resp = (s->asleep ? 0x00400000u : 0x00420000u) | (s->on ? 0x0400 : 0); break;
    case 0x0c: s->resp = 0x55u << 24; break;
    case 0x0f: s->resp = (uint32_t)s->selfcheck << 24; break;
    case 0x10: s->asleep = true; break;
    case 0x11: s->asleep = false; s->selfcheck ^= 0x40; break;
    case 0x28: s->on = false; break;
    case 0x29: s->on = true; break;
    case 0xda: s->resp = (N770_PANEL_ID >> 16 & 0xff) << 24; break;
    }
    s->dirty = true;
    qemu_log_mask(LOG_UNIMP, "n770-panel: command %02x\n", w & 0xff);
}

uint16_t n770_panel_receive(void *opaque, int nbits)
{
    N770Lcd *s = &n770_lcd;
    uint16_t v = s->resp >> 24;         /* a byte a transfer, whether 8 bits or 9 (the turn-around clock) */

    s->resp <<= 8;
    return v;
}

/* ---- the console --------------------------------------------------------------------------------- */

static void n770_lcd_invalidate(void *opaque)
{
    ((N770Lcd *)opaque)->invalidate = true;
}

static bool n770_lcd_draw(void *opaque)
{
    N770Lcd *s = opaque;
    DisplaySurface *ds = qemu_console_surface(s->con);
    bool lit = s->on && !s->asleep;

    if (surface_width(ds) != W || surface_height(ds) != H) {
        qemu_console_resize(s->con, W, H);
        ds = qemu_console_surface(s->con);
        s->invalidate = true;
    }
    if (!s->dirty && !s->invalidate) {
        return true;
    }
    s->dirty = s->invalidate = false;
    for (int y = 0; y < H; y++) {
        uint32_t *d = (uint32_t *)(surface_data(ds) + y * surface_stride(ds));

        for (int x = 0; x < W; x++) {
            uint16_t p = s->pixel[y][x];
            uint32_t r = p >> 11, g = p >> 5 & 0x3f, b = p & 0x1f;

            d[x] = lit ? (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2) : 0;
        }
    }
    qemu_console_update(s->con, 0, 0, W, H);
    return true;
}

static const GraphicHwOps n770_lcd_gfx_ops = {
    .invalidate = n770_lcd_invalidate,
    .gfx_update = n770_lcd_draw,
};

static void n770_lcd_reset(void *opaque)
{
    N770Lcd *s = opaque;

    memset(s->reg, 0, sizeof(s->reg));
    memset(s->sossi, 0, sizeof(s->sossi));
    memset(s->dma, 0, sizeof(s->dma));
    s->cur = s->nchunk = s->wx = s->wy = 0;
    s->on = false;
    s->asleep = true;
    s->selfcheck = 0xb0;                /* register load and glass tests passed (as nseries.c) */
    s->dirty = true;
    timer_del(s->dma_timer);
    qemu_irq_lower(s->dma_irq);
}

void n770_lcd_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu)
{
    N770Lcd *s = &n770_lcd;

    memory_region_init_io(&s->sossi_mr, NULL, &sossi_ops, s, "nokia770.sossi", 0x40);
    memory_region_add_subregion_overlap(sys, 0xfffbac00, &s->sossi_mr, 10);
    memory_region_init_io(&s->dma_mr, NULL, &lcd_dma_ops, s, "nokia770.lcd-dma", 0x40);
    memory_region_add_subregion_overlap(sys, 0xfffee3c0, &s->dma_mr, 10);
    s->dma_irq = qdev_get_gpio_in(mpu->ih[0], OMAP_INT_DMA_LCD);
    s->dma_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, lcd_dma_done, s);
    s->con = qemu_graphic_console_create(NULL, 0, &n770_lcd_gfx_ops, s);
    qemu_console_resize(s->con, W, H);
    qemu_register_reset(n770_lcd_reset, s);
}

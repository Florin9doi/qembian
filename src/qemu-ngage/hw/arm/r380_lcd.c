/*
 * Ericsson R380: the display, 360 x 120 at 2 bits a pixel, read straight from the video memory at 0x00100000
 * (no address register: the window server's driver writes there [V run]). Pixel layout: r380_lcd.h.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "ui/console.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "r380_lcd.h"

void r380_lcd_new(hwaddr base);

typedef struct {
    QemuConsole *con;
    hwaddr base;
    bool dirty;
    uint8_t shown[R380_LCD_H][R380_LCD_ROWB];
} R380Lcd;

static bool lcd_update(void *opaque)
{
    R380Lcd *l = opaque;
    uint8_t now[R380_LCD_H][R380_LCD_ROWB];
    DisplaySurface *surf = qemu_console_surface(l->con);
    uint8_t *dst;
    int stride;

    for (int y = 0; y < R380_LCD_H; y++) {
        address_space_read(&address_space_memory, l->base + y * R380_LCD_STRIDE, MEMTXATTRS_UNSPECIFIED,
                           now[y], R380_LCD_ROWB);
    }
    if (!l->dirty && !memcmp(now, l->shown, sizeof(now))) {
        return true;
    }
    memcpy(l->shown, now, sizeof(now));
    l->dirty = false;
    if (surface_width(surf) != R380_LCD_W || surface_height(surf) != R380_LCD_H) {
        qemu_console_resize(l->con, R380_LCD_W, R380_LCD_H);
        surf = qemu_console_surface(l->con);
    }
    dst = surface_data(surf);
    stride = surface_stride(surf);
    for (int y = 0; y < R380_LCD_H; y++) {
        r380_lcd_row(l->shown[y], (uint32_t *)(dst + y * stride));
    }
    qemu_console_update_full(l->con);
    return true;
}

static void lcd_invalidate(void *opaque)
{
    ((R380Lcd *)opaque)->dirty = true;
}

static const GraphicHwOps lcd_ops = {
    .gfx_update = lcd_update,
    .invalidate = lcd_invalidate,
};

void r380_lcd_new(hwaddr base)
{
    R380Lcd *l = g_new0(R380Lcd, 1);

    l->base = base;
    l->dirty = true;
    l->con = qemu_graphic_console_create(NULL, 0, &lcd_ops, l);
    qemu_console_resize(l->con, R380_LCD_W, R380_LCD_H);
}

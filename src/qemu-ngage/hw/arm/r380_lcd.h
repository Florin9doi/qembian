/*
 * Ericsson R380: the display (r380_lcd.c). The pixel layout is in r380_lcd_row(), free of QEMU types so that
 * tests/r380_board_test.c can check it. SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_R380_LCD_H
#define HW_ARM_R380_LCD_H

#include <stdint.h>

#define R380_LCD_W       360
#define R380_LCD_H       120
#define R380_LCD_STRIDE  0x100u      /* bytes from one row to the next [V the clear loop at 0x81034E10] */
#define R380_LCD_ROWB    (R380_LCD_W / 4)

/*
 * One row of video memory (R380_LCD_ROWB bytes) to R380_LCD_W pixels 0x00RRGGBB.
 * 2 bits a pixel, the first pixel in bits 0-1 [V by eye: MSB-first gives broken glyphs]; the row is shown from its
 * last pixel to its first [V by eye: the splash screen's text reads mirrored otherwise]; 3 = white, 0 = black
 * [V by eye: the splash background is 0xFF] with a linear ramp between [I: the grey table at 0x11FF00 is not
 * applied]; shown in a reflective panel's light green-grey (the Nokia 9000 board's colours, nokia9000.c) [I: the
 * real panel's tint is not measured].
 */
static inline void r380_lcd_row(const uint8_t *src, uint32_t *dst)
{
    for (unsigned x = 0; x < R380_LCD_W; x++) {
        unsigned p = R380_LCD_W - 1 - x;
        unsigned v = (src[p >> 2] >> ((p & 3) * 2)) & 3;

        dst[x] = (0xb8 * v / 3) << 16 | (0xc8 * v / 3) << 8 | (0xa8 * v / 3);
    }
}

#endif

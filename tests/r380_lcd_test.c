/*
 * r380_lcd_row (src/qemu-ngage/hw/arm/r380_lcd.h): the R380's 2-bit video memory to pixels.
 *   cc -I src/qemu-ngage/hw/arm -o /tmp/r380_lcd_test tests/r380_lcd_test.c && /tmp/r380_lcd_test
 * Regressions: the first render read the pixels MSB-first (broken glyphs) and left to right (the splash text
 * mirrored); 3 is the light colour (the splash background is 0xFF).
 */
#include <stdio.h>
#include <string.h>
#include "r380_lcd.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main(void)
{
    uint8_t row[R380_LCD_ROWB];
    uint32_t px[R380_LCD_W];
    const uint32_t light = 0xb8c8a8, dark = 0;

    /* all 0xFF: the whole row light (the splash background) */
    memset(row, 0xff, sizeof(row));
    r380_lcd_row(row, px);
    CHECK(px[0] == light && px[R380_LCD_W - 1] == light);

    /* the first pixel (byte 0 bits 0-1) is the rightmost on screen */
    memset(row, 0xff, sizeof(row));
    row[0] = 0xfc;
    r380_lcd_row(row, px);
    CHECK(px[R380_LCD_W - 1] == dark);
    CHECK(px[R380_LCD_W - 2] == light);
    CHECK(px[0] == light);

    /* byte 0 bits 6-7 = the fourth pixel from the right */
    memset(row, 0xff, sizeof(row));
    row[0] = 0x3f;
    r380_lcd_row(row, px);
    CHECK(px[R380_LCD_W - 4] == dark && px[R380_LCD_W - 1] == light);

    /* the last byte's bits 6-7 = the leftmost pixel */
    memset(row, 0xff, sizeof(row));
    row[R380_LCD_ROWB - 1] = 0x3f;
    r380_lcd_row(row, px);
    CHECK(px[0] == dark && px[1] == light);

    /* the ramp: 1 and 2 are thirds of the light colour */
    memset(row, 0, sizeof(row));
    row[0] = 0x01 | 0x02 << 2;
    r380_lcd_row(row, px);
    CHECK(px[R380_LCD_W - 1] == ((0xb8 / 3) << 16 | (0xc8 / 3) << 8 | 0xa8 / 3));
    CHECK(px[R380_LCD_W - 2] == ((0xb8 * 2 / 3) << 16 | (0xc8 * 2 / 3) << 8 | 0xa8 * 2 / 3));

    printf(fails ? "r380_lcd: %d failures\n" : "r380_lcd: ok\n", fails);
    return fails != 0;
}

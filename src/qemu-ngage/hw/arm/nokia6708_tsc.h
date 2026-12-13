/*
 * Nokia 6708: the TSC2301 touch-screen / audio controller on the OMAP Microwire, chip select 0, as exyin.dll
 * (touch, through euwire.dll) drives it. Plain C (no QEMU headers): tests/n6708_tsc_test.c checks it on the host;
 * nokia6708.c joins it to the Microwire, the /DAV line (GPIO bit 2) and a conversion timer (H-6708-touch).
 *
 * Protocol [V traffic + exyin 0x5057209C / 0x50572120]: a 16-bit command word, bit 15 = read, bits 14:11 the page,
 * bits 10:5 the register; then the data words, the register counting up. exyin writes one word per command and
 * reads N words after a read command (X and Y: one transfer of 16 + 16 bits, then 16 more).
 * Registers used [V exyin tables 0x5057418C..0x505741F4; meanings as the TSC210x family's register map, which
 * QEMU's old tsc210x.c also follows (naming reference only), and consistent with every access exyin makes]:
 *   page 0  conversion results: 0 X, 1 Y, 2 Z1, 3 Z2, 4 keypad data, 5 BAT1, 6 BAT2, 7 AUX1, 8 AUX2, 9 TEMP1,
 *           10 TEMP2; register 0x0C written 0 (not in that map [doubt])
 *   page 1  0 ADC control, 1 keypad control, 2 DAC control (0), 3 reference (0x18), 4 reset (0xBB00),
 *           5 configuration (0xFFFE), 6 secondary configuration, 0x10 keypad mask
 *   page 2  the audio codec (sound driver; kept, not modelled)
 * ADC control: bit 15 written = the chip runs the touch scan itself (exyin 0x87F6: X/Y scan, pen-driven), 0 = host
 * started; bit 14 = stop; bits 9:8 the resolution (3 = 12 bits: results right-aligned); bits 13:10 the function
 * (1 X/Y, 2 X/Y/Z, 3 X, 4 Y, 5 Z, 6 BAT1, 7 BAT2, 8 AUX1, 9 AUX scan, 10 TEMP1, 11 port scan, 12 TEMP2:
 * the family's table; exyin reads AUX1 at register 7 after function 8 [V]). Read back: bit 15 = pen touching,
 * bit 14 = idle, the rest as written: exyin's pen-up test wants exactly 0x47F6 with the pen lifted
 * (0x505725B4) [V].
 * /DAV (active low) falls when a conversion is done and rises when page 0 is read [I]; with the pen down in the
 * chip-run scan the next conversion follows each read (exyin reads X/Y on every DAV, 0x50572634) [V code].
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA6708_TSC_H
#define NOKIA6708_TSC_H

#include <stdbool.h>
#include <stdint.h>

#define N6708_TSC_W 208             /* the screen, pixels */
#define N6708_TSC_H 320

typedef struct N6708Tsc {
    uint16_t reg[3][64];            /* pages 0-2 as written (page 0 = the results) */
    enum { N6708_TSC_CMD, N6708_TSC_WRITE, N6708_TSC_READ } st;
    unsigned page, addr;
    bool pen;                       /* touching */
    uint16_t rx, ry;                /* the pen's raw X / Y (12 bits) */
    bool dav;                       /* results waiting: /DAV low */
    bool pending;                   /* a conversion is under way (the board's timer ends it) */
    unsigned conversions;           /* done (tests, log) */
} N6708Tsc;

void n6708_tsc_reset(N6708Tsc *s);
/* a word sent on chip select 0 / one read back */
void n6708_tsc_send(N6708Tsc *s, uint16_t word);
uint16_t n6708_tsc_receive(N6708Tsc *s);
/* the pen touches (rx, ry raw) or lifts */
void n6708_tsc_pen(N6708Tsc *s, bool down, uint16_t rx, uint16_t ry);
/* the conversion under way ends: results in page 0, /DAV low */
void n6708_tsc_convert(N6708Tsc *s);

/*
 * Screen pixel -> the raw X / Y exyin's calibration maps there. w = the six words at super page 0x40000994
 * (physical 0x10400994 [V gva2gpa]), exyin 0x505721A0 [V]:
 *   sx = (w0 x + w2 y + w4) >> 22,  sy = (w1 x + w3 y + w5) >> 22.
 */
void n6708_tsc_raw(const int32_t w[6], int sx, int sy, uint16_t *rx, uint16_t *ry);

/* the words the phone had after its first boot [V run 2026-12-14], for a phone whose super page is not set yet */
static const int32_t n6708_tsc_cal_default[6] = {
    0x00053d5d, (int32_t)0xfffff4f1, (int32_t)0xfffffdee, (int32_t)0xfff9aab8, (int32_t)0xf11b9403, 0x59ed37f3,
};

#endif

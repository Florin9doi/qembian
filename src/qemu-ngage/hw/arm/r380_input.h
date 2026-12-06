/*
 * Ericsson R380: the touch screen, the pen and the flip (r380_input.c). The arithmetic is here, free of QEMU
 * types, for tests/r380_input_test.c. SPDX-License-Identifier: GPL-2.0-or-later
 *
 * [V Exyin.dll, RAM copy 0x81069670.., from the kernel's interrupt table at 0x81184398]:
 *   line 24 PenDown: ISR 0x8106A3CC masks its line and starts a 150-tick timer that unmasks it again; the line is set
 *     to trigger type 0 (0x8106A370), the same type the flip gets while its pin is high: active low [I]
 *   line 23 TouchScreen: ISR 0x8106A29C reads one sample (0xC0810) and queues the DFC 0x81069FAC; type 1
 *   0xC0810 (32-bit): bits 0-9 = raw B (0x81003D50), bits 16-25 = raw A (0x81003D68), bit 31 = 0 while the pen
 *     is down (0x81003D88: pen = !bit31)
 *   0xC0808 bit 0, 0xC0814 = 13000, 0xC0818 = 26000, 0xC081C = 13000: set up once (0x81069EB0) [I: converter
 *     enable and timing; not modelled]
 *   the DFC: x = (24897 B + 292 A - 1249999) >> 16 clamped to 0..359, y = (85 B - 9251 A + 8638307) >> 16 clamped
 *     to 0..119 (the default calibration at 0x81180244, 0x81069EB0; the user's calibration replaces it); its
 *     first pen-down sample is dropped, the second gives EButton1Down (10), later ones EPointerMove (1) when the
 *     point changed, a pen-up sample EButton1Up (11)
 * The flip [V EKeyb.dll 0x81069840]: bit 9 of the 16-bit input port 0xC0108 (0x81004658); line 17 (Flip) gets
 *   trigger type 0 while the bit is set and type 1 while it is clear, so it fires on the next change; each change
 *   is a key press (down + up) of scan code 0x100 (bit set) or 0x101 (bit clear).
 * The phone keys (digits, Yes, No, clr, <, >) are on the flip and press on the touch screen [V: a key fault is fixed
 * by touch screen calibration]; volume and voice memo are separate keys [I: on the GSM side, not found here].
 */
#ifndef HW_ARM_R380_INPUT_H
#define HW_ARM_R380_INPUT_H

#include <stdint.h>
#include <stdbool.h>

#define R380_TOUCH_BASE   0x000C0800u
#define R380_TOUCH_SAMPLE 0x10u
#define R380_PORT_IN      0x000C0108u
#define R380_FLIP_BIT     0x0200u
#define R380_LINE_FLIP    17
#define R380_LINE_TOUCH   23
#define R380_LINE_PEN     24

/* the raw pair (A, B) that the default calibration maps to the centre of screen pixel (x, y) */
static inline void r380_touch_raw(unsigned x, unsigned y, unsigned *a, unsigned *b)
{
    const double X = 65536.0 * (x + 0.5) + 1249999.0, Y = 65536.0 * (y + 0.5) - 8638307.0;
    const double det = 24897.0 * -9251.0 - 292.0 * 85.0;
    double rb = (X * -9251.0 - 292.0 * Y) / det, ra = (24897.0 * Y - 85.0 * X) / det;

    *b = rb < 0 ? 0 : rb > 1023 ? 1023 : (unsigned)(rb + 0.5);
    *a = ra < 0 ? 0 : ra > 1023 ? 1023 : (unsigned)(ra + 0.5);
}

/* the driver's own mapping (0x8106A170), for the tests */
static inline void r380_touch_map(unsigned a, unsigned b, int *x, int *y)
{
    int32_t px = (24897 * (int32_t)b + 292 * (int32_t)a - 1249999) >> 16;
    int32_t py = (85 * (int32_t)b - 9251 * (int32_t)a + 8638307) >> 16;

    *x = px < 0 ? 0 : px > 359 ? 359 : px;
    *y = py < 0 ? 0 : py > 119 ? 119 : py;
}

/* the sample register 0xC0810 */
static inline uint32_t r380_touch_sample(bool down, unsigned a, unsigned b)
{
    return (down ? 0 : 0x80000000u) | (a & 0x3ffu) << 16 | (b & 0x3ffu);
}

/* an external pin's interrupt line: trigger type 1 (bit in the controller's +0x0C) = active high, type 0 = active
 * low [I from the flip: the driver picks the type that fires on the pin's next change] */
static inline bool r380_pin_asserted(bool type1, bool pin)
{
    return type1 ? pin : !pin;
}

#endif

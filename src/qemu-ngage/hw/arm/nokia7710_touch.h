/*
 * Nokia 7710 (RM-12) touch screen: screen pixel -> the raw 12-bit X/Y that exyin.dll's calibration maps
 * there. Plain C (no QEMU headers) so tests/nokia7710_touch_test.c can check it on the host.
 * w = the six calibration words in exyin's layout (super page 0x40000994, exyin 0x500C8690 [V]):
 *   sx = (w0 x + w2 y + w4) >> 16,  sy = (w3 x + w1 y + w5) >> 16.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA7710_TOUCH_H
#define NOKIA7710_TOUCH_H

#include <stdbool.h>
#include <stdint.h>

/* exyin's defaults (0x500C828C) [V] */
static const int32_t rm12_cal_default[6] = { 11463, 6159, -25, -2, -2310033, -2175762 };

static inline void rm12_touch_raw(const int32_t w[6], int sx, int sy, int *rx, int *ry)
{
    /* aim at the pixel centre: sx*65536 + 32768 - w4 = w0 x + w2 y; sy*65536 + 32768 - w5 = w3 x + w1 y */
    double a = w[0], b = w[2], c = w[3], d = w[1];
    double u = sx * 65536.0 + 32768 - w[4], v = sy * 65536.0 + 32768 - w[5];
    double det = a * d - b * c;
    double x = det ? (u * d - b * v) / det : 0, y = det ? (a * v - c * u) / det : 0;
    int ix = (int)(x + 0.5), iy = (int)(y + 0.5);

    *rx = ix < 0 ? 0 : ix > 4095 ? 4095 : ix;
    *ry = iy < 0 ? 0 : iy > 4095 ? 4095 : iy;
}

/*
 * /PENIRQ (low while touched). exyin masks the pin for each burst of samples (~10 ms of every 20 while the pen is down)
 * [V run], and MPUIO drops an edge under the mask: a pen-up in a burst was lost and the button stayed pressed until the
 * next tap. The controller itself holds the line low while it converts [I: ADS7846], so a change waits for the end of the
 * burst: polled every RM12_PEN_POLL_NS, RM12_PEN_WAIT_MAX times at most (the pin stays masked while the driver is off).
 */
#define RM12_PEN_POLL_NS (200 * 1000)
#define RM12_PEN_WAIT_MAX 500

typedef struct {
    bool low;               /* the line: low = touched */
    unsigned waited;
} Rm12PenLine;

/* the pen is down or up, the pin masked or not: true = ask again after RM12_PEN_POLL_NS; else l->low is the line now */
static inline bool rm12_pen_line(Rm12PenLine *l, bool down, bool masked)
{
    if (l->low != down && masked && l->waited < RM12_PEN_WAIT_MAX) {
        l->waited++;
        return true;
    }
    l->waited = 0;
    l->low = down;
    return false;
}

#endif

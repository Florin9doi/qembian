/*
 * Nokia 6708: the TSC2301 on Microwire chip select 0 (nokia6708_tsc.h has the protocol and the evidence).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <string.h>
#include "nokia6708_tsc.h"

#define ADC_TSC     0x8000          /* written: the chip runs the scan; read: pen touching */
#define ADC_STOP    0x4000          /* written: stop; read: idle */
#define ADC_FN(v)   (((v) >> 10) & 0xf)

/* the values of the inputs that are not the pen [I: a charged battery, mid-scale AUX, room temperature] */
#define TSC_BAT     0x0a00
#define TSC_AUX     0x0800
#define TSC_TEMP    0x0400

static bool fn_touch(unsigned fn)
{
    return fn >= 1 && fn <= 5;
}

void n6708_tsc_reset(N6708Tsc *s)
{
    bool pen = s->pen;
    uint16_t rx = s->rx, ry = s->ry;
    unsigned conversions = s->conversions;

    memset(s, 0, sizeof(*s));
    s->pen = pen;                   /* the pen is not the chip's */
    s->rx = rx;
    s->ry = ry;
    s->conversions = conversions;
    s->reg[1][0] = ADC_STOP;
}

/* is the chip-run touch scan on (it converts whenever the pen is down)? */
static bool tsc_scan(const N6708Tsc *s)
{
    uint16_t adc = s->reg[1][0];

    return (adc & ADC_TSC) && !(adc & ADC_STOP) && fn_touch(ADC_FN(adc));
}

static void adc_write(N6708Tsc *s, uint16_t v)
{
    s->reg[1][0] = v;
    if (v & ADC_STOP) {
        s->pending = false;
    } else if (v & ADC_TSC) {
        s->pending = fn_touch(ADC_FN(v)) && s->pen && !s->dav;
    } else {
        s->pending = ADC_FN(v) != 0;    /* host-started: one conversion now */
    }
}

static void reg_write(N6708Tsc *s, unsigned page, unsigned addr, uint16_t v)
{
    if (page > 2 || addr > 63) {
        return;
    }
    if (page == 1 && addr == 4 && v == 0xbb00) {
        n6708_tsc_reset(s);
        return;
    }
    if (page == 1 && addr == 0) {
        adc_write(s, v);
        return;
    }
    s->reg[page][addr] = v;
}

static uint16_t reg_read(N6708Tsc *s, unsigned page, unsigned addr)
{
    if (page > 2 || addr > 63) {
        return 0;
    }
    if (page == 0) {
        s->dav = false;                 /* the results are taken: /DAV up */
        if (tsc_scan(s) && s->pen) {
            s->pending = true;          /* and the chip converts again */
        }
        return s->reg[0][addr];
    }
    if (page == 1 && addr == 0) {
        return (s->pen ? ADC_TSC : 0) | (s->pending ? 0 : ADC_STOP) | (s->reg[1][0] & 0x3fff);
    }
    return s->reg[page][addr];
}

void n6708_tsc_send(N6708Tsc *s, uint16_t word)
{
    if (s->st == N6708_TSC_WRITE) {
        /* one data word per command [I: all exyin's writes are; the register would count up for more] */
        reg_write(s, s->page, s->addr, word);
        s->st = N6708_TSC_CMD;
        return;
    }
    s->page = (word >> 11) & 0xf;       /* a command (also after a read: a new frame) */
    s->addr = (word >> 5) & 0x3f;
    s->st = word & 0x8000 ? N6708_TSC_READ : N6708_TSC_WRITE;
}

uint16_t n6708_tsc_receive(N6708Tsc *s)
{
    if (s->st != N6708_TSC_READ) {
        return 0;
    }
    return reg_read(s, s->page, s->addr++);
}

void n6708_tsc_pen(N6708Tsc *s, bool down, uint16_t rx, uint16_t ry)
{
    s->pen = down;
    s->rx = rx & 0xfff;
    s->ry = ry & 0xfff;
    if (down && tsc_scan(s) && !s->dav) {
        s->pending = true;
    }
}

void n6708_tsc_convert(N6708Tsc *s)
{
    uint16_t *r = s->reg[0];
    unsigned fn = ADC_FN(s->reg[1][0]);

    if (!s->pending) {
        return;
    }
    s->pending = false;
    if (fn_touch(fn) && (s->reg[1][0] & ADC_TSC) && !s->pen) {
        return;                         /* lifted before the scan ended: nothing */
    }
    switch (fn) {
    case 1: case 2: case 3: case 4: case 5:
        r[0] = s->rx;
        r[1] = s->ry;
        r[2] = s->pen ? 0x400 : 0;      /* Z1 / Z2: light touch [I]; exyin's X/Y scan does not read them */
        r[3] = s->pen ? 0x800 : 0xfff;
        break;
    case 6: r[5] = TSC_BAT; break;
    case 7: r[6] = TSC_BAT; break;
    case 8: r[7] = TSC_AUX; break;
    case 9: r[7] = TSC_AUX; break;          /* AUX scan: AUX1 again */
    case 10: r[9] = TSC_TEMP; break;
    case 11: r[5] = r[6] = TSC_BAT; r[7] = r[8] = TSC_AUX; break;
    case 12: r[10] = TSC_TEMP; break;
    default: return;
    }
    s->dav = true;
    s->conversions++;
}

void n6708_tsc_raw(const int32_t w[6], int sx, int sy, uint16_t *rx, uint16_t *ry)
{
    /* aim at the pixel centre: (sx << 22) + 2^21 - w4 = w0 x + w2 y; (sy << 22) + 2^21 - w5 = w1 x + w3 y */
    double a = w[0], b = w[2], c = w[1], d = w[3];
    double u = sx * 4194304.0 + 2097152 - w[4], v = sy * 4194304.0 + 2097152 - w[5];
    double det = a * d - b * c;
    double x = det ? (u * d - b * v) / det : 0, y = det ? (a * v - c * u) / det : 0;
    int ix = (int)(x + 0.5), iy = (int)(y + 0.5);

    *rx = ix < 0 ? 0 : ix > 4095 ? 4095 : ix;
    *ry = iy < 0 ? 0 : iy > 4095 ? 4095 : iy;
}

/*
 * Host unit test of src/qemu-ngage/hw/arm/nokia6708_tsc.c (the Nokia 6708's TSC2301 touch screen as exyin.dll
 * drives it over the Microwire).
 *   cc -std=gnu11 -Wall -o build/n6708_tsc_test tests/n6708_tsc_test.c \
 *      src/qemu-ngage/hw/arm/nokia6708_tsc.c && build/n6708_tsc_test
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../src/qemu-ngage/hw/arm/nokia6708_tsc.h"

static void wr(N6708Tsc *s, unsigned page, unsigned reg, uint16_t v)
{
    n6708_tsc_send(s, page << 11 | reg << 5);
    n6708_tsc_send(s, v);
}

static uint16_t rd(N6708Tsc *s, unsigned page, unsigned reg)
{
    n6708_tsc_send(s, 0x8000 | page << 11 | reg << 5);
    return n6708_tsc_receive(s);
}

/* exyin's start-up table (0x5057418C), as the traffic showed it */
static void exyin_init(N6708Tsc *s)
{
    n6708_tsc_reset(s);
    wr(s, 1, 4, 0xbb00);
    wr(s, 0, 0xc, 0);
    wr(s, 0, 0xc, 0);
    wr(s, 1, 3, 0x18);
    wr(s, 1, 5, 0xfffe);
    wr(s, 1, 2, 0);
    wr(s, 1, 0, 0x0ffe);
    wr(s, 1, 0, 0x87f6);
}

/* command words: page / register from bits 14:11 / 10:5, writes land, the register counts up on reads */
static void command_words_address_registers(void)
{
    N6708Tsc s = { 0 };

    n6708_tsc_reset(&s);
    wr(&s, 1, 3, 0x18);
    wr(&s, 2, 5, 0xffe4);
    assert(s.reg[1][3] == 0x18 && s.reg[2][5] == 0xffe4);
    s.reg[0][0] = 0x123;
    s.reg[0][1] = 0x456;
    n6708_tsc_send(&s, 0x8000);         /* read page 0 from X: X then Y */
    assert(n6708_tsc_receive(&s) == 0x123);
    assert(n6708_tsc_receive(&s) == 0x456);
    wr(&s, 1, 3, 0x19);                 /* the next word after a read is a new command */
    assert(s.reg[1][3] == 0x19);
    assert(n6708_tsc_receive(&s) == 0); /* a read with no read command */
    n6708_tsc_send(&s, 0xffff);         /* page 15 register 63: out of range, ignored */
    n6708_tsc_send(&s, 0x1234);
    n6708_tsc_send(&s, 0x8000 | 15 << 11);
    assert(n6708_tsc_receive(&s) == 0);
}

/* pen down in the chip-run X/Y scan: a conversion, /DAV, X/Y read, again while touching, none after lifting */
static void pen_scan_repeats_while_down(void)
{
    N6708Tsc s = { 0 };

    exyin_init(&s);
    assert(!s.pending && !s.dav);       /* no pen: the scan waits */
    n6708_tsc_pen(&s, true, 0x321, 0x654);
    assert(s.pending);
    n6708_tsc_convert(&s);
    assert(s.dav && !s.pending && s.conversions == 1);
    n6708_tsc_send(&s, 0x8000);
    assert(n6708_tsc_receive(&s) == 0x321 && !s.dav);
    assert(n6708_tsc_receive(&s) == 0x654);
    assert(s.pending);                  /* the next conversion follows the read */
    n6708_tsc_pen(&s, true, 0x322, 0x655);
    n6708_tsc_convert(&s);
    assert(s.dav && s.conversions == 2 && s.reg[0][0] == 0x322);
    rd(&s, 0, 0);
    n6708_tsc_pen(&s, false, 0, 0);
    n6708_tsc_convert(&s);              /* lifted before the scan ended */
    assert(!s.dav && s.conversions == 2);
    n6708_tsc_convert(&s);              /* nothing under way: nothing */
    assert(s.conversions == 2);
}

/* exyin's pen-up test (0x50572524) reads the ADC register and wants exactly 0x47F6 with the pen lifted */
static void adc_readback_pen_status(void)
{
    N6708Tsc s = { 0 };

    exyin_init(&s);
    assert(rd(&s, 1, 0) == 0x47f6);
    n6708_tsc_pen(&s, true, 100, 100);
    assert(rd(&s, 1, 0) != 0x47f6 && (rd(&s, 1, 0) & 0x8000));
    n6708_tsc_convert(&s);
    rd(&s, 0, 0);
    n6708_tsc_pen(&s, false, 0, 0);
    n6708_tsc_convert(&s);
    assert(rd(&s, 1, 0) == 0x47f6);
}

/* Regression port_scan_aux_no_dav: exyin's port scan (0x505728B8) stops the scan (0x63F6), reads X/Y, starts a
 * host-run AUX1 conversion (0x23F6) and waits for /DAV to read register 7; with no TSC2301 on the Microwire /DAV
 * never fell and exyin stayed in state 14 for good (the touch screen with it). */
static void port_scan_aux_dav(void)
{
    N6708Tsc s = { 0 };

    exyin_init(&s);
    wr(&s, 1, 0, 0x63f6);
    n6708_tsc_send(&s, 0x8000);
    n6708_tsc_receive(&s);
    n6708_tsc_receive(&s);
    wr(&s, 1, 0, 0x23f6);
    assert(s.pending);                  /* host-run: converts with no pen */
    n6708_tsc_convert(&s);
    assert(s.dav);
    assert(rd(&s, 0, 7) != 0 && !s.dav);
    assert(!s.pending);                 /* one conversion only */
    wr(&s, 0, 0xc, 0);
    wr(&s, 1, 0, 0x87f6);               /* back to the touch scan */
    assert(!s.pending && rd(&s, 1, 0) == 0x47f6);
}

/* stop (bit 14) cancels a conversion; reset (0xBB00) clears the chip but not the pen */
static void stop_and_reset(void)
{
    N6708Tsc s = { 0 };

    exyin_init(&s);
    n6708_tsc_pen(&s, true, 5, 6);
    assert(s.pending);
    wr(&s, 1, 0, 0x63f6);
    assert(!s.pending);
    n6708_tsc_convert(&s);
    assert(!s.dav);
    wr(&s, 1, 3, 0x18);
    wr(&s, 1, 4, 0xbb00);
    assert(s.reg[1][3] == 0 && s.pen && s.rx == 5);
    n6708_tsc_pen(&s, true, 5, 6);      /* the scan is off after a reset: no conversion */
    assert(!s.pending);
}

/* screen -> raw inverts exyin's transform (0x505721A0) to the same pixel, corners included */
static void calibration_round_trip(void)
{
    const int32_t *w = n6708_tsc_cal_default;
    static const int pts[][2] = { { 0, 0 }, { 207, 0 }, { 0, 319 }, { 207, 319 }, { 104, 160 }, { 13, 250 } };

    for (unsigned i = 0; i < sizeof(pts) / sizeof(pts[0]); i++) {
        uint16_t rx, ry;

        n6708_tsc_raw(w, pts[i][0], pts[i][1], &rx, &ry);
        int sx = (int)(((int64_t)w[0] * rx + (int64_t)w[2] * ry + w[4]) >> 22);
        int sy = (int)(((int64_t)w[1] * rx + (int64_t)w[3] * ry + w[5]) >> 22);
        if (sx != pts[i][0] || sy != pts[i][1]) {
            fprintf(stderr, "pixel %d,%d -> raw %u,%u -> %d,%d\n", pts[i][0], pts[i][1], rx, ry, sx, sy);
            abort();
        }
    }
    {
        uint16_t rx, ry;
        const int32_t zero[6] = { 0 };

        n6708_tsc_raw(zero, 50, 50, &rx, &ry);      /* singular: 0, no division by zero */
        assert(rx == 0 && ry == 0);
        n6708_tsc_raw(w, -500, 5000, &rx, &ry);     /* far off the screen: clamped to 12 bits */
        assert(rx <= 4095 && ry <= 4095);
    }
}

int main(void)
{
    command_words_address_registers();
    pen_scan_repeats_while_down();
    adc_readback_pen_status();
    port_scan_aux_dav();
    stop_and_reset();
    calibration_round_trip();
    printf("n6708_tsc_test: OK\n");
    return 0;
}

/*
 * Reading back a DCS panel on the OMAP1710's SPI pins, as d_display.ldd of the Nokia N92 (RM-100) and N71 (RM-67) does it.
 * No QEMU types (tests/nokia6630_lcd_ssi_test.c).
 *
 * Commands and parameters go out through the SPI as 9-bit words (bit 8 = data). A READ is bit-banged: the driver turns
 * the pins into GPIOs, selects the panel (chip select low), clocks the 9-bit command out (data set while the clock is
 * low, taken on its rising edge), and clocks the answer in, high bit first, sampled while the clock is high; an answer of more
 * than one byte has one dummy clock first [V Ghidra: N92 0xF80B1B34, 0xF80B1A98].
 *
 * The driver reads the display status (09, RDDST) again and again and compares it with the state it set
 * (0xF80A894C); a difference means a crashed panel and it sets BOTH displays up again. With 0 as the answer that
 * happened twice a second: the pictures drawn in between were lost and the home screen never changed again.
 * RDDST: bit 31 booster on (awake), 30-26 = MADCTL bits 7-3, 22-20 pixel format, 19 idle, 18 partial, 17 awake, 16 normal
 * mode, 10 display on [V: the driver's values 0x80530400 / 0x80560400 cover, 0x8073041E / 0x8076041E N92 main,
 * | 0x68000000 for MADCTL D4]. LOW: the N92's main panel also has bits 1-4 set (its power-on waits for them).
 * RDDID (04): 29 00 15, a maker the driver knows (0x10 0x29 0x45 0x83 0xC7 0xFE, 0xF80A8270) [I which panel].
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA6630_DCS_H
#define NOKIA6630_DCS_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

typedef struct Rm1Dcs {
    uint32_t low;                       /* status bits this panel always has */
    uint8_t cmd, madctl, colmod;
    bool awake, on, idle, partial;
    /* the bit-banged read */
    bool sel, clk;
    unsigned nbit;                      /* clocks since the select */
    uint16_t in;                        /* the command, as it arrives */
    uint8_t ans[4];
    unsigned nans;
} Rm1Dcs;

static inline void rm1_dcs_reset(Rm1Dcs *p)
{
    uint32_t low = p->low;

    memset(p, 0, sizeof(*p));
    p->low = low;
    p->colmod = 6;
}

static inline uint32_t rm1_dcs_status(const Rm1Dcs *p)
{
    uint32_t v = p->low | (uint32_t)(p->madctl & 0xf8) << 23 | (uint32_t)(p->colmod & 7) << 20;

    v |= p->awake ? 0x80020000u : 0;
    v |= p->idle ? 0x80000u : 0;
    v |= p->partial ? 0x40000u : 0x10000u;
    v |= p->on ? 0x400u : 0;
    return v;
}

/* a 9-bit word written to the panel */
static inline void rm1_dcs_word(Rm1Dcs *p, uint16_t w)
{
    uint8_t b = w;

    if (w & 0x100) {
        if (p->cmd == 0x36) {
            p->madctl = b;
        } else if (p->cmd == 0x3a) {
            p->colmod = b;
        }
        return;
    }
    p->cmd = b;
    switch (b) {
    case 0x01: rm1_dcs_reset(p); break;
    case 0x10: p->awake = false; break;
    case 0x11: p->awake = true; break;
    case 0x12: p->partial = true; break;
    case 0x13: p->partial = false; break;
    case 0x28: p->on = false; break;
    case 0x29: p->on = true; break;
    case 0x38: p->idle = false; break;
    case 0x39: p->idle = true; break;
    }
}

/* chip select: LOW selects */
static inline void rm1_dcs_select(Rm1Dcs *p, bool level)
{
    p->sel = !level;
    p->nbit = 0;
    p->in = 0;
    p->nans = 0;
}

/* the clock pin moves; DATA is the phone's data level. True: *OUT is what the panel now puts on the data line */
static inline bool rm1_dcs_clock(Rm1Dcs *p, bool level, bool data, bool *out)
{
    bool rose = level && !p->clk;
    unsigned n;

    p->clk = level;
    if (!rose || !p->sel) {
        return false;
    }
    n = p->nbit++;
    if (n < 9) {
        p->in = p->in << 1 | data;
        if (n == 8) {
            uint32_t st = rm1_dcs_status(p);

            if (p->in == 0x04) {
                p->ans[0] = 0x29;
                p->ans[1] = 0x00;
                p->ans[2] = 0x15;
                p->nans = 3;
            } else if (p->in == 0x09) {
                for (int i = 0; i < 4; i++) {
                    p->ans[i] = st >> (24 - 8 * i);
                }
                p->nans = 4;
            } else {
                rm1_dcs_word(p, p->in);
            }
        }
        return false;
    }
    if (n == 9) {                       /* the dummy clock */
        *out = false;
        return true;
    }
    n -= 10;
    *out = n / 8 < p->nans && (p->ans[n / 8] >> (7 - n % 8) & 1);
    return true;
}

#endif

/*
 * H-rae3-ccont: the Nokia 9210 / 9210i power chip (DCT3 CCONT) on cmt.ext's byte serial bus at 0x05012000, as far
 * as its real-time clock goes. No QEMU types: tests/nokia9210_ccont_test.c.
 *
 * Bus [V cmt.ext 9210 0x50A1DE8C / 0x50A1DFB4, 9210i 0x50E1B364 / 0x50E1B48C]: +0xB4 = 0x22 (a mode, ignored);
 * +0xB0 transmits a byte; +0x1B4 status (bit 1 sent, bit 2 received: always set, the catch-all's ready bits);
 * +0x1B0 the received byte. A write is an address byte (chip register << 3, bit 2 clear) then the data byte; a
 * read is the address byte with bit 2 set, then the answer is at +0x1B0.
 * cmt.ext's logical registers map to chip addresses through a table [V 9210 0x50B7C800, 9210i 0x50F7C130]:
 *   chip 7 (0x38) read: seconds (driver mask 0x3F); bit 7 = running (alarm set refuses with it clear) [I meaning]
 *   chip 8 (0x40) read: minutes;  chip 9 (0x48) read: hours (mask 0x1F)
 *   chip 10 (0x50) read/write: days (mask 0x3F; 0x3F = never set). The clock driver folds whole days into its
 *        base date (permanent memory record 0x403) and writes 0 here [V 9210i 0x50DC9B98 / 0x50E1D7FC]
 *   chip 11, 12 (0x58, 0x60): alarm minutes, hours (bit 7 = on); chip 13 (0x68): calibration
 *   chip 14 (0x70) read: status; bit 0 = the clock kept its power [I meaning; V use: 9210i 0x50DC94C0 sets the
 *        "clock valid" flag 0x800356B4 from it]. Left 0 ("lost"), which is true here: neither this chip nor the
 *        permanent memory is kept across runs. cmt.ext then resets its clock at every boot (0x50DCA010 ->
 *        0x50DCA200): days = 0 and the base = its factory date, which the board makes the host's UTC midnight
 *        (H-rae5-rtc-base). With bit 0 set the base came from the erased record (-1 s: 01/01/2050) [V run]
 *   chip 7, 8 (0x38, 0x40) written: other control registers (the same addresses as the counters, write side)
 * The counters run from `zero`, a host time (seconds) given by the board: elapsed = now - zero; whole days up to
 * 0x3E (0x3F would read as "never set"). Everything else keeps what was written.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA9210_CCONT_H
#define NOKIA9210_CCONT_H

#include <stdint.h>
#include <stdbool.h>

typedef struct {
    uint8_t wr[32];         /* written values, by chip register */
    int64_t zero;           /* host seconds at which the counters read 0 */
    uint8_t addr;           /* the pending write's address byte */
    bool want_data;         /* the next byte is a write's data */
    uint8_t rx;             /* the byte at +0x1B0 */
} Rae3Ccont;

#define RAE3_CCONT_SEC   7
#define RAE3_CCONT_MIN   8
#define RAE3_CCONT_HOUR  9
#define RAE3_CCONT_DAYS  10
#define RAE3_CCONT_MAXDAYS 0x3e

static inline void rae3_ccont_init(Rae3Ccont *c, int64_t zero)
{
    *c = (Rae3Ccont){ .zero = zero };
}

static inline int64_t rae3_ccont_elapsed(const Rae3Ccont *c, int64_t now)
{
    return now > c->zero ? now - c->zero : 0;
}

static inline uint8_t rae3_ccont_read(const Rae3Ccont *c, unsigned reg, int64_t now)
{
    int64_t e = rae3_ccont_elapsed(c, now);
    int64_t days = e / 86400;

    switch (reg) {
    case RAE3_CCONT_SEC:
        return (uint8_t)(e % 60) | 0x80;
    case RAE3_CCONT_MIN:
        return (uint8_t)(e / 60 % 60);
    case RAE3_CCONT_HOUR:
        return (uint8_t)(e / 3600 % 24);
    case RAE3_CCONT_DAYS:
        return (uint8_t)(days > RAE3_CCONT_MAXDAYS ? RAE3_CCONT_MAXDAYS : days);
    default:
        return c->wr[reg & 31];
    }
}

static inline void rae3_ccont_write(Rae3Ccont *c, unsigned reg, uint8_t v, int64_t now)
{
    if (reg == RAE3_CCONT_DAYS) {           /* set the day count, keep the time of day */
        int64_t e = rae3_ccont_elapsed(c, now);

        c->zero = now - (int64_t)(v & 0x3f) * 86400 - e % 86400;
        return;
    }
    c->wr[reg & 31] = v;
}

/* A byte written to +0xB0. */
static inline void rae3_ccont_tx(Rae3Ccont *c, uint8_t b, int64_t now)
{
    if (c->want_data) {
        c->want_data = false;
        rae3_ccont_write(c, c->addr >> 3, b, now);
    } else if (b & 4) {
        c->rx = rae3_ccont_read(c, b >> 3, now);
    } else {
        c->addr = b;
        c->want_data = true;
    }
}

#endif

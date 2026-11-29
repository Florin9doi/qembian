/*
 * Host test of src/qemu-ngage/hw/arm/nokia9210_ccont.h (H-rae3-ccont): the 9210 / 9210i CCONT's clock on
 * cmt.ext's serial bus. Regression rae5_clock_1984_and_time_query: the counters read 0 and never moved, so the
 * 9210i's cmt.ext gave the Symbian side its factory 1984-04-01 date, and every boot asked "Time and date".
 *   cc -O2 -Wall -o build/nokia9210_ccont_test tests/nokia9210_ccont_test.c && build/nokia9210_ccont_test
 */
#include <assert.h>
#include <stdio.h>
#include "../src/qemu-ngage/hw/arm/nokia9210_ccont.h"

static Rae3Ccont c;

/* cmt.ext's read: the address byte (chip register << 3) with bit 2 set, then the byte at +0x1B0 */
static uint8_t rd(unsigned reg, int64_t now)
{
    rae3_ccont_tx(&c, reg << 3 | 4, now);
    return c.rx;
}

/* cmt.ext's write: the address byte (bit 2 clear), then the data byte */
static void wr(unsigned reg, uint8_t v, int64_t now)
{
    rae3_ccont_tx(&c, reg << 3, now);
    rae3_ccont_tx(&c, v, now);
}

/* The driver's time: s + 60 m + 3600 h + 86400 d (9210i 0x50E1D4F0, with its masks) */
static int64_t driver_time(int64_t now)
{
    return (rd(7, now) & 0x3f) + (rd(8, now) & 0x3f) * 60 + (rd(9, now) & 0x1f) * 3600 +
           (int64_t)(rd(10, now) & 0x3f) * 86400;
}

static void test_counts_from_zero(void)
{
    const int64_t zero = 1795910400;                /* a UTC midnight (2026-11-29) */

    rae3_ccont_init(&c, zero);
    assert(driver_time(zero) == 0);
    assert(driver_time(zero + 72488) == 72488);     /* 20:08:08 */
    assert((rd(7, zero + 5) & 0x3f) == 5 && (rd(7, zero + 5) & 0x80));     /* running bit */
    assert(rd(9, zero + 23 * 3600 + 59 * 60 + 59) == 23 && rd(10, zero + 86400 + 1) == 1);
    assert(driver_time(zero - 100) == 0);           /* before zero: 0, not negative */
    /* the driver's sanity check at boot (0x50E1D83C): min < 60, hour < 24, days < 15 */
    assert(rd(8, zero + 3599) < 60 && rd(9, zero + 86399) < 24 && rd(10, zero + 14 * 86400) < 15);
}

/* Days stop below 0x3F, which would mean "never set" (0x50E1D4F0 returns 0xFF for it). */
static void test_days_never_read_unset(void)
{
    rae3_ccont_init(&c, 0);
    assert((rd(10, (int64_t)200 * 86400) & 0x3f) == RAE3_CCONT_MAXDAYS);
}

/* The day fold: cmt.ext adds whole days to its base and writes days = 0; the time of day goes on. */
static void test_day_fold_keeps_time_of_day(void)
{
    const int64_t zero = 1795910400, now = zero + 2 * 86400 + 3723;

    rae3_ccont_init(&c, zero);
    assert(rd(10, now) == 2);
    wr(10, 0, now);
    assert(rd(10, now) == 0 && driver_time(now) == 3723 && driver_time(now + 10) == 3733);
    wr(10, 5, now);
    assert(driver_time(now) == 5 * 86400 + 3723);
}

/* The status register is "power lost" (bit 0 clear); other registers keep what was written; a write's data
 * byte with bit 2 set is data, not a read. */
static void test_status_and_storage(void)
{
    rae3_ccont_init(&c, 0);
    assert((rd(14, 1000) & 1) == 0);
    wr(11, 0x3b, 0);
    wr(12, 0x85, 0);
    wr(13, 0x54, 0);                                /* bit 2 set in the data byte */
    assert(rd(11, 0) == 0x3b && rd(12, 0) == 0x85 && rd(13, 0) == 0x54);
    wr(7, 0x12, 50);                                /* chip 7 written = another control register */
    assert((rd(7, 50) & 0x3f) == 50);               /* the seconds are not changed by it */
}

int main(void)
{
    test_counts_from_zero();
    test_days_never_read_unset();
    test_day_fold_keeps_time_of_day();
    test_status_and_storage();
    printf("nokia9210_ccont_test: ok\n");
    return 0;
}

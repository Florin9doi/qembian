/*
 * H-rae3-rtc: the Nokia 9210 / 9210i boot clock. No QEMU types: tests/nokia9210_rtc_test.c.
 *
 * The Symbian side has no RTC hardware [V]: the kernel's clock is a 64 Hz count in RAM (VA 0x800003C8, cleared
 * by the bootstrap; tick handler 0x50003834; ImpRtc read 0x50004CEC = count >> 6 = seconds since 2000-01-01).
 * On a cold start the kernel (9210: 0x50001F18, block at 0x500020B0; 9210i: 0x500030B0) sets it itself:
 *     dt.Set(<year of the ROM header's time 0x50000084>, EJanuary, 0, 10, 10, 0, 0);  TTime t(dt);
 *     t -= <the locale's UTC offset: 0 this early>;  ImpRtc init(t);   superpage +0x24 = t
 * so every boot came up at 01/01/2001 10:10 (shown with the Home city's offset added). On the phone the real
 * time comes later from the cellular side: cmt.ext's RTC server reads the CCONT's elapsed-time counters
 * (bus at 0x05012000: reg 9 s, 10 min, 11 h, 12 days, 0x3F = not set; read 0x50A20018) plus a base date in
 * its permanent memory (0x80035128, PMM record 0x403; 0x509CC698) [V code]. That path does not run here: the
 * cellular side never reaches its normal state (state byte 0x8000D9D5 stays '4', not '*'; the base reads
 * 0xFFFFFFFF) [V run].
 * The shortcut: the board rewrites the 12 instructions that load the Set() arguments with the host's UTC
 * date and time (QEMU -rtc), so the kernel starts from the host clock. Matched by pattern, applied only if the
 * code is exactly as expected.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA9210_RTC_H
#define NOKIA9210_RTC_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define RAE3_RTC_WORDS 12

/* The block, from "mov r0,r4" after "add r4,sp,#0x24"; 0 = any (a literal load and a bl, offsets differ). */
static const uint32_t rae3_rtc_old[RAE3_RTC_WORDS] = {
    0xe1a00004,             /* mov r0,r4                                 */
    0,                      /* ldr r1,[pc,#..]   = 0x50000084 (ROM time) */
    0,                      /* bl TDateTime(TTime)                       */
    0xe59d1024,             /* ldr r1,[sp,#0x24] year                    */
    0xe3a0300a,             /* mov r3,#10                                */
    0xe58d3000,             /* str r3,[sp]       hour                    */
    0xe58d3004,             /* str r3,[sp,#4]    minute                  */
    0xe3a03000,             /* mov r3,#0                                 */
    0xe58d3008,             /* str r3,[sp,#8]    second                  */
    0xe58d300c,             /* str r3,[sp,#0xc]  microsecond             */
    0xe1a00004,             /* mov r0,r4         the TDateTime           */
    0xe1a02003,             /* mov r2,r3         month 0 (r3 = day 0)    */
};

static inline uint32_t rae3_rtc_rd(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline void rae3_rtc_wr(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

/* Offset of the block in the first 256 KB of the ROM image, or -1 if it is not there exactly once. */
static inline long rae3_rtc_find(const uint8_t *rom, size_t len)
{
    long found = -1;

    for (size_t off = 0; off + 4 * RAE3_RTC_WORDS <= len && off < 0x40000; off += 4) {
        unsigned i;

        for (i = 0; i < RAE3_RTC_WORDS; i++) {
            if (rae3_rtc_old[i] && rae3_rtc_rd(rom + off + 4 * i) != rae3_rtc_old[i]) {
                break;
            }
        }
        if (i == RAE3_RTC_WORDS) {
            if (found >= 0) {
                return -1;
            }
            found = (long)off;
        }
    }
    return found;
}

/*
 * Rewrite the block to call Set(year, month0, day0, hour, minute, second, 0): the four stack arguments with one
 * stmia, the year as two immediates. month0 0..11, day0 0..30 (TDateTime counts from 0). Returns the offset
 * patched, or -1 (nothing changed) if the block is not found or the year is outside 1..65535.
 */
static inline long rae3_rtc_patch(uint8_t *rom, size_t len, unsigned year, unsigned month0, unsigned day0,
                                  unsigned hour, unsigned minute, unsigned second)
{
    long off = rae3_rtc_find(rom, len);
    uint32_t w[RAE3_RTC_WORDS];

    if (off < 0 || year == 0 || year > 0xffff || month0 > 11 || day0 > 30 || hour > 23 || minute > 59 ||
        second > 59) {
        return -1;
    }
    w[0] = 0xe3a00000 | hour;                    /* mov r0,#hour                 */
    w[1] = 0xe3a01000 | minute;                  /* mov r1,#minute               */
    w[2] = 0xe3a02000 | second;                  /* mov r2,#second               */
    w[3] = 0xe3a03000;                           /* mov r3,#0       microsecond  */
    w[4] = 0xe88d000f;                           /* stmia sp,{r0-r3}             */
    w[5] = 0xe1a00004;                           /* mov r0,r4       the TDateTime */
    w[6] = 0xe3a01c00 | (year >> 8);             /* mov r1,#year & 0xff00 (imm8 ror 24) */
    w[7] = 0xe3811000 | (year & 0xff);           /* orr r1,r1,#year & 0xff       */
    w[8] = 0xe3a02000 | month0;                  /* mov r2,#month                */
    w[9] = 0xe3a03000 | day0;                    /* mov r3,#day                  */
    w[10] = 0xe1a00000;                          /* nop                          */
    w[11] = 0xe1a00000;                          /* nop                          */
    for (unsigned i = 0; i < RAE3_RTC_WORDS; i++) {
        rae3_rtc_wr(rom + off + 4 * i, w[i]);
    }
    return off;
}

/*
 * H-rae5-rtc-base: the 9210i cmt.ext's factory clock date. Its clock driver keeps time as a base (seconds from
 * 2050-01-01 00:00, signed; permanent memory record 0x403, RAM 0x800356D4) + the CCONT counters
 * (nokia9210_ccont.h); the Symbian side shows 2050-01-01 + that sum (0x50E8EA5C -> Kern::SetTime) [V]. The
 * record's default, also written when the clock is reset (0x50DCA200), is a ROM word: 0x84524800 =
 * 1984-04-01 00:00, followed by 0x7FFFFFFF [V 9210i 0x50F6E4BC, referenced by the code and the defaults table].
 * Our permanent memory is not kept across boots, so the board puts the host's UTC midnight there, and the
 * counters count from that midnight.
 */
#define RAE5_RTC_FACTORY_BASE  0x84524800u
#define RAE5_RTC_EPOCH_UNIX    2524608000LL       /* 2050-01-01 00:00 UTC */

/* Offset of the factory base word (exactly one, followed by 0x7FFFFFFF), or -1. */
static inline long rae5_rtc_base_find(const uint8_t *rom, size_t len)
{
    long found = -1;

    for (size_t off = 0; off + 8 <= len; off += 4) {
        if (rae3_rtc_rd(rom + off) == RAE5_RTC_FACTORY_BASE && rae3_rtc_rd(rom + off + 4) == 0x7fffffffu) {
            if (found >= 0) {
                return -1;
            }
            found = (long)off;
        }
    }
    return found;
}

/* The base for a host time: its UTC midnight, in seconds from 2050-01-01. */
static inline int32_t rae5_rtc_base_for(int64_t unix_now)
{
    int64_t midnight = unix_now - ((unix_now % 86400) + 86400) % 86400;

    return (int32_t)(midnight - RAE5_RTC_EPOCH_UNIX);
}

/* Replace the factory base with `base`; returns the offset, or -1 (nothing changed). */
static inline long rae5_rtc_base_patch(uint8_t *rom, size_t len, int32_t base)
{
    long off = rae5_rtc_base_find(rom, len);

    if (off >= 0) {
        rae3_rtc_wr(rom + off, (uint32_t)base);
    }
    return off;
}

#endif

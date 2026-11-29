/*
 * Host test of src/qemu-ngage/hw/arm/nokia9210_rtc.h (H-rae3-rtc): the 9210 / 9210i kernel's cold-start time.
 * Regression rae3_boot_clock_10_10: every boot came up at 01/01/2001 10:10, the kernel's own default, because
 * the Symbian side has no RTC and the cellular side's clock never reaches it on our board.
 *   cc -O2 -Wall -o build/nokia9210_rtc_test tests/nokia9210_rtc_test.c && build/nokia9210_rtc_test
 * Regression rae5_clock_1984_and_time_query (H-rae5-rtc-base): the 9210i's cmt.ext reset its clock to its
 * factory date 1984-04-01 at every boot and the phone asked "Time and date".
 * The ROM checks run when eka1/rae3/core/ROM.bin / eka1/rae5/core/ROM.bin are extracted (bring-up.md).
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../src/qemu-ngage/hw/arm/nokia9210_rtc.h"

/* A ROM image with the 9210's block at 0x500020B0 (bytes before it: other code). */
static void make_rom(uint8_t *rom, size_t len, size_t off)
{
    memset(rom, 0xee, len);
    for (unsigned i = 0; i < RAE3_RTC_WORDS; i++) {
        uint32_t v = rae3_rtc_old[i];

        if (!v) {
            v = i == 1 ? 0xe59f1098 : 0xeb0091c5;     /* the literal load and the bl of the 9210 */
        }
        rae3_rtc_wr(rom + off + 4 * i, v);
    }
}

/* Decode a "mov rd,#imm8 ror 2*rot" / "orr rd,rd,#.." immediate. */
static uint32_t imm(uint32_t insn)
{
    unsigned rot = (insn >> 8 & 15) * 2;
    uint32_t v = insn & 0xff;

    return rot ? (v >> rot | v << (32 - rot)) : v;
}

/* The patched block sets Set()'s arguments: r0 = r4, r1 = year, r2 = month, r3 = day; [sp..sp+12] = h, m, s, 0 */
static void test_patch_arguments(void)
{
    static uint8_t rom[0x3000];
    const size_t off = 0x20b0;
    uint32_t w[RAE3_RTC_WORDS];

    make_rom(rom, sizeof(rom), off);
    assert(rae3_rtc_find(rom, sizeof(rom)) == (long)off);
    assert(rae3_rtc_patch(rom, sizeof(rom), 2026, 10, 28, 19, 52, 7) == (long)off);
    for (unsigned i = 0; i < RAE3_RTC_WORDS; i++) {
        w[i] = rae3_rtc_rd(rom + off + 4 * i);
    }
    assert(w[0] == 0xe3a00000 + 19 && w[1] == 0xe3a01000 + 52 && w[2] == 0xe3a02000 + 7 && w[3] == 0xe3a03000);
    assert(w[4] == 0xe88d000f);                                 /* stmia sp,{r0-r3}: hour, minute, second, us */
    assert(w[5] == 0xe1a00004);                                 /* r0 = the TDateTime (r4) */
    assert((w[6] & 0xfffff000) == 0xe3a01000 && (w[7] & 0xfffff000) == 0xe3811000);
    assert((imm(w[6]) | imm(w[7])) == 2026);
    assert(w[8] == 0xe3a02000 + 10 && w[9] == 0xe3a03000 + 28);
    assert(w[10] == 0xe1a00000 && w[11] == 0xe1a00000);
    assert(rom[off - 1] == 0xee && rom[off + 4 * RAE3_RTC_WORDS] == 0xee);     /* nothing else touched */
    /* applied once: the block is gone, a second patch finds nothing */
    assert(rae3_rtc_find(rom, sizeof(rom)) == -1);
    assert(rae3_rtc_patch(rom, sizeof(rom), 2026, 0, 0, 0, 0, 0) == -1);
}

/* Years whose low byte or high byte is 0, and the largest one, still give the year back. */
static void test_year_encoding(void)
{
    static const unsigned years[] = { 2000, 2001, 2048, 2099, 2304, 0xffff };
    static uint8_t rom[0x3000];

    for (unsigned i = 0; i < sizeof(years) / sizeof(years[0]); i++) {
        make_rom(rom, sizeof(rom), 0x20b0);
        assert(rae3_rtc_patch(rom, sizeof(rom), years[i], 0, 0, 0, 0, 0) == 0x20b0);
        assert((imm(rae3_rtc_rd(rom + 0x20b0 + 24)) | imm(rae3_rtc_rd(rom + 0x20b0 + 28))) == years[i]);
    }
}

/* Out-of-range fields or a changed ROM leave the image alone. */
static void test_refuses(void)
{
    static uint8_t rom[0x3000], copy[0x3000];

    make_rom(rom, sizeof(rom), 0x20b0);
    memcpy(copy, rom, sizeof(rom));
    assert(rae3_rtc_patch(rom, sizeof(rom), 0, 0, 0, 0, 0, 0) == -1);
    assert(rae3_rtc_patch(rom, sizeof(rom), 0x10000, 0, 0, 0, 0, 0) == -1);
    assert(rae3_rtc_patch(rom, sizeof(rom), 2026, 12, 0, 0, 0, 0) == -1);
    assert(rae3_rtc_patch(rom, sizeof(rom), 2026, 0, 31, 0, 0, 0) == -1);
    assert(rae3_rtc_patch(rom, sizeof(rom), 2026, 0, 0, 24, 0, 0) == -1);
    assert(rae3_rtc_patch(rom, sizeof(rom), 2026, 0, 0, 0, 60, 0) == -1);
    assert(rae3_rtc_patch(rom, sizeof(rom), 2026, 0, 0, 0, 0, 60) == -1);
    assert(!memcmp(rom, copy, sizeof(rom)));
    rae3_rtc_wr(rom + 0x20b0 + 16, 0xe3a0300b);                 /* mov r3,#11: other code */
    memcpy(copy, rom, sizeof(rom));
    assert(rae3_rtc_patch(rom, sizeof(rom), 2026, 0, 0, 0, 0, 0) == -1);
    assert(!memcmp(rom, copy, sizeof(rom)));
    make_rom(rom, sizeof(rom), 0x10b0);                          /* two copies: ambiguous, not patched */
    make_rom(copy, sizeof(copy), 0x20b0);
    memcpy(rom + 0x20b0, copy + 0x20b0, 4 * RAE3_RTC_WORDS);
    assert(rae3_rtc_find(rom, sizeof(rom)) == -1);
}

/* The real ROMs: the block is found exactly once, where the kernel's cold start has it. */
static void test_rom(const char *path, long want)
{
    FILE *f = fopen(path, "rb");
    static uint8_t rom[0x40000];
    size_t n;

    if (!f) {
        printf("nokia9210_rtc_test: %s not extracted, skipped\n", path);
        return;
    }
    n = fread(rom, 1, sizeof(rom), f);
    fclose(f);
    assert(rae3_rtc_find(rom, n) == want);
    assert(rae3_rtc_patch(rom, n, 2026, 10, 28, 19, 52, 7) == want);
}

/* The 9210i base: today's UTC midnight in seconds from 2050-01-01. */
static void test_base_for(void)
{
    assert(rae5_rtc_base_for(RAE5_RTC_EPOCH_UNIX) == 0);
    assert(rae5_rtc_base_for(RAE5_RTC_EPOCH_UNIX + 86399) == 0);
    assert(rae5_rtc_base_for(RAE5_RTC_EPOCH_UNIX - 1) == -86400);
    assert(rae5_rtc_base_for(1795982400LL) == (int32_t)0xd490f500);     /* 2026-11-29 20:00 UTC [V run] */
    assert(rae5_rtc_base_for(449625600LL) == (int32_t)RAE5_RTC_FACTORY_BASE);   /* 1984-04-01: the factory */
}

static void test_base_patch(void)
{
    static uint8_t rom[0x100];

    memset(rom, 0, sizeof(rom));
    rae3_rtc_wr(rom + 0x40, RAE5_RTC_FACTORY_BASE);
    assert(rae5_rtc_base_find(rom, sizeof(rom)) == -1);             /* not followed by 0x7FFFFFFF */
    rae3_rtc_wr(rom + 0x44, 0x7fffffff);
    assert(rae5_rtc_base_patch(rom, sizeof(rom), -12345) == 0x40);
    assert(rae3_rtc_rd(rom + 0x40) == (uint32_t)-12345 && rae3_rtc_rd(rom + 0x44) == 0x7fffffff);
    assert(rae5_rtc_base_find(rom, sizeof(rom)) == -1);             /* applied once */
    rae3_rtc_wr(rom + 0x40, RAE5_RTC_FACTORY_BASE);
    rae3_rtc_wr(rom + 0x80, RAE5_RTC_FACTORY_BASE);
    rae3_rtc_wr(rom + 0x84, 0x7fffffff);
    assert(rae5_rtc_base_patch(rom, sizeof(rom), 0) == -1);         /* two: ambiguous, nothing changed */
    assert(rae3_rtc_rd(rom + 0x40) == RAE5_RTC_FACTORY_BASE);
}

/* The 9210i's flash image has the factory word once, at cmt.ext's 0x50F6E4BC; the 9210 has none. */
static void test_rom_base(const char *path, long want)
{
    FILE *f = fopen(path, "rb");
    static uint8_t rom[0x1000000 + 0x100000];
    size_t n;

    if (!f) {
        printf("nokia9210_rtc_test: %s not extracted, skipped\n", path);
        return;
    }
    n = fread(rom, 1, sizeof(rom), f);
    fclose(f);
    assert(rae5_rtc_base_find(rom, n) == want);
}

int main(void)
{
    test_patch_arguments();
    test_year_encoding();
    test_refuses();
    test_rom("eka1/rae3/core/ROM.bin", 0x20b0);                 /* 9210 V 4.13: kernel 0x500020B0 */
    test_rom("eka1/rae5/core/ROM.bin", 0x30b0);                 /* 9210i V 6.00: kernel 0x500030B0 */
    test_base_for();
    test_base_patch();
    test_rom_base("eka1/rae3/core/ROM.bin", -1);
    test_rom_base("eka1/rae5/core/ROM.bin", 0xf6e4bc);
    printf("nokia9210_rtc_test: ok\n");
    return 0;
}

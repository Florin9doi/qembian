/*
 * Host test of the N-Gage family's MMC go words (src/qemu-ngage/hw/arm/ngage_mmc_go.h).
 *   cc -O2 -Wall -o build/ngage_mmc_test tests/ngage_mmc_test.c && build/ngage_mmc_test
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "../src/qemu-ngage/hw/arm/ngage_mmc_go.h"

static NgageMmcPhase phase(uint32_t go)
{
    NgageMmcPhase p = (NgageMmcPhase)-1;

    assert(ngage_mmc_data_phase(go, &p));
    return p;
}

/*
 * Regression ngage_mmc_write_dropped: a write's first block (go 0x15) was taken for a middle one, so CMD24/25 never
 * ran and the data was refused: the 6670 and 7610, which write to the card as they mount it, showed "memory card
 * corrupted".
 */
static void writes_are_one_step_up(void)
{
    assert(phase(0x15) == NGAGE_MMC_FIRST);
    assert(phase(0x19) == NGAGE_MMC_MIDDLE);
    assert(phase(0x1d) == NGAGE_MMC_LAST);
}

static void reads(void)
{
    assert(phase(0x21) == NGAGE_MMC_FIRST);
    assert(phase(0x25) == NGAGE_MMC_MIDDLE);
    assert(phase(0x29) == NGAGE_MMC_LAST);
}

/* the command words of the logs: CMD0, R1, R2, the R3 of CMD1, select */
static void commands_carry_no_data(void)
{
    static const uint32_t cmd[] = { 0x01, 0x05, 0x0d, 0x11 /* CMD7 */, 0x49, 0x40 };
    NgageMmcPhase p;

    for (unsigned i = 0; i < sizeof(cmd) / sizeof(cmd[0]); i++) {
        assert(!ngage_mmc_data_phase(cmd[i], &p));
    }
}

int main(void)
{
    writes_are_one_step_up();
    reads();
    commands_carry_no_data();
    puts("ngage_mmc_test: ok");
    return 0;
}

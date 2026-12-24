/*
 * Host test of the memory card of the Nokia 6630 family (6630, 6680, N70, N72, N90): the card's CSD
 * (src/qemu-ngage/hw/arm/nokia6630_mmc_csd.h) and the DMA request multiplexer (nokia6630_dmamux.h).
 *   cc -O2 -Wall -o build/nokia6630_mmc_test tests/nokia6630_mmc_test.c && build/nokia6630_mmc_test
 */
#include <assert.h>
#include <stdio.h>
#include "../src/qemu-ngage/hw/arm/nokia6630_mmc_csd.h"
#include "../src/qemu-ngage/hw/arm/nokia6630_dmamux.h"

/* the field as epbusm.dll reads it (0x500783A8): bits hi..lo, byte 0 = bits 127..120 */
static uint32_t field(const uint8_t *csd, int hi, int lo)
{
    uint32_t v = 0;

    for (int b = hi; b >= lo; b--) {
        v = v << 1 | (csd[15 - b / 8] >> (b % 8) & 1);
    }
    return v;
}

/*
 * Regression rm1_mmc_csd_refused: medmmc.pdd (0x50073990) returned KErrGeneral for QEMU's own eMMC CSD, whose read and
 * write block lengths differ (1024 / 512) and whose erase group (24 blocks) is no power of two: E: never mounted.
 */
static void driver_accepts_every_size(void)
{
    for (uint64_t size = 1 << 20; size <= RM1_MMC_MAX; size <<= 1) {
        uint8_t csd[16];
        uint64_t cap;
        uint32_t erase;

        memset(csd, 0xff, sizeof(csd));                         /* nothing of an older CSD stays */
        rm1_mmc_csd(csd, size);
        assert(field(csd, 83, 80) == 9 && field(csd, 25, 22) == 9);
        erase = (field(csd, 46, 42) + 1) * (field(csd, 41, 37) + 1) << field(csd, 25, 22);
        assert(erase && !(erase & (erase - 1)));
        cap = (uint64_t)(field(csd, 73, 62) + 1) << (field(csd, 49, 47) + 2) << field(csd, 83, 80);
        assert(cap == size);
        assert(field(csd, 125, 122) < 4);                       /* MMC 3.x: no EXT_CSD, no CMD6 */
        assert((csd[14] & 0x30) == 0);                          /* not write protected */
        assert(csd[15] == 0);                                   /* the CRC is sd.c's */
    }
}

/*
 * Regression rm1_mmc_dma_mux: the driver's receive channel waits on line 1 with the multiplexer's field 0 set to
 * device 22 - 1; the request went to line 22 and the first sector never arrived.
 */
static void mux_routes(void)
{
    /* what the kernel writes at boot [V run] */
    static const uint32_t boot[RM1_DMAMUX_REGS] = {
        0x040c2040, 0x09207185, 0x0e34c2ca, 0x1349140f, 0x185d6554, 0x1d71b699, 0x0000001e,
    };
    uint32_t reg[RM1_DMAMUX_REGS];

    rm1_dmamux_reset(reg);
    assert(!memcmp(reg, boot, sizeof(reg)));                    /* reset = the identity map */
    for (int line = 1; line <= RM1_DMAMUX_LINES; line++) {
        assert(rm1_dmamux_device(reg, line) == line);
    }
    reg[0] = (reg[0] & ~0xfffu) | 0x14 << 6 | 0x15;             /* the driver: line 1 = 22 (RX), line 2 = 21 (TX) */
    assert(rm1_dmamux_device(reg, 1) == 22 && rm1_dmamux_device(reg, 2) == 21);
    assert(rm1_dmamux_device(reg, 3) == 3);                     /* the camera's line stays */
    reg[6] = 0x3f;
    assert(rm1_dmamux_device(reg, 31) == 64);
}

int main(void)
{
    driver_accepts_every_size();
    mux_routes();
    puts("nokia6630_mmc: ok");
    return 0;
}

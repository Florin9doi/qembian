/*
 * The CSD of the Nokia 6630's memory card (nokia6630_mmc.c; tests/nokia6630_mmc_test.c): an MMC 3.x card with
 * 512-byte blocks and byte addresses, up to 1 GB.
 *
 * medmmc.pdd opens a card only if [V 0x50073990]
 *   - READ_BL_LEN equals WRITE_BL_LEN (else KErrGeneral), and
 *   - the erase group, (ERASE_GRP_SIZE + 1) * (ERASE_GRP_MULT + 1) write blocks, is a power of two.
 * QEMU's own eMMC CSD has 1024 / 512 and 24, so the drive would never mount.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA6630_MMC_CSD_H
#define NOKIA6630_MMC_CSD_H

#include <stdint.h>
#include <string.h>

#define RM1_MMC_MAX (1024ull * 1024 * 1024)

/* bits hi..lo of the 128-bit register, byte 0 = bits 127..120 */
static inline void rm1_csd_bits(uint8_t *csd, int hi, int lo, uint32_t v)
{
    for (int b = lo; b <= hi; b++, v >>= 1) {
        if (v & 1) {
            csd[15 - b / 8] |= 1u << (b % 8);
        }
    }
}

/* size: a power of two, 512 KB .. RM1_MMC_MAX. The CRC (byte 15) is the caller's. */
static inline void rm1_mmc_csd(uint8_t *csd, uint64_t size)
{
    uint64_t blocks = size / 512;
    int mult = 7;

    while (mult > 0 && (blocks >> (mult + 2)) < 256) {
        mult--;
    }
    memset(csd, 0, 16);
    rm1_csd_bits(csd, 127, 126, 2);     /* CSD_STRUCTURE 1.2 */
    rm1_csd_bits(csd, 125, 122, 3);     /* SPEC_VERS 3.x: no EXT_CSD */
    rm1_csd_bits(csd, 119, 112, 0x26);  /* TAAC 1.5 ms */
    rm1_csd_bits(csd, 103, 96, 0x2a);   /* TRAN_SPEED 20 MHz */
    rm1_csd_bits(csd, 95, 84, 0x0f5);   /* CCC */
    rm1_csd_bits(csd, 83, 80, 9);       /* READ_BL_LEN */
    rm1_csd_bits(csd, 79, 79, 1);       /* READ_BL_PARTIAL */
    rm1_csd_bits(csd, 73, 62, (uint32_t)(blocks >> (mult + 2)) - 1);
    rm1_csd_bits(csd, 61, 50, 0xfff);   /* read / write currents */
    rm1_csd_bits(csd, 49, 47, mult);
    rm1_csd_bits(csd, 46, 42, 31);      /* erase group: 32 * 1 blocks */
    rm1_csd_bits(csd, 28, 26, 2);       /* R2W_FACTOR */
    rm1_csd_bits(csd, 25, 22, 9);       /* WRITE_BL_LEN */
}

#endif

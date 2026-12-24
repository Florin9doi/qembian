/*
 * The ECC a OneNAND writes into the spare area by itself when it programs a sector: 24 bits over 512 bytes, each
 * parity bit next to its complement-half's. Software sees it: the E50's flash layer (medusii.pdd 0xf80631f4) gives its
 * block headers an odd number of ones, so that in every pair the two bits differ, and takes a header where they do not
 * for one whose programming was cut off [V].
 * [inferred: the order of the pairs, P8..P64, P128..P1024, P2048 P1 P2 P4 from the low bit up as in the data sheets;
 * the driver only compares the two bits of each pair]
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIAN800_ONENAND_ECC_H
#define NOKIAN800_ONENAND_ECC_H

#include <stdint.h>

#define ONENAND_ECC_AT 8                /* the three bytes' place in a sector's 16 spare bytes */

static inline void onenand_ecc(const uint8_t *data, uint8_t ecc[3])
{
    static const uint8_t place[12] = { 9, 10, 11, 0, 1, 2, 3, 4, 5, 6, 7, 8 };  /* pair of address bit k: P1, P2, ... */
    uint32_t odd = 0, all = 0, r = 0;   /* odd: XOR of the bit addresses of all ones; all: their parity */

    for (unsigned i = 0; i < 512; i++) {
        for (unsigned bit = 0; bit < 8; bit++) {
            if (data[i] >> bit & 1) {
                odd ^= i * 8 + bit;
                all ^= 0xfff;
            }
        }
    }
    for (unsigned k = 0; k < 12; k++) {
        r |= (odd >> k & 1) << (place[k] * 2 + 1) | ((odd ^ all) >> k & 1) << (place[k] * 2);
    }
    r = ~r;                             /* an erased sector's ECC reads erased */
    ecc[0] = r;
    ecc[1] = r >> 8;
    ecc[2] = r >> 16;
}

#endif

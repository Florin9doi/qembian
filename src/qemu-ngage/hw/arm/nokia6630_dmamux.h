/*
 * The OMAP1610's DMA request multiplexer, FUNC_MUX_ARM_DMA_A..G (0xFFFE10EC..0xFFFE1104), for the Nokia 6630's
 * memory card (nokia6630_mmc.c; tests/nokia6630_mmc_test.c).
 *
 * Five 6-bit fields a register: field n is DMA request line n + 1 and holds the device's number - 1. The kernel writes
 * the identity map at boot; a driver then asks ekern for a line for its device (0x5000A588), which takes the first
 * line that is free in ekern's own table and rewrites that field [V code; V run: line 1 = device 22, line 2 = 21].
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA6630_DMAMUX_H
#define NOKIA6630_DMAMUX_H

#include <stdint.h>

#define RM1_DMAMUX_REGS  7
#define RM1_DMAMUX_LINES 31

/* the device whose request drives line 1..31 */
static inline int rm1_dmamux_device(const uint32_t *reg, int line)
{
    return ((reg[(line - 1) / 5] >> ((line - 1) % 5 * 6)) & 0x3f) + 1;
}

static inline void rm1_dmamux_reset(uint32_t *reg)
{
    for (int i = 0; i < RM1_DMAMUX_REGS; i++) {
        reg[i] = 0;
    }
    for (int n = 0; n < RM1_DMAMUX_LINES; n++) {
        reg[n / 5] |= (uint32_t)n << (n % 5 * 6);
    }
}

#endif

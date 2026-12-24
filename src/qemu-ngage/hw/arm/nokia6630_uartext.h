/*
 * The OMAP1610 / 1710's three UARTs above the 16550 registers QEMU has: the OMAP's own ones, MDR1 (0x20) first. No QEMU types
 * (tests/nokia6630_lcd_ssi_test.c). The drivers (bc02_uart1 0xF809E8CC on the Nokia E61i's UART1; euart.pdd 0xF8086BFC
 * on the E70) write MDR1 = 7 (off) and read it back with interrupts' DFCs held until it is there [V]: with nothing mapped
 * the whole phone stopped when Bluetooth's port closed (E61i) or at the NOKIA logo (E70). Kept as written; SYSS (0x58)
 * reads "reset done".
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA6630_UARTEXT_H
#define NOKIA6630_UARTEXT_H

#include <stdint.h>
#include <string.h>

#define RM227_UARTS 3
#define RM227_UART_EXT 0x20             /* the first register here */
#define RM227_UART_SIZE 0x80

static const uint32_t rm227_uart_base[RM227_UARTS] = { 0xfffb0000, 0xfffb0800, 0xfffb9800 };

/* OFF: from RM227_UART_EXT; R: the UART's RM227_UART_SIZE register bytes */
static inline uint8_t rm227_uart_ext_read(const uint8_t *r, uint32_t off)
{
    off += RM227_UART_EXT;
    return off == 0x58 ? 1 : off == 0x44 ? 0 : off < RM227_UART_SIZE ? r[off] : 0;
}

static inline void rm227_uart_ext_write(uint8_t *r, uint32_t off, uint8_t v)
{
    if (off + RM227_UART_EXT < RM227_UART_SIZE) {
        r[off + RM227_UART_EXT] = v;
    }
}

static inline void rm227_uart_ext_reset(uint8_t *r)
{
    memset(r, 0, RM227_UART_SIZE);
    r[0x20] = 7;                        /* MDR1: off */
}

#endif

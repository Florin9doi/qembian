/*
 * Nokia 6708: the I2C master at 0xFFFB3800, the parts without QEMU objects (host unit test: tests/n6708_i2c_test.c;
 * nokia6708.c maps it over QEMU's OMAP1510 I2C, H-6708-i2c).
 *
 * ei2c.dll ("THelenI2C") does not use the OMAP1510 I2C's 16-bit registers but byte registers, through EKern's
 * helpers [V 0x504B499C..0x504B4A38]: +0x00 slave address, +0x04 sub-address, +0x08 TX data, +0x0C RX data,
 * +0x10 command, +0x14 byte count - 1, +0x18 / +0x1C clock, +0x24 activity status. ei2c:
 *  - polled (0x5056ED48, poweric at start-up): waits while +0x10 bit 2, sets the clock (0xFC, 0x89), count, data,
 *    address, sub-address, +0x10 |= 4 (START), waits while +0x24 bit 2, then +0x24 bit 1 -> error -1, bit 0 -> -2;
 *  - queued, by interrupt (0x5056F144 write: command 0x26; 0x5056F200 read: 0x2E, 0x3E with a sub-address): the
 *    Lv2_I2C handler (0x5056F340) takes +0x24 as the result and, for a read, one byte from +0x0C, then a DFC
 *    completes the request and starts the next one.
 * QEMU's omap_i2c takes 16-bit accesses only: these byte accesses read 0, so the polled path "worked" and the
 * queued path never got its interrupt. Its queue (a fixed pool of 28-byte entries) filled up and ei2c wrote
 * through the NULL it got (0x5056EBC4): a kernel fault 4 minutes after power-on [V: crash dump].
 * [inferred] the bit meanings beyond what ei2c tests; [inferred] every slave answers and reads as 0 (what the phone
 * got so far). Every transfer is logged by the board ("n6708-i2c").
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "nokia6708_i2c.h"

uint8_t n6708_i2c_read(N6708I2C *s, unsigned off)
{
    if (off >= sizeof(s->reg)) {
        return 0;
    }
    if (off == N6708_I2C_ACTIVITY) {
        s->irq = false;             /* the handler reads the status first (0x5056F2A0) */
    }
    return s->reg[off];
}

void n6708_i2c_write(N6708I2C *s, unsigned off, uint8_t val)
{
    if (off >= sizeof(s->reg)) {
        return;
    }
    if (off == N6708_I2C_DATA_WR) {
        if (s->ntx < N6708_I2C_FIFO) {
            s->tx[s->ntx++] = val;
        }
        return;
    }
    s->reg[off] = val;
    if (off != N6708_I2C_CMD || !(val & N6708_I2C_CMD_START)) {
        return;
    }
    /* START: the transfer is over at once; the slave acknowledged, reads give 0 */
    s->transfers++;
    s->reg[N6708_I2C_DATA_RD] = 0;
    s->reg[N6708_I2C_ACTIVITY] = 0;
    s->reg[N6708_I2C_CMD] = val & ~N6708_I2C_CMD_START;
    s->ntx = 0;
    if (val & N6708_I2C_CMD_IRQ_EN) {
        s->irq = true;
    }
}

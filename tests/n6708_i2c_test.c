/*
 * Host unit test of src/qemu-ngage/hw/arm/nokia6708_i2c.c (the Nokia 6708's I2C master as ei2c.dll drives it).
 *   cc -std=gnu11 -Wall -Itests/ngage_shim $(pkg-config --cflags glib-2.0) -o build/n6708_i2c_test \
 *      tests/n6708_i2c_test.c src/qemu-ngage/hw/arm/nokia6708_i2c.c $(pkg-config --libs glib-2.0) \
 *      && build/n6708_i2c_test
 */
#include "qemu/osdep.h"
#include <assert.h>
#include "../src/qemu-ngage/hw/arm/nokia6708_i2c.h"

/* ei2c's polled transfer (0x5056ED48): never busy after START, no error bits */
static void polled_write_completes(void)
{
    N6708I2C s = { 0 };

    assert(!(n6708_i2c_read(&s, N6708_I2C_CMD) & 4));
    n6708_i2c_write(&s, N6708_I2C_CMD, 0x10);
    n6708_i2c_write(&s, N6708_I2C_CLK, 0xfc);
    n6708_i2c_write(&s, N6708_I2C_CLK + 4, 0x89);
    n6708_i2c_write(&s, N6708_I2C_CMD, 0x12);
    n6708_i2c_write(&s, N6708_I2C_FIFO_CNT, 1);
    n6708_i2c_write(&s, N6708_I2C_DATA_WR, 0xaa);
    n6708_i2c_write(&s, N6708_I2C_DATA_WR, 0x55);
    n6708_i2c_write(&s, N6708_I2C_DEVICE, 0x48);
    n6708_i2c_write(&s, N6708_I2C_ADDRESS, 0x07);
    n6708_i2c_write(&s, N6708_I2C_CMD, 0x16);
    assert(s.transfers == 1 && s.ntx == 0);
    assert(!(n6708_i2c_read(&s, N6708_I2C_CMD) & 4));
    assert((n6708_i2c_read(&s, N6708_I2C_ACTIVITY) & 7) == 0);
    assert(!s.irq);                     /* no IRQ enable: no interrupt */
}

/* Regression i2c_queue_pool_null: ei2c's queued transfers (command 0x26 write, 0x2E / 0x3E read) wait for the
 * Lv2_I2C interrupt; QEMU's 16-bit OMAP I2C never raised it, the queue's pool ran out and ei2c wrote through NULL
 * (kernel fault 0x10000009 in the NULL thread, ~240 s after power-on). START with IRQ enable raises the line; the
 * handler's status read takes it down; a read gives one byte (0) at +0x0C. */
static void queued_transfers_interrupt(void)
{
    N6708I2C s = { 0 };

    n6708_i2c_write(&s, N6708_I2C_DEVICE, 0x48);
    n6708_i2c_write(&s, N6708_I2C_FIFO_CNT, 0);
    n6708_i2c_write(&s, N6708_I2C_DATA_WR, 0x01);
    n6708_i2c_write(&s, N6708_I2C_CMD, 0x26);
    assert(s.irq && s.transfers == 1);
    assert(n6708_i2c_read(&s, N6708_I2C_ACTIVITY) == 0 && !s.irq);
    n6708_i2c_write(&s, N6708_I2C_ADDRESS, 0x10);
    n6708_i2c_write(&s, N6708_I2C_CMD, 0x3e);
    assert(s.irq && s.transfers == 2);
    assert(n6708_i2c_read(&s, N6708_I2C_ACTIVITY) == 0);
    assert(n6708_i2c_read(&s, N6708_I2C_DATA_RD) == 0);
    /* clearing bit 1 after the transfer (0x5056F04C) is no new transfer */
    n6708_i2c_write(&s, N6708_I2C_CMD, n6708_i2c_read(&s, N6708_I2C_CMD) & 0xfd);
    assert(s.transfers == 2 && !s.irq);
}

/* More TX bytes than the FIFO holds are dropped, not written past it; offsets past the block are ignored */
static void fifo_and_range_bounded(void)
{
    N6708I2C s = { 0 };

    for (int i = 0; i < 40; i++) {
        n6708_i2c_write(&s, N6708_I2C_DATA_WR, i);
    }
    assert(s.ntx == N6708_I2C_FIFO);
    n6708_i2c_write(&s, 0x3fc, 0xff);
    assert(n6708_i2c_read(&s, 0x3fc) == 0);
}

int main(void)
{
    polled_write_completes();
    queued_transfers_interrupt();
    fifo_and_range_bounded();
    printf("n6708_i2c_test: OK\n");
    return 0;
}

/* Nokia 6708: the I2C master at 0xFFFB3800 as ei2c.dll drives it (nokia6708_i2c.c) */
#ifndef NOKIA6708_I2C_H
#define NOKIA6708_I2C_H

#define N6708_I2C_FIFO 16

typedef struct N6708I2C {
    uint8_t reg[0x28];          /* the byte registers, by offset */
    uint8_t tx[N6708_I2C_FIFO]; /* bytes written to +0x08 since the last start */
    unsigned ntx;
    bool irq;                   /* the Lv2_I2C line (IH2 line 4) */
    unsigned transfers;         /* transfers done (tests, log) */
} N6708I2C;

#define N6708_I2C_DEVICE   0x00     /* slave address */
#define N6708_I2C_ADDRESS  0x04     /* the slave's register (sub-address) */
#define N6708_I2C_DATA_WR  0x08     /* TX FIFO */
#define N6708_I2C_DATA_RD  0x0c     /* the byte read */
#define N6708_I2C_CMD      0x10     /* command / status: bit 2 START (busy), bit 3 read, bit 5 IRQ enable */
#define N6708_I2C_FIFO_CNT 0x14     /* bytes to write - 1 */
#define N6708_I2C_CLK      0x18     /* clock set-up (0x18, 0x1C) */
#define N6708_I2C_ACTIVITY 0x24     /* status: bit 2 busy, bit 1 / bit 0 errors */

#define N6708_I2C_CMD_START  0x04
#define N6708_I2C_CMD_READ   0x08
#define N6708_I2C_CMD_IRQ_EN 0x20

/* A register read (side effect: reading the activity status takes the interrupt down) */
uint8_t n6708_i2c_read(N6708I2C *s, unsigned off);
/* A register write; a command with START runs the transfer at once (the slave reads as 0) */
void n6708_i2c_write(N6708I2C *s, unsigned off, uint8_t val);

#endif

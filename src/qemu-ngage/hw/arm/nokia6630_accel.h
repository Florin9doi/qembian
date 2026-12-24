/*
 * The Nokia N91's accelerometer: an ST LIS3LV02DL on I2C address 0x1D [I: address, registers and self-test limits in
 * eGMeter.dll], which tells the hard disk's driver of a fall. The phone always lies still on a table (H-rm43-accel).
 * Register logic only; no QEMU headers, tested by tests/nokian91_hdd_test.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA6630_ACCEL_H
#define NOKIA6630_ACCEL_H

#include <stdint.h>
#include <stdbool.h>

enum { ACC_WHO_AM_I = 0x0f, ACC_CTRL1 = 0x20, ACC_CTRL2 = 0x21, ACC_STATUS = 0x27, ACC_OUT = 0x28, ACC_OUT_END = 0x2d };

typedef struct Accel {
    uint8_t reg[0x40];
    uint8_t addr;               /* register address; bit 7: count up */
    bool have_addr;             /* the first byte of this write was seen */
    bool ready;                 /* a sample waits to be read */
} Accel;

static inline void accel_reset(Accel *a)
{
    *a = (Accel){ 0 };
    a->reg[ACC_WHO_AM_I] = 0x3a;
    a->reg[ACC_CTRL1] = 0x07;
}

static inline bool accel_sampling(const Accel *a)
{
    return a->reg[ACC_CTRL1] & 0xc0;
}

/* microseconds between samples: 40, 160, 640, 2560 Hz */
static inline int accel_period_us(const Accel *a)
{
    return 25000 >> 2 * (a->reg[ACC_CTRL1] >> 4 & 3);
}

/* the RDY/INT pin: data ready when CTRL2 selects it; the free-fall interrupt never comes */
static inline bool accel_pin(const Accel *a)
{
    return a->ready && (a->reg[ACC_CTRL2] & 0x04);
}

static inline int16_t accel_axis(const Accel *a, int axis)
{
    static const int16_t still[3] = { 0, 0, 1024 };             /* 1 g, 2 g full scale */
    static const int16_t self_test[3] = { 0x120, 0x120, 0xc0 }; /* inside the driver's limits (0xB4.., 0xB4.., 0x50..) */

    return still[axis] + (a->reg[ACC_CTRL1] & 0x08 ? self_test[axis] : 0);
}

static inline void accel_next(Accel *a)
{
    if (a->addr & 0x80) {
        a->addr = 0x80 | ((a->addr + 1) & 0x7f);
    }
}

static inline void accel_write(Accel *a, uint8_t b)
{
    int r = a->addr & 0x7f;

    if (!a->have_addr) {
        a->addr = b;
        a->have_addr = true;
        return;
    }
    if (r >= ACC_CTRL1 && r < 0x40 && !(r >= ACC_STATUS && r <= ACC_OUT_END)) {
        a->reg[r] = b;
    }
    if (!accel_sampling(a)) {
        a->ready = false;
    }
    accel_next(a);
}

static inline uint8_t accel_read(Accel *a)
{
    int r = a->addr & 0x7f;
    uint8_t v = r < 0x40 ? a->reg[r] : 0;

    if (r >= ACC_OUT && r <= ACC_OUT_END) {
        v = (uint16_t)accel_axis(a, (r - ACC_OUT) / 2) >> 8 * (r & 1);
        if (r == ACC_OUT_END) {
            a->ready = false;
        }
    } else if (r == ACC_STATUS) {
        v = a->ready ? 0x0f : 0;
    }
    accel_next(a);
    return v;
}

#endif

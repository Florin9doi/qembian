/*
 * The Nokia N91's accelerometer (nokia6630_accel.h) on the I2C bus; its RDY/INT pin is GPIO 33.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "hw/arm/omap.h"
#include "hw/i2c/i2c.h"
#include "hw/core/qdev.h"
#include "nokia6630_soc.h"
#include "nokia6630_accel.h"

#define TYPE_RM43_ACCEL "nokian91-accelerometer"
OBJECT_DECLARE_SIMPLE_TYPE(Rm43Accel, RM43_ACCEL)

struct Rm43Accel {
    I2CSlave i2c;
    Accel a;
    QEMUTimer *sample;
};

static void rm43_accel_update(Rm43Accel *s)
{
    rm1_gpio_set_input(2, 1, accel_pin(&s->a));
    if (!accel_sampling(&s->a) || s->a.ready) {
        timer_del(s->sample);           /* nothing new to tell until the sample is read */
    } else if (!timer_pending(s->sample)) {
        timer_mod(s->sample, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + accel_period_us(&s->a));
    }
}

static void rm43_accel_sample(void *opaque)
{
    Rm43Accel *s = opaque;

    s->a.ready = true;
    rm43_accel_update(s);
}

static int rm43_accel_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        RM43_ACCEL(i2c)->a.have_addr = false;
    }
    return 0;
}

static int rm43_accel_send(I2CSlave *i2c, uint8_t b)
{
    Rm43Accel *s = RM43_ACCEL(i2c);

    accel_write(&s->a, b);
    rm43_accel_update(s);
    return 0;
}

static uint8_t rm43_accel_recv(I2CSlave *i2c)
{
    Rm43Accel *s = RM43_ACCEL(i2c);
    uint8_t v = accel_read(&s->a);

    rm43_accel_update(s);
    return v;
}

static void rm43_accel_reset(DeviceState *dev)
{
    Rm43Accel *s = RM43_ACCEL(dev);

    accel_reset(&s->a);
    rm43_accel_update(s);
}

static void rm43_accel_realize(DeviceState *dev, Error **errp)
{
    Rm43Accel *s = RM43_ACCEL(dev);

    s->sample = timer_new_us(QEMU_CLOCK_VIRTUAL, rm43_accel_sample, s);
}

static void rm43_accel_class_init(ObjectClass *oc, const void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(oc);

    sc->event = rm43_accel_event;
    sc->send = rm43_accel_send;
    sc->recv = rm43_accel_recv;
    DEVICE_CLASS(oc)->realize = rm43_accel_realize;
    device_class_set_legacy_reset(DEVICE_CLASS(oc), rm43_accel_reset);
}

static const TypeInfo rm43_accel_type = {
    .name = TYPE_RM43_ACCEL,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Rm43Accel),
    .class_init = rm43_accel_class_init,
};

static void rm43_accel_register(void)
{
    type_register_static(&rm43_accel_type);
}
type_init(rm43_accel_register)

void rm43_accel_init(struct omap_mpu_state_s *mpu)
{
    omap_i2c_set_stat_w1c(mpu->i2c[0]);
    i2c_slave_create_simple(omap_i2c_bus(mpu->i2c[0]), TYPE_RM43_ACCEL, 0x1d);
}

/*
 * The Nokia N810's chips on I2C bus 2 that QEMU's n810 never had, as far as its drivers use them: register files
 * (H-rx44-i2c). Registers and addresses from the RX-44 kernels' drivers (2.6.21) [V 2008.43-7 vmlinux].
 *
 *   tlv320aic33  0x18  sound codec: without it the kernel has no ALSA card, and multimediad crashes. The samples come
 *                      from the DSP stand-in; what is written here does not change the sound
 *   tsl2563      0x29  ambient light sensor: a lit room
 *   lp5521       0x32  the notification light
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "nokian800_omap2.h"

#define N810_CHIP_REGS 128

typedef struct {
    I2CSlave parent_obj;
    uint8_t at;
    bool data;                                  /* the register number has been sent */
    uint8_t reg[N810_CHIP_REGS];
} N810Chip;

typedef struct {
    I2CSlaveClass parent_class;
    uint8_t mask;                               /* the bits of the first byte that are the register number */
    const uint8_t (*reset)[2];                  /* {register, value}, up to {0, 0} */
} N810ChipClass;

#define TYPE_N810_CHIP "n810-i2c-chip"
DECLARE_OBJ_CHECKERS(N810Chip, N810ChipClass, N810_CHIP, TYPE_N810_CHIP)

/* the data sheet's reset values that are not 0 */
static const uint8_t AIC33_RESET[][2] = {
    { 3, 0x10 }, { 4, 0x04 }, { 11, 0x01 }, { 15, 0x80 }, { 16, 0x80 }, { 17, 0xff }, { 18, 0xff },
    { 19, 0x78 }, { 20, 0x78 }, { 21, 0x78 }, { 22, 0x78 }, { 23, 0x78 }, { 24, 0x78 }, { 27, 0xfe }, { 30, 0xfe },
    { 32, 0x18 }, { 33, 0x18 }, { 43, 0x80 }, { 44, 0x80 }, { 51, 0x04 }, { 58, 0x04 }, { 65, 0x04 }, { 72, 0x04 },
    { 0, 0 }
};

/* register 10: part 3 (TSL2563), revision 0; 12 and 14: the two channels, visible and infrared [I: about 100 lux] */
static const uint8_t TSL2563_RESET[][2] = {
    { 1, 0x02 }, { 10, 0x30 }, { 12, 0x00 }, { 13, 0x04 }, { 14, 0x00 }, { 15, 0x01 }, { 0, 0 }
};

static const uint8_t LP5521_RESET[][2] = { { 5, 0xaf }, { 6, 0xaf }, { 7, 0xaf }, { 0, 0 } };

static void n810_chip_reset(DeviceState *dev)
{
    N810Chip *s = N810_CHIP(dev);
    const uint8_t (*v)[2] = N810_CHIP_GET_CLASS(s)->reset;

    memset(s->reg, 0, sizeof(s->reg));
    for (; (*v)[0]; v++) {
        s->reg[(*v)[0]] = (*v)[1];
    }
    s->at = 0;
    s->data = false;
}

static int n810_chip_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        N810_CHIP(i2c)->data = false;
    }
    return 0;
}

static uint8_t n810_chip_recv(I2CSlave *i2c)
{
    N810Chip *s = N810_CHIP(i2c);

    return s->reg[s->at++ & N810_CHIP_GET_CLASS(s)->mask];
}

static int n810_chip_send(I2CSlave *i2c, uint8_t v)
{
    N810Chip *s = N810_CHIP(i2c);

    if (!s->data) {
        s->at = v;
        s->data = true;
    } else {
        s->reg[s->at++ & N810_CHIP_GET_CLASS(s)->mask] = v;
    }
    return 0;
}

static void n810_chip_class_init(ObjectClass *oc, const void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(oc);

    device_class_set_legacy_reset(DEVICE_CLASS(oc), n810_chip_reset);
    k->event = n810_chip_event;
    k->recv = n810_chip_recv;
    k->send = n810_chip_send;
}

static void n810_aic33_class_init(ObjectClass *oc, const void *data)
{
    N810_CHIP_CLASS(oc)->mask = 0x7f;
    N810_CHIP_CLASS(oc)->reset = AIC33_RESET;
}

static void n810_tsl2563_class_init(ObjectClass *oc, const void *data)
{
    N810_CHIP_CLASS(oc)->mask = 0x0f;           /* bit 7 command, 5 word */
    N810_CHIP_CLASS(oc)->reset = TSL2563_RESET;
}

static void n810_lp5521_class_init(ObjectClass *oc, const void *data)
{
    N810_CHIP_CLASS(oc)->mask = 0x7f;
    N810_CHIP_CLASS(oc)->reset = LP5521_RESET;
}

static const TypeInfo n810_chip_types[] = {
    {
        .name = TYPE_N810_CHIP, .parent = TYPE_I2C_SLAVE, .abstract = true, .instance_size = sizeof(N810Chip),
        .class_size = sizeof(N810ChipClass), .class_init = n810_chip_class_init,
    },
    { .name = TYPE_N810_AIC33, .parent = TYPE_N810_CHIP, .class_init = n810_aic33_class_init },
    { .name = TYPE_N810_TSL2563, .parent = TYPE_N810_CHIP, .class_init = n810_tsl2563_class_init },
    { .name = TYPE_N810_LP5521, .parent = TYPE_N810_CHIP, .class_init = n810_lp5521_class_init },
};

DEFINE_TYPES(n810_chip_types)

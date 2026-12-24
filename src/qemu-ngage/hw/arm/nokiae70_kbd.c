/*
 * The Nokia E70's keys (-M nokiae70): the matrix and the keyboard controller on I2C address 9 (nokiae70_kbd.h), and the
 * fold contact, GPIO 9 (low = unfolded): machine property "unfolded".
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "hw/arm/omap.h"
#include "hw/i2c/i2c.h"
#include "hw/core/qdev.h"
#include "qapi/error.h"
#include "ui/input.h"
#include "nokia6630_soc.h"
#include "nokiae70_kbd.h"

#define TYPE_E70_KBD "nokiae70-keyboard"
OBJECT_DECLARE_SIMPLE_TYPE(E70Kbd, E70_KBD)

#define E70_I2C_ADDR  9
#define E70_IRQ_LINE  15
#define E70_FOLD_LINE 9
#define E70_REPLY_MS  5                 /* a command's answer: after the phone has finished its write */

struct E70Kbd {
    I2CSlave i2c;
    E70Chip chip;
    QEMUTimer *irq;
    int8_t down[Q_KEY_CODE__MAX];       /* 1 = pressed at the contact in route[] */
    int16_t route[Q_KEY_CODE__MAX];
};

static E70Kbd *e70_kbd;
static struct omap_mpuio_s *e70_mpuio;
static bool e70_unfolded;

/* host key -> scan code */
static const uint8_t e70_scan[Q_KEY_CODE__MAX] = {
    [Q_KEY_CODE_A] = 'A', [Q_KEY_CODE_B] = 'B', [Q_KEY_CODE_C] = 'C', [Q_KEY_CODE_D] = 'D', [Q_KEY_CODE_E] = 'E',
    [Q_KEY_CODE_F] = 'F', [Q_KEY_CODE_G] = 'G', [Q_KEY_CODE_H] = 'H', [Q_KEY_CODE_I] = 'I', [Q_KEY_CODE_J] = 'J',
    [Q_KEY_CODE_K] = 'K', [Q_KEY_CODE_L] = 'L', [Q_KEY_CODE_M] = 'M', [Q_KEY_CODE_N] = 'N', [Q_KEY_CODE_O] = 'O',
    [Q_KEY_CODE_P] = 'P', [Q_KEY_CODE_Q] = 'Q', [Q_KEY_CODE_R] = 'R', [Q_KEY_CODE_S] = 'S', [Q_KEY_CODE_T] = 'T',
    [Q_KEY_CODE_U] = 'U', [Q_KEY_CODE_V] = 'V', [Q_KEY_CODE_W] = 'W', [Q_KEY_CODE_X] = 'X', [Q_KEY_CODE_Y] = 'Y',
    [Q_KEY_CODE_Z] = 'Z',
    [Q_KEY_CODE_0] = '0', [Q_KEY_CODE_1] = '1', [Q_KEY_CODE_2] = '2', [Q_KEY_CODE_3] = '3', [Q_KEY_CODE_4] = '4',
    [Q_KEY_CODE_5] = '5', [Q_KEY_CODE_6] = '6', [Q_KEY_CODE_7] = '7', [Q_KEY_CODE_8] = '8', [Q_KEY_CODE_9] = '9',
    [Q_KEY_CODE_LEFT] = 0x0e, [Q_KEY_CODE_RIGHT] = 0x0f, [Q_KEY_CODE_UP] = 0x10, [Q_KEY_CODE_DOWN] = 0x11,
    [Q_KEY_CODE_RET] = 0xa7, [Q_KEY_CODE_KP_ENTER] = 0xa7, [Q_KEY_CODE_TAB] = 0x03, [Q_KEY_CODE_SPC] = 0x05,
    [Q_KEY_CODE_BACKSPACE] = 0x01, [Q_KEY_CODE_SHIFT] = 0x12, [Q_KEY_CODE_F6] = 0x12, [Q_KEY_CODE_SHIFT_R] = 0x13,
    [Q_KEY_CODE_CTRL] = 0x97, [Q_KEY_CODE_CTRL_R] = 0x17, [Q_KEY_CODE_ALT] = 0x18,
    [Q_KEY_CODE_KP_MULTIPLY] = 0x2a, [Q_KEY_CODE_F7] = 0x2a, [Q_KEY_CODE_KP_DIVIDE] = 0x7f, [Q_KEY_CODE_F8] = 0x7f,
    [Q_KEY_CODE_COMMA] = 0x79, [Q_KEY_CODE_DOT] = 0x7a, [Q_KEY_CODE_SLASH] = 0x7b, [Q_KEY_CODE_SEMICOLON] = 0x7d,
    [Q_KEY_CODE_APOSTROPHE] = 0x7e, [Q_KEY_CODE_MINUS] = 0x82, [Q_KEY_CODE_F10] = 0x2b,
    [Q_KEY_CODE_F1] = 0xa4, [Q_KEY_CODE_F2] = 0xa5, [Q_KEY_CODE_F3] = 0xc4, [Q_KEY_CODE_F4] = 0xc5,
    [Q_KEY_CODE_ESC] = 0xc5, [Q_KEY_CODE_F5] = 0xb4, [Q_KEY_CODE_F9] = 0xaa,
};

static void e70_irq(void *opaque)
{
    E70Kbd *s = opaque;

    rm1_gpio_set_input(0, E70_IRQ_LINE, s->chip.n);
}

static int e70_kbd_send(I2CSlave *i2c, uint8_t b)
{
    E70Kbd *s = E70_KBD(i2c);

    e70_chip_command(&s->chip, b);
    if (!s->chip.n) {
        e70_irq(s);
    } else {
        timer_mod(s->irq, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + E70_REPLY_MS);
    }
    return 0;
}

static uint8_t e70_kbd_recv(I2CSlave *i2c)
{
    E70Kbd *s = E70_KBD(i2c);
    uint8_t b = e70_chip_get(&s->chip);

    if (!s->chip.n) {
        e70_irq(s);
    }
    return b;
}

static void e70_contact(E70Kbd *s, int c, bool down)
{
    if (c & E70_CHIP) {
        e70_chip_key_event(&s->chip, c & 63, down);
        e70_irq(s);
    } else {
        omap_mpuio_key(e70_mpuio, c / E70_ROWS, c % E70_ROWS, down);
    }
}

static bool e70_key(int q, bool down)
{
    E70Kbd *s = e70_kbd;
    int c;

    if (q < 0 || q >= Q_KEY_CODE__MAX || !e70_scan[q]) {
        return false;                   /* the joystick's GPIO lines */
    }
    if (down && !s->down[q]) {
        c = e70_route(e70_unfolded, e70_scan[q]);
        if (c >= 0) {
            s->down[q] = 1;
            s->route[q] = c;
            e70_contact(s, c, true);
        }
    } else if (!down && s->down[q]) {
        s->down[q] = 0;                 /* where it was pressed, also after a fold */
        e70_contact(s, s->route[q], false);
    }
    return true;
}

static void e70_kbd_reset(DeviceState *dev)
{
    E70Kbd *s = E70_KBD(dev);

    memset(&s->chip, 0, sizeof(s->chip));
    memset(s->down, 0, sizeof(s->down));
    timer_del(s->irq);
    e70_irq(s);
}

static void e70_kbd_realize(DeviceState *dev, Error **errp)
{
    E70Kbd *s = E70_KBD(dev);

    s->irq = timer_new_ms(QEMU_CLOCK_VIRTUAL, e70_irq, s);
}

static void e70_kbd_class_init(ObjectClass *oc, const void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(oc);

    sc->send = e70_kbd_send;
    sc->recv = e70_kbd_recv;
    DEVICE_CLASS(oc)->realize = e70_kbd_realize;
    device_class_set_legacy_reset(DEVICE_CLASS(oc), e70_kbd_reset);
}

static const TypeInfo e70_kbd_type = {
    .name = TYPE_E70_KBD,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(E70Kbd),
    .class_init = e70_kbd_class_init,
};

static void e70_kbd_register(void)
{
    type_register_static(&e70_kbd_type);
}
type_init(e70_kbd_register)

static bool e70_get_unfolded(Object *obj, Error **errp)
{
    return e70_unfolded;
}

static void e70_set_unfolded(Object *obj, bool on, Error **errp)
{
    e70_unfolded = on;
    if (e70_kbd) {
        rm1_gpio_set_input(0, E70_FOLD_LINE, !on);
    }
}

void e70_kbd_class_props(ObjectClass *oc)
{
    object_class_property_add_bool(oc, "unfolded", e70_get_unfolded, e70_set_unfolded);
    object_class_property_set_description(oc, "unfolded", "the keyboard is folded out");
}

void e70_kbd_init(struct omap_mpu_state_s *mpu)
{
    omap_i2c_set_stat_w1c(mpu->i2c[0]);     /* H-rm10-qwerty */
    e70_kbd = E70_KBD(i2c_slave_create_simple(omap_i2c_bus(mpu->i2c[0]), TYPE_E70_KBD, E70_I2C_ADDR));
    e70_mpuio = mpu->mpuio;
    rm1_gpio_set_input(0, E70_FOLD_LINE, !e70_unfolded);
    rm1_key_hook = e70_key;
}

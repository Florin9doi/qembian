/*
 * Ericsson R380: the touch screen, the pen and the flip; the registers and the evidence are in r380_input.h.
 * Host input: absolute pointer + left button = the pen (on the 360x120 console), F9 = the flip; machine property
 * flip-closed (bool) for qom-set; the flip starts open (env R380_FLIP=closed: closed).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qom/object.h"
#include "system/memory.h"
#include "ui/input.h"
#include "hw/core/boards.h"
#include "standard-headers/linux/input.h"
#include "r380_input.h"
#include "r380_lcd.h"

void r380_ic_pin(unsigned line, bool level);
void r380_ic_pulse(unsigned line, bool raise);
void r380_input_init(MachineState *machine, MemoryRegion *bus);
uint16_t r380_input_port(uint16_t stored);

#define SAMPLE_MS 10            /* the converter's sample period while the pen is down [I] */

static struct {
    MemoryRegion mr;
    uint32_t regs[8];
    bool pen, sent_up, flip_closed;
    unsigned a, b;
    QEMUTimer *t;
} in;

/*
 * Which level of bit 9 is "closed" [V run: with bit 9 clear tele.app draws its flip-closed view in the screen's
 * right strip, as the real phone shows through the flip's window].
 */
#define FLIP_BIT_WHEN_CLOSED 0

static bool flip_pin(void)
{
    return in.flip_closed ? FLIP_BIT_WHEN_CLOSED : !FLIP_BIT_WHEN_CLOSED;
}

uint16_t r380_input_port(uint16_t stored)
{
    return (stored & ~R380_FLIP_BIT) | (flip_pin() ? R380_FLIP_BIT : 0);
}

static void flip_set(bool closed)
{
    in.flip_closed = closed;
    qemu_log_mask(LOG_UNIMP, "r380: flip %s\n", closed ? "closed" : "open");
    r380_ic_pin(R380_LINE_FLIP, flip_pin());
}

static void sample_tick(void *opaque)
{
    r380_ic_pulse(R380_LINE_TOUCH, true);
    if (in.pen) {
        timer_mod(in.t, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + SAMPLE_MS);
    } else {
        in.sent_up = true;      /* that was the pen-up sample: stop until the next press */
    }
}

static void pen_set(bool down)
{
    if (down == in.pen) {
        return;
    }
    in.pen = down;
    r380_ic_pin(R380_LINE_PEN, !down);          /* PENIRQ: low while touched */
    if (down) {
        in.sent_up = false;
    }
    timer_mod(in.t, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + SAMPLE_MS);
}

static uint64_t touch_read(void *opaque, hwaddr a, unsigned size)
{
    if ((a & ~3u) == R380_TOUCH_SAMPLE) {
        r380_ic_pulse(R380_LINE_TOUCH, false);  /* reading the sample acknowledges it [I] */
        return r380_touch_sample(in.pen, in.a, in.b) >> ((a & 3) * 8);
    }
    return in.regs[(a >> 2) & 7] >> ((a & 3) * 8);
}

static void touch_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    unsigned sh = (a & 3) * 8;
    uint32_t mask = (size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1)) << sh;
    uint32_t *r = &in.regs[(a >> 2) & 7];

    *r = (*r & ~mask) | (((uint32_t)v << sh) & mask);
}

static const MemoryRegionOps touch_ops = {
    .read = touch_read,
    .write = touch_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void input_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    static unsigned x, y;

    switch (evt->type) {
    case INPUT_EVENT_KIND_ABS:
        if (evt->abs.axis == INPUT_AXIS_X) {
            x = MIN((unsigned)evt->abs.value * R380_LCD_W / 32768, R380_LCD_W - 1);
        } else if (evt->abs.axis == INPUT_AXIS_Y) {
            y = MIN((unsigned)evt->abs.value * R380_LCD_H / 32768, R380_LCD_H - 1);
        }
        r380_touch_raw(x, y, &in.a, &in.b);
        break;
    case INPUT_EVENT_KIND_BTN:
        if (evt->btn.button == INPUT_BUTTON_LEFT) {
            pen_set(evt->btn.down);
        }
        break;
    case INPUT_EVENT_KIND_KEY:
        if (evt->key.key == KEY_F9 && evt->key.down) {
            flip_set(!in.flip_closed);
        }
        break;
    default:
        break;
    }
}

static const QemuInputHandler input_handler = {
    .name  = "r380 input",
    .mask  = INPUT_EVENT_MASK_KEY | INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = input_event,
};

static bool flip_get_prop(Object *obj, Error **errp)
{
    return in.flip_closed;
}

static void flip_set_prop(Object *obj, bool value, Error **errp)
{
    if (value != in.flip_closed) {
        flip_set(value);
    }
}

void r380_input_init(MachineState *machine, MemoryRegion *bus)
{
    const char *f = getenv("R380_FLIP");

    in.flip_closed = f && !strcmp(f, "closed");
    in.sent_up = true;
    in.t = timer_new_ms(QEMU_CLOCK_VIRTUAL, sample_tick, NULL);
    memory_region_init_io(&in.mr, NULL, &touch_ops, NULL, "r380.touch", 0x20);
    memory_region_add_subregion(bus, R380_TOUCH_BASE, &in.mr);
    r380_ic_pin(R380_LINE_PEN, true);
    r380_ic_pin(R380_LINE_FLIP, flip_pin());
    object_property_add_bool(OBJECT(machine), "flip-closed", flip_get_prop, flip_set_prop);
    qemu_input_handler_activate(qemu_input_handler_register(NULL, &input_handler));
}

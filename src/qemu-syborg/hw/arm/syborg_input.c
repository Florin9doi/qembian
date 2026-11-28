/*
 * Syborg keyboard and pointer.
 *
 * Keyboard registers (word index): 0 ID, 1 DATA (pop or 0xffffffff), 2 FIFO_COUNT,
 * 3 INT_ENABLE, 4 FIFO_SIZE. Each FIFO word is a PC set-1 scancode; an 0xE0-prefixed key
 * has bit 7 set, a key release has bit 31 set.
 * With -global syborg-keyboard.keymap=FILE (lines "qcode-name value", generated from the device
 * profile by tools/device.py gen qemu-keymap) a mapped host key is delivered already translated:
 * bit 30 set and the value (a Symbian scan code) in bits 0..7; the guest EKEYB passes it through.
 * Unmapped keys keep the set-1 path.
 *
 * Pointer registers: 0 ID (absolute: 0xc51d0006), 1 LATCH (write pops the next event into
 * X/Y/Z/BUTTONS), 2 FIFO_COUNT, 3 X, 4 Y, 5 Z, 6 BUTTONS, 7 INT_ENABLE, 8 FIFO_SIZE.
 * Host mouse input only with -global syborg-pointer.input=on (default off: S60 3rd has no touch).
 * Absolute coordinates are 0..0x7fff (the QEMU input layer range, as in 0.9.1); buttons
 * 1 left, 2 right, 4 middle.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "ui/input.h"
#include "qapi/util.h"
#include "qemu/timer.h"
#include "qapi/qapi-types-ui.h"
#include "qemu/error-report.h"
#include "qom/object.h"
#include "syborg.h"

#define INPUT_FIFO_MAX 64

/* ---- keyboard ---- */

OBJECT_DECLARE_SIMPLE_TYPE(SyborgKeyboardState, SYBORG_KEYBOARD)

struct SyborgKeyboardState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    uint32_t fifo_size;
    uint32_t int_enabled;
    uint32_t count, head;
    uint32_t fifo[INPUT_FIFO_MAX];
    QemuInputHandlerState *hs;
    uint32_t held[8];         /* keys currently down (by 8-bit code): a keypad has no autorepeat */
    uint32_t held_x[8];       /* the same for translated keys */
    char *keymap;             /* device keymap file (qcode -> Symbian scan code), or NULL */
    uint16_t xlat[1024];      /* by linux keycode: 0x8000 | scan code */
    char *boot_keys;          /* qcode names pressed once the guest enables the keyboard (a switch's position at power on) */
    bool boot_keys_sent;
};

#define KBD_TRANSLATED 0x40000000u

static void kbd_load_keymap(SyborgKeyboardState *s, Error **errp)
{
    g_autofree char *text = NULL;
    if (!g_file_get_contents(s->keymap, &text, NULL, NULL)) {
        error_setg(errp, "syborg-keyboard: cannot read keymap %s", s->keymap);
        return;
    }
    int n = 0;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        char name[64];
        unsigned value;
        if (line[0] == '#' || sscanf(line, "%63s %i", name, (int *)&value) != 2) {
            continue;
        }
        int q = qapi_enum_parse(&QKeyCode_lookup, name, -1, NULL);
        if (q < 0 || q >= qemu_input_map_qcode_to_linux_len) {
            warn_report("syborg-keyboard: keymap: unknown qcode %s", name);
            continue;
        }
        unsigned lin = qemu_input_map_qcode_to_linux[q];
        if (lin && lin < ARRAY_SIZE(s->xlat)) {
            s->xlat[lin] = 0x8000 | (value & 0xff);
            n++;
        }
    }
    info_report("syborg-keyboard: %d keys translated from %s", n, s->keymap);
}

static void kbd_update(SyborgKeyboardState *s)
{
    qemu_set_irq(s->irq, s->count && s->int_enabled);
}

static void kbd_push(SyborgKeyboardState *s, uint32_t v)
{
    if (s->count < s->fifo_size) {
        s->fifo[(s->head + s->count) % s->fifo_size] = v;
        s->count++;
    }
    kbd_update(s);
}

static void kbd_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    SyborgKeyboardState *s = SYBORG_KEYBOARD(dev);
    unsigned kc = 0;
    uint32_t v;

    if (evt->key.key < ARRAY_SIZE(s->xlat) && (s->xlat[evt->key.key] & 0x8000)) {
        /* the device keymap: a Symbian scan code, one down and one up per press (as below) */
        v = s->xlat[evt->key.key] & 0xff;
        if (evt->key.down) {
            if (s->held_x[v >> 5] & (1u << (v & 31))) {
                return;
            }
            s->held_x[v >> 5] |= 1u << (v & 31);
            kbd_push(s, v | KBD_TRANSLATED);
        } else {
            s->held_x[v >> 5] &= ~(1u << (v & 31));
            kbd_push(s, v | KBD_TRANSLATED | 0x80000000);
        }
        return;
    }

    if (evt->key.key < qemu_input_map_linux_to_atset1_len) {
        kc = qemu_input_map_linux_to_atset1[evt->key.key];
    }
    if (!kc) {
        qemu_log_mask(LOG_UNIMP, "syborg-keyboard: no scancode for key %u\n",
                      evt->key.key);
        return;
    }
    v = (kc & 0x7f) | ((kc & 0xff00) ? 0x80 : 0);
    /* Host autorepeat (GTK/SDL send repeated key-downs while a key is held) would reach the guest
       as fresh presses and keep restarting WSERV's own repeat/long-press timing, so holding Menu
       never opened the task switcher. Like the phone's keypad, report one down and one up. */
    if (evt->key.down) {
        if (s->held[v >> 5] & (1u << (v & 31))) {
            return;
        }
        s->held[v >> 5] |= 1u << (v & 31);
    } else {
        s->held[v >> 5] &= ~(1u << (v & 31));
        v |= 0x80000000;
    }
    kbd_push(s, v);
}

static const QemuInputHandler kbd_handler = {
    .name = "syborg-keyboard",
    .mask = INPUT_EVENT_MASK_KEY,
    .event = kbd_event,
};

static uint64_t kbd_read(void *opaque, hwaddr offset, unsigned size)
{
    SyborgKeyboardState *s = opaque;
    uint32_t v;

    switch (offset >> 2) {
    case 0: return SYBORG_ID_KEYBOARD;
    case 1:
        if (!s->count) {
            return 0xffffffff;
        }
        v = s->fifo[s->head];
        s->head = (s->head + 1) % s->fifo_size;
        s->count--;
        kbd_update(s);
        return v;
    case 2: return s->count;
    case 3: return s->int_enabled;
    case 4: return s->fifo_size;
    default: return 0;
    }
}

/* boot-keys: the positions of switches at power on (the E90's lid closed = EKeyDeviceB), reported as a press and release
   of their keys when the guest's keypad driver enables the keyboard, as a phone's keypad driver reports its switches
   when it starts; keys of the device keymap only */
static void kbd_send_boot_keys(SyborgKeyboardState *s)
{
    if (s->boot_keys_sent || !s->boot_keys || !s->boot_keys[0]) {
        return;
    }
    s->boot_keys_sent = true;
    g_auto(GStrv) names = g_strsplit(s->boot_keys, ",", 0);
    for (int i = 0; names[i]; i++) {
        int q = qapi_enum_parse(&QKeyCode_lookup, g_strstrip(names[i]), -1, NULL);
        unsigned lin = q >= 0 && q < qemu_input_map_qcode_to_linux_len ? qemu_input_map_qcode_to_linux[q] : 0;
        if (!lin || lin >= ARRAY_SIZE(s->xlat) || !(s->xlat[lin] & 0x8000)) {
            warn_report("syborg-keyboard: boot-keys: %s is not in the device keymap", names[i]);
            continue;
        }
        uint32_t v = s->xlat[lin] & 0xff;
        kbd_push(s, v | KBD_TRANSLATED);
        kbd_push(s, v | KBD_TRANSLATED | 0x80000000);
        info_report("syborg-keyboard: boot key %s (scan code 0x%x)", names[i], v);
    }
}

static void kbd_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    SyborgKeyboardState *s = opaque;

    if ((offset >> 2) == 3) {
        s->int_enabled = value & 1;
        if (s->int_enabled) {
            kbd_send_boot_keys(s);
        }
        kbd_update(s);
    }
}

static const MemoryRegionOps kbd_ops = {
    .read = kbd_read,
    .write = kbd_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void kbd_realize(DeviceState *dev, Error **errp)
{
    SyborgKeyboardState *s = SYBORG_KEYBOARD(dev);

    if (s->fifo_size == 0 || s->fifo_size > INPUT_FIFO_MAX) {
        error_setg(errp, "syborg-keyboard: bad fifo-size");
        return;
    }
    memory_region_init_io(&s->iomem, OBJECT(s), &kbd_ops, s, "syborg-keyboard", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
    if (s->keymap && s->keymap[0]) {
        Error *err = NULL;
        kbd_load_keymap(s, &err);
        if (err) {
            error_propagate(errp, err);
            return;
        }
    }
    s->hs = qemu_input_handler_register(dev, &kbd_handler);
}

static const VMStateDescription vmstate_kbd = {
    .name = "syborg-keyboard",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(int_enabled, SyborgKeyboardState),
        VMSTATE_UINT32(count, SyborgKeyboardState),
        VMSTATE_UINT32(head, SyborgKeyboardState),
        VMSTATE_UINT32_ARRAY(fifo, SyborgKeyboardState, INPUT_FIFO_MAX),
        VMSTATE_END_OF_LIST()
    }
};

static const Property kbd_properties[] = {
    DEFINE_PROP_UINT32("fifo-size", SyborgKeyboardState, fifo_size, 16),
    DEFINE_PROP_STRING("keymap", SyborgKeyboardState, keymap),
    DEFINE_PROP_STRING("boot-keys", SyborgKeyboardState, boot_keys),
};

/* a machine reset: no queued or held keys, no interrupt (the keymap stays) */
static void kbd_reset(DeviceState *dev)
{
    SyborgKeyboardState *s = SYBORG_KEYBOARD(dev);
    s->int_enabled = 0;
    s->count = s->head = 0;
    s->boot_keys_sent = false;
    memset(s->held, 0, sizeof(s->held));
    memset(s->held_x, 0, sizeof(s->held_x));
    kbd_update(s);
}

static void kbd_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = kbd_realize;
    device_class_set_legacy_reset(dc, kbd_reset);
    dc->vmsd = &vmstate_kbd;
    device_class_set_props(dc, kbd_properties);
}

/* ---- pointer ----
 * v2 (docs/research/touch-driver-design.md): typed events. Every input sync is one FIFO entry {x, y, z,
 * buttons, slot, flags (DOWN/UP/MOVE), time}; the touch stand-in (exyin) forwards them in order as raw events.
 * Registers 0..8 as v1 (the N95's mouse driver); 9 VERSION, 10 CAPS, 11 SLOT, 12/13 TS lo/hi (virtual clock,
 * us), 14 FLAGS, 15 STATS (dropped | coalesced << 16) of the latched entry. A button change is never dropped:
 * when the FIFO is nearly full a move replaces the newest queued move of its slot (COALESCED).
 */
#define PTR_FIFO_MAX 256
#define PTR_SLOTS 8                 /* fingers: syborg_pointer_touch slots (exyin: pointer number = slot) */
enum { PTR_DOWN = 1, PTR_UP = 2, PTR_MOVE = 4, PTR_COALESCED = 8, PTR_CANCEL = 16 };

typedef struct SyborgPointerEvent {
    uint32_t x, y, z, buttons;
    uint32_t slot, flags;
    uint64_t ts;
} SyborgPointerEvent;

OBJECT_DECLARE_SIMPLE_TYPE(SyborgPointerState, SYBORG_POINTER)

struct SyborgPointerState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    uint32_t fifo_size;
    bool absolute;
    bool input;                    /* receive host mouse events (off: S60 3rd has no touch) */
    bool trace;                    /* property "trace": every queued entry on stderr */
    uint32_t sample_hz;            /* property "sample-hz": the panel's report rate (0: every host event) */
    int64_t last_move;             /* virtual us of the last MOVE queued (rate limit) */
    bool have_held;                /* a MOVE that came too soon after the last one: sent at the next sample */
    SyborgPointerEvent held;
    QEMUTimer *sample_timer;
    uint32_t int_enabled;
    uint32_t count, head;
    uint32_t dropped, coalesced;
    SyborgPointerEvent cur;        /* latched into the registers */
    SyborgPointerEvent pending;    /* being assembled from input events */
    uint32_t synced_buttons;       /* the buttons of the last queued entry: DOWN/UP edges */
    int32_t dz;
    SyborgPointerEvent fifo[PTR_FIFO_MAX];
    QemuInputHandlerState *hs;
    /* syborg_pointer_touch (multitouch hosts: the Android app): per finger, as the input path's fields above */
    uint32_t mt_buttons[PTR_SLOTS];
    bool mt_have[PTR_SLOTS];
    SyborgPointerEvent mt_held[PTR_SLOTS];
    int64_t mt_last[PTR_SLOTS];
    /* QEMU input-layer multitouch (INPUT_EVENT_KIND_MTT: QMP input-send-event "mtt", UIs with touch): per slot
       until the sync, then through syborg_pointer_touch */
    int32_t mtt_x[PTR_SLOTS], mtt_y[PTR_SLOTS];
    uint8_t mtt_down[PTR_SLOTS], mtt_dirty[PTR_SLOTS], mtt_cancel[PTR_SLOTS];
    bool mtt_seen;
};

static SyborgPointerState *ptr_dev;     /* the machine's touch device (syborg_pointer_touch) */

static void ptr_update(SyborgPointerState *s)
{
    qemu_set_irq(s->irq, s->count && s->int_enabled);
}

static void ptr_push(SyborgPointerState *s, const SyborgPointerEvent *e)
{
    SyborgPointerEvent *last = s->count ? &s->fifo[(s->head + s->count - 1) % s->fifo_size] : NULL;
    if ((e->flags & PTR_MOVE) && last && (last->flags & PTR_MOVE) && last->slot == e->slot &&
        s->count >= s->fifo_size - 8) {
        uint32_t keep = last->flags & PTR_COALESCED;
        *last = *e;
        last->flags |= PTR_COALESCED | keep;
        s->coalesced++;
    } else if (s->count < s->fifo_size) {
        s->fifo[(s->head + s->count) % s->fifo_size] = *e;
        s->count++;
    } else if (last) {
        *last = *e;                 /* a FIFO full of button changes: not reachable from fingers */
        s->dropped++;
    }
    if (s->trace) {
        fprintf(stderr, "syborg-pointer: slot %u flags %02x %u,%u buttons %u ts %" PRIu64 " count %u\n",
                e->slot, e->flags, e->x, e->y, e->buttons, e->ts, s->count);
    }
    ptr_update(s);
}

static void ptr_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    SyborgPointerState *s = SYBORG_POINTER(dev);
    static const uint32_t bmap[INPUT_BUTTON__MAX] = {
        [INPUT_BUTTON_LEFT] = 1,
        [INPUT_BUTTON_RIGHT] = 2,
        [INPUT_BUTTON_MIDDLE] = 4,
    };

    switch (evt->type) {
    case INPUT_EVENT_KIND_ABS:
        if (evt->abs.axis == INPUT_AXIS_X) {
            s->pending.x = evt->abs.value;
        } else if (evt->abs.axis == INPUT_AXIS_Y) {
            s->pending.y = evt->abs.value;
        }
        break;
    case INPUT_EVENT_KIND_BTN:
        if (evt->btn.button == INPUT_BUTTON_WHEEL_UP && evt->btn.down) {
            s->dz--;
        } else if (evt->btn.button == INPUT_BUTTON_WHEEL_DOWN && evt->btn.down) {
            s->dz++;
        } else if (evt->btn.down) {
            s->pending.buttons |= bmap[evt->btn.button];
        } else {
            s->pending.buttons &= ~bmap[evt->btn.button];
        }
        break;
    case INPUT_EVENT_KIND_MTT: {
        InputMultiTouchEvent *m = &evt->mtt;
        int sl = (int)m->slot;
        s->mtt_seen = true;
        if (sl < 0 || sl >= PTR_SLOTS) {
            break;
        }
        switch (m->type) {
        case INPUT_MULTI_TOUCH_TYPE_BEGIN: s->mtt_down[sl] = 1; s->mtt_cancel[sl] = 0; break;
        case INPUT_MULTI_TOUCH_TYPE_END: s->mtt_down[sl] = 0; break;
        case INPUT_MULTI_TOUCH_TYPE_CANCEL: s->mtt_down[sl] = 0; s->mtt_cancel[sl] = 1; break;
        case INPUT_MULTI_TOUCH_TYPE_DATA:
            if (m->axis == INPUT_AXIS_X) {
                s->mtt_x[sl] = (int32_t)m->value;
            } else if (m->axis == INPUT_AXIS_Y) {
                s->mtt_y[sl] = (int32_t)m->value;
            }
            break;
        default:
            break;
        }
        s->mtt_dirty[sl] = 1;
        break;
    }
    default:
        break;
    }
}

/* The panel's report rate. A host mouse or the Android screen reports moves at up to 1000/s; a phone's touch
   controller samples at a fixed rate (sample-hz, from the profile's [board.display] touch_rate_hz). Moves
   between two samples are merged into the latest position, sent at the next sample time; a press or a
   release is never delayed and first sends a merged move it overtakes, so the release ends where the finger
   was. Without it the 808 home screen got ~400 moves/s per swipe and fell behind (late release: swipes
   missed or taken for long presses). */
static void ptr_flush_held(SyborgPointerState *s, int64_t now)
{
    if (s->have_held) {
        s->have_held = false;
        s->held.ts = now;
        ptr_push(s, &s->held);
        s->last_move = now;
    }
}

static void ptr_sample(void *opaque)
{
    SyborgPointerState *s = opaque;
    int64_t now = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL);
    ptr_flush_held(s, now);
    for (int i = 0; i < PTR_SLOTS; i++) {
        if (s->mt_have[i]) {
            s->mt_have[i] = false;
            s->mt_held[i].ts = now;
            ptr_push(s, &s->mt_held[i]);
            s->mt_last[i] = now;
        }
    }
}

/* Multitouch from a host that knows its fingers (2026-11-28: the Android app; QEMU's input layer has no finger
   number): one sample of finger `slot` (0 = the first; exyin's pointer number), x/y absolute 0..0x7fff, down,
   cancel (the host withdrew the gesture: the release is cancelled). Main loop (BQL). Per finger as the input
   path: DOWN/UP from its own button edges, its moves merged to the panel rate (sample-hz), a press or release
   never delayed (it first sends the finger's merged move). */
void syborg_pointer_touch(int slot, int x, int y, int down, int cancel);
void syborg_pointer_touch(int slot, int x, int y, int down, int cancel)
{
    SyborgPointerState *s = ptr_dev;
    if (!s || slot < 0 || slot >= PTR_SLOTS) {
        return;
    }
    int64_t t = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL);
    uint32_t was = s->mt_buttons[slot] & 1, now = down ? 1 : 0;
    SyborgPointerEvent e = { .x = (uint32_t)x & 0x7fff, .y = (uint32_t)y & 0x7fff, .buttons = now,
                             .slot = (uint32_t)slot, .ts = t };
    e.flags = now && !was ? PTR_DOWN : !now && was ? PTR_UP : PTR_MOVE;
    if (e.flags == PTR_MOVE && !now) {
        return;                         /* no finger: nothing to report */
    }
    if (e.flags == PTR_UP && cancel) {
        e.flags |= PTR_CANCEL;
    }
    if (e.flags == PTR_MOVE && s->sample_hz) {
        int64_t period = 1000000 / s->sample_hz;
        if (!s->mt_have[slot] && t - s->mt_last[slot] >= period) {
            ptr_push(s, &e);
            s->mt_last[slot] = t;
        } else {
            if (!s->mt_have[slot]) {
                timer_mod_anticipate(s->sample_timer, s->mt_last[slot] + period);
            }
            s->mt_held[slot] = e;
            s->mt_have[slot] = true;
            s->coalesced++;
        }
    } else {
        if (s->mt_have[slot]) {         /* the finger's merged move first: the edge happens where it was */
            s->mt_have[slot] = false;
            s->mt_held[slot].ts = t;
            ptr_push(s, &s->mt_held[slot]);
        }
        ptr_push(s, &e);
        if (e.flags == PTR_MOVE) {
            s->mt_last[slot] = t;
        }
    }
    s->mt_buttons[slot] = now;
}

/* one entry per sync: a left-button edge is DOWN or UP (both, in order, if a tap fell inside one sync is
   impossible here: QEMU syncs after each change), otherwise MOVE */
static void ptr_sync(DeviceState *dev)
{
    SyborgPointerState *s = SYBORG_POINTER(dev);
    if (s->mtt_seen) {                  /* a multitouch report: each changed finger, nothing for the single path */
        s->mtt_seen = false;
        for (int i = 0; i < PTR_SLOTS; i++) {
            if (s->mtt_dirty[i]) {
                s->mtt_dirty[i] = 0;
                syborg_pointer_touch(i, s->mtt_x[i], s->mtt_y[i], s->mtt_down[i], s->mtt_cancel[i]);
                s->mtt_cancel[i] = 0;
            }
        }
        return;
    }
    SyborgPointerEvent e = s->pending;
    uint32_t was = s->synced_buttons & 1, now = e.buttons & 1;
    int64_t t = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL);
    e.z = s->dz;
    e.slot = 0;
    e.ts = t;
    e.flags = now && !was ? PTR_DOWN : !now && was ? PTR_UP : PTR_MOVE;
    if (e.flags == PTR_MOVE && s->sample_hz) {
        int64_t period = 1000000 / s->sample_hz;
        if (!s->have_held && t - s->last_move >= period) {
            ptr_push(s, &e);
            s->last_move = t;
        } else {
            if (!s->have_held) {
                timer_mod(s->sample_timer, s->last_move + period);
            }
            s->held = e;
            s->have_held = true;
            s->coalesced++;
        }
    } else {
        if (s->have_held) {
            timer_del(s->sample_timer);
            ptr_flush_held(s, t);
        }
        ptr_push(s, &e);
        s->last_move = t;
    }
    s->synced_buttons = e.buttons;
    s->dz = 0;
}

static const QemuInputHandler ptr_handler = {
    .name = "syborg-pointer",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS | INPUT_EVENT_MASK_MTT,
    .event = ptr_event,
    .sync = ptr_sync,
};

static uint64_t ptr_read(void *opaque, hwaddr offset, unsigned size)
{
    SyborgPointerState *s = opaque;

    switch (offset >> 2) {
    case 0: return s->absolute ? SYBORG_ID_TOUCHSCREEN : SYBORG_ID_MOUSE;
    case 2: return s->count;
    case 3: return s->cur.x;
    case 4: return s->cur.y;
    case 5: return s->cur.z;
    case 6: return s->cur.buttons;
    case 7: return s->int_enabled;
    case 8: return s->fifo_size;
    case 9: return 2;
    case 10: return 3 | PTR_SLOTS << 8;    /* timestamps, typed events; fingers (syborg_pointer_touch) */
    case 11: return s->cur.slot;
    case 12: return (uint32_t)s->cur.ts;
    case 13: return (uint32_t)(s->cur.ts >> 32);
    case 14: return s->cur.flags;
    case 15: return (s->dropped & 0xffff) | s->coalesced << 16;
    default: return 0;
    }
}

static void ptr_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    SyborgPointerState *s = opaque;

    switch (offset >> 2) {
    case 1:
        if (s->count) {
            s->cur = s->fifo[s->head];
            s->head = (s->head + 1) % s->fifo_size;
            s->count--;
            ptr_update(s);
        }
        break;
    case 7:
        s->int_enabled = value & 1;
        ptr_update(s);
        break;
    default:
        break;
    }
}

static const MemoryRegionOps ptr_ops = {
    .read = ptr_read,
    .write = ptr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void ptr_realize(DeviceState *dev, Error **errp)
{
    SyborgPointerState *s = SYBORG_POINTER(dev);

    if (s->fifo_size == 0 || s->fifo_size > PTR_FIFO_MAX) {
        error_setg(errp, "syborg-pointer: bad fifo-size");
        return;
    }
    memory_region_init_io(&s->iomem, OBJECT(s), &ptr_ops, s, "syborg-pointer", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
    if (s->input) {
        s->hs = qemu_input_handler_register(dev, &ptr_handler);
    }
    s->sample_timer = timer_new_us(QEMU_CLOCK_VIRTUAL, ptr_sample, s);
    if (s->input) {
        ptr_dev = s;
    }
}

static const VMStateDescription vmstate_ptr_event = {
    .name = "syborg-pointer-event",
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(x, SyborgPointerEvent),
        VMSTATE_UINT32(y, SyborgPointerEvent),
        VMSTATE_UINT32(z, SyborgPointerEvent),
        VMSTATE_UINT32(buttons, SyborgPointerEvent),
        VMSTATE_UINT32(slot, SyborgPointerEvent),
        VMSTATE_UINT32(flags, SyborgPointerEvent),
        VMSTATE_UINT64(ts, SyborgPointerEvent),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_ptr = {
    .name = "syborg-pointer",
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(int_enabled, SyborgPointerState),
        VMSTATE_UINT32(count, SyborgPointerState),
        VMSTATE_UINT32(head, SyborgPointerState),
        VMSTATE_UINT32(synced_buttons, SyborgPointerState),
        VMSTATE_STRUCT(cur, SyborgPointerState, 2, vmstate_ptr_event, SyborgPointerEvent),
        VMSTATE_STRUCT_ARRAY(fifo, SyborgPointerState, PTR_FIFO_MAX, 2,
                             vmstate_ptr_event, SyborgPointerEvent),
        VMSTATE_END_OF_LIST()
    }
};

static const Property ptr_properties[] = {
    DEFINE_PROP_UINT32("fifo-size", SyborgPointerState, fifo_size, PTR_FIFO_MAX),
    DEFINE_PROP_BOOL("trace", SyborgPointerState, trace, false),
    DEFINE_PROP_UINT32("sample-hz", SyborgPointerState, sample_hz, 0),
    DEFINE_PROP_BOOL("absolute", SyborgPointerState, absolute, true),
    /* the N95 (S60 3rd edition) has no touch screen: keep the device for the guest driver but
       do not take host mouse input unless asked (-global syborg-pointer.input=on) */
    DEFINE_PROP_BOOL("input", SyborgPointerState, input, false),
};

/* a machine reset: no queued events, nothing pressed, no interrupt */
static void ptr_reset(DeviceState *dev)
{
    SyborgPointerState *s = SYBORG_POINTER(dev);
    s->int_enabled = 0;
    s->count = s->head = 0;
    memset(&s->cur, 0, sizeof(s->cur));
    memset(&s->pending, 0, sizeof(s->pending));
    s->dz = 0;
    s->have_held = false;
    s->last_move = 0;
    memset(s->mt_buttons, 0, sizeof(s->mt_buttons));
    memset(s->mt_have, 0, sizeof(s->mt_have));
    memset(s->mt_last, 0, sizeof(s->mt_last));
    if (s->sample_timer) {
        timer_del(s->sample_timer);
    }
    ptr_update(s);
}

static void ptr_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = ptr_realize;
    device_class_set_legacy_reset(dc, ptr_reset);
    dc->vmsd = &vmstate_ptr;
    device_class_set_props(dc, ptr_properties);
}

static const TypeInfo syborg_input_types[] = {
    {
        .name = TYPE_SYBORG_KEYBOARD,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(SyborgKeyboardState),
        .class_init = kbd_class_init,
    }, {
        .name = TYPE_SYBORG_POINTER,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(SyborgPointerState),
        .class_init = ptr_class_init,
    },
};

DEFINE_TYPES(syborg_input_types)

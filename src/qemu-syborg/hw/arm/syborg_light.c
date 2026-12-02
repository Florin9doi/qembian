/*
 * Syborg light device (ours): the phone's backlight levels and panel power, as the lightldd stand-in sets them
 * (registers: syborg_light.h). QEMU shows nothing of it on the screen (the panel stays lit); every change is a
 * line on stderr ("syborg-light: ...", the session's daemon log) and the QOM properties of /machine/light:
 *   levels  "L0,L1,...,L15" (read-only)    power  1 / 0 (read-only)    changes  SEQ (read-only)
 * so a test sees brightness changes (sydb qmp qom-get {"path": "/machine/light", "property": "levels"}).
 * The hosted board's model of the same registers drives the Linux phone (src/hosted/variant/hlight.cpp).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "syborg.h"
#include "syborg_light.h"

OBJECT_DECLARE_SIMPLE_TYPE(SyborgLightState, SYBORG_LIGHT)

struct SyborgLightState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t level[SYBORG_LIGHT_TARGETS];
    uint32_t power;
    uint32_t seq;
};

static uint64_t syborg_light_read(void *opaque, hwaddr offset, unsigned size)
{
    SyborgLightState *s = opaque;
    unsigned r = offset >> 2;
    if (r >= SYBORG_LIGHT_R_LEVEL && r < SYBORG_LIGHT_R_LEVEL + SYBORG_LIGHT_TARGETS) {
        return s->level[r - SYBORG_LIGHT_R_LEVEL];
    }
    switch (r) {
    case SYBORG_LIGHT_R_ID:      return SYBORG_ID_LIGHT;
    case SYBORG_LIGHT_R_TARGETS: return SYBORG_LIGHT_TARGETS;
    case SYBORG_LIGHT_R_POWER:   return s->power;
    case SYBORG_LIGHT_R_SEQ:     return s->seq;
    case SYBORG_LIGHT_R_MAX:     return SYBORG_LIGHT_MAX;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "syborg-light: read of register 0x%x\n", (int)offset);
        return 0;
    }
}

static void syborg_light_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    SyborgLightState *s = opaque;
    unsigned r = offset >> 2;
    if (r >= SYBORG_LIGHT_R_LEVEL && r < SYBORG_LIGHT_R_LEVEL + SYBORG_LIGHT_TARGETS) {
        uint32_t v = value > SYBORG_LIGHT_MAX ? SYBORG_LIGHT_MAX : (uint32_t)value;
        unsigned t = r - SYBORG_LIGHT_R_LEVEL;
        if (s->level[t] != v) {
            s->level[t] = v;
            s->seq++;
            fprintf(stderr, "syborg-light: target %u level %u\n", t, v);
        }
        return;
    }
    if (r == SYBORG_LIGHT_R_POWER) {
        uint32_t v = value ? 1 : 0;
        if (s->power != v) {
            s->power = v;
            s->seq++;
            fprintf(stderr, "syborg-light: panel %s\n", v ? "on" : "off");
        }
        return;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "syborg-light: write to register 0x%x\n", (int)offset);
}

static const MemoryRegionOps syborg_light_ops = {
    .read = syborg_light_read,
    .write = syborg_light_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static char *syborg_light_get_levels(Object *obj, Error **errp)
{
    SyborgLightState *s = SYBORG_LIGHT(obj);
    GString *g = g_string_new(NULL);
    for (int i = 0; i < SYBORG_LIGHT_TARGETS; i++) {
        g_string_append_printf(g, "%s%u", i ? "," : "", s->level[i]);
    }
    return g_string_free(g, false);
}

static void syborg_light_get_u32(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    SyborgLightState *s = SYBORG_LIGHT(obj);
    uint32_t value = !strcmp(name, "power") ? s->power : s->seq;
    visit_type_uint32(v, name, &value, errp);
}

static void syborg_light_reset(DeviceState *dev)
{
    SyborgLightState *s = SYBORG_LIGHT(dev);
    for (int i = 0; i < SYBORG_LIGHT_TARGETS; i++) {
        s->level[i] = SYBORG_LIGHT_MAX;
    }
    s->power = 1;
    s->seq = 0;
}

static void syborg_light_init(Object *obj)
{
    SyborgLightState *s = SYBORG_LIGHT(obj);
    memory_region_init_io(&s->iomem, obj, &syborg_light_ops, s, "syborg-light", SYBORG_LIGHT_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
}

static const VMStateDescription vmstate_syborg_light = {
    .name = "syborg-light",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(level, SyborgLightState, SYBORG_LIGHT_TARGETS),
        VMSTATE_UINT32(power, SyborgLightState),
        VMSTATE_UINT32(seq, SyborgLightState),
        VMSTATE_END_OF_LIST()
    }
};

static void syborg_light_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->vmsd = &vmstate_syborg_light;
    device_class_set_legacy_reset(dc, syborg_light_reset);
    object_class_property_add_str(oc, "levels", syborg_light_get_levels, NULL);
    object_class_property_set_description(oc, "levels", "light level per target, \"L0,...,L15\" (0..255)");
    object_class_property_add(oc, "power", "uint32", syborg_light_get_u32, NULL, NULL, NULL);
    object_class_property_add(oc, "changes", "uint32", syborg_light_get_u32, NULL, NULL, NULL);
}

static const TypeInfo syborg_light_info = {
    .name = TYPE_SYBORG_LIGHT,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SyborgLightState),
    .instance_init = syborg_light_init,
    .class_init = syborg_light_class_init,
};

static void syborg_light_register_types(void)
{
    type_register_static(&syborg_light_info);
}

type_init(syborg_light_register_types)

/*
 * Syborg (Symbian Virtual Platform) board for modern QEMU.
 *
 * Memory map (fixed by the Symbian baseport's syborg.h, same as the 0.9.1-symbian DTS):
 *   0x00000000 RAM (168 MB default: N95 8GB free RAM with an unpaged core image)
 *   0xc0000000 interrupt controller -> CPU IRQ   0xc0001000 RTC   0xc0002000 timer (irq 1)
 *   0xc0003000 keyboard (2)   0xc0004000 pointer (3)   0xc0005000 framebuffer (4)
 *   0xc0006000..0xc0009000 serial 0..3 (5..8)   0xc000d000 NVMemory 2 = E: (14)
 *   0xc000e000 audio (13)   0xc000f000 GL (host GLES 2 backend, syborg_gl.c)   0xc0010000 NVMemory (12)
 *   0xc0011000 platform (ID, tree offset, POWER (write 1 off, 2 reset), RAM_MB (read: the machine's
 *              RAM; the bootstrap sizes its RAM bank by it), CONFIG ("key=value;..." at +0x400: stand-in
 *              settings, -global syborg-platform.config=...), DEVICE_ID (NUL-terminated string at +0x800,
 *              -global syborg-platform.device-id=ID, the device profile's id), the device tree blob at
 *              +0x1000, 16 MB window)
 *   0xc001d000 accelerometer (syborg_sensor.c: gravity vector set by the host, qom-set /machine/sensor accel
 *              "x,y,z"; no IRQ, the stand-in samples it)   0xc001d800 light (syborg_light.c: backlight levels and
 *              panel power from the lightldd stand-in; qom-get /machine/light levels)
 *   0xc000b000 host bridge (syborg_hostbridge.c, IRQ 17, in the snapshot device's slot: messages between the
 *              hostbridge.ldd ring and hostbridged's Unix socket, -global syborg-hostbridge.socket=PATH)
 *   0x60000000 flash: read-only window, 128 MB unless -global syborg-platform.flash-mb=N (the device
 *              profile's board.flash.size_mb), the ROFS partitions (stands for the phone's NAND);
 *              filled with -device loader,file=ROFS,addr=0x60000000,force-raw=on (scripts/run-modern.sh
 *              does it for ROM.rofs); read by MEDROFS.PDD, so ROFS takes no RAM as on the phone
 * hostfs/snapshot/virtio/nand/usbtest are not modelled; accesses to them read as zero
 * (ignore_memory_transaction_failures), like unmapped addresses on 0.9.1.
 *
 * The ROM image is loaded with -kernel as a raw image at 0x10000 with the standard ARM boot
 * stub, which is what the 0.9.1 fork did too. Options:
 *   -global syborg-fb.width=W -global syborg-fb.height=H   framebuffer size (240x320 default)
 *   -drive if=mtd,format=raw,file=IMG                       NVMemory drive (C:)
 *   -drive if=mtd,index=1,format=raw,file=IMG               second NVMemory drive (E:)
 *   -dtb FILE                                               blob served by the platform device
 *   -audiodev pipewire,id=snd0 -machine audiodev=snd0        host audio for the N95 fake DSP
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "system/runstate.h"
#include "system/blockdev.h"
#include "system/block-backend.h"
#include "chardev/char-fe.h"
#include "target/arm/cpu-qom.h"
#include "qom/object.h"
#include "net/net.h"
#include "syborg.h"
#include "syborg_light.h"
#include "syborg_hostbridge.h"

/* ---- platform device ---- */

OBJECT_DECLARE_SIMPLE_TYPE(SyborgPlatformState, SYBORG_PLATFORM)

#define PLATFORM_TREE_OFFSET 0x1000
#define PLATFORM_CONFIG      0x400      /* .. 0x7ff: "key=value;..." from the device profile */
#define PLATFORM_DEVICE_ID   0x800      /* .. 0xfff: the device id string */

struct SyborgPlatformState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint8_t *dtb;
    uint32_t dtb_size;
    uint32_t ram_mb;            /* set by the board from -m */
    char *device_id;            /* device profile id (tools/device.py qemu-args) */
    char *config;               /* stand-in settings: "key=value;..." (tools/device.py qemu-args) */
    uint32_t flash_mb;          /* size of the read-only flash window at 0x60000000 (board.flash.size_mb) */
    char *flash_file;           /* its contents (<rom>.rofs); the generic loader caps raw images at the RAM size */
};

static uint64_t syborg_platform_read(void *opaque, hwaddr offset, unsigned size)
{
    SyborgPlatformState *s = opaque;

    if (offset >= PLATFORM_TREE_OFFSET) {
        uint64_t v = 0;
        offset -= PLATFORM_TREE_OFFSET;
        for (unsigned i = 0; i < size; i++) {
            if (offset + i < s->dtb_size) {
                v |= (uint64_t)s->dtb[offset + i] << (8 * i);
            }
        }
        return v;
    }
    if (offset >= PLATFORM_CONFIG) {
        const char *str = offset >= PLATFORM_DEVICE_ID ? s->device_id : s->config;
        hwaddr base = offset >= PLATFORM_DEVICE_ID ? PLATFORM_DEVICE_ID : PLATFORM_CONFIG;
        uint64_t v = 0;
        size_t n = str ? strlen(str) : 0;
        for (unsigned i = 0; i < size; i++) {
            size_t k = offset - base + i;
            if (k < n) {
                v |= (uint64_t)(uint8_t)str[k] << (8 * i);
            }
        }
        return v;
    }
    switch (offset >> 2) {
    case 0: return SYBORG_ID_PLATFORM;
    case 1: return PLATFORM_TREE_OFFSET;
    case 3: return s->ram_mb;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "syborg-platform: bad read 0x%x\n", (int)offset);
        return 0;
    }
}

static void syborg_platform_write(void *opaque, hwaddr offset, uint64_t value,
                                  unsigned size)
{
    /* word 2 POWER: 1 = switch off, 2 = reset (the N95's modem owns power; our fake modem
       writes it after MTC_POWER_OFF_REQ / MTC_RESET_GENERATE_REQ) */
    if (offset == 8 && value == 1) {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        return;
    }
    if (offset == 8 && value == 2) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        return;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "syborg-platform: write 0x%x ignored\n", (int)offset);
}

static const MemoryRegionOps syborg_platform_ops = {
    .read = syborg_platform_read,
    .write = syborg_platform_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void syborg_platform_realize(DeviceState *dev, Error **errp)
{
    SyborgPlatformState *s = SYBORG_PLATFORM(dev);

    memory_region_init_io(&s->iomem, OBJECT(s), &syborg_platform_ops, s,
                          "syborg-platform", 0x8000);   /* the 8 pages the bootstrap maps (DTB < 28 KB) */
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
}

static const Property syborg_platform_properties[] = {
    DEFINE_PROP_STRING("device-id", SyborgPlatformState, device_id),
    DEFINE_PROP_STRING("config", SyborgPlatformState, config),
    DEFINE_PROP_UINT32("flash-mb", SyborgPlatformState, flash_mb, 128),
    DEFINE_PROP_STRING("flash-file", SyborgPlatformState, flash_file),
};

static void syborg_platform_class_init(ObjectClass *oc, const void *data)
{
    DEVICE_CLASS(oc)->realize = syborg_platform_realize;
    device_class_set_props(DEVICE_CLASS(oc), syborg_platform_properties);
}

static const TypeInfo syborg_platform_info = {
    .name = TYPE_SYBORG_PLATFORM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SyborgPlatformState),
    .class_init = syborg_platform_class_init,
};

/* ---- machine ---- */

static struct arm_boot_info syborg_binfo = {
    .loader_start = 0x0,
    .board_id = 0,
};

static void syborg_init(MachineState *machine)
{
    MemoryRegion *sysmem = get_system_memory();
    Object *cpuobj;
    DeviceState *intc, *dev;
    qemu_irq pic[32];
    DriveInfo *dinfo;
    SyborgPlatformState *plat;

    cpuobj = object_new(machine->cpu_type);
    /* 0.9.1 had no TrustZone: keep the CPU without EL3 so CP15 behaves the same */
    if (object_property_find(cpuobj, "has_el3")) {
        object_property_set_bool(cpuobj, "has_el3", false, &error_fatal);
    }
    qdev_realize(DEVICE(cpuobj), NULL, &error_fatal);

    memory_region_add_subregion(sysmem, 0, machine->ram);

    intc = qdev_new(TYPE_SYBORG_INTC);
    qdev_prop_set_uint32(intc, "num-interrupts", 32);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(intc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(intc), 0, 0xc0000000);
    sysbus_connect_irq(SYS_BUS_DEVICE(intc), 0,
                       qdev_get_gpio_in(DEVICE(cpuobj), ARM_CPU_IRQ));
    for (int i = 0; i < 32; i++) {
        pic[i] = qdev_get_gpio_in(intc, i);
    }

    sysbus_create_simple(TYPE_SYBORG_RTC, 0xc0001000, NULL);

    dev = qdev_new(TYPE_SYBORG_TIMER);
    qdev_prop_set_uint32(dev, "frequency", 100000);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xc0002000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[1]);

    sysbus_create_simple(TYPE_SYBORG_KEYBOARD, 0xc0003000, pic[2]);
    sysbus_create_simple(TYPE_SYBORG_POINTER, 0xc0004000, pic[3]);
    {
        /* /machine/fb: the lid of a two-panel phone sets its active-panel at run time (sydb phone) */
        DeviceState *fb = sysbus_create_simple(TYPE_SYBORG_FB, 0xc0005000, pic[4]);
        object_property_add_const_link(OBJECT(machine), "fb", OBJECT(fb));
    }

    dev = qdev_new(TYPE_SYBORG_AUDIO);
    if (machine->audiodev) {
        qdev_prop_set_string(dev, "audiodev", machine->audiodev);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xc000e000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[13]);

    /* host GL backend for the guest's GLES rasteriser (syborg_gl.c; -global syborg-gl.backend=off) */
    {   /* at a stable QOM path for qom-get/qom-set of its settings: /machine/gl */
        DeviceState *gl = qdev_new(TYPE_SYBORG_GL);
        object_property_add_child(OBJECT(machine), "gl", OBJECT(gl));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(gl), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(gl), 0, 0xc000f000);
    }

    for (int i = 0; i < 4; i++) {
        dev = qdev_new(TYPE_SYBORG_SERIAL);
        qdev_prop_set_chr(dev, "chardev", serial_hd(i));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xc0006000 + i * 0x1000);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[5 + i]);
    }

    dev = qdev_new(TYPE_SYBORG_NVMEM);
    dinfo = drive_get(IF_MTD, 0, 0);
    if (dinfo) {
        qdev_prop_set_drive_err(dev, "drive", blk_by_legacy_dinfo(dinfo), &error_fatal);
    } else {
        warn_report("syborg: no NVMemory drive (-drive if=mtd,format=raw,file=...)");
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xc0010000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[12]);

    /* second NVMemory for the N95's E: (memory card / mass memory), in the unused NAND slot */
    dev = qdev_new(TYPE_SYBORG_NVMEM);
    dinfo = drive_get(IF_MTD, 0, 1);
    if (dinfo) {
        qdev_prop_set_drive_err(dev, "drive", blk_by_legacy_dinfo(dinfo), &error_fatal);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xc000d000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[14]);

    dev = qdev_new(TYPE_SYBORG_PLATFORM);
    plat = SYBORG_PLATFORM(dev);
    plat->ram_mb = machine->ram_size / MiB;
    if (machine->dtb) {
        gsize len = 0;
        g_autoptr(GError) err = NULL;
        gchar *data = NULL;
        if (!g_file_get_contents(machine->dtb, &data, &len, &err)) {
            error_report("syborg: cannot read dtb %s: %s", machine->dtb, err->message);
            exit(1);
        }
        plat->dtb = (uint8_t *)data;
        plat->dtb_size = len;
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xc0011000);

    /* the fake BB5 modem (syborg_modem.c): port 0 at 0xc0019000 (IRQ 15), port 1 at 0xc001b000 (IRQ 16);
       its settings are the platform's board config (modem.*, audio.ring_units) */
    {
        DeviceState *modem = qdev_new(TYPE_SYBORG_MODEM);
        qemu_configure_nic_device(modem, false, NULL);  /* packet data: -nic user,model=syborg-modem */
        if (plat->config) {
            qdev_prop_set_string(modem, "config", plat->config);
        }
        object_property_add_child(OBJECT(machine), "modem", OBJECT(modem));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(modem), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(modem), 0, 0xc0019000);
        sysbus_mmio_map(SYS_BUS_DEVICE(modem), 1, 0xc001b000);
        sysbus_connect_irq(SYS_BUS_DEVICE(modem), 0, pic[15]);
        sysbus_connect_irq(SYS_BUS_DEVICE(modem), 1, pic[16]);
    }

    /* the accelerometer (syborg_sensor.c), after the modem's 4 pages; /machine/sensor for qom-set */
    {
        DeviceState *sensor = qdev_new(TYPE_SYBORG_SENSOR);
        object_property_add_child(OBJECT(machine), "sensor", OBJECT(sensor));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(sensor), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(sensor), 0, 0xc001d000);
    }

    /* the backlight and panel power (syborg_light.c), the upper half of the sensor's page (no bootstrap mapping of
       its own: docs/hacks.md H-light-sensor-page); /machine/light for qom-get */
    {
        DeviceState *light = qdev_new(TYPE_SYBORG_LIGHT);
        object_property_add_child(OBJECT(machine), "light", OBJECT(light));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(light), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(light), 0, SYBORG_LIGHT_PHYS);
    }

    /* the host bridge (syborg_hostbridge.c) in the snapshot device's mapped, unmodelled slot, IRQ 17:
       -global syborg-hostbridge.socket=PATH (hostbridged); /machine/hostbridge for qom-get */
    {
        DeviceState *hb = qdev_new(TYPE_SYBORG_HOSTBRIDGE);
        object_property_add_child(OBJECT(machine), "hostbridge", OBJECT(hb));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(hb), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(hb), 0, SYBORG_HOSTBRIDGE_PHYS);
        sysbus_connect_irq(SYS_BUS_DEVICE(hb), 0, pic[SYBORG_HOSTBRIDGE_IRQ]);
    }

    /* the Ethernet NIC (syborg_net.c) in the baseport's net slot (KHwSVPNetDevice, EIntNet0): on the
       first -nic (e.g. -nic user); without one its link is down. /machine/net */
    {
        DeviceState *net = qdev_new(TYPE_SYBORG_NET);
        qemu_configure_nic_device(net, true, NULL);
        object_property_add_child(OBJECT(machine), "net", OBJECT(net));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(net), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(net), 0, 0xc000c000);
        sysbus_connect_irq(SYS_BUS_DEVICE(net), 0, pic[9]);
    }

    /* read-only flash window (ROFS partition), outside RAM */
    {
        MemoryRegion *flash = g_new(MemoryRegion, 1);
        uint32_t mb = SYBORG_PLATFORM(dev)->flash_mb;   /* -global syborg-platform.flash-mb (<= 1024) */
        if (mb < 1 || mb > 1024) {
            error_report("syborg: flash-mb %u out of range (1..1024)", mb);
            exit(1);
        }
        memory_region_init_rom(flash, NULL, "syborg.flash", (uint64_t)mb * MiB, &error_fatal);
        memory_region_add_subregion(sysmem, 0x60000000, flash);
        const char *ff = SYBORG_PLATFORM(dev)->flash_file;
        if (ff && *ff) {
            gchar *data = NULL;
            gsize len = 0;
            GError *err = NULL;
            if (!g_file_get_contents(ff, &data, &len, &err)) {
                error_report("syborg: flash-file %s: %s", ff, err->message);
                exit(1);
            }
            if (len > (gsize)mb * MiB) {
                error_report("syborg: flash-file %s is %zu bytes, the flash window %u MB", ff, (size_t)len, mb);
                exit(1);
            }
            memcpy(memory_region_get_ram_ptr(flash), data, len);
            g_free(data);
        }
    }

    syborg_binfo.ram_size = machine->ram_size;
    arm_load_kernel(ARM_CPU(cpuobj), machine, &syborg_binfo);
}

static void syborg_machine_init(MachineClass *mc)
{
    mc->desc = "Syborg (Symbian Virtual Platform) as a virtual N95: ARM1136 r0p2 (-cpu cortex-a8 for the old A8 builds)";
    machine_add_audiodev_property(mc);
    mc->init = syborg_init;
    mc->max_cpus = 1;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm1136-r2");   /* the N95 OMAP2420 core (r0p2); kernel built __CPU_ARM1136__ (patch 0011) */
    mc->default_ram_size = 168 * MiB;     /* must match the bootstrap (KHwRamSizeMb, patch 0010) */
    mc->default_ram_id = "syborg.ram";
}

DEFINE_MACHINE_ARM("syborg", syborg_machine_init)

static void syborg_register_types(void)
{
    type_register_static(&syborg_platform_info);
}

type_init(syborg_register_types)

/*
 * The hard disk of the Nokia N91 (-M nokian91,hdd=FILE) on the OMAP1710's second MMC controller: 0xFFFB7C00, interrupt 74
 * (level 2 line 42), DMA requests 54 / 55 [V code, EPBUSMV.DLL]. The drive is nokia6630_hdd.h, the controller QEMU's.
 * Its ready line is GPIO 5, high; without hdd= it stays low and the phone shows no disk.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/arm/omap.h"
#include "hw/core/irq.h"
#include "hw/core/qdev.h"
#include "hw/core/sysbus.h"
#include "hw/sd/sd.h"
#include "../sd/sdmmc-internal.h"
#include "system/address-spaces.h"
#include "nokia6630_soc.h"
#include "nokia6630_hdd.h"

#define TYPE_RM43_HDD "nokian91-hdd"
#define RM43_HDD_READY 5
#define RM43_HDD_IRQ   42

static Hdd rm43_hdd;
static int rm43_hdd_fd = -1;

static bool hdd_file_read(void *opaque, uint32_t lba, uint8_t *buf)
{
    return pread(rm43_hdd_fd, buf, HDD_SECTOR, (off_t)lba * HDD_SECTOR) == HDD_SECTOR;
}

static bool hdd_file_write(void *opaque, uint32_t lba, const uint8_t *buf)
{
    return pwrite(rm43_hdd_fd, buf, HDD_SECTOR, (off_t)lba * HDD_SECTOR) == HDD_SECTOR;
}

static size_t hdd_do_command(SDState *sd, SDRequest *req, uint8_t *resp, size_t respsz)
{
    uint32_t r;

    memset(resp, 0, respsz);
    if (!hdd_bus_command(&rm43_hdd, req->cmd, req->arg, &r)) {
        return 0;
    }
    stl_be_p(resp, r);
    return 4;
}

static size_t hdd_write_data(SDState *sd, const void *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        hdd_data_write(&rm43_hdd, ((const uint8_t *)buf)[i]);
    }
    return len;
}

static size_t hdd_read_data(SDState *sd, void *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        ((uint8_t *)buf)[i] = hdd_data_read(&rm43_hdd);
    }
    return len;
}

static bool hdd_true(SDState *sd)
{
    return true;
}

static bool hdd_false(SDState *sd)
{
    return false;
}

static void hdd_realize(DeviceState *dev, Error **errp)
{
}

static void hdd_dev_reset(DeviceState *dev)
{
    hdd_reset(&rm43_hdd);
}

static void hdd_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    SDCardClass *sc = SDMMC_COMMON_CLASS(oc);

    dc->realize = hdd_realize;
    dc->vmsd = NULL;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, hdd_dev_reset);
    sc->do_command = hdd_do_command;
    sc->write_data = hdd_write_data;
    sc->read_data = hdd_read_data;
    sc->receive_ready = hdd_true;
    sc->data_ready = hdd_true;
    sc->get_inserted = hdd_true;
    sc->get_readonly = hdd_false;
}

static const TypeInfo hdd_type = {
    .name = TYPE_RM43_HDD,
    .parent = TYPE_SDMMC_COMMON,        /* only so that the SD bus takes it: all it does is here */
    .class_init = hdd_class_init,
};

static void hdd_register(void)
{
    type_register_static(&hdd_type);
}
type_init(hdd_register)

void rm43_hdd_init(struct omap_mpu_state_s *mpu, const char *file)
{
    DeviceState *mmc, *disk;
    struct stat st;

    if (!file) {
        return;
    }
    rm43_hdd_fd = open(file, O_RDWR | O_CLOEXEC);
    if (rm43_hdd_fd < 0 || fstat(rm43_hdd_fd, &st)) {
        error_report("hdd=%s: %s", file, strerror(errno));
        exit(1);
    }
    rm43_hdd.sectors = MIN(st.st_size / HDD_SECTOR, 0x0fffffff);
    rm43_hdd.read = hdd_file_read;
    rm43_hdd.write = hdd_file_write;
    mmc = qdev_new(TYPE_OMAP_MMC);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(mmc), &error_fatal);
    omap_mmc_set_clk(mmc, omap_findclk(mpu, "mmc_ck"));
    memory_region_add_subregion_overlap(get_system_memory(), 0xfffb7c00,
                                        sysbus_mmio_get_region(SYS_BUS_DEVICE(mmc), 0), 10);
    sysbus_connect_irq(SYS_BUS_DEVICE(mmc), 0, qdev_get_gpio_in(mpu->ih[1], RM43_HDD_IRQ));
    rm1_mmc_connect_dma(mmc, 1);
    disk = qdev_new(TYPE_RM43_HDD);
    qdev_realize_and_unref(disk, qdev_get_child_bus(mmc, "sd-bus"), &error_fatal);
    rm1_gpio_set_input(0, RM43_HDD_READY, true);
}

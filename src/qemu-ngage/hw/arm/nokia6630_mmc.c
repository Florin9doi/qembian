/*
 * The memory card slot of the Nokia 6630, 6680, N70, N72 and N90 (-M nokia6630,mmc=FILE): a card on the OMAP1610's
 * MMC/SD controller 1, which QEMU's OMAP model already has (hw/sd/omap_mmc.c, level-2 line 23, DMA requests 21 / 22).
 *
 * epbusm.dll reaches it through ekern's register helpers (0x5000D360..0x5000D444), which take controller 1
 * (0xFFFB7800) or 2 (0xFFFB7C00) by the chip type at 0x800005EC; here that is 0, controller 1, with the
 * interrupt "Lv2_MMCSdio1" and DMA requests 21 (TX) and 22 (RX) [V 0x50078144, 0x500781E4].
 *
 * Addresses are the 6630's; the other phones have the same code (tests/nokia6630_board_test.py MemoryCard).
 *
 * The slot's cover switch is GPIO2 line 6 ("Gpio2_Bit6", interrupt on both edges, ecust.dll 0x50039958): the
 * variant's media-change object answers 1 (door closed) when the line is high, 0 (door open) when low
 * [V 0x5003983C]. The bus controller asks for no card while the door is open. An empty slot is left "open", so
 * a phone without mmc= behaves as before [inferred: the real phone reads closed with an empty slot too].
 *
 * The card's supply is the modem's: the phone sends ISI resource 0x17 message 0x2D and wants 0x2E back, else it
 * treats the slot as empty (isi-replies-rm1.txt) [V 0x500373AC, 0x50039924]. The driver then speaks MMC (CMD1, not
 * ACMD41) and offers only the 1.65-1.95 V bit, so the card is QEMU's eMMC with that bit and
 * a CSD the media driver takes (nokia6630_mmc_csd.h), both through patches/qemu-ngage/0058 [V run].
 *
 * The controller's DMA requests (devices 21 and 22) reach the DMA lines through the request multiplexer
 * (nokia6630_dmamux.h): the driver's receive channel waits on line 1, not 22 [V run]. Only the card goes through it
 * here; the SPI (line 1, N90) and camera (lines 3, 5) models raise the line their driver was given.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qobject/qdict.h"
#include "hw/core/irq.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/sd/sd.h"
#include "system/block-backend.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "nokia6630_soc.h"
#include "nokia6630_mmc_csd.h"
#include "nokia6630_dmamux.h"

#define RM1_MMC_DOOR_MODULE 1       /* GPIO2 */
#define RM1_MMC_DOOR_LINE   6

extern void (*emmc_csd_hook)(uint8_t *csd, uint64_t size);     /* hw/sd/sd.c */

/* device numbers of the two controllers' requests; the second one is the N91's hard disk (nokia6630_hdd.c) */
static const int rm1_mmc_drq[4] = { 21, 22, 54, 55 };          /* TX, RX, TX, RX */

static struct {
    MemoryRegion mr;
    struct omap_mpu_state_s *mpu;
    QEMUTimer *raise;
    uint32_t reg[RM1_DMAMUX_REGS];
    bool level[4];                  /* the controllers' requests, as rm1_mmc_drq */
    bool out[4];                    /* what the DMA lines were told */
} rm1_mux;

static void mux_set(int n, bool on)
{
    if (rm1_mux.out[n] == on) {
        return;
    }
    rm1_mux.out[n] = on;
    for (int line = 1; line <= RM1_DMAMUX_LINES; line++) {
        if (rm1_dmamux_device(rm1_mux.reg, line) == rm1_mmc_drq[n]) {
            qemu_set_irq(rm1_mux.mpu->drq[line], on);
        }
    }
}

static void mux_raise(void *opaque)
{
    for (int n = 0; n < 4; n++) {
        if (rm1_mux.level[n]) {
            mux_set(n, true);
        }
    }
}

/*
 * A request falls at once but rises from a timer: the driver's write to MMC_CMD raises it, QEMU's DMA then moves the
 * first frame at once, and its accesses to MMC_DATA are blocked while MMC_CMD's write is still running ("Blocked
 * re-entrant IO"): the first 32 half-words were lost.
 */
static void mux_mmc_request(void *opaque, int n, int level)
{
    rm1_mux.level[n] = level;
    if (!level) {
        mux_set(n, false);
    } else if (!rm1_mux.out[n]) {
        timer_mod_ns(rm1_mux.raise, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

static uint64_t mux_read(void *opaque, hwaddr addr, unsigned size)
{
    return rm1_mux.reg[addr >> 2];
}

static void mux_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    for (int n = 0; n < 4; n++) {
        mux_set(n, false);
    }
    rm1_mux.reg[addr >> 2] = val;
    mux_raise(NULL);
}

static const MemoryRegionOps mux_ops = {
    .read = mux_read,
    .write = mux_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void mux_reset(void *opaque)
{
    rm1_dmamux_reset(rm1_mux.reg);
    memset(rm1_mux.level, 0, sizeof(rm1_mux.level));
    memset(rm1_mux.out, 0, sizeof(rm1_mux.out));
    timer_del(rm1_mux.raise);
}

void rm1_mmc_connect_dma(DeviceState *mmc, int controller)
{
    qemu_irq *in = qemu_allocate_irqs(mux_mmc_request, NULL, 4);

    qdev_connect_gpio_out_named(mmc, "dma-tx", 0, in[2 * controller]);
    qdev_connect_gpio_out_named(mmc, "dma-rx", 0, in[2 * controller + 1]);
}

static void mux_init(struct omap_mpu_state_s *mpu)
{
    rm1_mux.mpu = mpu;
    rm1_mux.raise = timer_new_ns(QEMU_CLOCK_VIRTUAL, mux_raise, NULL);
    mux_reset(NULL);
    memory_region_init_io(&rm1_mux.mr, NULL, &mux_ops, NULL, "omap1610.dmamux", 4 * RM1_DMAMUX_REGS);
    memory_region_add_subregion_overlap(get_system_memory(), 0xfffe10ec, &rm1_mux.mr, 10);
    rm1_mmc_connect_dma(mpu->mmc, 0);
    qemu_register_reset(mux_reset, NULL);
}

void rm1_mmc_init(struct omap_mpu_state_s *mpu, const char *file)
{
    QDict *opts;
    DeviceState *card;
    BlockBackend *blk;
    Error *err = NULL;

    mux_init(mpu);
    if (!file) {
        return;
    }
    opts = qdict_new();
    qdict_put_str(opts, "driver", "raw");
    blk = blk_new_open(file, NULL, opts, BDRV_O_RDWR, &err);
    if (!blk) {
        error_report_err(err);
        exit(1);
    }
    if (blk_getlength(blk) > (int64_t)RM1_MMC_MAX) {
        error_report("mmc=%s: the card image is larger than 1 GB", file);
        exit(1);
    }
    emmc_csd_hook = rm1_mmc_csd;
    card = qdev_new(TYPE_EMMC);
    qdev_prop_set_bit(card, "dual-voltage", true);
    qdev_prop_set_drive_err(card, "drive", blk, &error_fatal);
    qdev_realize_and_unref(card, qdev_get_child_bus(mpu->mmc, "sd-bus"), &error_fatal);
    rm1_gpio_set_input(RM1_MMC_DOOR_MODULE, RM1_MMC_DOOR_LINE, true);
}

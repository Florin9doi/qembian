/*
 * Nokia N800 Internet Tablet (RX-34; TI OMAP2420, Maemo Linux 2.6.18 / 2.6.21): -M nokian800.
 * docs/devices/nokia-n800/bring-up.md has the evidence for every value here.
 *
 * Not a Symbian phone: it is here as the Nokia 770's successor. The SoC and most of the board come from QEMU's own n800
 * machine (hw/arm/nseries.c and omap2.c, removed in 9.2), brought forward from 9.1.3 into nokian800_*.c:
 *
 *   nokian800_soc.c, _clk, _dma, _socdma, _dss, _gpio, _gpmc, _gptimer, _i2c, _intc, _l4, _mmc, _sdrc, _spi,
 *   _synctimer, _tap, _uart    the OMAP2420
 *   nokian800_blizzard.c       Epson S1D13744 display controller behind the RFBI
 *   nokian800_tsc.c            TSC2301: touch screen and keypad
 *   nokian800_tsc2005.c, _lm832x.c   the N810's touch screen and keyboard
 *   nokian800_menelaus.c       TWL92230 power chip and calendar clock
 *   nokian800_tusb.c, _musb    TUSB6010 USB controller
 *   nokian800_onenand.c        the flash (nand=FILE pristine image, flash=FILE the device's own)
 *   nokia770_cbus.c            Retu / Vilma and Tahvo / Betty, shared with the 770
 *   nokia770_dsp.c             the DSP's side of the DSP Gateway, with the sound; shared with the 770
 *
 *   0x80000000  SDRAM, 128 MB
 *   0x40200000  SRAM: the board, as the boot ROM, loads the X-Loader from the flash's first page and starts it;
 *               X-Loader -> NoLo -> Linux are the device's own (H-rx34-bootrom)
 *   GPMC CS 0   OneNAND; CS 1 and 4 the TUSB6010
 *
 * -M nokian810 (Nokia N810, RX-44) is the same board with that device's touch screen, keyboard, GPIO lines and I2C chips
 * (nokian800_n810.c): docs/devices/nokia-n810/bring-up.md.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qobject/qdict.h"
#include "hw/arm/machines-qom.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/i2c/i2c.h"
#include "hw/sd/sd.h"
#include "hw/sensor/tmp105.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/arm/cpu.h"
#include "ui/input.h"
#include "standard-headers/linux/input-event-codes.h"
#include "nokia770_cbus.h"
#include "nokia770_dsp.h"
#include "nokian800_omap2.h"
#include "nokian800_onenand.h"

#define N800_SDRAM_SIZE (128 * MiB)
#define N800_LCD_W 800
#define N800_LCD_H 480

/* GPIO lines [V nseries.c, NoLo's tags] */
#define N800_GPIO_USB_ON      0
#define N800_GPIO_CAM_TURN    12
#define N800_GPIO_ONENAND     26
#define N800_GPIO_USB_INT     58
#define N800_GPIO_CBUS_SEL    64
#define N800_GPIO_CBUS_DAT    65
#define N800_GPIO_CBUS_CLK    66
#define N800_GPIO_CAM_ACT     95
#define N800_GPIO_MMC_SLOT    96
#define N800_GPIO_PEN         103
#define N800_GPIO_HPHONE      107
#define N800_GPIO_RETU        108
#define N800_GPIO_KEYS        109
#define N800_GPIO_BAT_COVER   110
#define N800_GPIO_TAHVO       111
#define N800_GPIO_TMP105      125
/* the N810's, where they differ [nseries.c; PEN, KEYBOARD, SLIDE, KEY_LOCK V by a run, the others not checked] */
#define N810_GPIO_MMC2_VIOSD  9
#define N810_GPIO_HEADSET_AMP 10
#define N810_GPIO_GPS_RESET   12
#define N810_GPIO_MMC2_VSD    23
#define N810_GPIO_LCD_RESET   30
#define N810_GPIO_TSC_RESET   94
#define N810_GPIO_GPS_WAKEUP  95
#define N810_GPIO_SPEAKER_AMP 101
#define N810_GPIO_KEY_LOCK    102
#define N810_GPIO_PEN         106
#define N810_GPIO_KEYBOARD    109
#define N810_GPIO_SLIDE       110
#define N810_GPIO_AIC33_RESET 118

static char *n800_nand;             /* -M nokian800,nand=FILE: the pristine flash image */
static char *n800_flash;            /* -M nokian800,flash=FILE: the device's own flash */
static char *n800_mmc;              /* -M nokian800,mmc=FILE: the memory card in the outer slot */
static char *n800_mmc2;             /* -M nokian800,mmc2=FILE: the card under the battery cover */
static char *n800_dsp;              /* -M nokian800,dsp=c55x: run the DSP program on the C55x core */
static char *n800_dsp_rom;          /* -M nokian800,dsp-rom=FILE: the DSP's mask ROM (tools/c55x/dsp_rom.py) */
static struct omap2_mpu_state_s *n800_mpu;
static void *n800_retu;
static uWireSlave *n800_tsc;         /* N800 */
static void *n810_tsc;               /* N810 */
static DeviceState *n810_keyboard;
static bool n810_slide_open = true;

static qemu_irq n800_gpio(int n)
{
    return qdev_get_gpio_in(n800_mpu->gpio, n);
}

/* ---- catch-all for unmodelled regions (as nokia770.c's) ------------------------------------------ */

typedef struct {
    MemoryRegion mr;
    hwaddr base;
    GHashTable *mem, *seen;
} N800Unknown;

static void n800_unknown_log(N800Unknown *u, hwaddr addr, bool wr, uint64_t val, unsigned size)
{
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    guint n = GPOINTER_TO_UINT(g_hash_table_lookup(u->seen, k));

    if (n < 16) {
        g_hash_table_insert(u->seen, k, GUINT_TO_POINTER(n + 1));
        qemu_log_mask(LOG_UNIMP, "n800: %s %08" HWADDR_PRIx " %u %08" PRIx64 " pc=%08x%s\n",
                      wr ? "W" : "R", u->base + addr, size, val,
                      current_cpu ? (unsigned)ARM_CPU(current_cpu)->env.regs[15] : 0,
                      n + 1 == 16 ? " (further accesses not logged)" : "");
    }
}

static uint64_t n800_unknown_read(void *opaque, hwaddr addr, unsigned size)
{
    N800Unknown *u = opaque;
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, GUINT_TO_POINTER((guint)(addr & ~3u))));
    uint64_t v = (w >> ((addr & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);

    n800_unknown_log(u, addr, false, v, size);
    return v;
}

static void n800_unknown_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    N800Unknown *u = opaque;
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, k));
    unsigned sh = (addr & 3) * 8;
    uint32_t mask = MAKE_64BIT_MASK(sh, size * 8);

    w = (w & ~mask) | (((uint32_t)val << sh) & mask);
    g_hash_table_insert(u->mem, k, GUINT_TO_POINTER(w));
    n800_unknown_log(u, addr, true, val, size);
}

static const MemoryRegionOps n800_unknown_ops = {
    .read = n800_unknown_read,
    .write = n800_unknown_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void n800_unknown(hwaddr base, uint64_t size, const char *name)
{
    N800Unknown *u = g_new0(N800Unknown, 1);

    u->base = base;
    u->mem = g_hash_table_new(g_direct_hash, g_direct_equal);
    u->seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    memory_region_init_io(&u->mr, NULL, &n800_unknown_ops, u, name, size);
    memory_region_add_subregion_overlap(get_system_memory(), base, &u->mr, -20);
}

/* ---- the flash and the boot ROM ------------------------------------------------------------------ */

/*
 * H-rx34-bootrom: the OMAP2420's boot ROM is not there. Its part: the flash starts with the image's size and its load
 * address, then the image [V xloader.bin: 0x2328, 0x40200000]; it goes there and is started. The ROM has opened GPMC
 * chip select 0 at 0x08000000 for the OneNAND [inferred: as n8x0_boot_init's config7 puts it at 0x04000000].
 */
static void n800_bootrom(void)
{
    const uint8_t *head = n800_onenand_page(0);
    uint32_t size = ldl_le_p(head), at = ldl_le_p(head + 4);
    uint8_t *sram = memory_region_get_ram_ptr(&n800_mpu->sram);

    if (at < OMAP2_SRAM_BASE || size > 0x10000 || at + size > OMAP2_SRAM_BASE + n800_mpu->sram_size) {
        warn_report("nokian800: no X-Loader in the flash's first page");
        return;
    }
    memset(sram, 0, n800_mpu->sram_size);
    for (uint32_t i = 0; i < size; i++) {
        uint32_t a = 8 + i;

        sram[at - OMAP2_SRAM_BASE + i] = n800_onenand_page(a / N800_ONENAND_PAGE)[a % N800_ONENAND_PAGE];
    }
    cpu_set_pc(CPU(n800_mpu->cpu), at);
}

/* ---- the panel: MIPI DCS over SPI 1, chip select 1 (after nseries.c's mipid) ------------------------ */

#define N800_PANEL_ID 0x838f03

static struct {
    uint32_t resp;                  /* reply bytes still to shift out, first in bits 24..31 */
    uint8_t selfcheck;
    bool on, asleep;
} n800_panel;

static uint32_t n800_panel_txrx(void *opaque, uint32_t w, int len)
{
    uint32_t out = n800_panel.resp >> 24;

    n800_panel.resp <<= 8;
    if (len > 9) {                  /* NoLo's multi-byte reads: one more clock before the reply */
        w >>= len - 9;
    }
    if (w & 0x100) {
        return out;                 /* a parameter, or the filler of a read */
    }
    switch (w & 0xff) {
    case 0x00: return out;
    case 0x01: n800_panel.on = false; n800_panel.asleep = true; break;
    case 0x04: n800_panel.resp = N800_PANEL_ID << 8; break;
    case 0x09: n800_panel.resp = (n800_panel.asleep ? 0x00530000u : 0x00510000u) | (n800_panel.on ? 0x0400 : 0); break;
    case 0x0a: n800_panel.resp = (uint32_t)(n800_panel.asleep ? 0x08 : 0x98) << 24 | (uint32_t)n800_panel.on << 26; break;
    case 0x0c: n800_panel.resp = 0x55u << 24; break;
    case 0x0f: n800_panel.resp = (uint32_t)n800_panel.selfcheck << 24; break;
    case 0x10: n800_panel.asleep = true; break;
    case 0x11: n800_panel.asleep = false; n800_panel.selfcheck ^= 0x40; break;
    case 0x28: n800_panel.on = false; break;
    case 0x29: n800_panel.on = true; break;
    case 0xbd: n800_panel.resp = 0x01010101; break;     /* the kernel's ESD check: zero = the panel needs a reset [I] */
    case 0xda: n800_panel.resp = (N800_PANEL_ID >> 16 & 0xff) << 24; break;
    case 0xdb: n800_panel.resp = (uint32_t)(N800_PANEL_ID >> 8 & 0xff) << 24; break;
    case 0xdc: n800_panel.resp = (uint32_t)(N800_PANEL_ID & 0xff) << 24; break;
    }

    return out;
}

/* ---- touch screen and keys ------------------------------------------------------------------------- */

/* the factory calibration tslib gets from the rootfs [V nseries.c] */
static const MouseTransformInfo n800_pointercal = {
    .x = N800_LCD_W,
    .y = N800_LCD_H,
    .a = { 14560, -68, -3455208, -39, -9621, 35152972, 65536 },
};

static const MouseTransformInfo n810_pointercal = {
    .x = N800_LCD_W,
    .y = N800_LCD_H,
    .a = { 15041, 148, -4731056, 171, -10238, 35933380, 65536 },
};

static int n800_pen_x, n800_pen_y, n800_abs_x, n800_abs_y;      /* screen pixels */
static bool n800_pen_is_down;

static void n800_pen(int x, int y, bool down)
{
    n800_pen_x = MIN(MAX(x, 0), N800_LCD_W - 1);
    n800_pen_y = MIN(MAX(y, 0), N800_LCD_H - 1);
    n800_pen_is_down = down;
    x = n800_pen_x * 0x7fff / (N800_LCD_W - 1);
    y = n800_pen_y * 0x7fff / (N800_LCD_H - 1);
    if (n810_tsc) {
        tsc2005_pen(n810_tsc, x, y, down);
    } else {
        tsc210x_pen(n800_tsc, x, y, down);
    }
}

static void n800_set_touch(Object *obj, const char *value, Error **errp)
{
    int x, y, d;

    if (sscanf(value, "%d,%d,%d", &x, &y, &d) != 3) {
        error_setg(errp, "touch: X,Y,D");
        return;
    }
    n800_pen(x, y, d != 0);
}

static char *n800_get_touch(Object *obj, Error **errp)
{
    return g_strdup_printf("%d,%d,%d", n800_pen_x, n800_pen_y, n800_pen_is_down);
}

/* the TSC2301's 4 x 4 matrix [V nseries.c n800_keys]; the power key is Retu's */
static const struct { unsigned key; int code; } N800_KEYS[] = {
    { KEY_UP, 1 }, { KEY_LEFT, 4 }, { KEY_ENTER, 5 }, { KEY_RIGHT, 6 }, { KEY_DOWN, 9 },
    { KEY_F5, 2 },                  /* Home */
    { KEY_ESC, 8 },                 /* Cancel / back */
    { KEY_F4, 10 },                 /* Menu */
    { KEY_F6, 13 },                 /* full screen */
    { KEY_F7, 14 },                 /* + (zoom in) */
    { KEY_F8, 12 },                 /* - (zoom out) */
};

/*
 * The N810's keyboard, LM8323 row << 4 | column codes [nseries.c n810_keys]. Left Ctrl = its Ctrl, left Alt = Fn,
 * Insert = Compose, Tab = the keypad's Enter.
 */
static const struct { unsigned key; int code; } N810_KEYS[] = {
    { KEY_Q, 0x01 }, { KEY_K, 0x02 }, { KEY_O, 0x03 }, { KEY_P, 0x04 }, { KEY_BACKSPACE, 0x05 },
    { KEY_A, 0x06 }, { KEY_S, 0x07 }, { KEY_D, 0x08 }, { KEY_F, 0x09 }, { KEY_G, 0x0a }, { KEY_H, 0x0b },
    { KEY_J, 0x0c }, { KEY_W, 0x11 }, { KEY_F4, 0x12 }, { KEY_L, 0x13 }, { KEY_APOSTROPHE, 0x14 },
    { KEY_Z, 0x16 }, { KEY_X, 0x17 }, { KEY_C, 0x18 }, { KEY_V, 0x19 }, { KEY_B, 0x1a }, { KEY_N, 0x1b },
    { KEY_LEFTSHIFT, 0x1c }, { KEY_F7, 0x1f }, { KEY_E, 0x21 }, { KEY_SEMICOLON, 0x22 }, { KEY_MINUS, 0x23 },
    { KEY_EQUAL, 0x24 }, { KEY_LEFTALT, 0x2b }, { KEY_M, 0x2c }, { KEY_F8, 0x2f }, { KEY_R, 0x31 },
    { KEY_LEFTCTRL, 0x32 }, { KEY_SPACE, 0x34 }, { KEY_COMMA, 0x35 }, { KEY_UP, 0x37 }, { KEY_INSERT, 0x3c },
    { KEY_F6, 0x3f }, { KEY_T, 0x41 }, { KEY_DOT, 0x44 }, { KEY_RIGHT, 0x46 }, { KEY_F5, 0x4f },
    { KEY_Y, 0x51 }, { KEY_DOWN, 0x53 }, { KEY_ENTER, 0x55 }, { KEY_ESC, 0x5f }, { KEY_U, 0x61 },
    { KEY_LEFT, 0x64 }, { KEY_I, 0x71 }, { KEY_TAB, 0x75 },
};

/* the host's digits: Fn and a letter of the top row, which carry them in the Latin layouts [V xkb rx-44] */
#define N810_FN 0x2b
static const struct { unsigned key; int code; } N810_DIGITS[] = {
    { KEY_1, 0x01 }, { KEY_2, 0x11 }, { KEY_3, 0x21 }, { KEY_4, 0x31 }, { KEY_5, 0x41 },
    { KEY_6, 0x51 }, { KEY_7, 0x61 }, { KEY_8, 0x71 }, { KEY_9, 0x03 }, { KEY_0, 0x04 },
};

static void n800_input_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    switch (evt->type) {
    case INPUT_EVENT_KIND_ABS:
        if (evt->abs.axis == INPUT_AXIS_X) {
            n800_abs_x = (int64_t)evt->abs.value * N800_LCD_W / (INPUT_EVENT_ABS_MAX + 1);
        } else if (evt->abs.axis == INPUT_AXIS_Y) {
            n800_abs_y = (int64_t)evt->abs.value * N800_LCD_H / (INPUT_EVENT_ABS_MAX + 1);
        }
        if (n800_pen_is_down) {
            n800_pen(n800_abs_x, n800_abs_y, true);
        }
        return;
    case INPUT_EVENT_KIND_BTN:
        if (evt->btn.button == INPUT_BUTTON_LEFT) {
            n800_pen(n800_abs_x, n800_abs_y, evt->btn.down);
        }
        return;
    case INPUT_EVENT_KIND_KEY:
        break;
    default:
        return;
    }
    if (evt->key.key == KEY_F12) {              /* the power key, as the windows' Power */
        n770_retu_key_event(n800_retu, evt->key.down);
        return;
    }
    if (n810_keyboard && evt->key.key == KEY_F9) {      /* slides the keyboard in and out */
        if (evt->key.down) {
            n810_slide_open = !n810_slide_open;
            qemu_set_irq(n800_gpio(N810_GPIO_SLIDE), n810_slide_open);
        }
        return;
    }
    if (n810_keyboard && evt->key.key == KEY_F10) {     /* the key lock switch springs back */
        qemu_set_irq(n800_gpio(N810_GPIO_KEY_LOCK), !evt->key.down);
        return;
    }
    for (unsigned i = 0; n810_keyboard && i < ARRAY_SIZE(N810_KEYS); i++) {
        if (N810_KEYS[i].key == evt->key.key) {
            lm832x_key_event(n810_keyboard, N810_KEYS[i].code, evt->key.down);
            return;
        }
    }
    for (unsigned i = 0; n810_keyboard && i < ARRAY_SIZE(N810_DIGITS); i++) {
        if (N810_DIGITS[i].key == evt->key.key) {
            if (evt->key.down) {
                lm832x_key_event(n810_keyboard, N810_FN, 1);
            }
            lm832x_key_event(n810_keyboard, N810_DIGITS[i].code, evt->key.down);
            if (!evt->key.down) {
                lm832x_key_event(n810_keyboard, N810_FN, 0);
            }
            return;
        }
    }
    for (unsigned i = 0; !n810_keyboard && i < ARRAY_SIZE(N800_KEYS); i++) {
        if (N800_KEYS[i].key == evt->key.key) {
            tsc210x_key_event(n800_tsc, N800_KEYS[i].code, evt->key.down);
            return;
        }
    }
}

static const QemuInputHandler n800_input_handler = {
    .name  = "nokian800 keys and pen",
    .mask  = INPUT_EVENT_MASK_KEY | INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = n800_input_event,
};

/* ---- the memory cards --------------------------------------------------------------------------------- */

static void n800_mmc_slot(void *opaque, int line, int level)
{
    omap2_mmc_select(n800_mpu->mmc, level);
}

static void n800_card(int slot, const char *path)
{
    QDict *opts;
    DeviceState *card;
    BlockBackend *blk;
    Error *err = NULL;

    if (!path) {
        return;
    }
    opts = qdict_new();
    qdict_put_str(opts, "driver", "raw");
    blk = blk_new_open(path, NULL, opts, BDRV_O_RDWR, &err);
    if (!blk) {
        error_report_err(err);
        exit(1);
    }
    card = qdev_new(TYPE_SD_CARD);
    qdev_prop_set_drive_err(card, "drive", blk, &error_fatal);
    qdev_realize_and_unref(card, omap2_mmc_bus(n800_mpu->mmc, slot), &error_fatal);
}

/* ---- the board ------------------------------------------------------------------------------------ */

static void n800_reset(void *opaque)
{
    static bool running;

    n770_retu_power_on(n800_retu, !running);
    running = true;
    n800_onenand_reset();
    n770_dsp_reset();
    memset(&n800_panel, 0, sizeof(n800_panel));
    n800_panel.asleep = true;
    n800_panel.selfcheck = 0xb0;                /* register load and glass tests passed */
    n800_pen(n800_pen_x, n800_pen_y, false);
    qemu_set_irq(n800_gpio(N800_GPIO_HPHONE), 1);       /* no headphones */
    if (n810_keyboard) {
        qemu_set_irq(n800_gpio(N810_GPIO_SLIDE), n810_slide_open);
        qemu_set_irq(n800_gpio(N810_GPIO_KEY_LOCK), 1);
    } else {
        qemu_set_irq(n800_gpio(N800_GPIO_BAT_COVER), 0);        /* closed */
        qemu_set_irq(n800_gpio(N800_GPIO_CAM_ACT), 0);          /* the camera is in its slot */
        qemu_set_irq(n800_gpio(N800_GPIO_CAM_TURN), 1);
    }
    n800_bootrom();
}

static void n8x0_board_init(MachineState *machine, bool n810)
{
    MemoryRegion *sys = get_system_memory();
    struct omap2_mpu_state_s *mpu;
    struct rfbi_chip_s *blizzard = g_new0(struct rfbi_chip_s, 1);
    N770CBus *cbus;
    DeviceState *dev;
    SysBusDevice *usb;
    I2CBus *i2c;

    memory_region_add_subregion(sys, OMAP2_Q2_BASE, machine->ram);
    n800_mpu = mpu = omap2420_mpu_init(machine->ram, machine->cpu_type);

    omap2_gpmc_attach(mpu->gpmc, 0, n800_onenand_init(n800_nand, n800_flash, n800_gpio(N800_GPIO_ONENAND)));

    i2c = omap2_i2c_bus(mpu->i2c[0]);
    dev = DEVICE(i2c_slave_create_simple(i2c, "twl92230", 0x72));
    qdev_connect_gpio_out(dev, 3, qdev_get_gpio_in(mpu->ih[0], OMAP_INT_24XX_SYS_NIRQ));
    dev = DEVICE(i2c_slave_create_simple(i2c, TYPE_TMP105, 0x48));
    qdev_connect_gpio_out(dev, 0, n800_gpio(N800_GPIO_TMP105));

    if (n810) {
        n810_tsc = tsc2005_init(n800_gpio(N810_GPIO_PEN));
        tsc2005_set_transform(n810_tsc, &n810_pointercal);
        omap2_mcspi_attach(mpu->mcspi[0], tsc2005_txrx, n810_tsc, 0);
        /* the second bus [V NoLo "not found at bus 1", the kernel's probes]; nseries.c had the keyboard on the first */
        i2c = omap2_i2c_bus(mpu->i2c[1]);
        i2c_slave_create_simple(i2c, TYPE_N810_AIC33, 0x18);
        i2c_slave_create_simple(i2c, TYPE_N810_TSL2563, 0x29);
        i2c_slave_create_simple(i2c, TYPE_N810_LP5521, 0x32);
        n810_keyboard = DEVICE(i2c_slave_create_simple(i2c, TYPE_LM8323, 0x45));
        qdev_connect_gpio_out(n810_keyboard, 0, n800_gpio(N810_GPIO_KEYBOARD));
    } else {
        n800_tsc = tsc2301_init(NULL, n800_gpio(N800_GPIO_KEYS), n800_gpio(N800_GPIO_PEN));
        tsc210x_set_transform(n800_tsc, &n800_pointercal);
        omap2_mcspi_attach(mpu->mcspi[0], tsc210x_txrx, n800_tsc->opaque, 0);
    }
    omap2_mcspi_attach(mpu->mcspi[0], n800_panel_txrx, NULL, 1);

    blizzard->opaque = s1d13745_init(NULL);
    blizzard->block = s1d13745_write_block;
    blizzard->write = s1d13745_write;
    blizzard->read = s1d13745_read;
    omap2_rfbi_attach(mpu->dss, 0, blizzard);

    cbus = n770_cbus_init(n800_gpio(N800_GPIO_CBUS_DAT));
    qdev_connect_gpio_out(mpu->gpio, N800_GPIO_CBUS_CLK, cbus->clk);
    qdev_connect_gpio_out(mpu->gpio, N800_GPIO_CBUS_DAT, cbus->dat);
    qdev_connect_gpio_out(mpu->gpio, N800_GPIO_CBUS_SEL, cbus->sel);
    if (n800_flash) {
        n770_retu_rtc_keep(n800_flash);
    }
    n800_retu = n770_retu_init(n800_gpio(N800_GPIO_RETU), true);
    n770_cbus_attach(cbus, n800_retu);
    n770_cbus_attach(cbus, n770_tahvo_init(n800_gpio(N800_GPIO_TAHVO)));

    dev = qdev_new("tusb6010");
    usb = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(usb, &error_fatal);
    sysbus_connect_irq(usb, 0, n800_gpio(N800_GPIO_USB_INT));
    omap2_gpmc_attach(mpu->gpmc, 1, sysbus_mmio_get_region(usb, 0));
    omap2_gpmc_attach(mpu->gpmc, 4, sysbus_mmio_get_region(usb, 1));
    qdev_connect_gpio_out(mpu->gpio, N800_GPIO_USB_ON, qdev_get_gpio_in(dev, 0));

    qdev_connect_gpio_out(mpu->gpio, N800_GPIO_MMC_SLOT, qemu_allocate_irq(n800_mmc_slot, NULL, 0));
    /* N800: slot 0 is the kernel's "internal" (under the cover) [V file manager]; N810: the other way round [V file manager] */
    n800_card(n810 ? 0 : 1, n800_mmc);
    n800_card(n810 ? 1 : 0, n800_mmc2);

    n770_dsp_select(n800_dsp);
    n770_dsp_rom(n800_dsp_rom);
    n770_dsp_init(sys, qdev_get_gpio_in(mpu->ih[0], OMAP_INT_24XX_MAIL_U0_MPU), machine->audiodev, true);

    n800_unknown(0x48000000, 0x01000000, "n800.l4");
    n800_unknown(0x54000000, 0x01000000, "n800.sti");
    n800_unknown(0x58000000, 0x05100000, "n800.dsp");
    n800_unknown(0x68000000, 0x01000000, "n800.l3");
    n800_unknown(0x00000000, 0x40000000, "n800.gpmc");
    qemu_register_reset(n800_reset, NULL);
    qemu_input_handler_activate(qemu_input_handler_register(NULL, &n800_input_handler));
    object_property_add_str(OBJECT(machine), "touch", n800_get_touch, n800_set_touch);
}

static void n800_board_init(MachineState *machine)
{
    n8x0_board_init(machine, false);
}

static void n810_board_init(MachineState *machine)
{
    n8x0_board_init(machine, true);
}

#define N800_PATH_PROPERTY(name)                                                  \
    static char *n800_get_##name(Object *obj, Error **errp)                       \
    {                                                                             \
        return g_strdup(n800_##name);                                             \
    }                                                                             \
    static void n800_set_##name(Object *obj, const char *v, Error **errp)         \
    {                                                                             \
        g_free(n800_##name);                                                      \
        n800_##name = *v ? g_strdup(v) : NULL;                                    \
    }

N800_PATH_PROPERTY(nand)
N800_PATH_PROPERTY(flash)
N800_PATH_PROPERTY(mmc)
N800_PATH_PROPERTY(mmc2)
N800_PATH_PROPERTY(dsp)
N800_PATH_PROPERTY(dsp_rom)

static void n800_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Nokia N800 Internet Tablet (RX-34, OMAP2420, Maemo Linux)";
    mc->init = n800_board_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm1136-r2");
    mc->default_ram_size = N800_SDRAM_SIZE;
    mc->default_ram_id = "nokian800.sdram";
    machine_add_audiodev_property(mc);
    object_class_property_add_str(oc, "nand", n800_get_nand, n800_set_nand);
    object_class_property_set_description(oc, "nand", "the pristine flash image (eka1/tools/n800_flash.py)");
    object_class_property_add_str(oc, "flash", n800_get_flash, n800_set_flash);
    object_class_property_set_description(oc, "flash", "the device's own flash (kept), made from nand= when missing");
    object_class_property_add_str(oc, "mmc", n800_get_mmc, n800_set_mmc);
    object_class_property_set_description(oc, "mmc", "the memory card in the outer slot");
    object_class_property_add_str(oc, "mmc2", n800_get_mmc2, n800_set_mmc2);
    object_class_property_set_description(oc, "mmc2", "the memory card under the battery cover");
    object_class_property_add_str(oc, "dsp", n800_get_dsp, n800_set_dsp);
    object_class_property_set_description(oc, "dsp", "c55x: run the DSP program on the C55x core (draft); "
                                          "default: the gateway stand-in");
    object_class_property_add_str(oc, "dsp-rom", n800_get_dsp_rom, n800_set_dsp_rom);
    object_class_property_set_description(oc, "dsp-rom", "dsp=c55x: the DSP's mask ROM (tools/c55x/dsp_rom.py)");
}

static void n810_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    n800_class_init(oc, data);
    mc->desc = "Nokia N810 Internet Tablet (RX-44, OMAP2420)";
    mc->init = n810_board_init;
}

static const TypeInfo n800_type = {
    .name = MACHINE_TYPE_NAME("nokian800"),
    .parent = TYPE_MACHINE,
    .class_init = n800_class_init,
    .interfaces = arm_machine_interfaces,
};

static const TypeInfo n810_type = {
    .name = MACHINE_TYPE_NAME("nokian810"),
    .parent = TYPE_MACHINE,
    .class_init = n810_class_init,
    .interfaces = arm_machine_interfaces,
};

static void n800_machine_init(void)
{
    type_register_static(&n810_type);
    type_register_static(&n800_type);
}

type_init(n800_machine_init)

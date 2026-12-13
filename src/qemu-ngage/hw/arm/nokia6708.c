/*
 * Nokia 6708 (BenQ P30 platform, UIQ 2.1, Symbian 7.0 / EKA1, TI OMAP1610-class) bring-up board: -M nokia6708.
 * docs/devices/nokia-6708/bring-up.md has the evidence for every value here.
 *
 * The SoC is QEMU's OMAP1510 model made a 1610 by patches 0021-0027 and nokia6630_soc.c (the 6630's), as the
 * bootstrap writes 16xx registers: UART3 at 0xFFFB9800, pin configuration at 0xFFFE1000 [V ROM.bin 0x500006e0].
 * The phone around it:
 *   0x00000000  CS0: the 64 MB NOR flash, Intel command set (medlffs.pdd issues 0x60/0xD0, 0xE8, 0x98) [V].
 *               0..1 MB boot loader, 1..32 MB the EKA1 core (the bootstrap's memory table: physical 0x00100000
 *               + 31 MB at 0x50000000 [V 0x50000628]), 32..64 MB the LFFS (C:) [I]. The flash is the phone's own
 *               file (flash=FILE, made from ppm=DIR/flash.img on first use), so C: is kept across boots.
 *               H-6708-ipl-skip: a 2-word stub over the boot loader's first words jumps to the core at 1 MB.
 *   0x10000000  SDRAM, 32 MB [V bootstrap table]
 *   CS1..CS3    catch-all: every unmodelled access logged ("n6708:"), reads return the last write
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
#include "hw/arm/omap.h"
#include "hw/core/boards.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "hw/block/flash.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "target/arm/cpu.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/qdev.h"
#include "system/reset.h"
#include "nokia6630_soc.h"
#include "nokia6708_modem.h"
#include "nokia6708_i2c.h"
#include "nokia6708_tsc.h"
#include "qom/object.h"
#include "ui/input.h"
#include "standard-headers/linux/input-event-codes.h"

#define N6708_SDRAM_SIZE   (32 * MiB)
#define N6708_FLASH_SIZE   (64 * MiB)
#define N6708_FLASH_SECTOR (128 * KiB)   /* LFFS record headers number 128 KB blocks (.cb2 starts at 0x80) [V] */
#define N6708_FLASH_PARTITION (2 * MiB) /* read-while-write partitions [I: Intel L18/L30] */
#define N6708_CORE_AT      0x00100000

extern bool arm_no_align_fault_mmu_off;      /* patch 0042 (target/arm/tcg/hflags.c) */

static char *n6708_images;          /* -M nokia6708,ppm=DIR: flash.img (eka1/tools/n6708_flash.py) */
static char *n6708_flash;           /* -M nokia6708,flash=FILE: the phone's own flash */

/* ---- catch-all for unmodelled regions (as siemens_sx1.c's) ---------------------------------- */

typedef struct {
    MemoryRegion mr;
    hwaddr base;
    GHashTable *mem;
    GHashTable *seen;
} N6708Unknown;

static uint32_t n6708_pc(void)
{
    return current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0;
}

static void n6708_unknown_log(N6708Unknown *u, hwaddr addr, bool wr, uint64_t val, unsigned size)
{
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    guint n = GPOINTER_TO_UINT(g_hash_table_lookup(u->seen, k));

    if (n < 16) {
        g_hash_table_insert(u->seen, k, GUINT_TO_POINTER(n + 1));
        qemu_log_mask(LOG_UNIMP, "n6708: %s %08" HWADDR_PRIx " %u %08" PRIx64 " pc=%08x%s\n",
                      wr ? "W" : "R", u->base + addr, size, val, n6708_pc(),
                      n + 1 == 16 ? " (further accesses not logged)" : "");
    }
}

static uint64_t n6708_unknown_read(void *opaque, hwaddr addr, unsigned size)
{
    N6708Unknown *u = opaque;
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, GUINT_TO_POINTER((guint)(addr & ~3u))));
    uint64_t v = (w >> ((addr & 3) * 8)) & (size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1);

    n6708_unknown_log(u, addr, false, v, size);
    return v;
}

static void n6708_unknown_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    N6708Unknown *u = opaque;
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, k));
    unsigned sh = (addr & 3) * 8;
    uint32_t mask = size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1) << sh;

    w = (w & ~mask) | (((uint32_t)val << sh) & mask);
    g_hash_table_insert(u->mem, k, GUINT_TO_POINTER(w));
    n6708_unknown_log(u, addr, true, val, size);
}

static const MemoryRegionOps n6708_unknown_ops = {
    .read = n6708_unknown_read,
    .write = n6708_unknown_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void n6708_unknown(MemoryRegion *sys, hwaddr base, uint64_t size, const char *name, int prio)
{
    N6708Unknown *u = g_new0(N6708Unknown, 1);

    u->base = base;
    u->mem = g_hash_table_new(g_direct_hash, g_direct_equal);
    u->seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    memory_region_init_io(&u->mr, NULL, &n6708_unknown_ops, u, name, size);
    memory_region_add_subregion_overlap(sys, base, &u->mr, prio);
}

/* ---- the NOR flash -------------------------------------------------------------------------- */

static const char *n6708_pristine(void)
{
    static char *path;

    if (!path) {
        if (!n6708_images) {
            error_report("nokia6708: give the images with -M nokia6708,ppm=eka1/n6708 (flash.img)[,flash=FILE]");
            exit(1);
        }
        path = g_build_filename(n6708_images, "flash.img", NULL);
    }
    return path;
}

/* flash=FILE is the phone: made from ppm=DIR/flash.img when missing, then opened read-write (C: stays) */
static BlockBackend *n6708_flash_blk(void)
{
    QDict *opts;
    BlockBackend *blk;
    Error *err = NULL;

    if (!n6708_flash) {
        return NULL;
    }
    if (!g_file_test(n6708_flash, G_FILE_TEST_EXISTS)) {
        g_autofree gchar *buf = NULL;
        gsize len;

        if (!g_file_get_contents(n6708_pristine(), &buf, &len, NULL) || len != N6708_FLASH_SIZE ||
            !g_file_set_contents(n6708_flash, buf, len, NULL)) {
            error_report("nokia6708: cannot make %s from %s", n6708_flash, n6708_pristine());
            exit(1);
        }
    }
    opts = qdict_new();
    qdict_put_str(opts, "driver", "raw");
    blk = blk_new_open(n6708_flash, NULL, opts, BDRV_O_RDWR, &err);
    if (!blk) {
        error_report_err(err);
        exit(1);
    }
    return blk;
}

static void n6708_flash_init(void)
{
    BlockBackend *blk = n6708_flash_blk();
    DeviceState *fl = qdev_new(TYPE_PFLASH_CFI01);
    PFlashCFI01 *pf = PFLASH_CFI01(fl);

    if (blk) {
        qdev_prop_set_drive(fl, "drive", blk);
    }
    qdev_prop_set_uint32(fl, "num-blocks", N6708_FLASH_SIZE / N6708_FLASH_SECTOR);
    qdev_prop_set_uint64(fl, "sector-length", N6708_FLASH_SECTOR);
    qdev_prop_set_uint32(fl, "partition-size", N6708_FLASH_PARTITION);
    qdev_prop_set_uint8(fl, "write-buffer-log2", 6);       /* [I] as the SX1's L18 */
    qdev_prop_set_bit(fl, "nor-program", true);
    /* medlffs reads the ID as bytes (offsets 0..3): each byte from its own lane (patch 0045) [V run] */
    qdev_prop_set_bit(fl, "byte-lane-reads", true);
    qdev_prop_set_uint8(fl, "width", 2);
    qdev_prop_set_uint8(fl, "device-width", 2);
    qdev_prop_set_uint16(fl, "id0", 0x0089);               /* Intel [I]: what medlffs checks is not read yet */
    qdev_prop_set_uint16(fl, "id1", 0x880d);               /* medlffs accepts 0x880B..0x8810 [V 0x50553bc8] */
    qdev_prop_set_string(fl, "name", "nokia6708.flash");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(fl), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(fl), 0, OMAP_CS0_BASE);
    /*
     * The LFFS (C:) half answers at CS1: medlffs.pdd's first command is Read Array (0xFF) at 0x04000000 [V run
     * 2026-12-13, pc 0x505540c8]. The file holds it at 32 MB (n6708_flash.py); one device keeps the read-while-write
     * partitions, so LFFS commands do not disturb XIP reads of the core [I: two chips on CS0 / CS1 on the phone].
     */
    {
        MemoryRegion *hi = g_new(MemoryRegion, 1);

        memory_region_init_alias(hi, NULL, "nokia6708.flash-cs1", pflash_cfi01_get_memory(pf),
                                 N6708_FLASH_SIZE / 2, N6708_FLASH_SIZE / 2);
        memory_region_add_subregion_overlap(get_system_memory(), OMAP_CS1_BASE, hi, 0);
    }
    if (!blk) {
        g_autofree gchar *buf = NULL;
        gsize len;

        if (!g_file_get_contents(n6708_pristine(), &buf, &len, NULL)) {
            error_report("nokia6708: cannot read %s", n6708_pristine());
            exit(1);
        }
        memcpy(memory_region_get_ram_ptr(pflash_cfi01_get_memory(pf)), buf, MIN(len, (gsize)N6708_FLASH_SIZE));
    }
}

/* ---- keypad -------------------------------------------------------------------------------- */

/*
 * ekeyb.dll scans the OMAP MPUIO matrix (0xFFFB5000) [V 0x5055b2c4]: 4 steps, each drives one column low (KBC 0xE,
 * 0xD, 0xB, 0x7: columns 0..3, table 0x5055bc9c), and reads 5 rows (KBR bits 0..4, low = pressed). Scan code =
 * table 0x5055bc30 [row * 4 + column] [V]; the names are Symbian's TStdScanCode values [I]:
 *        col 0          col 1        col 2        col 3
 *   r0   B4 App0        A7 Device3   A5 Device1   A6 Device2
 *   r1   08 Home        A8 Device4   0A PageUp    C4 Yes
 *   r2   AA Device6     AC Device8   AB Device7   B7 App3
 *   r3   09 End         A9 Device5   0B PageDown  B6 App2
 *   r4   85 Nkp*        B9 App5      7F #         B5 App1
 * Ekdata.dll turns them into key codes [V table 0x504B29D8 over the blocks at 0x504B288C]: C4 -> EKeyYes, 08..0C ->
 * Home, End, PageUp, PageDown, Insert, 7F..85 -> "#[]-= / *", 94 Menu, A4..AC -> EKeyDevice0..8, B4..B9 ->
 * EKeyApplication0..5. What each key does on the phone, pressed on the home screen and in the dialer [V run,
 * 2026-12-14]: rows 1-4 x columns 0-2 are the keypad (the dialer types 1 2 3 4 5 6 7 8 9 * 0 #; outside it 08 =
 * EKeyHome opens the launcher); 2 / 8 / 4 / 6 / 5 are UIQ's four-way up / down / left / right and
 * confirm (EKeyDevice4..8); row 0 holds the Phone key (B4: idle screen <-> dialer), the launcher key (A7), the side
 * up / down keys (A5 / A6: list selection, the Sounds volume dialog); column 3 Send (C4: the call list), Contacts
 * (B7), Calendar (B6) and B5 (no effect seen [doubt]). The power key is not in the matrix: MPUIO input 1
 * ("Armio_Bit1", A4 = EKeyDevice0: the Power menu). Host keys as the window's (H-6708-keymap).
 */
static const struct { unsigned key; int row, col; } N6708_KEYS[] = {
    { KEY_1, 1, 0 }, { KEY_2, 1, 1 }, { KEY_3, 1, 2 },
    { KEY_4, 2, 0 }, { KEY_5, 2, 1 }, { KEY_6, 2, 2 },
    { KEY_7, 3, 0 }, { KEY_8, 3, 1 }, { KEY_9, 3, 2 },
    { KEY_KPASTERISK, 4, 0 }, { KEY_0, 4, 1 }, { KEY_F10, 4, 2 },      /* F10 = "#", as the window's */
    { KEY_UP, 1, 1 }, { KEY_DOWN, 3, 1 }, { KEY_LEFT, 2, 0 }, { KEY_RIGHT, 2, 2 },
    { KEY_ENTER, 2, 1 },                                                /* the four-way on 2 / 8 / 4 / 6, 5 */
    { KEY_PAGEUP, 0, 2 }, { KEY_PAGEDOWN, 0, 3 },                       /* the side keys (A5 / A6) */
    { KEY_F3, 1, 3 },                                                   /* Send */
    { KEY_F5, 0, 1 },                                                   /* the launcher ("Menu") */
    { KEY_F6, 0, 0 },                                                   /* the Phone key */
    { KEY_F7, 3, 3 }, { KEY_F8, 2, 3 }, { KEY_F9, 4, 3 },               /* Calendar, Contacts, B5 */
};

static struct omap_mpu_state_s *n6708_mpu;

static void n6708_pen_abs(bool down);
static bool n6708_pen_down(void);
static int n6708_abs_x, n6708_abs_y;

static void n6708_key_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    if (evt->type == INPUT_EVENT_KIND_ABS) {     /* the pen (H-6708-touch) */
        if (evt->abs.axis == INPUT_AXIS_X) {
            n6708_abs_x = evt->abs.value;
        } else if (evt->abs.axis == INPUT_AXIS_Y) {
            n6708_abs_y = evt->abs.value;
        }
        if (n6708_pen_down()) {
            n6708_pen_abs(true);
        }
        return;
    }
    if (evt->type == INPUT_EVENT_KIND_BTN) {
        if (evt->btn.button == INPUT_BUTTON_LEFT) {
            n6708_pen_abs(evt->btn.down);
        }
        return;
    }
    if (evt->type != INPUT_EVENT_KIND_KEY) {
        return;
    }
    if (evt->key.key == KEY_F12) {                 /* the power key, as the window's Power */
        /* "Armio_Bit1": the key on MPUIO input 1, high while pressed; ekeyb sends scan code A4 (EKeyDevice0)
         * [V 0x5055B8C0, 0x5055B918] */
        qemu_log_mask(LOG_UNIMP, "n6708-key: Armio1 (A4) %s\n", evt->key.down ? "down" : "up");
        qemu_set_irq(omap_mpuio_in_get(n6708_mpu->mpuio)[1], evt->key.down);
        return;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(N6708_KEYS); i++) {
        if (N6708_KEYS[i].key == evt->key.key) {
            qemu_log_mask(LOG_UNIMP, "n6708-key: row %d col %d %s\n", N6708_KEYS[i].row, N6708_KEYS[i].col,
                          evt->key.down ? "down" : "up");
            omap_mpuio_key(n6708_mpu->mpuio, N6708_KEYS[i].row, N6708_KEYS[i].col, evt->key.down);
            return;
        }
    }
}

static const QemuInputHandler n6708_key_handler = {
    .name  = "nokia6708 keypad and pen",
    .mask  = INPUT_EVENT_MASK_KEY | INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = n6708_key_event,
};

/* ---- the I2C master (H-6708-i2c) ------------------------------------------------------------ */

/* ei2c.dll's byte-register I2C master at 0xFFFB3800, over QEMU's 16-bit OMAP1510 I2C (nokia6708_i2c.c) */
static N6708I2C n6708_i2c;
static qemu_irq n6708_i2c_irq;

static uint64_t n6708_i2c_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    uint8_t v = n6708_i2c_read(&n6708_i2c, addr);

    qemu_set_irq(n6708_i2c_irq, n6708_i2c.irq);
    return v;
}

static void n6708_i2c_mmio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    unsigned before = n6708_i2c.transfers;
    unsigned ntx = n6708_i2c.ntx;
    uint8_t tx[N6708_I2C_FIFO];

    memcpy(tx, n6708_i2c.tx, sizeof(tx));
    n6708_i2c_write(&n6708_i2c, addr, val);
    if (n6708_i2c.transfers != before) {
        g_autofree char *hex = g_strdup("");

        for (unsigned i = 0; i < ntx; i++) {
            g_autofree char *old = hex;
            hex = g_strdup_printf("%s %02x", old, tx[i]);
        }
        qemu_log_mask(LOG_UNIMP, "n6708-i2c: dev %02x reg %02x %s%s (cmd %02x)\n",
                      n6708_i2c.reg[N6708_I2C_DEVICE], n6708_i2c.reg[N6708_I2C_ADDRESS],
                      val & N6708_I2C_CMD_READ ? "read" : "write", hex, (unsigned)val);
    }
    qemu_set_irq(n6708_i2c_irq, n6708_i2c.irq);
}

static const MemoryRegionOps n6708_i2c_ops = {
    .read = n6708_i2c_mmio_read,
    .write = n6708_i2c_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- the modem CPU's power ------------------------------------------------------------------ */

/*
 * M32POWERONP30.DLL powers the modem CPU ("M32") on [V 0x5058A074]: a power-chip request, then GPIO 9 of the 1510
 * GPIO block (0xFFFCE000) as an output, high for 0x7530 kernel delays, low again: a power-key pulse. It then
 * waits for "Armio_Bit2", MPUIO input 2 (IO_CNTL bit 2 set as an input [V 0x5058A2D8]), whose interrupt completes
 * its request; without it the phone shows M32Failure.jpg. The board answers the pulse by raising MPUIO input 2
 * N6708_M32_READY_MS after the pulse ends and keeps it high (the modem runs) (H-6708-m32).
 * [inferred] what the line is on the phone (the modem's "running" output) and the edge the driver wants.
 */
#define N6708_M32_READY_MS 50

static QEMUTimer *n6708_m32_timer;
static bool n6708_m32_key;

static void n6708_m32_ready(void *opaque)
{
    qemu_log_mask(LOG_UNIMP, "n6708-m32: modem running (MPUIO input 2 high)\n");
    qemu_irq_raise(omap_mpuio_in_get(n6708_mpu->mpuio)[2]);
    n6708_modem_set_power(omap1_uart_chr[0], true);
}

static void n6708_m32_pwrkey(void *opaque, int line, int level)
{
    if (level && !n6708_m32_key) {
        qemu_log_mask(LOG_UNIMP, "n6708-m32: power key pressed (GPIO 9 high)\n");
    } else if (!level && n6708_m32_key) {
        qemu_log_mask(LOG_UNIMP, "n6708-m32: power key released (GPIO 9 low)\n");
        timer_mod(n6708_m32_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + N6708_M32_READY_MS);
    }
    n6708_m32_key = level;
}

/* ---- the touch screen (H-6708-touch) ------------------------------------------------------- */

/*
 * The TSC2301 on Microwire chip select 0 (nokia6708_tsc.c). Its /DAV output is "Gpio_Bit2" of the 1510 GPIO block
 * (0xFFFCE000): exyin makes bit 2 an input with a falling-edge interrupt (helpers on +0x08, +0x0C, +0x18, bound at
 * 0x50573730) [V]. A conversion ends N6708_TSC_CONV_MS after it starts [I: the rate exyin sees while the pen is
 * down]. The host's absolute pointer (left button) is the pen; screen -> raw through the phone's live calibration
 * (super page, physical N6708_TSC_CAL), so taps land where the window server expects them after a recalibration.
 * Machine property touch = "X,Y,D" (screen pixels, D 1 down / 0 up), as the 7710's.
 */
#define N6708_TSC_CONV_MS 10
#define N6708_TSC_CAL 0x10400994

static N6708Tsc n6708_tsc;
static QEMUTimer *n6708_tsc_timer;
static qemu_irq n6708_tsc_dav;
static int n6708_pen_x, n6708_pen_y;        /* screen pixels */
static unsigned n6708_tsc_logged;

static void n6708_tsc_sync(void)
{
    qemu_set_irq(n6708_tsc_dav, !n6708_tsc.dav);
    if (n6708_tsc.pending && !timer_pending(n6708_tsc_timer)) {
        timer_mod(n6708_tsc_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + N6708_TSC_CONV_MS);
    }
}

static void n6708_tsc_tick(void *opaque)
{
    n6708_tsc_convert(&n6708_tsc);
    n6708_tsc_sync();
}

static void n6708_tsc_uwire_send(void *opaque, uint16_t word, int nbits)
{
    if (n6708_tsc_logged < 200) {               /* start-up; the port scan repeats it every few seconds */
        n6708_tsc_logged++;
        qemu_log_mask(LOG_UNIMP, "n6708-tsc: <- %04x\n", word);
    }
    n6708_tsc_send(&n6708_tsc, word);
    n6708_tsc_sync();
}

static uint16_t n6708_tsc_uwire_receive(void *opaque, int nbits)
{
    uint16_t v = n6708_tsc_receive(&n6708_tsc);

    if (n6708_tsc_logged < 200 || (n6708_tsc.pen && n6708_tsc_logged < 600)) {     /* and what the pen gives */
        n6708_tsc_logged++;
        qemu_log_mask(LOG_UNIMP, "n6708-tsc: -> %04x\n", v);
    }
    n6708_tsc_sync();
    return v;
}

static void n6708_pen(int sx, int sy, bool down)
{
    int32_t w[6];
    uint8_t b[24];
    uint16_t rx, ry;

    n6708_pen_x = MIN(MAX(sx, 0), N6708_TSC_W - 1);
    n6708_pen_y = MIN(MAX(sy, 0), N6708_TSC_H - 1);
    address_space_read(&address_space_memory, N6708_TSC_CAL, MEMTXATTRS_UNSPECIFIED, b, sizeof(b));
    for (int i = 0; i < 6; i++) {
        w[i] = (int32_t)ldl_le_p(b + 4 * i);
    }
    if (!w[0] || !w[3]) {
        memcpy(w, n6708_tsc_cal_default, sizeof(w));
    }
    n6708_tsc_raw(w, n6708_pen_x, n6708_pen_y, &rx, &ry);
    if (down != n6708_tsc.pen) {
        qemu_log_mask(LOG_UNIMP, "n6708-tsc: pen %s at %d,%d (raw %03x,%03x)\n", down ? "down" : "up",
                      n6708_pen_x, n6708_pen_y, rx, ry);
    }
    n6708_tsc_pen(&n6708_tsc, down, rx, ry);
    n6708_tsc_sync();
}

static void n6708_pen_abs(bool down)
{
    n6708_pen((int64_t)n6708_abs_x * N6708_TSC_W / (INPUT_EVENT_ABS_MAX + 1),
              (int64_t)n6708_abs_y * N6708_TSC_H / (INPUT_EVENT_ABS_MAX + 1), down);
}

static void n6708_set_touch(Object *obj, const char *value, Error **errp)
{
    int x, y, d;

    if (sscanf(value, "%d,%d,%d", &x, &y, &d) != 3) {
        error_setg(errp, "touch: X,Y,D");
        return;
    }
    n6708_pen(x, y, d != 0);
}

static char *n6708_get_touch(Object *obj, Error **errp)
{
    return g_strdup_printf("%d,%d,%d", n6708_pen_x, n6708_pen_y, n6708_tsc.pen);
}

static bool n6708_pen_down(void)
{
    return n6708_tsc.pen;
}

static void n6708_tsc_board_reset(void *opaque)
{
    n6708_tsc.pen = false;
    n6708_tsc_reset(&n6708_tsc);
    timer_del(n6708_tsc_timer);
    qemu_irq_raise(n6708_tsc_dav);          /* /DAV idles high */
}

/* ---- the board ------------------------------------------------------------------------------ */

/*
 * H-6708-ipl-state: what the skipped boot loader leaves for the core's bootstrap. DPLL1 locked: the bootstrap's
 * cold path (0x5000032c) first waits for CTL_REG bit 0 (LOCK) before reprogramming it [V spin at 0x00100330];
 * QEMU resets it to bypass (0x2002, unlocked). The value is the bootstrap's own [V literal 0x5000069c]
 * (QEMU's model sets LOCK from PLL_ENABLE).
 */
static void n6708_reset(void *opaque)
{
    address_space_stw_le(&address_space_memory, 0xfffecf00, 0x2a30, MEMTXATTRS_UNSPECIFIED, NULL);
}

static void n6708_board_init(MachineState *machine)
{
    MemoryRegion *sys = get_system_memory();
    MemoryRegion *boot = g_new(MemoryRegion, 1);
    struct omap_mpu_state_s *mpu;

    memory_region_add_subregion(sys, OMAP_EMIFF_BASE, machine->ram);
    /* OMAP UART behaviour (patch 0036): UART1 = the modem link (its THR interrupt is a level: H-6708-uart1) */
    omap1_uart_omap_mode = 1u << 0 | 1u << 1;
    arm_no_align_fault_mmu_off = true;
    /* the display is the OMAP LCD controller, 208x320 (timing0 PPL 208, timing1 LPP 320) [V run] (patch 0046) */
    omap1610_lcdc = true;
    omap_clkm_setarm_idle_once = true;     /* H-6708-idle: patch 0047 */
    /* UART1: the modem CPU (AT, then the 07.10 advanced-option mux), modelled on the board (nokia6708_modem.c) */
    omap1_uart_chr[0] = n6708_modem_new();
    mpu = omap1610_mpu_init(machine->ram, machine->cpu_type);
    n6708_mpu = mpu;
    rm1_gptimers_init(sys, mpu);
    rm1_gpio_init(sys, mpu);
    rm1_wdt_init(sys);
    n6708_flash_init();

    /* H-6708-ipl-skip: the boot loader is not run; ldr pc,[pc,#-4] -> the core's bootstrap */
    memory_region_init_rom(boot, NULL, "nokia6708.boot", 0x1000, &error_fatal);
    stl_le_p(memory_region_get_ram_ptr(boot), 0xe51ff004);
    stl_le_p((uint8_t *)memory_region_get_ram_ptr(boot) + 4, N6708_CORE_AT);
    memory_region_add_subregion_overlap(sys, OMAP_CS0_BASE, boot, 1);

    n6708_unknown(sys, OMAP_CS1_BASE + N6708_FLASH_SIZE / 2, 0x04000000 - N6708_FLASH_SIZE / 2, "n6708.cs1", -10);
    n6708_unknown(sys, OMAP_CS2_BASE, 0x04000000, "n6708.cs2", -10);
    n6708_unknown(sys, OMAP_CS3_BASE, 0x04000000, "n6708.cs3", -10);
    /* OMAP1610 blocks QEMU's 1510 model lacks, logged until modelled (as the 6630's) */
    n6708_unknown(sys, 0xfffe0000, 0x1000, "n6708.ih2", -10);
    n6708_unknown(sys, 0xfffbe000, 0x2000, "n6708.fffbe", -10);
    n6708_unknown(sys, 0xfffbb000, 0x1000, "n6708.fffbb", -10);
    n6708_unknown(sys, 0xe1000000, 0x00100000, "n6708.dsp", -10);   /* bootstrap maps 0xE1008000, 0xE1011000 [V] */
    n6708_unknown(sys, 0xfff00000, 0x00100000, "n6708.io", -20);    /* every other peripheral address */
    {
        MemoryRegion *i2c = g_new(MemoryRegion, 1);

        memory_region_init_io(i2c, NULL, &n6708_i2c_ops, NULL, "n6708.i2c", 0x400);
        memory_region_add_subregion_overlap(sys, 0xfffb3800, i2c, 1);      /* over omap.i2c */
        n6708_i2c_irq = qdev_get_gpio_in(mpu->ih[1], OMAP_INT_I2C);       /* "Lv2_I2C" [V name table] */
    }
    qemu_register_reset(n6708_reset, NULL);
    qemu_input_handler_activate(qemu_input_handler_register(NULL, &n6708_key_handler));
    n6708_m32_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, n6708_m32_ready, NULL);
    qdev_connect_gpio_out(mpu->gpio, 9, qemu_allocate_irq(n6708_m32_pwrkey, NULL, 0));
    n6708_tsc_dav = qdev_get_gpio_in(mpu->gpio, 2);                  /* "Gpio_Bit2" [V exyin 0x50573730] */
    n6708_tsc_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, n6708_tsc_tick, NULL);
    omap_uwire_attach(mpu->microwire, 0, n6708_tsc_uwire_send, n6708_tsc_uwire_receive, NULL);
    qemu_register_reset(n6708_tsc_board_reset, NULL);
    object_property_add_str(OBJECT(machine), "touch", n6708_get_touch, n6708_set_touch);
}

static char *n6708_get_images(Object *obj, Error **errp)
{
    return g_strdup(n6708_images);
}

static void n6708_set_images(Object *obj, const char *v, Error **errp)
{
    g_free(n6708_images);
    n6708_images = g_strdup(v);
}

static char *n6708_get_flash(Object *obj, Error **errp)
{
    return g_strdup(n6708_flash);
}

static void n6708_set_flash(Object *obj, const char *v, Error **errp)
{
    g_free(n6708_flash);
    n6708_flash = g_strdup(v);
}

static void n6708_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Nokia 6708 (BenQ P30 platform, OMAP1610, UIQ 2.1, Symbian 7.0 EKA1) bring-up board";
    mc->init = n6708_board_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926");     /* the OMAP1610's MPU core */
    mc->default_ram_size = N6708_SDRAM_SIZE;
    mc->default_ram_id = "nokia6708.sdram";
    object_class_property_add_str(oc, "ppm", n6708_get_images, n6708_set_images);
    object_class_property_set_description(oc, "ppm", "directory with flash.img (eka1/tools/n6708_flash.py)");
    object_class_property_add_str(oc, "flash", n6708_get_flash, n6708_set_flash);
    object_class_property_set_description(oc, "flash", "the phone's flash (C: kept), made from ppm=DIR/flash.img");
}

static const TypeInfo n6708_type = {
    .name = MACHINE_TYPE_NAME("nokia6708"),
    .parent = TYPE_MACHINE,
    .class_init = n6708_class_init,
    .interfaces = arm_machine_interfaces,
};

static void n6708_machine_init(void)
{
    type_register_static(&n6708_type);
}

type_init(n6708_machine_init)

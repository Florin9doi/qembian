/*
 * Nokia 770 Internet Tablet (SU-18; TI OMAP1710, Maemo Linux 2.6.16): -M nokia770.
 * docs/devices/nokia-770/bring-up.md has the evidence for every value here.
 *
 * Not a Symbian phone: it is here because its SoC is the Nokia 6630's. The SoC is QEMU's OMAP1510 model made a 16xx by
 * patches 0021-0027 and nokia6630_soc.c, with the system DMA in its own 16-channel mode (patch 0049). The board takes
 * from QEMU's n8x0 boards (hw/arm/nseries.c, removed in 9.2) what the N800 shares with the 770: the CBUS power chips
 * (nokia770_cbus.c), the Epson display controller and the panel (nokia770_lcd.c).
 *
 *   0x10000000  SDRAM, 64 MB
 *   0x20000000  the OMAP's SRAM: the board, as the boot ROM, loads the X-Loader from the NAND's first block to
 *               0x20000400 and starts it; X-Loader -> NoLo -> Linux are the device's own (H-su18-bootrom)
 *   0xFFFBCC00  NAND controller with the 128 MB large-page chip (nokia770_nand.h); nand=FILE is the pristine image
 *               (eka1/tools/n770_flash.py), flash=FILE the device's own, made from it on first use
 *   0xFFFB7C00  the second MMC controller: the memory card slot (mmc=FILE)
 *   MPUIO 9/10/11  CBUS clock, data, select: Retu (interrupt GPIO 62) and Tahvo (GPIO 40)
 *   uWire CS 0  ADS7846 touch screen (pen GPIO 15, low = down), CS 3 the panel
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
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/sd/sd.h"
#include "hw/i2c/i2c.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/reset.h"
#include "system/system.h"
#include "chardev/char.h"
#include "target/arm/cpu.h"
#include "ui/input.h"
#include "standard-headers/linux/input-event-codes.h"
#include "nokia6630_soc.h"
#include "nokia6630_mmc_csd.h"
#include "nokia770.h"
#include "nokia770_nand.h"

#define N770_SDRAM_SIZE (64 * MiB)
#define N770_XLOADER_AT 0x20000400
#define N770_IH2_MMC2   42
#define N770_IH1_MAILBOX 10
#define N770_DRQ_NAND   23
#define N770_DRQ_MMC2TX 54
#define N770_DRQ_MMC2RX 55

/* GPIO n of the 16xx: module n / 16, line n % 16 */
#define N770_GPIO_SHELL   5                 /* the protective shell, high = off the screen [V NoLo, gpio-switch] */
#define N770_GPIO_PEN     15
#define N770_GPIO_HPHONE  14
#define N770_GPIO_COVER   23
#define N770_GPIO_TAHVO   40
#define N770_GPIO_RETU    62

extern bool arm_no_align_fault_mmu_off;      /* patch 0042 (target/arm/tcg/hflags.c) */

static char *n770_nand_img;         /* -M nokia770,nand=FILE: the pristine NAND image */
static char *n770_flash;            /* -M nokia770,flash=FILE: the device's own NAND */
static char *n770_dsp;             /* -M nokia770,dsp=stub: the gateway stand-in, not the DSP program */
static char *n770_mmc;             /* -M nokia770,mmc=FILE: the memory card */
static struct omap_mpu_state_s *n770_mpu;
static void *n770_retu;

static void n770_gpio(int n, bool level)
{
    rm1_gpio_set_input(n / 16, n % 16, level);
}

static void n770_gpio_irq(void *opaque, int n, int level)
{
    n770_gpio(n, level);
}

/* ---- catch-all for unmodelled regions (as nokia6708.c's) ------------------------------------- */

typedef struct {
    MemoryRegion mr;
    hwaddr base;
    GHashTable *mem;
    GHashTable *seen;
} N770Unknown;

static void n770_unknown_log(N770Unknown *u, hwaddr addr, bool wr, uint64_t val, unsigned size)
{
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    guint n = GPOINTER_TO_UINT(g_hash_table_lookup(u->seen, k));

    if (n < 16) {
        g_hash_table_insert(u->seen, k, GUINT_TO_POINTER(n + 1));
        qemu_log_mask(LOG_UNIMP, "n770: %s %08" HWADDR_PRIx " %u %08" PRIx64 " pc=%08x%s\n",
                      wr ? "W" : "R", u->base + addr, size, val,
                      current_cpu ? (unsigned)ARM_CPU(current_cpu)->env.regs[15] : 0,
                      n + 1 == 16 ? " (further accesses not logged)" : "");
    }
}

static uint64_t n770_unknown_read(void *opaque, hwaddr addr, unsigned size)
{
    N770Unknown *u = opaque;
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, GUINT_TO_POINTER((guint)(addr & ~3u))));
    uint64_t v = (w >> ((addr & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);

    n770_unknown_log(u, addr, false, v, size);
    return v;
}

static void n770_unknown_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    N770Unknown *u = opaque;
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, k));
    unsigned sh = (addr & 3) * 8;
    uint32_t mask = MAKE_64BIT_MASK(sh, size * 8);

    w = (w & ~mask) | (((uint32_t)val << sh) & mask);
    g_hash_table_insert(u->mem, k, GUINT_TO_POINTER(w));
    n770_unknown_log(u, addr, true, val, size);
}

static const MemoryRegionOps n770_unknown_ops = {
    .read = n770_unknown_read,
    .write = n770_unknown_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void n770_unknown(MemoryRegion *sys, hwaddr base, uint64_t size, const char *name, int prio)
{
    N770Unknown *u = g_new0(N770Unknown, 1);

    u->base = base;
    u->mem = g_hash_table_new(g_direct_hash, g_direct_equal);
    u->seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    memory_region_init_io(&u->mr, NULL, &n770_unknown_ops, u, name, size);
    memory_region_add_subregion_overlap(sys, base, &u->mr, prio);
}

/* ---- small registers ---------------------------------------------------------------------------- */

/* the OMAP1710's ID registers (as the 6630 board's rm1_omap1710_ids) */
static uint64_t n770_id_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t v;

    switch ((uintptr_t)opaque + (addr & ~3)) {
    case 0xfffe2000: v = 0x00aaaafc; break;
    case 0xfffe2004: v = 0x0000b5f7; break;
    case 0xfffed400: v = 0x03330100; break;     /* ES 2.x: Linux's table has 0x03330100 for die revision 1, 2 */
    default:         v = 0x1b5f702f; break;
    }
    return v >> ((addr & 3) * 8);
}

static void n770_ro_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
}

static const MemoryRegionOps n770_id_ops = {
    .read = n770_id_read,
    .write = n770_ro_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* the 32 kHz synchronisation counter (0xFFFBC410): free-running, Linux's clock source */
static uint64_t n770_sync32k_read(void *opaque, hwaddr addr, unsigned size)
{
    if ((addr & ~3) != 0x10) {
        return 0x10;
    }
    return (uint32_t)muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), 32768, NANOSECONDS_PER_SECOND) >>
           ((addr & 3) * 8);
}

static const MemoryRegionOps n770_sync32k_ops = {
    .read = n770_sync32k_read,
    .write = n770_ro_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 2, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 4 },
};

/* FUNC_MUX_ARM_DMA_A..G (0xFFFE10EC..0xFFFE1104): five 6-bit fields a register, device - 1 for request n [V dma.c] */
static uint32_t n770_dmamux[7];

static uint64_t n770_dmamux_read(void *opaque, hwaddr addr, unsigned size)
{
    return n770_dmamux[addr >> 2];
}

static void n770_dmamux_set(unsigned r, uint32_t v)
{
    n770_dmamux[r] = v;
    for (int i = 0; i < 5 && r * 5 + i < 31; i++) {
        omap_dma_request_mux(n770_mpu->dma, r * 5 + i + 1, ((v >> (6 * i)) & 0x3f) + 1);
    }
}

static void n770_dmamux_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    n770_dmamux_set(addr >> 2, val);
}

static const MemoryRegionOps n770_dmamux_ops = {
    .read = n770_dmamux_read,
    .write = n770_dmamux_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void n770_dmamux_reset(void)
{
    for (unsigned r = 0; r < ARRAY_SIZE(n770_dmamux); r++) {
        uint32_t v = 0;

        for (int i = 0; i < 5; i++) {
            v |= (uint32_t)((r * 5 + i) & 0x3f) << (6 * i);
        }
        n770_dmamux_set(r, v);
    }
}

/*
 * The Serial Trace Interface (registers 0xFFFEA000, channels 0xFFFEA400 + 4 * n): Linux prints its console there
 * (channel 32; 0xC3 starts a message, the channel's number written to channel 253 ends it) [V run]. The text goes to
 * the fourth -serial, else to the log ("n770-sti:").
 */
static GString *n770_sti_line;

static uint64_t n770_sti_read(void *opaque, hwaddr addr, unsigned size)
{
    return (addr & ~3) == 0x14 ? 1 : 0;         /* SYSSTATUS: reset done */
}

static void n770_sti_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    if ((addr & ~3) == 0x7f4 && val == 0x20 && n770_sti_line->len) {
        val = '\n';
        size = 1;
    } else if ((addr & ~3) != 0x480) {
        return;
    }
    for (unsigned i = 0; i < size; i++, val >>= 8) {
        uint8_t c = val;

        if (c == 0xc3 || c == '\r') {
            continue;
        }
        if (c != '\n') {
            g_string_append_c(n770_sti_line, c);
            continue;
        }
        if (serial_hd(3)) {
            g_string_append_c(n770_sti_line, '\n');
            qemu_chr_write_all(serial_hd(3), (uint8_t *)n770_sti_line->str, n770_sti_line->len);
        } else {
            qemu_log_mask(LOG_UNIMP, "n770-sti: %s\n", n770_sti_line->str);
        }
        g_string_truncate(n770_sti_line, 0);
    }
}

static const MemoryRegionOps n770_sti_ops = {
    .read = n770_sti_read,
    .write = n770_sti_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void n770_io(MemoryRegion *sys, const MemoryRegionOps *ops, void *opaque, const char *name, hwaddr at,
                    uint64_t size)
{
    MemoryRegion *mr = g_new(MemoryRegion, 1);

    memory_region_init_io(mr, NULL, ops, opaque, name, size);
    memory_region_add_subregion_overlap(sys, at, mr, 20);
}

/* ---- the NAND ------------------------------------------------------------------------------------ */

static Su18Nand n770_nand;
static int n770_nand_fd = -1;

static void n770_nand_flush(Su18Nand *n, uint32_t first, uint32_t pages)
{
    if (n770_nand_fd >= 0 &&
        pwrite(n770_nand_fd, su18_nand_page(n, first), (size_t)pages * SU18_NAND_RAW,
               (off_t)first * SU18_NAND_RAW) != (ssize_t)pages * SU18_NAND_RAW) {
        error_report("nokia770: NAND write-through failed");
    }
}

static void n770_nand_drq(Su18Nand *n, bool level)
{
    qemu_set_irq(n770_mpu->drq[N770_DRQ_NAND], level);
}

static uint64_t n770_nand_read(void *opaque, hwaddr addr, unsigned size)
{
    return su18_nand_read(&n770_nand, addr, size);
}

static void n770_nand_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    su18_nand_write(&n770_nand, addr, val, size);
}

static const MemoryRegionOps n770_nand_ops = {
    .read = n770_nand_read,
    .write = n770_nand_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void n770_nand_init(MemoryRegion *sys)
{
    g_autofree gchar *img = NULL;
    gsize len = 0;
    const char *from = n770_nand_img;

    n770_nand.store = g_malloc(SU18_NAND_SIZE);
    if (n770_flash) {
        n770_nand_fd = open(n770_flash, O_RDWR | O_CREAT, 0644);
        if (n770_nand_fd < 0) {
            error_report("nokia770: cannot open %s", n770_flash);
            exit(1);
        }
        if (pread(n770_nand_fd, n770_nand.store, SU18_NAND_SIZE, 0) == (ssize_t)SU18_NAND_SIZE) {
            from = NULL;                        /* the device's own NAND */
        } else if (lseek(n770_nand_fd, 0, SEEK_END) != 0) {
            error_report("nokia770: %s is not a NAND image of this board (%llu bytes)", n770_flash,
                         (unsigned long long)SU18_NAND_SIZE);
            exit(1);
        }
    }
    if (from || !n770_flash) {
        if (!from || !g_file_get_contents(from, &img, &len, NULL) || len != SU18_NAND_SIZE) {
            error_report("nokia770: give the NAND image with -M nokia770,nand=eka1/n770/nand.img[,flash=FILE] "
                         "(eka1/tools/n770_flash.py)");
            exit(1);
        }
        memcpy(n770_nand.store, img, SU18_NAND_SIZE);
        n770_nand_flush(&n770_nand, 0, SU18_NAND_PAGES);
    }
    n770_nand.flush = n770_nand_flush;
    n770_nand.drq = n770_nand_drq;
    n770_io(sys, &n770_nand_ops, NULL, "nokia770.nand", 0xfffbcc00, 0x100);
}

/*
 * H-su18-bootrom: the OMAP1710's boot ROM is not there. Its part: the table of contents in the NAND's first page gives
 * the offset and size of "X-LOADER", which goes to 0x20000400 (where its entry code expects to be [V xl.raw]). It
 * leaves why the chip started at 0x200003E0: the reset status register at +8 and ARM_SYSST at +0xC (X-Loader clears
 * ARM_SYSST and passes the copy on to NoLo [V xl.raw, FUN_10406ff4]); the other two words stay zero [inferred].
 */
static void n770_bootrom(uint16_t rststat)
{
    const uint8_t *toc = su18_nand_page(&n770_nand, 0);
    uint32_t off = ldl_le_p(toc), size = ldl_le_p(toc + 4);
    uint8_t *sram = memory_region_get_ram_ptr(&n770_mpu->imif_ram);

    if (memcmp(toc + 0x14, "X-LOADER", 8) || size > 0x3c00 || off > 16 * SU18_NAND_PAGE) {
        warn_report("nokia770: no X-Loader in the NAND's first page");
        return;
    }
    memset(sram, 0, 0x400);
    stl_le_p(sram + 0x3e8, rststat);
    stl_le_p(sram + 0x3ec, n770_mpu->clkm.cold_start);
    for (uint32_t i = 0; i < size; i++) {
        uint32_t a = off + i;

        sram[0x400 + i] = su18_nand_page(&n770_nand, a / SU18_NAND_PAGE)[a % SU18_NAND_PAGE];
    }
    cpu_set_pc(CPU(n770_mpu->cpu), N770_XLOADER_AT);
}

/* ---- the touch screen ---------------------------------------------------------------------------- */

/*
 * ADS7846 on uWire CS 0: a control byte (start bit 7, channel bits 4..6), then a 12-bit sample after one clock, MSB
 * first. Channels: 1 Y, 3 Z1, 4 Z2, 5 X [V ads7846.c]. Raw values: 0..4095 as the rootfs' pointercal-lph8923
 * expects them. The uWire's EDGE_RD bit (SR1 bit 0 for CS 0) decides what the first clock samples: set (OS 2005, which
 * takes bits 15..4), the MSB; clear (OS 2006, bits 14..3), the null bit before it [V both drivers].
 */
#define N770_UWIRE_SR1 0xfffb3008
#define N770_TS_X0 3698
#define N770_TS_X1 271
#define N770_TS_Y0 3627
#define N770_TS_Y1 340

static uint32_t n770_ts_shift;              /* the reply, next bit in bit 31 */
static int n770_pen_x, n770_pen_y;          /* screen pixels */
static bool n770_pen_is_down;
static int n770_abs_x, n770_abs_y;

static void n770_ts_send(void *opaque, uint16_t w, int nbits)
{
    int rx = N770_TS_X0 + n770_pen_x * (N770_TS_X1 - N770_TS_X0) / (N770_LCD_W - 1);
    int ry = N770_TS_Y0 + n770_pen_y * (N770_TS_Y1 - N770_TS_Y0) / (N770_LCD_H - 1);
    uint32_t v = 0;

    if (!(w & 0x80)) {
        return;
    }
    switch ((w >> 4) & 7) {
    case 1: v = n770_pen_is_down ? ry : 0xfff; break;
    case 5: v = n770_pen_is_down ? rx : 0xfff; break;
    case 3: v = n770_pen_is_down ? 200 : 0; break;
    case 4: v = n770_pen_is_down ? 200 + 455111 / rx : 0xfff; break;   /* a pressure resistance of about 100 */
    case 0: case 7: v = 0x600; break;                                   /* temperature [inferred] */
    case 2: case 6: v = 0x800; break;                                   /* battery, auxiliary input [inferred] */
    }
    n770_ts_shift = v << (address_space_lduw_le(&address_space_memory, N770_UWIRE_SR1, MEMTXATTRS_UNSPECIFIED,
                                                NULL) & 1 ? 20 : 19);
}

static uint16_t n770_ts_receive(void *opaque, int nbits)
{
    uint16_t v = nbits ? n770_ts_shift >> (32 - nbits) : 0;

    n770_ts_shift <<= nbits;
    return v;
}

static void n770_pen(int x, int y, bool down)
{
    n770_pen_x = MIN(MAX(x, 0), N770_LCD_W - 1);
    n770_pen_y = MIN(MAX(y, 0), N770_LCD_H - 1);
    n770_pen_is_down = down;
    n770_gpio(N770_GPIO_PEN, !down);
}

static void n770_set_touch(Object *obj, const char *value, Error **errp)
{
    int x, y, d;

    if (sscanf(value, "%d,%d,%d", &x, &y, &d) != 3) {
        error_setg(errp, "touch: X,Y,D");
        return;
    }
    n770_pen(x, y, d != 0);
}

static char *n770_get_touch(Object *obj, Error **errp)
{
    return g_strdup_printf("%d,%d,%d", n770_pen_x, n770_pen_y, n770_pen_is_down);
}

/* ---- the keys ------------------------------------------------------------------------------------ */

/* MPUIO matrix, KEY(column, row) in Linux's board file [V vmlinux nokia770_keymap]; the power key is Retu's */
static const struct { unsigned key; int col, row; } N770_KEYS[] = {
    { KEY_UP, 0, 1 }, { KEY_LEFT, 1, 0 }, { KEY_ENTER, 1, 1 }, { KEY_RIGHT, 1, 2 }, { KEY_DOWN, 2, 1 },
    { KEY_ESC, 2, 0 },              /* Cancel / back */
    { KEY_F4, 2, 2 },               /* Menu */
    { KEY_F5, 0, 2 },               /* Home */
    { KEY_F6, 3, 2 },               /* full screen */
    { KEY_F7, 3, 0 },               /* + (zoom in) */
    { KEY_F8, 3, 1 },               /* - (zoom out) */
};

static bool n770_shell_on;

static void n770_input_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    switch (evt->type) {
    case INPUT_EVENT_KIND_ABS:
        if (evt->abs.axis == INPUT_AXIS_X) {
            n770_abs_x = (int64_t)evt->abs.value * N770_LCD_W / (INPUT_EVENT_ABS_MAX + 1);
        } else if (evt->abs.axis == INPUT_AXIS_Y) {
            n770_abs_y = (int64_t)evt->abs.value * N770_LCD_H / (INPUT_EVENT_ABS_MAX + 1);
        }
        if (n770_pen_is_down) {
            n770_pen(n770_abs_x, n770_abs_y, true);
        }
        return;
    case INPUT_EVENT_KIND_BTN:
        if (evt->btn.button == INPUT_BUTTON_LEFT) {
            n770_pen(n770_abs_x, n770_abs_y, evt->btn.down);
        }
        return;
    case INPUT_EVENT_KIND_KEY:
        break;
    default:
        return;
    }
    if (evt->key.key == KEY_F9) {               /* slide the protective shell over the screen and off again */
        if (evt->key.down) {
            n770_shell_on = !n770_shell_on;
            n770_gpio(N770_GPIO_SHELL, !n770_shell_on);
        }
        return;
    }
    if (evt->key.key == KEY_F12) {              /* the power key, as the windows' Power */
        n770_retu_key_event(n770_retu, evt->key.down);
        return;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(N770_KEYS); i++) {
        if (N770_KEYS[i].key == evt->key.key) {
            omap_mpuio_key(n770_mpu->mpuio, N770_KEYS[i].row, N770_KEYS[i].col, evt->key.down);
            return;
        }
    }
}

static const QemuInputHandler n770_input_handler = {
    .name  = "nokia770 keys and pen",
    .mask  = INPUT_EVENT_MASK_KEY | INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = n770_input_event,
};

/* ---- the audio codec ------------------------------------------------------------------------------ */

/* TLV320AIC23 on I2C address 0x1A or 0x1B: takes its register writes, no effect (H-su18-codec) */
static int n770_aic23_send(I2CSlave *i2c, uint8_t data)
{
    return 0;
}

static uint8_t n770_aic23_recv(I2CSlave *i2c)
{
    return 0xff;
}

static void n770_aic23_class_init(ObjectClass *oc, const void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(oc);

    sc->send = n770_aic23_send;
    sc->recv = n770_aic23_recv;
}

static const TypeInfo n770_aic23_type = {
    .name = "nokia770-aic23",
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(I2CSlave),
    .class_init = n770_aic23_class_init,
};

/* ---- the memory card ------------------------------------------------------------------------------ */

extern void (*emmc_csd_hook)(uint8_t *csd, uint64_t size);     /* hw/sd/sd.c, patches/qemu-ngage/0058 */

/*
 * The slot takes an RS-MMC, and the kernel of OS 2005 (2.6.12) knows no other card: it sends CMD1 and never ACMD41, so
 * it saw an SD card as an empty slot [V run]. The card is QEMU's eMMC with the 6630's MMC 3.x CSD, which holds up to
 * 1 GB. A larger image is an SD card, as before; only OS 2006 finds that one.
 */
static void n770_mmc_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu)
{
    DeviceState *mmc = qdev_new(TYPE_OMAP_MMC);
    BlockBackend *blk = NULL;

    sysbus_realize_and_unref(SYS_BUS_DEVICE(mmc), &error_fatal);
    omap_mmc_set_clk(mmc, omap_findclk(mpu, "mmc_ck"));
    memory_region_add_subregion_overlap(sys, 0xfffb7c00, sysbus_mmio_get_region(SYS_BUS_DEVICE(mmc), 0), 10);
    qdev_connect_gpio_out_named(mmc, "dma-tx", 0, mpu->drq[N770_DRQ_MMC2TX]);
    qdev_connect_gpio_out_named(mmc, "dma-rx", 0, mpu->drq[N770_DRQ_MMC2RX]);
    sysbus_connect_irq(SYS_BUS_DEVICE(mmc), 0, qdev_get_gpio_in(mpu->ih[1], N770_IH2_MMC2));
    if (n770_mmc) {
        QDict *opts = qdict_new();
        DeviceState *card;
        Error *err = NULL;

        qdict_put_str(opts, "driver", "raw");
        blk = blk_new_open(n770_mmc, NULL, opts, BDRV_O_RDWR, &err);
        if (!blk) {
            error_report_err(err);
            exit(1);
        }
        if (blk_getlength(blk) <= (int64_t)RM1_MMC_MAX) {
            emmc_csd_hook = rm1_mmc_csd;
            card = qdev_new(TYPE_EMMC);
        } else {
            warn_report("mmc=%s: larger than 1 GB, so an SD card: OS 2005 does not find it", n770_mmc);
            card = qdev_new(TYPE_SD_CARD);
        }
        qdev_prop_set_drive_err(card, "drive", blk, &error_fatal);
        qdev_realize_and_unref(card, qdev_get_child_bus(mmc, "sd-bus"), &error_fatal);
    }
}

/* ---- the board ------------------------------------------------------------------------------------ */

/*
 * Why the chip started, as NoLo reads it [V FUN_10406ff4]: a reset status register at 0xFFFE086C (bit 0: power on,
 * 1 secure watchdog, 2 security violation, 3 32 kHz watchdog), cleared by a write, then ARM_SYSST bit 1 (software
 * reset). On power on Retu's status says what switched it on.
 */
static uint16_t n770_rststat;

static uint64_t n770_rststat_read(void *opaque, hwaddr addr, unsigned size)
{
    return n770_rststat;
}

static void n770_rststat_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    n770_rststat = 0;
}

static const MemoryRegionOps n770_rststat_ops = {
    .read = n770_rststat_read,
    .write = n770_rststat_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void n770_reset(void *opaque)
{
    static bool running;

    n770_rststat = !running;
    if (running) {
        n770_mpu->clkm.cold_start |= 2;
    }
    n770_retu_power_on(n770_retu, !running);
    running = true;
    n770_gpio(N770_GPIO_SHELL, !n770_shell_on);
    n770_nand.mode = RM1_NAND_IDLE;
    memset(n770_nand.reg, 0, sizeof(n770_nand.reg));
    n770_dmamux_reset();
    n770_dsp_reset();
    n770_pen(n770_pen_x, n770_pen_y, false);
    n770_gpio(N770_GPIO_HPHONE, true);          /* no headphones [V nokia770_audio_pwr_up] */
    n770_gpio(N770_GPIO_COVER, false);          /* the card slot's cover is closed [inferred: level] */
    n770_bootrom(n770_rststat);
}

static void n770_board_init(MachineState *machine)
{
    MemoryRegion *sys = get_system_memory();
    struct omap_mpu_state_s *mpu;
    N770CBus *cbus;

    memory_region_add_subregion(sys, OMAP_EMIFF_BASE, machine->ram);
    omap1_uart_omap_mode = 7;
    omap1610_dma_native = true;
    omap1610_os_timer_halfword = true;
    omap1610_i2c_revision = 0x34;
    arm_no_align_fault_mmu_off = true;
    omap_clkm_setarm_idle_once = true;
    n770_mpu = mpu = omap1610_mpu_init(machine->ram, machine->cpu_type);
    rm1_gptimers_init(sys, mpu);
    rm1_gptimer_alias(sys, 7, 0xfffb7400);
    rm1_gptimer_alias(sys, 8, 0xfffbd400);
    rm1_gpio_init(sys, mpu);
    rm1_wdt_init(sys);
    n770_nand_init(sys);
    n770_lcd_init(sys, mpu);
    n770_mmc_init(sys, mpu);
    n770_dsp_select(n770_dsp);
    n770_dsp_init(sys, qdev_get_gpio_in(mpu->ih[0], N770_IH1_MAILBOX), machine->audiodev, false);
    n770_io(sys, &n770_id_ops, (void *)0xfffe2000, "nokia770.id", 0xfffe2000, 8);
    n770_io(sys, &n770_id_ops, (void *)0xfffed400, "nokia770.id", 0xfffed400, 8);
    n770_io(sys, &n770_rststat_ops, NULL, "nokia770.rststat", 0xfffe086c, 4);
    n770_io(sys, &n770_sync32k_ops, NULL, "nokia770.sync32k", 0xfffbc400, 0x20);
    n770_sti_line = g_string_new(NULL);
    n770_io(sys, &n770_sti_ops, NULL, "nokia770.sti", 0xfffea000, 0x800);
    n770_io(sys, &n770_dmamux_ops, NULL, "nokia770.dmamux", 0xfffe10ec, 0x1c);

    cbus = n770_cbus_init(omap_mpuio_in_get(mpu->mpuio)[10]);
    omap_mpuio_out_set(mpu->mpuio, 9, cbus->clk);
    omap_mpuio_out_set(mpu->mpuio, 10, cbus->dat);
    omap_mpuio_out_set(mpu->mpuio, 11, cbus->sel);
    if (n770_flash) {
        n770_retu_rtc_keep(n770_flash);
    }
    n770_retu = n770_retu_init(qemu_allocate_irq(n770_gpio_irq, NULL, N770_GPIO_RETU), false);
    n770_cbus_attach(cbus, n770_retu);
    n770_cbus_attach(cbus, n770_tahvo_init(qemu_allocate_irq(n770_gpio_irq, NULL,
                                                             N770_GPIO_TAHVO)));
    omap_uwire_attach(mpu->microwire, 0, n770_ts_send, n770_ts_receive, NULL);
    omap_uwire_attach(mpu->microwire, 3, n770_panel_send, n770_panel_receive, NULL);

    /* registers of the 16xx's pin configuration and memory interface that QEMU's 1510 model has not: plain storage */
    n770_unknown(sys, 0xfffe1064, 0x0c, "n770.pincfg", 15);
    n770_unknown(sys, 0xfffe1074, 0x0c, "n770.pincfg", 15);
    n770_unknown(sys, 0xfffe1084, 0x17c, "n770.pincfg", 15);
    n770_unknown(sys, 0xfffecc40, 0xc0, "n770.tc", 15);
    i2c_slave_create_simple(omap_i2c_bus(mpu->i2c[0]), "nokia770-aic23", 0x1a);

    n770_unknown(sys, OMAP_CS0_BASE, 0x10000000, "n770.emifs", -10);
    n770_unknown(sys, 0xe1000000, 0x00100000, "n770.dsp", -10);
    n770_unknown(sys, 0xfff00000, 0x00100000, "n770.io", -20);
    qemu_register_reset(n770_reset, NULL);
    qemu_input_handler_activate(qemu_input_handler_register(NULL, &n770_input_handler));
    object_property_add_str(OBJECT(machine), "touch", n770_get_touch, n770_set_touch);
}

#define N770_PATH_PROPERTY(name)                                                  \
    static char *n770_get_##name(Object *obj, Error **errp)                       \
    {                                                                             \
        return g_strdup(n770_##name);                                             \
    }                                                                             \
    static void n770_set_##name(Object *obj, const char *v, Error **errp)         \
    {                                                                             \
        g_free(n770_##name);                                                      \
        n770_##name = *v ? g_strdup(v) : NULL;                                    \
    }

N770_PATH_PROPERTY(nand_img)
N770_PATH_PROPERTY(flash)
N770_PATH_PROPERTY(mmc)
N770_PATH_PROPERTY(dsp)

static void n770_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Nokia 770 Internet Tablet (SU-18, OMAP1710, Maemo Linux)";
    mc->init = n770_board_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926");
    mc->default_ram_size = N770_SDRAM_SIZE;
    mc->default_ram_id = "nokia770.sdram";
    machine_add_audiodev_property(mc);
    object_class_property_add_str(oc, "nand", n770_get_nand_img, n770_set_nand_img);
    object_class_property_set_description(oc, "nand", "the pristine NAND image (eka1/tools/n770_flash.py)");
    object_class_property_add_str(oc, "flash", n770_get_flash, n770_set_flash);
    object_class_property_set_description(oc, "flash", "the device's own NAND (kept), made from nand= when missing");
    object_class_property_add_str(oc, "mmc", n770_get_mmc, n770_set_mmc);
    object_class_property_add_str(oc, "dsp", n770_get_dsp, n770_set_dsp);
    object_class_property_set_description(oc, "dsp", "c55x (default): the DSP program runs on the C55x core; "
                                          "stub: the DSP Gateway stand-in");
    object_class_property_set_description(oc, "mmc", "the memory card image");
}

static const TypeInfo n770_type = {
    .name = MACHINE_TYPE_NAME("nokia770"),
    .parent = TYPE_MACHINE,
    .class_init = n770_class_init,
    .interfaces = arm_machine_interfaces,
};

static void n770_machine_init(void)
{
    type_register_static(&n770_aic23_type);
    type_register_static(&n770_type);
}

type_init(n770_machine_init)

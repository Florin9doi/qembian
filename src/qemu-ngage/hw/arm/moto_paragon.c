/*
 * Motorola A920 / A925 and A1000 ("Paragon": UIQ 2, Symbian 7.0 / EKA1, TI OMAP1510) board:
 * -M motoa925 (A920 and A925: one firmware, one hardware) and -M motoa1000.
 * docs/devices/moto-a925/bring-up.md has the evidence for every value here.
 *
 * The SoC is QEMU's OMAP1510 model (omap1.c, omap310_mpu_init: the kernel's interrupt names are the 1510's [V]).
 * The phone around it:
 *   0x00000000  CS0: NOR flash. A925: 16 MB: boot loader, C: and ROLF; A1000: 32 MB: boot loader, the EKA1 core
 *   0x04000000  CS1: NOR flash. A925: 32 MB: the core at 0x04020000; A1000: C: and ROLF
 *               [V bootstrap memory tables, A925 0x50020650 / 0x500206d8, A1000 0x500206a4]
 *               The flash is the phone's own file (flash=FILE, made from ppm=DIR/flash.img on first use).
 *               H-par-ipl-skip: the boot loader is not run, the CPU starts at the core.
 *   0x10000000  SDRAM, 32 MB [V bootstrap table]
 *   CS2, CS3    catch-all: every unmodelled access logged ("paragon:"), reads return the last write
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
#include "qom/object.h"
#include "system/rtc.h"
#include "moto_paragon_pcap.h"
#include "moto_paragon_bp.h"
#include "ui/input.h"
#include "standard-headers/linux/input-event-codes.h"

#define PAR_SDRAM_SIZE   (32 * MiB)
#define PAR_CS_SIZE      (32 * MiB)
#define PAR_FLASH_SIZE   (2 * PAR_CS_SIZE)      /* flash.img: CS0's 32 MB, then CS1's (moto_shx.py) */
#define PAR_FLASH_SECTOR (128 * KiB)            /* the file system's block headers are 0x20000 apart [V flash.img] */
#define PAR_FLASH_PARTITION (2 * MiB)           /* read-while-write partitions [I: Intel L18/L30] */

extern bool arm_no_align_fault_mmu_off;      /* patch 0042 (target/arm/tcg/hflags.c) */

/* A key of the MPUIO matrix. nav: a joystick direction, whose centre contact closes with it (the A1000) */
typedef struct {
    unsigned key;               /* host key (Linux code) */
    int8_t row, col;
    bool nav;
} ParKey;

/* What differs between the phones */
typedef struct {
    const char *name, *desc;
    uint32_t core;              /* physical address of the EKA1 core (the bootstrap's own entry) */
    uint32_t cs0_size;          /* the NOR chip at CS0; CS1's is 32 MB [V bootstrap tables] */
    uint32_t spi;               /* the McBSP wired to the PCAP */
    uint32_t hwcfg;             /* CS0 offset of the factory hardware record (0: none), H-par-hwcfg */
    int64_t cal[6];             /* the ROM's default pen calibration, H-par-touch */
    const ParKey *keys;         /* ends with key 0 */
    bool slide;                 /* the slide switch (key lock) exists */
    bool end_is_power;          /* no End key in the matrix: ekeyp sends it for a short press of the power key */
} ParModel;

/*
 * The keypad: ekeyp.dll scans the MPUIO matrix, one column low at a time, 5 rows. Scan code = table [row][column]:
 * A925 0x516bdfe4 (7 columns), A1000 0x51b46ac4 for board revision 0x12 (6 columns; revisions 0x10 / 0x11 have
 * other tables, H-par-hwcfg) [V]. 0x78 = no key. A8..AC = EKeyDevice4..8, UIQ's four-way up / down / left / right
 * and confirm, A2 / A3 the volume keys, C4 Send, C5 End. EikSrvUi.dll handles the others; the names are the
 * user manuals'. One code is not one key: AF is the A925's Voice key and the A1000's camera key [V 0x509d04c0].
 */
static const ParKey PAR_A925_KEYS[] = {
    { KEY_UP, 0, 0 }, { KEY_DOWN, 0, 1 }, { KEY_LEFT, 1, 0 }, { KEY_RIGHT, 1, 1 },         /* A8 A9 AA AB */
    { KEY_ENTER, 1, 5 },                                                /* AC (also at row 2, column 6) */
    { KEY_F1, 2, 2 }, { KEY_F2, 3, 3 },                                 /* C0, C1: Game A, Game B */
    { KEY_F3, 4, 4 },                                                   /* C4: Send */
    { KEY_F5, 0, 3 }, { KEY_F6, 1, 4 },                                 /* AE, AF: Speakerphone, Voice */
    { KEY_F7, 0, 5 }, { KEY_F8, 2, 5 },                                 /* B4, B5: Triangle ("3"), Shortcut */
    { KEY_PAGEUP, 1, 2 }, { KEY_PAGEDOWN, 3, 2 },                       /* A2, A3: volume */
    { 0 }
};
/*
 * The A1000's joystick: ekeyp passes a direction on only while the centre contact (AC, row 4) is closed too, and
 * takes the centre alone for 20 ms as Select [V 0x51b445d8, states 1..7]: pushing it sideways closes both.
 */
#define PAR_NAV_ROW 4
#define PAR_NAV_COL 0
static const ParKey PAR_A1000_KEYS[] = {
    { KEY_UP, 1, 0, true }, { KEY_DOWN, 0, 0, true }, { KEY_LEFT, 3, 0, true }, { KEY_RIGHT, 2, 0, true },
    { KEY_ENTER, PAR_NAV_ROW, PAR_NAV_COL },                            /* AC */
    { KEY_F1, 0, 5 }, { KEY_F2, 2, 4 },                                 /* C0, C1: Game A, Game B */
    { KEY_F3, 1, 1 }, { KEY_F4, 0, 1 },                                 /* C4, C5: Send, End */
    { KEY_F5, 0, 3 }, { KEY_F6, 1, 3 }, { KEY_F7, 2, 2 },               /* AE, AF, B4: Speakerphone, Camera, Triangle */
    { KEY_PAGEUP, 1, 5 }, { KEY_PAGEDOWN, 3, 4 },                       /* A2, A3: volume */
    { 0 }
};

static const ParModel PAR_A925 = {
    .name = "motoa925", .desc = "Motorola A920 / A925 (OMAP1510, UIQ 2.0, Symbian 7.0 EKA1)",
    .core = 0x04020000, .cs0_size = 16 * MiB, .spi = 0xfffb7000,      /* McBSP3 [V tmpcap 0x500a722c, run] */
    .cal = { -21333, 0, 0, -25420, 0x00ff32e1, 0x0155b8a1 },        /* [V run: the super page's words] */
    .keys = PAR_A925_KEYS, .end_is_power = true,
};
static const ParModel PAR_A1000 = {
    .name = "motoa1000", .desc = "Motorola A1000 (OMAP1510, UIQ 2.1, Symbian 7.0 EKA1)",
    .core = 0x00020000, .cs0_size = 32 * MiB, .spi = 0xfffb1800,      /* McBSP1 [V tmpcap 0x500a9174, run] */
    .hwcfg = 0x1fff0,
    .cal = { -18131, -76, 17, -24792, 0x00f66f81, 0x015ecb87 },     /* [V run: the super page's words] */
    .keys = PAR_A1000_KEYS, .slide = true,
};

static const ParModel *par;         /* the machine's model */
static char *par_images;            /* -M ...,ppm=DIR: flash.img (eka1/tools/moto_shx.py) */
static char *par_flash;             /* -M ...,flash=FILE: the phone's own flash */
static struct omap_mpu_state_s *par_mpu;

/* ---- catch-all for unmodelled regions (as nokia6708.c's) ---------------------------------- */

typedef struct {
    MemoryRegion mr;
    hwaddr base;
    GHashTable *mem;
    GHashTable *seen;
} ParUnknown;

static uint32_t paragon_pc(void)
{
    return current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0;
}

static void paragon_unknown_log(ParUnknown *u, hwaddr addr, bool wr, uint64_t val, unsigned size)
{
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    guint n = GPOINTER_TO_UINT(g_hash_table_lookup(u->seen, k));

    if (n < 16) {
        g_hash_table_insert(u->seen, k, GUINT_TO_POINTER(n + 1));
        qemu_log_mask(LOG_UNIMP, "paragon: %s %08" HWADDR_PRIx " %u %08" PRIx64 " pc=%08x%s\n",
                      wr ? "W" : "R", u->base + addr, size, val, paragon_pc(),
                      n + 1 == 16 ? " (further accesses not logged)" : "");
    }
}

static uint64_t paragon_unknown_read(void *opaque, hwaddr addr, unsigned size)
{
    ParUnknown *u = opaque;
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, GUINT_TO_POINTER((guint)(addr & ~3u))));
    uint64_t v = (w >> ((addr & 3) * 8)) & (size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1);

    paragon_unknown_log(u, addr, false, v, size);
    return v;
}

static void paragon_unknown_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    ParUnknown *u = opaque;
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, k));
    unsigned sh = (addr & 3) * 8;
    uint32_t mask = size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1) << sh;

    w = (w & ~mask) | (((uint32_t)val << sh) & mask);
    g_hash_table_insert(u->mem, k, GUINT_TO_POINTER(w));
    paragon_unknown_log(u, addr, true, val, size);
}

static const MemoryRegionOps paragon_unknown_ops = {
    .read = paragon_unknown_read,
    .write = paragon_unknown_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void paragon_unknown(MemoryRegion *sys, hwaddr base, uint64_t size, const char *name, int prio)
{
    ParUnknown *u = g_new0(ParUnknown, 1);

    u->base = base;
    u->mem = g_hash_table_new(g_direct_hash, g_direct_equal);
    u->seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    memory_region_init_io(&u->mr, NULL, &paragon_unknown_ops, u, name, size);
    memory_region_add_subregion_overlap(sys, base, &u->mr, prio);
}

/* ---- the NOR flash -------------------------------------------------------------------------- */

static const char *par_pristine(void)
{
    static char *path;

    if (!path) {
        if (!par_images) {
            error_report("%s: give the images with -M %s,ppm=DIR (flash.img)[,flash=FILE]", par->name, par->name);
            exit(1);
        }
        path = g_build_filename(par_images, "flash.img", NULL);
    }
    return path;
}

/* flash=FILE is the phone: made from ppm=DIR/flash.img when missing, then opened read-write (C: stays) */
static BlockBackend *par_flash_blk(int cs, uint32_t size)
{
    QDict *opts;
    BlockBackend *blk;
    Error *err = NULL;

    if (!par_flash) {
        return NULL;
    }
    if (!g_file_test(par_flash, G_FILE_TEST_EXISTS)) {
        g_autofree gchar *buf = NULL;
        gsize len;

        if (!g_file_get_contents(par_pristine(), &buf, &len, NULL) || len != PAR_FLASH_SIZE ||
            !g_file_set_contents(par_flash, buf, len, NULL)) {
            error_report("%s: cannot make %s from %s", par->name, par_flash, par_pristine());
            exit(1);
        }
    }
    opts = qdict_new();
    qdict_put_str(opts, "driver", "raw");
    qdict_put_int(opts, "offset", (int64_t)cs * PAR_CS_SIZE);
    qdict_put_int(opts, "size", size);
    qdict_put_str(opts, "file.driver", "file");
    qdict_put_str(opts, "file.filename", par_flash);
    qdict_put_str(opts, "file.locking", cs ? "off" : "auto");   /* the first chip's lock guards the whole file */
    blk = blk_new_open(NULL, NULL, opts, BDRV_O_RDWR, &err);
    if (!blk) {
        error_report_err(err);
        exit(1);
    }
    return blk;
}

/*
 * One CFI chip per chip select: lffsdrv.pdd reads the chip's size, erase blocks and write buffer from its CFI table
 * [V A1000 0x51b427a0, 0x51b42874], and takes the chip that does not hold the running ROM [V 0x51b42690].
 */
/*
 * H-par-hwcfg: the A1000's bootstrap copies a 16-byte factory record from the end of the boot loader's block (CS0
 * 0x1FFF0, else 0x1DFF0 when bytes 14/15 read 0xFF) into the super page [V 0x50023558]; ECust.dll hands it on
 * (mpwrmgtdrv control 0, type 2), byte 15 being the board revision [V maccserver 0x50e15138, maccadi 0x50e10f00].
 * The flash files carry no boot loader block, so it reads 0xFF: maccserver (unsigned: 0xFF is not < 0x12) creates no
 * car-kit object while maccadi (signed: -1 < 0x12) calls it, a NULL dereference that faults the kernel [V run, 43 s].
 * The bootstrap knows revisions 0x10, 0x11 and 0x12 (0x10 with byte 14 = 0x50 counted as 0x12) [V 0x50023478]:
 * 0x12, the newest, for a production phone [inferred]; the other bytes are left 0xFF [doubt: their meaning].
 */
#define PAR_HWREV       0x12
#define PAR_HWREV_TAG   0x50

static void par_hwcfg(uint8_t *cs0)
{
    uint8_t *r = cs0 + par->hwcfg;

    if (par->hwcfg && r[14] == 0xff && r[15] == 0xff) {
        r[14] = PAR_HWREV_TAG;
        r[15] = PAR_HWREV;
    }
}

static void par_flash_init(int cs, uint32_t size)
{
    BlockBackend *blk = par_flash_blk(cs, size);
    DeviceState *fl = qdev_new(TYPE_PFLASH_CFI01);
    MemoryRegion *mr = g_new(MemoryRegion, 1);
    MemoryRegion *mem;

    if (blk) {
        qdev_prop_set_drive(fl, "drive", blk);
    }
    qdev_prop_set_uint32(fl, "num-blocks", size / PAR_FLASH_SECTOR);
    qdev_prop_set_uint64(fl, "sector-length", PAR_FLASH_SECTOR);
    qdev_prop_set_uint32(fl, "partition-size", PAR_FLASH_PARTITION);
    qdev_prop_set_uint8(fl, "write-buffer-log2", 6);
    qdev_prop_set_bit(fl, "nor-program", true);
    qdev_prop_set_bit(fl, "byte-lane-reads", true);
    qdev_prop_set_bit(fl, "status-keeps-ready", true);      /* flashread.ldd polls SR.7 after Clear Status [V run] */
    qdev_prop_set_uint8(fl, "width", 2);
    qdev_prop_set_uint8(fl, "device-width", 2);
    qdev_prop_set_uint16(fl, "id0", 0x0089);
    qdev_prop_set_uint16(fl, "id1", size > 16 * MiB ? 0x880d : 0x880c);
    qdev_prop_set_string(fl, "name", cs ? "paragon.flash1" : "paragon.flash0");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(fl), &error_fatal);
    mem = pflash_cfi01_get_memory(PFLASH_CFI01(fl));
    memory_region_init_alias(mr, NULL, cs ? "paragon.cs1" : "paragon.cs0", mem, 0, size);
    memory_region_add_subregion_overlap(get_system_memory(), cs ? OMAP_CS1_BASE : OMAP_CS0_BASE, mr, 0);
    if (!blk) {
        g_autofree gchar *buf = NULL;
        gsize len;

        if (!g_file_get_contents(par_pristine(), &buf, &len, NULL) || len != PAR_FLASH_SIZE) {
            error_report("%s: cannot read %s", par->name, par_pristine());
            exit(1);
        }
        memcpy(memory_region_get_ram_ptr(mem), buf + (size_t)cs * PAR_CS_SIZE, size);
    }
    if (cs == 0) {
        par_hwcfg(memory_region_get_ram_ptr(mem));      /* in memory only: the phone's flash file keeps its blank */
    }
}

/* ---- the PCAP and its SPI port ------------------------------------------------------ */

/*
 * tmpcap.dll runs a McBSP (par->spi, through its DSP-side address 0xE101xxxx) in clock-stop (SPI) mode with 32-bit words: DXR2 = the high half, DXR1 = the
 * low half and the start of the transfer; it polls XRDY and RRDY, then reads DRR2 / DRR1 [V A1000 0x500a910c..94a8].
 * QEMU's McBSP has no SPI slave with an answer (patch 0014 returns 0), so the board has its own port (H-par-spi).
 * The PCAP's interrupt is ARMIO (MPUIO) input 3, high = active [V "Armio_Bit3", 0x500a8f8c].
 */
#define PAR_ADC_US 200

/* ARMIO (MPUIO) inputs */
#define PAR_IN_PCAP     3
#define PAR_IN_IDLE     0xc3    /* 0, 1, 6, 7: accessory detection, high = nothing there [V maccadi.dll A1000 0x50e0e59c for
                                 * 1 and 7; I for 0 and 6] */
#define PAR_IN_BP_READY 4       /* the baseband runs [V mpwrmgtdrv.ldd request 0, value 1: A1000 0x51b3eac8] */

static struct {
    uint16_t reg[0x20];
    uint32_t rx;
    bool rrdy;
} par_spi;
static Pcap par_pcap;
static QEMUTimer *par_adc_timer;
static unsigned par_spi_logged;

static void par_pcap_sync(void)
{
    qemu_set_irq(omap_mpuio_in_get(par_mpu->mpuio)[PAR_IN_PCAP], pcap_irq(&par_pcap));
    if (par_pcap.converting && !timer_pending(par_adc_timer)) {
        timer_mod(par_adc_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + PAR_ADC_US);
    }
}

static void par_adc_done(void *opaque)
{
    pcap_convert(&par_pcap);
    par_pcap_sync();
}

static uint64_t par_spi_read(void *opaque, hwaddr addr, unsigned size)
{
    switch (addr & 0x7ff) {
    case 0x00:                                          /* DRR2 */
        return par_spi.rx >> 16;
    case 0x02:                                          /* DRR1 */
        par_spi.rrdy = false;
        return par_spi.rx & 0xffff;
    case 0x08:                                          /* SPCR2: XRDY while the transmitter runs, XEMPTY low */
        return (par_spi.reg[4] & ~6) | (par_spi.reg[4] & 1 ? 2 : 0);
    case 0x0a:                                          /* SPCR1: RRDY */
        return (par_spi.reg[5] & ~6) | (par_spi.rrdy ? 2 : 0);
    default:
        return addr < 0x40 ? par_spi.reg[addr >> 1] : 0;
    }
}

static void par_spi_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    if (addr >= 0x40) {
        return;
    }
    par_spi.reg[addr >> 1] = val;
    if (addr == 0x06) {                                 /* DXR1: the word goes out */
        uint32_t w = (uint32_t)par_spi.reg[2] << 16 | (val & 0xffff);
        struct tm tm;

        qemu_get_timedate(&tm, 0);
        par_spi.rx = pcap_frame(&par_pcap, w, timegm(&tm));
        par_spi.rrdy = true;
        if (par_spi_logged < 600) {
            par_spi_logged++;
            qemu_log_mask(LOG_UNIMP, "paragon-pcap: %s %02x %07x\n", w >> 31 ? "W" : "R", w >> 26 & 0x1f,
                          w >> 31 ? w & 0x1ffffff : par_spi.rx);
        }
        par_pcap_sync();
    }
}

static const MemoryRegionOps par_spi_ops = {
    .read = par_spi_read,
    .write = par_spi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 2, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

/* ---- the board ------------------------------------------------------------------------------ */

/*
 * H-par-ipl-skip: the CPU starts at the core. Not a stub over the boot loader: CS0 is a flash chip with commands at
 * offset 0 (the A925's file system polls its status there).
 * H-par-ipl-state: what the skipped boot loader leaves: DPLL1 locked (as the 6708's)
 */
/*
 * H-par-touch: the pen. A click becomes raw PCAP X / Y values through the inverse of Exyin's calibration,
 * screen = (c0 * x + c2 * y + c4) >> 16, (c1 * x + c3 * y + c5) >> 16 [V A1000 Exyin 0x51b47740; the words at
 * super page +0x194..0x1a8 read in a run on each phone; the A925's Exyin is assumed to use the same formula
 * [inferred]]. The values are the ROM's defaults before any calibration [inferred: a fresh phone, first boot]. A
 * calibration done in the phone's own screen stays consistent, since it is measured over the same raw values.
 */
#define PAR_LCD_W 208
#define PAR_LCD_H 320
static int par_abs_x, par_abs_y;
static bool par_pen;

static uint16_t par_raw_clamp(double v)
{
    return v < 0 ? 0 : v > 1023 ? 1023 : (uint16_t)(v + 0.5);
}

static void par_pen_update(void)
{
    double sx = (double)par_abs_x * PAR_LCD_W / (INPUT_EVENT_ABS_MAX + 1) * 65536 - par->cal[4];
    double sy = (double)par_abs_y * PAR_LCD_H / (INPUT_EVENT_ABS_MAX + 1) * 65536 - par->cal[5];
    double det = (double)par->cal[0] * par->cal[3] - (double)par->cal[2] * par->cal[1];

    pcap_pen(&par_pcap, par_pen, par_raw_clamp((sx * par->cal[3] - sy * par->cal[2]) / det),
             par_raw_clamp((sy * par->cal[0] - sx * par->cal[1]) / det));
    par_pcap_sync();
}

/*
 * The slide switch (key lock): ARMIO input 0, low = on [V A1000 ekeyp.dll 0x51b44cf4 for board revision 0x12, 0x51b45188;
 * key 0xb0 down / up]. Once UIQ has locked the screen ("Release slide switch to unlock the handset") only sliding
 * it on and off unlocks. Host key F9: on while held, at least PAR_SLIDE_MS (ekeyp debounces 400 ms).
 * GPIO 2, the slide switch of older board revisions, has the same level: Dhal.ldd reads it for HAL attribute 0x5f
 * (low = 1 = on) on every revision [V 0x51b3654c], and EikSrvUi.dll locks the phone at start when it is on
 * [V 0x509cdf80, run]. Both lines on one switch: [inferred].
 * The A925 has none: its ekeyp.dll reads only the matrix and the power key [V]; it locks with Shortcut, Game B.
 */
#define PAR_IN_SLIDE 0
#define PAR_GPIO_SLIDE 2
#define PAR_SLIDE_MS 700
static QEMUTimer *par_slide_timer;
static int64_t par_slide_ms;
static bool par_slide_on;

static void par_slide_line(bool on)
{
    qemu_set_irq(omap_mpuio_in_get(par_mpu->mpuio)[PAR_IN_SLIDE], !on);
    qemu_set_irq(qdev_get_gpio_in(par_mpu->gpio, PAR_GPIO_SLIDE), !on);
}

static void par_slide_off(void *opaque)
{
    par_slide_line(false);
}

static void par_slide(bool on)
{
    if (on == par_slide_on) {
        return;                                 /* the host's key repeat */
    }
    par_slide_on = on;
    if (on) {
        par_slide_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
        timer_del(par_slide_timer);
        par_slide_line(true);
    } else {
        timer_mod(par_slide_timer, MAX(par_slide_ms + PAR_SLIDE_MS, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL)));
    }
}

/* held keys, by index in par->keys: the host repeats a held key, and two directions share the centre contact */
static uint32_t par_keys_held;

static bool par_nav_held(void)
{
    for (unsigned i = 0; par->keys[i].key; i++) {
        if (par_keys_held >> i & 1 && (par->keys[i].nav || par->keys[i].key == KEY_ENTER)) {
            return true;
        }
    }
    return false;
}

/* the A1000's joystick: Select is the contact that every direction closes too */
static bool par_nav_shared(void)
{
    return par->keys[0].nav;
}

static void par_key_event(unsigned key, bool down)
{
    if (key == KEY_F9 && par->slide) {
        par_slide(down);
        return;
    }
    if (key == KEY_F12 || (key == KEY_F4 && par->end_is_power)) {
        pcap_key(&par_pcap, down);
        par_pcap_sync();
        return;
    }
    for (unsigned i = 0; par->keys[i].key; i++) {
        const ParKey *k = &par->keys[i];

        if (k->key != key) {
            continue;
        }
        if ((par_keys_held >> i & 1) == down) {
            return;
        }
        par_keys_held ^= 1u << i;
        if (par_nav_shared() && (k->nav || key == KEY_ENTER)) {
            omap_mpuio_key(par_mpu->mpuio, PAR_NAV_ROW, PAR_NAV_COL, par_nav_held());
            if (key == KEY_ENTER) {
                return;
            }
        }
        omap_mpuio_key(par_mpu->mpuio, k->row, k->col, down);
        return;
    }
}

static void par_input_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    if (evt->type == INPUT_EVENT_KIND_KEY) {
        par_key_event(evt->key.key, evt->key.down);
        return;
    }
    if (evt->type == INPUT_EVENT_KIND_ABS) {
        if (evt->abs.axis == INPUT_AXIS_X) {
            par_abs_x = evt->abs.value;
        } else if (evt->abs.axis == INPUT_AXIS_Y) {
            par_abs_y = evt->abs.value;
        }
        if (par_pen) {
            par_pen_update();
        }
    } else if (evt->type == INPUT_EVENT_KIND_BTN && evt->btn.button == INPUT_BUTTON_LEFT) {
        par_pen = evt->btn.down;
        par_pen_update();
    }
}

static const QemuInputHandler par_input_handler = {
    .name  = "paragon pen",
    .mask  = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS | INPUT_EVENT_MASK_KEY,
    .event = par_input_event,
};

/*
 * H-par-display: GPIO 8 high: the display may be on. videodriver.dll's GPIO handler switches the display on when it reads GPIO 8
 * high, and only then [V A1000 0x51b36d14, its init at 0x51b37b14 returns while the state is off]; nothing else
 * calls it [V run: 60 s, UI running, LCD controller off]. What the line is on the board: [doubt] (a sensor or the
 * side switch); the A925's driver switches the display on by itself.
 */
#define PAR_GPIO_DISPLAY 8
#define PAR_GPIO_MASK    0xfffce010     /* OMAP1510 GPIO interrupt mask, 1 = masked */
#define PAR_GPIO_POLL_US 100000

/*
 * The level is given as a rising edge once the driver has unmasked the line: the handler runs only on the
 * interrupt (GPIO 8 is set up as a rising-edge input [V run: control 0xffff, mask 0xfeff]), and the GPIO block's own
 * reset, which runs after the board's, clears the inputs.
 */
static QEMUTimer *par_gpio_timer;

static void par_gpio_poll(void *opaque)
{
    uint32_t mask = address_space_lduw_le(&address_space_memory, PAR_GPIO_MASK, MEMTXATTRS_UNSPECIFIED, NULL);

    if (par->slide && !par_slide_on && !timer_pending(par_slide_timer)) {
        par_slide_line(false);                  /* GPIO 2 too, after the block's reset */
    }

    if (mask & 1 << PAR_GPIO_DISPLAY) {
        timer_mod(par_gpio_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + PAR_GPIO_POLL_US);
        return;
    }
    qemu_log("paragon: GPIO %d unmasked, raised\n", PAR_GPIO_DISPLAY);
    qemu_set_irq(qdev_get_gpio_in(par_mpu->gpio, PAR_GPIO_DISPLAY), 1);
}

static void par_reset(void *opaque)
{
    cpu_reset(CPU(par_mpu->cpu));
    cpu_set_pc(CPU(par_mpu->cpu), par->core);
    address_space_stw_le(&address_space_memory, 0xfffecf00, 0x2a30, MEMTXATTRS_UNSPECIFIED, NULL);
    timer_del(par_adc_timer);
    timer_del(par_slide_timer);
    par_slide_on = false;
    par_keys_held = 0;
    memset(&par_spi, 0, sizeof(par_spi));
    pcap_reset(&par_pcap);
    paragon_usb_reset();
    paragon_dsp_reset();
    par_pcap_sync();
    for (unsigned i = 0; i < 16; i++) {
        if (i != PAR_IN_PCAP) {
            qemu_set_irq(omap_mpuio_in_get(par_mpu->mpuio)[i], (PAR_IN_IDLE | 1 << PAR_IN_BP_READY) >> i & 1);
        }
    }
    timer_mod(par_gpio_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + PAR_GPIO_POLL_US);
}

/* ARM_RSTCT1 bit 1 (DSP_RST): the DSP runs [V ehwaomap.PDD 0x50effd70, its last step before the sync wait] */
static bool par_dsp_running(void)
{
    return par_mpu->clkm.arm_rstct1 & 2;
}

static void par_board_init(MachineState *machine)
{
    MemoryRegion *sys = get_system_memory();
    struct omap_mpu_state_s *mpu;

    par = !strcmp(MACHINE_GET_CLASS(machine)->name, PAR_A1000.name) ? &PAR_A1000 : &PAR_A925;
    memory_region_add_subregion(sys, OMAP_EMIFF_BASE, machine->ram);
    omap1_uart_omap_mode = 7;
    arm_no_align_fault_mmu_off = true;
    omap_clkm_setarm_idle_once = true;     /* as the 6708: patch 0047 */
    omap_lcdc_panel_memory = true;
    mpu = omap310_mpu_init(machine->ram, machine->cpu_type);
    par_mpu = mpu;
    par_flash_init(0, par->cs0_size);
    par_flash_init(1, PAR_CS_SIZE);
    {
        MemoryRegion *spi = g_new(MemoryRegion, 1);

        memory_region_init_io(spi, NULL, &par_spi_ops, NULL, "paragon.pcap-spi", 0x800);
        memory_region_add_subregion_overlap(sys, par->spi, spi, 1);
        par_adc_timer = timer_new_us(QEMU_CLOCK_VIRTUAL, par_adc_done, NULL);
    }
    par_slide_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, par_slide_off, NULL);
    par_gpio_timer = timer_new_us(QEMU_CLOCK_VIRTUAL, par_gpio_poll, NULL);
    qemu_input_handler_activate(qemu_input_handler_register(NULL, &par_input_handler));

    paragon_usb_init(sys, qdev_get_gpio_in(mpu->ih[1], 6));     /* "Lv2_USB_HCC1" [V USBLinkHostController.ldd] */

    paragon_dsp_init(sys, qdev_get_gpio_in(mpu->ih[0], 10), par_dsp_running);    /* "Lv1_DSPMailBox1" [V PDD] */

    paragon_unknown(sys, OMAP_CS2_BASE, 0x04000000, "paragon.cs2", -10);
    paragon_unknown(sys, OMAP_CS3_BASE, 0x04000000, "paragon.cs3", -10);
    paragon_unknown(sys, 0xe1000000, 0x00100000, "paragon.dsp", -10);
    paragon_unknown(sys, 0xfff00000, 0x00100000, "paragon.io", -20);
    qemu_register_reset(par_reset, NULL);
}

static char *par_get_images(Object *obj, Error **errp)
{
    return g_strdup(par_images);
}

static void par_set_images(Object *obj, const char *v, Error **errp)
{
    g_free(par_images);
    par_images = g_strdup(v);
}

static char *par_get_flash(Object *obj, Error **errp)
{
    return g_strdup(par_flash);
}

static void par_set_flash(Object *obj, const char *v, Error **errp)
{
    g_free(par_flash);
    par_flash = g_strdup(v);
}

static void par_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    const ParModel *m = data;

    mc->desc = m->desc;
    mc->init = par_board_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("ti925t");
    mc->default_ram_size = PAR_SDRAM_SIZE;
    mc->default_ram_id = "paragon.sdram";
    object_class_property_add_str(oc, "ppm", par_get_images, par_set_images);
    object_class_property_set_description(oc, "ppm", "directory with flash.img (eka1/tools/moto_shx.py)");
    object_class_property_add_str(oc, "flash", par_get_flash, par_set_flash);
    object_class_property_set_description(oc, "flash", "the phone's flash (C: kept), made from ppm=DIR/flash.img");
}

static const TypeInfo par_types[] = {
    {
        .name = MACHINE_TYPE_NAME("motoa925"),
        .parent = TYPE_MACHINE,
        .class_init = par_class_init,
        .class_data = &PAR_A925,
        .interfaces = arm_machine_interfaces,
    }, {
        .name = MACHINE_TYPE_NAME("motoa1000"),
        .parent = TYPE_MACHINE,
        .class_init = par_class_init,
        .class_data = &PAR_A1000,
        .interfaces = arm_machine_interfaces,
    },
};

DEFINE_TYPES(par_types)

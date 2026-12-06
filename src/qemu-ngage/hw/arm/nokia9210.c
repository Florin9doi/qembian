/*
 * Nokia 9210 Communicator (RAE-3, Series 80 1st edition, Symbian 6.0 / EKA1) bring-up board: -M nokia9210.
 * docs/devices/nokia-9210-rae3/bring-up.md has the evidence for every value here ([V] read in the
 * phone's code or seen in a run, [I] inferred).
 *
 * The SoC has no public datasheet: the board is modelled from the phone's own code, as the P910i's was.
 *   CPU         TI925T: the bootstrap's CPU table accepts Main ID 0x54009250 & 0xFF00FFF0 [V 0x50000A50]
 *   0x00000000  flash bank 0: Intel ID 0x0089 / 0x8864, ROM offsets 0..8 MB [V bootstrap 0x50000B30]
 *   0x01000000  flash bank 1: the rest of the ROM (bank table {0, 0x01000000, 0x02000000} [V 0x50000DD0])
 *   0x03000000  SDRAM, 16 MB (stack at 0x03FFFFF0, size probe at 0x03800000; RAM test 0x03000000..0x037FFFFF [V])
 *   0x04000000  memory controller (EMIF-like; written by the bootstrap's CPU init 0x50000AB8)
 *   0x05000000  peripherals (kernel window VA 0x58000000, 256 KB [V 0x50000E10]), on-chip SRAM at
 *               0x05011000 (the DSP's API RAM; the bootstrap runs its flash-ID routine there [V])
 *   everything else: a catch-all that logs ("nokia9210: R/W addr size value pc"), keeps written values and
 *   ORs in the "ready" bits of nokia9210_ready[].
 * Options: -M nokia9210,ppm=DIR[,flash=FILE][,mmc=CARD][,irda=udp:HOST:PORT@[LHOST]:LPORT]  DIR = eka1/rae3/core (ROM.bin:
 *          eka1/tools/rae3_extract.py: the ROM + its PPM; DataFlash.bin: the factory C:, rae3_extract.py --lang),
 *          FILE = the DataFlash (C:, 4 MB), created from DataFlash.bin (else blank) and kept; irda = the IR
 *          link's UDP socket (without it, IrDA is on QEMU's 2nd serial port); CARD = a memory card image
 *          (nokia9210_mmc.h; eka1/tools/ngage_card.py)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/arm/machines-qom.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "system/address-spaces.h"
#include "target/arm/cpu.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "nokia9210_dataflash.h"
#include "ui/console.h"
#include "ui/input.h"
#include "nokia9210_keys.h"
#include "ngage_rae5_doc_stub.h"
#include "nokia9210_ir.h"
#include "ngage_irlink.h"
#include "system/system.h"
#include "system/rtc.h"
#include "qemu/cutils.h"
#include "nokia9210_rtc.h"
#include "nokia9210_ccont.h"

#define RAE3_BANK0      0x00000000u
#define RAE3_BANK0_SIZE (8 * MiB)
#define RAE3_BANK1      0x01000000u
#define RAE3_BANK1_SIZE (4 * MiB)
#define RAE3_BANK_WIN   (16 * MiB)       /* address window per chip select: the chip repeats in it */
#define RAE3_RAM_BASE   0x03000000u
#define RAE3_SRAM_BASE  0x05011000u
#define RAE3_SRAM_SIZE  0x1000u          /* the DSP API RAM [V cmt.ext], 4 KB [I]; 0x05012000 is registers [V] */

static char *rae3_dir;                  /* -M nokia9210,ppm=DIR */
static char *rae3_mmc_file;             /* -M nokia9210,mmc=FILE: the memory card image (D:) */
static char *rae3_flash_file;           /* -M nokia9210,flash=FILE: the DataFlash (C:), kept across boots;
                                         * -M nokia9210i: the DiskOnChip C: image (rae5_blk_*) */
static bool rae3_is_i;                  /* -M nokia9210i (RAE-5) */
static char *rae3_irda_spec;            /* -M nokia9210,irda=udp:HOST:PORT@[LHOST]:LPORT (else the 2nd -serial) */

/* ---- catch-all for unmodelled addresses ---------------------------------------------------------- */

typedef struct {
    MemoryRegion mr;
    hwaddr base;
    GHashTable *mem;
    GHashTable *seen;
} Rae3Unknown;

uint32_t rae3_pc(void);
uint32_t rae3_pc(void)
{
    return current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0;
}

static void rae3_unknown_log(Rae3Unknown *u, hwaddr addr, bool wr, uint64_t val, unsigned size)
{
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    guint n = GPOINTER_TO_UINT(g_hash_table_lookup(u->seen, k));
    static int logall = -1;     /* RAE3_LOGALL=1: every access, not only the first 16 per word (debugging) */

    if (logall < 0) {
        logall = getenv("RAE3_LOGALL") && atoi(getenv("RAE3_LOGALL"));
    }
    if (logall) {
        if ((u->base + addr) >> 12 == 0x05002) {
            return;             /* the clock block: written on every idle pass */
        }
        n = 0;
    }
    if (n < 16) {
        g_hash_table_insert(u->seen, k, GUINT_TO_POINTER(n + 1));
        qemu_log_mask(LOG_UNIMP, "nokia9210: %s %08" HWADDR_PRIx " %u %08" PRIx64 " pc=%08x%s\n",
                      wr ? "W" : "R", u->base + addr, size, val, rae3_pc(),
                      n + 1 == 16 ? " (further accesses not logged)" : "");
    }
}

/*
 * Status bits polled before the device behind them is modelled: they read as set, always. Each line: the
 * physical word address, the bits, and the poll that needs them (docs/devices/nokia-9210-rae3/bring-up.md).
 */
static const struct { uint32_t addr, bits; } nokia9210_ready[] = {
    { 0x05003000, 0x800 },      /* cmt.ext 0x50A8F4A8: after 0x05002004 = 0x1000, 0x800 (a clock enable) waits for
                                 * bit 11 (its lock / ready) [V] */
    { 0x02002000, 0x30 },       /* 9210i bootstrap 0x50000C8C: after 0xA5 written twice to +4, byte 0 must read 0x30
                                 * (else 0x41, else error LED code 5); chip select 2 is a device there, not ROM [V static] */
    { 0x050121b4, 0x06 },       /* cmt.ext 0x50A1DEF2 / 0x50A1DF64: a byte serial interface (+0xB0 out, +0x1B0 in),
                                 * status bit 1 = sent, bit 2 = received [V] */
};

/* Start/busy bits that the hardware clears when done: they read back as 0 at once. */
static const struct { uint32_t addr, bits; } nokia9210_selfclear[] = {
    { 0x05012060, 0x80 },       /* cmt.ext 0x50A1F59E: 0x80 starts a conversion (channel in 0x80049BBC), waits for
                                 * bit 7 to clear [V]; an ADC [I] */
};

static uint64_t rae3_unknown_read(void *opaque, hwaddr addr, unsigned size)
{
    Rae3Unknown *u = opaque;
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, GUINT_TO_POINTER((guint)(addr & ~3u))));
    uint64_t v;

    for (unsigned i = 0; i < ARRAY_SIZE(nokia9210_ready); i++) {
        if (nokia9210_ready[i].addr == u->base + (addr & ~3u)) {
            w |= nokia9210_ready[i].bits;
        }
    }
    for (unsigned i = 0; i < ARRAY_SIZE(nokia9210_selfclear); i++) {
        if (nokia9210_selfclear[i].addr == u->base + (addr & ~3u)) {
            w &= ~nokia9210_selfclear[i].bits;
        }
    }
    v = (w >> ((addr & 3) * 8)) & (size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1);
    rae3_unknown_log(u, addr, false, v, size);
    return v;
}

static void rae3_unknown_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Rae3Unknown *u = opaque;
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, k));
    unsigned sh = (addr & 3) * 8;
    uint32_t mask = size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1) << sh;

    w = (w & ~mask) | (((uint32_t)val << sh) & mask);
    g_hash_table_insert(u->mem, k, GUINT_TO_POINTER(w));
    rae3_unknown_log(u, addr, true, val, size);
}

static const MemoryRegionOps rae3_unknown_ops = {
    .read = rae3_unknown_read,
    .write = rae3_unknown_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void rae3_unknown(MemoryRegion *sys, hwaddr base, uint64_t size, const char *name, int prio)
{
    Rae3Unknown *u = g_new0(Rae3Unknown, 1);

    u->base = base;
    u->mem = g_hash_table_new(g_direct_hash, g_direct_equal);
    u->seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    memory_region_init_io(&u->mr, NULL, &rae3_unknown_ops, u, name, size);
    memory_region_add_subregion_overlap(sys, base, &u->mr, prio);
}

/* ---- flash: Intel command set --------------------------------------------------------------------- */

/*
 * 16-bit Intel flash, the commands the phone uses [V]:
 * - the bootstrap's ID probe (copied to 0x05011000, run per chip select 0, 0x01000000, 0x02000000): strb 0x90
 *   (read identifier), ldr a word, strb 0xFF (read array); bank 0 = 0x88640089 (r6, literal 0x50000B6C) ends
 *   the probe; otherwise every chip select up to 0x02000000 must answer 0x88960089 (r3, 0x50000B68), each one
 *   that does not sets an error bit and the bootstrap blinks its error LED (0x05007000) for ever
 *   [V 0x50000B30..0x50000B6C + run];
 * - pmmwrite.dll (the cellular side's permanent memory, PMM, at the top of chip select 2): 0x50 clear status,
 *   0x40 program one halfword, 0x20 + 0xD0 block erase, 0xB0 suspend / 0xD0 resume, 0x70 read status (bit 7 =
 *   ready, bits 3-5 errors), 0xFF read array [V 0x500BA400..0x500BA560].
 * - cmt.ext (RAE-5 0x50DC3AEC..0x50DC3B0E): 0x60 + 0xD0 (unlock) then 0xFF on each 8 KB block of
 *   0x7F0000..0x7FE000, the PMM at the top of bank 1, *running from bank 1 itself* [V].
 * H-rae3-rww: read-while-write: a command switches only the partition it addresses (512 KB, Intel wireless flash
 * [I]); the others keep reading the array. With one mode per chip the RAE-5 code above fetched status words
 * (0x0080 = Thumb lsls, a NOP sled) after its 0xD0 and slid to 0x51000000 (prefetch abort) [V run].
 * Operations complete at once (status always ready). Erase block 64 KB, 8 KB in the chip's top 64 KB (the
 * parameter blocks of a top-boot part; the PMM steps by 8 KB) [I]. A chip repeats over its chip select's 16 MB
 * window (the bootstrap sizes banks by finding the mirror).
 */
#define RAE3_FLASH_BLOCK 0x10000u
#define RAE3_FLASH_PARAM 0x2000u            /* the parameter blocks in the chip's top RAE3_FLASH_BLOCK */
#define RAE3_FLASH_PART  0x80000u           /* a read-while-write partition */
#define RAE3_FLASH_NPART 32                 /* up to 16 MB */

typedef enum { RAE3_ARRAY, RAE3_ID, RAE3_STATUS, RAE3_PROGRAM, RAE3_ERASE, RAE3_CONFIG } Rae3FlashMode;

typedef struct {
    MemoryRegion mr;
    uint8_t *data;
    uint32_t size;
    uint16_t device;
    Rae3FlashMode mode[RAE3_FLASH_NPART];   /* per partition */
} Rae3Flash;

static bool rae3_flash_reads_array(Rae3FlashMode m)
{
    return m == RAE3_ARRAY || m == RAE3_CONFIG;
}

/* the erase block holding chip offset off: its start and size */
static uint32_t rae3_flash_block(const Rae3Flash *f, uint32_t off, uint32_t *len)
{
    *len = off >= f->size - RAE3_FLASH_BLOCK ? RAE3_FLASH_PARAM : RAE3_FLASH_BLOCK;
    return off & ~(*len - 1);
}

static uint64_t rae3_flash_read(void *opaque, hwaddr addr, unsigned size)
{
    Rae3Flash *f = opaque;
    uint32_t off = addr % f->size;
    uint32_t w;

    switch (f->mode[off / RAE3_FLASH_PART]) {
    case RAE3_ID:
        if (size == 4) {
            return 0x0089 | (uint32_t)f->device << 16;
        }
        return (addr & 2) ? f->device : 0x0089;            /* a halfword per identifier address */
    case RAE3_ARRAY:
    case RAE3_CONFIG:       /* the code runs from this chip while the sequence is in flight (the real CPU's I-cache covers it) */
        w = ldl_le_p(f->data + (off & ~3u));
        return (w >> ((addr & 3) * 8)) & (size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1);
    default:
        return 0x80;                                     /* status: ready, no error */
    }
}

static void rae3_flash_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Rae3Flash *f = opaque;
    uint32_t off = addr % f->size;
    Rae3FlashMode *mode = &f->mode[off / RAE3_FLASH_PART];
    bool romd = true;

    if (*mode == RAE3_PROGRAM) {                      /* the halfword (programming clears bits only) */
        uint16_t old = lduw_le_p(f->data + (off & ~1u));

        stw_le_p(f->data + (off & ~1u), old & (uint16_t)val);
        memory_region_set_dirty(&f->mr, off & ~1u, 2);
        *mode = RAE3_STATUS;
    } else if (*mode == RAE3_ERASE && (val & 0xff) == 0xd0) {
        uint32_t len, start = rae3_flash_block(f, off, &len);

        memset(f->data + start, 0xff, len);
        memory_region_set_dirty(&f->mr, start, len);
        *mode = RAE3_STATUS;
    } else if (*mode == RAE3_CONFIG) {                /* 0x60 + 0x03: set read configuration (burst timing in the
                                                         * address bits, RAE-5 0x50E8DD1C); 0x60 + 0xD0/0x01/0x2F: block lock ops */
        *mode = (val & 0xff) == 0x03 ? RAE3_ARRAY : RAE3_STATUS;
    } else {
        switch (val & 0xff) {
        case 0x60: *mode = RAE3_CONFIG; break;
        case 0x90: *mode = RAE3_ID; break;
        case 0xff: *mode = RAE3_ARRAY; break;
        case 0x40: case 0x10: *mode = RAE3_PROGRAM; break;
        case 0x20: *mode = RAE3_ERASE; break;
        case 0x50: case 0x70: case 0xb0: case 0xd0: *mode = RAE3_STATUS; break;
        default:
            qemu_log_mask(LOG_UNIMP, "nokia9210: flash command %02x at %08x pc=%08x (not modelled)\n",
                          (unsigned)(val & 0xff), off, rae3_pc());
            *mode = RAE3_STATUS;
            break;
        }
    }
    for (int i = 0; i < RAE3_FLASH_NPART; i++) {
        romd &= rae3_flash_reads_array(f->mode[i]);
    }
    memory_region_rom_device_set_romd(&f->mr, romd);   /* off: every read goes through rae3_flash_read */
}

static const MemoryRegionOps rae3_flash_ops = {
    .read = rae3_flash_read,
    .write = rae3_flash_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void rae3_flash(MemoryRegion *sys, hwaddr base, const uint8_t *img, uint32_t len, uint32_t size,
                       uint16_t device, const char *name)
{
    Rae3Flash *f = g_new0(Rae3Flash, 1);

    memory_region_init_rom_device(&f->mr, NULL, &rae3_flash_ops, f, name, size, &error_fatal);
    f->data = memory_region_get_ram_ptr(&f->mr);
    f->size = size;
    f->device = device;
    memset(f->data, 0xff, size);
    memcpy(f->data, img, MIN(len, size));
    memory_region_add_subregion(sys, base, &f->mr);
    for (hwaddr a = base + size; a < base + RAE3_BANK_WIN; a += size) {
        MemoryRegion *alias = g_new(MemoryRegion, 1);

        memory_region_init_alias(alias, NULL, name, &f->mr, 0, size);
        memory_region_add_subregion(sys, a, alias);
    }
}

/* ---- the DSP's shared API RAM (0x05011000) --------------------------------------------------------- */

/*
 * H-rae3-dsp: no DSP is emulated. The 4 KB at 0x05011000 are the DSP's API RAM (the bootstrap only borrows
 * it to run its flash-ID routine). cmt.ext boots the DSP through it [V 0x50A1EF9E..0x50A1F06A]: 0x05012008
 * bit 0 set (DSP reset released), then 127 blocks of 512 halfwords to API+0x200, after each the MCU clears
 * one flag and waits for the DSP's boot loader to set the other (MCU 0 -> +0x100, DSP -> +0xFE; MCU 0 ->
 * +0xFE, DSP -> +0x100), then it waits for API+0x002 != 0xFFFF and keeps API+0x000 / +0x002 (the DSP code's
 * version [I]). The stand-in answers each handshake at once and leaves a version 0x0001 / 0x0100 [I].
 */
static uint8_t rae3_api[0x1000];

static uint64_t rae3_api_read(void *opaque, hwaddr a, unsigned size)
{
    return size == 4 ? ldl_le_p(rae3_api + a) : size == 2 ? lduw_le_p(rae3_api + a) : rae3_api[a];
}

static void rae3_api_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    if (size == 4) {
        stl_le_p(rae3_api + a, v);
    } else if (size == 2) {
        stw_le_p(rae3_api + a, v);
    } else {
        rae3_api[a] = v;
    }
    if (size == 2 && !v && (a == 0x100 || a == 0xfe)) {     /* the boot loader's handshake */
        stw_le_p(rae3_api + (a == 0x100 ? 0xfe : 0x100), 1);
        stw_le_p(rae3_api + 0x000, 0x0001);
        stw_le_p(rae3_api + 0x002, 0x0100);
    }
}

static const MemoryRegionOps rae3_api_ops = {
    .read = rae3_api_read,
    .write = rae3_api_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- interrupt controllers and timers ----------------------------------------------------------- */

/*
 * Two controllers, 64 sources each [V kernel accessors 0x50002408..0x500025A0, dispatchers 0x50003CA0 /
 * 0x50003CF8]: 0x05006000 = the kernel's lines 0..56 (its name table's "Fiq..." set: Timer0-4, DMA0-3, Lid,
 * IrDA, Media, SerialFlash, Ctsi, Acc, Key, Battery, LCD, Gpt32k ...) to the CPU's FIQ, 0x05005000 = lines
 * 57..113 ("Irq...", the same sources in the same order, index + 0x39) to the IRQ [I: which pin]. Per
 * controller: +0x08 / +0x28 enable bits (write 1 sets), +0x0C / +0x2C (write 1 clears), +0x10 / +0x30
 * pending (raw & enabled), +0x14 / +0x34 the pending source + 1 among 0..31 / 32..63 (0 = none). Sources are levels from the
 * devices (a timer's expired flag) [I]; the lowest pending source wins [I].
 */
typedef struct {
    uint32_t enable[2];
} Rae3Intc;

static Rae3Intc rae3_intc[2];              /* 0 = 0x05006000 (FIQ), 1 = 0x05005000 (IRQ) */
static uint64_t rae3_src;                  /* source levels, bit = source */
static qemu_irq rae3_cpu_fiq, rae3_cpu_irq;

static void rae3_intc_update(void)
{
    for (int c = 0; c < 2; c++) {
        uint64_t en = rae3_intc[c].enable[0] | (uint64_t)rae3_intc[c].enable[1] << 32;

        qemu_set_irq(c ? rae3_cpu_irq : rae3_cpu_fiq, (rae3_src & en) != 0);
    }
}

void rae3_set_source(int n, bool level);
void rae3_set_source(int n, bool level)
{
    if (level) {
        rae3_src |= 1ull << n;
    } else {
        rae3_src &= ~(1ull << n);
    }
    rae3_intc_update();
}

#include "nokia9210_mmc.h"

static uint64_t rae3_intc_read(void *opaque, hwaddr a, unsigned size)
{
    Rae3Intc *c = opaque;
    int hi = (a >> 5) & 1;
    uint32_t pend = (uint32_t)(rae3_src >> (32 * hi)) & c->enable[hi];

    switch (a & 0x1f) {
    case 0x08: return c->enable[hi];
    case 0x10: return pend;         /* pending = raw & enabled: pmmwrite suspends an erase while it is
                                     * non-zero, and a raw never-enabled source would hold it for ever [V run] */
    case 0x14: return pend ? ctz32(pend) + 1 : 0;
    }
    return 0;
}

static void rae3_intc_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Rae3Intc *c = opaque;
    int hi = (a >> 5) & 1;

    switch (a & 0x1f) {
    case 0x08: c->enable[hi] |= v; break;
    case 0x0c: c->enable[hi] &= ~v; break;
    default:
        qemu_log_mask(LOG_UNIMP, "nokia9210: intc %08x write %02x %08x pc=%08x\n",
                      c == &rae3_intc[0] ? 0x05006000 : 0x05005000, (unsigned)a, (unsigned)v, rae3_pc());
        return;
    }
    rae3_intc_update();
}

static const MemoryRegionOps rae3_intc_ops = {
    .read = rae3_intc_read,
    .write = rae3_intc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * Timers [V accessors 0x500025A4..0x50002668, users 0x50003B38 (timer 3: run 2, reload and count 0x1FBD0,
 * expired cleared, waits for it), 0x50003D6C (timer 1 free-running from 0x7FFFFFFF), 0x50004DF4 (timer 1
 * one-shot delay)]: timer n at 0x05007000 + 0x20 * n (n = 0..4, sources 0..4), the 32 kHz timer at
 * 0x05016000 (sources 55 "Gpt32k" and 56 "Gpt32kWb" together: the kernel's start-up waits on 55, later it
 * enables only 56 [V intc in runs]). +0x04 run: 0 stop, 1 one shot, 2 periodic [I from the users]; +0x08
 * expired (set when the count reaches 0; written 0 to clear); +0x0C kept; +0x10 count (write loads, read =
 * current, counting down); +0x14 the next period: loaded when the count reaches 0, or at once into a stopped
 * timer (the 32 kHz tick handler 0x500038F4 writes 0x200 there each tick [V]; without it the tick stopped
 * after one period and every kernel timer with it); +0x18 the reload value for periodic mode. Clock 13 MHz (0x1FBD0 = 10 ms)
 * and 32768 Hz [I].
 */
typedef struct {
    uint32_t reg[8];
    int64_t start_ns;          /* when the count had the value in reg[4] */
    uint32_t hz;
    int source;
    QEMUTimer *t;
} Rae3Timer;

static Rae3Timer rae3_timers[6];

static uint32_t rae3_timer_count(Rae3Timer *t)
{
    int64_t ticks;

    if (!(t->reg[1] & 3)) {
        return t->reg[4];
    }
    ticks = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->start_ns, t->hz, NANOSECONDS_PER_SECOND);
    return ticks >= t->reg[4] ? 0 : t->reg[4] - ticks;
}

static void rae3_timer_arm(Rae3Timer *t)
{
    if ((t->reg[1] & 3) && t->reg[4]) {
        timer_mod(t->t, t->start_ns + (int64_t)muldiv64(t->reg[4], NANOSECONDS_PER_SECOND, t->hz));
    } else {
        timer_del(t->t);
    }
}

static void rae3_timer_expire(void *opaque)
{
    Rae3Timer *t = opaque;

    t->reg[2] = 1;
    rae3_set_source(t->source, true);
    if (t->source == 55) {
        rae3_set_source(56, true);
    }
    if ((t->reg[1] & 3) == 2 && t->reg[6]) {        /* periodic: reload */
        t->start_ns += muldiv64(t->reg[4], NANOSECONDS_PER_SECOND, t->hz);
        t->reg[4] = t->reg[6];
        rae3_timer_arm(t);
    } else if (t->reg[5]) {                         /* +0x14: the next period (the tick handler's) */
        t->start_ns += muldiv64(t->reg[4], NANOSECONDS_PER_SECOND, t->hz);
        t->reg[4] = t->reg[5];
        t->reg[5] = 0;
        rae3_timer_arm(t);
    } else {
        /*
         * H-rae3-timer-reload: a one-shot that ran out keeps its mode and waits at 0; loading the count starts
         * it again. The kernel's timer queue re-arms timer 1 that way from inside its expiry loop (0x50003EF0:
         * count := remaining + delta, no run write) when a callback queues a timer; with the mode cleared here
         * that load was lost and every kernel timer stopped (the UI froze once the memory card's power-up
         * queued its delay from a timer callback) [V run; the hardware's own behaviour inferred from the code].
         */
        t->reg[4] = 0;
    }
}

static uint64_t rae3_timer_read(void *opaque, hwaddr a, unsigned size)
{
    Rae3Timer *t = opaque ? &rae3_timers[5] : &rae3_timers[(a >> 5) % 5];
    unsigned r = (a & 0x1f) >> 2;

    return r == 4 ? rae3_timer_count(t) : t->reg[r];
}

static void rae3_timer_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Rae3Timer *t = opaque ? &rae3_timers[5] : &rae3_timers[(a >> 5) % 5];
    unsigned r = (a & 0x1f) >> 2;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    switch (r) {
    case 1:                                         /* run */
        t->reg[4] = rae3_timer_count(t);
        t->start_ns = now;
        t->reg[1] = v;
        break;
    case 2:                                         /* expired: write 0 clears */
        t->reg[2] = v;
        if (!v) {
            rae3_set_source(t->source, false);
            if (t->source == 55) {
                rae3_set_source(56, false);
            }
        }
        return;
    case 4:                                         /* count: load */
        t->reg[4] = v;
        t->start_ns = now;
        break;
    case 5:                                         /* the next period: restarts a stopped or run-out timer */
        t->reg[5] = v;
        if ((!(t->reg[1] & 3) || !timer_pending(t->t)) && v) {
            t->reg[1] |= 1;
            t->reg[4] = v;
            t->reg[5] = 0;
            t->start_ns = now;
            break;
        }
        return;
    default:
        t->reg[r] = v;
        return;
    }
    rae3_timer_arm(t);
}

static const MemoryRegionOps rae3_timer_ops = {
    .read = rae3_timer_read,
    .write = rae3_timer_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * CTSI (the cellular side's timing block, kernel sources 33 "CtsiIrq" / 34 "CtsiFiq") at 0x05012020..0x0501204F
 * [V cmt.ext 0x50A6DBC0..0x50A6E10C]: +0x40 / +0x44 a 16-bit counter (high, low byte), +0x48 / +0x4C a compare
 * value (written count + 2 and waited for), +0x20 raw status, bit 4 = compare matched (polled during
 * start-up, write 1 clears), +0x24 interrupt status (same bits, write 1 clears) and +0x2C its mask: the
 * handler (0x50A1D9DE) loops while +0x24 & ~+0x2C, masking, acknowledging and unmasking each bit [V], +0x3C
 * written 0xF9 and polled until the hardware changes it (a synchronisation step [I]). Model: the counter runs
 * at 32768 Hz [I], a match sets bit 4 in +0x20 and +0x24; source 33 = +0x24 & ~+0x2C; +0x3C reads 0 [I].
 */
typedef struct {
    uint8_t reg[0x30];
    int64_t base_ns;
    QEMUTimer *t;
} Rae3Ctsi;

static Rae3Ctsi rae3_ctsi;

static uint16_t rae3_ctsi_count(void)
{
    return muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - rae3_ctsi.base_ns, 32768, NANOSECONDS_PER_SECOND);
}

static void rae3_ctsi_arm(void)
{
    uint16_t cmp = rae3_ctsi.reg[0x28] << 8 | rae3_ctsi.reg[0x2c];
    uint16_t delta = cmp - rae3_ctsi_count();

    timer_mod(rae3_ctsi.t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              muldiv64(delta ? delta : 0x10000, NANOSECONDS_PER_SECOND, 32768));
}

static void rae3_ctsi_update(void)
{
    rae3_set_source(33, (rae3_ctsi.reg[0x04] & ~rae3_ctsi.reg[0x0c]) != 0);
}

static void rae3_ctsi_match(void *opaque)
{
    rae3_ctsi.reg[0x00] |= 0x10;
    rae3_ctsi.reg[0x04] |= 0x10;
    rae3_ctsi_update();
}

static uint64_t rae3_ctsi_read(void *opaque, hwaddr a, unsigned size)
{
    switch (a) {
    case 0x20: return rae3_ctsi_count() >> 8;
    case 0x24: return rae3_ctsi_count() & 0xff;
    case 0x1c: return 0;
    }
    return a < sizeof(rae3_ctsi.reg) ? rae3_ctsi.reg[a] : 0;
}

static void rae3_ctsi_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    static unsigned logged;

    if (logged < 64) {
        logged++;
        qemu_log_mask(LOG_UNIMP, "nokia9210: ctsi W %02x %02x pc=%08x\n", (unsigned)a + 0x20, (unsigned)v,
                      rae3_pc());
    }
    switch (a) {
    case 0x00:                                      /* raw status / interrupt status: write 1 clears */
    case 0x04:
        rae3_ctsi.reg[a] &= ~v;
        rae3_ctsi_update();
        return;
    case 0x0c:                                      /* interrupt mask */
        rae3_ctsi.reg[a] = v;
        rae3_ctsi_update();
        return;
    case 0x28: case 0x2c:
        rae3_ctsi.reg[a] = v;
        rae3_ctsi_arm();
        return;
    }
    if (a < sizeof(rae3_ctsi.reg)) {
        rae3_ctsi.reg[a] = v;
    }
}

static const MemoryRegionOps rae3_ctsi_ops = {
    .read = rae3_ctsi_read,
    .write = rae3_ctsi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 1 },
};

/* ---- the serial DataFlash (C:) and its controller at 0x0500B000 ------------------------------------- */

static Rae3DataFlash rae3_df;
static int rae3_df_fd = -1;
static QEMUTimer *rae3_df_saver;

static void rae3_df_save(void *opaque)
{
    if (rae3_df_fd >= 0 && rae3_df.dirty) {
        if (pwrite(rae3_df_fd, rae3_df.mem + rae3_df.dirty_lo, rae3_df.dirty_hi - rae3_df.dirty_lo,
                   rae3_df.dirty_lo) < 0) {
            warn_report("nokia9210: cannot write %s", rae3_flash_file);
        }
        rae3_df.dirty = false;
    }
    timer_mod(rae3_df_saver, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1000);
}

static uint64_t rae3_sf_read(void *opaque, hwaddr a, unsigned size)
{
    switch (a) {
    case 0x08: return rae3_df_rx(&rae3_df);
    case 0x0c: return !rae3_df.selected;
    case 0x10: return 0;                            /* transmit never busy */
    case 0x14: return 1;                            /* a byte is always there (or clocked on read) */
    }
    return 0;
}

static void rae3_sf_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    switch (a) {
    case 0x04: rae3_df_tx(&rae3_df, v); break;
    case 0x0c:
        if ((v & 1) && rae3_df.selected) {
            static unsigned logged, reads;

            if (rae3_df.cmd == 0x52 && ++reads % 1024) {
                /* page reads: every 1024th */
            } else if (logged++ < 2000) {
                qemu_log_mask(LOG_UNIMP, "nokia9210: dataflash %02x addr %06x (%u bytes, %u reads) pc=%08x\n",
                              rae3_df.cmd, rae3_df.addr, rae3_df.n, reads, rae3_pc());
            }
        }
        rae3_df_select(&rae3_df, !(v & 1));
        break;
    default: break;                                 /* +0x18 / +0x1C: set-up, kept nowhere */
    }
}

static const MemoryRegionOps rae3_sf_ops = {
    .read = rae3_sf_read,
    .write = rae3_sf_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * A new phone's C: = the factory DataFlash, PPM_DIR/DataFlash.bin (device 8 chip B of the flash files:
 * rae3_extract.py --lang), with the applications the ROM does not hold (Calc, Sheet, File manager ...).
 * Without it the chip is blank and the phone formats an empty C:.
 */
static void rae3_df_factory(void)
{
    g_autofree char *path = g_build_filename(rae3_dir, "DataFlash.bin", NULL);
    g_autofree gchar *img = NULL;
    gsize len;

    memset(rae3_df.mem, 0xff, RAE3_DF_SIZE);
    if (!g_file_get_contents(path, &img, &len, NULL)) {
        info_report("nokia9210: no %s: blank C:", path);
        return;
    }
    if (len != RAE3_DF_SIZE) {
        warn_report("nokia9210: %s is %zu bytes, not %u: blank C:", path, (size_t)len, RAE3_DF_SIZE);
        return;
    }
    memcpy(rae3_df.mem, img, RAE3_DF_SIZE);
    info_report("nokia9210: new phone: factory C: from %s", path);
}

static void rae3_dataflash_init(MemoryRegion *sys)
{
    MemoryRegion *m = g_new(MemoryRegion, 1);

    rae3_df.mem = g_malloc(RAE3_DF_SIZE);
    memset(rae3_df.mem, 0xff, RAE3_DF_SIZE);
    rae3_df_reset(&rae3_df);
    if (!rae3_is_i && !rae3_flash_file) {
        rae3_df_factory();
    }
    if (rae3_flash_file && !rae3_is_i) {    /* the 9210i's C: is the DiskOnChip (rae5_blk_*) */
        rae3_df_fd = open(rae3_flash_file, O_RDWR | O_CREAT, 0644);
        if (rae3_df_fd < 0) {
            error_report("nokia9210: cannot open %s", rae3_flash_file);
            exit(1);
        }
        if (pread(rae3_df_fd, rae3_df.mem, RAE3_DF_SIZE, 0) != RAE3_DF_SIZE) {
            rae3_df_factory();                              /* new phone */
            rae3_df_touch(&rae3_df, 0, RAE3_DF_SIZE);
        }
        rae3_df_saver = timer_new_ms(QEMU_CLOCK_REALTIME, rae3_df_save, NULL);
        timer_mod(rae3_df_saver, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1000);
    }
    /*
     * the chip's RDY/BUSY pin = source 51, "SerialFlashReady": a level, high while the chip is ready; the
     * driver enables it only while it waits for a program/erase and its handler masks it again [V intc
     * enables in a run; the kernel never clears pending bits]. Operations finish at once: always high.
     * (Raised at release and lowered at the next select, the format stopped after 63 pages.)
     */
    rae3_set_source(51, true);
    memory_region_init_io(m, NULL, &rae3_sf_ops, NULL, "nokia9210.sflash", 0x20);
    memory_region_add_subregion_overlap(sys, 0x0500b000, m, 10);
}

/* ---- 9210i: the DiskOnChip C: as a block device for the TrueFFS stand-in (H-rae5-doc) -------------- */

/*
 * The 9210i keeps C: on an M-Systems DiskOnChip Millennium (chip select 2, ID 0x30 at 0x02002000) behind
 * TrueFFS 4.x linked into Medata.pdd. The chip is not modelled: doc_standin_rae5.S replaces TrueFFS's
 * flCall (0x5008C730) and asks this device for sectors. Registers (32-bit) at physical 0x0503F000 = VA
 * 0x5803F000 in the kernel's peripheral window:
 *   +00 W command: 1 read, 2 write, 3 info (size into +18)
 *   +08 first sector (512 bytes), +0C sector count, +10 buffer (virtual, the media driver's: kernel heap)
 *   +14 R result: 0 ok, -2 out of range, -3 buffer not mapped
 *   +18 R size in sectors (after info)
 * C: is blank (zeros) on a new phone and the phone formats it [I size: a Millennium's 8 MB, less TrueFFS's
 * spare blocks]. flash=FILE keeps it across boots, written through (a file of another size starts blank).
 */
#define RAE5_BLK_BASE    0x0503f000u
#define RAE5_DOC_SECTORS 15360u                 /* 7.5 MB [I] */
#define RAE5_DOC_BYTES   (RAE5_DOC_SECTORS * 512u)

static struct {
    uint32_t r[8];
    uint8_t *data;
    int fd;
    unsigned logged;
} rae5_blk = { .fd = -1 };

static uint64_t rae5_blk_read(void *opaque, hwaddr a, unsigned size)
{
    return a < sizeof(rae5_blk.r) ? rae5_blk.r[a >> 2] : 0;
}

static void rae5_blk_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    uint32_t sec, cnt, va;

    if (a >= sizeof(rae5_blk.r)) {
        return;
    }
    rae5_blk.r[a >> 2] = v;
    if (a != 0) {
        return;
    }
    sec = rae5_blk.r[2];
    cnt = rae5_blk.r[3];
    va = rae5_blk.r[4];
    if (rae5_blk.logged < 400) {
        rae5_blk.logged++;
        qemu_log_mask(LOG_UNIMP, "nokia9210i-blk: cmd %u sector %u count %u buf %08x\n", (unsigned)v, sec, cnt, va);
    }
    if (v == 3) {
        rae5_blk.r[6] = RAE5_DOC_SECTORS;
        rae5_blk.r[5] = 0;
        return;
    }
    if (v != 1 && v != 2) {
        rae5_blk.r[5] = -1;
        return;
    }
    if ((uint64_t)sec + cnt > RAE5_DOC_SECTORS) {
        rae5_blk.r[5] = -2;
        qemu_log_mask(LOG_UNIMP, "nokia9210i-blk: sector %u+%u out of range\n", sec, cnt);
        return;
    }
    if (!current_cpu || cpu_memory_rw_debug(current_cpu, va, rae5_blk.data + (uint64_t)sec * 512,
                                            (uint64_t)cnt * 512, v == 1)) {
        rae5_blk.r[5] = -3;
        return;
    }
    if (v == 2 && rae5_blk.fd >= 0 &&
        pwrite(rae5_blk.fd, rae5_blk.data + (uint64_t)sec * 512, (size_t)cnt * 512, (off_t)sec * 512) !=
        (ssize_t)cnt * 512) {
        warn_report("nokia9210i: flash file: write of sectors %u+%u failed", sec, cnt);
    }
    rae5_blk.r[5] = 0;
}

static const MemoryRegionOps rae5_blk_ops = {
    .read = rae5_blk_read, .write = rae5_blk_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* flCall -> the stand-in, in the ROM image before it is copied into flash (bank 0) */
static void rae5_doc_patch(uint8_t *rom)
{
    static const uint8_t old[] = { 0xf0, 0x40, 0x2d, 0xe9, 0x00, 0x60, 0xa0, 0xe1,     /* stmdb sp!,{r4-r7,lr}; mov r6,r0 */
                                   0x01, 0x70, 0xa0, 0xe1, 0x02, 0x40, 0xa0, 0xe1 };   /* mov r7,r1; mov r4,r2 */
    uint8_t *p = rom + (NGAGE_RAE5_DOC_NOS_STUB_VA - 0x50000000u);

    QEMU_BUILD_BUG_ON(sizeof(ngage_rae5_doc_nos_stub) > 0x5008ca84 - NGAGE_RAE5_DOC_NOS_STUB_VA);
    if (getenv("RAE5_NO_DOC_STANDIN")) {        /* experiments: the phone's own TrueFFS */
        return;
    }
    if (memcmp(p, old, sizeof(old))) {
        warn_report("nokia9210i: %08x is not TrueFFS's flCall; H-rae5-doc not applied", NGAGE_RAE5_DOC_NOS_STUB_VA);
        return;
    }
    memcpy(p, ngage_rae5_doc_nos_stub, sizeof(ngage_rae5_doc_nos_stub));
    info_report("nokia9210i: H-rae5-doc: Medata.pdd's TrueFFS -> block device stand-in");
}

/* The host's time in UTC seconds (QEMU -rtc): base=localtime gives local fields with tm_gmtoff set; base=utc or
 * a date gives UTC fields, gmtoff 0 */
static int64_t rae3_host_utc(void)
{
    struct tm tm;

    qemu_get_timedate(&tm, 0);
    return mktimegm(&tm) - tm.tm_gmtoff;
}

/* H-rae3-rtc / H-rae5-rtc-base (nokia9210_rtc.h): the kernel's cold-start time = the host's UTC time; on the
 * 9210i also cmt.ext's factory clock date = the host's UTC midnight, from which the CCONT counters count */
static void rae3_rtc_patch_rom(uint8_t *rom, size_t len, bool is_i)
{
    time_t utc = rae3_host_utc();
    struct tm tm;
    long off;

    if (getenv("RAE3_NO_RTC")) {                /* experiments: the ROM's own 01/01 10:10 and 1984-04-01 */
        return;
    }
    gmtime_r(&utc, &tm);
    off = rae3_rtc_patch(rom, len, tm.tm_year + 1900, tm.tm_mon, tm.tm_mday - 1, tm.tm_hour, tm.tm_min,
                         tm.tm_sec);
    if (off < 0) {
        warn_report("nokia9210: the kernel's cold-start time block was not found; H-rae3-rtc not applied");
    } else {
        info_report("nokia9210: H-rae3-rtc: boot clock %04d-%02d-%02d %02d:%02d:%02d UTC (kernel %08lx)",
                    tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                    0x50000000ul + (unsigned long)off);
    }
    if (is_i) {
        off = rae5_rtc_base_patch(rom, len, rae5_rtc_base_for(utc));
        if (off < 0) {
            warn_report("nokia9210i: cmt.ext's factory clock date was not found; H-rae5-rtc-base not applied");
        } else {
            info_report("nokia9210i: H-rae5-rtc-base: cmt.ext clock base = today 00:00 UTC (%08lx)",
                        0x50000000ul + (unsigned long)off);
        }
    }
}

/* H-rae3-ccont (nokia9210_ccont.h): the CCONT's clock on cmt.ext's serial bus, +0xB0 out, +0x1B0 in */
static Rae3Ccont rae3_ccont;

static uint64_t rae3_ccont_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    return opaque ? rae3_ccont.rx : 0;            /* opaque set = the receive register */
}

static void rae3_ccont_mmio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    if (!opaque) {
        rae3_ccont_tx(&rae3_ccont, val, rae3_host_utc());
    }
}

static const MemoryRegionOps rae3_ccont_ops = {
    .read = rae3_ccont_mmio_read, .write = rae3_ccont_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 1 },
};

static void rae3_ccont_attach(MemoryRegion *sys)
{
    MemoryRegion *out = g_new(MemoryRegion, 1), *in = g_new(MemoryRegion, 1);
    int64_t now = rae3_host_utc();

    /* power applied at the host's UTC midnight: the counters give the time of day (the 9210i's base, above) */
    rae3_ccont_init(&rae3_ccont, now - ((now % 86400) + 86400) % 86400);
    memory_region_init_io(out, NULL, &rae3_ccont_ops, NULL, "nokia9210.ccont-out", 1);
    memory_region_add_subregion_overlap(sys, 0x050120b0, out, 10);
    memory_region_init_io(in, NULL, &rae3_ccont_ops, in, "nokia9210.ccont-in", 1);
    memory_region_add_subregion_overlap(sys, 0x050121b0, in, 10);
}

static void rae5_doc_init(MemoryRegion *sys)
{
    MemoryRegion *m = g_new(MemoryRegion, 1);
    struct stat st;

    rae5_blk.data = g_malloc0(RAE5_DOC_BYTES);
    if (rae3_flash_file) {
        rae5_blk.fd = open(rae3_flash_file, O_RDWR | O_CREAT, 0644);
        if (rae5_blk.fd < 0) {
            error_report("nokia9210i: cannot open %s", rae3_flash_file);
            exit(1);
        }
        if (fstat(rae5_blk.fd, &st) != 0) {
            error_report("nokia9210i: cannot stat %s", rae3_flash_file);
            exit(1);
        }
        /*
         * Bug fixed (PR #3 review, "rae5_flash_wiped"): a file of any other size was truncated to 0, so the 9210's
         * 4 MB DataFlash image (the same flash= option) given by mistake was destroyed. Only a new (empty) file is
         * sized; another size is refused.
         */
        if (st.st_size != 0 && st.st_size != RAE5_DOC_BYTES) {
            error_report("nokia9210i: %s is %lld bytes, not a 9210i C: (%u bytes): refusing to overwrite it",
                         rae3_flash_file, (long long)st.st_size, (unsigned)RAE5_DOC_BYTES);
            exit(1);
        }
        if (st.st_size == RAE5_DOC_BYTES &&
            pread(rae5_blk.fd, rae5_blk.data, RAE5_DOC_BYTES, 0) == RAE5_DOC_BYTES) {
            info_report("nokia9210i: C: from %s", rae3_flash_file);
        } else if (st.st_size == RAE5_DOC_BYTES) {
            error_report("nokia9210i: cannot read %s", rae3_flash_file);
            exit(1);
        } else if (ftruncate(rae5_blk.fd, RAE5_DOC_BYTES)) {
            error_report("nokia9210i: cannot size %s", rae3_flash_file);
            exit(1);
        } else {
            info_report("nokia9210i: new phone: blank C: in %s", rae3_flash_file);
        }
    }
    memory_region_init_io(m, NULL, &rae5_blk_ops, NULL, "nokia9210i.blk", 0x20);
    memory_region_add_subregion_overlap(sys, RAE5_BLK_BASE, m, 10);
}

/*
 * DMA, 4 channels at 0x05009000 + 0x40 * n, sources 5..8 [V kernel 0x5000130C..0x50001518 and accessors
 * 0x50002EA4..0x50003030]: +0x04 enable, +0x08 1 / 2 = start (reads non-zero while running; written 0 and
 * polled to stop), +0x0C write clears the done status, +0x10 done status, +0x14 source, +0x18 source
 * increment (4) or fixed (0), +0x1C source width (8, 0x10, 0x20 bits), +0x20 destination, +0x24 / +0x28 its
 * increment / width, +0x2C the byte count - 1 (16 bytes from a 32-bit source: 0x0F [V run]). Bus addresses are 24-bit: on a
 * fixed (device) side bit 23 = the peripherals (0x05000000 + the rest, e.g. 0x0080B008 = the DataFlash receive
 * register), else RAM (0x03000000 + it; H-rae3-dma-ram-high below).
 * A start moves the data at once (bytes in order, device registers read / written per unit) and raises the
 * channel's source until +0x0C [I: completion timing and status bit].
 */
static uint32_t rae3_dma[4][16];

/*
 * H-rae3-dma-ram-high: 24 bits cannot tell RAM above 8 MB (0x800000.., the 9210i's buffers at 0x03FFxxxx: bus
 * 0xFFC0C4) from the peripherals (0x0080B008 the DataFlash receive register, 0x0080A024 the card FIFO). A device
 * register is never incremented and a RAM buffer always is: an incrementing side is RAM, a fixed side with bit 23 a
 * peripheral [V runs: the 9210i's card reads went to 0x057FC0C4 under the bit-23 rule; the hardware's own decode
 * inferred].
 */
static hwaddr rae3_dma_pa(uint32_t a, bool inc)
{
    return (!inc && (a & 0x800000)) ? 0x05000000 + (a & 0x7fffff) : 0x03000000 + (a & 0xffffff);
}

static void rae3_dma_run(int ch)
{
    uint32_t *r = rae3_dma[ch];
    unsigned sw = MAX(1, r[7] / 8), n = (r[11] + 1 + sw - 1) / sw;    /* +0x2C: bytes - 1 [V 0x0F for 16] */
    bool sinc = r[6] != 0, dinc = r[9] != 0;
    hwaddr src = rae3_dma_pa(r[5], sinc), dst = rae3_dma_pa(r[8], dinc);
    uint8_t buf[4];

    for (unsigned i = 0; i < n; i++) {
        address_space_read(&address_space_memory, src, MEMTXATTRS_UNSPECIFIED, buf, sw);
        if (dinc) {
            address_space_write(&address_space_memory, dst, MEMTXATTRS_UNSPECIFIED, buf, sw);
            dst += sw;
        } else {
            for (unsigned k = 0; k < sw; k++) {         /* to a device register: unit by unit */
                address_space_write(&address_space_memory, dst, MEMTXATTRS_UNSPECIFIED, &buf[k], 1);
            }
        }
        if (sinc) {
            src += sw;
        }
    }
    r[2] = 0;
    r[4] = 1;
    rae3_set_source(5 + ch, true);
}

static uint64_t rae3_dma_read(void *opaque, hwaddr a, unsigned size)
{
    return rae3_dma[(a >> 6) & 3][(a & 0x3f) >> 2];
}

static void rae3_dma_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    int ch = (a >> 6) & 3, r = (a & 0x3f) >> 2;

    if (r == 3) {                                   /* clear done */
        rae3_dma[ch][4] = 0;
        rae3_set_source(5 + ch, false);
        return;
    }
    rae3_dma[ch][r] = v;
    if (r == 2 && v) {
        rae3_dma_run(ch);
    }
}

static const MemoryRegionOps rae3_dma_ops = {
    .read = rae3_dma_read,
    .write = rae3_dma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* The memory-card (MMC) host at 0x0500A000 and the card: nokia9210_mmc.h (included after rae3_set_source) */

/*
 * The system/LCD block at 0x04000000 (VA 0x59000000) and the inner display (docs/research/rae3-display.md):
 * a register file (the bootstrap's memory/clock set-up at 0x00..0x18 [V]; ECust.dll's LCD: +0x20 frame start
 * = 0x03000000, +0x24 its last halfword, +0x40 bit 0 enable, +0x50 / +0x54 timings 640 x 200, +0x58 clock
 * and panel power; nothing is polled [V]). The frame buffer: 640 x 200 at +0x20 from the frame start (a
 * 32-byte header first [I]), 16-bit EColor4K 0000RRRRGGGGBBBB (Wsini.ini COLOR4096 [V]), 1280 bytes a line.
 * The board shows it whatever the enable bit says [I].
 */
#define RAE3_LCD_W 640
#define RAE3_LCD_H 200
static uint32_t rae3_sysreg[0x400];
static QemuConsole *rae3_con;
static uint16_t rae3_shown[RAE3_LCD_H][RAE3_LCD_W];
static bool rae3_lcd_dirty = true;

static uint64_t rae3_sys_read(void *opaque, hwaddr a, unsigned size)
{
    return a == 0x44 ? 0 : rae3_sysreg[(a >> 2) & 0x3ff];
}

static void rae3_sys_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    rae3_sysreg[(a >> 2) & 0x3ff] = v;
    rae3_lcd_dirty = true;
}

static const MemoryRegionOps rae3_sys_ops = {
    .read = rae3_sys_read,
    .write = rae3_sys_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static bool rae3_lcd_update(void *opaque)
{
    static uint16_t fb[RAE3_LCD_H][RAE3_LCD_W];
    uint32_t start = rae3_sysreg[0x20 >> 2] ? rae3_sysreg[0x20 >> 2] : RAE3_RAM_BASE;
    DisplaySurface *surf = qemu_console_surface(rae3_con);
    uint8_t *dst;
    int stride;

    address_space_read(&address_space_memory, start + 0x20, MEMTXATTRS_UNSPECIFIED, fb, sizeof(fb));
    if (!rae3_lcd_dirty && !memcmp(fb, rae3_shown, sizeof(fb))) {
        return true;
    }
    memcpy(rae3_shown, fb, sizeof(fb));
    rae3_lcd_dirty = false;
    if (surface_width(surf) != RAE3_LCD_W || surface_height(surf) != RAE3_LCD_H) {
        qemu_console_resize(rae3_con, RAE3_LCD_W, RAE3_LCD_H);
        surf = qemu_console_surface(rae3_con);
    }
    dst = surface_data(surf);
    stride = surface_stride(surf);
    for (int y = 0; y < RAE3_LCD_H; y++) {
        uint32_t *row = (uint32_t *)(dst + y * stride);

        for (int x = 0; x < RAE3_LCD_W; x++) {
            uint16_t p = le16_to_cpu(rae3_shown[y][x]);
            uint32_t r = (p >> 8) & 15, g = (p >> 4) & 15, b = p & 15;

            row[x] = (r * 17) << 16 | (g * 17) << 8 | (b * 17);
        }
    }
    qemu_console_update_full(rae3_con);
    return true;
}

static void rae3_lcd_invalidate(void *opaque)
{
    rae3_lcd_dirty = true;
}

static const GraphicHwOps rae3_lcd_ops = {
    .gfx_update = rae3_lcd_update,
    .invalidate = rae3_lcd_invalidate,
};

/* ---- the inner keyboard (nokia9210_keys.h, docs/research/rae3-keys.md) -------------------------------- */

#define RAE3_Q(k) Q_KEY_CODE_##k
static const Rae3Key rae3_keys[] = RAE3_KEYS(RAE3_Q);
static uint16_t rae3_kbd_pressed[10];          /* per column: the rows down */
static uint32_t rae3_kbd[0x10];

static void rae3_kbd_update(void)
{
    bool any = false;

    for (int c = 0; c < 10; c++) {
        any |= rae3_kbd_pressed[c] != 0;
    }
    rae3_set_source(39, any);                    /* "KeyPress": a level, any key down [I] */
}

static uint64_t rae3_kbd_read(void *opaque, hwaddr a, unsigned size)
{
    if (a == 0x04) {                             /* rows of the driven columns, active low */
        uint32_t drive = rae3_kbd[0x20 >> 2], rows = 0;

        for (int c = 0; c < 10; c++) {
            if (!(drive & (1u << c))) {
                rows |= rae3_kbd_pressed[c];
            }
        }
        return ~rows & 0x3ff;
    }
    return rae3_kbd[(a >> 2) & 0xf];
}

static void rae3_kbd_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    rae3_kbd[(a >> 2) & 0xf] = v;
}

static const MemoryRegionOps rae3_kbd_ops = {
    .read = rae3_kbd_read,
    .write = rae3_kbd_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void rae3_key_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    int q;

    if (evt->type != INPUT_EVENT_KIND_KEY) {
        return;
    }
    q = qemu_input_linux_to_qcode(evt->key.key);       /* this tree passes Linux key codes */
    for (unsigned i = 0; i < ARRAY_SIZE(rae3_keys); i++) {
        if (rae3_keys[i].qcode == q) {
            if (evt->key.down) {
                rae3_kbd_pressed[rae3_keys[i].col] |= 1u << rae3_keys[i].row;
            } else {
                rae3_kbd_pressed[rae3_keys[i].col] &= ~(1u << rae3_keys[i].row);
            }
            rae3_kbd_update();
            return;
        }
    }
}

static const QemuInputHandler rae3_key_handler = {
    .name  = "nokia9210 keyboard",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = rae3_key_event,
};

/* ---- IrDA (nokia9210_ir.h, docs/research/rae3-irda.md) ------------------------------------------------- */

/*
 * The SIR UART at 0x0500C000 on the IR link (ngage_irlink.c: irda=udp:... or QEMU's 2nd serial port; the
 * phone's IrDA.prt frames SIR itself, so the link carries the raw SIR byte stream, as on the 6600). TX goes
 * out at once; RX is paced at the phone's baud (16 bytes at a time, then their char time), as the PDD's
 * receive interrupt would see it, so a whole frame from the peer never lands in EComm's buffer at once.
 */
#define RAE3_IR_CHUNK 16

static Rae3Ir rae3_ir;
static NgageIrLink rae3_ir_link;
static QEMUTimer *rae3_ir_pace;
static int64_t rae3_ir_next;            /* QEMU_CLOCK_VIRTUAL ns: when the line may deliver again */
static uint32_t rae3_uarton[2];         /* 0x0500800C, 0x05008010 as written (the catch-all kept them before) */
static unsigned rae3_ir_logged;

static void rae3_ir_tx(void *opaque, uint8_t b)
{
    ngage_irlink_tx(&rae3_ir_link, b);
}

static void rae3_ir_set_baud(void *opaque, unsigned baud)
{
    ngage_irlink_set_baud(&rae3_ir_link, baud);
}

static void rae3_ir_level(void *opaque, bool level)
{
    rae3_set_source(RAE3_IR_SRC_RX, level);
}

static unsigned rae3_ir_link_room(void *opaque)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    unsigned room = rae3_ir_rx_room(&rae3_ir);

    if (!rae3_ir_open(&rae3_ir)) {
        return room;                    /* off: take everything, the core drops it */
    }
    if (now < rae3_ir_next || !room) {
        timer_mod(rae3_ir_pace, MAX(rae3_ir_next, now + 10 * NANOSECONDS_PER_SECOND / MAX(rae3_ir.baud, 1200u)));
        return 0;
    }
    return MIN(room, RAE3_IR_CHUNK);
}

static void rae3_ir_link_rx(void *opaque, const uint8_t *buf, unsigned n)
{
    if (rae3_ir_open(&rae3_ir)) {
        rae3_ir_next = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                       (int64_t)n * 10 * NANOSECONDS_PER_SECOND / MAX(rae3_ir.baud, 1200u);
    }
    rae3_ir_rx(&rae3_ir, buf, n);
}

static void rae3_ir_pace_expire(void *opaque)
{
    ngage_irlink_kick(&rae3_ir_link);
}

static uint64_t rae3_ir_mmio_read(void *opaque, hwaddr a, unsigned size)
{
    return rae3_ir_read(&rae3_ir, a & ~3u);
}

static void rae3_ir_mmio_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    if (rae3_ir_logged < 32 && a != RAE3_IR_TXDATA) {
        rae3_ir_logged++;
        qemu_log_mask(LOG_UNIMP, "nokia9210-ir: W %08x = %08x pc=%08x\n", RAE3_IR_BASE + (unsigned)a,
                      (unsigned)v, rae3_pc());
    }
    rae3_ir_write(&rae3_ir, a & ~3u, v);
}

static const MemoryRegionOps rae3_ir_ops = {
    .read = rae3_ir_mmio_read,
    .write = rae3_ir_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t rae3_uarton_read(void *opaque, hwaddr a, unsigned size)
{
    return rae3_uarton[(a >> 2) & 1];
}

static void rae3_uarton_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    bool was = rae3_ir_open(&rae3_ir);

    rae3_uarton[(a >> 2) & 1] = v;
    if (a & 4) {
        rae3_ir_power(&rae3_ir, v, 0);
    } else {
        rae3_ir_power(&rae3_ir, 0, v);
    }
    if (was != rae3_ir_open(&rae3_ir)) {
        qemu_log_mask(LOG_UNIMP, "nokia9210-ir: port %s (tx %u rx %u dropped %u) pc=%08x\n",
                      was ? "off" : "on", rae3_ir.tx_total, rae3_ir.rx_total, rae3_ir.rx_dropped, rae3_pc());
        ngage_irlink_kick(&rae3_ir_link);
    }
}

static const MemoryRegionOps rae3_uarton_ops = {
    .read = rae3_uarton_read,
    .write = rae3_uarton_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void rae3_ir_setup(MemoryRegion *sys)
{
    MemoryRegion *m;

    rae3_ir_init(&rae3_ir);
    rae3_ir.tx_byte = rae3_ir_tx;
    rae3_ir.set_baud = rae3_ir_set_baud;
    rae3_ir.rx_level = rae3_ir_level;
    rae3_ir_pace = timer_new_ns(QEMU_CLOCK_VIRTUAL, rae3_ir_pace_expire, NULL);
    ngage_irlink_init(&rae3_ir_link, "nokia9210-ir", rae3_irda_spec, serial_hd(1), rae3_ir_link_room,
                      rae3_ir_link_rx, NULL);
    rae3_set_source(RAE3_IR_SRC_TX, true);      /* the transmitter always takes bytes (TX is instant) */
    m = g_new(MemoryRegion, 1);
    memory_region_init_io(m, NULL, &rae3_ir_ops, NULL, "nokia9210.ir", RAE3_IR_SIZE);
    memory_region_add_subregion_overlap(sys, RAE3_IR_BASE, m, 10);
    m = g_new(MemoryRegion, 1);
    memory_region_init_io(m, NULL, &rae3_uarton_ops, NULL, "nokia9210.uart-on", 8);
    memory_region_add_subregion_overlap(sys, RAE3_UARTON_CLR, m, 10);
}

static void rae3_soc_init(MemoryRegion *sys, ARMCPU *cpu)
{
    MemoryRegion *m;

    rae3_cpu_fiq = qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_FIQ);
    rae3_cpu_irq = qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_IRQ);
    for (int c = 0; c < 2; c++) {
        m = g_new(MemoryRegion, 1);
        memory_region_init_io(m, NULL, &rae3_intc_ops, &rae3_intc[c], "nokia9210.intc", 0x40);
        memory_region_add_subregion(sys, c ? 0x05005000 : 0x05006000, m);
    }
    for (int i = 0; i < 6; i++) {
        rae3_timers[i].hz = i < 5 ? 13000000 : 32768;
        rae3_timers[i].source = i < 5 ? i : 55;     /* "Gpt32k" + "Gpt32kWb" (56), see above */
        rae3_timers[i].t = timer_new_ns(QEMU_CLOCK_VIRTUAL, rae3_timer_expire, &rae3_timers[i]);
    }
    m = g_new(MemoryRegion, 1);
    memory_region_init_io(m, NULL, &rae3_timer_ops, NULL, "nokia9210.timers", 0xa0);
    memory_region_add_subregion(sys, 0x05007000, m);
    m = g_new(MemoryRegion, 1);
    memory_region_init_io(m, NULL, &rae3_dma_ops, NULL, "nokia9210.dma", 0x100);
    memory_region_add_subregion_overlap(sys, 0x05009000, m, 10);
    m = g_new(MemoryRegion, 1);
    memory_region_init_io(m, NULL, &rae3_sys_ops, NULL, "nokia9210.sys-lcd", 0x1000);
    memory_region_add_subregion_overlap(sys, 0x04000000, m, 10);
    rae3_con = qemu_graphic_console_create(NULL, 0, &rae3_lcd_ops, NULL);
    qemu_console_resize(rae3_con, RAE3_LCD_W, RAE3_LCD_H);
    m = g_new(MemoryRegion, 1);
    memory_region_init_io(m, NULL, &rae3_kbd_ops, NULL, "nokia9210.kbd", 0x40);
    memory_region_add_subregion_overlap(sys, 0x05013000, m, 10);
    qemu_input_handler_activate(qemu_input_handler_register(NULL, &rae3_key_handler));
    rae3_dataflash_init(sys);
    /*
     * Lids, as levels whose handlers re-enable the opposite line [V EKeyb (docs/research/rae3-keys.md), EpBus
     * binds both media-lid lines]: the Communicator's lid open (source 10 "LidOpen" high, 9 low; GPIO
     * 0x05003000 bit 9 reads 0 = open), the memory-card door open (11 "MediaLidOpen" high, 12 low: no card).
     * With neither door line high the card stack waited for a door state for ever; with the door closed it
     * powered the (absent) card up, timed out, and the file server still waited for the card drive's
     * reconnect; with the door open the drive is simply not ready and the boot goes on [V runs]. With a card
     * (mmc=FILE) the door is closed (12 high) and the card answers (nokia9210_mmc.h).
     */
    rae3_set_source(10, true);
    rae3_card_init(rae3_mmc_file);              /* the card door (11 / 12), sources 28 / 30 */
    m = g_new(MemoryRegion, 1);
    memory_region_init_io(m, NULL, &rae3_mmc_ops, NULL, "nokia9210.mmc", 0x100);
    memory_region_add_subregion_overlap(sys, 0x0500a000, m, 10);
    rae3_ctsi.t = timer_new_ns(QEMU_CLOCK_VIRTUAL, rae3_ctsi_match, NULL);
    m = g_new(MemoryRegion, 1);
    memory_region_init_io(m, NULL, &rae3_ctsi_ops, NULL, "nokia9210.ctsi", 0x30);
    memory_region_add_subregion_overlap(sys, 0x05012020, m, 10);
    m = g_new(MemoryRegion, 1);
    memory_region_init_io(m, NULL, &rae3_timer_ops, (void *)1, "nokia9210.gpt32k", 0x20);
    memory_region_add_subregion(sys, 0x05016000, m);
    rae3_ir_setup(sys);
}

/* ---- the machine -------------------------------------------------------------------------------- */

static void nokia9210_init(MachineState *machine)
{
    MemoryRegion *sys = get_system_memory();
    MemoryRegion *sram = g_new(MemoryRegion, 1);
    g_autofree char *path = NULL;
    g_autofree gchar *rom = NULL;
    gsize len;
    /* 9210i (RAE-5): the 0xFE0800-byte image needs an 8 MB bank 1 [copy of the RAE-3 board, unverified] */
    bool is_i = !strcmp(object_get_typename(OBJECT(machine)), MACHINE_TYPE_NAME("nokia9210i"));

    rae3_is_i = is_i;
    uint64_t bank1_size = is_i ? 8 * MiB : RAE3_BANK1_SIZE;

    if (!rae3_dir) {
        error_report("nokia9210: give the images with -M nokia9210,ppm=eka1/rae3/core (ROM.bin)");
        exit(1);
    }
    path = g_build_filename(rae3_dir, "ROM.bin", NULL);
    if (!g_file_get_contents(path, &rom, &len, NULL) || len <= RAE3_BANK0_SIZE ||
        len > RAE3_BANK0_SIZE + bank1_size) {
        error_report("nokia9210: cannot read %s (or not an 8..12 MB core ROM)", path);
        exit(1);
    }
    ARMCPU *cpu = ARM_CPU(cpu_create(machine->cpu_type));

    if (is_i) {
        rae5_doc_patch((uint8_t *)rom);
    }
    rae3_rtc_patch_rom((uint8_t *)rom, len, is_i);

    rae3_unknown(sys, 0, 0x100000000ULL, "nokia9210.unknown", -100);
    rae3_flash(sys, RAE3_BANK0, (uint8_t *)rom, RAE3_BANK0_SIZE, RAE3_BANK0_SIZE, 0x8864, "nokia9210.flash0");
    rae3_flash(sys, RAE3_BANK1, (uint8_t *)rom + RAE3_BANK0_SIZE, len - RAE3_BANK0_SIZE, bank1_size,
               0x8864, "nokia9210.flash1");
    /*
     * H-rae3-cs2: the ROM's upper part (offset 0x800000..) is at 0x02000000 + its offset: the kernel's page
     * table maps VA 0x50BCF000 to 0x023CF000 [V gva2gpa], and the flash file's records for ROM 0x9D0100..
     * carry bus address 0x021D0100.. [V]; chip select 1 holds the same bytes so that any split the
     * bootstrap's bank sizing makes still finds ROM offset X at base + X [I]. Chip select 2 is 8 MB: the
     * cellular side's PMM sits at its top (VA 0x5A040000 = 0x023F0000, then 0x02400000..) [V gva2gpa]. (An empty chip select 2 had
     * to read as a floating data bus for the bootstrap's bank test 0x500006F0: the instruction word after
     * the load; with a chip there the test passes.)
     */
    if (!is_i) {        /* RAE-5: chip select 2 is a device (address-line test + ID 0x30 at 0x02002000), not ROM */
        rae3_flash(sys, 0x02000000, (uint8_t *)rom + RAE3_BANK0_SIZE, len - RAE3_BANK0_SIZE, 8 * MiB,
                   0x8896, "nokia9210.flash2");
    }
    memory_region_add_subregion(sys, RAE3_RAM_BASE, machine->ram);
    /* the DSP API RAM; the bootstrap runs code from it (MMU off), so it is RAM-like I/O plus the stand-in */
    memory_region_init_io(sram, NULL, &rae3_api_ops, NULL, "nokia9210.dsp-api", RAE3_SRAM_SIZE);
    memory_region_add_subregion(sys, RAE3_SRAM_BASE, sram);
    rae3_soc_init(sys, cpu);
    rae3_ccont_attach(sys);
    if (is_i) {
        rae5_doc_init(sys);
    }
}

static char *rae3_get_ppm(Object *obj, Error **errp)
{
    return g_strdup(rae3_dir ? rae3_dir : "");
}

static void rae3_set_ppm(Object *obj, const char *value, Error **errp)
{
    g_free(rae3_dir);
    rae3_dir = g_strdup(value);
}

static char *rae3_get_flash(Object *obj, Error **errp)
{
    return g_strdup(rae3_flash_file ? rae3_flash_file : "");
}

static void rae3_set_flash(Object *obj, const char *value, Error **errp)
{
    g_free(rae3_flash_file);
    rae3_flash_file = *value ? g_strdup(value) : NULL;
}

static char *rae3_get_irda(Object *obj, Error **errp)
{
    return g_strdup(rae3_irda_spec ? rae3_irda_spec : "");
}

static void rae3_set_irda(Object *obj, const char *value, Error **errp)
{
    g_free(rae3_irda_spec);
    rae3_irda_spec = *value ? g_strdup(value) : NULL;
}

static char *rae3_get_mmc(Object *obj, Error **errp)
{
    return g_strdup(rae3_mmc_file ? rae3_mmc_file : "");
}

static void rae3_set_mmc(Object *obj, const char *value, Error **errp)
{
    g_free(rae3_mmc_file);
    rae3_mmc_file = *value ? g_strdup(value) : NULL;
}

static void nokia9210_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    object_class_property_add_str(oc, "ppm", rae3_get_ppm, rae3_set_ppm);
    object_class_property_add_str(oc, "flash", rae3_get_flash, rae3_set_flash);
    object_class_property_set_description(oc, "flash", "the DataFlash (C:), kept across boots");
    object_class_property_add_str(oc, "mmc", rae3_get_mmc, rae3_set_mmc);
    object_class_property_set_description(oc, "mmc", "the memory card image (D:; eka1/tools/ngage_card.py)");
    object_class_property_set_description(oc, "ppm", "eka1/rae3/core (ROM.bin)");
    object_class_property_add_str(oc, "irda", rae3_get_irda, rae3_set_irda);
    object_class_property_set_description(oc, "irda", "the IR link on the board's own UDP socket: "
                                          "udp:HOST:PORT@[LHOST]:LPORT (else QEMU's 2nd serial port)");
    mc->desc = "Nokia 9210 Communicator (RAE-3, Series 80 1st, Symbian 6.0 EKA1) bring-up board";
    mc->init = nokia9210_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("ti925t");
    mc->default_ram_size = 16 * MiB;        /* the bootstrap stacks at 0x03FFFFF0 and sizes RAM by 0x03800000 [V run] */
    mc->default_ram_id = "nokia9210.sdram";
}

static const TypeInfo nokia9210_type = {
    .name = MACHINE_TYPE_NAME("nokia9210"),
    .parent = TYPE_MACHINE,
    .class_init = nokia9210_class_init,
    .interfaces = arm_machine_interfaces,
};

static void nokia9210i_class_init(ObjectClass *oc, const void *data)
{
    nokia9210_class_init(oc, data);
    MACHINE_CLASS(oc)->desc = "Nokia 9210i Communicator (RAE-5, Series 80 1st, Symbian 6.0 EKA1) bring-up board";
    object_class_property_set_description(oc, "ppm", "eka1/rae5/core (ROM.bin)");
}

static const TypeInfo nokia9210i_type = {
    .name = MACHINE_TYPE_NAME("nokia9210i"),
    .parent = TYPE_MACHINE,
    .class_init = nokia9210i_class_init,
    .interfaces = arm_machine_interfaces,
};

static void nokia9210_register(void)
{
    type_register_static(&nokia9210_type);
    type_register_static(&nokia9210i_type);
}

type_init(nokia9210_register)

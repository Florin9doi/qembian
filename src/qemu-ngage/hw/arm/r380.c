/*
 * Ericsson R380 (EPOC Release 5, EKA1) bring-up board: -M r380.
 * docs/devices/ericsson-r380/bring-up.md has the evidence for every value here ([V] read in the phone's code or
 * seen in a run, [I] inferred). The SoC has no public datasheet: the board is modelled from the phone's own code.
 *
 *   CPU         ARMv4 with an ARM710/720T-style MMU [I: the kernel's only cp15 operations are c3 (domains),
 *               c5 (flush TLB), c6 (purge TLB entry) and c7 (flush cache); no c1/c2 write in the image]. QEMU's
 *               ti925t stands in.
 *   0x00000000  internal RAM: the bootstrap's stack (0x3F0) and its warm-reset magic at 0x3F8/0x3FC [V 0x110..0x140]
 *   0x000C0000  the ASIC's registers [V bootstrap 0x390.., 16-bit block at 0xC0300..0xC0332]
 *   0x00100000  display memory [V run]
 *   0x00800000  flash: the EPOC image (the .flp's load address; the image computes its base from the PC) [V]
 *   0x01000000  RAM, 8 MB (the bootstrap records base 0x01000000 and size 0x800000 [V 0x194..0x1BC])
 *   0x80000000+ the same bus: address bit 31 is not decoded (the bootstrap jumps from 0x008003C4 to 0x808003CC with
 *               the MMU off, and the ROM is linked at 0x80800000, RAM at 0x81000000) [I]
 *   everything else: a catch-all that logs ("r380: R/W addr size value pc") and keeps written values.
 * Options: -M r380,rom=DIR[,ose=FILE][,lfs=FILE] (or -bios DIR/ROM.bin, isi=FILE, flash=FILE: ngage_sess.py's names)  DIR = eka1/r380 (ROM.bin: eka1/tools/r380_flp_decrypt.py); FILE = the GSM
 *          side's OSE reply table (src/qemu-ngage/r380-ose-replies.txt, r380_gsm.c); lfs FILE = C:'s flash, kept
 *          across boots (r380_lfs.c)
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
#include "system/reset.h"
#include "target/arm/cpu.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "system/system.h"
#include "r380_gsm.h"
#include "r380_uart.h"
#include "r380_lfs.h"
#include "r380_lfs_core.h"

void r380_lcd_new(hwaddr base);   /* r380_lcd.c */
#include "r380_input.h"
uint16_t r380_input_port(uint16_t stored);                   /* r380_input.c */
void r380_input_init(MachineState *machine, MemoryRegion *bus);

#define R380_SRAM_BASE   0x00000000u
#define R380_SRAM_SIZE   (64 * KiB)            /* [I] the bootstrap uses 0..0x400 */
#define R380_IO_BASE     0x000C0000u
#define R380_FLASH_BASE  0x00800000u
#define R380_FLASH_SIZE  (8 * MiB)
#define R380_RAM_BASE    0x01000000u
#define R380_VRAM_BASE   0x00100000u           /* the display's memory: rows of 0x5A bytes (360 pixels, 2 bpp [I])
                                                * at a stride of 0x100 [V run: the clear loop at 0x81034E10] */
#define R380_VRAM_SIZE   (128 * KiB)          /* 0x11FF00: a grey-level table [I run] */
#define R380_BUS_SIZE    0x80000000ull         /* bit 31 not decoded [I] */

static char *r380_dir;
static char *r380_lfs;   /* -M r380,lfs=FILE: the file-system flash's backing file (r380_lfs.c) */
static char *r380_ose;   /* -M r380,ose=FILE: the GSM side's OSE reply table (r380_gsm.c) */

/* ---- catch-all for unmodelled addresses ---------------------------------------------------------- */

typedef struct {
    MemoryRegion mr;
    hwaddr base;
    GHashTable *mem;
    GHashTable *seen;
} R380Unknown;

static uint32_t r380_pc(void)
{
    return current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0;
}

static void r380_unknown_log(R380Unknown *u, hwaddr addr, bool wr, uint64_t val, unsigned size)
{
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    guint n = GPOINTER_TO_UINT(g_hash_table_lookup(u->seen, k));

    if (n < 16) {
        g_hash_table_insert(u->seen, k, GUINT_TO_POINTER(n + 1));
        qemu_log_mask(LOG_UNIMP, "r380: %s %08" HWADDR_PRIx " %u %08" PRIx64 " pc=%08x%s\n",
                      wr ? "W" : "R", u->base + addr, size, val, r380_pc(),
                      n + 1 == 16 ? " (further accesses not logged)" : "");
    }
}

/*
 * 0xC0400: a free-running counter in bits 0..23 [V accessor 0x80806EA8 masks 0xFF000000]; the bootstrap waits
 * for it to pass 65 after starting the clocks (0x8080040C) [V]. 32768 Hz [I].
 */
static uint32_t r380_counter(void)
{
    return (uint32_t)muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), 32768, NANOSECONDS_PER_SECOND) & 0xffffff;
}

/* Start/busy bits that the hardware clears when done: they read back as 0 at once. */
static const struct { uint32_t addr, bits; } r380_selfclear[] = {
    { 0x000C0300, 0x0003 },     /* bootstrap 0x80800480/0x808004A8: SDRAM controller commands (bit 1, then bit 0;
                                 * timing 0x2405 in 0xC0330, refresh 400 in 0xC0306 [I]), polled until clear [V] */
};

static uint64_t r380_unknown_read(void *opaque, hwaddr addr, unsigned size)
{
    R380Unknown *u = opaque;
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, GUINT_TO_POINTER((guint)(addr & ~3u))));

    if (u->base + (addr & ~3u) == R380_PORT_IN) {
        w = (w & 0xffff0000u) | r380_input_port(w & 0xffff);   /* the flip's pin (r380_input.c) */
    }
    if (u->base + (addr & ~3u) == 0x000C0400u) {
        w = (w & 0xff000000u) | r380_counter();
    }
    if ((u->base + (addr & ~3u)) >= 0x000C0410u && (u->base + (addr & ~3u)) <= 0x000C0418u) {
        void r380_timer_ack(uint32_t addr);
        r380_timer_ack(u->base + (addr & ~3u));
    }
    for (unsigned i = 0; i < ARRAY_SIZE(r380_selfclear); i++) {
        if (r380_selfclear[i].addr == u->base + (addr & ~3u)) {
            w &= ~r380_selfclear[i].bits;
        }
    }
    uint64_t v = (w >> ((addr & 3) * 8)) & (size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1);

    r380_unknown_log(u, addr, false, v, size);
    return v;
}

static void r380_unknown_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    R380Unknown *u = opaque;
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, k));
    unsigned sh = (addr & 3) * 8;
    uint32_t mask = size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1) << sh;

    w = (w & ~mask) | (((uint32_t)val << sh) & mask);
    g_hash_table_insert(u->mem, k, GUINT_TO_POINTER(w));
    r380_unknown_log(u, addr, true, val, size);
    if (u->base + (addr & ~3u) == 0x000C041Cu) {
        void r380_oneshot_write(uint16_t v);
        r380_oneshot_write(w & 0xffff);
    }
    if ((u->base + (addr & ~3u)) >= 0x000C0410u && (u->base + (addr & ~3u)) <= 0x000C0418u) {
        void r380_timer_write(uint32_t addr, uint8_t v);
        r380_timer_write(u->base + (addr & ~3u), w & 0xff);
    }
}

static const MemoryRegionOps r380_unknown_ops = {
    .read = r380_unknown_read,
    .write = r380_unknown_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void r380_unknown(MemoryRegion *bus, hwaddr base, uint64_t size, const char *name, int prio)
{
    R380Unknown *u = g_new0(R380Unknown, 1);

    u->base = base;
    u->mem = g_hash_table_new(g_direct_hash, g_direct_equal);
    u->seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    memory_region_init_io(&u->mr, NULL, &r380_unknown_ops, u, name, size);
    memory_region_add_subregion_overlap(bus, base, &u->mr, prio);
}

/* ---- interrupt controller (0xC0200) and timer A ----------------------------------------------------- */

/*
 * [V] the ASIC layer's accessors (ROM 0x808075C8..0x808077FC, copied to RAM 0x81003E78..):
 *   +0x00 enable mask (read-modify-write set/clear)
 *   +0x04 read: raw status (tst); write: a mask [I: clears latched (edge) sources]
 *   +0x08 pending, the dispatcher (0x808076BC) serves (pending & ~+0x14) lowest bit first
 *   +0x0C, +0x10 per-line trigger type (two bits, set by 0x80807720) [I: +0x0C bit = edge]
 *   +0x14 FIQ select
 * Lines: see the timers below.
 */
static struct {
    uint32_t enable, latched, level, type0, type1, fiqsel;
    qemu_irq irq, fiq;
} r380_ic;

/*
 * External pins (the flip, PENIRQ: r380_input.h): a line driven by a pin is asserted while the pin is at the level
 * its trigger type selects (+0x0C bit set = active high, clear = active low [I]).
 */
static uint32_t r380_pin_lines, r380_pins;

static uint32_t r380_ic_pinlevel(void)
{
    uint32_t v = 0;

    for (unsigned l = 0; l < 32; l++) {
        if ((r380_pin_lines >> l) & 1) {
            v |= (uint32_t)r380_pin_asserted((r380_ic.type0 >> l) & 1, (r380_pins >> l) & 1) << l;
        }
    }
    return v;
}

static void r380_ic_update(void)
{
    uint32_t pend = (r380_ic.latched | r380_ic.level | r380_ic_pinlevel()) & r380_ic.enable;

    qemu_set_irq(r380_ic.irq, !!(pend & ~r380_ic.fiqsel));
    qemu_set_irq(r380_ic.fiq, !!(pend & r380_ic.fiqsel));
}

static void r380_ic_set_level(void *opaque, int line, int level)
{
    if (level) {
        r380_ic.level |= 1u << line;
    } else {
        r380_ic.level &= ~(1u << line);
    }
    r380_ic_update();
}

static void r380_ic_raise(unsigned line)
{
    r380_ic.latched |= 1u << line;
    r380_ic_update();
}

void r380_ic_pin(unsigned line, bool level);
void r380_ic_pin(unsigned line, bool level)
{
    r380_pin_lines |= 1u << line;
    r380_pins = (r380_pins & ~(1u << line)) | (uint32_t)level << line;
    r380_ic_update();
}

/* a latched (edge) source: raise, or lower when the device is acknowledged */
void r380_ic_pulse(unsigned line, bool raise);
void r380_ic_pulse(unsigned line, bool raise)
{
    if (raise) {
        r380_ic.latched |= 1u << line;
    } else {
        r380_ic.latched &= ~(1u << line);
    }
    r380_ic_update();
}

/*
 * Three timers, each a control byte with an enable bit and a clock select [V accessors ROM 0x80806EF4..0x80807054]:
 *   A 0xC0410: select bits 0-4, enable bit 5; B 0xC0414: select bits 0-1, enable bit 2;
 *   C 0xC0418: select bits 0-2, enable bit 3.
 * Lines [I run order]: A = bit 1 (configured right before 0xC0410 = 0x0F), C = bit 3 (enabled at init with
 * 0xC0418 = 0x08: the system tick), B = bit 2. Periods: C 64 Hz [I: EPOC's 1/64 s tick]; A and B unknown.
 */
#define R380_TICK_HZ 64

typedef struct {
    uint32_t addr;
    uint8_t enable_bit, line;
    QEMUTimer *t;
    uint8_t ctl;
} R380Timer;

static R380Timer r380_timers[3] = {
    { 0x000C0410u, 0x20, 1 }, { 0x000C0414u, 0x04, 2 }, { 0x000C0418u, 0x08, 3 },
};

static void r380_timer_fire(void *opaque)
{
    R380Timer *t = opaque;

    if (t->ctl & t->enable_bit) {
        r380_ic_raise(t->line);
        timer_mod(t->t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND / R380_TICK_HZ);
    }
}

/*
 * A timer's interrupt is acknowledged by reading its control byte: the tick handler (0x81001D58) does an ldrb of
 * 0xC0418 and drops the value [V]; the kernel never writes the controller's +0x04 [V run].
 */
void r380_timer_ack(uint32_t addr);
void r380_timer_ack(uint32_t addr)
{
    for (unsigned i = 0; i < ARRAY_SIZE(r380_timers); i++) {
        if (r380_timers[i].addr == addr && (r380_ic.latched & (1u << r380_timers[i].line))) {
            r380_ic.latched &= ~(1u << r380_timers[i].line);
            r380_ic_update();
        }
    }
}

/*
 * The "OneShot" timer (interrupt line 4, the kernel's name table): a 16-bit down-counter at 0xC041C [V kernel
 * 0x81003A64 start (strh count), 0x81003A74 stop (strh 0)]. The count is microseconds * 203 / 1000 (0x810024C0:
 * 500 us -> 0x65), so it counts at about 203 kHz [V; I: 13 MHz / 64]. Its interrupt handler (0x81002508) stops
 * it, runs the callback and starts it again: a write acknowledges the interrupt [V]. medint.pdd polls the flash
 * with it every 500 us while it programs or erases (0x8088E614 -> 0x8100247C) [V].
 */
#define R380_ONESHOT_HZ 203125
#define R380_ONESHOT_LINE 4
static QEMUTimer *r380_oneshot;

static void r380_oneshot_fire(void *opaque)
{
    r380_ic_raise(R380_ONESHOT_LINE);
}

void r380_oneshot_write(uint16_t v);
void r380_oneshot_write(uint16_t v)
{
    r380_ic.latched &= ~(1u << R380_ONESHOT_LINE);
    r380_ic_update();
    if (v) {
        timer_mod(r380_oneshot, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  muldiv64(v, NANOSECONDS_PER_SECOND, R380_ONESHOT_HZ));
    } else {
        timer_del(r380_oneshot);
    }
}

void r380_timer_write(uint32_t addr, uint8_t v);
void r380_timer_write(uint32_t addr, uint8_t v)
{
    for (unsigned i = 0; i < ARRAY_SIZE(r380_timers); i++) {
        R380Timer *t = &r380_timers[i];
        bool was;

        if (t->addr != addr) {
            continue;
        }
        was = t->ctl & t->enable_bit;
        t->ctl = v;
        if ((v & t->enable_bit) && !was) {
            qemu_log_mask(LOG_UNIMP, "r380: timer %c on (ctl %02x) pc=%08x\n", 'A' + i, v, r380_pc());
            timer_mod(t->t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND / R380_TICK_HZ);
        } else if (!(v & t->enable_bit)) {
            timer_del(t->t);
        }
    }
}

static uint64_t r380_ic_read(void *opaque, hwaddr a, unsigned size)
{
    uint32_t v = 0;

    switch (a & ~3u) {
    case 0x00: v = r380_ic.enable; break;
    case 0x04: v = r380_ic.latched | r380_ic.level | r380_ic_pinlevel(); break;
    case 0x08: v = (r380_ic.latched | r380_ic.level | r380_ic_pinlevel()) & r380_ic.enable; break;
    case 0x0c: v = r380_ic.type0; break;
    case 0x10: v = r380_ic.type1; break;
    case 0x14: v = r380_ic.fiqsel; break;
    }
    return v;
}

static void r380_ic_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    if (getenv("R380_ICLOG")) {
        qemu_log("r380: ic W +%02x %08" PRIx64 " pc=%08x\n", (unsigned)a, v, r380_pc());
    }
    switch (a & ~3u) {
    case 0x00: r380_ic.enable = v; break;
    case 0x04: r380_ic.latched &= ~(uint32_t)v; break;
    case 0x0c: r380_ic.type0 = v; break;
    case 0x10: r380_ic.type1 = v; break;
    case 0x14: r380_ic.fiqsel = v; break;
    default:
        qemu_log_mask(LOG_UNIMP, "r380: W ic+%02x %08" PRIx64 " pc=%08x\n", (unsigned)a, v, r380_pc());
    }
    r380_ic_update();
}

static const MemoryRegionOps r380_ic_ops = {
    .read = r380_ic_read,
    .write = r380_ic_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- board ---------------------------------------------------------------------------------------- */

static void r380_cpu_reset(void *opaque)
{
    ARMCPU *cpu = opaque;

    cpu_reset(CPU(cpu));
    /* whatever runs before the image (a boot block, not in the .flp) hands over at its first word [I] */
    cpu->env.regs[15] = R380_FLASH_BASE;
}

static void r380_init(MachineState *machine)
{
    MemoryRegion *sys = get_system_memory();
    MemoryRegion *bus = g_new(MemoryRegion, 1);
    MemoryRegion *lo = g_new(MemoryRegion, 1), *hi = g_new(MemoryRegion, 1);
    MemoryRegion *flash = g_new(MemoryRegion, 1), *sram = g_new(MemoryRegion, 1);
    g_autofree char *path = NULL;
    g_autofree gchar *rom = NULL;
    gsize len;
    ARMCPU *cpu;

    if (r380_dir) {
        path = g_build_filename(r380_dir, "ROM.bin", NULL);
    } else if (machine->firmware) {
        path = g_strdup(machine->firmware);     /* -bios ROM.bin (as eka1/tools/ngage_sess.py starts every board) */
    } else {
        error_report("r380: give the image with -M r380,rom=eka1/r380 or -bios eka1/r380/ROM.bin");
        exit(1);
    }
    if (!g_file_get_contents(path, &rom, &len, NULL) || len != R380_FLASH_SIZE) {
        error_report("r380: cannot read %s (or not the 8 MB image)", path);
        exit(1);
    }
    cpu = ARM_CPU(cpu_create(machine->cpu_type));

    memory_region_init(bus, NULL, "r380.bus", R380_BUS_SIZE);
    r380_unknown(bus, 0, R380_BUS_SIZE, "r380.unknown", -100);
    memory_region_init_ram(sram, NULL, "r380.sram", R380_SRAM_SIZE, &error_fatal);
    memory_region_add_subregion(bus, R380_SRAM_BASE, sram);
    memory_region_init_rom(flash, NULL, "r380.flash", R380_FLASH_SIZE, &error_fatal);
    memcpy(memory_region_get_ram_ptr(flash), rom, len);
    memory_region_add_subregion(bus, R380_FLASH_BASE, flash);
    /* the file system's part of the flash (C:), writable with the flash's commands, above the ROM part */
    r380_lfs_new(bus, (const uint8_t *)rom + (R380_LFS_BASE - R380_FLASH_BASE), r380_lfs);
    memory_region_add_subregion(bus, R380_RAM_BASE, machine->ram);
    {
        MemoryRegion *vram = g_new(MemoryRegion, 1);

        memory_region_init_ram(vram, NULL, "r380.vram", R380_VRAM_SIZE, &error_fatal);
        memory_region_add_subregion(bus, R380_VRAM_BASE, vram);
        r380_lcd_new(R380_VRAM_BASE);
    }

    memory_region_init_alias(lo, NULL, "r380.bus-lo", bus, 0, R380_BUS_SIZE);
    memory_region_init_alias(hi, NULL, "r380.bus-hi", bus, 0, R380_BUS_SIZE);
    memory_region_add_subregion(sys, 0, lo);
    memory_region_add_subregion(sys, 0x80000000u, hi);

    {
        MemoryRegion *ic = g_new(MemoryRegion, 1);

        memory_region_init_io(ic, NULL, &r380_ic_ops, NULL, "r380.intc", 0x20);
        memory_region_add_subregion(bus, 0x000C0200u, ic);
        r380_ic.irq = qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_IRQ);
        r380_ic.fiq = qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_FIQ);
        for (unsigned i = 0; i < ARRAY_SIZE(r380_timers); i++) {
            r380_timers[i].t = timer_new_ns(QEMU_CLOCK_VIRTUAL, r380_timer_fire, &r380_timers[i]);
        }
        r380_oneshot = timer_new_ns(QEMU_CLOCK_VIRTUAL, r380_oneshot_fire, NULL);
    }
    /*
     * UARTs: 16550 registers with 64-byte FIFOs (r380_uart.c), five ports at 0xC0500..0xC0580. Interrupts: the kernel names its lines in
     * registration order (0x81002530: Watchdog, Timer1, Timer2, Timer3, OneShot, Uart1..Uart5, ...), so port i
     * ("Uart<i+1>", the link driver binds "Uart1" for 0xC0500 [V elhdrv 0x808B3A00]) is line 5 + i [V].
     * Port 0 is the GSM link: the board's stand-in for the GSM side (r380_gsm.c) unless R380_GSM=off, which
     * gives it QEMU's first serial port instead. Ports 1..4 = QEMU's serial ports 1..4.
     */
    for (int i = 0; i < 5; i++) {
        Chardev *chr = serial_hd(i);
        const char *gsm = getenv("R380_GSM");
        if (i == 0 && !(gsm && !strcmp(gsm, "off"))) {
            chr = r380_gsm_new(r380_ose);
        }
        r380_uart_new(bus, 0x000C0500u + i * 0x20, qemu_allocate_irq(r380_ic_set_level, NULL, 5 + i), chr);
    }
    r380_input_init(machine, bus);
    qemu_register_reset(r380_cpu_reset, cpu);
}

static char *r380_get_rom(Object *obj, Error **errp)
{
    return g_strdup(r380_dir ? r380_dir : "");
}

static void r380_set_rom(Object *obj, const char *value, Error **errp)
{
    g_free(r380_dir);
    r380_dir = g_strdup(value);
}

static char *r380_get_ose(Object *obj, Error **errp)
{
    return g_strdup(r380_ose ? r380_ose : "");
}

static void r380_set_ose(Object *obj, const char *value, Error **errp)
{
    g_free(r380_ose);
    r380_ose = *value ? g_strdup(value) : NULL;
}

static char *r380_get_lfs(Object *obj, Error **errp)
{
    return g_strdup(r380_lfs ? r380_lfs : "");
}

static void r380_set_lfs(Object *obj, const char *value, Error **errp)
{
    g_free(r380_lfs);
    r380_lfs = *value ? g_strdup(value) : NULL;
}

static void r380_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    object_class_property_add_str(oc, "rom", r380_get_rom, r380_set_rom);
    object_class_property_set_description(oc, "rom", "eka1/r380 (ROM.bin)");
    object_class_property_add_str(oc, "ose", r380_get_ose, r380_set_ose);
    object_class_property_add_str(oc, "lfs", r380_get_lfs, r380_set_lfs);
    /* the names eka1/tools/ngage_sess.py gives every board: flash = the kept storage, isi = the modem's table */
    object_class_property_add_str(oc, "flash", r380_get_lfs, r380_set_lfs);
    object_class_property_add_str(oc, "isi", r380_get_ose, r380_set_ose);
    object_class_property_set_description(oc, "lfs", "the file-system flash (C:) backing file, kept across boots");
    object_class_property_set_description(oc, "ose", "the GSM side's OSE reply table (src/qemu-ngage/r380-ose-replies.txt)");
    mc->desc = "Ericsson R380 (EPOC Release 5, EKA1) bring-up board";
    mc->init = r380_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("ti925t");
    mc->default_ram_size = 8 * MiB;
    mc->default_ram_id = "r380.ram";
}

static const TypeInfo r380_type = {
    .name = MACHINE_TYPE_NAME("r380"),
    .parent = TYPE_MACHINE,
    .class_init = r380_class_init,
    .interfaces = arm_machine_interfaces,
};

static void r380_register(void)
{
    type_register_static(&r380_type);
}

type_init(r380_register)

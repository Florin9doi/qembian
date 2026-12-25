/*
 * Nokia 5500 (RM-86, S60 3rd Edition, Symbian 9.1) low-level board: -M nokia5500.
 *
 * The phone's flash runs unmodified: Nokia's loader (NOLO), its own EKA2 kernel, drivers and the modem software
 * (ISASW), which this one-CPU phone runs inside the same kernel ("partner OS", sisa.ext). The chip is Nokia's
 * RAPGSM ("thunder"); no datasheet: every register is modelled from the phone's code. [V] = read there or seen in a
 * run, [I] = inferred. docs/devices/nokia-5500-rm86/bring-up.md has the evidence.
 *
 *   CPU         ARM926EJ-S
 *   0x00000000  NOR chip 0 (32 MB), 0x04000000 NOR chip 1 (32 MB): one image file, C: is in chip 1
 *   0x08000000  internal SRAM
 *   0x10000000  SDRAM
 *   0x20000000  peripherals; 0x20100000 the XTI trace port
 *   0x40000000  interrupt controller
 *   0xffff0000  boot ROM (not dumped: nokia5500_bootrom[] stands in for the two services the phone calls)
 *
 * -M nokia5500,flash=FILE   FILE = the 96 MB NOR image (eka1/tools/rm86_nor.py), written back as the phone writes it
 *   [,nor=FACTORY]           FILE is made from this image when it does not exist
 * -M nokiae50: the Nokia E50 (RM-170), the same chip with one NOR chip and a OneNAND at 0x04000000, a 240 x 320 panel and
 * its own keypad (ThPhone below); docs/devices/nokia-e50-rm170/bring-up.md. FILE = eka1/tools/rm170_flash.py's.
 * Environment (debugging): RM86_XTI=FILE raw trace port writes; -d unimp logs unmodelled registers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/cutils.h"
#include "qemu/timer.h"
#include "qemu/host-utils.h"
#include "qapi/error.h"
#include "hw/arm/machines-qom.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/qdev.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "system/rtc.h"
#include "target/arm/cpu.h"
#include "ui/console.h"
#include "ui/input.h"
#include "standard-headers/linux/input.h"
#include "nokian800_onenand.h"
#include "nokia6630_keys.h"
#include "nokia5500_e62_kbd.h"

#define TH_CHIP_SIZE    (32 * MiB)
#define TH_BANK         (256 * KiB)     /* unit of the read-while-write model, see TH_FLASH below */
#define TH_SRAM_BASE    0x08000000u
#define TH_SDRAM_BASE   0x10000000u
#define TH_NOLO_ENTRY   0x00000a90u     /* image header 0x6c0 + its entry word (+0x148) 0x3d0 [V] */

static void e62_nand_irq(void *opaque, int n, int level);

/* what differs between the phones */
typedef struct {
    const char *name, *tool;
    off_t file_size;                    /* 5500: physical 0..0x06000000, 0x02000000..0x04000000 unused */
    unsigned nor_chips;                 /* one: a OneNAND is on the second chip select, after the NOR in the file */
    uint16_t nor_id;                    /* the NOR's device ID; 0: 0x2208 */
    unsigned lcd_w, lcd_h;
    uint8_t rows, cols, row[7], col[7]; /* keypad lines; key = its row * cols + its column */
    uint32_t inputs;                    /* other input lines that read high */
    const struct ThKey { int qcode; uint8_t key; } *keys;
    unsigned nkeys;
    uint8_t i2c_id;                     /* the I2C controllers' version; 0: 0x36 */
    uint16_t bsi;                       /* the battery-type resistor, as Retu's ADC reads it */
    bool lcd_tagged;                    /* the display's older serial controller, see lcd_tagged_write */
    bool e62_kbd;                       /* the keys are behind the I2C controller */
} ThPhone;
static const ThPhone *th;

static char *th_flash_file, *th_nor_file;
static ARMCPU *th_cpu;

static uint32_t th_pc(void)
{
    return current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0;
}

#define th_log(...) qemu_log_mask(LOG_UNIMP, "n5500: " __VA_ARGS__)

/* ---- interrupt controller, 0x40000000 (karap.dll) ------------------------------------------------- */
/*
 * +0x04 on; +0x08 lowest pending enabled line, -1 none; +0x0c enable n; +0x10 disable n (-1 all); +0x20 select n,
 * +0x24 its configuration; +0x48/+0x50 the same as +0x08/+0x10 for FIQ; +0x88 one level deeper, +0x8c one level
 * up, +0x90 the level [V]. No interrupt reaches the CPU while the level is not 0: the kernel's IRQ entry skips its own
 * handlers then, so one taken by the modem software's locks came back for ever [V run].
 * Lines are levels: each source lowers its own.
 */
#define TH_NIRQ 0x100
static struct {
    MemoryRegion mr;
    bool on;
    uint32_t sel, depth, regs[0x40];
    uint8_t enabled[TH_NIRQ], level[TH_NIRQ];
    uint32_t config[TH_NIRQ];
    qemu_irq cpu_irq;
} intc;

static int intc_next(void)
{
    for (int n = 0; n < TH_NIRQ; n++) {
        if (intc.level[n] && intc.enabled[n]) {
            return n;
        }
    }
    return -1;
}

static void intc_update(void)
{
    qemu_set_irq(intc.cpu_irq, intc.on && !intc.depth && intc_next() >= 0);
}

static void th_irq(unsigned n, bool level)
{
    if (intc.level[n] != level) {
        intc.level[n] = level;
        intc_update();
    }
}

static uint64_t intc_read(void *opaque, hwaddr a, unsigned size)
{
    switch (a) {
    case 0x08:
        return (uint32_t)intc_next();
    case 0x48:
        return 0xffffffffu;
    case 0x24:
        return intc.config[intc.sel & 0xff];
    case 0x2c:
        return intc.level[intc.sel & 0xff];
    case 0x90:
        return intc.depth;
    }
    return a < sizeof intc.regs ? intc.regs[a / 4] : 0;
}

static void intc_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    if (a < sizeof intc.regs) {
        intc.regs[a / 4] = v;
    }
    switch (a) {
    case 0x04:
        intc.on = v & 1;
        break;
    case 0x0c:
        if (v < TH_NIRQ) {
            if (!intc.enabled[v]) {
                th_log("irq %#x enabled pc=%08x\n", (unsigned)v, th_pc());
            }
            intc.enabled[v] = 1;
        }
        break;
    case 0x10:
        if (v == 0xffffffffu) {
            memset(intc.enabled, 0, sizeof intc.enabled);
        } else if (v < TH_NIRQ) {
            intc.enabled[v] = 0;
        }
        break;
    case 0x20:
        intc.sel = v;
        break;
    case 0x24:
        intc.config[intc.sel & 0xff] = v;
        break;
    case 0x88:
        intc.depth++;
        break;
    case 0x8c:
        intc.depth -= intc.depth > 0;
        break;
    case 0x90:
        intc.depth = v;
        break;
    }
    intc_update();
}

static const MemoryRegionOps intc_ops = {
    .read = intc_read,
    .write = intc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- timers ---------------------------------------------------------------------------------------- */
/*
 * Two blocks of five down-counters: 0x20040100 (8192 Hz, lines 0x2a..0x2e: the modem's OS timer is counter 2, the
 * kernel's long sleep counter 3) and
 * 0x20040180 (9.6 MHz, lines 0x22..0x26: the kernel's 1 ms tick is counter 1, reload 9600; the modem's hal_timer
 * counter 2) [V: tick; I: the other lines, from the spacing]. +0x20+4n count (write = load), +0x40+4n add to the
 * running count (reads 0 once taken), +0x60+4n write pending (0). At 0 the line rises and the count goes on below
 * zero; a load or an add takes the line down, and up again when the result is already due.
 * 8192 Hz: power.dll turns counter 3 into ticks with 8192 / 9600000 (0xf8086780 on the E50) [V]; the modem's counter 2 is on
 * the same clock [I: its 245-tick sleep limit is then 30 ms]. At 32768 Hz the phone's clock ran up to four times too fast.
 */
/*
 * The kernel's tick as the CPU sees it is never more than TH_TICK_LATE overdue. Before a long sleep power.dll adds count - 211 +
 * 9600 to the sleep as an unsigned number (0xf808673c..0xf8086764 [V]); a tick later than that makes the sum wrap, and the
 * next tick came minutes later: no key, no timer until then [V run]. The chip is never that late, the emulated CPU is.
 */
#define TH_TICK_LATE    (9600 - 211)
typedef struct {
    uint32_t hz, irq;
    bool running;
    uint32_t load;
    int64_t start;
    QEMUTimer *t;
} ThCounter;

typedef struct {
    MemoryRegion mr;
    ThCounter c[5];
    uint32_t regs[0x20];
} ThTimer;

static ThTimer th_timer[2];

static int32_t counter_left(ThCounter *c)
{
    if (!c->running) {
        return 0;
    }
    return c->load - (uint32_t)muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - c->start, c->hz,
                                        NANOSECONDS_PER_SECOND);
}

static void counter_expire(void *opaque)
{
    ThCounter *c = opaque;

    th_irq(c->irq, true);
}

static void counter_arm(ThCounter *c)
{
    int32_t left = counter_left(c);

    if (left > 0) {
        th_irq(c->irq, false);
        timer_mod(c->t, c->start + muldiv64(c->load, NANOSECONDS_PER_SECOND, c->hz) + 1);
    } else {
        timer_del(c->t);
        th_irq(c->irq, true);
    }
}

static uint64_t timer_read(void *opaque, hwaddr a, unsigned size)
{
    ThTimer *t = opaque;

    if (a >= 0x20 && a < 0x34) {
        int32_t left = counter_left(&t->c[(a - 0x20) / 4]);

        return (uint32_t)(t == &th_timer[1] && a == 0x24 ? MAX(left, -TH_TICK_LATE) : left);
    }
    if (a >= 0x40 && a < 0x74) {
        return 0;
    }
    return t->regs[a / 4];
}

static void timer_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    ThTimer *t = opaque;

    t->regs[a / 4] = v;
    if (a >= 0x20 && a < 0x34) {
        ThCounter *c = &t->c[(a - 0x20) / 4];

        c->load = v;
        c->start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        c->running = v != 0;                    /* 0 = stopped [I]: the kernel zeroes all of them at start */
        if (c->running) {
            counter_arm(c);
        } else {
            timer_del(c->t);
            th_irq(c->irq, false);
        }
    } else if (a >= 0x40 && a < 0x54) {
        ThCounter *c = &t->c[(a - 0x40) / 4];

        if (c->running) {
            uint32_t left = counter_left(c);

            /* rebase now and then, so that load (32 bits) and the elapsed count never wrap; the remainder of the
             * current count step is kept by moving start on a whole number of steps */
            if ((int32_t)left > -0x1000000) {
                uint64_t done = c->load - left;

                c->start += muldiv64(done, NANOSECONDS_PER_SECOND, c->hz);
                c->load = left + (uint32_t)v;
            } else {
                c->start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
                c->load = v;
            }
            counter_arm(c);
        }
    }
}

static const MemoryRegionOps timer_ops = {
    .read = timer_read,
    .write = timer_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void th_timer_init(ThTimer *t, MemoryRegion *sys, hwaddr base, uint32_t hz, uint32_t irq)
{
    for (int i = 0; i < 5; i++) {
        t->c[i].hz = hz;
        t->c[i].irq = irq + i;
        t->c[i].t = timer_new_ns(QEMU_CLOCK_VIRTUAL, counter_expire, &t->c[i]);
    }
    memory_region_init_io(&t->mr, NULL, &timer_ops, t, "n5500.timer", 0x80);
    memory_region_add_subregion_overlap(sys, base, &t->mr, 2);
}

/* ---- the power chip on the CBUS (0x20030700) ------------------------------------------------------- */
/*
 * +0x18 read command (device << 6 | register | 0x20), +0x1c write command, +0x20 data, +0x08 busy (0) [V NOLO].
 * Device 1 is Retu (clock, ADC, interrupts, watchdog), device 2 a second chip whose ID NOLO checks: (id >> 8 & 15)
 * == 3 with id >> 4 & 15 == 4 and id & 15 == 1 is accepted [V NOLO].
 */
static struct {
    MemoryRegion mr;
    uint16_t reg[8][32];
    uint32_t regs[0x20];
    QEMUTimer *sim;
    char *keep_file;
    struct { uint16_t reg5, reg6; uint32_t day0; } keep;
} cbus;

/*
 * What Retu's backup battery keeps while the phone is off, in FLASH.retu: registers 5 (0x3d in its low bits = "clock
 * kept") and 6, of which ISASW stores a fingerprint in flash; if they do not match it, it asks for the date and time
 * again [V N95 docs/research/n95-cmt-emulation.md 10, V run here]. day0 = the host day the clock's day count starts at.
 */
static uint32_t retu_day(void)
{
    struct tm tm;

    qemu_get_timedate(&tm, 0);
    return mktimegm(&tm) / 86400;
}

static void retu_keep_load(const char *flash)
{
    g_autofree char *d = NULL;
    gsize n;

    cbus.keep_file = g_strconcat(flash, ".retu", NULL);
    if (g_file_get_contents(cbus.keep_file, &d, &n, NULL) && n == sizeof cbus.keep) {
        memcpy(&cbus.keep, d, n);
    } else {
        cbus.keep.reg5 = 0x007d;                /* the N95's [I here] */
        cbus.keep.day0 = retu_day();
    }
    cbus.reg[1][5] = cbus.keep.reg5;
    cbus.reg[1][6] = cbus.keep.reg6;
}

static void retu_keep_save(void)
{
    cbus.keep.reg5 = cbus.reg[1][5];
    cbus.keep.reg6 = cbus.reg[1][6];
    g_file_set_contents(cbus.keep_file, (char *)&cbus.keep, sizeof cbus.keep, NULL);
}

/* Retu's interrupts: status 1 (write 1 to clear), mask 2 (1 = off), on pin 10 = line 0xd8 [V ISASW: 0xd8 is set up
 * between its accesses to these two registers; the second chip's (mask 2.03) is 0xd9] */
static void retu_irq(void)
{
    th_irq(0xd8, cbus.reg[1][1] & ~cbus.reg[1][2]);
}

static void retu_event(unsigned bit)
{
    cbus.reg[1][1] |= 1u << bit;
    retu_irq();
}

/* the SIM timer (count in 0x1d, started by bit 3 of 0x1c) ran out: no answer from the card (as the N95's modem) [I] */
static void retu_sim_timeout(void *opaque)
{
    retu_event(10);
}

static uint16_t retu_read(unsigned r)
{
    if (r == 3 || r == 4) {                     /* clock: 3 = days << 8 | seconds, 4 = hours << 8 | minutes [V 0xf814fd48] */
        struct tm tm;

        qemu_get_timedate(&tm, 0);
        return r == 3 ? ((retu_day() - cbus.keep.day0) & 0xff) << 8 | tm.tm_sec : tm.tm_hour << 8 | tm.tm_min;
    }
    if (r == 8) {   /* ADC: channel << 10 | 10-bit value: 1 the battery type (bsi), 8 its voltage (3954 mV), 12 the clock's backup battery;
                     * the N95's values (tools/cmt/n95-cmt.map) [I here] */
        static const uint16_t adc[32] = { [8] = 0x200, [12] = 0x3a0 };
        unsigned ch = cbus.reg[1][8] >> 10 & 31;
        return ch << 10 | (ch == 1 ? (th->bsi ? th->bsi : 0x200) : adc[ch]);
    }
    return cbus.reg[1][r];
}

static uint64_t cbus_read(void *opaque, hwaddr a, unsigned size)
{
    return a == 0x08 ? 0 : cbus.regs[a / 4];
}

static void cbus_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    unsigned dev = v >> 6 & 7, r = v & 31;

    cbus.regs[a / 4] = v;
    if (a == 0x18) {
        cbus.regs[8] = dev == 1 ? retu_read(r) : cbus.reg[dev][r];
        if (r != 8 && r != 9) {
            th_log("cbus R %u.%02x -> %04x pc=%08x\n", dev, r, cbus.regs[8], th_pc());
        }
    } else if (a == 0x1c) {
        uint16_t d = cbus.regs[8];

        if (r != 8 && r != 9) {
            th_log("cbus W %u.%02x = %04x pc=%08x\n", dev, r, d, th_pc());
        }
        if (dev == 1 && r == 1) {
            cbus.reg[1][1] &= ~d;
            retu_irq();
        } else if (r != 0) {
            cbus.reg[dev][r] = d;
            if (dev == 1 && (r == 5 || r == 6)) {
                retu_keep_save();
            }
        }
        if (dev == 1 && r == 2) {
            retu_irq();
        } else if (dev == 1 && r == 0x1c) {
            if ((d & 8) && cbus.reg[1][0x1d]) {
                timer_mod(cbus.sim, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)
                          + muldiv64(cbus.reg[1][0x1d], NANOSECONDS_PER_SECOND, 32768));
            } else if (!(d & 8)) {
                timer_del(cbus.sim);
            }
        }
    }
}

static const MemoryRegionOps cbus_ops = {
    .read = cbus_read,
    .write = cbus_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- DMA, 0x20040780 (dma.dll) ---------------------------------------------------------------------- */
/*
 * Channels 0..5, registers at +0x480 + 0x400 n: +0x00 reads 0x6e after a reset (2) [V, else fault "DMAPSL"]; +0x08
 * control: 2 = go, 0 = stop (reads 0 when stopped); +0x0c / +0x10 bytes (left aligned) already in the packer and their
 * bits; +0x14 source, +0x18 its step, +0x1c its width in bits; +0x20 destination, +0x24 step, +0x28 width; +0x2c
 * count - 1. Request line in +0x88 + 4 n. Done = line n. Channels 6..9 are byte streams, registers at base + 4 n:
 * +0x1cc0 control (1 memory to device, 2 device to memory), +0x1dc0 width in bytes, +0x1e40 device, +0x1e80 memory,
 * +0x1d00 count, request in +0xa0 [V].
 * A channel moves one element per ready request; a request is a device's (th_dreq[]) or always ready to be written.
 */
#define TH_DMA_BASE 0x20040780u
static struct {
    MemoryRegion mr;
    uint32_t regs[0x2000 / 4];
    struct { bool on; uint32_t left, src, dst; uint64_t pack; unsigned bits; } ch[10];
    bool busy;
} dma;

static uint8_t th_dreq[64];             /* request lines: 0 = not modelled, 1 = idle, 2 = ready */

#define DREG(c, o) dma.regs[(0x480 + 0x400 * (c) + (o)) / 4]
#define SREG(c, o) dma.regs[((o) + 4 * (c)) / 4]

static bool dma_ready(uint32_t req, bool to_dev, bool dev)
{
    if (!dev || req >= ARRAY_SIZE(th_dreq)) {
        return true;
    }
    return th_dreq[req] == 2 || (th_dreq[req] == 0 && to_dev);
}

static uint32_t dma_rd(uint32_t a, unsigned n)
{
    uint8_t b[4] = { 0 };

    address_space_read(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED, b, n);
    return ldl_le_p(b);
}

static void dma_wr(uint32_t a, uint32_t v, unsigned n)
{
    uint8_t b[4];

    stl_le_p(b, v);
    address_space_write(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED, b, n);
}

static void dma_run(int c)
{
    if (c < 6) {
        uint32_t req = dma.regs[(0x88 + 4 * c) / 4] & 0xff;
        uint32_t sstep = DREG(c, 0x18), dstep = DREG(c, 0x24);
        unsigned sw = DREG(c, 0x1c) / 8, dw = DREG(c, 0x28) / 8;

        if (!sw || !dw || sw > 4 || dw > 4) {
            th_log("dma %d: widths %u %u\n", c, sw, dw);
            sw = dw = 1;
        }
        /* the count is in units of the narrower side [V 0xf8151cec] */
        while (dma.ch[c].on && dma.ch[c].left && dma_ready(req, dstep == 0, sstep == 0 || dstep == 0)) {
            while (dma.ch[c].bits < dw * 8 && dma.ch[c].left) {
                dma.ch[c].pack |= (uint64_t)dma_rd(dma.ch[c].src, sw) << dma.ch[c].bits;
                dma.ch[c].bits += sw * 8;
                dma.ch[c].src += sstep;
                if (sw <= dw) {
                    dma.ch[c].left--;
                }
                if (sw > dw) {
                    break;
                }
            }
            while (dma.ch[c].bits >= dw * 8 || (dma.ch[c].bits && !dma.ch[c].left)) {
                unsigned n = MIN(dw, dma.ch[c].bits / 8);

                dma_wr(dma.ch[c].dst, dma.ch[c].pack, n);
                dma.ch[c].pack >>= n * 8;
                dma.ch[c].bits -= n * 8;
                dma.ch[c].dst += dstep;
                if (sw > dw && dma.ch[c].left && --dma.ch[c].left == 0) {
                    dma.ch[c].bits = 0;
                }
            }
        }
    } else {
        uint32_t req = SREG(c, 0xa0) & 0xff, w = MIN(MAX(SREG(c, 0x1dc0), 1), 4);
        bool out = SREG(c, 0x1cc0) == 1;

        while (dma.ch[c].on && dma.ch[c].left && dma_ready(req, out, true)) {
            dma_wr(dma.ch[c].dst, dma_rd(dma.ch[c].src, w), w);
            *(out ? &dma.ch[c].src : &dma.ch[c].dst) += w;
            dma.ch[c].left--;
        }
    }
    if (dma.ch[c].on && !dma.ch[c].left) {
        dma.ch[c].on = false;
        if (c < 6) {
            DREG(c, 8) = 0;
        } else {
            SREG(c, 0x1cc0) = 0;
        }
        th_irq(c, true);
    }
}

/* a device's request line changed */
G_GNUC_UNUSED static void th_dma_request(unsigned req, bool ready)
{
    th_dreq[req] = 1 + ready;
    if (!ready || dma.busy) {
        return;
    }
    dma.busy = true;
    for (int c = 0; c < 10; c++) {
        if (dma.ch[c].on) {
            dma_run(c);
        }
    }
    dma.busy = false;
}

static uint64_t dma_read(void *opaque, hwaddr a, unsigned size)
{
    for (int c = 0; c < 6; c++) {
        if (a == 0x480 + 0x400 * c) {
            return 0x6e;
        }
        if (a == 0x4ac + 0x400 * c) {
            return dma.ch[c].left - 1;
        }
    }
    if (a >= 0x1ce8 + 24 && a < 0x1ce8 + 40) {
        return dma.ch[(a - 0x1ce8) / 4].left;
    }
    if (a == 0x1c98) {
        return 0;
    }
    return dma.regs[a / 4];
}

static void dma_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    dma.regs[a / 4] = v;
    for (int c = 0; c < 10; c++) {
        if (a != (c < 6 ? 0x488 + 0x400 * c : 0x1cc0 + 4 * c)) {
            continue;
        }
        th_irq(c, false);
        dma.ch[c].on = v != 0;
        if (!v) {
            continue;
        }
        if (c < 6) {
            dma.ch[c].left = DREG(c, 0x2c) + 1;
            dma.ch[c].src = DREG(c, 0x14);
            dma.ch[c].dst = DREG(c, 0x20);
            dma.ch[c].bits = DREG(c, 0x10);
            dma.ch[c].pack = dma.ch[c].bits ? DREG(c, 0x0c) >> (32 - dma.ch[c].bits) : 0;
            DREG(c, 0x10) = 0;
        } else {
            dma.ch[c].left = SREG(c, 0x1d00);
            dma.ch[c].src = SREG(c, v == 1 ? 0x1e80 : 0x1e40);
            dma.ch[c].dst = SREG(c, v == 1 ? 0x1e40 : 0x1e80);
        }
        th_log("dma %d: %08x -> %08x x %u request %u\n", c, dma.ch[c].src, dma.ch[c].dst, dma.ch[c].left,
               (c < 6 ? dma.regs[(0x88 + 4 * c) / 4] : SREG(c, 0xa0)) & 0xff);
        if (!dma.busy) {
            dma.busy = true;
            dma_run(c);
            dma.busy = false;
        }
    }
}

static const MemoryRegionOps dma_ops = {
    .read = dma_read,
    .write = dma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- I2C, 0x20032200 (modem software) and 0x20032300 (i2c.dll) --------------------------------------- */
/*
 * TI's OMAP2 controller: IE +0x04, STAT +0x08 (AL 0, NACK 1, ARDY 2, RRDY 3, XRDY 4, single byte 15), SYSS +0x10,
 * CNT +0x18, DATA +0x1c (two bytes a time, low first), CON +0x24 (STT 0, STP 1, TRX 9, MST 10), SA +0x2c [V i2c.dll].
 * Slaves are plain register files (first byte written = the register); any other address does not answer.
 */
typedef struct {
    uint8_t addr, reg, regs[256];
    bool stream;                                /* no register byte, from 0 */
    uint8_t (*rx)(void);                        /* a device that is no register file */
} ThI2cDev;
typedef struct {
    MemoryRegion mr;
    uint32_t irq, regs[0x20], stat, left;
    bool active, moved, first;
    ThI2cDev *dev, devs[4];
    QEMUTimer *nack;
} ThI2c;

static ThI2c th_i2c[2];

#define I2CR(b, o) (b)->regs[(o) / 4]

static void i2c_update(ThI2c *b)
{
    th_irq(b->irq, (b->stat & 7) || (b->stat & I2CR(b, 4) & 0x18));
}

static void i2c_nack(void *opaque)
{
    ThI2c *b = opaque;

    b->stat |= 6;
    i2c_update(b);
}

static void i2c_start(ThI2c *b)
{
    b->dev = NULL;
    for (int i = 0; i < ARRAY_SIZE(b->devs); i++) {
        if (b->devs[i].addr && b->devs[i].addr == (I2CR(b, 0x2c) & 0x7f)) {
            b->dev = &b->devs[i];
        }
    }
    b->left = MAX(I2CR(b, 0x18) & 0xffff, 1);
    I2CR(b, 0x24) &= ~1u;
    if (!b->dev) {                              /* no answer: a bus time after the start */
        th_log("i2c %d: no device at %02x\n", (int)(b - th_i2c), I2CR(b, 0x2c) & 0x7f);
        b->active = false;
        I2CR(b, 0x24) &= ~3u;
        timer_mod(b->nack, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20 * SCALE_US);
        return;
    }
    b->active = true;
    b->first = !b->dev->stream;
    if (b->dev->stream) {
        b->dev->reg = 0;
    }
    b->moved = false;
    b->stat |= I2CR(b, 0x24) & 0x200 ? 0x10 : 0x08;
    i2c_update(b);
}

static void i2c_next(ThI2c *b)
{
    if (!b->active || (b->stat & 0x18)) {
        return;
    }
    if (!b->left) {
        b->stat |= 4;
        I2CR(b, 0x24) &= ~3u;
        b->active = false;
    } else if (b->moved) {
        b->stat |= I2CR(b, 0x24) & 0x200 ? 0x10 : 0x08;
        b->moved = false;
    }
    i2c_update(b);
}

static uint64_t i2c_read(void *opaque, hwaddr a, unsigned size)
{
    ThI2c *b = opaque;
    uint32_t v = 0;

    switch (a) {
    case 0x00:
        return th->i2c_id ? th->i2c_id : 0x36;
    case 0x08:
        return b->stat | (b->active && b->left == 1 && (b->stat & 8) ? 0x8000 : 0);
    case 0x10:
        return 1;
    case 0x1c:
        for (int i = 0; i < 2 && b->active && b->left && !(I2CR(b, 0x24) & 0x200); i++) {
            v |= (b->dev->rx ? b->dev->rx() : b->dev->regs[b->dev->reg++]) << 8 * i;
            b->left--;
            b->moved = true;
        }
        i2c_next(b);
        return v;
    }
    return a < sizeof b->regs ? b->regs[a / 4] : 0;
}

static void i2c_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    ThI2c *b = opaque;

    if (a < sizeof b->regs) {
        b->regs[a / 4] = v;
    }
    if (a == 0x04) {
        i2c_update(b);
    } else if (a == 0x08) {
        b->stat &= ~v;
        i2c_update(b);
        i2c_next(b);
    } else if (a == 0x1c) {
        for (int i = 0; i < 2 && b->active && b->left && (I2CR(b, 0x24) & 0x200); i++) {
            uint8_t byte = v >> 8 * i;

            if (b->first) {
                b->dev->reg = byte;
                b->first = false;
            } else {
                th_log("i2c %d: %02x.%02x = %02x\n", (int)(b - th_i2c), b->dev->addr, b->dev->reg, byte);
                b->dev->regs[b->dev->reg++] = byte;
            }
            b->left--;
            b->moved = true;
        }
        i2c_next(b);
    } else if (a == 0x24) {
        if ((v & 0x401) == 0x401) {
            i2c_start(b);
        } else if (v & 2) {
            I2CR(b, 0x24) &= ~2u;
        }
    }
}

static const MemoryRegionOps i2c_ops = {
    .read = i2c_read,
    .write = i2c_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void th_i2c_init(ThI2c *b, MemoryRegion *sys, hwaddr base, uint32_t irq)
{
    b->irq = irq;
    b->nack = timer_new_ns(QEMU_CLOCK_VIRTUAL, i2c_nack, b);
    memory_region_init_io(&b->mr, NULL, &i2c_ops, b, "n5500.i2c", 0x80);
    memory_region_add_subregion_overlap(sys, base, &b->mr, 2);
}

/* ---- display, 0x20022200 (d_display.ldd): serial controller and panel ------------------------------- */
/*
 * +0x04 control: 0x89940000 | bytes - 1 sends, 0x29f40000 receives; +0x08 configuration and status (4 = room, 8 = idle);
 * +0x10 pixels (DMA request 9) and bytes read; +0x1c bit 18 = parameter, clear = command, low bits = bytes - 1; +0x20 the
 * command or parameter [V]. The panel takes MIPI DCS commands, 208 x 208 (E50: 240 x 320); pixel format 5 = 16 bits, 6 = 18 bits.
 */
#define LCD_W   (th->lcd_w)
#define LCD_H   (th->lcd_h)

static struct {
    MemoryRegion mr;
    uint32_t regs[0x10], fb[240 * 320], pack;
    uint8_t cmd, par[8], fmt, npack, madctl;
    unsigned n, x, y, x0, x1, y0, y1, rd;
    bool on, awake, dirty, partial, idle, tear;
    QemuConsole *con;
} lcd = { .fmt = 5 };

static void lcd_pixel(uint32_t rgb)
{
    if (lcd.x < LCD_W && lcd.y < LCD_H) {
        lcd.fb[lcd.y * LCD_W + lcd.x] = rgb;
    }
    if (++lcd.x > lcd.x1) {
        lcd.x = lcd.x0;
        if (++lcd.y > lcd.y1) {
            lcd.y = lcd.y0;
        }
    }
    lcd.dirty = true;
}

static void lcd_pixels(uint32_t v, unsigned size)
{
    if (lcd.cmd != 0x2c && lcd.cmd != 0x3c) {
        return;
    }
    if (lcd.fmt == 5) {
        for (unsigned i = 0; i < size / 2; i++, v >>= 16) {
            uint32_t r = v >> 11 & 31, g = v >> 5 & 63, b = v & 31;

            lcd_pixel((r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | b << 3 | b >> 2);
        }
        return;
    }
    if (size == 4) {                            /* 0x00RRGGBB, one word a pixel [V: 43264 words a frame] */
        lcd_pixel(v & 0xffffff);
        return;
    }
    for (unsigned i = 0; i < size; i++, v >>= 8) {      /* three bytes a pixel [I] */
        lcd.pack = lcd.pack << 8 | (v & 0xff);
        if (++lcd.npack == 3) {
            lcd_pixel(lcd.pack & 0xffffff);
            lcd.npack = 0;
        }
    }
}

static void lcd_command(uint8_t c)
{
    static uint8_t seen[256];

    if (seen[c] < 4) {
        seen[c]++;
        th_log("lcd command %02x\n", c);
    }
    lcd.cmd = c;
    lcd.n = lcd.rd = lcd.npack = 0;
    switch (c) {
    case 0x01:
        lcd.on = lcd.awake = lcd.partial = lcd.idle = lcd.tear = false;
        lcd.madctl = 0;
        break;
    case 0x10:
    case 0x11:
        lcd.awake = c & 1;
        break;
    case 0x28:
    case 0x29:
        lcd.on = c & 1;
        break;
    case 0x12:
    case 0x13:
        lcd.partial = c == 0x12;
        break;
    case 0x34:
    case 0x35:
        lcd.tear = c & 1;
        break;
    case 0x38:
    case 0x39:
        lcd.idle = c & 1;
        break;
    case 0x2c:
        lcd.x = lcd.x0;
        lcd.y = lcd.y0;
        break;
    }
    lcd.dirty = true;
}

static void lcd_param(uint8_t v)
{
    if (lcd.cmd == 0x3a && lcd.n == 0) {
        lcd.fmt = v & 7;
        th_log("lcd format %u\n", lcd.fmt);
    }
    if (lcd.cmd == 0x36 && lcd.n == 0) {
        lcd.madctl = v;
    }
    if (lcd.n < sizeof lcd.par) {
        lcd.par[lcd.n] = v;
    }
    if (++lcd.n == 4 && (lcd.cmd == 0x2a || lcd.cmd == 0x2b)) {
        unsigned a = lcd.par[0] << 8 | lcd.par[1], b = lcd.par[2] << 8 | lcd.par[3];

        if (lcd.cmd == 0x2a) {
            lcd.x0 = a;
            lcd.x1 = b;
        } else {
            lcd.y0 = a;
            lcd.y1 = b;
        }
    }
    if (lcd.n == 8 && lcd.cmd == 0x32) {        /* 3250: the window in one command, y0 x0 y1 x1 [V: 0 0 207 175] */
        lcd.y0 = lduw_be_p(lcd.par);
        lcd.x0 = lduw_be_p(lcd.par + 2);
        lcd.y1 = lduw_be_p(lcd.par + 4);
        lcd.x1 = lduw_be_p(lcd.par + 6);
    }
}

/*
 * 3250 (lcd.ldd 0xf8062bbc..): everything goes through +0x10. +0x04 tells what: bits 0-17 bytes - 1, bit 18 a parameter
 * (clear = a command), bit 31 pixels by DMA, 0x07740000 receives [V run]. The driver writes a word a pixel
 * (0xffRRGGBB); the controller packs them into three bytes, through its table in +0x0c / +0x14.
 */
static void lcd_tagged_write(uint32_t v, unsigned size)
{
    if (!(lcd.regs[1] & 0x40000)) {
        lcd_command(v);
    } else if (lcd.cmd == 0x2c) {
        lcd_pixels(v, size);
    } else {
        for (int i = 0; i < size && lcd.n <= (lcd.regs[1] & 0x3ffff); i++) {
            lcd_param(v >> 8 * i);
        }
    }
}

/*
 * Command 0x09, the DCS display status. The driver reads it every few seconds and compares it with what it has set up
 * (0xf8198754, expected value 0xf81980a4 [V]); on a difference, or bit 31 clear, it sets the panel up again: the
 * screen went black every few seconds while this read 0.
 */
static uint32_t lcd_status(void)
{
    return (lcd.awake ? 0x80020000u : 0) | (uint32_t)(lcd.madctl >> 1) << 24 | (uint32_t)lcd.fmt << 20
        | (lcd.idle ? 0x80000 : 0) | (lcd.partial ? 0x40000 : 0x10000) | (lcd.on ? 0x400 : 0) | (lcd.tear ? 0x200 : 0);
}

static uint64_t lcd_read(void *opaque, hwaddr a, unsigned size)
{
    static const uint8_t id[4] = { 0x00, 0x83, 0x00, 0x00 };    /* one of the two panels the driver tells apart */

    switch (a) {
    case 0x08:
        return lcd.regs[2] | 0xc;
    case 0x10:
        if (lcd.cmd == 0x09 && lcd.rd < 5) {    /* a dummy byte, then the four of the status, high first */
            unsigned i = lcd.rd++;

            return i ? extract32(lcd_status(), (4 - i) * 8, 8) : 0;
        }
        return lcd.cmd == 0x04 && lcd.rd < 4 ? id[lcd.rd++] : 0;
    }
    return a < sizeof lcd.regs ? lcd.regs[a / 4] : 0;
}

static void lcd_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    if (a < sizeof lcd.regs) {
        lcd.regs[a / 4] = v;
    }
    if (a == 0x10 && th->lcd_tagged) {
        lcd_tagged_write(v, size);
    } else if (a == 0x10) {
        lcd_pixels(v, size);
    } else if (a == 0x20) {
        if (lcd.regs[7] & 0x40000) {
            for (int i = 0; i <= (lcd.regs[7] & 3); i++) {
                lcd_param(v >> 8 * i);
            }
        } else {
            lcd_command(v);
        }
    }
}

static const MemoryRegionOps lcd_ops = {
    .read = lcd_read,
    .write = lcd_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void lcd_invalidate(void *opaque)
{
    lcd.dirty = true;
}

static bool lcd_update(void *opaque)
{
    DisplaySurface *ds = qemu_console_surface(lcd.con);

    if (!lcd.dirty || surface_bits_per_pixel(ds) != 32) {
        return true;
    }
    lcd.dirty = false;
    for (int y = 0; y < LCD_H; y++) {
        uint32_t *d = (uint32_t *)(surface_data(ds) + y * surface_stride(ds));

        for (int x = 0; x < LCD_W; x++) {
            d[x] = lcd.on && lcd.awake ? lcd.fb[y * LCD_W + x] : 0;
        }
    }
    qemu_console_update_full(lcd.con);
    return true;
}

static const GraphicHwOps lcd_gfx = {
    .invalidate = lcd_invalidate,
    .gfx_update = lcd_update,
};

/* ---- everything else: keeps what is written, logs the first accesses ------------------------------- */

static struct {
    MemoryRegion mr;
    GHashTable *mem, *seen;
} other;

static const struct { uint32_t addr, bits; } th_ready[] = {     /* status bits that always read as set */
    { 0x20032d20, 1 }, { 0x20032d40, 1 }, { 0x20032d60, 1 }, { 0x20032d80, 1 }, { 0x20032da0, 1 },  /* PLL lock [V] */
};

static uint32_t swirq_bits;                     /* 0x20040280: doorbell, bit b = line 0x12 + b [V: bits 12, 13] */

static void swirq_set(uint32_t bits)
{
    swirq_bits = bits;
    for (int b = 0; b < 16; b++) {
        th_irq(0x12 + b, swirq_bits >> b & 1);
    }
}

/* ---- DSP peer (a stand-in for the C55x and its program) --------------------------------------------- */
/*
 * The modem software talks to the DSP through the MCU-DSP interface of the N95 (docs/research/n95-cmt-mdi-protocol.md),
 * same rings and same entries [V ISASW 0x6330d43c..0x6330d560]: MCU -> DSP ring at SRAM + 0x3800, DSP -> MCU at
 * +0x3c00, long messages in SDRAM (DSP address = offset in SDRAM), DSP -> MCU buffers in 0x10010000..0x1008ffff.
 * Doorbell bits 0, 2 and 4 go to the DSP; 1, 3 and 5 are its interrupts. The peer starts up, gives buffers back and
 * answers from dsp_replies.
 */
#define DSP_M2D     (TH_SRAM_BASE + 0x3800)
#define DSP_D2M     (TH_SRAM_BASE + 0x3c00)
#define DSP_POOL    0x10000u
#define DSP_POOL_SZ 0x80000u

typedef struct { uint8_t res, id, rid, echo, n, data[34]; } DspReply;     /* echo: request bytes repeated first */

static const DspReply dsp_replies[] = {
    { 0xe6, 0x0d, 0x8a, 0, 6, { 0x00, 0x00, 0x02, 0x49, 0xf0, 0x00 } }, /* sleep clock measurement [V: accepted] */
    { 0xe6, 0x03, 0x82, 0, 2, { 0 } },          /* DSP self-tests, passed: the N95's answers, tools/cmt/isasw-common.map */
    { 0xeb, 0x00, 0x01, 0, 2, { 0 } },
    { 0xeb, 0x02, 0x03, 0, 2, { 0 } },
    /* MmfAudioServer's DSP control, silent: the answers of platform/isi/replies-bb5.txt and tools/cmt/isasw-common.map */
    /* four audio buffers to map: SDRAM offsets, then sizes [V aamdaif.dll 0xf84b8826, AAMdaifApi 3; a size of 0 hangs
     * AAMdaifDriver.ldd, one that is not a multiple of the stream's 5 ms unit, 0x780 at 48 kHz, wraps wrong
     * and faults: 0xf84b8d44]. 15 KB each in the 64 KB below the message pool, which nothing else uses [I: the place] */
    { 0xf3, 0x30, 0x31, 0, 34, { [2 + 6] = 0x40, [2 + 10] = 0x80, [2 + 14] = 0xc0,
                                 [18 + 2] = 0x3c, [18 + 6] = 0x3c, [18 + 10] = 0x3c, [18 + 14] = 0x3c } },
    /* stream set up: its number, status 0 (anything else calls an observer nobody set, aamdaif.dll 0xf84b8922), the
     * sample rate code [V Aamm.dll 0xf826b91e] */
    { 0xf3, 0x32, 0x33, 2, 4, { 0x00, 0x00, 0x02, 0x00 } },
    { 0xf3, 0x36, 0x37, 0, 10, { [8] = 0x02 } },
    { 0xf3, 0x3b, 0x3c, 0, 4, { 0 } },
    { 0xf3, 0x3d, 0x3e, 0, 4, { 0 } },
    { 0xf3, 0x3f, 0x40, 0, 2, { 0 } },
    { 0xf3, 0x41, 0x42, 0, 2, { 0 } },
};

static struct {
    uint32_t step, rd, wr, alloc, later;
    bool on;
    QEMUTimer *timer, *ready;
    GArray *queue;                              /* entries waiting for room in the ring */
    struct { QEMUTimer *timer; uint32_t pos; uint8_t m[14]; } play[4];
} dsp;

#define DSP_RING        0x3c00                  /* one audio buffer, as answered in F3/31 */

static uint32_t dsp_get(uint32_t a)
{
    return ldl_le_phys(&address_space_memory, a);
}

static void dsp_put(uint32_t a, uint32_t v)
{
    stl_le_phys(&address_space_memory, a, v);
}

static void dsp_raise(uint32_t bits)            /* after a while: the DSP takes its time */
{
    dsp.later |= bits;
    timer_mod(dsp.timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100 * SCALE_US);
}

static void dsp_timer(void *opaque)
{
    uint32_t b = dsp.later;

    dsp.later = 0;
    swirq_set(swirq_bits | b);
}

static void dsp_flush(void)
{
    while (dsp.queue->len >= 4 && ((dsp.wr - (dsp_get(DSP_M2D) >> 16)) & 31) < 16) {
        for (int i = 0; i < 4; i++) {
            dsp_put(DSP_D2M + 4 + (dsp.wr & 15) * 16 + 4 * i, g_array_index(dsp.queue, uint32_t, i));
        }
        g_array_remove_range(dsp.queue, 0, 4);
        dsp.wr = (dsp.wr + 1) & 31;
        dsp_put(DSP_D2M, dsp.rd << 16 | dsp.wr);
        dsp_raise(2);
    }
}

static void dsp_entry(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3)
{
    uint32_t w[4] = { w0, w1, w2, w3 };

    g_array_append_vals(dsp.queue, w, 4);
    dsp_flush();
}

static void dsp_log(const char *what, const uint8_t *m, unsigned n)
{
    g_autoptr(GString) t = g_string_new(NULL);

    for (unsigned i = 0; i < n && i < 64; i++) {
        g_string_append_printf(t, " %02x", m[i]);
    }
    th_log("dsp %s%s\n", what, t->str);
}

static void dsp_send(const uint8_t *m, unsigned n)
{
    unsigned sz = (n + 31) & ~31u;
    uint32_t a;

    if (dsp.alloc + sz > DSP_POOL_SZ) {
        dsp.alloc = 0;
    }
    a = DSP_POOL + dsp.alloc;
    dsp.alloc += sz;
    dsp_log("->", m, n);
    address_space_write(&address_space_memory, TH_SDRAM_BASE + a, MEMTXATTRS_UNSPECIFIED, m, n);
    dsp_entry(ldl_le_p(m), ldl_le_p(m + 4), 0x06000000, a);
}

static void dsp_ready(void *opaque)             /* "here is device 0x7c" */
{
    static const uint8_t alive[] = { 0x12, 0x00, 0x7c, 0xda, 0x00, 0x06, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00 };

    dsp_send(alive, sizeof alive);
}

/*
 * F3/34 "data written up to here" -> F3/35 "played up to here". The client fills what lies between its write position
 * and ours [V aamdaif.dll 0xf84b8edc], so an answer at once makes it spin until ISIMultiplexer faults: half a ring of
 * 5 ms units is played first. The samples go nowhere.
 */
static void dsp_played(void *opaque)
{
    int i = (uintptr_t)opaque;
    uint8_t a[16] = { 0x12, 0x00, 0x7c, 0xf3, 0, 10, dsp.play[i].m[7], dsp.play[i].m[6], dsp.play[i].m[8], 0x35, 0, i };

    dsp.play[i].pos = (dsp.play[i].pos + DSP_RING / 2) % DSP_RING;
    stl_be_p(a + 12, dsp.play[i].pos);
    dsp_send(a, sizeof a);
}

static void dsp_request(const uint8_t *m, unsigned n)
{
    dsp_log("<-", m, n);
    if (m[3] == 0xf3 && m[11] < ARRAY_SIZE(dsp.play)) {
        if (m[9] == 0x32) {
            timer_del(dsp.play[m[11]].timer);
            dsp.play[m[11]].pos = 0;
        } else if (m[9] == 0x34) {
            memcpy(dsp.play[m[11]].m, m, sizeof dsp.play[0].m);
            timer_mod(dsp.play[m[11]].timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20 * SCALE_MS);
        }
    }
    if (m[3] == 0xda) {
        dsp_ready(NULL);
    }
    for (int i = 0; i < ARRAY_SIZE(dsp_replies); i++) {
        const DspReply *r = &dsp_replies[i];

        if (r->res == m[3] && r->id == m[9]) {
            uint8_t a[80] = { 0x12, m[2], 0x7c, m[3], 0, 4 + r->echo + r->n, m[7], m[6], m[8], r->rid };

            memcpy(a + 10, m + 10, r->echo);
            memcpy(a + 10 + r->echo, r->data, MIN(r->n, sizeof r->data));
            dsp_send(a, 10 + r->echo + r->n);
        }
    }
}

static void dsp_ring(void)                      /* doorbell bit 0: the MCU wrote entries */
{
    while (dsp.rd != (dsp_get(DSP_M2D) & 31)) {
        uint32_t w[4];
        uint8_t m[512] = { 0 };

        for (int i = 0; i < 4; i++) {
            w[i] = dsp_get(DSP_M2D + 4 + (dsp.rd & 15) * 16 + 4 * i);
        }
        dsp.rd = (dsp.rd + 1) & 31;
        dsp_put(DSP_D2M, dsp.rd << 16 | dsp.wr);
        switch (w[2] >> 24) {
        case 0x08:                              /* 3250, E62 [V] */
        case 0x18:                              /* the MCU's configuration: the DSP reports in. 1 ms is too early
                                                 * (before the MCU's device check starts: reset 0x18), 20..400 ms work [V] */
            timer_mod(dsp.ready, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 50 * SCALE_MS);
            break;
        case 0x06: {                            /* a long message; its buffer goes back */
            unsigned n = MIN(((w[1] & 0xff) << 8 | (w[1] >> 8 & 0xff)) + 6, sizeof m);

            address_space_read(&address_space_memory, TH_SDRAM_BASE + w[3], MEMTXATTRS_UNSPECIFIED, m, n);
            dsp_entry(w[3], 0, 0x09020000, 0);
            dsp_request(m, n);
            break;
        }
        case 0x04:                              /* a short message, in the entry */
            stl_le_p(m, w[0]);
            stl_le_p(m + 4, w[1]);
            stw_le_p(m + 8, w[2]);
            stl_le_p(m + 10, w[3]);
            dsp_request(m, 14);
            break;
        case 0x09:                              /* our buffers back */
            break;
        default:
            th_log("dsp entry %08x %08x %08x %08x\n", w[0], w[1], w[2], w[3]);
        }
    }
    dsp_raise(8);
}

static void dsp_doorbell(uint32_t v)
{
    if (!dsp.on) {
        return;
    }
    if ((v & 0x10) && dsp.step < 2) {
        dsp.step++;
        dsp_raise(0x20);
    }
    if (v & 1) {
        dsp_ring();
    }
    if (v & 4) {
        dsp_flush();
    }
}

static void dsp_start(void)
{
    dsp.on = true;
    dsp.step = dsp.rd = dsp.wr = dsp.alloc = 0;
    g_array_set_size(dsp.queue, 0);
    dsp_raise(0x20);
}

static uint32_t other_get(uint32_t w)
{
    return GPOINTER_TO_UINT(g_hash_table_lookup(other.mem, GUINT_TO_POINTER(w)));
}

static void other_log(uint32_t a, bool wr, uint32_t v, unsigned size)
{
    gpointer k = GUINT_TO_POINTER((a & ~3u) | wr);
    unsigned n = GPOINTER_TO_UINT(g_hash_table_lookup(other.seen, k));

    if (n < 6) {
        g_hash_table_insert(other.seen, k, GUINT_TO_POINTER(n + 1));
        th_log("%s %08x %u %08x pc=%08x%s\n", wr ? "W" : "R", a, size, v, th_pc(), n == 5 ? " (no more)" : "");
    }
}

/*
 * Wires on the board that the modem software's start-up self-tests check; without them it reports "self-test failed"
 * (state 8) and the phone does not start. Outputs are set at 0x20031cd4 and cleared at 0x20031cd8, inputs read at
 * 0x20031dc8. Same pins and same sequences as the N95's modem (tools/cmt/n95-cmt.map, "loop") [V sequence, I wiring].
 */
static uint32_t pin_out;

static uint32_t pin_in(void)
{
    const uint16_t *r = cbus.reg[1];
    uint32_t v = 0;

    /* ear data: out 16 (or 15) -> Retu -> in 16 */
    if ((r[0x19] & 0x2000) && (((pin_out & 0x10000) && (r[0x18] & 0xf0) == 0x10 && (r[0x1a] & 0x2000))
                               || ((pin_out & 0x8000) && (r[0x18] & 0xf0) == 0x90 && (r[0x1a] & 0x1000)))) {
        v |= 0x10000;
    }
    /* SIM clock and data: out 17 -> in 17 while out 18 and Retu's SIM switch are on */
    if ((pin_out & 0x60000) == 0x60000 && (r[0x0e] & 0x2000)) {
        v |= 0x20000;
    }
    return v;
}

/*
 * Keypad: lines 0..4 driven low one at a time (or all, at rest), lines 5..10 sensed. ekeyb.dll 0xf81535c8 and
 * 0xf8152d78 [V]: +0xcf4 / +0xcf8 release / drive low, +0xd88 the levels, +0xd90 / +0xd94 interrupt enable / disable,
 * +0xda0 the latched falling edges (write 1 clears). The scan reads it both ways round: while it finds the lines
 * 0..4 of a pressed row it drives that row instead. Key = (sense - 5) * 5 + line; the scan codes are the table at 0xf8153cd5 [V].
 * E50: driven lines 4, 5, 7, 0, 12, sensed lines 1, 2, 3, 8, 9, 6, 11; key = driven * 7 + sensed, table 0xf805b7e1 [V].
 */
#define TH_IRQ_KEYS     0xc8
static const struct ThKey rm86_keys[] = {
    { Q_KEY_CODE_5, 0 }, { Q_KEY_CODE_0, 1 }, { Q_KEY_CODE_BACKSPACE, 2 }, { Q_KEY_CODE_DOWN, 3 },
    { Q_KEY_CODE_F9, 4 },                       /* 0xa3 */
    { Q_KEY_CODE_6, 5 }, { Q_KEY_CODE_KP_DIVIDE, 6 }, { Q_KEY_CODE_F8, 6 }, { Q_KEY_CODE_F4, 7 }, { Q_KEY_CODE_ESC, 7 },
    { Q_KEY_CODE_1, 10 }, { Q_KEY_CODE_7, 11 }, { Q_KEY_CODE_F1, 12 }, { Q_KEY_CODE_RIGHT, 13 },
    { Q_KEY_CODE_F10, 14 },                     /* 0xb6 */
    { Q_KEY_CODE_2, 15 }, { Q_KEY_CODE_8, 16 }, { Q_KEY_CODE_F5, 17 }, { Q_KEY_CODE_LEFT, 18 }, { Q_KEY_CODE_F6, 19 },
    { Q_KEY_CODE_3, 20 }, { Q_KEY_CODE_9, 21 }, { Q_KEY_CODE_F2, 22 }, { Q_KEY_CODE_RET, 23 }, { Q_KEY_CODE_KP_ENTER, 23 },
    { Q_KEY_CODE_F11, 24 },                     /* 0xb5 */
    { Q_KEY_CODE_4, 25 }, { Q_KEY_CODE_KP_MULTIPLY, 26 }, { Q_KEY_CODE_F7, 26 }, { Q_KEY_CODE_F3, 27 }, { Q_KEY_CODE_UP, 28 },
    { Q_KEY_CODE_F12, 29 },                     /* 0xa2 */
};
static const struct ThKey rm170_keys[] = {
    { Q_KEY_CODE_F1, 0 }, { Q_KEY_CODE_F5, 1 }, { Q_KEY_CODE_3, 2 },
    { Q_KEY_CODE_F9, 3 }, { Q_KEY_CODE_F12, 4 },    /* 0xa3, 0xa2 */
    { Q_KEY_CODE_KP_DIVIDE, 5 }, { Q_KEY_CODE_F8, 5 }, { Q_KEY_CODE_KP_MULTIPLY, 6 }, { Q_KEY_CODE_F7, 6 },
    { Q_KEY_CODE_F2, 7 }, { Q_KEY_CODE_F3, 8 }, { Q_KEY_CODE_F4, 9 }, { Q_KEY_CODE_ESC, 9 }, { Q_KEY_CODE_1, 10 },
    { Q_KEY_CODE_0, 12 }, { Q_KEY_CODE_BACKSPACE, 13 },
    { Q_KEY_CODE_F10, 16 },                         /* 0xaa */
    { Q_KEY_CODE_4, 17 }, { Q_KEY_CODE_2, 18 }, { Q_KEY_CODE_9, 19 }, { Q_KEY_CODE_F6, 20 },
    { Q_KEY_CODE_6, 24 }, { Q_KEY_CODE_8, 25 }, { Q_KEY_CODE_7, 26 }, { Q_KEY_CODE_5, 27 },
    { Q_KEY_CODE_RET, 28 }, { Q_KEY_CODE_KP_ENTER, 28 }, { Q_KEY_CODE_DOWN, 29 }, { Q_KEY_CODE_UP, 30 },
    { Q_KEY_CODE_LEFT, 31 }, { Q_KEY_CODE_RIGHT, 32 },
};
/* 3250: the 5500's lines, table at the end of ekeyb.dll [V]; F9 F11 F12 F13 = 0xb6 0xb7 0xb8 0xb9, F10 = 0xfe [I which] */
static const struct ThKey rm38_keys[] = {
    { Q_KEY_CODE_2, 0 }, { Q_KEY_CODE_5, 1 }, { Q_KEY_CODE_8, 2 }, { Q_KEY_CODE_0, 3 },
    { Q_KEY_CODE_F11, 4 }, { Q_KEY_CODE_3, 5 }, { Q_KEY_CODE_6, 6 }, { Q_KEY_CODE_9, 7 },
    { Q_KEY_CODE_KP_DIVIDE, 8 }, { Q_KEY_CODE_F8, 8 }, { Q_KEY_CODE_F12, 9 }, { Q_KEY_CODE_F1, 10 },
    { Q_KEY_CODE_F10, 11 }, { Q_KEY_CODE_F3, 12 }, { Q_KEY_CODE_F5, 13 }, { Q_KEY_CODE_UP, 15 },
    { Q_KEY_CODE_DOWN, 16 }, { Q_KEY_CODE_RET, 17 }, { Q_KEY_CODE_KP_ENTER, 17 }, { Q_KEY_CODE_LEFT, 18 },
    { Q_KEY_CODE_RIGHT, 19 }, { Q_KEY_CODE_F2, 20 }, { Q_KEY_CODE_BACKSPACE, 21 }, { Q_KEY_CODE_F4, 22 },
    { Q_KEY_CODE_ESC, 22 }, { Q_KEY_CODE_F6, 23 }, { Q_KEY_CODE_F13, 24 }, { Q_KEY_CODE_1, 25 },
    { Q_KEY_CODE_4, 26 }, { Q_KEY_CODE_7, 27 }, { Q_KEY_CODE_KP_MULTIPLY, 28 }, { Q_KEY_CODE_F7, 28 },
    { Q_KEY_CODE_F9, 29 },
};
static const ThPhone rm86 = {
    .name = "nokia5500", .tool = "rm86_nor.py", .file_size = 96 * MiB, .nor_chips = 2, .lcd_w = 208, .lcd_h = 208,
    .rows = 6, .cols = 5, .row = { 5, 6, 7, 8, 9, 10 }, .col = { 0, 1, 2, 3, 4 },
    .keys = rm86_keys, .nkeys = ARRAY_SIZE(rm86_keys),
};
#define E50_NAND_BLOCKS 1024
static const ThPhone rm170 = {
    .name = "nokiae50", .tool = "rm170_flash.py", .nor_chips = 1, .lcd_w = 240, .lcd_h = 320,
    .file_size = TH_CHIP_SIZE + (off_t)E50_NAND_BLOCKS * N800_ONENAND_PPB * N800_ONENAND_RAW,
    .rows = 5, .cols = 7, .row = { 4, 5, 7, 0, 12 }, .col = { 1, 2, 3, 8, 9, 6, 11 },
    .inputs = 1 << 10,                  /* the memory card switch: high = no card [V epbusmv.dll 0xf8094acc]; low, each
                                         * look at drive E: waited 4.5 s for the card and the start took for ever */
    .keys = rm170_keys, .nkeys = ARRAY_SIZE(rm170_keys),
};
static const ThPhone rm38 = {
    .name = "nokia3250", .tool = "rm86_nor.py", .file_size = 96 * MiB, .nor_chips = 2, .lcd_w = 176, .lcd_h = 208,
    .rows = 6, .cols = 5, .row = { 5, 6, 7, 8, 9, 10 }, .col = { 0, 1, 2, 3, 4 },
    .inputs = 1 << 14,                  /* the memory card switch, as the E62's */
    .lcd_tagged = true,
    .bsi = 0x300,                       /* its modem software takes 0x288 and up for a battery (6336f66a, 63370a24) [V] */
    .i2c_id = 0x31,                     /* it takes 0x21, 0x22, 0x31 and 0x32 (63371f84) [V] */
    .keys = rm38_keys, .nkeys = ARRAY_SIZE(rm38_keys),
};
static const ThPhone rm88 = {
    .name = "nokiae62", .tool = "rm170_flash.py", .nor_chips = 1, .lcd_w = 320, .lcd_h = 240,
    .file_size = TH_CHIP_SIZE + (off_t)E50_NAND_BLOCKS * N800_ONENAND_PPB * N800_ONENAND_RAW,
    .inputs = 1 << 14,                  /* the memory card switch [V epbusmv.dll 0xf808766c reads bit 14; I the level] */
    .e62_kbd = true,
    .nor_id = 0x22fe,                   /* the only 32 MB Samsung chip its NOLO knows (0x37cc) [V] */
};
static uint32_t th_keys_all(void)
{
    uint32_t m = th->inputs;

    for (int i = 0; i < 7; i++) {
        m |= (i < th->rows ? 1u << th->row[i] : 0) | (i < th->cols ? 1u << th->col[i] : 0);
    }
    return m;
}

static struct { uint64_t down; uint32_t drive, level, enable, status; } kp;

#define TH_IRQ_E62_KBD  0xd5            /* GPIO 17, its own interrupt [V] */
#define E62_KBD_LINE    (1u << 17)
#define E62_NAND_LINE   (1u << 0)       /* the OneNAND's INT pin: medusii.pdd waits for its rising edge after an erase [V] */
static E62Kbd e62_kbd;
static bool e62_nand_int;

static void kp_update(void)
{
    uint32_t low = (kp.drive & ~(th->e62_kbd ? E62_KBD_LINE : 0)) | (e62_kbd_line(&e62_kbd) ? 0 : E62_KBD_LINE);

    for (int k = 0; k < th->rows * th->cols; k++) {
        uint32_t s = 1u << th->row[k / th->cols], l = 1u << th->col[k % th->cols];

        if (kp.down & (1ull << k)) {
            low |= (kp.drive & s ? l : 0) | (kp.drive & l ? s : 0);
        }
    }
    low = ~low & (th_keys_all() | (th->e62_kbd ? E62_KBD_LINE : 0));
    if (th->e62_kbd) {
        low = (low & ~E62_NAND_LINE) | (e62_nand_int ? E62_NAND_LINE : 0);
        kp.status |= low & ~kp.level & E62_NAND_LINE;
        kp.status |= kp.level & ~low & ~E62_NAND_LINE;
    } else {
        kp.status |= kp.level & ~low;           /* falling edges */
    }
    kp.level = low;
    if (th->e62_kbd) {
        th_irq(TH_IRQ_E62_KBD, kp.status & kp.enable & E62_KBD_LINE);
    }
    th_irq(TH_IRQ_KEYS, kp.status & kp.enable & ~(th->e62_kbd ? E62_KBD_LINE : 0));
}

static void e62_nand_irq(void *opaque, int n, int level)
{
    e62_nand_int = level;
    kp_update();
}

static uint8_t e62_kbd_rx(void)
{
    uint8_t b = e62_kbd_get(&e62_kbd);

    kp_update();
    return b;
}

static bool kp_write(uint32_t w, uint32_t v)
{
    switch (w) {
    case 0x20031cc8:                            /* outputs high: the E62 keyboard's reset ends */
        if (!th->e62_kbd || !(v & 1 << 12)) {
            return false;
        }
        e62_kbd_reset(&e62_kbd);
        break;
    case 0x20031cf4: kp.drive &= ~v; break;
    case 0x20031cf8: kp.drive |= v; break;
    case 0x20031d90: kp.enable |= v; break;
    case 0x20031d94: kp.enable &= ~v; break;
    case 0x20031da0: kp.status &= ~v; break;
    default: return false;
    }
        kp_update();
    return true;
}

static void th_key_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    int q = qemu_input_linux_to_qcode(evt->key.key);
#define E62_QK(k) Q_KEY_CODE_##k
    static const struct { int qcode; uint8_t row, col, scan; } e62_keys[] = RM89_KEYS(E62_QK);

    for (int i = 0; th->e62_kbd && i < ARRAY_SIZE(e62_keys); i++) {
        if (e62_keys[i].qcode == q) {
            int k = e62_kbd_find(e62_keys[i].scan);

            if (k >= 0) {
                e62_kbd_key(&e62_kbd, k, evt->key.down);
            }
        }
    }
    for (int i = 0; i < th->nkeys; i++) {
        if (th->keys[i].qcode == q) {
            kp.down = evt->key.down ? kp.down | 1ull << th->keys[i].key : kp.down & ~(1ull << th->keys[i].key);
        }
    }
    kp_update();
}

static const QemuInputHandler th_key_handler = {
    .name = "Nokia 5500 / E50 keypad", .mask = INPUT_EVENT_MASK_KEY, .event = th_key_event,
};

static uint32_t reg_read(uint32_t w)
{
    uint32_t v = other_get(w);

    if (w >= 0x20040200 && w < 0x20040240) {    /* hardware semaphores: a read takes a free one (1) */
        g_hash_table_insert(other.mem, GUINT_TO_POINTER(w), GUINT_TO_POINTER(1));
        return !v;
    }
    switch (w) {
    case 0x20040280:
        return swirq_bits;
    case 0x20031cd4:
        return pin_out;
    case 0x20031d88:
        return kp.level;
    case 0x20031da0:
        return kp.status;
    case 0x20031dc8:
        return v | pin_in();
    case 0x2003200c:                            /* MBUS: the transmit level comes back inverted (same self-tests) */
        return other_get(0x20032004) & 0x40 ? v : v | 0x80;
    case 0x2004048c:                            /* finer count of the same counter [I] (used as a random salt) */
        return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 100;
    case 0x20040490:                            /* free-running 32768 Hz counter [V] */
        return muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), 32768, NANOSECONDS_PER_SECOND);
    }
    for (int i = 0; i < ARRAY_SIZE(th_ready); i++) {
        if (th_ready[i].addr == w) {
            v |= th_ready[i].bits;
        }
    }
    return v;
}

static uint64_t other_read(void *opaque, hwaddr a, unsigned size)
{
    uint32_t v = reg_read(a & ~3u) >> (a & 3) * 8;

    v &= size == 4 ? 0xffffffffu : (1u << size * 8) - 1;
    other_log(a, false, v, size);
    return v;
}

static void other_write(void *opaque, hwaddr a, uint64_t val, unsigned size)
{
    uint32_t w = a & ~3u, sh = (a & 3) * 8, m = size == 4 ? 0xffffffffu : ((1u << size * 8) - 1) << sh;
    uint32_t v = (other_get(w) & ~m) | ((uint32_t)val << sh & m);

    other_log(a, true, val, size);
    if (w >= 0x20040200 && w < 0x20040240) {
        v = 0;                                  /* any write frees the semaphore */
    }
    if (kp_write(w, val)) {
        return;
    }
    if (w == 0x20031cd4) {
        pin_out |= v;
    } else if (w == 0x20031cd8) {
        pin_out &= ~(uint32_t)val;
    }
    if (w == 0x20040284 || w == 0x20040288) {
        if (w == 0x20040284) {
            dsp_doorbell(v & 0x15);
            swirq_set(swirq_bits | (v & ~0x15u));
        } else {
            swirq_set(swirq_bits & ~v);
        }
        return;
    }
    if (w == 0x20032d18 && v == 1) {            /* the DSP out of reset [V] */
        dsp_start();
    }
    g_hash_table_insert(other.mem, GUINT_TO_POINTER(w), GUINT_TO_POINTER(v));
}

static const MemoryRegionOps other_ops = {
    .read = other_read,
    .write = other_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- XTI trace port, 0x20100000: every write to RM86_XTI ------------------------------------------- */

static MemoryRegion xti_mr;
static FILE *xti_file;

static uint64_t xti_read(void *opaque, hwaddr a, unsigned size)
{
    return 0;
}

static void xti_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    static GString *text[0x100];
    unsigned ch = a >> 12;

    if (xti_file) {
        fprintf(xti_file, "%05x %u %x %08x\n", (unsigned)a, size, (unsigned)v, th_pc());
    }
    if (size != 1 || (ch & 0xf8) != 0xe0) {
        return;
    }
    if (!text[ch]) {                            /* channels 0xe0..: Symbian's kernel trace: 0xc0, the text, 0 [V] */
        text[ch] = g_string_new(NULL);
    }
    if (v == 0) {
        th_log("trace %02x: %s\n", ch, text[ch]->str);
        g_string_truncate(text[ch], 0);
    } else if (v != 0xc0) {
        g_string_append_c(text[ch], v >= 0x20 && v < 0x7f ? v : '.');
    }
}

static const MemoryRegionOps xti_ops = {
    .read = xti_read,
    .write = xti_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- NOR flash: two 32 MB Samsung chips, AMD command set --------------------------------------------- */
/*
 * Both answer 0x00ec / 0x2208: the only 32 MB Samsung part known to NOLO, the modem software and the C: driver alike
 * (the E62's NOLO knows only 0x22fe, ThPhone.nor_id);
 * medlfs.pdd takes nothing but Samsung, and the flash files end exactly at 0x02000000 and 0x06000000 [V]. 128 KB
 * blocks, 64-byte write buffer [V medlfs table 0xf8158864].
 * Programming completes at once. An erase runs for TH_ERASE_NS: the C: driver waits to see it running (DQ7 clear, DQ3
 * set) [V 0xf8157e6c]; suspending it ends it. The chip's 2 MB read-while-write banks are modelled as 256 KB ones, so
 * that code runs from the chip it writes; software cannot tell, except by finding array data where it expects status.
 */
#define TH_ERASE_NS     (2 * SCALE_MS)
typedef struct ThChip ThChip;
typedef struct {
    MemoryRegion mr;
    ThChip *chip;
    uint8_t *mem;
    uint32_t base;                              /* physical = offset in the file */
    enum { FM_ARRAY, FM_ID, FM_CFI, FM_ERASE } mode;
    int64_t erase_end;
    uint16_t toggle;
} ThBank;

struct ThChip {
    ThBank bank[TH_CHIP_SIZE / TH_BANK];
    enum { FS_IDLE, FS_UNLOCK1, FS_UNLOCKED, FS_PROGRAM, FS_ERASE, FS_ERASE1, FS_ERASE2, FS_COUNT, FS_BUFFER } state;
    unsigned left;
};

static ThChip th_chip[2];
static int th_flash_fd = -1;

static void flash_mode(ThBank *b, int mode)
{
    b->mode = mode;
    memory_region_rom_device_set_romd(&b->mr, mode == FM_ARRAY);
}

static void flash_save(ThBank *b, uint32_t off, uint32_t len)
{
    memory_region_flush_rom_device(&b->mr, off, len);
    if (pwrite(th_flash_fd, b->mem + off, len, b->base + off) != (ssize_t)len) {
        error_report("%s: writing the flash file failed: %s", th->name, strerror(errno));
    }
}

static void flash_program(ThBank *b, uint32_t off, uint32_t v, unsigned size)
{
    for (unsigned i = 0; i < size; i++) {
        b->mem[off + i] &= v >> i * 8;
    }
    flash_save(b, off, size);
}

static void flash_reset(ThChip *c)
{
    c->state = FS_IDLE;
    for (int i = 0; i < ARRAY_SIZE(c->bank); i++) {
        if (c->bank[i].mode == FM_ID || c->bank[i].mode == FM_CFI) {
            flash_mode(&c->bank[i], FM_ARRAY);
        }
    }
}

static uint64_t flash_read(void *opaque, hwaddr a, unsigned size)
{
    ThBank *b = opaque;
    uint32_t v;

    if (b->mode == FM_ERASE && qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= b->erase_end) {
        flash_mode(b, FM_ARRAY);
    }
    switch (b->mode) {
    case FM_ID:                                 /* +0 maker, +2 part, +4 block protection: none */
        v = (a & 0xfe) == 0 ? 0x00ec : (a & 0xfe) == 2 ? (th->nor_id ? th->nor_id : 0x2208) : 0;
        break;
    case FM_ERASE:
        b->toggle ^= 0x44;
        v = 0x08 | b->toggle;
        break;
    default:
        return ldn_le_p(b->mem + a, size);
    }
    return size == 4 ? v | flash_read(b, a + 2, 2) << 16 : v;
}

static void flash_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    ThBank *b = opaque;
    ThChip *c = b->chip;
    bool a1 = (a & 0xfff) == 0xaaa, a2 = (a & 0xfff) == 0x554;

    switch (c->state) {
    case FS_PROGRAM:
        flash_program(b, a, v, size);
        c->state = FS_IDLE;
        return;
    case FS_COUNT:
        c->left = (v & 0xff) + 1;
        c->state = FS_BUFFER;
        return;
    case FS_BUFFER:
        if (c->left) {
            flash_program(b, a, v, size);
            c->left -= MIN(c->left, size / 2);
        } else {
            c->state = FS_IDLE;                 /* 0x29: go */
        }
        return;
    default:
        break;
    }
    if ((v & 0xff) == 0xf0) {
        flash_reset(c);
        return;
    }
    switch (c->state) {
    case FS_UNLOCK1:
    case FS_ERASE1:
        if (a2 && (v & 0xff) == 0x55) {
            c->state++;                         /* FS_UNLOCKED, FS_ERASE2 */
            return;
        }
        break;
    case FS_UNLOCKED:
        c->state = FS_IDLE;
        switch (v & 0xff) {
        case 0x90:
            flash_mode(b, FM_ID);
            return;
        case 0xa0:
            c->state = FS_PROGRAM;
            return;
        case 0x80:
            c->state = FS_ERASE;
            return;
        case 0x25:
            c->state = FS_COUNT;
            return;
        }
        break;
    case FS_ERASE:
        if (a1 && (v & 0xff) == 0xaa) {
            c->state = FS_ERASE1;
            return;
        }
        break;
    case FS_ERASE2:
        c->state = FS_IDLE;
        if ((v & 0xff) == 0x30) {
            uint32_t blk = a & ~(128 * KiB - 1), len = 128 * KiB;

            if (b->base + blk == (b->base & ~(TH_CHIP_SIZE - 1)) + TH_CHIP_SIZE - 128 * KiB) {
                blk = a & ~(32 * KiB - 1);      /* the last 128 KB are four 32 KB blocks [I: medlfs table, 0x8000] */
                len = 32 * KiB;
            }
            memset(b->mem + blk, 0xff, len);
            flash_save(b, blk, len);
            b->erase_end = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + TH_ERASE_NS;
            flash_mode(b, FM_ERASE);
            th_log("flash erase %08x pc=%08x\n", b->base + blk, th_pc());
            return;
        }
        break;
    case FS_IDLE:
        if (a1 && (v & 0xff) == 0xaa) {
            c->state = FS_UNLOCK1;
            return;
        }
        if ((v & 0xff) == 0xb0 && b->mode == FM_ERASE) {
            flash_mode(b, FM_ARRAY);
            return;
        }
        if ((v & 0xff) == 0x60 || (v & 0xff) == 0x30 || (v & 0xff) == 0xff || (v & 0xff) == 0x90) {
            return;                             /* block unlock, resume; NOLO tries Intel commands first [V] */
        }
        break;
    default:
        break;
    }
    c->state = FS_IDLE;
    th_log("flash command %02x at %08x pc=%08x\n", (unsigned)v, b->base + (unsigned)a, th_pc());
}

static const MemoryRegionOps flash_ops = {
    .read = flash_read,
    .write = flash_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void flash_init(MemoryRegion *sys)
{
    if (!th_flash_file) {
        error_report("%s: no flash image: -M %s,flash=FILE[,nor=FACTORY] (eka1/tools/%s makes one)", th->name, th->name,
                     th->tool);
        exit(1);
    }
    if (th_nor_file && access(th_flash_file, F_OK)) {   /* a new phone: the factory flash, a clock that lost its battery */
        g_autofree char *d = NULL, *retu = g_strconcat(th_flash_file, ".retu", NULL);
        gsize n;

        if (!g_file_get_contents(th_nor_file, &d, &n, NULL) || !g_file_set_contents(th_flash_file, d, n, NULL)) {
            error_report("%s: cannot make %s from %s", th->name, th_flash_file, th_nor_file);
            exit(1);
        }
        unlink(retu);
    }
    th_flash_fd = open(th_flash_file, O_RDWR | O_CLOEXEC);
    if (th_flash_fd < 0 || lseek(th_flash_fd, 0, SEEK_END) != th->file_size) {
        error_report("%s: %s: %s", th->name, th_flash_file, th_flash_fd < 0 ? strerror(errno) : "wrong length");
        exit(1);
    }
    for (int i = 0; i < th->nor_chips * ARRAY_SIZE(th_chip[0].bank); i++) {
        ThChip *c = &th_chip[i / ARRAY_SIZE(th_chip[0].bank)];
        ThBank *b = &c->bank[i % ARRAY_SIZE(th_chip[0].bank)];
        g_autofree char *name = g_strdup_printf("n5500.nor%03x", i);

        b->chip = c;
        b->base = (c - th_chip) * 0x04000000 + (b - c->bank) * TH_BANK;
        memory_region_init_rom_device(&b->mr, NULL, &flash_ops, b, name, TH_BANK, &error_fatal);
        b->mem = memory_region_get_ram_ptr(&b->mr);
        if (pread(th_flash_fd, b->mem, TH_BANK, b->base) != TH_BANK) {
            error_report("%s: reading %s failed", th->name, th_flash_file);
            exit(1);
        }
        memory_region_add_subregion_overlap(sys, b->base, &b->mr, 1);
    }
    if (th->nor_chips == 1) {                   /* its interrupt pin: the E50's medusii.pdd polls */
        n800_onenand_chip(E50_NAND_BLOCKS, 0x0030, TH_CHIP_SIZE);
        memory_region_add_subregion_overlap(sys, 0x04000000, n800_onenand_init(NULL, th_flash_file,
                                            th->e62_kbd ? qemu_allocate_irq(e62_nand_irq, NULL, 0) : NULL), 1);
    }
}

/* ---- boot ROM ---------------------------------------------------------------------------------------- */
/*
 * The chip's own ROM is in no firmware file. Two services are called, both as (service id, _, image header, 0) at
 * 0xffff0809 (NOLO) and 0xffff7809 (the bootstrap): the u16 at id + 14 is 0x14 (authenticate the image: 1 = good) or
 * 6 (start the image with the four words on the stack as r0-r3) [V NOLO 0x12dc, 0x1302]. Symbian's calls (second
 * argument 0x1f) come with the MMU on and a physical id pointer; they only authenticate [V]. H-5500-bootrom.
 */
static const uint16_t nokia5500_bootrom[] = {
    0x291f,             /* cmp   r1, #0x1f */
    0xd002,             /* beq   good */
    0x89c3,             /* ldrh  r3, [r0, #14] */
    0x2b06,             /* cmp   r3, #6 */
    0xd001,             /* beq   start */
    0x2001,             /* good: movs r0, #1 */
    0x4770,             /* bx    lr */
    0x23a4,             /* start: movs r3, #0xa4 */
    0x005b,             /* lsls  r3, r3, #1             (0x148: the header's entry offset) */
    0x58d3,             /* ldr   r3, [r2, r3] */
    0x18d3,             /* adds  r3, r2, r3 */
    0x469c,             /* mov   r12, r3 */
    0xbc0f,             /* pop   {r0-r3} */
    0x4760,             /* bx    r12 */
};

static void th_reset(void *opaque)
{
    cpu_reset(CPU(th_cpu));
    if (th->nor_chips == 1) {
        n800_onenand_reset();
    }
    th_cpu->env.regs[13] = TH_SRAM_BASE + 0x7ff0;
    cpu_set_pc(CPU(th_cpu), TH_NOLO_ENTRY);
}

static void th_init(MachineState *machine)
{
    MemoryRegion *sys = get_system_memory();
    MemoryRegion *sram = g_new(MemoryRegion, 1), *rom = g_new(MemoryRegion, 1);
    uint8_t *p;

    th_cpu = ARM_CPU(object_new(machine->cpu_type));
    th_cpu->ctr = 0x1d152152;                   /* 16 KB + 16 KB, 4-way, 32-byte lines, write-back class 0xe: the kernel
                                                 * checks the class (QEMU's arm926 value has 0 there) [V 0xf811bcd8;
                                                 * the sizes are I] */
    qdev_realize(DEVICE(th_cpu), NULL, &error_fatal);
    intc.cpu_irq = qdev_get_gpio_in(DEVICE(th_cpu), ARM_CPU_IRQ);
    memory_region_add_subregion(sys, TH_SDRAM_BASE, machine->ram);
    memory_region_init_ram(sram, NULL, "n5500.sram", 1 * MiB, &error_fatal);
    memory_region_add_subregion(sys, TH_SRAM_BASE, sram);
    memory_region_init_ram(rom, NULL, "n5500.bootrom", 0x10000, &error_fatal);
    p = memory_region_get_ram_ptr(rom);
    for (int i = 0; i < ARRAY_SIZE(nokia5500_bootrom); i++) {
        stw_le_p(p + 0x0808 + 2 * i, nokia5500_bootrom[i]);
        stw_le_p(p + 0x7808 + 2 * i, nokia5500_bootrom[i]);
    }
    memory_region_set_readonly(rom, true);
    memory_region_add_subregion(sys, 0xffff0000, rom);
    flash_init(sys);

    other.mem = g_hash_table_new(g_direct_hash, g_direct_equal);
    other.seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    memory_region_init_io(&other.mr, NULL, &other_ops, NULL, "n5500.other", 4 * GiB);
    memory_region_add_subregion_overlap(sys, 0, &other.mr, -10);
    memory_region_init_io(&intc.mr, NULL, &intc_ops, NULL, "n5500.intc", 0x100);
    memory_region_add_subregion_overlap(sys, 0x40000000, &intc.mr, 2);
    th_timer_init(&th_timer[0], sys, 0x20040100, 8192, 0x2a);
    th_timer_init(&th_timer[1], sys, 0x20040180, 9600000, 0x22);
    memory_region_init_io(&cbus.mr, NULL, &cbus_ops, NULL, "n5500.cbus", 0x80);
    memory_region_add_subregion_overlap(sys, 0x20030700, &cbus.mr, 2);
    cbus.sim = timer_new_ns(QEMU_CLOCK_VIRTUAL, retu_sim_timeout, NULL);
    retu_keep_load(th_flash_file);
    cbus.reg[2][0] = 0x0341;
    /* Retu, as the N95's (tools/cmt/n95-cmt.map) [I here]: 0x00 = type and revision; 0x16 status:
     * 0x2000 SIM card present, 0x400 started by the power key, 0x100 battery found, 0x20 power key released */
    cbus.reg[1][0x00] = 0x0220;
    cbus.reg[1][0x16] = 0x2520;
    memory_region_init_io(&lcd.mr, NULL, &lcd_ops, NULL, "n5500.lcd", 0x40);
    memory_region_add_subregion_overlap(sys, 0x20022200, &lcd.mr, 2);
    lcd.con = qemu_graphic_console_create(NULL, 0, &lcd_gfx, NULL);
    lcd.x1 = LCD_W - 1;
    lcd.y1 = LCD_H - 1;
    qemu_console_resize(lcd.con, LCD_W, LCD_H);
    dsp.queue = g_array_new(false, false, 4);
    dsp.timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsp_timer, NULL);
    kp.level = th_keys_all();
    qemu_input_handler_activate(qemu_input_handler_register(NULL, &th_key_handler));
    dsp.ready = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsp_ready, NULL);
    for (uintptr_t i = 0; i < ARRAY_SIZE(dsp.play); i++) {
        dsp.play[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsp_played, (void *)i);
    }
    th_i2c_init(&th_i2c[0], sys, 0x20032200, 0x7b);
    /* the FM radio: 16 bytes read or 7 written from the start; its driver (ISASW 0x63345be2) waits for ever when it
     * does not answer [V]. All zero: no station */
    th_i2c[0].devs[0] = (ThI2cDev) { .addr = 0x10, .stream = true };
    th_i2c[0].devs[1] = (ThI2cDev) { .addr = 0x11, .stream = true };
    if (th->e62_kbd) {
        th_i2c[0].devs[2] = (ThI2cDev) { .addr = 9, .stream = true, .rx = e62_kbd_rx };
    }
    th_i2c_init(&th_i2c[1], sys, 0x20032300, 0x7e);
    memory_region_init_io(&dma.mr, NULL, &dma_ops, NULL, "n5500.dma", sizeof dma.regs);
    memory_region_add_subregion_overlap(sys, TH_DMA_BASE, &dma.mr, 2);
    memory_region_init_io(&xti_mr, NULL, &xti_ops, NULL, "n5500.xti", 1 * MiB);
    memory_region_add_subregion_overlap(sys, 0x20100000, &xti_mr, 2);
    if (getenv("RM86_XTI")) {
        xti_file = fopen(getenv("RM86_XTI"), "w");
    }
    qemu_register_reset(th_reset, NULL);
}

static void nokia5500_init(MachineState *machine)
{
    th = &rm86;
    th_init(machine);
}

static void nokiae50_init(MachineState *machine)
{
    th = &rm170;
    th_init(machine);
}

static void nokia3250_init(MachineState *machine)
{
    th = &rm38;
    th_init(machine);
}

static void nokiae62_init(MachineState *machine)
{
    th = &rm88;
    th_init(machine);
}

static char *nokia5500_get_flash(Object *obj, Error **errp)
{
    return g_strdup(th_flash_file);
}

static void nokia5500_set_flash(Object *obj, const char *value, Error **errp)
{
    g_free(th_flash_file);
    th_flash_file = g_strdup(value);
}

static char *nokia5500_get_nor(Object *obj, Error **errp)
{
    return g_strdup(th_nor_file);
}

static void nokia5500_set_nor(Object *obj, const char *value, Error **errp)
{
    g_free(th_nor_file);
    th_nor_file = g_strdup(value);
}

static void nokia5500_machine_init(MachineClass *mc)
{
    mc->desc = "Nokia 5500 (RM-86, Symbian 9.1, RAPGSM)";
    mc->init = nokia5500_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926");
    mc->default_ram_size = 64 * MiB;
    mc->default_ram_id = "n5500.sdram";
    mc->ignore_memory_transaction_failures = true;
    object_class_property_add_str(OBJECT_CLASS(mc), "flash", nokia5500_get_flash, nokia5500_set_flash);
    object_class_property_add_str(OBJECT_CLASS(mc), "nor", nokia5500_get_nor, nokia5500_set_nor);
}

DEFINE_MACHINE_ARM("nokia5500", nokia5500_machine_init)

static void nokiae50_machine_init(MachineClass *mc)
{
    nokia5500_machine_init(mc);
    mc->desc = "Nokia E50 (RM-170, Symbian 9.1, RAPGSM)";
    mc->init = nokiae50_init;
}

DEFINE_MACHINE_ARM("nokiae50", nokiae50_machine_init)

static void nokia3250_machine_init(MachineClass *mc)
{
    nokia5500_machine_init(mc);
    mc->desc = "Nokia 3250 (RM-38, Symbian 9.1, RAPGSM)";
    mc->init = nokia3250_init;
}

DEFINE_MACHINE_ARM("nokia3250", nokia3250_machine_init)

static void nokiae62_machine_init(MachineClass *mc)
{
    nokia5500_machine_init(mc);
    mc->desc = "Nokia E62 (RM-88, Symbian 9.1, RAPGSM)";
    mc->init = nokiae62_init;
}

DEFINE_MACHINE_ARM("nokiae62", nokiae62_machine_init)

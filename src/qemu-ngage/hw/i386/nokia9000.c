/*
 * Nokia 9000 / 9000i Communicator (RAE-1N / RAE-1Ni) PDA side: -M nokia9000 (qemu-system-i386).
 * docs/devices/nokia-9000/bring-up.md has the evidence for every value here.
 *
 * The PDA module runs GEOS 3.0 on an x86 "E3G" chip: a 386 core with the Intel 386EX's peripheral
 * layout in the expanded I/O space (chip selects at F400, ports at F860) plus Nokia's own blocks
 * (a 6845-style LCD CRTC at F900, F300, FC00) [I: the BIOS's init table at F000:C58F]. The phone
 * (CMT) side is a separate MCU reached over a serial link; it is not emulated.
 *
 * Address bus A25:0 (64 MB), mirrored at 0xFC000000 so the reset fetch at 0xFFFFFFF0 reaches it:
 *   0x0000000  DRAM 2 MB (1M x 16) [V]; A0600-AFFFF the LCD's video buffer [V]
 *   0x0200000  DRAM roll-over: the DRAM under B0000-FFFFF (320 KB) [V]
 *   0x3A00000  "CS1" flash, 28F016SV 2 MB: user data (TrueFFS drive A:), not in the dump [V]
 *   0x3C00000  "CS0" flash, 28F016SV 2 MB: GEOS (dump bytes 0..2 MB) [V]
 *   0x3E00000  "UCS" flash, 28F016SV 2 MB: BIOS + GEOS (dump bytes 2..4 MB) [V: reset jump at its end]
 * The flash chips sit behind the chip-select unit (F400 + 8n, 386EX layout ADL/ADH/MSKL/MSKH):
 * a chip answers wherever its select matches, its own address being A20:0 (so the BIOS at chip
 * offset 0xF0000 shows at F000:0000 while the boot select still matches everything).
 *
 * The flash is the phone's own file (flash=FILE, 6 MB: CS0 chip, UCS chip, CS1 chip), made from
 * the 4 MB dump given with -bios on first use, so the user data is kept across boots.
 * In front of that (CPU addresses only): four 16 KB EMS windows at B0000/B4000/B8000/BC000, page
 * registers FC18/FC1A/FC1C/FC1E = physical address >> 14 [V: GEOS maps 0xFC0 there and reads
 * 0x3F00000 through B000:0; TrueFFS walks 0xE80.. = the CS1 chip]. Page 0: TrueFFS and the GEOS ROM
 * disk, pages 1-2: XIP, page 3: fixed GEOS XIP [V].
 * The LCD: 640 x 200, 4 bits a pixel (low nibble = left pixel, 15 = black), 320 bytes a line, at A0600 [V].
 *
 * Everything not modelled is a logging catch-all ("n9000:"), reads returning the last write.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qobject/qdict.h"
#include "hw/core/boards.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/irq.h"
#include "hw/core/cpu.h"
#include "hw/block/flash.h"
#include "hw/isa/isa.h"
#include "hw/intc/i8259.h"
#include "hw/timer/i8254.h"
#include "hw/rtc/mc146818rtc.h"
#include "hw/char/serial-isa.h"
#include "chardev/char.h"
#include "hw/i386/x86.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/runstate.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/i386/cpu.h"
#include "ui/console.h"
#include "ui/input.h"
#include "qemu/timer.h"

#define N9K_BUS_SIZE    (64 * MiB)          /* A25:0 */
#define N9K_DRAM_SIZE   (2 * MiB)
#define N9K_CHIP_SIZE   (2 * MiB)           /* 28F016SV, 16 Mbit */
#define N9K_BLOCK       (64 * KiB)
#define N9K_LCD_W       640
#define N9K_LCD_H       200

enum { CHIP_CS0, CHIP_UCS, CHIP_CS1, N9K_CHIPS };     /* order in flash=FILE */

static char *n9k_flash;             /* -M nokia9000,flash=FILE */
static char *n9k_irda;              /* -M nokia9000,irda=udp:HOST:PORT@[LHOST]:LPORT (else the 2nd -serial) */

Chardev *n9_irport_new(const char *name, const char *irda_spec, Chardev *rs232, Chardev *ir_chr,
                       bool (*ir_on)(void *), void *opaque);    /* nokia9_irport.c */

typedef struct N9kState {
    MemoryRegion bus;               /* what the CPU sees: phys + the EMS windows */
    MemoryRegion phys;              /* the 64 MB A25:0 space */
    MemoryRegion phys_alias;
    MemoryRegion dram_roll;         /* DRAM B0000-FFFFF at 0x200000 */
    MemoryRegion ems[4];            /* B0000 + 16 KB n */
    uint16_t ems_page[4];
    MemoryRegion bus_top;           /* its mirror at 0xFC000000 */
    MemoryRegion *chip[N9K_CHIPS];  /* the flash arrays (pflash_cfi01) */
    /* chip-select unit: 8 register sets of 4 words at F400 + 8n */
    uint16_t cs[8][4];
    GPtrArray *cs_alias[8];
    uint8_t port92;
    QemuConsole *con;
    uint8_t crtc_idx, crtc[32];
    /* key matrix: 8 columns (FC32 bits) x 10 rows (FC34 bits, low = pressed) */
    uint16_t key_rows[8];
    bool format_keys;               /* holding the factory-format combo (n9k_kbd_*) */
    bool format_seen;               /* ... and 011 has been read */
    qemu_irq kbd_irq;
    QEMUTimer *kbd_tick;            /* FC38's periodic scan interrupt */
    X86CPU *cpu;
} N9kState;

static N9kState *n9k;

/*
 * Which flash chip each chip-select set drives [I: by address: set 0 is programmed to 0x3E00000
 * (the UCS chip), set 1 to 0x3C00000 (CS0), set 2 to 0x3A00000 (CS1); set 4 maps
 * C0000-FFFFF before set 0 leaves the low megabyte, and the BIOS keeps running from F000 there,
 * so it is the boot chip too]. -1: nothing known on that select (catch-all).
 */
static const int n9k_cs_chip[8] = { CHIP_UCS, CHIP_CS0, CHIP_CS1, -1, CHIP_UCS, -1, -1, -1 };

static uint32_t n9k_pc(void)
{
    if (!current_cpu) {
        return 0;
    }
    CPUX86State *env = &X86_CPU(current_cpu)->env;
    return env->segs[R_CS].base + env->eip;
}

/* ---- catch-all (memory and I/O) ------------------------------------------------------------ */

typedef struct {
    MemoryRegion mr;
    hwaddr base;
    const char *what;
    bool floating;                  /* an open bus: reads all ones, writes go nowhere */
    GHashTable *mem;
    GHashTable *seen;
} N9kUnknown;

static void n9k_unknown_log(N9kUnknown *u, hwaddr addr, bool wr, uint64_t val, unsigned size)
{
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~1u));
    guint n = GPOINTER_TO_UINT(g_hash_table_lookup(u->seen, k));

    if (n < 16) {
        g_hash_table_insert(u->seen, k, GUINT_TO_POINTER(n + 1));
        qemu_log_mask(LOG_UNIMP, "n9000: %s %s %07" HWADDR_PRIx " %u %04" PRIx64 " pc=%08x%s\n",
                      u->what, wr ? "W" : "R", u->base + addr, size, val, n9k_pc(),
                      n + 1 == 16 ? " (further accesses not logged)" : "");
    }
}

static uint64_t n9k_unknown_read(void *opaque, hwaddr addr, unsigned size)
{
    N9kUnknown *u = opaque;
    uint64_t v = 0;

    if (u->floating) {
        v = size == 4 ? 0xffffffffu : (1u << (8 * size)) - 1;
        n9k_unknown_log(u, addr, false, v, size);
        return v;
    }
    for (unsigned i = 0; i < size; i++) {
        v |= (uint64_t)GPOINTER_TO_UINT(g_hash_table_lookup(u->mem,
                                        GUINT_TO_POINTER((guint)(addr + i)))) << (8 * i);
    }
    n9k_unknown_log(u, addr, false, v, size);
    return v;
}

/* a kept register's value, without logging the access */
static uint8_t n9k_unknown_peek(N9kUnknown *u, hwaddr addr)
{
    return GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, GUINT_TO_POINTER((guint)addr)));
}

static void n9k_unknown_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    N9kUnknown *u = opaque;

    for (unsigned i = 0; i < size && !u->floating; i++) {
        g_hash_table_insert(u->mem, GUINT_TO_POINTER((guint)(addr + i)),
                            GUINT_TO_POINTER((guint)((val >> (8 * i)) & 0xff)));
    }
    n9k_unknown_log(u, addr, true, val, size);
}

static const MemoryRegionOps n9k_unknown_ops = {
    .read = n9k_unknown_read,
    .write = n9k_unknown_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static N9kUnknown *n9k_unknown(MemoryRegion *parent, hwaddr base, uint64_t size,
                               const char *name, const char *what, int prio)
{
    N9kUnknown *u = g_new0(N9kUnknown, 1);

    u->base = base;
    u->what = what;
    u->mem = g_hash_table_new(g_direct_hash, g_direct_equal);
    u->seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    memory_region_init_io(&u->mr, NULL, &n9k_unknown_ops, u, name, size);
    memory_region_add_subregion_overlap(parent, base, &u->mr, prio);
    return u;
}

/* ---- chip-select unit (I/O F400..F43F) ------------------------------------------------------ */

/*
 * 386EX layout per set: +0 CSnADL (CA15:11 in 15:11, wait states etc. below), +2 CSnADH (CA25:16
 * in 9:0), +4 CSnMSKL (CM15:11, bit 0 = enable), +6 CSnMSKH (CM25:16) [I: the 386EX manual's
 * layout; the BIOS programs 2 MB chips at their known addresses with it]. A select
 * matches when (addr ^ CA) & ~CM is 0 in A25:11.
 */
static void n9k_cs_remap(N9kState *s, int n)
{
    GPtrArray *a = s->cs_alias[n];
    int chip = n9k_cs_chip[n];
    uint32_t base = ((uint32_t)(s->cs[n][1] & 0x3ff) << 16) | (s->cs[n][0] & 0xf800);
    uint32_t mask = ((uint32_t)(s->cs[n][3] & 0x3ff) << 16) | (s->cs[n][2] & 0xf800) | 0x7ff;
    uint64_t g, piece;
    unsigned pieces = 0;

    memory_region_transaction_begin();
    while (a->len) {
        MemoryRegion *mr = g_ptr_array_steal_index_fast(a, a->len - 1);

        memory_region_del_subregion(&s->phys, mr);
        object_unparent(OBJECT(mr));
        g_free(mr);
    }
    if (chip >= 0 && (s->cs[n][2] & 1)) {
        g = 1ull << ctz32(~mask);                     /* the contiguous block below the first fixed bit */
        if (g > N9K_BUS_SIZE) {
            g = N9K_BUS_SIZE;
        }
        piece = MIN(g, N9K_CHIP_SIZE);
        if (N9K_BUS_SIZE / g > 4096) {
            qemu_log_mask(LOG_UNIMP, "n9000: cs%d mask %07x too fragmented, not mapped\n", n, mask);
        } else {
            for (uint64_t c = 0; c < N9K_BUS_SIZE; c += g) {
                if (((c ^ base) & ~mask & (N9K_BUS_SIZE - 1)) != 0) {
                    continue;
                }
                for (uint64_t o = 0; o < g; o += piece) {
                    MemoryRegion *mr = g_new0(MemoryRegion, 1);
                    g_autofree char *nm = g_strdup_printf("n9000.cs%d@%07" PRIx64, n, c + o);

                    memory_region_init_alias(mr, NULL, nm, s->chip[chip],
                                             (c + o) % N9K_CHIP_SIZE, piece);
                    /* lower sets win where two overlap (the reset-time "match all" of set 0
                     * against set 4) [I] */
                    memory_region_add_subregion_overlap(&s->phys, c + o, mr, 20 - n);
                    g_ptr_array_add(a, mr);
                    pieces++;
                }
            }
        }
    }
    memory_region_transaction_commit();
    qemu_log_mask(LOG_UNIMP, "n9000: cs%d -> chip %d base %07x mask %07x %s (%u pieces) pc=%08x\n",
                  n, chip, base, mask, (s->cs[n][2] & 1) ? "on" : "off", pieces, n9k_pc());
}

/* ---- EMS windows (I/O FC18..FC1E) ---------------------------------------------------------- */

static void n9k_ems_map(N9kState *s, int n, uint16_t page)
{
    s->ems_page[n] = page;
    memory_region_transaction_begin();
    memory_region_set_alias_offset(&s->ems[n], ((hwaddr)page << 14) & (N9K_BUS_SIZE - 1));
    memory_region_transaction_commit();
}

/* ---- expanded I/O space F000..FFFF ----------------------------------------------------------- */

static N9kUnknown *n9k_xio_regs;    /* the plain registers of the expanded space */

/* ---- key matrix (I/O FC30..FC38) ------------------------------------------------------------ */

/*
 * FC32: the columns driven (bit n = column n), FC30: its inverse [V: MINICMD's KBD and the
 * DOS-side key test write both]. FC34: the rows, low = pressed, in the selected columns; the bits
 * above the 10 rows read 1 [V: KBD compares ~FC34 with the row mask over 16 bits]. A scan code is
 * column * 16 + row; service tools name keys "0CR" (column, row) [V: KBD's argument parser].
 * FC36 / FC38: the interrupt's row enables and mode (n9k_kbd_update).
 *
 * Fresh phone: the user flash (A:, TrueFFS) is blank. A service technician formats it by holding
 * 069 + 002 + 033 at power-on (AUTOEXEC.BAT runs TF.BAT) and confirming with 011 (TFOK.BAT runs
 * TFORMAT.COM 1 /Y) [V: the ROM disk's batch files]. The board does the same when CS1 is all
 * erased (docs/hacks.md): the four keys are held from reset until 011 has been read, and let go
 * when the scan moves to another column (KBD reads a key 4 times [V]).
 */
static void n9k_key(N9kState *s, int col, int row, bool down)
{
    if (down) {
        s->key_rows[col] |= 1u << row;
    } else {
        s->key_rows[col] &= ~(1u << row);
    }
}

static void n9k_format_keys(N9kState *s, bool down)
{
    s->format_keys = down;
    n9k_key(s, 6, 9, down);
    n9k_key(s, 0, 2, down);
    n9k_key(s, 3, 3, down);
    n9k_key(s, 1, 1, down);
}

/*
 * The matrix as GEOS's keyboard driver (rkbd.geo) reads it: index column * 10 + row (the highest
 * pressed row bit of the column first) [V: E2A6:01AF scans FC30 = ~(1 << column) and indexes the
 * table at DS:036F (0x3FAB1AF in the ROM) with column * 10 + bit], value the PC/XT scan code its
 * key table (the standard GEOS PC layout, 0x3FAAEC4: 0x10 'q', 0x1E 'a', 0x39 space) is indexed
 * by [V]. 0 = no key. F1-F4 (0x3B-0x3E) are the four command buttons, top to bottom [V: F1 is
 * the start-up wizard's OK]; the other non-typing XT codes (F5-F12, 0x51/0x49/0x52/0x59) are the
 * application buttons and the rest [I: not identified one by one].
 */
static const uint8_t n9k_matrix_xt[80] = {
    0x3e, 0x3d, 0x01, 0x3f, 0x40, 0x02, 0x58, 0x59, 0x52, 0x00,     /* column 0 */
    0x3c, 0x3b, 0x41, 0x03, 0x04, 0x05, 0x0b, 0x0d, 0x0e, 0x00,     /* column 1 */
    0x51, 0x49, 0x57, 0x10, 0x11, 0x12, 0x18, 0x19, 0x1c, 0x00,     /* column 2 */
    0x13, 0x06, 0x42, 0x21, 0x22, 0x20, 0x23, 0x24, 0x00, 0x00,     /* column 3 */
    0x14, 0x07, 0x43, 0x2f, 0x30, 0x2e, 0x31, 0x32, 0x0c, 0x00,     /* column 4 */
    0x15, 0x08, 0x38, 0x2c, 0x2d, 0x0a, 0x4b, 0x50, 0x4d, 0x00,     /* column 5 */
    0x00, 0x44, 0x3a, 0x1e, 0x1f, 0x17, 0x26, 0x48, 0x25, 0x2a,     /* column 6 */
    0x16, 0x09, 0x1d, 0x39, 0x35, 0x0f, 0x33, 0x34, 0x27, 0x00,     /* column 7 */
};

/*
 * The columns driven: FC30 low and enabled in FC32 [I: GEOS scans with FC30 = ~(1 << n) and FC32 =
 * FF (E2A6:014A), MINICMD's KBD writes FC32 = 1 << n and FC30 = its inverse: both read as this].
 */
static uint8_t n9k_kbd_cols(N9kState *s)
{
    return ~n9k_unknown_peek(n9k_xio_regs, 0xc30) & n9k_unknown_peek(n9k_xio_regs, 0xc32);
}

static uint16_t n9k_kbd_rows_raw(N9kState *s)
{
    uint16_t rows = 0;
    uint8_t cols = n9k_kbd_cols(s);

    for (int c = 0; c < 8; c++) {
        if (cols & (1u << c)) {
            rows |= s->key_rows[c];
        }
    }
    return rows;
}

/*
 * The matrix interrupt: IRQ1 [V: GEOS's IRQ1 stub calls E2A6:012E, the routine that scans the
 * matrix and EOIs the master PIC]. Two modes by FC38:
 *  - FC38 bit 6 clear (GEOS writes BF while it waits for a key): raised while a key is down in a
 *    driven column, its row enabled in FC36 (the routine saves FC36, clears it, restores it [V]);
 *  - otherwise, with bit 1 or 3 clear (F5 after a key-down): a periodic tick [V: on a key-down
 *    GEOS writes F5 and installs its rescan routine E2A6:02C1 as the IRQ1 handler (E341:04E3 ->
 *    C109:A059, AX = 1), and puts the key-down one back and writes BF once every row reads idle].
 *    The tick's rate is not known: 16 ms [I]; the rescan counts ticks for key repeat.
 */
#define N9K_KBD_TICK_NS (16 * 1000 * 1000)

static void n9k_kbd_tick(void *opaque)
{
    N9kState *s = opaque;
    uint8_t c38 = n9k_unknown_peek(n9k_xio_regs, 0xc38);

    if ((c38 & 0x40) && (c38 & 0x0a) != 0x0a) {
        qemu_irq_pulse(s->kbd_irq);
        timer_mod(s->kbd_tick, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + N9K_KBD_TICK_NS);
    }
}

static void n9k_kbd_update(N9kState *s)
{
    uint16_t rows = n9k_kbd_rows_raw(s), mask = n9k_unknown_peek(n9k_xio_regs, 0xc36) |
                                                n9k_unknown_peek(n9k_xio_regs, 0xc37) << 8;

    uint8_t c38 = n9k_unknown_peek(n9k_xio_regs, 0xc38);
    bool level = !(c38 & 0x40) && (rows & mask);

    if ((c38 & 0x40) && (c38 & 0x0a) != 0x0a && !timer_pending(s->kbd_tick)) {
        timer_mod(s->kbd_tick, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + N9K_KBD_TICK_NS);
    }

    if (getenv("N9000_KBDLOG")) {
        qemu_log("n9000-kbd: fc30 %02x fc32 %02x fc36 %04x fc38 %02x rows %03x irq %d pc=%08x\n",
                 n9k_unknown_peek(n9k_xio_regs, 0xc30), n9k_unknown_peek(n9k_xio_regs, 0xc32), mask,
                 n9k_unknown_peek(n9k_xio_regs, 0xc38), rows, level, n9k_pc());
    }
    qemu_set_irq(s->kbd_irq, level);
}

static void n9k_key_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    N9kState *s = n9k;
    unsigned lnx = evt->key.key;          /* this tree passes Linux key codes (as nokia9210.c) */
    unsigned xt = lnx < qemu_input_map_linux_to_qnum_len ? qemu_input_map_linux_to_qnum[lnx] & 0x7f : 0;

    if (!xt) {
        return;
    }
    for (int i = 0; i < 80; i++) {
        if (n9k_matrix_xt[i] == xt) {
            n9k_key(s, i / 10, i % 10, evt->key.down);
            n9k_kbd_update(s);
            return;
        }
    }
}

static const QemuInputHandler n9k_key_handler = {
    .name  = "nokia9000 keyboard",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = n9k_key_event,
};

static uint16_t n9k_kbd_rows(N9kState *s)
{
    uint16_t rows = n9k_kbd_rows_raw(s);

    if (s->format_keys && n9k_kbd_cols(s) == 1u << 1) {
        s->format_seen = true;
    }
    return ~rows;
}

static uint64_t n9k_xio_read(void *opaque, hwaddr addr, unsigned size)
{
    N9kState *s = opaque;
    hwaddr port = 0xf000 + addr;

    if (port >= 0xf400 && port < 0xf440) {
        unsigned n = (port - 0xf400) / 8, r = ((port - 0xf400) % 8) / 2;
        uint64_t v = s->cs[n][r];

        return (port & 1) ? v >> 8 : (size == 1 ? v & 0xff : v);
    }
    if (port >= 0xfc18 && port < 0xfc20) {
        uint16_t v = s->ems_page[(port - 0xfc18) / 2];

        return (port & 1) ? v >> 8 : (size == 1 ? v & 0xff : v);
    }
    if (port == 0xfc34 || port == 0xfc35) {
        uint16_t v = n9k_kbd_rows(s);

        return port & 1 ? v >> 8 : (size == 1 ? v & 0xff : v);
    }
    if (port == 0xf822 || port == 0xf823) {
        /*
         * The chip's revision (low nibble) [V: BIOS and GEOS pick clock / baud constants by it]. GEOS's kernel
         * makes the machine type from it (SysGetConfig DH: 0Ch for 0 and 1 (0Dh with F873h bit 7 low), 0Eh for
         * 2, 10h for 3 and up) [V: 9000i ROM 1FBE72h]. The 9000i's power driver powers the serial port (device
         * 4, its IrLAP port) only on 0Eh or 10h and else stops in "Internal error" (e4d6:0109, print and
         * infrared) [V]; the 9000's does not ask. Both phones get 3: 2 would also pass, but with 2 the BIOS
         * and GEOS take a doubled UART clock (the serial driver doubles its divisor on 0Eh, dba7 "doublespeed")
         * [V: code], while 3 keeps every clock path of revision 0. The phones' real revisions [doubt].
         */
        uint16_t v = 3;

        return port & 1 ? v >> 8 : (size == 1 ? v & 0xff : v);
    }
    if (port == 0xf873) {
        /*
         * Input pins 6 and 7, high [I: which signals is open (lid, charger?)]. GEOS's timer tick
         * watches both (C000:BAF3) and with both low it stopped in "Internal error" after its
         * splash; either high reaches the start-up wizard [V].
         */
        return n9k_unknown_peek(n9k_xio_regs, addr) | 0xc0;
    }
    if (port == 0xf863) {
        /* bit 2: the test-mode pin, high = normal start [V: MINICMD's TEST runs DOSTEST.EXE when low] */
        return n9k_unknown_peek(n9k_xio_regs, addr) | 0x04;
    }
    if (port == 0xf900) {
        return s->crtc_idx;
    }
    if (port == 0xf901) {
        return s->crtc[s->crtc_idx & 31];
    }
    return n9k_unknown_read(n9k_xio_regs, addr, size);
}

static void n9k_xio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    N9kState *s = opaque;
    hwaddr port = 0xf000 + addr;

    if (port >= 0xf400 && port < 0xf440) {
        unsigned n = (port - 0xf400) / 8, r = ((port - 0xf400) % 8) / 2;

        if (size == 2) {
            s->cs[n][r] = val;
        } else if (port & 1) {
            s->cs[n][r] = (s->cs[n][r] & 0xff) | (val & 0xff) << 8;
        } else {
            s->cs[n][r] = (s->cs[n][r] & 0xff00) | (val & 0xff);
        }
        /* the BIOS writes ADL, ADH, MSKL, MSKH in that order: remap on each (cheap) */
        n9k_cs_remap(s, n);
        return;
    }
    if (port >= 0xfc18 && port < 0xfc20) {
        int n = (port - 0xfc18) / 2;
        uint16_t v = s->ems_page[n];

        if (size == 2) {
            v = val;
        } else if (port & 1) {
            v = (v & 0xff) | (val & 0xff) << 8;
        } else {
            v = (v & 0xff00) | (val & 0xff);
        }
        n9k_ems_map(s, n, v);
        return;
    }
    if (port == 0xfc30 || (port >= 0xfc36 && port <= 0xfc38)) {
        n9k_unknown_write(n9k_xio_regs, addr, val, size);
        n9k_kbd_update(s);
        return;
    }
    if (port == 0xfc32) {
        if (s->format_seen && val != 1u << 1) {
            /* 011 read: TFOK.BAT runs; let the combo go so the reboot after it boots normally */
            qemu_log_mask(LOG_UNIMP, "n9000: factory format confirmed (key 011), keys released\n");
            s->format_seen = false;
            n9k_format_keys(s, false);
        }
        n9k_unknown_write(n9k_xio_regs, addr, val, size);
        n9k_kbd_update(s);
        return;
    }
    if (port == 0xf900) {
        s->crtc_idx = val;
        if (size == 2) {
            s->crtc[val & 31] = val >> 8;
        }
        return;
    }
    if (port == 0xf901) {
        s->crtc[s->crtc_idx & 31] = val;
        return;
    }
    n9k_unknown_write(n9k_xio_regs, addr, val, size);
}

static const MemoryRegionOps n9k_xio_ops = {
    .read = n9k_xio_read,
    .write = n9k_xio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 2 },
};

/* ---- port 92: fast A20 and reset ------------------------------------------------------------- */

static uint64_t n9k_p92_read(void *opaque, hwaddr addr, unsigned size)
{
    return ((N9kState *)opaque)->port92;
}

static void n9k_p92_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    N9kState *s = opaque;

    s->port92 = val & ~1;
    x86_cpu_set_a20(s->cpu, (val >> 1) & 1);
    if (val & 1) {
        qemu_log_mask(LOG_UNIMP, "n9000: reset through port 92 pc=%08x\n", n9k_pc());
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

static const MemoryRegionOps n9k_p92_ops = {
    .read = n9k_p92_read,
    .write = n9k_p92_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 1 },
};

/* ---- the LCD (640 x 200, 4 or 2 bpp) --------------------------------------------------------- */

/*
 * F902: bytes a line; F906 bits 1:0: the depth, 2 = 4 bpp, 1 = 2 bpp [V: the 9000's BIOS writes
 * F902 = 0x140 and F906 = 0x0A02, the 9000i's F902 = 0xA0 and F906 = 0x0A01, and the 9000i's
 * picture is right drawn as 2 bpp at 160 bytes]. The lowest bits of a byte are its left pixel; at
 * 2 bpp the odd byte of each 16-bit word holds the word's left four pixels [V: the 9000i's text and
 * borders are sharp only so].
 */
#define N9K_FB          0xa0600     /* [V]; = CRTC start address (R12:R13 = 0x0600) [I] */
#define N9K_FB_MAX      (N9K_LCD_H * 320)

static bool n9k_gfx_update(void *opaque)
{
    N9kState *s = opaque;
    static uint8_t fb[N9K_FB_MAX];
    DisplaySurface *surf = qemu_console_surface(s->con);
    /* F906 bit 6: the panel on [I: GEOS's power code sets it with the LCD (signal 0x11/0x12)] */
    /* N9000_LCD=on: show the buffer with the panel off too (debugging) */
    uint8_t mode = n9k_unknown_peek(n9k_xio_regs, 0x906);
    bool on = (mode & 0x40) || getenv("N9000_LCD");
    unsigned bpp = (mode & 3) == 1 ? 2 : 4;
    unsigned stride = n9k_unknown_peek(n9k_xio_regs, 0x902) | n9k_unknown_peek(n9k_xio_regs, 0x903) << 8;
    unsigned top = (1u << bpp) - 1;

    if (stride < N9K_LCD_W * bpp / 8 || stride * N9K_LCD_H > N9K_FB_MAX) {
        stride = N9K_LCD_W * bpp / 8;
    }
    if (on) {
        address_space_read(&address_space_memory, N9K_FB, MEMTXATTRS_UNSPECIFIED, fb,
                           stride * N9K_LCD_H);
    } else {
        memset(fb, 0, sizeof(fb));
    }
    for (int y = 0; y < N9K_LCD_H; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)surface_data(surf) + y * surface_stride(surf));

        for (int x = 0; x < N9K_LCD_W; x++) {
            unsigned bit = x * bpp;
            unsigned byte = bpp == 2 ? (bit / 8) ^ 1 : bit / 8;
            unsigned v = (fb[y * stride + byte] >> (bit % 8)) & top;
            /* 0 = the panel's light green-grey, top = black */
            unsigned r = 0xb8 - v * 0xb8 / top, g = 0xc8 - v * 0xc8 / top, bl = 0xa8 - v * 0xa8 / top;

            row[x] = r << 16 | g << 8 | bl;
        }
    }
    qemu_console_update_full(s->con);
    return true;
}

static const GraphicHwOps n9k_gfx_ops = {
    .gfx_update = n9k_gfx_update,
};

/* ---- flash ----------------------------------------------------------------------------------- */

static BlockBackend *n9k_chip_blk(int chip)
{
    QDict *opts = qdict_new();
    BlockBackend *blk;
    Error *err = NULL;

    qdict_put_str(opts, "driver", "raw");
    qdict_put_int(opts, "offset", chip * N9K_CHIP_SIZE);
    qdict_put_int(opts, "size", N9K_CHIP_SIZE);
    qdict_put_str(opts, "file.locking", "off");     /* three windows on one file */
    blk = blk_new_open(n9k_flash, NULL, opts, BDRV_O_RDWR, &err);
    if (!blk) {
        error_report_err(err);
        exit(1);
    }
    return blk;
}

static void n9k_flash_init(N9kState *s, MachineState *machine)
{
    gchar *img = NULL;
    gsize len = 0;

    if (machine->firmware && !g_file_get_contents(machine->firmware, &img, &len, NULL)) {
        error_report("nokia9000: cannot read %s", machine->firmware);
        exit(1);
    }
    if (img && len != 2 * N9K_CHIP_SIZE) {
        error_report("nokia9000: %s is %zu bytes, want the 4 MB dump (CS0 + UCS chips)",
                     machine->firmware, (size_t)len);
        exit(1);
    }
    if (n9k_flash && !g_file_test(n9k_flash, G_FILE_TEST_EXISTS)) {
        g_autofree gchar *buf = g_malloc(N9K_CHIPS * N9K_CHIP_SIZE);

        if (!img) {
            error_report("nokia9000: %s is missing; give the 4 MB dump with -bios", n9k_flash);
            exit(1);
        }
        memcpy(buf, img, len);
        memset(buf + len, 0xff, N9K_CHIPS * N9K_CHIP_SIZE - len);   /* CS1: erased */
        if (!g_file_set_contents(n9k_flash, buf, N9K_CHIPS * N9K_CHIP_SIZE, NULL)) {
            error_report("nokia9000: cannot make %s", n9k_flash);
            exit(1);
        }
    }
    if (!n9k_flash && !img) {
        error_report("nokia9000: give the 4 MB dump with -bios FILE (or flash=FILE)");
        exit(1);
    }
    for (int i = 0; i < N9K_CHIPS; i++) {
        static const char *names[N9K_CHIPS] = { "n9000.flash-cs0", "n9000.flash-ucs", "n9000.flash-cs1" };
        DeviceState *fl = qdev_new(TYPE_PFLASH_CFI01);
        PFlashCFI01 *pf = PFLASH_CFI01(fl);

        if (n9k_flash) {
            qdev_prop_set_drive(fl, "drive", n9k_chip_blk(i));
        }
        qdev_prop_set_uint32(fl, "num-blocks", N9K_CHIP_SIZE / N9K_BLOCK);
        qdev_prop_set_uint64(fl, "sector-length", N9K_BLOCK);
        qdev_prop_set_uint8(fl, "width", 2);
        qdev_prop_set_uint8(fl, "device-width", 2);
        qdev_prop_set_bit(fl, "nor-program", true);
        /* SR.7 stays 1 after Clear Status: TrueFFS polls it after 0x50 (patch 0043) [V] */
        qdev_prop_set_bit(fl, "status-keeps-ready", true);
        /*
         * Intel 28F016SV, x16: word 0 = 0x0089, word 1 = 0x66A0 [V: TrueFFS's MTD (F000:8204) reads
         * both after 0x90 and accepts only (word0 << 8 | (word1 & 0xff)) == 0x89A0]
         */
        qdev_prop_set_uint16(fl, "id0", 0x0089);
        qdev_prop_set_uint16(fl, "id1", 0x66a0);
        qdev_prop_set_string(fl, "name", names[i]);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(fl), &error_fatal);
        s->chip[i] = pflash_cfi01_get_memory(pf);
        if (!n9k_flash) {
            uint8_t *p = memory_region_get_ram_ptr(s->chip[i]);

            if (i * N9K_CHIP_SIZE < len) {
                memcpy(p, img + i * N9K_CHIP_SIZE, N9K_CHIP_SIZE);
            } else {
                memset(p, 0xff, N9K_CHIP_SIZE);
            }
        }
    }
    g_free(img);
}

/* ---- board ----------------------------------------------------------------------------------- */

static bool n9k_cs1_blank;          /* the user flash was all erased at start */

static void n9k_reset(void *opaque)
{
    N9kState *s = opaque;

    memset(s->key_rows, 0, sizeof(s->key_rows));
    s->format_keys = s->format_seen = false;
    if (n9k_cs1_blank) {
        n9k_cs1_blank = false;
        n9k_format_keys(s, true);
        qemu_log_mask(LOG_UNIMP, "n9000: user flash blank: holding the factory-format keys\n");
    }

    /* at reset set 0 (the boot chip) matches every address; the others are off [I: 386EX UCS] */
    memset(s->cs, 0, sizeof(s->cs));
    s->cs[0][2] = 0xffff;
    s->cs[0][3] = 0xffff;
    for (int n = 0; n < 8; n++) {
        n9k_cs_remap(s, n);
    }
    s->port92 = 0;
    /* EMS pages at reset: the BIOS writes C0..C3 itself [V: init table]; until then 0x300000.. */
    for (int n = 0; n < 4; n++) {
        n9k_ems_map(s, n, 0xc0 + n);
    }
}

/* SIO0 drives the infrared port: F3F8h bit 0 (the BIOS's IR service sets 05h to send, 03h to receive) [I] */
static bool n9k_ir_on(void *opaque)
{
    return n9k_unknown_peek(n9k_xio_regs, 0x3f8) & 0x01;
}

static void n9k_board_init(MachineState *machine)
{
    N9kState *s = g_new0(N9kState, 1);
    MemoryRegion *sys = get_system_memory();
    MemoryRegion *io = get_system_io();
    MemoryRegion *mr;
    ISABus *isa;
    qemu_irq *pic;

    n9k = s;
    {
        Object *cpu = object_new(machine->cpu_type);

        qdev_prop_set_uint32(DEVICE(cpu), "apic-id", 0);
        qdev_realize(DEVICE(cpu), NULL, &error_fatal);
        object_unref(cpu);
        s->cpu = X86_CPU(cpu);
    }

    memory_region_init(&s->bus, NULL, "n9000.bus", N9K_BUS_SIZE);
    memory_region_add_subregion(sys, 0, &s->bus);
    memory_region_init(&s->phys, NULL, "n9000.phys", N9K_BUS_SIZE);
    memory_region_init_alias(&s->phys_alias, NULL, "n9000.phys-alias", &s->phys, 0, N9K_BUS_SIZE);
    memory_region_add_subregion_overlap(&s->bus, 0, &s->phys_alias, 0);
    for (int n = 0; n < 4; n++) {
        g_autofree char *nm = g_strdup_printf("n9000.ems%d", n);

        memory_region_init_alias(&s->ems[n], NULL, nm, &s->phys, 0, 16 * KiB);
        memory_region_add_subregion_overlap(&s->bus, 0xb0000 + n * 16 * KiB, &s->ems[n], 10);
    }
    memory_region_init_alias(&s->bus_top, NULL, "n9000.bus-top", &s->bus, 0, N9K_BUS_SIZE);
    memory_region_add_subregion(sys, 4 * GiB - N9K_BUS_SIZE, &s->bus_top);
    memory_region_add_subregion_overlap(&s->phys, 0, machine->ram, 0);
    memory_region_init_alias(&s->dram_roll, NULL, "n9000.dram-roll", machine->ram, 0xb0000, 0x50000);
    memory_region_add_subregion_overlap(&s->phys, 0x200000, &s->dram_roll, 0);
    /* nothing else on the bus: the BIOS sizes DRAM by writing past its end [V: 0x200000.. probed] */
    n9k_unknown(&s->phys, 0, N9K_BUS_SIZE, "n9000.mem", "mem", -10)->floating = true;

    n9k_flash_init(s, machine);
    {
        const uint8_t *p = memory_region_get_ram_ptr(s->chip[CHIP_CS1]);

        n9k_cs1_blank = true;
        for (size_t i = 0; i < N9K_CHIP_SIZE && n9k_cs1_blank; i++) {
            n9k_cs1_blank = p[i] == 0xff;
        }
    }
    for (int n = 0; n < 8; n++) {
        s->cs_alias[n] = g_ptr_array_new();
    }

    /* I/O: everything unknown is logged; the PC parts and the expanded space over it */
    n9k_unknown(io, 0, 0xf000, "n9000.io", "io", -10);
    mr = g_new0(MemoryRegion, 1);
    memory_region_init_io(mr, NULL, &n9k_xio_ops, s, "n9000.xio", 0x1000);
    memory_region_add_subregion_overlap(io, 0xf000, mr, 0);
    n9k_xio_regs = g_new0(N9kUnknown, 1);
    n9k_xio_regs->base = 0xf000;
    n9k_xio_regs->what = "xio";
    n9k_xio_regs->mem = g_hash_table_new(g_direct_hash, g_direct_equal);
    n9k_xio_regs->seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    mr = g_new0(MemoryRegion, 1);
    memory_region_init_io(mr, NULL, &n9k_p92_ops, s, "n9000.port92", 1);
    memory_region_add_subregion(io, 0x92, mr);

    isa = isa_bus_new(NULL, sys, io, &error_fatal);
    pic = i8259_init(isa, x86_allocate_cpu_irq());
    isa_bus_register_input_irqs(isa, pic);
    i8254_pit_init(isa, 0x40, 0, NULL);
    mc146818_rtc_init(isa, 2000, NULL);
    /*
     * SIO0 (RS-232 / service, 3F8 IRQ4) and SIO1 (2F8 IRQ3) [I: DOS addresses of a 386EX]. SIO0 is also the
     * infrared port, by F3F8h (nokia9_irport.c)
     */
    for (int i = 0; i < 2; i++) {
        DeviceState *uart = DEVICE(isa_new(TYPE_ISA_SERIAL));
        /* SIO1 (the CMT link) has nothing behind it: the 2nd -serial is the IR link without irda= */
        Chardev *chr = i ? NULL
                         : n9_irport_new("n9000-ir", n9k_irda, serial_hd(0), serial_hd(1), n9k_ir_on, s);

        qdev_prop_set_uint32(uart, "index", i);
        if (chr) {
            qdev_prop_set_chr(uart, "chardev", chr);
        }
        isa_realize_and_unref(ISA_DEVICE(uart), isa, &error_fatal);
    }

    s->kbd_irq = isa_bus_get_irq(isa, 1);
    s->kbd_tick = timer_new_ns(QEMU_CLOCK_VIRTUAL, n9k_kbd_tick, s);
    qemu_input_handler_activate(qemu_input_handler_register(NULL, &n9k_key_handler));
    s->con = qemu_graphic_console_create(NULL, 0, &n9k_gfx_ops, s);
    qemu_console_resize(s->con, N9K_LCD_W, N9K_LCD_H);
    qemu_register_reset(n9k_reset, s);
}

static char *n9k_get_flash(Object *obj, Error **errp)
{
    return g_strdup(n9k_flash);
}

static void n9k_set_flash(Object *obj, const char *v, Error **errp)
{
    g_free(n9k_flash);
    n9k_flash = g_strdup(v);
}

static char *n9k_get_irda(Object *obj, Error **errp)
{
    return g_strdup(n9k_irda ? n9k_irda : "");
}

static void n9k_set_irda(Object *obj, const char *v, Error **errp)
{
    g_free(n9k_irda);
    n9k_irda = *v ? g_strdup(v) : NULL;
}

static void n9k_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Nokia 9000 Communicator (PDA side, 386 + E3G, GEOS 3.0) bring-up board";
    mc->init = n9k_board_init;
    mc->default_cpu_type = X86_CPU_TYPE_NAME("486");
    mc->default_ram_size = N9K_DRAM_SIZE;
    mc->default_ram_id = "n9000.dram";
    mc->max_cpus = 1;
    object_class_property_add_str(oc, "irda", n9k_get_irda, n9k_set_irda);
    object_class_property_set_description(oc, "irda", "the IR link on the board's own UDP socket: "
                                          "udp:HOST:PORT@[LHOST]:LPORT (else the 2nd -serial)");
    object_class_property_add_str(oc, "flash", n9k_get_flash, n9k_set_flash);
    object_class_property_set_description(oc, "flash",
                                          "the phone's flash (6 MB: CS0, UCS, CS1 chips; C: kept), made from -bios");
}

static const TypeInfo n9k_type = {
    .name = MACHINE_TYPE_NAME("nokia9000"),
    .parent = TYPE_MACHINE,
    .class_init = n9k_class_init,
};

static void n9k_machine_init(void)
{
    type_register_static(&n9k_type);
}

type_init(n9k_machine_init)

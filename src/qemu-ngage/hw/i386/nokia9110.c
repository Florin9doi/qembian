/*
 * Nokia 9110 / 9110i Communicator (RAE-2 / RAE-2i) PDA side: -M nokia9110 (qemu-system-i386).
 * docs/devices/nokia-9110/bring-up.md has the evidence for every value here.
 *
 * The PDA module runs GEOS 3.0 on an AMD Élan SC450 (a 486 core with the ÉlanSC400 family's
 * system logic: CSC indexed registers at 22h/23h, MMS windows, an LCD controller, a matrix
 * keyboard controller, two UARTs) [V: register usage matches the ÉlanSC400 register set]. The phone
 * (CMT) side is a separate MCU on UART2; it is not emulated.
 *
 * Memory: the Élan's MMU picks one of several parallel 64 MB spaces for each CPU access:
 *   DRAM  2 MB (1M x 16) at 0
 *   ROM0  "XIP1" flash (2 MB, 1M x 16): BIOS + GEOS (dump bytes 2..4 MB) [V: boot vector at its top,
 *         BIOS at its 0xF0000]
 *   ROM1  "XIP2" flash (2 MB): GEOS (dump bytes 0..2 MB) [I: the other XIP chip]
 *   ROM2  "RFD" flash (2 MB): user data, not in the dump [I: ROMCS2 = RFD]
 * Each chip answers throughout its 64 MB space (address bits above A20 not decoded) [I].
 * The CPU sees, by priority: MMS windows (A at B0000, B at 100000, C-F anywhere), linear ROM0
 * (C/D/E/F segments by CSC 21h, the boot vector 3FF0000 until 21h[3]), DRAM, else the ISA bus.
 * The 64 MB is mirrored at the top of 4 GB (the reset fetch).
 *
 * The flash is the phone's own file (flash=FILE, 6 MB: ROM1, ROM0, ROM2 chips), made from the 4 MB
 * dump given with -bios on first use, so the user data is kept across boots.
 *
 * Everything not modelled is a logging catch-all ("n9110:"), reads returning the last write.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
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
#include "hw/core/qdev-properties-system.h"
#include "chardev/char.h"

Chardev *n9110_cmt_new(void);    /* nokia9110_cmt.c */
Chardev *n9_irport_new(const char *name, const char *irda_spec, Chardev *rs232, Chardev *ir_chr,
                       bool (*ir_on)(void *), void *opaque);    /* nokia9_irport.c */
#include "hw/i386/x86.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/runstate.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/i386/cpu.h"
#include "ui/console.h"
#include "ui/input.h"

#define E9_BUS_SIZE     (64 * MiB)          /* SA25:0 */
#define E9_DRAM_SIZE    (2 * MiB)
#define E9_CHIP_SIZE    (2 * MiB)           /* 1M x 16 */
#define E9_BLOCK        (64 * KiB)
#define E9_LCD_W        640
#define E9_LCD_H        200

enum { SP_ROM0, SP_ROM1, SP_ROM2, SP_DRAM, E9_SPACES };   /* = the MMS device-select codes */
enum { CHIP_ROM1, CHIP_ROM0, CHIP_ROM2, E9_CHIPS };       /* order in flash=FILE */

static char *e9_flash;              /* -M nokia9110,flash=FILE */
static char *e9_irda;               /* -M nokia9110,irda=udp:HOST:PORT@[LHOST]:LPORT (else the 2nd -serial) */

typedef struct E9Win {
    MemoryRegion *mr;               /* alias into a space, in the CPU bus; NULL = off */
    hwaddr cpu, dst;                /* what it maps now (when mr) */
    uint64_t size;
    int sp, prio;
} E9Win;

typedef struct E9State {
    MemoryRegion bus;               /* what the CPU sees (64 MB) */
    MemoryRegion bus_top;           /* its mirror at the top of 4 GB */
    MemoryRegion space[E9_SPACES];  /* the parallel device spaces */
    MemoryRegion *chip[E9_CHIPS];   /* the flash arrays (pflash_cfi01) */
    E9Win dram_lo, dram_hi;         /* DRAM in the CPU space (0..A0000, 100000..) */
    E9Win seg[4];                   /* linear ROM0 C/D/E/F segments (CSC 21h) */
    E9Win bootvec;                  /* linear ROM0 3FF0000 (CSC 21h[3]) */
    E9Win mms[6];                   /* MMS windows A..F */
    uint8_t *dram;
    E9Win fbwin;                    /* the graphics frame buffer window at B8000 */
    uint8_t mwin[4][6];             /* MMS C-F bank (CSC 2Ch-2Fh, 36h, 37h), selected by CSC 2Bh */
    uint16_t keys[8];               /* matrix: per column, the rows held down (bits 0-13) */
    bool lid_open;                  /* ROW14/SUS_RES pin */
    bool key_armed;                 /* a key-press XMI is possible (all keys were up) */
    uint8_t ob, kstat;              /* emulated SCP: output buffer, status (port 64h) */
    qemu_irq irq1;
    QEMUTimer *ktimer;              /* CSC C6h keyboard timer */
    bool nmi_busy;                  /* an NMI was taken and 9Dh[1] (NMI done) not yet written */
    QEMUTimer *keys_off;            /* the power-on key script (e9_keys_step) */
    int keys_step;
    bool cmt_on;                    /* the phone side is powered (VBB) */
    QEMUTimer *pwron;               /* PWRONx held low long enough */
    bool keys_f1;
    uint8_t csc_idx, csc[256];      /* CSC indexed registers (22h/23h) */
    uint8_t pcc_idx, pcc[256];      /* PC Card indexed registers (3E0h/3E1h) */
    uint8_t gfx_idx, gfx[256];      /* graphics indexed registers (3D4h/3D5h) */
    uint8_t port92;
    QemuConsole *con;
    X86CPU *cpu;
} E9State;

static E9State *e9;
static bool e9_rfd_blank;           /* the user flash chip is erased: format it (H-n9110-format) */

static uint32_t e9_pc(void)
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
} E9Unknown;

static void e9_unknown_log(E9Unknown *u, hwaddr addr, bool wr, uint64_t val, unsigned size)
{
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~1u));
    guint n = GPOINTER_TO_UINT(g_hash_table_lookup(u->seen, k));

    if (n < 16) {
        g_hash_table_insert(u->seen, k, GUINT_TO_POINTER(n + 1));
        qemu_log_mask(LOG_UNIMP, "n9110: %s %s %07" HWADDR_PRIx " %u %04" PRIx64 " pc=%08x%s\n",
                      u->what, wr ? "W" : "R", u->base + addr, size, val, e9_pc(),
                      n + 1 == 16 ? " (further accesses not logged)" : "");
    }
}

static uint64_t e9_unknown_read(void *opaque, hwaddr addr, unsigned size)
{
    E9Unknown *u = opaque;
    uint64_t v = 0;

    if (u->floating) {
        v = size == 4 ? 0xffffffffu : (1u << (8 * size)) - 1;
        e9_unknown_log(u, addr, false, v, size);
        return v;
    }
    for (unsigned i = 0; i < size; i++) {
        v |= (uint64_t)GPOINTER_TO_UINT(g_hash_table_lookup(u->mem,
                                        GUINT_TO_POINTER((guint)(addr + i)))) << (8 * i);
    }
    e9_unknown_log(u, addr, false, v, size);
    return v;
}

static void e9_unknown_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    E9Unknown *u = opaque;

    for (unsigned i = 0; i < size && !u->floating; i++) {
        g_hash_table_insert(u->mem, GUINT_TO_POINTER((guint)(addr + i)),
                            GUINT_TO_POINTER((guint)((val >> (8 * i)) & 0xff)));
    }
    e9_unknown_log(u, addr, true, val, size);
}

static const MemoryRegionOps e9_unknown_ops = {
    .read = e9_unknown_read,
    .write = e9_unknown_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static E9Unknown *e9_unknown(MemoryRegion *parent, hwaddr base, uint64_t size,
                             const char *name, const char *what, int prio)
{
    E9Unknown *u = g_new0(E9Unknown, 1);

    u->base = base;
    u->what = what;
    u->mem = g_hash_table_new(g_direct_hash, g_direct_equal);
    u->seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    memory_region_init_io(&u->mr, NULL, &e9_unknown_ops, u, name, size);
    memory_region_add_subregion_overlap(parent, base, &u->mr, prio);
    return u;
}

/* ---- the memory map ------------------------------------------------------------------------- */

/* (re)place window w: CPU [cpu, cpu + size) -> space sp at dst; size 0 = off */
static void e9_win(E9State *s, E9Win *w, const char *name, int prio, hwaddr cpu, uint64_t size,
                   int sp, hwaddr dst)
{
    /*
     * unchanged: keep it. The BIOS's flash disk moves window F twice per block header it reads,
     * and rebuilding every window each time made GEOS's file reads crawl.
     */
    size = cpu < E9_BUS_SIZE ? MIN(size, E9_BUS_SIZE - cpu) : 0;
    dst &= E9_BUS_SIZE - 1;
    size = MIN(size, E9_BUS_SIZE - dst);
    if (!size ? !w->mr : (w->mr && w->cpu == cpu && w->size == size && w->sp == sp &&
                          w->dst == dst && w->prio == prio)) {
        return;
    }
    if (w->mr) {                    /* a new region each time: the old one may still be in use */
        memory_region_del_subregion(&s->bus, w->mr);
        object_unparent(OBJECT(w->mr));
        w->mr = NULL;
    }
    if (!size || cpu >= E9_BUS_SIZE) {
        return;
    }
    size = MIN(size, E9_BUS_SIZE - cpu);
    dst &= E9_BUS_SIZE - 1;
    size = MIN(size, E9_BUS_SIZE - dst);
    w->cpu = cpu;
    w->size = size;
    w->sp = sp;
    w->dst = dst;
    w->prio = prio;
    w->mr = g_new0(MemoryRegion, 1);
    memory_region_init_alias(w->mr, NULL, name, &s->space[sp], dst, size);
    memory_region_add_subregion_overlap(&s->bus, cpu, w->mr, prio);
}

/*
 * CSC 21h: bits 2-0 = C/D/E segment to linear ROM0, bit 4 = F segment off (inverted), bit 3 = boot
 * vector off, bit 5 = those segments shadowed in DRAM instead [V: register manual 21h].
 * MMS A: B0000-B7FFF (32 KB) -> CSC 33h[7:6] device, start 33h[2:0]:32h << 15, on 33h[3];
 * MMS B: 100000-10FFFF (64 KB) -> 35h/34h the same [V: register manual 32h-35h].
 * MMS C-F: on the SC450 they are a CSC bank, not the SC400's PC Card registers (the BIOS never
 * touches 3E0h). CSC 2Bh[1:0] selects window C..F; then 2Ch = start SA19:12, 2Eh = stop SA19:12,
 * 2Dh bit 7 = on, 36h/37h = offset in 4 KB units added to the CPU address modulo 64 MB, the device
 * from 31h [I: from the BIOS's values: window F BE000 + 3942h pages = 3A00000, ROMCS2 = the RFD;
 * BE000 + 3F32h pages = 3FF0000, the boot ROM]. 2Fh is 0 so far [doubt: start/stop high bits?].
 */
static hwaddr e9_fb_base(E9State *s)
{
    return (hwaddr)s->gfx[0x4d] << 16 | (s->gfx[0x4f] & 3) << 14;
}

static void e9_remap(E9State *s)
{
    uint8_t r21 = s->csc[0x21];
    int shadow = (r21 & 0x20) ? SP_DRAM : SP_ROM0;

    memory_region_transaction_begin();
    for (int n = 0; n < 4; n++) {
        static const char *nm[4] = { "n9110.lin-c", "n9110.lin-d", "n9110.lin-e", "n9110.lin-f" };
        bool on = n < 3 ? (r21 >> (2 - n)) & 1 : !(r21 & 0x10);
        hwaddr a = 0xc0000 + n * 0x10000;

        e9_win(s, &s->seg[n], nm[n], 5, a, on ? 0x10000 : 0, shadow, a);
    }
    e9_win(s, &s->bootvec, "n9110.bootvec", 5, 0x3ff0000, (r21 & 0x08) ? 0 : 0x10000, SP_ROM0,
           0x3ff0000);

    for (int n = 0; n < 2; n++) {
        uint8_t lo = s->csc[0x32 + 2 * n], hi = s->csc[0x33 + 2 * n];
        hwaddr dst = ((hwaddr)(hi & 7) << 23) | ((hwaddr)lo << 15);

        e9_win(s, &s->mms[n], n ? "n9110.mms-b" : "n9110.mms-a", 10, n ? 0x100000 : 0xb0000,
               (hi & 0x08) ? (n ? 0x10000 : 0x8000) : 0, hi >> 6, dst);
    }
    for (int n = 0; n < 4; n++) {
        static const char *nm[4] = { "n9110.mms-c", "n9110.mms-d", "n9110.mms-e", "n9110.mms-f" };
        const uint8_t *r = s->mwin[n];                  /* 2C 2D 2E 2F 36 37 */
        bool on = r[1] & 0x80;
        uint32_t start = r[0], stop = r[2];             /* 4 KB pages */
        uint32_t ofs = r[4] | (r[5] & 0x3f) << 8;
        uint64_t size = on && stop >= start ? (uint64_t)(stop - start + 1) << 12 : 0;

        e9_win(s, &s->mms[2 + n], nm[n], 10, (hwaddr)start << 12, size,
               (s->csc[0x31] >> (2 * n)) & 3, (hwaddr)((start + ofs) & 0x3fff) << 12);
    }
    /*
     * Graphics: the frame buffer is DRAM at gfx 4Dh:4Fh[1:0] << 14; 4Fh[6] shows 16 KB page
     * 4Fh[5:4] of it at B8000-BBFFF [V: register manual 4Dh, 4Fh].
     */
    e9_win(s, &s->fbwin, "n9110.fbwin", 10, 0xb8000, (s->gfx[0x4f] & 0x40) ? 0x4000 : 0, SP_DRAM,
           e9_fb_base(s) + ((s->gfx[0x4f] >> 4 & 3) << 14));
    memory_region_transaction_commit();
}

/* ---- CSC (22h/23h), PC Card (3E0h/3E1h) and graphics (3D4h/3D5h) index spaces ---------------- */

/*
 * Matrix keyboard: CSC C7h drives the columns (0 = low, 1 = released), C8h/C9h[5:0] read rows
 * 0-13 (pulled up; a key down in a low column pulls its row low), C9h[6] the ROW14/SUS_RES pin
 * [V: register manual C7h-C9h; TINYCMD's "kbd" writes ~(1 << col) to C7h and reads C8h/C9h].
 * SUS_RES is the lid switch, high = open [I]. A row written low reads low.
 */
static uint8_t e9_kbd_rows(E9State *s, bool hi)
{
    uint16_t rows = 0x3fff;

    for (int c = 0; c < 8; c++) {
        if (!(s->csc[0xc7] & (1 << c))) {
            rows &= ~s->keys[c];
        }
    }
    rows &= s->csc[0xc8] | (s->csc[0xc9] & 0x3f) << 8;
    return hi ? (rows >> 8 & 0x3f) | (s->lid_open ? 0x40 : 0) | (s->csc[0xc9] & 0x80) : rows & 0xff;
}

/*
 * Keyboard XMIs: events latch a status bit in CSC 95h when enabled in 91h, and interrupt the
 * CPU with an NMI (98h[3] = 1, gated by 9Dh[2]) or an SMI (98h[3] = 0, gated by 9Dh[0]). After an
 * NMI the next one waits for the handler's NMI_DONE (9Dh[1]) [V: register manual 91h, 95h, 98h,
 * 9Dh]. The BIOS's NMI handler scans the matrix and posts the scan code through C3h.
 */
static void e9_xmi_raise(E9State *s)
{
    CPUState *cs = CPU(s->cpu);

    if (s->csc[0x98] & 0x08) {
        if (!(s->csc[0x9d] & 0x04)) {
            return;
        }
        if (s->nmi_busy) {
            return;
        }
        s->nmi_busy = true;
        cpu_interrupt(cs, CPU_INTERRUPT_NMI);
    } else if (s->csc[0x9d] & 0x01) {
        cpu_interrupt(cs, CPU_INTERRUPT_SMI);
    }
}

/*
 * The status latches whether or not the XMI can reach the CPU; one still set (and enabled) when
 * the gate opens or the handler signals NMI done is delivered then [I].
 */
static void e9_kbd_event(E9State *s, uint8_t bit)
{
    if (!(s->csc[0x91] & bit)) {
        return;
    }
    s->csc[0x95] |= bit;
    e9_xmi_raise(s);
}

static void e9_xmi_recheck(E9State *s)
{
    if (s->csc[0x95] & s->csc[0x91] & 0xf0) {
        e9_xmi_raise(s);
    }
}

static void e9_nmi_done(E9State *s)
{
    s->nmi_busy = false;
    e9_xmi_recheck(s);
}

/* key-press XMI: any key down in a driven-low column (row 14 only with C0h[3]) [V: 91h[4], C0h[3]] */
static void e9_kbd_check(E9State *s)
{
    uint16_t rows = 0;

    for (int c = 0; c < 8; c++) {
        if (!(s->csc[0xc7] & (1 << c))) {
            rows |= s->keys[c];
        }
    }
    if (!rows) {
        bool any = false;

        for (int c = 0; c < 8; c++) {
            any |= s->keys[c] != 0;
        }
        if (!any) {
            s->key_armed = true;            /* re-armed once every key is up */
        }
        return;
    }
    if (s->key_armed) {
        s->key_armed = false;
        e9_kbd_event(s, 0x10);
    }
}

/*
 * The matrix as the BIOS reads it: scan code (PC set 1, bit 7 = an E0 key, i.e. QEMU's qnum) by
 * [row][column]; row 9 holds the shift pads [V: the BIOS's NMI handler, table at F000:B4F2,
 * code = table[row * 8 + column]].
 */
static const uint8_t e9_matrix[10][8] = {
    { 0x3e, 0x3c, 0xd1, 0x01, 0x09, 0x14, 0x00, 0x23 },
    { 0x3d, 0x3b, 0xc9, 0x02, 0x19, 0x0b, 0x0d, 0x0a },
    { 0xcd, 0x40, 0x58, 0x04, 0x0e, 0x26, 0x25, 0x2d },
    { 0x24, 0x06, 0x0f, 0x21, 0x27, 0x2f, 0x16, 0x39 },
    { 0x42, 0x05, 0x59, 0x1e, 0xd0, 0x2e, 0x15, 0x1f },
    { 0x41, 0x3f, 0x18, 0x22, 0x2c, 0x08, 0x20, 0x03 },
    { 0x57, 0x07, 0x10, 0x1d, 0x34, 0x30, 0x33, 0x00 },
    { 0x44, 0x13, 0x3a, 0x38, 0xc8, 0x11, 0x32, 0x29 },
    { 0x43, 0x12, 0xcb, 0x17, 0x35, 0x1c, 0x31, 0x00 },
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2a, 0x00 },
};

static void e9_key_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    E9State *s = e9;
    unsigned lnx = evt->key.key;            /* this tree passes Linux key codes (as nokia9000.c) */
    unsigned qnum = lnx < qemu_input_map_linux_to_qnum_len ? qemu_input_map_linux_to_qnum[lnx] : 0;

    if (getenv("N9110_KBDLOG")) {
        qemu_log("n9110-kbd: key %u qnum %02x %s\n", lnx, qnum, evt->key.down ? "down" : "up");
    }
    /*
     * The host's PC keys onto the 9110's: GEOS's 9110 keyboard table (the driver at 095F:0053)
     * gives code 0Dh Backspace, 0Eh "+" / "-", 29h "<" [V: the table]. Shifted signs differ from a
     * PC's (Shift+2 = '"', Shift+3 = pound) [V: the table].
     */
    switch (qnum) {
    case 0x0e: qnum = 0x0d; break;          /* Backspace */
    case 0x0c: case 0x0d: case 0x4a: case 0x4e: qnum = 0x0e; break;   /* - = keypad - + */
    case 0x56: qnum = 0x29; break;          /* the 102nd key: < > */
    case 0x36: qnum = 0x2a; break;          /* right shift: the same shift pads */
    case 0x9d: qnum = 0x1d; break;          /* right Ctrl */
    case 0xb8: qnum = 0x38; break;          /* AltGr */
    case 0x9c: qnum = 0x1c; break;          /* keypad Enter */
    }
    for (int r = 0; qnum && r < 10; r++) {
        for (int c = 0; c < 8; c++) {
            if (e9_matrix[r][c] == qnum) {
                if (evt->key.down) {
                    s->keys[c] |= 1 << r;
                } else {
                    s->keys[c] &= ~(1 << r);
                }
                e9_kbd_check(s);
                return;
            }
        }
    }
}

static const QemuInputHandler e9_key_handler = {
    .name  = "nokia9110 keyboard",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = e9_key_event,
};

static void e9_set_key(E9State *s, int col, int row, bool down)
{
    if (down) {
        s->keys[col] |= 1 << row;
    } else {
        s->keys[col] &= ~(1 << row);
    }
    e9_kbd_check(s);
}

/*
 * Keys held from power-on, then a scripted F1 (the service format: H-n9110-format):
 * 0 ms the keys down, 8 s up, 9 s F1 (column 1, row 1) down if asked, 9.5 s F1 up.
 */
static void e9_keys_step(void *opaque)
{
    E9State *s = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

    if (s->keys_step == 0) {
        memset(s->keys, 0, sizeof(s->keys));
        e9_kbd_check(s);
        if (!s->keys_f1) {
            return;
        }
        timer_mod(s->keys_off, now + 1000);
    } else if (s->keys_step == 1) {
        e9_set_key(s, 1, 1, true);
        timer_mod(s->keys_off, now + 500);
    } else {
        e9_set_key(s, 1, 1, false);
        return;
    }
    s->keys_step++;
}

static void e9_pwron_fire(void *opaque)
{
    E9State *s = opaque;

    s->cmt_on = !s->cmt_on;
    qemu_log_mask(LOG_UNIMP, "n9110: CMT power %s at %" PRId64 " ms\n", s->cmt_on ? "on" : "off",
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
}

static void e9_ktimer_fire(void *opaque)
{
    E9State *s = opaque;

    s->csc[0xc1] |= 0x40;
    e9_kbd_event(s, 0x20);
}

/* SCP emulation at 60h/64h (CSC C1h[3:2] = 01): C3h posts a byte, IRQ1 if C0h[4] [V: C0h-C5h] */
static void e9_scp_post(E9State *s, uint8_t v)
{
    s->ob = v;
    s->kstat |= 0x01;
    if (s->csc[0xc0] & 0x10) {
        /*
         * a fresh edge for each byte: the PIC is edge-triggered, and a byte left unread over a
         * soft reset (the format's restart) kept the line high, so IRQ1 never came again [V: run]
         */
        qemu_irq_lower(s->irq1);
        qemu_irq_raise(s->irq1);
    }
}

static uint64_t e9_scp_read(E9State *s, int addr)
{
    if (getenv("N9110_KBDLOG")) {
        qemu_log("n9110-kbd: R %02x = %02x pc=%08x\n", 0x60 + addr, addr ? s->kstat : s->ob, e9_pc());
    }
    if (addr == 4) {
        return s->kstat;
    }
    s->kstat &= ~0x01;
    qemu_irq_lower(s->irq1);
    e9_kbd_event(s, 0x80);
    return s->ob;
}

static void e9_soft_reset(E9State *s, const char *why);

static void e9_scp_write(E9State *s, int addr, uint8_t val)
{
    if (getenv("N9110_KBDLOG")) {
        qemu_log("n9110-kbd: W %02x = %02x pc=%08x\n", 0x60 + addr, val, e9_pc());
    }
    if (addr == 4 && val == 0xfe && !(s->csc[0xc0] & 0x04)) {
        e9_soft_reset(s, "SCP FEh");    /* hot reset snooping, C0h[2] = 0 [V: register manual] */
    }
    s->csc[0xc2] = val;
    s->kstat = (s->kstat & ~0x08) | 0x02 | (addr == 4 ? 0x08 : 0);
    e9_kbd_event(s, 0x40);
}

static uint64_t e9_p60_read(void *o, hwaddr a, unsigned n) { return e9_scp_read(o, 0); }
static uint64_t e9_p64_read(void *o, hwaddr a, unsigned n) { return e9_scp_read(o, 4); }
static void e9_p60_write(void *o, hwaddr a, uint64_t v, unsigned n) { e9_scp_write(o, 0, v); }
static void e9_p64_write(void *o, hwaddr a, uint64_t v, unsigned n) { e9_scp_write(o, 4, v); }

static const MemoryRegionOps e9_scp_ops[2] = {
    { .read = e9_p60_read, .write = e9_p60_write, .endianness = DEVICE_LITTLE_ENDIAN,
      .valid = { .min_access_size = 1, .max_access_size = 1 } },
    { .read = e9_p64_read, .write = e9_p64_write, .endianness = DEVICE_LITTLE_ENDIAN,
      .valid = { .min_access_size = 1, .max_access_size = 1 } },
};

/* the banked MMS C-F registers: slot in s->mwin[], or -1 */
static int e9_mwin_slot(uint8_t i)
{
    return i >= 0x2c && i <= 0x2f ? i - 0x2c : i == 0x36 ? 4 : i == 0x37 ? 5 : -1;
}

static uint64_t e9_csc_read(void *opaque, hwaddr addr, unsigned size)
{
    E9State *s = opaque;
    uint8_t v;
    int k = e9_mwin_slot(s->csc_idx);

    if (addr == 0) {
        return s->csc_idx;
    }
    v = k >= 0 ? s->mwin[s->csc[0x2b] & 3][k] : s->csc[s->csc_idx];
    if (s->csc_idx == 0xc8 || s->csc_idx == 0xc9) {
        v = e9_kbd_rows(s, s->csc_idx == 0xc9);
    } else if (s->csc_idx == 0x72) {
        /*
         * Battery/AC pin states: bit 4 = SUS_RES, the lid (1 = open: GEOS ignores the keyboard
         * while it reads 0) [I]; ACIN, BL2-BL0 low (no charger, no battery-low input) [I]
         */
        v = s->lid_open ? 0x10 : 0;
    } else if (s->csc_idx == 0xa7) {
        v = (v & ~0x10) | (s->cmt_on ? 0x10 : 0);   /* GPIO_CS12 = VBB */
    } else if (s->csc_idx == 0xc2) {
        s->kstat &= ~0x02;                  /* the SCP software took the input byte */
        s->csc[0x95] &= ~0x40;
    } else if (s->csc_idx == 0xc3 || s->csc_idx == 0xc4) {
        v = s->ob;
    } else if (s->csc_idx == 0xc5) {
        v = s->kstat;
    }
    qemu_log_mask(LOG_UNIMP, "n9110: csc R %02x = %02x pc=%08x\n", s->csc_idx, v, e9_pc());
    return v;
}

static void e9_csc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    E9State *s = opaque;
    uint8_t i = s->csc_idx;

    if (addr == 0) {
        s->csc_idx = val;
        return;
    }
    qemu_log_mask(LOG_UNIMP, "n9110: csc W %02x = %02x pc=%08x\n", i, (uint8_t)val, e9_pc());
    if (e9_mwin_slot(i) >= 0) {
        s->mwin[s->csc[0x2b] & 3][e9_mwin_slot(i)] = val;
        e9_remap(s);
        return;
    }
    switch (i) {
    case 0x95:                              /* write 0 to clear [V: the BIOS clears bit 4 so] */
        s->csc[i] &= val;
        return;
    case 0x91:
        s->csc[i] = val;
        e9_kbd_check(s);
        return;
    case 0x9d:
        s->csc[i] = val & ~0x02;
        if (val & 0x02) {
            e9_nmi_done(s);
        } else {
            e9_xmi_recheck(s);
        }
        return;
    case 0xc1:
        s->csc[i] = (val & ~0x40) | (s->csc[i] & val & 0x40);   /* 6: write 0 to clear */
        return;
    case 0xc3:
    case 0xc4:
        s->csc[0x95] &= ~0x80;
        e9_scp_post(s, val);
        return;
    case 0xc5:
        s->kstat = (s->kstat & 0x2b) | (val & 0xd4);
        return;
    case 0xc6:
        if (!val) {
            timer_del(s->ktimer);
        } else if (!s->csc[0xc6]) {             /* (n + 2.5) * 3.91 ms */
            timer_mod(s->ktimer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      (int64_t)(val * 2 + 5) * 3910000 / 2);
        }
        s->csc[i] = val;
        return;
    case 0xc7:
        s->csc[i] = val;
        e9_kbd_check(s);
        return;
    case 0xa6:
        /*
         * GPIO_CS6 = PWRONx, the CMT's power key: a low pulse switches the phone side on or off;
         * VBB (GPIO_CS12, A7h bit 4) then reads whether it is powered, and it also enables the
         * keyboard buffer: GEOS takes no keys while it reads 0 [V: the PDA module's interface
         * description; I: the toggle]. VBB follows within 5 ms: GEOS's CMT driver (DA4C:06EC) pulses
         * PWRONx, then polls the power state only for 3 x 2 ticks and calls FatalError 0Dh ("Internal
         * error") if it is still off; with 64 ms that happened on every fresh 9110i boot [V: runs;
         * I: the real delay]
         */
        if ((s->csc[i] & 0x40) && !(val & 0x40)) {
            timer_mod(s->pwron, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 5);
        } else if (!(s->csc[i] & 0x40) && (val & 0x40)) {
            timer_del(s->pwron);
        }
        s->csc[i] = val;
        return;
    case 0xe5:                              /* bit 0: pin termination latch, done at once */
        s->csc[i] = val & ~0x01;            /* [V: register manual E5h; the BIOS polls it] */
        return;
    }
    s->csc[i] = val;
    if (i == 0x21 || (i >= 0x30 && i <= 0x35)) {
        e9_remap(s);
    }
}

static const MemoryRegionOps e9_csc_ops = {
    .read = e9_csc_read,
    .write = e9_csc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 1 },
};

static uint64_t e9_pcc_read(void *opaque, hwaddr addr, unsigned size)
{
    E9State *s = opaque;

    return addr ? s->pcc[s->pcc_idx] : s->pcc_idx;
}

static void e9_pcc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    E9State *s = opaque;
    uint8_t i = s->pcc_idx;

    if (addr == 0) {
        s->pcc_idx = val;
        return;
    }
    qemu_log_mask(LOG_UNIMP, "n9110: pcc W %02x = %02x pc=%08x\n", i, (uint8_t)val, e9_pc());
    s->pcc[i] = val;                /* no MMS windows here on the SC450 (above) */
}

static const MemoryRegionOps e9_pcc_ops = {
    .read = e9_pcc_read,
    .write = e9_pcc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 1 },
};

static uint64_t e9_gfx_read(void *opaque, hwaddr addr, unsigned size)
{
    E9State *s = opaque;

    return addr ? s->gfx[s->gfx_idx] : s->gfx_idx;
}

static void e9_gfx_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    E9State *s = opaque;

    if (addr == 0) {
        s->gfx_idx = val;
        return;
    }
    qemu_log_mask(LOG_UNIMP, "n9110: gfx W %02x = %02x pc=%08x\n", s->gfx_idx, (uint8_t)val,
                  e9_pc());
    s->gfx[s->gfx_idx] = val;
    if (s->gfx_idx == 0x4d || s->gfx_idx == 0x4f) {
        e9_remap(s);
    }
}

static const MemoryRegionOps e9_gfx_ops = {
    .read = e9_gfx_read,
    .write = e9_gfx_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 1 },
};

/* ---- port 92: fast A20 and reset ------------------------------------------------------------- */

/*
 * Soft reset (SRESET): the CPU core restarts at FFFF0h; the chip's registers are kept, except
 * the boot vector decode (21h[3]) is cleared. Reading port EFh, port 92h bit 0 and the SCP's FEh
 * command do it [V: register manual EFh, 21h[3]]. The BIOS's power-off and restart path reads EFh.
 */
static void e9_soft_reset_work(CPUState *cs, run_on_cpu_data d)
{
    cpu_reset(cs);
}

static void e9_soft_reset(E9State *s, const char *why)
{
    qemu_log_mask(LOG_UNIMP, "n9110: soft reset (%s) pc=%08x\n", why, e9_pc());
    s->csc[0x21] &= ~0x08;
    e9_remap(s);
    async_run_on_cpu(CPU(s->cpu), e9_soft_reset_work, RUN_ON_CPU_NULL);
    cpu_exit(CPU(s->cpu));
}

static uint64_t e9_pef_read(void *opaque, hwaddr addr, unsigned size)
{
    e9_soft_reset(opaque, "port EFh");
    return 0;
}

static void e9_pef_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
}

static const MemoryRegionOps e9_pef_ops = {
    .read = e9_pef_read,
    .write = e9_pef_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 1 },
};

static uint64_t e9_p92_read(void *opaque, hwaddr addr, unsigned size)
{
    return ((E9State *)opaque)->port92;
}

static void e9_p92_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    E9State *s = opaque;

    s->port92 = val & ~1;
    x86_cpu_set_a20(s->cpu, (val >> 1) & 1);
    if (val & 1) {
        e9_soft_reset(s, "port 92h");
    }
}

static const MemoryRegionOps e9_p92_ops = {
    .read = e9_p92_read,
    .write = e9_p92_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 1 },
};

/*
 * ---- the LCD ---------------------------------------------------------------------------------
 * 640 x 200 grey panel driven by the Élan's graphics controller in linear flat-mapped mode
 * (CSC DDh[1]): pixels from the DRAM frame buffer (gfx 4Dh/4Fh), DEh[5:4] = 1/2/4 bits a pixel,
 * DEh[3] inverts; with 43h[0] each 4-bit value is remapped through 44h-4Bh [V: register manual].
 * Drawn while the controller is on (DDh[2]) and the panel powered (gfx 50h[7]); N9110_LCD=1 draws
 * regardless. Line pitch = 640 pixels, most significant bits = left pixel [I: checked on the
 * picture].
 */
static bool e9_gfx_update(void *opaque)
{
    E9State *s = opaque;
    DisplaySurface *surf = qemu_console_surface(s->con);
    static const int depth[4] = { 1, 2, 4, 1 };
    int bpp = depth[s->csc[0xde] >> 4 & 3];
    int pitch = E9_LCD_W * bpp / 8;
    hwaddr base = e9_fb_base(s);
    bool on = ((s->csc[0xdd] & 0x04) && (s->gfx[0x50] & 0x80)) || getenv("N9110_LCD");
    uint32_t pal[16];

    for (int v = 0; v < 16; v++) {
        int g = v * 15 / ((1 << bpp) - 1);              /* to a 0..15 level */

        if (bpp == 4 && (s->gfx[0x43] & 1)) {
            g = s->gfx[0x44 + v / 2] >> (v & 1 ? 4 : 0) & 15;
        }
        if (s->csc[0xde] & 0x08) {
            g ^= 15;
        }
        /* 0 = the panel's light green-grey (as the 9000's), 15 = black [I: the colour is a look] */
        pal[v] = (0xb8 - g * 0xb8 / 15) << 16 | (0xc8 - g * 0xc8 / 15) << 8 | (0xa8 - g * 0xa8 / 15);
    }
    for (int y = 0; y < E9_LCD_H; y++) {
        uint32_t *d = (uint32_t *)((uint8_t *)surface_data(surf) + y * surface_stride(surf));
        const uint8_t *src = s->dram + ((base + y * pitch) & (E9_DRAM_SIZE - 1));

        for (int x = 0; x < E9_LCD_W; x++) {
            int bit = x * bpp;
            int v = src[bit / 8] >> (8 - bpp - bit % 8) & ((1 << bpp) - 1);

            d[x] = on && base + (y + 1) * pitch <= E9_DRAM_SIZE ? pal[v] : 0x404040;
        }
    }
    qemu_console_update_full(s->con);
    return true;
}

static const GraphicHwOps e9_disp_ops = {
    .gfx_update = e9_gfx_update,
};

/* ---- flash ----------------------------------------------------------------------------------- */

static BlockBackend *e9_chip_blk(int chip)
{
    QDict *opts = qdict_new();
    BlockBackend *blk;
    Error *err = NULL;

    qdict_put_str(opts, "driver", "raw");
    qdict_put_int(opts, "offset", chip * E9_CHIP_SIZE);
    qdict_put_int(opts, "size", E9_CHIP_SIZE);
    qdict_put_str(opts, "file.locking", "off");     /* three windows on one file */
    blk = blk_new_open(e9_flash, NULL, opts, BDRV_O_RDWR, &err);
    if (!blk) {
        error_report_err(err);
        exit(1);
    }
    return blk;
}

static void e9_flash_init(E9State *s, MachineState *machine)
{
    gchar *img = NULL;
    gsize len = 0;

    if (machine->firmware && !g_file_get_contents(machine->firmware, &img, &len, NULL)) {
        error_report("nokia9110: cannot read %s", machine->firmware);
        exit(1);
    }
    if (img && len != 2 * E9_CHIP_SIZE) {
        error_report("nokia9110: %s is %zu bytes, want the 4 MB dump (the two XIP chips)",
                     machine->firmware, (size_t)len);
        exit(1);
    }
    if (e9_flash && !g_file_test(e9_flash, G_FILE_TEST_EXISTS)) {
        g_autofree gchar *buf = g_malloc(E9_CHIPS * E9_CHIP_SIZE);

        if (!img) {
            error_report("nokia9110: %s is missing; give the 4 MB dump with -bios", e9_flash);
            exit(1);
        }
        memcpy(buf, img, len);
        memset(buf + len, 0xff, E9_CHIPS * E9_CHIP_SIZE - len);   /* RFD: erased */
        if (!g_file_set_contents(e9_flash, buf, E9_CHIPS * E9_CHIP_SIZE, NULL)) {
            error_report("nokia9110: cannot make %s", e9_flash);
            exit(1);
        }
    }
    if (!e9_flash && !img) {
        error_report("nokia9110: give the 4 MB dump with -bios FILE (or flash=FILE)");
        exit(1);
    }
    if (e9_flash) {
        g_autofree gchar *all = NULL;
        gsize n = 0;

        if (g_file_get_contents(e9_flash, &all, &n, NULL) && n == E9_CHIPS * E9_CHIP_SIZE) {
            e9_rfd_blank = true;
            for (gsize k = CHIP_ROM2 * E9_CHIP_SIZE; k < n && e9_rfd_blank; k++) {
                e9_rfd_blank = (uint8_t)all[k] == 0xff;
            }
        }
    }
    for (int i = 0; i < E9_CHIPS; i++) {
        static const char *names[E9_CHIPS] = { "n9110.flash-rom1", "n9110.flash-rom0",
                                               "n9110.flash-rom2" };
        DeviceState *fl = qdev_new(TYPE_PFLASH_CFI01);
        PFlashCFI01 *pf = PFLASH_CFI01(fl);

        if (e9_flash) {
            qdev_prop_set_drive(fl, "drive", e9_chip_blk(i));
        }
        qdev_prop_set_uint32(fl, "num-blocks", E9_CHIP_SIZE / E9_BLOCK);
        qdev_prop_set_uint64(fl, "sector-length", E9_BLOCK);
        qdev_prop_set_uint8(fl, "width", 2);
        qdev_prop_set_uint8(fl, "device-width", 2);
        qdev_prop_set_bit(fl, "nor-program", true);
        qdev_prop_set_bit(fl, "status-keeps-ready", true);
        /* [I] an Intel 16 Mbit part (28F160): the chip type is not known yet */
        qdev_prop_set_uint16(fl, "id0", 0x0089);
        qdev_prop_set_uint16(fl, "id1", 0x66a0);
        qdev_prop_set_string(fl, "name", names[i]);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(fl), &error_fatal);
        s->chip[i] = pflash_cfi01_get_memory(pf);
        if (!e9_flash) {
            uint8_t *p = memory_region_get_ram_ptr(s->chip[i]);

            if (i * E9_CHIP_SIZE < len) {
                memcpy(p, img + i * E9_CHIP_SIZE, E9_CHIP_SIZE);
            } else {
                memset(p, 0xff, E9_CHIP_SIZE);
            }
        }
    }
    g_free(img);
}

/* ---- board ----------------------------------------------------------------------------------- */

static void e9_reset(void *opaque)
{
    E9State *s = opaque;

    memset(s->csc, 0, sizeof(s->csc));
    memset(s->pcc, 0, sizeof(s->pcc));
    memset(s->mwin, 0, sizeof(s->mwin));
    s->csc[0xc7] = 0xff;            /* columns and rows three-stated */
    s->csc[0xc8] = 0xff;
    s->csc[0xc9] = 0x3f;
    s->key_armed = true;
    s->nmi_busy = false;
    s->ob = 0;
    s->kstat = 0x14;                /* system flag, keyboard not inhibited [I] */
    timer_del(s->ktimer);
    s->cmt_on = false;
    timer_del(s->pwron);
    /* pin straps: ROMCS0 16 bits wide (CFG1:0 = 10) [I: a 1M x 16 boot chip] */
    s->csc[0x20] = 0x02;
    s->port92 = 0;
    e9_remap(s);
}

/* UART1 drives the infrared port: CSC EAh SELDEVICE = IrDA, SELMODE = slow-speed (the only mode GEOS uses) */
static bool e9_ir_on(void *opaque)
{
    E9State *s = opaque;

    return (s->csc[0xea] & 0x03) == 0x01;
}

static void e9_board_init(MachineState *machine)
{
    E9State *s = g_new0(E9State, 1);
    MemoryRegion *sys = get_system_memory();
    MemoryRegion *io = get_system_io();
    MemoryRegion *mr;
    ISABus *isa;
    qemu_irq *pic;

    e9 = s;
    {
        Object *cpu = object_new(machine->cpu_type);

        qdev_prop_set_uint32(DEVICE(cpu), "apic-id", 0);
        qdev_realize(DEVICE(cpu), NULL, &error_fatal);
        object_unref(cpu);
        s->cpu = X86_CPU(cpu);
    }

    memory_region_init(&s->bus, NULL, "n9110.bus", E9_BUS_SIZE);
    memory_region_add_subregion(sys, 0, &s->bus);
    memory_region_init_alias(&s->bus_top, NULL, "n9110.bus-top", &s->bus, 0, E9_BUS_SIZE);
    memory_region_add_subregion(sys, 4 * GiB - E9_BUS_SIZE, &s->bus_top);
    /* unclaimed CPU cycles go to the ISA bus: nothing there [I] */
    e9_unknown(&s->bus, 0, E9_BUS_SIZE, "n9110.isa", "isa", -10)->floating = true;

    for (int i = 0; i < E9_SPACES; i++) {
        static const char *nm[E9_SPACES] = { "n9110.rom0", "n9110.rom1", "n9110.rom2",
                                             "n9110.dram" };
        memory_region_init(&s->space[i], NULL, nm[i], E9_BUS_SIZE);
    }
    /* DRAM: 2 MB; above it the DRAM controller drives nothing (the BIOS sizes it) [I] */
    memory_region_add_subregion_overlap(&s->space[SP_DRAM], 0, machine->ram, 0);
    s->dram = memory_region_get_ram_ptr(machine->ram);
    e9_unknown(&s->space[SP_DRAM], 0, E9_BUS_SIZE, "n9110.dram-open", "dram", -10)->floating = true;

    e9_flash_init(s, machine);
    for (int sp = SP_ROM0; sp <= SP_ROM2; sp++) {
        static const int chip[3] = { CHIP_ROM0, CHIP_ROM1, CHIP_ROM2 };

        for (hwaddr a = 0; a < E9_BUS_SIZE; a += E9_CHIP_SIZE) {
            MemoryRegion *al = g_new0(MemoryRegion, 1);

            memory_region_init_alias(al, NULL, "n9110.rom-alias", s->chip[chip[sp]], 0, E9_CHIP_SIZE);
            memory_region_add_subregion(&s->space[sp], a, al);
        }
    }
    /* DRAM in the CPU space: everywhere but 640 KB..1 MB [V: user's manual 7.5.2] */
    e9_win(s, &s->dram_lo, "n9110.dram-lo", 0, 0, 0xa0000, SP_DRAM, 0);
    e9_win(s, &s->dram_hi, "n9110.dram-hi", 0, 0x100000, E9_BUS_SIZE - 0x100000, SP_DRAM, 0x100000);

    /* I/O: everything unknown is logged */
    e9_unknown(io, 0, 0x10000, "n9110.io", "io", -10);
    mr = g_new0(MemoryRegion, 1);
    memory_region_init_io(mr, NULL, &e9_csc_ops, s, "n9110.csc", 2);
    memory_region_add_subregion(io, 0x22, mr);
    mr = g_new0(MemoryRegion, 1);
    memory_region_init_io(mr, NULL, &e9_pcc_ops, s, "n9110.pcc", 2);
    memory_region_add_subregion(io, 0x3e0, mr);
    mr = g_new0(MemoryRegion, 1);
    memory_region_init_io(mr, NULL, &e9_gfx_ops, s, "n9110.gfx", 2);
    memory_region_add_subregion(io, 0x3d4, mr);
    mr = g_new0(MemoryRegion, 1);
    memory_region_init_io(mr, NULL, &e9_p92_ops, s, "n9110.port92", 1);
    memory_region_add_subregion(io, 0x92, mr);
    mr = g_new0(MemoryRegion, 1);
    memory_region_init_io(mr, NULL, &e9_pef_ops, s, "n9110.port-ef", 1);
    memory_region_add_subregion(io, 0xef, mr);

    isa = isa_bus_new(NULL, sys, io, &error_fatal);
    pic = i8259_init(isa, x86_allocate_cpu_irq());
    isa_bus_register_input_irqs(isa, pic);
    s->irq1 = isa_get_irq(NULL, 1);
    s->ktimer = timer_new_ns(QEMU_CLOCK_VIRTUAL, e9_ktimer_fire, s);
    s->pwron = timer_new_ms(QEMU_CLOCK_VIRTUAL, e9_pwron_fire, s);
    for (int i = 0; i < 2; i++) {
        mr = g_new0(MemoryRegion, 1);
        memory_region_init_io(mr, NULL, &e9_scp_ops[i], s, "n9110.scp", 1);
        memory_region_add_subregion_overlap(io, 0x60 + 4 * i, mr, 1);
    }
    i8254_pit_init(isa, 0x40, 0, NULL);
    mc146818_rtc_init(isa, 2000, NULL);
    /*
     * UART1 (RS-232 / IrDA, 3F8 IRQ4) from -serial; UART2 (2F8 IRQ3) is the CMT link, answered by the
     * stand-in CMT (nokia9110_cmt.c) [V: GEOS's CMT frames go out on it; I: PC addresses]
     */
    for (int i = 0; i < 2; i++) {
        DeviceState *uart = DEVICE(isa_new(TYPE_ISA_SERIAL));
        /* UART1 is RS-232 or the infrared port by CSC EAh (nokia9_irport.c) */
        Chardev *chr = i ? n9110_cmt_new()
                         : n9_irport_new("n9110-ir", e9_irda, serial_hd(0), serial_hd(1), e9_ir_on, s);

        qdev_prop_set_uint32(uart, "index", i);
        qdev_prop_set_chr(uart, "chardev", chr);
        isa_realize_and_unref(ISA_DEVICE(uart), isa, &error_fatal);
    }

    qemu_input_handler_activate(qemu_input_handler_register(NULL, &e9_key_handler));
    s->con = qemu_graphic_console_create(NULL, 0, &e9_disp_ops, s);
    qemu_console_resize(s->con, E9_LCD_W, E9_LCD_H);
    qemu_register_reset(e9_reset, s);

    s->lid_open = true;
    /*
     * N9110_KEYS=069,023,033: keys held from power-on, by their service name "0CR" (column C 0-7,
     * row R 0-9) [V: TINYCMD's "kbd 069 023 033" drives columns 6, 2, 3], released after 8 s
     * (virtual) [I: long enough for AUTOEXEC's check]
     */
    if (getenv("N9110_KEYS")) {
        g_auto(GStrv) k = g_strsplit(getenv("N9110_KEYS"), ",", -1);

        for (int i = 0; k[i]; i++) {
            int n = atoi(k[i]);

            if (n / 10 % 10 < 8) {
                s->keys[n / 10 % 10] |= 1 << (n % 10);
            }
        }
    } else if (e9_rfd_blank) {
        /*
         * H-n9110-format: a blank RFD (a new phone file) gets the service format: the board holds
         * Shift + Tab + F (069 023 033: AUTOEXEC runs "pre 1", the Format/Cancel question) and
         * then presses F1 = Format; NOKIAFMT formats B:, the phone restarts into GEOS [V: a run].
         */
        s->keys[6] |= 1 << 9;
        s->keys[2] |= 1 << 3;
        s->keys[3] |= 1 << 3;
        s->keys_f1 = true;
    }
    if (s->keys[2] | s->keys[3] | s->keys[6] || getenv("N9110_KEYS")) {
        s->keys_off = timer_new_ms(QEMU_CLOCK_VIRTUAL, e9_keys_step, s);
        timer_mod(s->keys_off, 8000);
    }
}

static char *e9_get_flash(Object *obj, Error **errp)
{
    return g_strdup(e9_flash);
}

static void e9_set_flash(Object *obj, const char *v, Error **errp)
{
    g_free(e9_flash);
    e9_flash = g_strdup(v);
}

static char *e9_get_irda(Object *obj, Error **errp)
{
    return g_strdup(e9_irda ? e9_irda : "");
}

static void e9_set_irda(Object *obj, const char *v, Error **errp)
{
    g_free(e9_irda);
    e9_irda = *v ? g_strdup(v) : NULL;
}

static void e9_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Nokia 9110 Communicator (PDA side, AMD Élan SC450, GEOS 3.0) bring-up board";
    mc->init = e9_board_init;
    mc->default_cpu_type = X86_CPU_TYPE_NAME("486");
    mc->default_ram_size = E9_DRAM_SIZE;
    mc->default_ram_id = "n9110.dram";
    mc->max_cpus = 1;
    object_class_property_add_str(oc, "irda", e9_get_irda, e9_set_irda);
    object_class_property_set_description(oc, "irda", "the IR link on the board's own UDP socket: "
                                          "udp:HOST:PORT@[LHOST]:LPORT (else the 2nd -serial)");
    object_class_property_add_str(oc, "flash", e9_get_flash, e9_set_flash);
    object_class_property_set_description(oc, "flash",
                                          "the phone's flash (6 MB: ROM1, ROM0, ROM2 chips; user data kept), made from -bios");
}

static const TypeInfo e9_type = {
    .name = MACHINE_TYPE_NAME("nokia9110"),
    .parent = TYPE_MACHINE,
    .class_init = e9_class_init,
};

static void e9_machine_init(void)
{
    type_register_static(&e9_type);
}

type_init(e9_machine_init)

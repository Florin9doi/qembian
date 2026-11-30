/*
 * Siemens SX1 (S60 1.2, Symbian 6.1 / EKA1, TI OMAP310) bring-up board: -M siemens-sx1.
 * docs/devices/siemens-sx1/bring-up.md has the evidence for every value here.
 *
 * QEMU's own -M sx1 (hw/arm/omap_sx1.c) is the SoC and a flash only: the original firmware stops in
 * its bootstrap. This board keeps QEMU's OMAP310 model (omap1.c: interrupt controllers, timers,
 * clocks, UARTs, LCD controller, MMC, GPIO, MPUIO keypad) and adds the phone around it:
 *   0x00000000  CS0: the 32 MB NOR flash, Intel command set, 16-bit [V: the bootstrap's 0x60/0xD0/0xFF
 *               sequence at 0x82C]. 0..16 MB = the EKA1 ROM (XIP at 0x50000000), 16..20 MB = TI's iBoot
 *               USB flasher (service mode), the rest = LFFS (C:) [I]. The flash is the phone's own
 *               file (flash=FILE, made from -bios on first use), so C: is kept across boots.
 *   0x10000000  SDRAM, 32 MB [I: QEMU's sx1]
 *   UART2       the modem link: GSM 07.10 mux to the TI Calypso, answered by siemens_sx1_modem.c
 *   GPIO 4      held high: the bootstrap waits for it before choosing the boot path (0x790) [V]
 *   CS1..CS3    catch-all: every unmodelled access logged ("sx1:"), reads return the last write
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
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
#include "hw/i2c/i2c.h"
#include "siemens_sx1_modem.h"
#include "ui/input.h"
#include "standard-headers/linux/input-event-codes.h"
#include "qemu/timer.h"

#define SX1_SDRAM_SIZE   (32 * MiB)
#define SX1_FLASH_SIZE   (32 * MiB)
#define SX1_FLASH_SECTOR (128 * KiB)   /* [I] as QEMU's sx1 */
#define SX1_FLASH_PARTITION (2 * MiB)

extern bool arm_no_align_fault_mmu_off;      /* patch 0042 (target/arm/tcg/hflags.c) */

static char *sx1_flash;             /* -M siemens-sx1,flash=FILE */
static char *sx1_isi;               /* -M siemens-sx1,isi=FILE: the modem's DSY IPC reply table */

/* ---- catch-all for unmodelled chip selects (as nokia9500.c's) ------------------------------- */

typedef struct {
    MemoryRegion mr;
    hwaddr base;
    GHashTable *mem;
    GHashTable *seen;
} Sx1Unknown;

static uint32_t sx1_pc(void)
{
    return current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0;
}

static void sx1_unknown_log(Sx1Unknown *u, hwaddr addr, bool wr, uint64_t val, unsigned size)
{
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    guint n = GPOINTER_TO_UINT(g_hash_table_lookup(u->seen, k));

    if (n < 16) {
        g_hash_table_insert(u->seen, k, GUINT_TO_POINTER(n + 1));
        qemu_log_mask(LOG_UNIMP, "sx1: %s %08" HWADDR_PRIx " %u %08" PRIx64 " pc=%08x%s\n",
                      wr ? "W" : "R", u->base + addr, size, val, sx1_pc(),
                      n + 1 == 16 ? " (further accesses not logged)" : "");
    }
}

static uint64_t sx1_unknown_read(void *opaque, hwaddr addr, unsigned size)
{
    Sx1Unknown *u = opaque;
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, GUINT_TO_POINTER((guint)(addr & ~3u))));
    uint64_t v = (w >> ((addr & 3) * 8)) & (size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1);

    sx1_unknown_log(u, addr, false, v, size);
    return v;
}

static void sx1_unknown_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sx1Unknown *u = opaque;
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, k));
    unsigned sh = (addr & 3) * 8;
    uint32_t mask = size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1) << sh;

    w = (w & ~mask) | (((uint32_t)val << sh) & mask);
    g_hash_table_insert(u->mem, k, GUINT_TO_POINTER(w));
    sx1_unknown_log(u, addr, true, val, size);
}

static const MemoryRegionOps sx1_unknown_ops = {
    .read = sx1_unknown_read,
    .write = sx1_unknown_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void sx1_unknown(MemoryRegion *sys, hwaddr base, uint64_t size, const char *name, int prio)
{
    Sx1Unknown *u = g_new0(Sx1Unknown, 1);

    u->base = base;
    u->mem = g_hash_table_new(g_direct_hash, g_direct_equal);
    u->seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    memory_region_init_io(&u->mr, NULL, &sx1_unknown_ops, u, name, size);
    memory_region_add_subregion_overlap(sys, base, &u->mr, prio);
}

/* ---- the NOR flash -------------------------------------------------------------------------- */

/*
 * flash=FILE is the phone: created from the -bios image (the full 32 MB dump) when missing, then
 * opened read-write so LFFS writes (C:) stay. Without flash=, the -bios image is used read-write
 * in memory only.
 */
static BlockBackend *sx1_flash_blk(MachineState *machine)
{
    QDict *opts;
    BlockBackend *blk;
    Error *err = NULL;

    if (!sx1_flash) {
        return NULL;
    }
    if (!g_file_test(sx1_flash, G_FILE_TEST_EXISTS)) {
        gchar *buf;
        gsize len;

        if (!machine->firmware || !g_file_get_contents(machine->firmware, &buf, &len, NULL)) {
            error_report("siemens-sx1: %s is missing; give the flash dump with -bios", sx1_flash);
            exit(1);
        }
        if (len != SX1_FLASH_SIZE || !g_file_set_contents(sx1_flash, buf, len, NULL)) {
            error_report("siemens-sx1: cannot make %s from %s (%zu bytes, want %u)",
                         sx1_flash, machine->firmware, (size_t)len, (unsigned)SX1_FLASH_SIZE);
            exit(1);
        }
        g_free(buf);
    }
    opts = qdict_new();
    qdict_put_str(opts, "driver", "raw");
    blk = blk_new_open(sx1_flash, NULL, opts, BDRV_O_RDWR, &err);
    if (!blk) {
        error_report_err(err);
        exit(1);
    }
    return blk;
}

static void sx1_flash_init(MachineState *machine)
{
    BlockBackend *blk = sx1_flash_blk(machine);
    DeviceState *fl = qdev_new(TYPE_PFLASH_CFI01);
    PFlashCFI01 *pf = PFLASH_CFI01(fl);

    if (blk) {
        qdev_prop_set_drive(fl, "drive", blk);
    }
    qdev_prop_set_uint32(fl, "num-blocks", SX1_FLASH_SIZE / SX1_FLASH_SECTOR);
    qdev_prop_set_uint64(fl, "sector-length", SX1_FLASH_SECTOR);
    /*
     * Read-while-write partitions: the kernel reads the OTP protection register (Read Identifier,
     * 0x90, offsets 0x81..0x84) of a block at boot (0x50006C0C) while it runs XIP from the same
     * chip. Without partitions the next instruction fetch read the ID space: prefetch abort at
     * 0x51000000. Intel L18 / L30, 256 Mbit: 16 partitions of 16 Mbit [I].
     */
    qdev_prop_set_uint32(fl, "partition-size", SX1_FLASH_PARTITION);
    /* a 64-byte write buffer, as the Intel L18/L30 (patch 0039): medflash.pdd's buffer is that size [V] */
    qdev_prop_set_uint8(fl, "write-buffer-log2", 6);
    /* programming clears bits only: medflash pads its buffer with 0xFF (patch 0041) */
    qdev_prop_set_bit(fl, "nor-program", true);
    qdev_prop_set_uint8(fl, "width", 2);
    qdev_prop_set_uint8(fl, "device-width", 2);
    /* Intel 28F256L18 IDs [I]: what medflash.pdd checks is not read yet */
    qdev_prop_set_uint16(fl, "id0", 0x0089);
    qdev_prop_set_uint16(fl, "id1", 0x880d);
    qdev_prop_set_string(fl, "name", "sx1.flash");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(fl), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(fl), 0, OMAP_CS0_BASE);
    /*
     * The flash's upper 16 MB also answers at CS1 (0x04000000). The v15 international firmware's LFFS
     * driver unlocks and mounts ROLF / C: at 0x040A0000.. (and the flasher's .plf files address that half
     * at 0x04xxxxxx) [V], while the dump's (Russian variant) used CS0 + 0x010A0000 [V]: both must reach
     * the same blocks. Two 16 MB chips on CS0 / CS1 with CS0 decoding 32 MB, or one 32 MB part on both
     * selects [I]; one device keeps the command state shared either way.
     */
    {
        MemoryRegion *hi = g_new(MemoryRegion, 1);

        memory_region_init_alias(hi, NULL, "sx1.flash-cs1", pflash_cfi01_get_memory(pf),
                                 SX1_FLASH_SIZE / 2, SX1_FLASH_SIZE / 2);
        memory_region_add_subregion_overlap(get_system_memory(), OMAP_CS1_BASE, hi, 0);
    }
    if (!blk) {
        gchar *buf;
        gsize len;

        if (!machine->firmware || !g_file_get_contents(machine->firmware, &buf, &len, NULL)) {
            error_report("siemens-sx1: give the flash dump with -bios FILE (or flash=FILE)");
            exit(1);
        }
        memcpy(memory_region_get_ram_ptr(pflash_cfi01_get_memory(pf)), buf,
               MIN(len, (gsize)SX1_FLASH_SIZE));
        g_free(buf);
    }
}

/* ---- I2C chips: register files that log their traffic -------------------------------------- */

/*
 * The chips on the OMAP's I2C bus are not identified yet. Each is a register file: the first byte
 * written after a start is the register pointer, the following bytes are written from it on, reads
 * return from it on (auto-increment) [I: the usual layout]. Every transfer is logged ("sx1-i2c"),
 * so the protocol each driver speaks can be read from a run.
 *   0x60  written by epower.dll ("Power Handler") at kernel start (0x50040400) [V]
 *   0x32  written right after (2-byte writes, retried for ever on NACK) [V]; the "Sofia" power /
 *         GPIO / backlight chip of the SX1 Linux port [I]
 */
#define TYPE_SX1_I2C_REGS "sx1-i2c-regs"
OBJECT_DECLARE_SIMPLE_TYPE(Sx1I2cRegs, SX1_I2C_REGS)

struct Sx1I2cRegs {
    I2CSlave parent_obj;
    uint8_t regs[256];
    uint8_t ptr;
    int n;                      /* bytes written in this transfer */
    GString *line;              /* the transfer, for the log */
};

static void sx1_i2c_flush(Sx1I2cRegs *s)
{
    if (s->line->len) {
        qemu_log_mask(LOG_UNIMP, "sx1-i2c %02x:%s\n", I2C_SLAVE(s)->address, s->line->str);
        g_string_truncate(s->line, 0);
    }
}

static int sx1_i2c_send(I2CSlave *i2c, uint8_t data)
{
    Sx1I2cRegs *s = SX1_I2C_REGS(i2c);

    if (s->n++ == 0) {
        s->ptr = data;
        g_string_append_printf(s->line, " W @%02x", data);
    } else {
        s->regs[s->ptr++] = data;
        g_string_append_printf(s->line, " %02x", data);
    }
    return 0;
}

static uint8_t sx1_i2c_recv(I2CSlave *i2c)
{
    Sx1I2cRegs *s = SX1_I2C_REGS(i2c);
    uint8_t v = s->regs[s->ptr++];

    g_string_append_printf(s->line, " r%02x", v);
    return v;
}

static int sx1_i2c_event(I2CSlave *i2c, enum i2c_event e)
{
    Sx1I2cRegs *s = SX1_I2C_REGS(i2c);

    if (e == I2C_START_RECV) {
        g_string_append_printf(s->line, " R @%02x", s->ptr);
    } else if (e == I2C_START_SEND || e == I2C_START_SEND_ASYNC) {
        s->n = 0;
    } else if (e == I2C_FINISH) {
        sx1_i2c_flush(s);
    }
    return 0;
}

static void sx1_i2c_init(Object *obj)
{
    SX1_I2C_REGS(obj)->line = g_string_new(NULL);
}

static void sx1_i2c_class_init(ObjectClass *oc, const void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(oc);

    k->send = sx1_i2c_send;
    k->recv = sx1_i2c_recv;
    k->event = sx1_i2c_event;
}

static const TypeInfo sx1_i2c_info = {
    .name = TYPE_SX1_I2C_REGS,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Sx1I2cRegs),
    .instance_init = sx1_i2c_init,
    .class_init = sx1_i2c_class_init,
};

static const uint8_t sx1_i2c_addrs[] = { 0x60, 0x32 };

/* ---- keypad -------------------------------------------------------------------------------- */

/*
 * The keypad is the OMAP MPUIO matrix that ekeyp.dll scans [V: ekeyp.dll 0x500417A4]: 7 steps, step 0
 * drives no column (direct keys), steps 1..6 drive columns 0..5 (KBC 0x3E..0x1F); rows are KBR bits 0..4.
 * The scan-code table (0x50041C0C, 5 rows x 7 steps) gives (row, column) below; key names from the S60
 * scan codes [I]. Host keys as the window's default set (eka1/tools/ngage_phone.py KEY_ROWS).
 * The two direct keys (step 0: wired to rows 3 and 4, scan codes 0xAB and 0xAA, EStdKeyDevice7/6) [V table]
 * are column 6 here: the driver never drives KBC bits 6..7 low, so QEMU's matrix reads such a key on
 * every step, as a key wired straight to its row; ekeyp.dll ignores the matrix while one is held.
 * Which is camera and which voice is [I].
 */
static const struct { unsigned key; int row, col; } SX1_KEYS[] = {
    { KEY_F4, 0, 0 },            /* End (0xC5) */
    { KEY_3, 0, 3 }, { KEY_2, 0, 4 }, { KEY_1, 0, 5 },
    { KEY_F3, 1, 0 },            /* Send (0xC4) */
    { KEY_BACKSPACE, 1, 1 },     /* C (0x01) */
    { KEY_LEFTSHIFT, 1, 2 },         /* edit (0x12) */
    { KEY_8, 1, 3 }, { KEY_6, 1, 4 }, { KEY_7, 1, 5 },
    { KEY_F5, 2, 0 },            /* Menu (0xB4) */
    { KEY_F1, 2, 1 },            /* left soft key (0xA4) */
    { KEY_F2, 2, 2 },            /* right soft key (0xA5) */
    { KEY_9, 2, 3 },
    { KEY_F10, 2, 4 },           /* # (0x7F) */
    { KEY_0, 2, 5 },
    { KEY_UP, 3, 0 }, { KEY_RIGHT, 3, 1 }, { KEY_DOWN, 3, 2 },
    { KEY_ENTER, 3, 3 },           /* select (0xA7) */
    { KEY_LEFT, 3, 4 },
    { KEY_4, 4, 3 }, { KEY_5, 4, 4 },
    { KEY_KPASTERISK, 4, 5 },   /* * (0x2A) */
    { KEY_F6, 4, 6 },                   /* direct key 0xAA [I: voice] */
    { KEY_F7, 3, 6 },                   /* direct key 0xAB [I: camera] */
};

static struct omap_mpu_state_s *sx1_mpu;

static void sx1_key_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    if (evt->type != INPUT_EVENT_KIND_KEY) {
        return;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(SX1_KEYS); i++) {
        if (SX1_KEYS[i].key == evt->key.key) {
            omap_mpuio_key(sx1_mpu->mpuio, SX1_KEYS[i].row, SX1_KEYS[i].col, evt->key.down);
            return;
        }
    }
}

static const QemuInputHandler sx1_key_handler = {
    .name  = "siemens-sx1 keypad",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = sx1_key_event,
};

/* ---- the board ------------------------------------------------------------------------------ */

static QEMUTimer *sx1_lines_timer;

/* Input lines the phone's hardware holds; set after the GPIO block's own reset cleared them */
static void sx1_lines(void *opaque)
{
    /* GPIO 4: the bootstrap's wait at 0x790 [V]; what the line is (power on, charger) [I] */
    qemu_irq_raise(qdev_get_gpio_in(sx1_mpu->gpio, 4));
}

static void sx1_reset(void *opaque)
{
    timer_mod(sx1_lines_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

static void sx1_board_init(MachineState *machine)
{
    MemoryRegion *sys = get_system_memory();
    struct omap_mpu_state_s *mpu;

    memory_region_add_subregion(sys, OMAP_EMIFF_BASE, machine->ram);
    /* UART2: the modem (07.10 mux), modelled on the board (siemens_sx1_modem.c) */
    omap1_uart_chr[1] = sx1_modem_new();
    if (sx1_isi) {
        sx1_modem_load_replies(sx1_isi);
    }
    if (sx1_flash) {
        /* the modem's clock lives next to the flash: the phone's own time survives a restart */
        g_autofree char *clock = g_strdup_printf("%s.clock", sx1_flash);

        sx1_modem_set_clock_file(clock);
    }
    /* OMAP UART behaviour: EFR in configuration mode B, level THR interrupt (patch 0036) */
    omap1_uart_omap_mode = 1u << 1;
    arm_no_align_fault_mmu_off = true;    /* bootstrap flash-status LDR at 0x42 (patch 0042) */
    /* the panel keeps its image: videodriver.dll sends one frame per update (patch 0040) */
    omap_lcdc_panel_memory = true;
    mpu = omap310_mpu_init(machine->ram, machine->cpu_type);
    sx1_flash_init(machine);
    sx1_unknown(sys, OMAP_CS0_BASE + SX1_FLASH_SIZE, OMAP_CS0_SIZE - SX1_FLASH_SIZE, "sx1.cs0", -10);
    sx1_unknown(sys, OMAP_CS1_BASE, 0x04000000, "sx1.cs1", -10);
    sx1_unknown(sys, OMAP_CS2_BASE, 0x04000000, "sx1.cs2", -10);
    sx1_unknown(sys, OMAP_CS3_BASE, 0x04000000, "sx1.cs3", -10);
    /* UART2's OMAP registers past the 16550 ones (MDR1, SCR, SSR, ...): QEMU models none [I: debug] */
    sx1_unknown(sys, 0xfffb0820, 0x7e0, "sx1.uart2x", -10);

    for (unsigned i = 0; i < ARRAY_SIZE(sx1_i2c_addrs); i++) {
        i2c_slave_create_simple(omap_i2c_bus(mpu->i2c[0]), TYPE_SX1_I2C_REGS, sx1_i2c_addrs[i]);
    }

    {
        /* the modem's wake-up line: which MPUIO pin is being found (SX1_WAKE=N) [I] */
        const char *w = getenv("SX1_WAKE");

        if (w) {
            sx1_modem_set_wake(omap1_uart_chr[1], omap_mpuio_in_get(mpu->mpuio)[atoi(w)]);
        }
    }
    sx1_mpu = mpu;
    qemu_input_handler_activate(qemu_input_handler_register(NULL, &sx1_key_handler));
    sx1_lines_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sx1_lines, NULL);
    qemu_register_reset(sx1_reset, NULL);
}

static char *sx1_get_flash(Object *obj, Error **errp)
{
    return g_strdup(sx1_flash);
}

static void sx1_set_flash(Object *obj, const char *v, Error **errp)
{
    g_free(sx1_flash);
    sx1_flash = g_strdup(v);
}

static char *sx1_get_isi(Object *obj, Error **errp)
{
    return g_strdup(sx1_isi);
}

static void sx1_set_isi(Object *obj, const char *v, Error **errp)
{
    g_free(sx1_isi);
    sx1_isi = g_strdup(v);
}

static void sx1_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Siemens SX1 (OMAP310, Series 60 1.2, Symbian 6.1 EKA1) bring-up board";
    mc->init = sx1_board_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("ti925t");
    mc->default_ram_size = SX1_SDRAM_SIZE;
    mc->default_ram_id = "sx1.sdram";
    object_class_property_add_str(oc, "flash", sx1_get_flash, sx1_set_flash);
    object_class_property_set_description(oc, "flash", "the phone's flash (C: kept), made from -bios");
    object_class_property_add_str(oc, "isi", sx1_get_isi, sx1_set_isi);
    object_class_property_set_description(oc, "isi", "the modem's DSY IPC reply table (siemens_sx1_modem.c)");
}

static const TypeInfo sx1_type = {
    .name = MACHINE_TYPE_NAME("siemens-sx1"),
    .parent = TYPE_MACHINE,
    .class_init = sx1_class_init,
    .interfaces = arm_machine_interfaces,
};

static void sx1_machine_init(void)
{
    type_register_static(&sx1_type);
    type_register_static(&sx1_i2c_info);
}

type_init(sx1_machine_init)

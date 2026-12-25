/*
 * Nokia 9500 Communicator (RA-2, S80 2nd edition, Symbian 7.0s / EKA1) bring-up board: -M nokia9500.
 * docs/devices/nokia-9500-ra2/bring-up.md has the evidence for every value here.
 *
 * The SoC is QEMU's own OMAP310/1510 model (hw/arm/omap1.c, as -M sx1): interrupt controllers,
 * timers, clocks, UARTs, LCD controller, MMC, GPIO. This file adds the phone around it:
 *   0x00000000  CS0: a two-word boot stub standing in for the DiskOnChip loader (H-ra2-loader)
 *   0x10000000  SDRAM, 64 MB (bootstrap bank table, ROM 0x7F0) [V]
 *   0x10600000  the core ROM image (the C record of RA2n6270.c01, unpacked) [V load address]
 *   0x11800000  the variant image (V record of .l18) [V load address]
 *   0xFFFB0800  UART2 replaced by the XBUS link to a modelled modem (ra2_uart, nokia9500_xbus.c)
 *   I2C 0x56    the keyboard controller: keys and the lid (nokia9500_kbd.c; machine properties
 *               cover-open, kbd-byte)
 *   Microwire CS0: the cover display (nokia9500_cover.c, its own graphic console; the inner panel
 *               is the OMAP LCD controller's console 0)
 *   0xFFFB9800  UART3 replaced by the IrDA port in SIR mode (9500: nokia9500_ir.h, the IR link of
 *               ngage_irlink.c)
 *   CS1..CS3    catch-all: every unmodelled access logged ("nokia9500:"), reads return the last
 *               write (so polling loops and probes show up)
 * Options: -M nokia9500,ppm=DIR[,isi=FILE][,flash=FILE][,irda=udp:HOST:PORT@[LHOST]:LPORT]  DIR =
 *          eka1/ra2/images (ra2_extract.py output), isi = the modem's ISI reply table (ngage_isi.c format),
 *          flash = C: kept across boots, irda = the IR link's UDP socket (9500; without it IR is not linked)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/arm/omap.h"
#include "hw/core/boards.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "system/address-spaces.h"
#include "target/arm/cpu.h"
#include "target/arm/cpregs.h"
#include "qemu/cutils.h"
#include "qemu/bswap.h"
#include "system/reset.h"
#include "system/memory.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "qemu/timer.h"
#include "ngage_isi.h"
#include "nokia9500_xbus.h"
#include "nokia9500_cover.h"
#include "nokia9500_kbd.h"
#include "nokia9500_cam.h"
#include "nokia7710_input.h"
#include "nokia6630_soc.h"
#include "nokia6630_uartext.h"
#include "nokia770_dsp.h"
#include "nokia9500_ir.h"
#include "ngage_irlink.h"

#define RA2_SDRAM_SIZE   (64 * MiB)
#define RA2_CORE_LOAD    0x10600000     /* both phones' core ROM image (9500 C record, 7710 r06) [V] */

static char *ra2_images;            /* -M nokia9500,ppm=DIR */
static char *ra2_isi;               /* -M nokia9500,isi=FILE */
static char *ra2_flash;             /* -M nokia9500,flash=FILE: C: kept across boots */
static char *ra2_irda;              /* -M nokia9500,irda=udp:HOST:PORT@[LHOST]:LPORT: the IR link */
static char *rm1_mmc;               /* -M nokia6630,mmc=FILE: the memory card */
static int ra2_flash_fd = -1;
static char *ra2_dsp;               /* dsp=, then ra2_dsp_init's decision: src/c55x runs the phone's program, or NULL: no DSP */
static char *ra2_dsp_rom;           /* dsp-rom=FILE: the DSP's mask ROM (the BB5 phones' video, AAC and AMR tables) */

/* ---- catch-all for unmodelled chip selects (as ngage.c's) ---------------------------------- */

typedef struct {
    MemoryRegion mr;
    hwaddr base;
    GHashTable *mem;
    GHashTable *seen;
} Ra2Unknown;

static uint32_t ra2_pc(void)
{
    return current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0;
}

static void ra2_unknown_log(Ra2Unknown *u, hwaddr addr, bool wr, uint64_t val, unsigned size)
{
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    guint n = GPOINTER_TO_UINT(g_hash_table_lookup(u->seen, k));

    if (n < 16) {
        g_hash_table_insert(u->seen, k, GUINT_TO_POINTER(n + 1));
        qemu_log_mask(LOG_UNIMP, "ngage: %s %08" HWADDR_PRIx " %u %08" PRIx64 " pc=%08x%s\n",
                      wr ? "W" : "R", u->base + addr, size, val, ra2_pc(),
                      n + 1 == 16 ? " (further accesses not logged)" : "");
    }
}

static uint64_t ra2_unknown_read(void *opaque, hwaddr addr, unsigned size)
{
    Ra2Unknown *u = opaque;
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, GUINT_TO_POINTER((guint)(addr & ~3u))));
    uint64_t v;

    if (u->base + (addr & ~3u) == 0x1038) {
        /* DiskOnChip status: MedDoc's power callback (0x500611B4) waits for bit 0 [V static] */
        w |= 1;
    }
    v = (w >> ((addr & 3) * 8)) & (size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1);
    ra2_unknown_log(u, addr, false, v, size);
    return v;
}

static void ra2_unknown_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Ra2Unknown *u = opaque;
    gpointer k = GUINT_TO_POINTER((guint)(addr & ~3u));
    uint32_t w = GPOINTER_TO_UINT(g_hash_table_lookup(u->mem, k));
    unsigned sh = (addr & 3) * 8;
    uint32_t mask = size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1) << sh;

    w = (w & ~mask) | (((uint32_t)val << sh) & mask);
    g_hash_table_insert(u->mem, k, GUINT_TO_POINTER(w));
    ra2_unknown_log(u, addr, true, val, size);
}

static const MemoryRegionOps ra2_unknown_ops = {
    .read = ra2_unknown_read,
    .write = ra2_unknown_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void ra2_unknown(MemoryRegion *sys, hwaddr base, uint64_t size, const char *name, int prio)
{
    Ra2Unknown *u = g_new0(Ra2Unknown, 1);

    u->base = base;
    u->mem = g_hash_table_new(g_direct_hash, g_direct_equal);
    u->seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    memory_region_init_io(&u->mr, NULL, &ra2_unknown_ops, u, name, size);
    memory_region_add_subregion_overlap(sys, base, &u->mr, prio);
}

/* ---- block device for the TrueFFS stand-in (H-ra2-doc) ------------------------------------------ */
/*
 * The phone keeps its ROFS, ROFx and C: on a DiskOnChip behind M-Systems' TrueFFS (DiskOnChip.dll).
 * Until the DiskOnChip itself is modelled, a stand-in for DiskOnChip.dll's API asks this device for
 * sectors. Registers (32-bit, at RA2_BLK_BASE):
 *   +00 W command: 1 read, 2 write, 3 info (size of the partition into +18)
 *   +04 partition, +08 first sector (512 bytes), +0C sector count, +10 buffer (virtual, the caller's)
 *   +14 R result: 0 ok, -1 bad partition, -2 out of range, -3 buffer not mapped
 *   +18 R partition size in sectors (after info)
 * Partitions (MedDoc.pdd's TrueFFS numbering [V static]): 0 = C: (FAT16, 163808 sectors [V boot
 * sector]; EFile mounts it: a blank partition 0 gave KErrCorrupt and EStart's format query), 1 = a
 * 1 KB directory (count at +0x28, entries of 0x28 bytes from +0x34: id, byte offset, sectors) then
 * ROFS (id 5) and ROFx (id 6) back to back, 2 = only sized, blank [I]. Writes stay in memory.
 */
#define RA2_BLK_BASE 0xfff0f000      /* in the kernel's peripheral mapping (virtual 0x5800F000) */

typedef struct {
    const char *file;               /* under ppm=: "RA2n6270.c01/r02-" prefix of a .bin */
    const char *prefix;
    uint32_t sectors;               /* 0 = the image's size */
    uint8_t *data;
    uint32_t len;
} Ra2Part;

static Ra2Part ra2_parts_9300[] = {
    { "RAE6n6270.u18", "r01-", 163808 },        /* 0: C: (EFile reads its boot sector) [V] */
    { NULL, NULL, 0 },                          /* 1: directory + ROFS + ROFx (ra2_part1) */
    { NULL, NULL, 2048 },                       /* 2: asked for its size only; blank [I] */
};

static Ra2Part ra2_parts_9300i[] = {
    { "RA8n6270.u18", "r01-", 163808 },         /* 0: C: (EFile reads its boot sector) [V] */
    { NULL, NULL, 0 },                          /* 1: directory + ROFS + ROFx (ra2_part1) */
    { NULL, NULL, 2048 },                       /* 2: asked for its size only; blank [I] */
};

static Ra2Part ra2_parts_9500[] = {
    { "RA2n6270.u18", "r01-", 163808 },         /* 0: C: (EFile reads its boot sector) [V] */
    { NULL, NULL, 0 },                          /* 1: directory + ROFS + ROFx (ra2_part1) */
    { NULL, NULL, 2048 },                       /* 2: asked for its size only; blank [I] */
};

/* Nokia 7710: the same TrueFFS / MedDoc scheme [I until the first run]; the factory C: is c1u r05 */
static Ra2Part ra2_parts_7710[] = {
    { "RM12mPR4.10.0.c1u", "r05-", 174048 },    /* 0: C: (FAT16, 174048 sectors in its boot sector; the record holds the first 240) [V] */
    { NULL, NULL, 0 },                          /* 1: directory + ROFS (no ROFx on this phone) */
    { NULL, NULL, 2048 },                       /* 2: blank [I] */
};

/*
 * One phone on this board. The 9500 and the 7710 share the OMAP1510, the XBUS modem link, the
 * DiskOnChip/TrueFFS scheme and the DSP bridge; they differ in images, addresses in the ROM and the
 * input / display hardware around the SoC (docs/devices/nokia-7710-rm12/bring-up.md).
 */
typedef struct {
    const char *machine;            /* "nokia9500" */
    const char *core_file, *core_prefix, *core_tag;
    const char *var_file, *var_prefix, *var_tag;
    hwaddr var_load;                /* the variant / extension ROM image in SDRAM */
    const char *rofs_file, *rofs_prefix, *rofx_file, *rofx_prefix;  /* partition 1 (rofx may be NULL) */
    Ra2Part *parts;
    unsigned nparts;
    const uint32_t (*doc_exports)[2];   /* DiskOnChip.dll export thunk -> stand-in symbol */
    unsigned ndoc_exports;
    const uint8_t *doc_stub;
    size_t doc_stub_len;
    uint32_t doc_stub_va;
    /*
     * The DSP bridge (Ehwaomap.pdd, BridgeApi), Bal.dll + Dasfgwc.dll and DeviceManagementServer are the
     * same binaries on both phones, relocated: the 9500's patch addresses + these deltas [V: word compare]
     */
    uint32_t ehwa_delta, bal_delta, dms_delta;
    const uint8_t *bal_stub;        /* bal_standin_ra2.S assembled at 0x50925ECC + bal_delta */
    size_t bal_stub_len;
    void (*patches)(void);          /* phone-specific ROM patches at reset */
    bool dsp;                       /* its DSP program (baseimage.dof) runs on the C55x core */
    void (*devices)(MachineState *machine, struct omap_mpu_state_s *mpu);
} Ra2Phone;

static const Ra2Phone *ra2_phone;

typedef struct {
    MemoryRegion mr;
    uint32_t r[8];
    unsigned logged;           /* commands logged (-d unimp), at most 400 */
} Ra2Blk;

static bool ra2_read_bin(const char *file, const char *prefix, gchar **buf, gsize *len)
{
    g_autofree char *dir = g_build_filename(ra2_images, file, NULL);
    GDir *d = g_dir_open(dir, 0, NULL);
    const char *name;
    bool ok = false;

    while (d && !ok && (name = g_dir_read_name(d))) {
        if (g_str_has_prefix(name, prefix) && g_str_has_suffix(name, ".bin")) {
            g_autofree char *path = g_build_filename(dir, name, NULL);
            ok = g_file_get_contents(path, buf, len, NULL);
        }
    }
    if (d) {
        g_dir_close(d);
    }
    return ok;
}

/* partition 1: the directory MedDoc reads (sectors 0-1), then ROFS (id 5) and ROFx (id 6) */
static void ra2_part1(Ra2Part *p)
{
    g_autofree gchar *rofs = NULL, *rofx = NULL;
    gsize lr, lr0, lx;
    uint8_t *dir;

    lx = 0;
    if (!ra2_read_bin(ra2_phone->rofs_file, ra2_phone->rofs_prefix, &rofs, &lr) ||
        (ra2_phone->rofx_file &&
         !ra2_read_bin(ra2_phone->rofx_file, ra2_phone->rofx_prefix, &rofx, &lx))) {
        error_report("%s: ROFS / ROFx images missing in %s", ra2_phone->machine, ra2_images);
        exit(1);
    }
    lr0 = lr;
    lr = ROUND_UP(lr, 512);                 /* the 7710's ROFS record is not a sector multiple */
    p->len = 0x400 + lr + lx;
    p->data = g_malloc0(p->len);
    dir = p->data;
    dir[0x28] = rofx ? 2 : 1;
    stl_le_p(dir + 0x34, 5);
    stl_le_p(dir + 0x38, 0x400);
    stl_le_p(dir + 0x3c, lr / 512);
    memcpy(p->data + 0x400, rofs, lr0);
    if (rofx) {
        stl_le_p(dir + 0x5c, 6);
        stl_le_p(dir + 0x60, 0x400 + lr);
        stl_le_p(dir + 0x64, lx / 512);
        memcpy(p->data + 0x400 + lr, rofx, lx);
    }
    info_report("nokia9500: block partition 1: ROFS %zu + ROFx %zu bytes", (size_t)lr, (size_t)lx);
}

static void ra2_part_load(Ra2Part *p)
{
    if (!p->file) {
        if (p->sectors) {
            p->len = p->sectors * 512;
            p->data = g_malloc0(p->len);
        } else {
            ra2_part1(p);
        }
        return;
    }
    g_autofree char *dir = g_build_filename(ra2_images, p->file, NULL);
    GDir *d = g_dir_open(dir, 0, NULL);
    const char *name;

    while (d && (name = g_dir_read_name(d))) {
        if (g_str_has_prefix(name, p->prefix) && g_str_has_suffix(name, ".bin")) {
            g_autofree char *path = g_build_filename(dir, name, NULL);
            gchar *buf;
            gsize len;

            if (g_file_get_contents(path, &buf, &len, NULL)) {
                uint32_t total = MAX(len, (gsize)p->sectors * 512);

                p->data = g_malloc0(total);
                memcpy(p->data, buf, len);
                p->len = total;
                g_free(buf);
                info_report("nokia9500: block partition %s -> %u sectors", name, total / 512);
            }
        }
    }
    if (d) {
        g_dir_close(d);
    }
}

static uint64_t ra2_blk_read(void *opaque, hwaddr addr, unsigned size)
{
    Ra2Blk *b = opaque;

    return addr < sizeof(b->r) ? b->r[addr >> 2] : 0;
}

static void ra2_blk_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Ra2Blk *b = opaque;
    uint32_t part, sec, cnt, va;
    Ra2Part *p;

    if (addr >= sizeof(b->r)) {
        return;
    }
    b->r[addr >> 2] = val;
    if (addr != 0) {
        return;
    }
    part = b->r[1];
    sec = b->r[2];
    cnt = b->r[3];
    va = b->r[4];
    if (b->logged < 400) {
        b->logged++;
        qemu_log_mask(LOG_UNIMP, "nokia9500-blk: cmd %u part %u sector %u count %u buf %08x\n",
                      (unsigned)val, part, sec, cnt, va);
    }
    if (part >= ra2_phone->nparts || !ra2_phone->parts[part].data) {
        b->r[5] = -1;
        return;
    }
    p = &ra2_phone->parts[part];
    if (val == 3) {
        b->r[6] = p->len / 512;
        b->r[5] = 0;
        return;
    }
    if ((uint64_t)(sec + cnt) * 512 > p->len) {
        b->r[5] = -2;
        qemu_log_mask(LOG_UNIMP, "nokia9500-blk: part %u sector %u+%u out of range\n", part, sec, cnt);
        return;
    }
    if (!current_cpu || cpu_memory_rw_debug(current_cpu, va, p->data + (uint64_t)sec * 512,
                                            (uint64_t)cnt * 512, val == 1)) {
        b->r[5] = -3;
        return;
    }
    if (val == 2 && part == 0 && ra2_flash_fd >= 0 &&
        pwrite(ra2_flash_fd, p->data + (uint64_t)sec * 512, (size_t)cnt * 512, (off_t)sec * 512) !=
        (ssize_t)cnt * 512) {
        warn_report("%s: flash file: write of sectors %u+%u failed", ra2_phone->machine, sec, cnt);
    }
    b->r[5] = 0;
}

/*
 * flash=FILE: C: (partition 0) kept across boots. The file is the partition's image (sparse); a file of
 * another size (or none) starts from the factory image, written there first. Each write is written
 * through, so the file is consistent whenever QEMU is stopped.
 */
static void ra2_flash_open(Ra2Part *p)
{
    struct stat st;

    if (!ra2_flash) {
        return;
    }
    ra2_flash_fd = open(ra2_flash, O_RDWR | O_CREAT, 0644);
    if (ra2_flash_fd < 0) {
        error_report("%s: flash=%s: %s", ra2_phone->machine, ra2_flash, strerror(errno));
        exit(1);
    }
    if (fstat(ra2_flash_fd, &st) == 0 && st.st_size == p->len &&
        pread(ra2_flash_fd, p->data, p->len, 0) == (ssize_t)p->len) {
        info_report("%s: C: from %s", ra2_phone->machine, ra2_flash);
        return;
    }
    /* new phone: the factory C:, written sparsely (zero 64 KB blocks skipped) */
    if (ftruncate(ra2_flash_fd, 0) || ftruncate(ra2_flash_fd, p->len)) {
        error_report("%s: flash=%s: cannot size it", ra2_phone->machine, ra2_flash);
        exit(1);
    }
    for (uint32_t o = 0; o < p->len; o += 0x10000) {
        uint32_t n = MIN(0x10000u, p->len - o);

        if (!buffer_is_zero(p->data + o, n) && pwrite(ra2_flash_fd, p->data + o, n, o) != n) {
            error_report("%s: flash=%s: write failed", ra2_phone->machine, ra2_flash);
            exit(1);
        }
    }
    info_report("%s: C: factory image -> %s", ra2_phone->machine, ra2_flash);
}

static const MemoryRegionOps ra2_blk_ops = {
    .read = ra2_blk_read, .write = ra2_blk_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- images ---------------------------------------------------------------------------------- */

/* load the one file in DIR/SUB whose name starts with PREFIX and contains TAG at SDRAM address */
static size_t ra2_load(const char *sub, const char *prefix, const char *tag, hwaddr addr)
{
    g_autofree char *dir = g_build_filename(ra2_images, sub, NULL);
    GDir *d = g_dir_open(dir, 0, NULL);
    const char *name;
    size_t n = 0;

    if (!d) {
        error_report("nokia9500: ppm=%s: no %s", ra2_images, sub);
        exit(1);
    }
    while ((name = g_dir_read_name(d))) {
        if (g_str_has_prefix(name, prefix) && strstr(name, tag) && g_str_has_suffix(name, ".img")) {
            g_autofree char *path = g_build_filename(dir, name, NULL);
            g_autofree char *buf = NULL;
            gsize len;

            if (!g_file_get_contents(path, &buf, &len, NULL)) {
                error_report("nokia9500: cannot read %s", path);
                exit(1);
            }
            address_space_write_rom(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED, buf, len);
            info_report("nokia9500: %s -> %08" HWADDR_PRIx " (%zu bytes)", name, addr, (size_t)len);
            n = len;
            break;
        }
    }
    g_dir_close(d);
    if (!n) {
        error_report("nokia9500: no %s*%s*.img in %s", prefix, tag, dir);
        exit(1);
    }
    return n;
}

/*
 * H-ra2-loader: on the phone a loader reads the images from the DiskOnChip into SDRAM and starts
 * the core's bootstrap [I: load addresses in the flash file; MedDoc.pdd]. Until the DiskOnChip is
 * modelled, the board puts the images there itself and CS0 holds two words: ldr pc, [pc, #-4];
 * .word 0x10600000 (the core's reset vector).
 */
static const uint32_t ra2_boot_stub[] = { 0xe51ff004, RA2_CORE_LOAD };

#include "ngage_ra2_doc_stub.h"
#include "ngage_rae6_doc_stub.h"
#include "ngage_ra8_doc_stub.h"

/* ROM virtual address -> its physical address in the SDRAM copy of the core */
#define RA2_CORE_PHYS(va) (RA2_CORE_LOAD + ((va) - 0x50000000))

static void ra2_put32(uint32_t va, uint32_t w)
{
    uint8_t b[4];

    stl_le_p(b, w);
    address_space_write_rom(&address_space_memory, RA2_CORE_PHYS(va), MEMTXATTRS_UNSPECIFIED, b, 4);
}

static uint32_t ra2_branch(uint32_t from, uint32_t to)
{
    return 0xea000000 | (((to - (from + 8)) >> 2) & 0x00ffffff);
}

static const uint32_t ra2_doc_exports_9300[][2] = {
    { 0x50064ec0, NGAGE_RAE6_DOC_NOS_SYM_doc_flcall },     /* ord 1 flCall */
    { 0x50064ec8, NGAGE_RAE6_DOC_NOS_SYM_doc_ord2 },       /* ord 2 */
    { 0x50064ec4, NGAGE_RAE6_DOC_NOS_SYM_doc_exit },       /* ord 3 flExit */
    { 0x50064edc, NGAGE_RAE6_DOC_NOS_SYM_doc_setenv },     /* ord 4 flSetEnvAll */
    { 0x50064ecc, NGAGE_RAE6_DOC_NOS_SYM_doc_setbase },    /* ord 5 setDocBase */
};

static const uint32_t ra2_doc_exports_9300i[][2] = {
    { 0x50067a60, NGAGE_RA8_DOC_NOS_SYM_doc_flcall },      /* ord 1 flCall */
    { 0x50067a68, NGAGE_RA8_DOC_NOS_SYM_doc_ord2 },        /* ord 2 */
    { 0x50067a64, NGAGE_RA8_DOC_NOS_SYM_doc_exit },        /* ord 3 flExit */
    { 0x50067a7c, NGAGE_RA8_DOC_NOS_SYM_doc_setenv },      /* ord 4 flSetEnvAll */
    { 0x50067a6c, NGAGE_RA8_DOC_NOS_SYM_doc_setbase },     /* ord 5 setDocBase */
};

/*
 * H-ra2-doc: DiskOnChip.dll's exports (directory 0x5007F224, each a one-word thunk at 0x50065F20.. [V]) branch into the TrueFFS stand-in,
 * copied over the DLL's text after its entry point (0x500623D4, a single branch the kernel calls).
 */
static const uint32_t ra2_doc_exports_9500[][2] = {
    { 0x50065f20, NGAGE_RA2_DOC_NOS_SYM_doc_flcall },      /* ord 1 flCall */
    { 0x50065f28, NGAGE_RA2_DOC_NOS_SYM_doc_ord2 },        /* ord 2 (a branch to 0x50068154) */
    { 0x50065f24, NGAGE_RA2_DOC_NOS_SYM_doc_exit },        /* ord 3 flExit */
    { 0x50065f3c, NGAGE_RA2_DOC_NOS_SYM_doc_setenv },      /* ord 4 flSetEnvAll */
    { 0x50065f2c, NGAGE_RA2_DOC_NOS_SYM_doc_setbase },     /* ord 5 setDocBase */
};

/*
 * H-rm12-doc: the 7710's DiskOnChip.dll (0x500AC160) is another TrueFFS build with the same export
 * thunks (same words, export directory 0x500C5504) [V]; the 9500's stand-in, assembled at entry + 4.
 */
#include "ngage_rm12_doc_stub.h"
static const uint32_t ra2_doc_exports_7710[][2] = {
    { 0x500afd38, NGAGE_RM12_DOC_NOS_SYM_doc_flcall },     /* ord 1 flCall */
    { 0x500afd40, NGAGE_RM12_DOC_NOS_SYM_doc_ord2 },       /* ord 2 */
    { 0x500afd3c, NGAGE_RM12_DOC_NOS_SYM_doc_exit },       /* ord 3 flExit */
    { 0x500afd54, NGAGE_RM12_DOC_NOS_SYM_doc_setenv },     /* ord 4 flSetEnvAll */
    { 0x500afd44, NGAGE_RM12_DOC_NOS_SYM_doc_setbase },    /* ord 5 setDocBase */
};

static void ra2_doc_standin(void)
{
    const Ra2Phone *ph = ra2_phone;

    address_space_write_rom(&address_space_memory, RA2_CORE_PHYS(ph->doc_stub_va),
                            MEMTXATTRS_UNSPECIFIED, ph->doc_stub, ph->doc_stub_len);
    for (unsigned i = 0; i < ph->ndoc_exports; i++) {
        ra2_put32(ph->doc_exports[i][0], ra2_branch(ph->doc_exports[i][0], ph->doc_exports[i][1]));
    }
    info_report("%s: H-ra2-doc: DiskOnChip.dll exports -> TrueFFS stand-in", ph->machine);
}

/*
 * H-ra2-dsp-boot: no DSP is emulated. Ehwaomap.pdd (TI DSP/BIOS Bridge) starts the DSP, writes 0xFFFF
 * to a shared-memory word and spins until the DSP's boot code clears it (0x507F60C8..0x507F60D4, no
 * timeout) [V: docs/research/ra2-dsp-bridge.md]; the loop's branch becomes a no-op, so the start
 * returns as if the DSP had booted.
 */
static void ra2_dsp_boot_patch(void)
{
    const uint32_t va = 0x507f60d4 + ra2_phone->ehwa_delta, old = 0x1afffffb, nop = 0xe1a00000;
    uint8_t b[4];

    address_space_read(&address_space_memory, RA2_CORE_PHYS(va), MEMTXATTRS_UNSPECIFIED, b, 4);
    if (ldl_le_p(b) != old) {
        warn_report("%s: H-ra2-dsp-boot: %08x holds %08x, not %08x; not patched", ra2_phone->machine, va,
                    ldl_le_p(b), old);
        return;
    }
    ra2_put32(va, nop);
}

#include "ngage_ra2_bal_stub.h"
#include "ngage_rm12_bal_stub.h"
#include "ngage_rae6_bal_stub.h"
#include "ngage_ra8_bal_stub.h"

/*
 * H-ra2-bal: Bal.dll's DSP node and stream calls succeed without a DSP. The stand-in goes over the
 * bodies of exports 2/13/3 (0x50925ECC..) and the export directory (0x50926BC0) points there; each
 * slot's old value is checked first [V: docs/research/ra2-dsp-bridge.md section 5].
 */
#define RA2_DMS_READY_B (0x50935e68 + ra2_phone->dms_delta)
#define RA2_DMS_OPEN_RETRY (0x50935324 + ra2_phone->dms_delta)

/* Dasfgwc: send-and-wait-for-the-DSP thunk, reply parser (first word checked) */
static const struct {
    uint32_t va, old;
} ra2_dasf_ok[] = {
    { 0x5092ad6c, 0xe59fc004 },
    { 0x5092a5d0, 0xe92d4030 },
};

static void ra2_bal_standin(void)
{
    const uint32_t bd = ra2_phone->bal_delta;   /* Bal and Dasfgwc moved together [V] */
    const uint32_t dir = 0x50926bc0 + bd;
    static const struct {
        unsigned ord;
        uint32_t old, to;
    } slots[] = {
        { 2, 0x50925ecc, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 3, 0x50926120, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 4, 0x50926580, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 5, 0x509262ac, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 8, 0x509264ac, NGAGE_RA2_BAL_NOS_SYM_bal_attr },
        { 9, 0x50925ea4, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 10, 0x509265e0, NGAGE_RA2_BAL_NOS_SYM_bal_msg_cancel },
        { 11, 0x509265a0, NGAGE_RA2_BAL_NOS_SYM_bal_msg_get },
        { 13, 0x50925fe8, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 14, 0x50926560, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 15, 0x50926598, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 17, 0x5092646c, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 18, 0x50926578, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 19, 0x50926240, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 22, 0x50926308, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 23, 0x509263b8, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 24, 0x5092642c, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 25, 0x50926504, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 26, 0x509266c0, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
        { 27, 0x509266d0, NGAGE_RA2_BAL_NOS_SYM_bal_ok },
    };
    uint8_t b[4];

    for (unsigned i = 0; i < ARRAY_SIZE(slots); i++) {
        uint32_t slot = dir + 4 * (slots[i].ord - 1);

        address_space_read(&address_space_memory, RA2_CORE_PHYS(slot), MEMTXATTRS_UNSPECIFIED, b, 4);
        if (ldl_le_p(b) != slots[i].old + bd) {
            warn_report("%s: H-ra2-bal: Bal export %u is %08x, not %08x; not patched",
                        ra2_phone->machine, slots[i].ord, ldl_le_p(b), slots[i].old + bd);
            return;
        }
    }
    address_space_write_rom(&address_space_memory, RA2_CORE_PHYS(NGAGE_RA2_BAL_NOS_STUB_VA + bd),
                            MEMTXATTRS_UNSPECIFIED, ra2_phone->bal_stub, ra2_phone->bal_stub_len);
    for (unsigned i = 0; i < ARRAY_SIZE(slots); i++) {
        ra2_put32(dir + 4 * (slots[i].ord - 1), slots[i].to + bd);
    }
    /* DMS 0x50935E68 `b 0x5093731C` -> `b dms_ready` (drops a "ready" with no owner yet) */
    address_space_read(&address_space_memory, RA2_CORE_PHYS(RA2_DMS_READY_B), MEMTXATTRS_UNSPECIFIED, b, 4);
    if (ldl_le_p(b) != 0xea00052b) {
        warn_report("%s: H-ra2-bal: DMS 0x%08x is %08x, not b 0x5093731c; not patched",
                    ra2_phone->machine, RA2_DMS_READY_B, ldl_le_p(b));
        return;
    }
    ra2_put32(RA2_DMS_READY_B, ra2_branch(RA2_DMS_READY_B, NGAGE_RA2_BAL_NOS_SYM_dms_ready + bd));
    /*
     * DMS 0x50935268 opens the audio plug-in until it succeeds (`bne` at 0x50935324). Without a DSP
     * the plug-in's first command (sample rate, Dasfgwc 0x5092A7B4) waits for a DSP reply message
     * and fails with -39, the open with -13, for ever: DMS accepts the failure once (no audio).
     */
    address_space_read(&address_space_memory, RA2_CORE_PHYS(RA2_DMS_OPEN_RETRY), MEMTXATTRS_UNSPECIFIED, b, 4);
    if (ldl_le_p(b) != 0x1afffff4) {
        warn_report("%s: H-ra2-bal: DMS 0x%08x is %08x, not the open retry; not patched",
                    ra2_phone->machine, RA2_DMS_OPEN_RETRY, ldl_le_p(b));
        return;
    }
    ra2_put32(RA2_DMS_OPEN_RETRY, 0xe1a00000);  /* nop */

    /*
     * Dasfgwc.dll (the audio plug-ins' DSP stream wrapper): every command (sample rate, channels,
     * volume, ...) goes through the thunk 0x5092AD6C (send to the node and wait for the DSP's reply
     * message) and the reply parser 0x5092A5D0. Without a DSP no reply comes (-39): both return 0,
     * the command is accepted. The audio plug-in then opens and DevSound users (Wserv's key click,
     * CuiWs' tone player) start.
     */
    for (unsigned i = 0; i < ARRAY_SIZE(ra2_dasf_ok); i++) {
        address_space_read(&address_space_memory, RA2_CORE_PHYS(ra2_dasf_ok[i].va + bd),
                           MEMTXATTRS_UNSPECIFIED, b, 4);
        if (ldl_le_p(b) != ra2_dasf_ok[i].old) {
            warn_report("%s: H-ra2-bal: Dasfgwc 0x%08x is %08x, not %08x; not patched",
                        ra2_phone->machine, ra2_dasf_ok[i].va + bd, ldl_le_p(b), ra2_dasf_ok[i].old);
            return;
        }
    }
    for (unsigned i = 0; i < ARRAY_SIZE(ra2_dasf_ok); i++) {
        ra2_put32(ra2_dasf_ok[i].va + bd, 0xe3a00000);       /* mov r0, #0 */
        ra2_put32(ra2_dasf_ok[i].va + bd + 4, 0xe12fff1e);   /* bx lr */
    }
}

static void ra2_patches_dsp(void)
{
    if (ra2_dsp) {                  /* there is one: the phone's own bridge, Bal.dll and server do the work */
        return;
    }
    ra2_dsp_boot_patch();
    ra2_bal_standin();
}

static void ra2_reset(void *opaque)
{
    const Ra2Phone *ph = ra2_phone;

    ra2_load(ph->core_file, ph->core_prefix, ph->core_tag, RA2_CORE_LOAD);
    ra2_load(ph->var_file, ph->var_prefix, ph->var_tag, ph->var_load);
    ra2_doc_standin();
    if (ph->patches) {
        ph->patches();
    }
}

/*
 * ---- UART2: the XBUS link to the modem -----------------------------------------------------------
 * The phone's own XbusDma.pdd drives OMAP UART2 with system DMA both ways (RX channel synced to
 * request 15, TX to 14), polls CTS (MSR bit 4) as "modem awake", and takes MPUIO 3 as the modem's
 * "I have data" edge [V: docs/research/ra2-xbus-modem.md]. QEMU's omap_uart is a bare 16550 without
 * the OMAP registers or DMA requests, so this device sits over it: 16550 core + the OMAP extras as
 * storage, DMA requests from the FIFO state, and nokia9500_xbus.c as the far end.
 * Flow control: the modem drops CTS when a byte arrives and raises it again 100 us later (about
 * a byte's time on the wire), with a modem-status interrupt; the PDD's UART interrupt handler (0x500B4898) takes "CTS high
 * again" as the end of a transmit and calls XbusProtocol's TxDone [V]. Its 70 ms fallback timer
 * never expires while the phone resends sync bytes every 5 ms. CTS is high otherwise (the modem is
 * awake; the GPIO 8 wake pulse needs no answer). The modem's answer (an ACK, a reply) goes out
 * 500 us after CTS is back: XbusProtocol looks at an ACK only once TxDone has put its transmitter in
 * the waiting-for-ACK state (0x500B6508) [V].
 */
#define RA2_UART2_BASE 0xfffb0800

typedef struct {
    MemoryRegion mr;
    qemu_irq irq, drq_tx, drq_rx, data_line;
    QEMUTimer *tick;
    Ra2Xbus x;
    uint8_t ier, lcr, mcr, fcr, scr, efr, dll, dlh, spr, tcr, tlr, mdr1, xon[4], reg4c;
    bool thr_int;                   /* THR-empty interrupt pending (cleared by reading IIR) */
    bool cts;                       /* the modem's CTS (MSR bit 4) */
    uint8_t msr_delta;              /* MSR bits 0-3 (DCTS ...), cleared by reading MSR */
    QEMUTimer *flow;                /* CTS back up, then the modem may answer */
    int64_t answer_at;              /* ns: the modem's bytes wait until then (and CTS high) */
    bool msr_pending;               /* CTS rose; the phone has not read MSR (its TxDone) yet */
    int64_t cts_rose;               /* ns */
    int acked_frame;                /* the modem DATA frame the ACK timer runs for, or -1 */
    int64_t ack_deadline;           /* ms */
    bool up;                        /* the phone set DMA mode: the link driver is running */
    unsigned logged;                /* bytes logged (-d unimp), at most 200000 */
    int64_t next_sync;
    int64_t out_since;              /* ms: modem bytes waiting since (stall diagnostic), or -1 */
    bool stall_logged;
    struct soc_dma_s *dma;          /* for the stall diagnostic (patch 0009) */
} Ra2Uart;

static Ra2Uart *ra2_uart;

static bool ra2_uart_dma(Ra2Uart *u)
{
    return (u->scr & 1) ? ((u->scr >> 1) & 3) != 0 : (u->fcr & 8) != 0;
}

static bool ra2_uart_answering(Ra2Uart *u)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    /*
     * After the phone's last byte the answer waits until the phone has seen CTS come back (it reads
     * MSR in its UART interrupt and calls XbusProtocol's TxDone, 0x500B4898) and 500 us more:
     * XbusProtocol takes an ACK only after TxDone ([link+0x30] 4/5, 0x500B6508) [V]. A fixed 500 us
     * after the CTS edge was too early for a slowed guest (regression xbus_ack_before_txdone). The
     * PDD's own 70 ms TxDone timer is the fallback (ra2_xbus_may_answer).
     */
    return ra2_xbus_may_answer(u->cts, u->msr_pending, now, u->cts_rose, u->answer_at);
}

static unsigned ra2_uart_iir(Ra2Uart *u)
{
    if ((u->ier & 1) && ra2_xbus_ready(&u->x) && ra2_uart_answering(u) && !ra2_uart_dma(u)) {
        return 0x04;                /* RX data */
    }
    if ((u->ier & 2) && u->thr_int) {
        return 0x02;                /* THR empty */
    }
    if ((u->ier & 8) && u->msr_delta) {
        return 0x00;                /* modem status */
    }
    return 0x01;
}

static void ra2_uart_update(Ra2Uart *u)
{
    bool dma = ra2_uart_dma(u);

    qemu_set_irq(u->drq_tx, dma);
    qemu_set_irq(u->drq_rx, dma && ra2_xbus_ready(&u->x) && ra2_uart_answering(u));
    qemu_set_irq(u->irq, ra2_uart_iir(u) != 0x01);
}

static void ra2_uart_set_cts(Ra2Uart *u, bool on)
{
    if (u->cts != on) {
        u->cts = on;
        u->msr_delta |= 1;          /* DCTS */
    }
}

static void ra2_uart_flow(void *opaque)
{
    Ra2Uart *u = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!u->cts) {
        ra2_uart_set_cts(u, true);              /* the modem took the byte */
        u->msr_pending = true;
        u->cts_rose = now;
        u->answer_at = MAX(u->answer_at, now + 500 * SCALE_US);
        timer_mod(u->flow, u->answer_at);
    }
    ra2_uart_update(u);
}

static void ra2_uart_tick(void *opaque)
{
    Ra2Uart *u = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    uint32_t before = ra2_xbus_pending(&u->x);


    if (u->up) {
        if (!u->x.synced) {
            if (now >= u->next_sync && !ra2_xbus_pending(&u->x)) {
                ra2_xbus_poll(&u->x);           /* SYNC, every 200 ms until the phone answers */
                u->next_sync = now + 200;
            }
        } else {
            if (u->x.wait_ack >= 0 && u->x.wait_ack != u->acked_frame) {
                u->acked_frame = u->x.wait_ack;     /* a new modem DATA frame: start its ACK timer */
                u->ack_deadline = now + 100;
            } else if (u->x.wait_ack < 0) {
                u->acked_frame = -1;
            } else if (now >= u->ack_deadline && !ra2_xbus_pending(&u->x)) {
                ra2_xbus_ack_timeout(&u->x);        /* no ACK in 100 ms: send it again */
                u->ack_deadline = now + 100;
            }
            ra2_xbus_poll(&u->x);               /* the next ISI message, once the last is ACKed */
        }
    }
    if (!ra2_xbus_pending(&u->x)) {
        u->out_since = -1;
        u->stall_logged = false;
    } else if (u->out_since < 0) {
        u->out_since = now;
    } else if (now - u->out_since >= 50 && !u->stall_logged) {
        /* bytes for the phone not taken for 50 ms: say why (DMA off, CTS, receive not armed) */
        u->stall_logged = true;
        qemu_log_mask(LOG_UNIMP, "nokia9500-xbus: %u bytes unread for %" PRId64 " ms at %" PRId64
                      " ms: dma %d cts %d msr_pending %d ready %d answering %d ier %02x scr %02x fcr %02x"
                      " wait_ack %02x want %u rxdma %x txdma %x\n",
                      ra2_xbus_pending(&u->x), now - u->out_since, now, ra2_uart_dma(u), u->cts,
                      u->msr_pending, ra2_xbus_ready(&u->x), ra2_uart_answering(u), u->ier, u->scr,
                      u->fcr, u->x.wait_ack & 0xff, u->x.want,
                      omap_dma_sync_state(u->dma, OMAP_DMA_UART2_RX),
                      omap_dma_sync_state(u->dma, OMAP_DMA_UART2_TX));
    }
    if (ra2_xbus_pending(&u->x) > before) {
        /* MPUIO 3: the modem has data (edge) */
        qemu_irq_raise(u->data_line);
        qemu_irq_lower(u->data_line);
    }
    ra2_uart_update(u);
    timer_mod(u->tick, now + 5);
}

static uint64_t ra2_uart_read(void *opaque, hwaddr addr, unsigned size)
{
    Ra2Uart *u = opaque;
    uint8_t b;

    switch (addr >> 2) {
    case 0:
        if (u->lcr & 0x80) {
            return u->dll;
        }
        b = 0;
        if (ra2_uart_answering(u)) {
            bool end;

            if (ra2_xbus_pop(&u->x, &b, &end)) {
                u->out_since = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
                if (u->logged < 200000) {
                    u->logged++;
                    qemu_log_mask(LOG_UNIMP, "nokia9500-xbus: -> phone %02x\n", b);
                }
                if (end) {
                    /* a gap between frames: one receive per frame on the phone's side */
                    u->answer_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 2 * SCALE_MS;
                    timer_mod(u->flow, u->answer_at);
                }
            }
        }
        ra2_uart_update(u);
        return b;
    case 1:
        return (u->lcr & 0x80) ? u->dlh : u->ier;
    case 2:
        if (u->lcr == 0xbf) {
            return u->efr;
        } else {
            unsigned iir = ra2_uart_iir(u);

            if (iir == 0x02) {
                u->thr_int = false;
                ra2_uart_update(u);
            }
            return iir | ((u->fcr & 1) ? 0xc0 : 0);
        }
    case 3:
        return u->lcr;
    case 4:
        return u->lcr == 0xbf ? u->xon[0] : u->mcr;
    case 5:                                     /* LSR: THR and shifter always empty */
        return u->lcr == 0xbf ? u->xon[1]
                              : ra2_xbus_lsr(ra2_uart_dma(u), ra2_xbus_ready(&u->x) && ra2_uart_answering(u));
    case 6:                                     /* MSR: CTS, DSR, DCD; or TCR */
        if (u->lcr == 0xbf || (u->mcr & 0x40 && (u->efr & 0x10))) {
            return u->lcr == 0xbf ? u->xon[2] : u->tcr;
        }
        {
            uint8_t msr = 0xa0 | (u->cts ? 0x10 : 0) | u->msr_delta;    /* DCD, DSR, CTS */

            if (u->cts && u->msr_pending) {
                /* the phone sees CTS back: its TxDone runs now; answer 500 us later */
                int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

                u->msr_pending = false;
                u->answer_at = MAX(u->answer_at, now + 500 * SCALE_US);
                timer_mod(u->flow, u->answer_at);
            }
            u->msr_delta = 0;
            ra2_uart_update(u);
            return msr;
        }
    case 7:
        if (u->lcr == 0xbf || (u->mcr & 0x40 && (u->efr & 0x10))) {
            return u->lcr == 0xbf ? u->xon[3] : u->tlr;
        }
        return u->spr;
    case 0x8:
        return u->mdr1;
    case 0x10:
        return u->scr;
    case 0x11:                                  /* SSR: TX FIFO never full */
        return 0;
    case 0x13:
        return u->reg4c;
    case 0x16:                                  /* SYSS: reset done */
        return 1;
    default:
        return 0;
    }
}

static void ra2_uart_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    Ra2Uart *u = opaque;

    switch (addr >> 2) {
    case 0:
        if (u->lcr & 0x80) {
            u->dll = v;
        } else {
            if (u->logged < 200000) {
                u->logged++;
                qemu_log_mask(LOG_UNIMP, "nokia9500-xbus: <- phone %02x\n", (unsigned)v & 0xff);
            }
            ra2_xbus_from_phone(&u->x, v);
            ra2_uart_set_cts(u, false);  /* busy for a byte's time */
            timer_mod(u->flow, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100 * SCALE_US);
            u->thr_int = true;
        }
        break;
    case 1:
        if (u->lcr & 0x80) {
            u->dlh = v;
        } else {
            u->ier = v;
            u->thr_int = v & 2;
        }
        break;
    case 2:
        if (u->lcr == 0xbf) {
            u->efr = v;
        } else {
            u->fcr = v;
        }
        break;
    case 3:
        u->lcr = v;
        break;
    case 4:
        if (u->lcr == 0xbf) {
            u->xon[0] = v;
        } else {
            u->mcr = v;
        }
        break;
    case 5:
        if (u->lcr == 0xbf) {
            u->xon[1] = v;
        }
        break;
    case 6:
        if (u->lcr == 0xbf) {
            u->xon[2] = v;
        } else if (u->mcr & 0x40) {
            u->tcr = v;
        }
        break;
    case 7:
        if (u->lcr == 0xbf) {
            u->xon[3] = v;
        } else if (u->mcr & 0x40) {
            u->tlr = v;
        } else {
            u->spr = v;
        }
        break;
    case 0x8:
        u->mdr1 = v;
        break;
    case 0x10:
        u->scr = v;
        break;
    case 0x13:
        u->reg4c = v;
        break;
    }
    if (ra2_uart_dma(u) && !u->up) {
        u->up = true;
        u->next_sync = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 20;
        qemu_log_mask(LOG_UNIMP, "nokia9500-xbus: UART2 in DMA mode, link starting\n");
    }
    ra2_uart_update(u);
}

static const MemoryRegionOps ra2_uart_ops = {
    .read = ra2_uart_read, .write = ra2_uart_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void ra2_uart_reset(void *opaque)
{
    Ra2Uart *u = opaque;

    ra2_xbus_reset(&u->x);
    u->ier = u->lcr = u->mcr = u->fcr = u->scr = u->efr = u->mdr1 = 0;
    u->thr_int = u->up = false;
    u->cts = true;
    u->msr_delta = 0;
    u->answer_at = 0;
    u->out_since = -1;
    u->stall_logged = false;
    u->msr_pending = false;
    timer_del(u->flow);
    u->acked_frame = -1;
    timer_mod(u->tick, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 5);
}

static void ra2_uart_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu)
{
    Ra2Uart *u = g_new0(Ra2Uart, 1);

    u->irq = qdev_get_gpio_in(mpu->ih[1], OMAP_INT_UART2);
    u->drq_tx = mpu->drq[OMAP_DMA_UART2_TX];
    u->drq_rx = mpu->drq[OMAP_DMA_UART2_RX];
    u->dma = mpu->dma;
    u->data_line = omap_mpuio_in_get(mpu->mpuio)[3];
    u->tick = timer_new_ms(QEMU_CLOCK_VIRTUAL, ra2_uart_tick, u);
    u->flow = timer_new_ns(QEMU_CLOCK_VIRTUAL, ra2_uart_flow, u);
    memory_region_init_io(&u->mr, NULL, &ra2_uart_ops, u, "nokia9500.uart2-xbus", 0x400);
    memory_region_add_subregion_overlap(sys, RA2_UART2_BASE, &u->mr, 10);
    if (ra2_isi) {
        ngage_isi_load(ra2_isi);
    }
    qemu_register_reset(ra2_uart_reset, u);
    ra2_uart = u;
}

/*
 * ---- UART3: the IrDA port (Euart3.pdd, COMM::3 of IrDa.esk; nokia9500_ir.h, docs/research/ra2-irda.md) ----
 * The UART frames SIR itself: frames move by system DMA (TX request 18, RX 19), the link (ngage_irlink.c)
 * carries the wrapped SIR stream. UDP only: QEMU's 2nd and 3rd serial ports stay with its own UART2 / UART3
 * models (the XBUS overlay hides UART2, this one UART3), so there is no chardev to put the link on.
 * Each TX frame reaches the link when its wire time at the phone's baud ends (VIRTUAL clock), together with
 * its echo: the peer must not get a frame before the phone has finished it. Sent at once, the 9600 UA after
 * SNRM reached ngage_irsend.py 57 ms before the phone switched to 115200 (the switch follows the echo); the
 * peer's first 115200 frames were taken at 9600 and the link stalled (regression ir_tx_at_wire_end).
 */
typedef struct {
    MemoryRegion mr;
    Ra2Ir ir;
    NgageIrLink link;
    qemu_irq irq, drq_tx, drq_rx;
    QEMUTimer *echo;
    uint8_t wire[RA2_IR_WIRE_MAX];  /* the frame on the air: to the link at its wire end */
    unsigned wire_len;
    struct soc_dma_s *dma;
    bool was_open;
    bool in_link_rx;                /* the link is handing bytes over: no kick from inside (see ra2_ir_after) */
    unsigned logged;
    unsigned trace;                 /* accesses still to log after a long frame's end (-d unimp) */
} Ra2IrPort;

static void ra2_ir_cb_irq(void *o, bool l)
{
    qemu_set_irq(((Ra2IrPort *)o)->irq, l);
}

static void ra2_ir_cb_drq_tx(void *o, bool l)
{
    qemu_set_irq(((Ra2IrPort *)o)->drq_tx, l);
}

static void ra2_ir_cb_drq_rx(void *o, bool l)
{
    qemu_set_irq(((Ra2IrPort *)o)->drq_rx, l);
}

static void ra2_ir_cb_send(void *o, const uint8_t *wire, unsigned n)
{
    Ra2IrPort *p = o;

    if (p->logged < 400) {
        p->logged++;
        qemu_log_mask(LOG_UNIMP, "nokia9500-ir: tx frame %u bytes (%u on the wire) %02x %02x, dma tx %x rx %x\n",
                      ra2_ir_txfl(&p->ir), n, p->ir.tx[0], ra2_ir_txfl(&p->ir) > 1 ? p->ir.tx[1] : 0,
                      omap_dma_sync_state(p->dma, RA2_IR_DRQ_TX), omap_dma_sync_state(p->dma, RA2_IR_DRQ_RX));
    }
    memcpy(p->wire, wire, n);
    p->wire_len = n;
}

static void ra2_ir_cb_echo_after(void *o, unsigned wire_bytes)
{
    Ra2IrPort *p = o;

    timer_mod(p->echo, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (int64_t)wire_bytes * 10 * NANOSECONDS_PER_SECOND / MAX(p->ir.baud, 1200u));
}

static void ra2_ir_cb_baud(void *o, unsigned baud)
{
    ngage_irlink_set_baud(&((Ra2IrPort *)o)->link, baud);
}

/* after every change: log the port opening / closing, let the link hand over what it holds */
static void ra2_ir_after(Ra2IrPort *p)
{
    bool open = ra2_ir_open(&p->ir);

    if (open != p->was_open) {
        p->was_open = open;
        qemu_log_mask(LOG_UNIMP, "nokia9500-ir: port %s (%u baud; tx %u rx %u frames, %u dropped, %u bad)\n",
                      open ? "on" : "off", p->ir.baud, p->ir.tx_frames, p->ir.rx_frames, p->ir.rx_dropped,
                      p->ir.rx_bad);
    }
    /*
     * Not while the link is inside ra2_ir_link_rx: the frame raises the RX DMA request, QEMU's DMA runs at
     * once and reads RHR through this region, and a kick from there fed the same datagram again (its read
     * position moves only after the call): every frame reached the phone twice and IrLAP disconnected
     * (regression ir_link_rx_reentry, tests/nokia9500_board_test.py).
     */
    if (!p->in_link_rx && ngage_irlink_rx_pending(&p->link) && ra2_ir_rx_room(&p->ir)) {
        ngage_irlink_kick(&p->link);
    }
}

static void ra2_ir_echo_expire(void *opaque)
{
    Ra2IrPort *p = opaque;

    for (unsigned i = 0; i < p->wire_len; i++) {
        ngage_irlink_tx(&p->link, p->wire[i]);
    }
    p->wire_len = 0;
    ra2_ir_echo(&p->ir);
    ra2_ir_after(p);
}

static unsigned ra2_ir_link_room(void *opaque)
{
    return ra2_ir_rx_room(&((Ra2IrPort *)opaque)->ir);
}

static void ra2_ir_link_rx(void *opaque, const uint8_t *buf, unsigned n)
{
    Ra2IrPort *p = opaque;
    unsigned before = p->ir.q_count + p->ir.rx_frames;

    p->in_link_rx = true;
    ra2_ir_line_rx(&p->ir, buf, n);
    p->in_link_rx = false;
    if (p->logged < 400 && p->ir.q_count + p->ir.rx_frames != before) {
        p->logged++;
        qemu_log_mask(LOG_UNIMP, "nokia9500-ir: rx %u bytes, %u frames queued (rx %u, dropped %u, bad %u)\n", n,
                      p->ir.q_count, p->ir.rx_frames, p->ir.rx_dropped, p->ir.rx_bad);
    }
}

static uint64_t ra2_ir_mmio_read(void *opaque, hwaddr a, unsigned size)
{
    Ra2IrPort *p = opaque;
    unsigned rx_before = p->ir.rx_frames;
    uint64_t v = ra2_ir_read(&p->ir, a & 0x3fc);

    if (p->ir.rx_frames != rx_before && p->ir.sfreg >= 0x700 && p->logged < 400) {
        p->trace = 40;              /* a long frame ended: show what the PDD does with it */
    }
    if (p->trace && (a & 0x3fc) != RA2_IR_RHR) {
        p->trace--;
        qemu_log_mask(LOG_UNIMP, "nokia9500-ir: R %02x = %02x (sfreg %u, tx_busy %d, rx_wait %u) pc=%08x\n",
                      (unsigned)(a & 0x3fc), (unsigned)v, p->ir.sfreg, p->ir.tx_busy, p->ir.rx_wait,
                      current_cpu ? (unsigned)ARM_CPU(current_cpu)->env.regs[15] : 0);
    }
    ra2_ir_after(p);
    return v;
}

static void ra2_ir_mmio_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Ra2IrPort *p = opaque;

    if (p->trace) {
        p->trace--;
        qemu_log_mask(LOG_UNIMP, "nokia9500-ir: W %02x = %02x pc=%08x\n", (unsigned)(a & 0x3fc), (unsigned)v,
                      current_cpu ? (unsigned)ARM_CPU(current_cpu)->env.regs[15] : 0);
    }
    ra2_ir_write(&p->ir, a & 0x3fc, v);
    ra2_ir_after(p);
}

static const MemoryRegionOps ra2_ir_ops = {
    .read = ra2_ir_mmio_read, .write = ra2_ir_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void ra2_ir_reset(void *opaque)
{
    Ra2IrPort *p = opaque;

    timer_del(p->echo);
    p->wire_len = 0;
    ra2_ir_init(&p->ir);
    p->ir.irq = ra2_ir_cb_irq;
    p->ir.drq_tx = ra2_ir_cb_drq_tx;
    p->ir.drq_rx = ra2_ir_cb_drq_rx;
    p->ir.send = ra2_ir_cb_send;
    p->ir.echo_after = ra2_ir_cb_echo_after;
    p->ir.set_baud = ra2_ir_cb_baud;
    p->ir.opaque = p;
    p->was_open = false;
    ra2_ir_update(&p->ir);
}

static void ra2_ir_port_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu)
{
    Ra2IrPort *p = g_new0(Ra2IrPort, 1);

    p->irq = qdev_get_gpio_in(mpu->ih[0], OMAP_INT_UART3);
    p->drq_tx = mpu->drq[RA2_IR_DRQ_TX];
    p->drq_rx = mpu->drq[RA2_IR_DRQ_RX];
    p->dma = mpu->dma;
    omap_dma_cpc_last(mpu->dma, RA2_IR_DRQ_RX);     /* the PDD counts the RX DMA's bytes from CPC (patch 0030) */
    p->echo = timer_new_ns(QEMU_CLOCK_VIRTUAL, ra2_ir_echo_expire, p);
    ra2_ir_reset(p);
    ngage_irlink_init(&p->link, "nokia9500-ir", ra2_irda, NULL, ra2_ir_link_room, ra2_ir_link_rx, p);
    memory_region_init_io(&p->mr, NULL, &ra2_ir_ops, p, "nokia9500.uart3-irda", RA2_IR_SIZE);
    memory_region_add_subregion_overlap(sys, RA2_IR_BASE, &p->mr, 10);
    qemu_register_reset(ra2_ir_reset, p);
}

/*
 * H-ra2-rtc-utc: the 9500 / 9300 / 9300i take the OMAP1 RTC (0xFFFB4800) as UTC and add the Home city's offset
 * [V run]. QEMU's RTC computes its registers at reset from qemu_get_timedate() and localtime_r(), so with the
 * launchers' -rtc base=localtime they read local time + the host offset (Desk Monday 02:20 at host Sunday 22:20,
 * UTC+2) [V]. This QEMU process runs only this phone, so its time zone is UTC and the RTC holds UTC from its first
 * value (the N70's ISI time takes UTC from the same clock). Not a register write after QEMU's reset: the
 * registers are refreshed only by the RTC's 1 s tick and the phone reads them before the first one [V run].
 * At every boot the phone stops the RTC, writes 2006-01-01 10:10:00, starts it and reads the time back within that
 * first second, so it gets the value from QEMU's reset, not its own (also with the RTC left running) [V run].
 */
static void ra2_rtc_utc_init(void)
{
    setenv("TZ", "UTC0", 1);
    tzset();
}

static void ra2_devices_9500(MachineState *machine, struct omap_mpu_state_s *mpu)
{
    ra2_rtc_utc_init();                 /* the RTC holds UTC (H-ra2-rtc-utc) */
    ra2_ir_port_init(get_system_memory(), mpu);     /* IrDA on UART3 */
    ra2_cover_init(mpu);                /* the cover panel on Microwire CS0: graphic console 1 */
    ra2_kbd_init(OBJECT(machine), mpu); /* keyboard controller and lid on I2C 0x56, MPUIO 2 */
    ra2_codec_init(mpu);                /* TLV320AIC23 on I2C 0x1A */
    ra2_cam_init(mpu, false);           /* the camera sensor on I2C 0x3C */
}

static void ra2_devices_7710(MachineState *machine, struct omap_mpu_state_s *mpu)
{
    ra2_codec_init(mpu);                /* Aic23.ldd is in the ROM too [V module] */
    rm12_input_init(OBJECT(machine), mpu);  /* touch on Microwire CS 0 + MPUIO 4, keys on the MPUIO matrix */
    ra2_cam_init(mpu, true);            /* the camera: another sensor on the 9500's bus and interface */
}

static const Ra2Phone ra2_phone_9300 = {
    .machine = "nokia9300",
    .core_file = "RAE6n6270.c01", .core_prefix = "r01-", .core_tag = "C",
    .var_file = "RAE6n6270.l18", .var_prefix = "r09-", .var_tag = "V", .var_load = 0x11700000,
    .rofs_file = "RAE6n6270.c01", .rofs_prefix = "r02-", .rofx_file = "RAE6n6270.l18", .rofx_prefix = "r06-",
    .parts = ra2_parts_9300, .nparts = ARRAY_SIZE(ra2_parts_9300),
    .doc_exports = ra2_doc_exports_9300, .ndoc_exports = ARRAY_SIZE(ra2_doc_exports_9300),
    .doc_stub = ngage_rae6_doc_nos_stub, .doc_stub_len = sizeof(ngage_rae6_doc_nos_stub),
    .doc_stub_va = NGAGE_RAE6_DOC_NOS_STUB_VA,
    .ehwa_delta = 0x507ead64 - 0x507f60d4,      /* Ehwaomap.pdd */
    .bal_delta = 0x5091ab2c - 0x50925ecc,       /* Bal.dll (Dasfgwc.dll the same) */
    .dms_delta = 0x5092aac8 - 0x50935e68,       /* DeviceManagementServer.exe */
    .bal_stub = ngage_rae6_bal_nos_stub, .bal_stub_len = sizeof(ngage_rae6_bal_nos_stub),
    .patches = ra2_patches_dsp,
    .devices = ra2_devices_9500,
};

static const Ra2Phone ra2_phone_9300i = {
    .machine = "nokia9300i",
    .core_file = "RA8n6270.c01", .core_prefix = "r01-", .core_tag = "C",
    .var_file = "RA8n6270.l18", .var_prefix = "r09-", .var_tag = "V", .var_load = 0x11800000,
    .rofs_file = "RA8n6270.c01", .rofs_prefix = "r02-", .rofx_file = "RA8n6270.l18", .rofx_prefix = "r06-",
    .parts = ra2_parts_9300i, .nparts = ARRAY_SIZE(ra2_parts_9300i),
    .doc_exports = ra2_doc_exports_9300i, .ndoc_exports = ARRAY_SIZE(ra2_doc_exports_9300i),
    .doc_stub = ngage_ra8_doc_nos_stub, .doc_stub_len = sizeof(ngage_ra8_doc_nos_stub),
    .doc_stub_va = NGAGE_RA8_DOC_NOS_STUB_VA,
    .ehwa_delta = 0x507f2a94 - 0x507f60d4,      /* Ehwaomap.pdd */
    .bal_delta = 0x509228cc - 0x50925ecc,       /* Bal.dll (Dasfgwc.dll the same) */
    .dms_delta = 0x50932868 - 0x50935e68,       /* DeviceManagementServer.exe */
    .bal_stub = ngage_ra8_bal_nos_stub, .bal_stub_len = sizeof(ngage_ra8_bal_nos_stub),
    .patches = ra2_patches_dsp,
    .devices = ra2_devices_9500,
};

static const Ra2Phone ra2_phone_9500 = {
    .machine = "nokia9500",
    .core_file = "RA2n6270.c01", .core_prefix = "r01-", .core_tag = "C",
    .var_file = "RA2n6270.l18", .var_prefix = "r09-", .var_tag = "V", .var_load = 0x11800000,
    .rofs_file = "RA2n6270.c01", .rofs_prefix = "r02-", .rofx_file = "RA2n6270.l18", .rofx_prefix = "r06-",
    .parts = ra2_parts_9500, .nparts = ARRAY_SIZE(ra2_parts_9500),
    .doc_exports = ra2_doc_exports_9500, .ndoc_exports = ARRAY_SIZE(ra2_doc_exports_9500),
    .doc_stub = ngage_ra2_doc_nos_stub, .doc_stub_len = sizeof(ngage_ra2_doc_nos_stub),
    .doc_stub_va = NGAGE_RA2_DOC_NOS_STUB_VA,
    .bal_stub = ngage_ra2_bal_nos_stub, .bal_stub_len = sizeof(ngage_ra2_bal_nos_stub),
    .patches = ra2_patches_dsp, .dsp = true,
    .devices = ra2_devices_9500,
};

/* Nokia 7710 (RM-12): docs/devices/nokia-7710-rm12/bring-up.md */
static const Ra2Phone ra2_phone_7710 = {
    .machine = "nokia7710",
    .core_file = "RM12mPR4.10.0.c1u", .core_prefix = "r06-", .core_tag = "RM_12",
    /* the language variant: an extension ROM (base 0x51B00000) loaded at 0x12100000 [V record] */
    .var_file = "RM12mPR4.10.0.V10", .var_prefix = "r02-", .var_tag = "ID10", .var_load = 0x12100000,
    .rofs_file = "RM12mPR4.10.0.c1u", .rofs_prefix = "r08-",
    .parts = ra2_parts_7710, .nparts = ARRAY_SIZE(ra2_parts_7710),
    .doc_exports = ra2_doc_exports_7710, .ndoc_exports = ARRAY_SIZE(ra2_doc_exports_7710),
    .doc_stub = ngage_rm12_doc_nos_stub, .doc_stub_len = sizeof(ngage_rm12_doc_nos_stub),
    .doc_stub_va = NGAGE_RM12_DOC_NOS_STUB_VA,
    .ehwa_delta = 0x5016dd60 - 0x507e2740,      /* Ehwaomap.pdd */
    .bal_delta = 0x50115540 - 0x50925c30,       /* Bal.dll (Dasfgwc.dll the same) */
    .dms_delta = 0x50366b70 - 0x50935090,       /* DeviceManagementServer.exe */
    .bal_stub = ngage_rm12_bal_nos_stub, .bal_stub_len = sizeof(ngage_rm12_bal_nos_stub),
    .patches = ra2_patches_dsp, .dsp = true,
    .devices = ra2_devices_7710,
};

/*
 * The phone's own DSP program on the C55x core (dsp=stub: without a DSP), loaded and started by its Ehwaomap.pdd (nokia770_dsp.c, bridge
 * mode).  Another phone of this file: try it, then set .dsp in its Ra2Phone / Rm1Phone.
 */
#define RA2_IH1_DSP_MMU     7               /* "Lv1_DSPMMUAbort" [V 6630] */
#define RA2_IH1_DSP_MAILBOX 10              /* "Lv1_DSPMailBox1" [V Ehwaomap.pdd's name; the OMAP's interrupt map] */

static void ra2_dsp_reset(void *opaque)
{
    n770_dsp_reset();
}

static void ra2_dsp_init(MachineState *machine, struct omap_mpu_state_s *mpu, const char *name, bool ok, bool bb5)
{
    bool wanted = n770_dsp_wanted(name, ra2_dsp);

    if (wanted && !ok && ra2_dsp) {
        error_report("%s: dsp=%s: not brought up on this phone yet", name, ra2_dsp);
        exit(1);
    }
    g_free(ra2_dsp);
    ra2_dsp = wanted && ok ? g_strdup("c55x") : NULL;       /* what the patches of a missing DSP go by */
    if (!ra2_dsp) {
        return;
    }
    n770_dsp_rom(ra2_dsp_rom);
    n770_dsp_init_bridge(get_system_memory(), qdev_get_gpio_in(mpu->ih[0], RA2_IH1_DSP_MAILBOX),
                         qdev_get_gpio_in(mpu->ih[0], RA2_IH1_DSP_MMU), machine->audiodev, bb5);
    omap1_dsp_control = n770_dsp_control;
    qemu_register_reset(ra2_dsp_reset, NULL);
}

static void ra2_board_init(MachineState *machine, const Ra2Phone *ph)
{
    MemoryRegion *sys = get_system_memory();
    MemoryRegion *boot = g_new(MemoryRegion, 1);
    struct omap_mpu_state_s *mpu;

    ra2_phone = ph;
    if (!ra2_images) {
        error_report("%s: give the extracted images with -M %s,ppm=DIR (ra2_extract.py output)",
                     ph->machine, ph->machine);
        exit(1);
    }
    memory_region_add_subregion(sys, OMAP_EMIFF_BASE, machine->ram);
    mpu = omap310_mpu_init(machine->ram, machine->cpu_type);
    ra2_uart_init(sys, mpu);
    ph->devices(machine, mpu);
    ra2_dsp_init(machine, mpu, ph->machine, ph->dsp, false);

    /* CS0: the boot stub, then the catch-all for the rest of the chip select */
    memory_region_init_rom(boot, NULL, "nokia9500.boot", 0x1000, &error_fatal);
    memcpy(memory_region_get_ram_ptr(boot), ra2_boot_stub, sizeof(ra2_boot_stub));
    memory_region_add_subregion(sys, OMAP_CS0_BASE, boot);
    ra2_unknown(sys, OMAP_CS0_BASE + 0x1000, OMAP_CS0_SIZE - 0x1000, "nokia9500.cs0", -10);
    ra2_unknown(sys, OMAP_CS1_BASE, 0x04000000, "nokia9500.cs1", -10);
    ra2_unknown(sys, OMAP_CS2_BASE, 0x04000000, "nokia9500.cs2", -10);
    ra2_unknown(sys, OMAP_CS3_BASE, 0x04000000, "nokia9500.cs3", -10);

    {
        Ra2Blk *b = g_new0(Ra2Blk, 1);

        for (unsigned i = 0; i < ra2_phone->nparts; i++) {
            ra2_part_load(&ra2_phone->parts[i]);
        }
        ra2_flash_open(&ra2_phone->parts[0]);
        memory_region_init_io(&b->mr, NULL, &ra2_blk_ops, b, "nokia9500.blk", 0x100);
        memory_region_add_subregion_overlap(sys, RA2_BLK_BASE, &b->mr, 10);
    }
    qemu_register_reset(ra2_reset, NULL);
}

/*
 * Nokia 6630 (RM-1, S60 2nd FP2, Symbian 8.0a, BB5 + TI OMAP1610): docs/devices/nokia-6630-rm1/bring-up.md.
 * Bring-up board on QEMU's OMAP310/1510 model (the 1610's differences come as they show up). H-rm1-loader:
 * on the phone NOLO / X-LOADER / SOS_LOADER and SOS_XZIP inflate the core from NAND; the board places the
 * inflated ROM (eka1/tools/xzip_core.py output) in SDRAM at 0x10100000, where the bootstrap is linked to run
 * (its jump tables hold 0x10102ED8.. [V]; the memory table's 0x10100000/32 MB entry [V]), and CS0 holds the
 * 9500's two-word stub `ldr pc, [pc, #-4]; .word 0x10100000`.
 */
#define RM1_CORE_LOAD 0x10100000

/*
 * The phones on this board: the Nokia 6630 and the Nokia N70 (RM-84, S60 2nd FP3, Symbian 8.1a: the same SoC
 * blocks at the same addresses [V bootstrap literals], docs/devices/nokia-n70-rm84/bring-up.md) with its relatives
 * (the N72 RM-180, the N90 RM-42). Per phone: the machine name and its core patches (each phone's own addresses,
 * old words checked).
 */
typedef struct Rm1Phone {
    const char *name;                       /* machine name, for messages */
    const char *images;                     /* the ppm= hint */
    void (*patch)(uint8_t *core, gsize len);
    bool omap1710;                          /* report the OMAP1710's ID registers (rm1_omap1710_ids) */
    unsigned lcd_w, lcd_h;                  /* the main display (0: the 6630's 176x208) */
    bool lcd_ctrl;                          /* behind a display controller (nokia6630_lcd.h "Controller mode") */
    int camera;                             /* campdd.pdd's camera (nokia6630_cam.c): RM1_CAM_NONE / _6630 / _N90 */
    int keys;                               /* ekeyp.dll's key list (nokia6630_keys.h): RM1_KEYS_6630 / _N70 / _N90 */
    bool dsp;                               /* its DSP program (baseimage.dof) runs on the C55x core */
    bool wlan;                              /* a Wi-Fi chip on McBSP2 (nokia6630_wlan.c) */
    bool lcd_raw;                           /* lcd_ctrl without the 48 command (nokia6630_lcd.h) */
    bool dcs_reads;                         /* DCS panels on the SPI pins that d_display.ldd reads back (nokia6630_dcs.h) */
    uint32_t dcs_low;                       /* the main one's extra status bits */
    uint64_t gpio_high;                     /* GPIO inputs (0-63) that rest high: lid, slide, cover contacts */
    uint16_t mpuio_high;                    /* the same for the MPUIO inputs */
} Rm1Phone;
static const Rm1Phone *rm1_phone;

/*
 * H-rm84-omap1710: the Nokia N70's SoC is an OMAP1710 (custom.ldd names 1610/1611/1710). Its kernel types the
 * chip from PRODUCT_ID_MSB (0xFFFE2004) bits 0..15: 0xB5F7 = 1710 (type 2 at 0x80000004), else (>> 1) 0xB58C =
 * type 1, else 0 (0x5000CBEC) [V Ghidra], and keeps the word at 0xFFFED400 at 0x80000008. SecPdd's physical
 * monitor (PA 0x100FF000 + ..., VA 0x500A9928) reads 0xFFFED400 and calls the secure ROM (0x3C00) only for
 * 0x03330000 / 0x03330100 / 0x03330200 (r8 = 0x490D, 0x490D, 0x4921); anything else ends in `b .` (the
 * phone froze there with QEMU's OMAP310 0x03310315) [V run + Ghidra]. Reported: 0x0000B5F7 and 0x03330000
 * (which of the three the N70 has [I]); 0xFFFE2000 / 0xFFFED404 as QEMU's / a 1710 JTAG ID [I].
 */
static uint64_t rm1_id_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t v;

    switch ((uintptr_t)opaque + (addr & ~3)) {
    case 0xfffe2000: v = 0x00aaaafc; break;     /* PRODUCT_ID_LSB, as QEMU's */
    case 0xfffe2004: v = 0x0000b5f7; break;     /* PRODUCT_ID_MSB: OMAP1710 */
    case 0xfffed400: v = 0x03330000; break;
    default:         v = 0x0b5f702f; break;     /* 0xFFFED404 JTAG_ID_MSB [I] */
    }
    return v >> ((addr & 3) * 8);
}

static void rm1_id_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
}

static const MemoryRegionOps rm1_id_ops = {
    .read = rm1_id_read,
    .write = rm1_id_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void rm1_omap1710_ids(MemoryRegion *sys)
{
    static const uint32_t at[] = { 0xfffe2000, 0xfffed400 };

    for (unsigned i = 0; i < ARRAY_SIZE(at); i++) {
        MemoryRegion *mr = g_new(MemoryRegion, 1);

        memory_region_init_io(mr, NULL, &rm1_id_ops, (void *)(uintptr_t)at[i], "omap1710.id", 8);
        memory_region_add_subregion_overlap(sys, at[i], mr, 20);
    }
}

/* a word of the core image (VA 0x50000000 + offset) changed before it goes to SDRAM; the old word checked */
static bool rm1_patch(uint8_t *core, gsize len, const char *hack, uint32_t va, uint32_t old, uint32_t new)
{
    /* the patches that make up for a missing DSP, named alike for every phone; not wanted when there is one */
    static const char *const no_dsp[] = { "-dsp-boot", "-dsp-timeout", "-dsp-wait", "-bal-run", "-eapgwc" };
    uint32_t off = va - 0x50000000;

    for (unsigned i = 0; ra2_dsp && i < ARRAY_SIZE(no_dsp); i++) {
        if (g_str_has_suffix(hack, no_dsp[i])) {
            return true;
        }
    }
    if (off + 4 > len || ldl_le_p(core + off) != old) {
        warn_report("%s: %s: %08x holds %08x, not %08x; not patched", rm1_phone->name, hack, va,
                    off + 4 > len ? 0 : ldl_le_p(core + off), old);
        return false;
    }
    stl_le_p(core + off, new);
    return true;
}
static void rm1_patches_6630(uint8_t *core, gsize len)
{
    /*
     * H-rm1-dsp-boot (as H-ra2-dsp-boot): no DSP is emulated; EHWAOMAP.pdd spins until the DSP's boot code
     * clears a shared word (0x50242d78..0x50242d84, no timeout) [V]: the loop's branch becomes a no-op.
     */
    rm1_patch(core, len, "H-rm1-dsp-boot", 0x50242d84, 0x1afffffb, 0xe1a00000);
    /*
     * H-rm1-dsp-timeout: EHWAOMAP.pdd's DSP request timer (0x502387e0) completes the client's pending
     * request (types 1-6) with KErrTimedOut when the DSP does not answer; with no DSP every one does, and
     * DeviceManagementServer's start-up returned -33 (EikAppUiServer then too) [V run + Ghidra]. They
     * complete with KErrNone: `mvn r2, #0x20` -> `mov r2, #0` at 0x50238888.
     */
    rm1_patch(core, len, "H-rm1-dsp-timeout", 0x50238888, 0xe3e02020, 0xe3a02000);
    /*
     * H-rm1-dsp-wait (owner's OK, 2026-12-23): the same requests' time limit is 10 s, armed at 0x50238db4 (r1 = the
     * time in us: `lsl r1, r1, #3` ends node[+0x68] ms * 1000); DeviceManagementServer's start-up runs out three of
     * them, 30 s of every boot with the CPU idle [V catches]. No DSP will answer: 51.2 ms (`mov r1, #0xc800`).
     */
    rm1_patch(core, len, "H-rm1-dsp-wait", 0x50238db4, 0xe1a01181, 0xe3a01cc8);
    /*
     * H-rm1-bal-run: every DSP plug-in DeviceManagementServer opens (TestServerGwc, EapGwc, ...) creates its
     * node and then calls Bal.dll ord 22 (0x50285bd8, DoSvControl 0x80000007 to EHWA.ldd); without a DSP the
     * node never leaves state 0, EHWA answers KErrNotReady (0x5024adf8), the plug-in's open fails, DMS's
     * ConstructL leaves with -18 before its rendezvous and EikAppUiServer (its client via
     * DeviceManagementServerProxy) exits with the same code [V catches + Ghidra;
     * docs/research/rm1-dms-not-ready.md]. Ord 22 returns 0 (`mov r0, #0; bx lr`); no audio.
     */
    rm1_patch(core, len, "H-rm1-bal-run", 0x50285bd8, 0xe92d40f0, 0xe3a00000);
    rm1_patch(core, len, "H-rm1-bal-run", 0x50285bdc, 0xe24dd008, 0xe12fff1e);
    /*
     * Bal.dll ord 19 (0x50285b10: DoSvControl 0x80000014 to the node, then a synchronous wait for the DSP's
     * answer) blocked DMS's main thread for ever under EAPControlModule -> EapGwc -> Gwc 0x50287e3c, so DMS
     * served nobody and EikAppUiServer hung in CAknKeySoundSystem::NewL [V stacks + Ghidra]. It returns 0
     * (the 9500's stand-in did the same for its ord 19).
     */
    rm1_patch(core, len, "H-rm1-bal-run", 0x50285b10, 0xe92d4030, 0xe3a00000);
    rm1_patch(core, len, "H-rm1-bal-run", 0x50285b14, 0xe24dd00c, 0xe12fff1e);
    /*
     * H-rm1-eapgwc: EapGwc.dll's command call (0x502287a0, under DMS's EAPControlModule) sends the command
     * through Gwc and then loops on User::WaitForRequest for the DSP's reply; none comes, DMS's main thread
     * blocked for ever and EikAppUiServer with it (CAknKeySoundSystem::NewL) [V stacks + Ghidra]. The
     * command is accepted once sent (as the 9500's Dasfgwc): `bne` after the send at 0x502287b4 -> `b` to
     * the return with r0 = the send's 0.
     */
    rm1_patch(core, len, "H-rm1-eapgwc", 0x502287b4, 0x2600d12c, 0x2600e02c);
    /* the same loop in MuMdrcGwc.dll (0x50229700): the only other one in the ROM [V scan] */
    rm1_patch(core, len, "H-rm1-eapgwc", 0x50229708, 0xd1282800, 0xe0282800);
    /*
     * H-rm1-secenvinit: with no secure environment (H-rm1-secrom) SecEnvInit's main work (0x5030652c, in
     * E32Main's TRAP) ends in a sub-session close on a handle never opened: KERN-EXEC panic. Its thread is
     * system-critical once EStart marks it, so depending on timing the panic became Kern::Fault("PLAT", 91)
     * (DThread exit 0x5001dc08: a panicked system thread) [V catches + Ghidra]. It returns at once
     * (`movs r0, #0; bx lr`): SecEnvInit exits normally, no secure storage (Ss.dat) observers.
     */
    rm1_patch(core, len, "H-rm1-secenvinit", 0x5030652c, 0x4657b5f0, 0x47702000);
}

/*
 * The 6680/N70/N72 lens cover: ekeyp.dll's "Detector" on Gpio4_Bit5 (module 3 line 5, both edges) sends a key
 * down+up of scan code 0xE8 when the line reads high and 0xE7 when low, once at start and on every change
 * (N70 0x50086AE8, 0x500869E4; the 6680's the same at 0x50081B6C) [V Ghidra]. Low = open, high = closed
 * [V run]; the line starts low, so the phone boots with the cover open. Machine property slide-closed
 * (qom-set /machine slide-closed true|false), the 7650 slide's name.
 */
static bool rm1_lens_closed;

static bool rm1_get_lens(Object *obj, Error **errp)
{
    return rm1_lens_closed;
}

static void rm1_set_lens(Object *obj, bool value, Error **errp)
{
    rm1_lens_closed = value;
    rm1_gpio_set_input(3, 5, value);
}

/*
 * QEMU's OMAP MPU timer fires a one-shot of less than 1 ms at once (a shortcut for PalmOS).  The EKA1 kernel runs its
 * millisecond queue (TTickLink) on this timer, 0xFFFEC500, and programs what is left until the next entry [V N90
 * 0x50010cc0, 0x5001a6e8]: with two users of the queue an entry came due the moment it was queued.  One way into the N90's
 * lost key scan (RM42_KBC_SCAN_END, nokia6630_soc.c; "rm42_keypad_dead_after_hold") [V run].  Patch 0056.
 */
extern bool omap_mpu_timer_exact;
static struct omap_mpu_state_s *rm1_board_mpu;
static char *rm43_hdd_file;             /* -M nokian91,hdd=FILE */

static void rm1_board_init(MachineState *machine, const Rm1Phone *ph)
{
    MemoryRegion *sys = get_system_memory();
    MemoryRegion *rom = g_new(MemoryRegion, 1);
    struct omap_mpu_state_s *mpu;
    g_autofree char *path = NULL;
    g_autofree gchar *buf = NULL;
    gsize len;

    rm1_phone = ph;
    omap_mpu_timer_exact = true;

    if (!ra2_images) {
        error_report("%s: give the images with -M %s,ppm=%s (ROM.bin, nand.img)[,flash=FILE]", ph->name, ph->name,
                     ph->images);
        exit(1);
    }
    path = g_build_filename(ra2_images, "ROM.bin", NULL);
    if (!g_file_get_contents(path, &buf, &len, NULL) || len > OMAP_CS0_SIZE) {
        error_report("%s: cannot read %s", ph->name, path);
        exit(1);
    }
    memory_region_add_subregion(sys, OMAP_EMIFF_BASE, machine->ram);
    mpu = omap1610_mpu_init(machine->ram, machine->cpu_type);
    rm1_board_mpu = mpu;
    rm1_gptimers_init(sys, mpu);
    rm1_display_init(sys, mpu, ph->lcd_w, ph->lcd_h, ph->lcd_ctrl, ph->lcd_raw);
    rm1_gpio_init(sys, mpu);
    if (ph->camera) {
        rm1_cam_init(sys, mpu, ph->camera);
    }
    rm1_wdt_init(sys);
    rm1_mmc_init(mpu, rm1_mmc);
    rm1_ssi_init(sys, mpu, ra2_isi);
    ra2_dsp_init(machine, mpu, ph->name, ph->dsp, true);
    rm1_keys_init(mpu, ph->keys);
    if (ph->keys == RM1_KEYS_N70 || g_str_has_prefix(ph->name, "nokia668")) {
        object_property_add_bool(OBJECT(machine), "slide-closed", rm1_get_lens, rm1_set_lens);
    }
    if (ph->omap1710) {
        rm1_omap1710_ids(sys);
        rm1_spi_init(sys, mpu);
        if (ph->dcs_reads) {
            rm1_dcs_init(mpu, ph->dcs_low);
        }
    }
    if (ph->wlan) {
        rm1_wlan_init(sys, mpu);
    }
    {
        g_autofree char *nand = g_build_filename(ra2_images, "nand.img", NULL);

        rm1_nand_init(sys, mpu, nand, ra2_flash);
    }
    ph->patch((uint8_t *)buf, len);
    memcpy((uint8_t *)memory_region_get_ram_ptr(machine->ram) + (RM1_CORE_LOAD - OMAP_EMIFF_BASE), buf, len);
    memory_region_init_rom(rom, NULL, "nokia6630.boot", 0x4000, &error_fatal);
    stl_le_p(memory_region_get_ram_ptr(rom), 0xe51ff004);
    stl_le_p((uint8_t *)memory_region_get_ram_ptr(rom) + 4, RM1_CORE_LOAD);
    /*
     * H-rm1-secrom: the OMAP1610's secure ROM entry at 0x3C00, which SecPdd.pdd calls for every secure
     * service (MMU off, physical sp, return address at [sp]) (docs/research/rm1-secenv.md): answer
     * "not done" (r0 = 0; SecPdd reports KErrGeneral, SecEnvInit exits cleanly), return kind 1 (done),
     * pop the return address and go back to it.
     */
    {
        static const uint32_t secrom[] = {
            0xe3a00000,     /* mov r0, #0          result: not OK */
            0xe3a04001,     /* mov r4, #1          return kind: call complete */
            0xe49d1004,     /* ldr r1, [sp], #4    the return address (Thumb bit set) */
            0xe12fff11,     /* bx  r1 */
        };
        for (unsigned i = 0; i < ARRAY_SIZE(secrom); i++) {
            stl_le_p((uint8_t *)memory_region_get_ram_ptr(rom) + 0x3c00 + 4 * i, secrom[i]);
        }
    }
    memory_region_add_subregion(sys, OMAP_CS0_BASE, rom);
    ra2_unknown(sys, OMAP_CS0_BASE + 0x4000, OMAP_CS0_SIZE - 0x4000, "nokia6630.cs0", -10);
    ra2_unknown(sys, OMAP_CS1_BASE, 0x04000000, "nokia6630.cs1", -10);
    ra2_unknown(sys, OMAP_CS2_BASE, 0x04000000, "nokia6630.cs2", -10);
    ra2_unknown(sys, OMAP_CS3_BASE, 0x04000000, "nokia6630.cs3", -10);
    /* OMAP1610 blocks QEMU's 1510 model lacks: logged by the catch-all until modelled (the level-2
     * interrupt handler's 4 banks at 0xFFFE0000..0x3FF: omap1610_mpu_init) */
    ra2_unknown(sys, 0xfffe0000, 0x1000, "nokia6630.ih2", -10);
    ra2_unknown(sys, 0xfffbe000, 0x2000, "nokia6630.fffbe", -10);    /* around GPIO 1, 2 */
    ra2_unknown(sys, 0xfffbb000, 0x1000, "nokia6630.fffbb", -10);    /* around GPIO 3, 4 */
    ra2_unknown(sys, 0x08000000, 0x1000, "nokia6630.08000000", -10);
}

/*
 * The Nokia N70's core patches: the 6630's (H-rm1-*, reasons there and in docs/hacks.md) at the N70's addresses,
 * found by code match (same instructions around them, branch and literal offsets masked) with the old words
 * identical [V eka1/rm84/core/ROM.bin]; each was then needed by a stall of its own on the N70
 * (docs/devices/nokia-n70-rm84/bring-up.md).
 */
static void rm1_patches_n70(uint8_t *core, gsize len)
{
    /* H-rm84-dsp-boot (H-rm1-dsp-boot): EHWAOMAP.pdd's DSP boot wait 0x504fe188..0x504fe194 [V spin] */
    rm1_patch(core, len, "H-rm84-dsp-boot", 0x504fe194, 0x1afffffb, 0xe1a00000);
    /* H-rm84-dsp-timeout (H-rm1-dsp-timeout): the DSP request timer's KErrTimedOut -> KErrNone */
    rm1_patch(core, len, "H-rm84-dsp-timeout", 0x504f3c60, 0xe3e02020, 0xe3a02000);
    /* H-rm84-dsp-wait (H-rm1-dsp-wait): the DSP request timer runs 51 ms, not 10 s */
    rm1_patch(core, len, "H-rm84-dsp-wait", 0x504f41a4, 0xe1a01181, 0xe3a01cc8);
    /* H-rm84-bal-run (H-rm1-bal-run): Bal.dll ord 22 and ord 19 return 0 */
    rm1_patch(core, len, "H-rm84-bal-run", 0x50493400, 0xe92d40f0, 0xe3a00000);
    rm1_patch(core, len, "H-rm84-bal-run", 0x50493404, 0xe24dd008, 0xe12fff1e);
    rm1_patch(core, len, "H-rm84-bal-run", 0x50493338, 0xe92d4030, 0xe3a00000);
    rm1_patch(core, len, "H-rm84-bal-run", 0x5049333c, 0xe24dd00c, 0xe12fff1e);
    /* H-rm84-eapgwc (H-rm1-eapgwc): EapGwc's and MuMdrcGwc's wait for the DSP's reply */
    rm1_patch(core, len, "H-rm84-eapgwc", 0x504977e8, 0x2600d12c, 0x2600e02c);
    rm1_patch(core, len, "H-rm84-eapgwc", 0x5048a548, 0xd1282800, 0xe0282800);
    /* H-rm84-secenvinit (H-rm1-secenvinit): SecEnvInit's main work (module +0x10c, as on the 6630) returns 0 */
    rm1_patch(core, len, "H-rm84-secenvinit", 0x5047c4ac, 0x4657b5f0, 0x47702000);
}

static void rm1_patches_6680(uint8_t *core, gsize len)
{
    /* Nokia 6680 (RM-36 V 5.04.40): the 6630's patches at RM-36's addresses (+0x7BD0 for DSP/Bal/EapGwc) */
    rm1_patch(core, len, "H-rm36-dsp-boot", 0x5024a954, 0x1afffffb, 0xe1a00000);
    rm1_patch(core, len, "H-rm36-dsp-timeout", 0x50240458, 0xe3e02020, 0xe3a02000);
    rm1_patch(core, len, "H-rm36-dsp-wait", 0x50240984, 0xe1a01181, 0xe3a01cc8);
    rm1_patch(core, len, "H-rm36-bal-run", 0x5028d7a8, 0xe92d40f0, 0xe3a00000);
    rm1_patch(core, len, "H-rm36-bal-run", 0x5028d7ac, 0xe24dd008, 0xe12fff1e);
    rm1_patch(core, len, "H-rm36-bal-run", 0x5028d6e0, 0xe92d4030, 0xe3a00000);
    rm1_patch(core, len, "H-rm36-bal-run", 0x5028d6e4, 0xe24dd00c, 0xe12fff1e);
    rm1_patch(core, len, "H-rm36-eapgwc", 0x50230384, 0x2600d12c, 0x2600e02c);
    rm1_patch(core, len, "H-rm36-eapgwc", 0x502312d8, 0xd1282800, 0xe0282800);
    rm1_patch(core, len, "H-rm36-secenvinit", 0x502f2cdc, 0x4657b5f0, 0x47702000);
}

/*
 * Nokia N90 (RM-42 V 5.0607.7, S60 2nd FP3, Symbian 8.1a, OMAP1710): the N70's patches (H-rm84-*) at RM-42's
 * addresses, each found by a unique 16/16 masked code match with the old word identical [V eka1/rm42/core/ROM.bin]
 * (docs/devices/nokia-n90-rm42/bring-up.md).
 */
static void rm1_patches_n90(uint8_t *core, gsize len)
{
    rm1_patch(core, len, "H-rm42-dsp-boot", 0x505f41c4, 0x1afffffb, 0xe1a00000);
    rm1_patch(core, len, "H-rm42-dsp-timeout", 0x505e9cb8, 0xe3e02020, 0xe3a02000);
    rm1_patch(core, len, "H-rm42-dsp-wait", 0x505ea1fc, 0xe1a01181, 0xe3a01cc8);
    rm1_patch(core, len, "H-rm42-bal-run", 0x505296f0, 0xe92d40f0, 0xe3a00000);
    rm1_patch(core, len, "H-rm42-bal-run", 0x505296f4, 0xe24dd008, 0xe12fff1e);
    rm1_patch(core, len, "H-rm42-bal-run", 0x50529628, 0xe92d4030, 0xe3a00000);
    rm1_patch(core, len, "H-rm42-bal-run", 0x5052962c, 0xe24dd00c, 0xe12fff1e);
    rm1_patch(core, len, "H-rm42-eapgwc", 0x5052ef48, 0x2600d12c, 0x2600e02c);
    rm1_patch(core, len, "H-rm42-eapgwc", 0x50520858, 0xd1282800, 0xe0282800);
    rm1_patch(core, len, "H-rm42-secenvinit", 0x5050d06c, 0x4657b5f0, 0x47702000);
}

/*
 * Nokia N72 (RM-180 V 5.0819.4, S60 2nd FP3, Symbian 8.1a, OMAP1710): the N70 relinked (the same kernel code, the
 * same drivers modulo relocated addresses, 176x208, the N70's keypad). The N70's patches (H-rm84-*) at RM-180's
 * addresses, each a unique exact match of the 32 words around the N70's site, at the same module offset, old word
 * identical [V eka1/rm180/core/ROM.bin] (docs/devices/nokia-n72-rm180/bring-up.md).
 */
static void rm1_patches_n72(uint8_t *core, gsize len)
{
    rm1_patch(core, len, "H-rm180-dsp-boot", 0x504f6864, 0x1afffffb, 0xe1a00000);
    rm1_patch(core, len, "H-rm180-dsp-timeout", 0x504ec330, 0xe3e02020, 0xe3a02000);
    rm1_patch(core, len, "H-rm180-dsp-wait", 0x504ec874, 0xe1a01181, 0xe3a01cc8);
    rm1_patch(core, len, "H-rm180-bal-run", 0x5048df60, 0xe92d40f0, 0xe3a00000);
    rm1_patch(core, len, "H-rm180-bal-run", 0x5048df64, 0xe24dd008, 0xe12fff1e);
    rm1_patch(core, len, "H-rm180-bal-run", 0x5048de98, 0xe92d4030, 0xe3a00000);
    rm1_patch(core, len, "H-rm180-bal-run", 0x5048de9c, 0xe24dd00c, 0xe12fff1e);
    rm1_patch(core, len, "H-rm180-eapgwc", 0x50492348, 0x2600d12c, 0x2600e02c);
    rm1_patch(core, len, "H-rm180-eapgwc", 0x504850a8, 0xd1282800, 0xe0282800);
    rm1_patch(core, len, "H-rm180-secenvinit", 0x5047700c, 0x4657b5f0, 0x47702000);
}

static void rm1_patches_none(uint8_t *core, gsize len);
static const Rm1Phone rm1_phone_6630 = { "nokia6630", "eka1/rm1/core", rm1_patches_6630, false, 0, 0, false, RM1_CAM_6630, RM1_KEYS_6630, true };
static const Rm1Phone rm1_phone_6680 = { "nokia6680", "eka1/rm36/core", rm1_patches_6680, false, 0, 0, false, RM1_CAM_6630, RM1_KEYS_6630, true };
/* Nokia 6681 (RM-57): the 6680 for America, its software one version on; no core patches */
static const Rm1Phone rm1_phone_6681 = { "nokia6681", "eka1/rm57/core", rm1_patches_none, false, 0, 0, false, RM1_CAM_6630, RM1_KEYS_6630, true };
static const Rm1Phone rm1_phone_n70 = { "nokian70", "eka1/rm84/core", rm1_patches_n70, true, 0, 0, false, RM1_CAM_N70, RM1_KEYS_N70, true };
static const Rm1Phone rm1_phone_n72 = { "nokian72", "eka1/rm180/core", rm1_patches_n72, true, 0, 0, false, RM1_CAM_N70, RM1_KEYS_N70, true };
/* H-rm42-display: the N90's 352x416 main display behind a controller on SoSSI (genericlcd_lcd.ldd) */
static const Rm1Phone rm1_phone_n90 = { "nokian90", "eka1/rm42/core", rm1_patches_n90, true, 352, 416, true, RM1_CAM_N90, RM1_KEYS_N90, true };

/*
 * Nokia E61i (RM-227 V 3.0633.69, S60 3rd, Symbian 9.1): Nokia's own EKA2 kernel on the N70's OMAP1710. The bootstrap's
 * tables: ROM at 0x10100000 (VA 0xF8000000), RAM from 0x10000000, 64 MB unless PRODUCT_ID_MSB says 0xB65F; the
 * peripherals 0xFFFBxxxx.. at VA 0x630Bxxxx.. [V] (docs/devices/nokia-e61i-rm227/bring-up.md). No core patches.
 */
static void rm1_patches_none(uint8_t *core, gsize len)
{
}

static const Rm1Phone rm1_phone_e61i = { "nokiae61i", "eka1/rm227/core", rm1_patches_none, true, 320, 240, false, RM1_CAM_NONE, RM1_KEYS_E61I, true, true };
/* Nokia E60 (RM-49 V 3.0633.09.04): the E61i's software and board; the display is the N90's kind (genericlcd_lcd.ldd,
 * 352x416 behind a controller), its own keypad (docs/devices/nokia-e60-rm49/bring-up.md) */
static const Rm1Phone rm1_phone_e60 = { "nokiae60", "eka1/rm49/core", rm1_patches_none, true, 352, 416, true, RM1_CAM_NONE, RM1_KEYS_E60, true, true };
/*
 * The other S60 3rd Edition phones (Symbian 9.1) on the E61i's board: image folder, screen, keypad, Wi-Fi chip and NAND
 * (docs/devices/nokia-<id>/bring-up.md). No core patches. The contacts are switch.dll's table: 28-byte entries {0 GPIO /
 * 1 MPUIO, pin, kind, scan codes for active / not, active level, switch} [V, all six ROMs].
 */
static const Rm1Phone rm1_phone_n80 = { "nokian80", "eka1/rm92/core", rm1_patches_none, true, 352, 416, true, RM1_CAM_NONE, RM1_KEYS_N80, true, true };
static const Rm1Phone rm1_phone_n92 = { "nokian92", "eka1/rm100/core", rm1_patches_none, true, 240, 320, true, RM1_CAM_NONE, RM1_KEYS_N92, true, true, .lcd_raw = true, .dcs_reads = true, .dcs_low = 0x1e, .gpio_high = 1ull << 31 /* the lid open; 32 = the screen turned */ };
static const Rm1Phone rm1_phone_n73 = { "nokian73", "eka1/rm133/core", rm1_patches_none, true, 240, 320, false, RM1_CAM_NONE, RM1_KEYS_N73, true, false, .mpuio_high = 1 << 1 /* the lens cover closed */ };
static const Rm1Phone rm1_phone_n71 = { "nokian71", "eka1/rm67/core", rm1_patches_none, true, 240, 320, false, RM1_CAM_NONE, RM1_KEYS_N71, true, false, .dcs_reads = true, .gpio_high = 1ull << 10 /* the lid open */ };
static const Rm1Phone rm1_phone_n91 = { "nokian91", "eka1/rm43/core", rm1_patches_none, true, 176, 208, false, RM1_CAM_NONE, RM1_KEYS_N91, true, true, .gpio_high = 1ull << 32 /* low: the keys are locked */ };
static const Rm1Phone rm1_phone_e70 = { "nokiae70", "eka1/rm10/core", rm1_patches_none, true, 352, 416, true, RM1_CAM_NONE, RM1_KEYS_E70, true, true, .gpio_high = 1ull << 9 /* folded: the portrait phone */ };

/* Nokia E61: the E61i's screen, the E60's software and NAND chip. E65 (a slider): the N73's kind of screen. N77 */
static const Rm1Phone rm1_phone_e61 = { "nokiae61", "eka1/rm89/core", rm1_patches_none, true, 320, 240, false, RM1_CAM_NONE, RM1_KEYS_E61, true, true };
static const Rm1Phone rm1_phone_e65 = { "nokiae65", "eka1/rm208/core", rm1_patches_none, true, 240, 320, false, RM1_CAM_NONE, RM1_KEYS_E65, true, true, .gpio_high = 1ull << 31 /* the slide open */ };
static const Rm1Phone rm1_phone_n77 = { "nokian77", "eka1/rm194/core", rm1_patches_none, true, 240, 320, true, RM1_CAM_NONE, RM1_KEYS_N77, true, false, .lcd_raw = true, .dcs_reads = true };

/* Nokia N75 (a fold): two DCS panels on the SoSSI, main and cover; the lid contact on the N92's line (switch.dll) [V] */
static const Rm1Phone rm1_phone_n75 = { "nokian75", "eka1/rm128/core", rm1_patches_none, true, 240, 320, false, RM1_CAM_NONE, RM1_KEYS_N75, true, false, .gpio_high = 1ull << 31 /* the lid open */ };

static void nokia6630_init(MachineState *machine)
{
    rm1_board_init(machine, &rm1_phone_6630);
}

static void nokia6680_init(MachineState *machine)
{
    rm1_board_init(machine, &rm1_phone_6680);
}

static void nokia6681_init(MachineState *machine)
{
    rm1_board_init(machine, &rm1_phone_6681);
}

static void nokian70_init(MachineState *machine)
{
    rm1_board_init(machine, &rm1_phone_n70);
}

static void nokian72_init(MachineState *machine)
{
    rm1_board_init(machine, &rm1_phone_n72);
}

static bool n90_fold_closed;
static bool n90_twisted;
static uint8_t n90_cam_angle = 180;
static bool n90_switches_live;

/* Nokia N90 (RM-42): four switch lines ekeyp.dll reads (docs/devices/nokia-n90-rm42/displays.md).
 * Resting open phone: GPIO 42 high, GPIO 61 / 54 / 43 low (camera-angle 180). */
static void n90_apply_switches(void)
{
    rm1_gpio_set_input(3, 13, n90_fold_closed);        /* GPIO 61 = Gpio4 bit 13, high = closed */
    rm1_gpio_set_input(2, 10, !n90_twisted);           /* GPIO 42 = Gpio3 bit 10, high = normal */
    rm1_gpio_set_input(3, 6, n90_cam_angle == 0);      /* GPIO 54 = Gpio4 bit 6, active high */
    rm1_gpio_set_input(2, 11, n90_cam_angle != 180);   /* GPIO 43 = Gpio3 bit 11, active low */
}

static void nokian90_init(MachineState *machine)
{
    rm1_board_init(machine, &rm1_phone_n90);
    n90_cover_init();
    n90_apply_switches();
    n90_switches_live = true;
}

/*
 * H-rm227-pll: the clocks as the boot loader leaves them. The kernel only reads them (kaomap 0xF80508EC): with the PLL
 * off, McBSP2 counts as slower than the Wi-Fi chip's 13750 kHz SPI clock x 2 and MCBSPSPI.DLL refuses every transfer
 * (-5) [V]. 19.2 MHz crystal (0xFFFE1130 bit 0) x 23 / 2 = 220.8 MHz, the one crystal and multiplier that gives
 * 13750 x 16 [I].
 */
static uint64_t e61i_osc_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr == 0;
}

static void e61i_osc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
}

static const MemoryRegionOps e61i_osc_ops = {
    .read = e61i_osc_read,
    .write = e61i_osc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void e61i_pll_reset(void *opaque)
{
    address_space_stw_le(&address_space_memory, 0xfffecf00, 0x2bb1, MEMTXATTRS_UNSPECIFIED, NULL);
}

/* the UARTs' OMAP registers: nokia6630_uartext.h */
static uint8_t e61i_uart_ext[RM227_UARTS][RM227_UART_SIZE];

static uint64_t e61i_uart_ext_read(void *opaque, hwaddr addr, unsigned size)
{
    return rm227_uart_ext_read(opaque, addr);
}

static void e61i_uart_ext_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    rm227_uart_ext_write(opaque, addr, val);
}

static const MemoryRegionOps e61i_uart_ext_ops = {
    .read = e61i_uart_ext_read,
    .write = e61i_uart_ext_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void e61i_uart_ext_reset(void *opaque)
{
    for (int i = 0; i < RM227_UARTS; i++) {
        rm227_uart_ext_reset(e61i_uart_ext[i]);
    }
}

/* the S60 3rd Edition phones on this board: E61, E61i, E60, E65, E70, N71, N73, N75, N77, N80, N91, N92 */
static void rm227_board_init(MachineState *machine, const Rm1Phone *ph)
{
    MemoryRegion *osc = g_new(MemoryRegion, 1);

    rm1_board_init(machine, ph);
    rm1_gptimer_pace(1);                    /* H-rm227-mstick */
    for (int i = 0; i < 64; i++) {
        if (ph->gpio_high >> i & 1) {
            rm1_gpio_set_input(i / 16, i % 16, true);
        }
    }
    rm1_mpuio_inputs(ph->mpuio_high);
    memory_region_init_io(osc, NULL, &e61i_osc_ops, NULL, "nokiae61i.osc", 4);
    memory_region_add_subregion_overlap(get_system_memory(), 0xfffe1130, osc, 10);
    qemu_register_reset(e61i_pll_reset, NULL);
    for (int i = 0; i < RM227_UARTS; i++) {
        MemoryRegion *uart = g_new(MemoryRegion, 1);

        memory_region_init_io(uart, NULL, &e61i_uart_ext_ops, e61i_uart_ext[i], "nokiae61i.uart-ext", 0x60);
        memory_region_add_subregion_overlap(get_system_memory(), rm227_uart_base[i] + 0x20, uart, 1);
    }
    qemu_register_reset(e61i_uart_ext_reset, NULL);
    /*
     * H-rm227-pasubtoc: the boot loader leaves PASUBTOC at 0x100F1000: {offset, size, .., name at +20} records of 32
     * bytes, the end marked by 0xFF at +20; SecLdd.LDD walks it without a limit and faults on zeros [V 0xF810E97C]. One
     * record, the protected program our secure ROM answers for (nokia6630_secrom.c); the offset is never read from.
     */
    {
        uint8_t *toc = (uint8_t *)memory_region_get_ram_ptr(machine->ram) + 0xf1000;

        memset(toc, 0, 0x20);
        stl_le_p(toc, 0x100);
        stl_le_p(toc + 4, 0x100);
        strcpy((char *)toc + 20, "PA_CRYPT");
        memset(toc + 0x20, 0xff, 0x20);
    }
    rm1_secrom_init(get_system_memory());
    /* the OMAP1710's caches (32 KB + 16 KB, 4-way, write-back class 0xE): the EKA2 kernel faults ("CacheFault") on
     * QEMU's class 0 [V] */
    {
        ARMCPRegInfo *ctr = (ARMCPRegInfo *)get_arm_cp_reginfo(ARM_CPU(first_cpu)->cp_regs,
                                                               ENCODE_CP_REG(15, 0, 1, 0, 0, 0, 1));

        ctr->resetvalue = 0x1d152192;       /* the CPU is realized inside omap1610_mpu_init */
    }
}

static void nokiae61i_init(MachineState *machine)
{
    /* H-rm227-nand: a 128 MB chip mednand.pdd knows (its small-page table 0x64018F58: 98/78, 8192 blocks) [I: which] */
    rm1_nand_set_chip(0x98, 0x78, 8192, false);
    rm227_board_init(machine, &rm1_phone_e61i);
}

static void nokiae60_init(MachineState *machine)
{
    /* H-rm227-nand: the E60's driver knows 128 MB large-page chips only (EC / 2C / 98 A1, 0x640189FC) [V; I: which] */
    rm1_nand_set_chip(0xec, 0xa1, 1024, true);
    rm227_board_init(machine, &rm1_phone_e60);
}

/* small-page 128 MB (98/78) as the E61i, large-page (EC/A1) as the E60: each driver's own table has the chip [V] */
static void nokian80_init(MachineState *machine)
{
    rm1_nand_set_chip(0x98, 0x78, 8192, false);
    rm227_board_init(machine, &rm1_phone_n80);
}

static void nokian92_init(MachineState *machine)
{
    rm1_nand_set_chip(0x98, 0x78, 8192, false);
    rm227_board_init(machine, &rm1_phone_n92);
    rm227_cover_init(3, 128, 36, 2, 0);
}

static void nokian73_init(MachineState *machine)
{
    rm1_nand_set_chip(0x98, 0x78, 8192, false);
    rm227_board_init(machine, &rm1_phone_n73);
}

static void nokian71_init(MachineState *machine)
{
    rm1_nand_set_chip(0x98, 0x78, 8192, false);
    rm227_board_init(machine, &rm1_phone_n71);
    rm227_cover_init(1, 98, 70, 0, 0);
}

static void nokian91_init(MachineState *machine)
{
    rm1_nand_set_chip(0x98, 0x78, 8192, false);
    rm227_board_init(machine, &rm1_phone_n91);
    rm43_hdd_init(rm1_board_mpu, rm43_hdd_file);
    rm43_accel_init(rm1_board_mpu);
}

static void nokiae70_init(MachineState *machine)
{
    rm1_nand_set_chip(0xec, 0xa1, 1024, true);
    rm227_board_init(machine, &rm1_phone_e70);
    e70_kbd_init(rm1_board_mpu);
}

static void nokiae61_init(MachineState *machine)
{
    rm1_nand_set_chip(0xec, 0xa1, 1024, true);
    rm227_board_init(machine, &rm1_phone_e61);
}

static void nokiae65_init(MachineState *machine)
{
    rm1_nand_set_chip(0x98, 0x78, 8192, false);
    rm227_board_init(machine, &rm1_phone_e65);
}

static void nokian77_init(MachineState *machine)
{
    rm1_nand_set_chip(0x98, 0x78, 8192, false);
    rm227_board_init(machine, &rm1_phone_n77);
}

static void nokian75_init(MachineState *machine)
{
    rm1_nand_set_chip(0x98, 0x78, 8192, false);
    rm227_board_init(machine, &rm1_phone_n75);
    rm1_display_cover_init(128, 160);
}

static void nokia9300_init(MachineState *machine)
{
    ra2_board_init(machine, &ra2_phone_9300);
}

static void nokia9300i_init(MachineState *machine)
{
    ra2_board_init(machine, &ra2_phone_9300i);
}

static void nokia9500_init(MachineState *machine)
{
    ra2_board_init(machine, &ra2_phone_9500);
}

static void nokia7710_init(MachineState *machine)
{
    ra2_board_init(machine, &ra2_phone_7710);
}

static char *ra2_get_ppm(Object *obj, Error **errp)
{
    return g_strdup(ra2_images ? ra2_images : "");
}

static void ra2_set_ppm(Object *obj, const char *value, Error **errp)
{
    g_free(ra2_images);
    ra2_images = *value ? g_strdup(value) : NULL;
}

static char *ra2_get_isi(Object *obj, Error **errp)
{
    return g_strdup(ra2_isi ? ra2_isi : "");
}

static void ra2_set_isi(Object *obj, const char *value, Error **errp)
{
    g_free(ra2_isi);
    ra2_isi = *value ? g_strdup(value) : NULL;
}

static char *ra2_get_flash(Object *obj, Error **errp)
{
    return g_strdup(ra2_flash ? ra2_flash : "");
}

static void ra2_set_flash(Object *obj, const char *value, Error **errp)
{
    g_free(ra2_flash);
    ra2_flash = *value ? g_strdup(value) : NULL;
}

static char *ra2_get_irda(Object *obj, Error **errp)
{
    return g_strdup(ra2_irda ? ra2_irda : "");
}

static void ra2_set_irda(Object *obj, const char *value, Error **errp)
{
    g_free(ra2_irda);
    ra2_irda = *value ? g_strdup(value) : NULL;
}

static char *ra2_get_dsp(Object *obj, Error **errp)
{
    return g_strdup(ra2_dsp ? ra2_dsp : "");
}

static void ra2_set_dsp(Object *obj, const char *value, Error **errp)
{
    g_free(ra2_dsp);
    ra2_dsp = *value ? g_strdup(value) : NULL;
}

static char *ra2_get_dsp_rom(Object *obj, Error **errp)
{
    return g_strdup(ra2_dsp_rom ? ra2_dsp_rom : "");
}

static void ra2_set_dsp_rom(Object *obj, const char *value, Error **errp)
{
    g_free(ra2_dsp_rom);
    ra2_dsp_rom = *value ? g_strdup(value) : NULL;
}

static char *rm1_get_mmc(Object *obj, Error **errp)
{
    return g_strdup(rm1_mmc ? rm1_mmc : "");
}

static void rm1_set_mmc(Object *obj, const char *value, Error **errp)
{
    g_free(rm1_mmc);
    rm1_mmc = *value ? g_strdup(value) : NULL;
}

static void ra2_class_props(ObjectClass *oc)
{
    object_class_property_add_str(oc, "irda", ra2_get_irda, ra2_set_irda);
    object_class_property_set_description(oc, "irda", "the IR link (9500): udp:HOST:PORT@[LHOST]:LPORT");
    object_class_property_add_str(oc, "ppm", ra2_get_ppm, ra2_set_ppm);
    object_class_property_set_description(oc, "ppm", "eka1/ra2/images (ra2_extract.py output)");
    object_class_property_add_str(oc, "isi", ra2_get_isi, ra2_set_isi);
    object_class_property_set_description(oc, "isi", "the modem's ISI reply table (ngage_isi.c format)");
    object_class_property_add_str(oc, "flash", ra2_get_flash, ra2_set_flash);
    object_class_property_set_description(oc, "flash", "C: (partition 0) kept in this file across boots");
    object_class_property_add_str(oc, "dsp-rom", ra2_get_dsp_rom, ra2_set_dsp_rom);
    object_class_property_set_description(oc, "dsp-rom", "the DSP's mask ROM (tools/c55x/dsp_rom.py)");
    object_class_property_add_str(oc, "dsp", ra2_get_dsp, ra2_set_dsp);
    object_class_property_set_description(oc, "dsp", "c55x (default; not on the 9300): the phone's DSP program runs on the "
                                          "C55x core; stub: no DSP, no sound");
}

static void nokia9300_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    ra2_class_props(oc);
    mc->desc = "Nokia 9300 (RAE-6, OMAP1510, Symbian 7.0s EKA1) bring-up board";
    mc->init = nokia9300_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("ti925t");
    mc->default_ram_size = RA2_SDRAM_SIZE;
    mc->default_ram_id = "nokia9300.sdram";
}

static const TypeInfo nokia9300_type = {
    .name = MACHINE_TYPE_NAME("nokia9300"),
    .parent = TYPE_MACHINE,
    .class_init = nokia9300_class_init,
    .interfaces = arm_machine_interfaces,
};

static void nokia9300i_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    ra2_class_props(oc);
    mc->desc = "Nokia 9300i (RA-8, OMAP1510, Symbian 7.0s EKA1) bring-up board";
    mc->init = nokia9300i_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("ti925t");
    mc->default_ram_size = RA2_SDRAM_SIZE;
    mc->default_ram_id = "nokia9300i.sdram";
}

static const TypeInfo nokia9300i_type = {
    .name = MACHINE_TYPE_NAME("nokia9300i"),
    .parent = TYPE_MACHINE,
    .class_init = nokia9300i_class_init,
    .interfaces = arm_machine_interfaces,
};

static void nokia9500_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    ra2_class_props(oc);
    mc->desc = "Nokia 9500 Communicator (RA-2, OMAP1510, Symbian 7.0s EKA1) bring-up board";
    mc->init = nokia9500_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("ti925t");
    mc->default_ram_size = RA2_SDRAM_SIZE;
    mc->default_ram_id = "nokia9500.sdram";
}

static const TypeInfo nokia9500_type = {
    .name = MACHINE_TYPE_NAME("nokia9500"),
    .parent = TYPE_MACHINE,
    .class_init = nokia9500_class_init,
    .interfaces = arm_machine_interfaces,
};

static void nokia7710_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    ra2_class_props(oc);
    mc->desc = "Nokia 7710 (RM-12, OMAP1510, Series 90, Symbian 7.0s EKA1) bring-up board";
    mc->init = nokia7710_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("ti925t");
    mc->default_ram_size = RA2_SDRAM_SIZE;          /* bootstrap table: 64 MB at 0x10000000 [V] */
    mc->default_ram_id = "nokia7710.sdram";
}

static const TypeInfo nokia7710_type = {
    .name = MACHINE_TYPE_NAME("nokia7710"),
    .parent = TYPE_MACHINE,
    .class_init = nokia7710_class_init,
    .interfaces = arm_machine_interfaces,
};

/* the phones of the 6630's board */
/* gpio-in=LINE:LEVEL[,..]: hold GPIO inputs of the BB5 board at a level, also on a running phone (qom-set /machine gpio-in
 * 42:1): the lid, slide and cover contacts, and finding out which line is which */
static void rm1_set_gpio_in(Object *obj, const char *value, Error **errp)
{
    g_auto(GStrv) v = g_strsplit(value, ",", -1);

    for (char **p = v; *p; p++) {
        unsigned line, level;

        if (sscanf(*p, "%u:%u", &line, &level) != 2 || line > 63 || level > 1) {
            error_setg(errp, "gpio-in: %s is not LINE:LEVEL (0-63, 0-1)", *p);
            return;
        }
        rm1_gpio_set_input(line / 16, line % 16, level);
    }
}

static char *rm43_get_hdd(Object *obj, Error **errp)
{
    return g_strdup(rm43_hdd_file ? rm43_hdd_file : "");
}

static void rm43_set_hdd(Object *obj, const char *value, Error **errp)
{
    g_free(rm43_hdd_file);
    rm43_hdd_file = *value ? g_strdup(value) : NULL;
}

static void rm1_class_props(ObjectClass *oc)
{
    object_class_property_add_str(oc, "gpio-in", NULL, rm1_set_gpio_in);
    object_class_property_set_description(oc, "gpio-in", "set GPIO inputs of a running phone: LINE:LEVEL[,LINE:LEVEL..]");
    object_class_property_add_str(oc, "mmc", rm1_get_mmc, rm1_set_mmc);
    object_class_property_set_description(oc, "mmc", "the memory card image (E:), eka1/tools/ngage_card.py");
}

static void nokia6630_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    ra2_class_props(oc);
    rm1_class_props(oc);
    mc->desc = "Nokia 6630 (RM-1, BB5 OMAP1610, S60 2nd FP2, Symbian 8.0a EKA1) bring-up board";
    mc->init = nokia6630_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926");     /* the OMAP1610's MPU core */
    mc->default_ram_size = 64 * MiB;    /* bootstrap table: RAM at 0x10100000 + 32 MB [V]; 64 MB covers it */
    mc->default_ram_id = "nokia6630.sdram";
}

static const TypeInfo nokia6630_type = {
    .name = MACHINE_TYPE_NAME("nokia6630"),
    .parent = TYPE_MACHINE,
    .class_init = nokia6630_class_init,
    .interfaces = arm_machine_interfaces,
};

static void nokia6680_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    ra2_class_props(oc);
    rm1_class_props(oc);
    mc->desc = "Nokia 6680 (RM-36, BB5 OMAP1610, S60 2nd FP2, Symbian 8.0a EKA1) bring-up board";
    mc->init = nokia6680_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926");     /* as the 6630 */
    mc->default_ram_size = 64 * MiB;                        /* as the 6630 */
    mc->default_ram_id = "nokia6680.sdram";
}

static const TypeInfo nokia6680_type = {
    .name = MACHINE_TYPE_NAME("nokia6680"),
    .parent = TYPE_MACHINE,
    .class_init = nokia6680_class_init,
    .interfaces = arm_machine_interfaces,
};

static void nokia6681_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    ra2_class_props(oc);
    rm1_class_props(oc);
    mc->desc = "Nokia 6681 (RM-57 V 7.11.00, BB5 OMAP1610, S60 2nd FP2, Symbian 8.0a EKA1) bring-up board";
    mc->init = nokia6681_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926");     /* as the 6630 */
    mc->default_ram_size = 64 * MiB;                        /* as the 6630 */
    mc->default_ram_id = "nokia6681.sdram";
}

static const TypeInfo nokia6681_type = {
    .name = MACHINE_TYPE_NAME("nokia6681"),
    .parent = TYPE_MACHINE,
    .class_init = nokia6681_class_init,
    .interfaces = arm_machine_interfaces,
};

static void nokian70_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    ra2_class_props(oc);
    rm1_class_props(oc);
    mc->desc = "Nokia N70 (RM-84, BB5 OMAP1610, S60 2nd FP3, Symbian 8.1a EKA1) bring-up board";
    mc->init = nokian70_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926");
    /* bootstrap memory table: RAM at 0x10100000 + 64 MB (ROM +0xD20) [V]; with 64 MB from 0x10000000 the
     * bootstrap's stack (top of its table) fell off the RAM and it restarted for ever (stall 2) */
    mc->default_ram_size = 128 * MiB;
    mc->default_ram_id = "nokian70.sdram";
}

static const TypeInfo nokian70_type = {
    .name = MACHINE_TYPE_NAME("nokian70"),
    .parent = TYPE_MACHINE,
    .class_init = nokian70_class_init,
    .interfaces = arm_machine_interfaces,
};

static void nokian72_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    ra2_class_props(oc);
    rm1_class_props(oc);
    mc->desc = "Nokia N72 (RM-180, BB5 OMAP1710, S60 2nd FP3, Symbian 8.1a EKA1) bring-up board";
    mc->init = nokian72_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926");
    /* the bootstrap's memory table (ROM +0xD0C): 64 MB at 0x10100000, as the N70's [V] */
    mc->default_ram_size = 128 * MiB;
    mc->default_ram_id = "nokian72.sdram";
}

static const TypeInfo nokian72_type = {
    .name = MACHINE_TYPE_NAME("nokian72"),
    .parent = TYPE_MACHINE,
    .class_init = nokian72_class_init,
    .interfaces = arm_machine_interfaces,
};

static bool n90_get_fold(Object *obj, Error **errp)
{
    return n90_fold_closed;
}

/* object_class_property_add_bool's plain setter: a visitor-style one here took `value` for a Visitor * and crashed */
static void n90_set_fold(Object *obj, bool value, Error **errp)
{
    n90_fold_closed = value;
    if (n90_switches_live) {
        n90_apply_switches();
    }
}

static bool n90_get_twisted(Object *obj, Error **errp)
{
    return n90_twisted;
}

/* object_class_property_add_bool's plain setter: a visitor-style one here took `value` for a Visitor * and crashed */
static void n90_set_twisted(Object *obj, bool value, Error **errp)
{
    n90_twisted = value;
    if (n90_switches_live) {
        n90_apply_switches();
    }
}

static void n90_get_cam_angle(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    visit_type_uint8(v, name, &n90_cam_angle, errp);
}

static void n90_set_cam_angle(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    uint8_t val;

    if (!visit_type_uint8(v, name, &val, errp)) {
        return;
    }
    if (val != 0 && val != 90 && val != 180) {
        error_setg(errp, "camera-angle: 0, 90 or 180");
        return;
    }
    n90_cam_angle = val;
    if (n90_switches_live) {
        n90_apply_switches();
    }
}

static void nokian90_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    ra2_class_props(oc);
    rm1_class_props(oc);
    object_class_property_add_bool(oc, "fold-closed", n90_get_fold, n90_set_fold);
    object_class_property_set_description(oc, "fold-closed", "clamshell fold closed (GPIO 61 high)");
    object_class_property_add_bool(oc, "twisted", n90_get_twisted, n90_set_twisted);
    object_class_property_set_description(oc, "twisted", "display twisted to landscape (GPIO 42 low)");
    object_class_property_add(oc, "camera-angle", "uint8", n90_get_cam_angle, n90_set_cam_angle, NULL, NULL);
    object_class_property_set_description(oc, "camera-angle", "camera hinge angle: 0, 90 or 180 (default 180)");
    mc->desc = "Nokia N90 (RM-42, BB5 OMAP1710, S60 2nd FP3, Symbian 8.1a EKA1) bring-up board";
    mc->init = nokian90_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926");
    /* the bootstrap's memory table (ROM +0xD04): 64 MB at 0x10100000, as the N70's [V] */
    mc->default_ram_size = 128 * MiB;
    mc->default_ram_id = "nokian90.sdram";
}

static const TypeInfo nokian90_type = {
    .name = MACHINE_TYPE_NAME("nokian90"),
    .parent = TYPE_MACHINE,
    .class_init = nokian90_class_init,
    .interfaces = arm_machine_interfaces,
};

static void nokiae61i_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    ra2_class_props(oc);
    rm1_class_props(oc);
    mc->desc = "Nokia E61i (RM-227, BB5 OMAP1710, S60 3rd, Symbian 9.1 EKA2) bring-up board";
    mc->init = nokiae61i_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926");
    mc->default_ram_size = 64 * MiB;        /* bootstrap RAM size function (ROM +0x1560) [V] */
    mc->default_ram_id = "nokiae61i.sdram";
}

static const TypeInfo nokiae61i_type = {
    .name = MACHINE_TYPE_NAME("nokiae61i"),
    .parent = TYPE_MACHINE,
    .class_init = nokiae61i_class_init,
    .interfaces = arm_machine_interfaces,
};

static void nokiae60_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    ra2_class_props(oc);
    rm1_class_props(oc);
    mc->desc = "Nokia E60 (RM-49, BB5 OMAP1710, S60 3rd, Symbian 9.1 EKA2) bring-up board";
    mc->init = nokiae60_init;
    mc->ignore_memory_transaction_failures = true;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926");
    mc->default_ram_size = 64 * MiB;
    mc->default_ram_id = "nokiae60.sdram";
}

static const TypeInfo nokiae60_type = {
    .name = MACHINE_TYPE_NAME("nokiae60"),
    .parent = TYPE_MACHINE,
    .class_init = nokiae60_class_init,
    .interfaces = arm_machine_interfaces,
};

/* the other S60 3rd Edition phones: 64 MB [V E61i's bootstrap; the same code] */
#define RM227_MACHINE(NAME, DESC) \
static void NAME##_class_init(ObjectClass *oc, const void *data) \
{ \
    MachineClass *mc = MACHINE_CLASS(oc); \
 \
    ra2_class_props(oc); \
    rm1_class_props(oc); \
    mc->desc = DESC; \
    mc->init = NAME##_init; \
    mc->ignore_memory_transaction_failures = true; \
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926"); \
    mc->default_ram_size = 64 * MiB; \
    mc->default_ram_id = #NAME ".sdram"; \
    if (!strcmp(#NAME, "nokiae70")) { \
        e70_kbd_class_props(oc);         /* "unfolded" */ \
    } \
    if (!strcmp(#NAME, "nokian91")) { \
        object_class_property_add_str(oc, "hdd", rm43_get_hdd, rm43_set_hdd); \
        object_class_property_set_description(oc, "hdd", "the hard disk image (E:)"); \
    } \
} \
 \
static const TypeInfo NAME##_type = { \
    .name = MACHINE_TYPE_NAME(#NAME), \
    .parent = TYPE_MACHINE, \
    .class_init = NAME##_class_init, \
    .interfaces = arm_machine_interfaces, \
};

RM227_MACHINE(nokian80, "Nokia N80 (RM-92 V 5.0719.0.2, BB5 OMAP1710, S60 3rd, Symbian 9.1 EKA2) bring-up board")
RM227_MACHINE(nokian92, "Nokia N92 (RM-100 V 5.0748.2.0.4, BB5 OMAP1710, S60 3rd, Symbian 9.1 EKA2) bring-up board")
RM227_MACHINE(nokian73, "Nokia N73 Music Edition (RM-133 V 4.0839.42.2.1, BB5 OMAP1710, S60 3rd, Symbian 9.1 EKA2) bring-up board")
RM227_MACHINE(nokian71, "Nokia N71 (RM-67 V 4.0642.1.05, BB5 OMAP1710, S60 3rd, Symbian 9.1 EKA2) bring-up board")
RM227_MACHINE(nokian91, "Nokia N91 8GB (RM-43 V 3.10.023, BB5 OMAP1710, S60 3rd, Symbian 9.1 EKA2) bring-up board")
RM227_MACHINE(nokiae70, "Nokia E70 (RM-10 V 3.0633.09.04, BB5 OMAP1710, S60 3rd, Symbian 9.1 EKA2) bring-up board")
RM227_MACHINE(nokiae61, "Nokia E61 (RM-89 V 3.0633.09.04, BB5 OMAP1710, S60 3rd, Symbian 9.1 EKA2) bring-up board")
RM227_MACHINE(nokiae65, "Nokia E65 (RM-208 V 4.0633.74.00, BB5 OMAP1710, S60 3rd, Symbian 9.1 EKA2) bring-up board")
RM227_MACHINE(nokian75, "Nokia N75 (RM-128 V 20.1.172, BB5 OMAP1710, S60 3rd, Symbian 9.1 EKA2) bring-up board")
RM227_MACHINE(nokian77, "Nokia N77 (RM-194 V 3.0820.21.0.1, BB5 OMAP1710, S60 3rd, Symbian 9.1 EKA2) bring-up board")

static void nokia9500_register(void)
{
    type_register_static(&nokia9300_type);
    type_register_static(&nokia9300i_type);
    type_register_static(&nokia9500_type);
    type_register_static(&nokia6630_type);
    type_register_static(&nokia6680_type);
    type_register_static(&nokia6681_type);
    type_register_static(&nokian70_type);
    type_register_static(&nokian72_type);
    type_register_static(&nokian90_type);
    type_register_static(&nokiae61i_type);
    type_register_static(&nokiae60_type);
    type_register_static(&nokian80_type);
    type_register_static(&nokian92_type);
    type_register_static(&nokian73_type);
    type_register_static(&nokian71_type);
    type_register_static(&nokian91_type);
    type_register_static(&nokiae70_type);
    type_register_static(&nokiae61_type);
    type_register_static(&nokiae65_type);
    type_register_static(&nokian77_type);
    type_register_static(&nokian75_type);
    type_register_static(&nokia7710_type);
}

type_init(nokia9500_register)

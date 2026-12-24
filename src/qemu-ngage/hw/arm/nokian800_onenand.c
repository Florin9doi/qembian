/*
 * The Nokia N800's OneNAND: see nokian800_onenand.h for the origin and the differences.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "qemu/timer.h"
#include "nokian800_onenand.h"
#include "nokian800_onenand_ecc.h"

#define CONFIG_NO_ECC (1 << 8)          /* system configuration 1: the chip leaves the ECC to the host */
#define SECTORS 4                       /* 512 + 16 byte sectors a page */

enum {                                  /* controller status */
    ERR_CMD = 1 << 10, ERR_ERASE = 1 << 11, ERR_PROG = 1 << 12, ERR_LOAD = 1 << 13,
};
enum {                                  /* interrupt status */
    INT_RESET = 1 << 4, INT_ERASE = 1 << 5, INT_PROG = 1 << 6, INT_LOAD = 1 << 7, INT_ALL = 1 << 15,
};
enum { LOCK_TIGHT = 1, LOCK_LOCKED = 2, LOCK_UNLOCKED = 4 };

typedef struct {
    MemoryRegion container, regs, ram, ram_alias;
    qemu_irq irq;
    uint8_t *store, *otp;
    int fd;
    uint32_t blocks;
    uint16_t id;
    off_t at;                           /* the array's place in the file */
    uint8_t *mem;                       /* buffer RAM: main at 0, spare at 0x10000 (word address 0x8000) */
    uint16_t addr[8], unlock[2], config[2], command, status, intstatus, wpstatus, start_buffer;
    uint8_t wp[N800_ONENAND_BLOCKS];
    bool otp_mode, boot_load;
    uint16_t pending;                   /* the interrupt bits of the command under way */
    int64_t ready;                      /* ... and when it ends (virtual ns) */
    QEMUTimer *timer;
} N800OneNand;

/*
 * How long the chip is busy. A load has the transfer over the 16-bit bus with it. The times matter: with an instant
 * flash the 2006 software starts X before udev has made /dev/tty2, and X gives up (2 boots in 10).
 * [I: typical data sheet figures of the 2 Gbit part]
 */
#define BUSY_LOAD_NS    80000
#define BUSY_PROG_NS    220000
#define BUSY_ERASE_NS   500000

static N800OneNand onenand = { .blocks = N800_ONENAND_BLOCKS, .id = 0x0040 };   /* 2 Gbit, one die, muxed, 1.8 V */

void n800_onenand_chip(uint32_t blocks, uint16_t id, off_t at)
{
    onenand.blocks = blocks;
    onenand.id = id;
    onenand.at = at;
}

static size_t array_size(N800OneNand *s)
{
    return (size_t)s->blocks * N800_ONENAND_PPB * N800_ONENAND_RAW;
}

uint8_t *n800_onenand_page(uint32_t page)
{
    return onenand.store + (size_t)page * N800_ONENAND_RAW;
}

uint8_t *n800_onenand_otp(uint32_t page)
{
    return onenand.otp + page * N800_ONENAND_RAW;
}

static void update_irq(N800OneNand *s)
{
    /* INT pin: enabled by configuration bit 5, active level in bit 6 */
    qemu_set_irq(s->irq, !!(s->intstatus & INT_ALL) == !!(s->config[0] & 0x40));
}

static void command_end(N800OneNand *s)
{
    if (s->pending && qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= s->ready) {
        s->intstatus |= s->pending;
        s->pending = 0;
        update_irq(s);
    }
}

static void command_timer(void *opaque)
{
    command_end(opaque);
}

static void flush(N800OneNand *s, uint32_t page, uint32_t pages)
{
    size_t len = (size_t)pages * N800_ONENAND_RAW;

    if (s->fd >= 0 && !s->otp_mode &&
        pwrite(s->fd, n800_onenand_page(page), len, s->at + (off_t)page * N800_ONENAND_RAW) != (ssize_t)len) {
        error_report("nokian800: flash write-through failed: %s", strerror(errno));
    }
}

static uint8_t *array_page(N800OneNand *s, uint32_t block, uint32_t page)
{
    if (s->otp_mode) {
        return n800_onenand_otp(page);
    }
    return block < s->blocks ? n800_onenand_page(block * N800_ONENAND_PPB + page) : NULL;
}

/* move sectors between a page and the buffer RAM; program = towards the array, where bits only go from 1 to 0 */
static bool transfer(N800OneNand *s, int block_reg, int page_reg, bool program, bool main_area)
{
    uint32_t block = s->addr[block_reg] & 0xfff, page = (s->addr[page_reg] >> 2) & 0x3f;
    unsigned sector = s->addr[page_reg] & 3, buf = (s->start_buffer >> 8) & 0xf;
    unsigned count = (s->start_buffer & 3) ?: SECTORS;
    unsigned main0 = buf & 8 ? 0x400 + ((buf >> 2) & 1) * 0x800 : 0;
    unsigned spare0 = buf & 8 ? 0x10020 + ((buf >> 2) & 1) * 0x40 : 0x10000;
    uint8_t *p = array_page(s, block, page);

    if (!p || (program && !s->otp_mode && s->wp[block] != LOCK_UNLOCKED)) {
        return false;
    }
    for (unsigned i = 0; i < count; i++) {
        unsigned from = (sector + i) % SECTORS, to = (buf + i) % SECTORS;
        uint8_t *am = p + from * 512, *as = p + N800_ONENAND_PAGE + from * 16;
        uint8_t *bm = s->mem + main0 + to * 512, *bs = s->mem + spare0 + to * 16;

        if (!program) {
            if (main_area) {
                memcpy(bm, am, 512);
            }
            memcpy(bs, as, 16);
            continue;
        }
        for (int j = 0; main_area && j < 512; j++) {
            am[j] &= bm[j];
        }
        for (int j = 0; j < 16; j++) {
            as[j] &= bs[j];
        }
        if (main_area && !(s->config[0] & CONFIG_NO_ECC)) {
            uint8_t ecc[3];

            onenand_ecc(bm, ecc);
            for (int j = 0; j < 3; j++) {
                as[ONENAND_ECC_AT + j] &= ecc[j];
            }
        }
    }
    if (program) {
        flush(s, block * N800_ONENAND_PPB + page, 1);
    }
    memory_region_set_dirty(&s->ram, 0, memory_region_size(&s->ram));
    return true;
}

static void soft_reset(N800OneNand *s, bool cold)
{
    memset(s->addr, 0, sizeof(s->addr));
    memset(s->unlock, 0, sizeof(s->unlock));
    s->command = s->status = s->start_buffer = 0;
    s->config[0] = 0x40c0;
    s->config[1] = 0;
    s->intstatus = cold ? INT_ALL | INT_LOAD : INT_ALL | INT_RESET;
    s->wpstatus = LOCK_LOCKED;
    s->otp_mode = s->boot_load = false;
    s->pending = 0;
    if (cold) {
        memset(s->wp, LOCK_LOCKED, sizeof(s->wp));
        memcpy(s->mem, n800_onenand_page(0), 1024);
    }
    update_irq(s);
}

static void lock_range(N800OneNand *s, uint8_t to)
{
    for (uint32_t b = s->unlock[0]; b <= s->unlock[1]; b++) {
        if (b >= s->blocks) {
            s->status |= ERR_CMD;
            return;
        }
        if (s->wp[b] != LOCK_TIGHT && !(to == LOCK_TIGHT && s->wp[b] == LOCK_UNLOCKED)) {
            s->wp[b] = to;
        }
        s->wpstatus = s->wp[b];
    }
}

static void command(N800OneNand *s)
{
    uint16_t done = INT_ALL;

    switch (s->command) {
    case 0x00: case 0x13:               /* load a page: main and spare, spare only */
        if (!transfer(s, 0, 7, false, s->command == 0)) {
            s->status |= ERR_CMD | ERR_LOAD;
        }
        done |= INT_LOAD;
        break;
    case 0x80: case 0x1a:               /* program: main and spare, spare only */
        if (!transfer(s, 0, 7, true, s->command == 0x80)) {
            s->status |= ERR_CMD | ERR_PROG;
        }
        done |= INT_PROG;
        break;
    case 0x1b:                          /* copy-back program */
        if (!transfer(s, 0, 7, false, true) || !transfer(s, 2, 3, true, true)) {
            s->status |= ERR_CMD | ERR_PROG;
        }
        done |= INT_PROG;
        break;
    case 0x23:                          /* unlock, lock, lock-tight a range; unlock all */
        lock_range(s, LOCK_UNLOCKED);
        break;
    case 0x2a:
        lock_range(s, LOCK_LOCKED);
        break;
    case 0x2c:
        lock_range(s, LOCK_TIGHT);
        break;
    case 0x27:
        for (uint32_t b = 0; b < s->blocks; b++) {
            if (s->wp[b] != LOCK_TIGHT) {
                s->wp[b] = LOCK_UNLOCKED;
            }
        }
        s->wpstatus = LOCK_UNLOCKED;
        break;
    case 0x71:                          /* erase verify */
        break;
    case 0x94: case 0x95: {             /* erase a block; one of several */
        uint32_t block = s->addr[0] & 0xfff;

        if (s->otp_mode || block >= s->blocks || s->wp[block] != LOCK_UNLOCKED) {
            s->status |= ERR_CMD | ERR_ERASE;
        } else {
            memset(n800_onenand_page(block * N800_ONENAND_PPB), 0xff, N800_ONENAND_PPB * N800_ONENAND_RAW);
            flush(s, block * N800_ONENAND_PPB, N800_ONENAND_PPB);
        }
        done |= INT_ERASE;
        break;
    }
    case 0x30:                          /* erase resume; 0xb0 suspends */
        done |= INT_ERASE;
        break;
    case 0xb0:
        break;
    case 0xf0: case 0xf3:
        soft_reset(s, false);
        return;
    case 0x65:                          /* the OTP block takes the array's place until a reset */
        s->otp_mode = true;
        s->addr[0] = 0;
        break;
    default:
        s->status |= ERR_CMD;
        qemu_log_mask(LOG_GUEST_ERROR, "n800-onenand: unknown command %x\n", s->command);
    }
    s->pending |= done;
    s->ready = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
               (done & INT_ERASE ? BUSY_ERASE_NS : done & INT_PROG ? BUSY_PROG_NS : done & INT_LOAD ? BUSY_LOAD_NS : 0);
    if (done == INT_ALL) {
        command_end(s);
    } else {
        timer_mod(s->timer, s->ready);
    }
}

static uint64_t onenand_read(void *opaque, hwaddr addr, unsigned size)
{
    N800OneNand *s = opaque;
    unsigned r = addr >> 1;

    switch (r) {
    case 0x0000 ... 0xbffe: return lduw_le_p(s->mem + (addr & ~1));
    case 0xf000: return 0x00ec;         /* Samsung */
    case 0xf001: return s->id;
    case 0xf002: return 0x0000;         /* version: the slowest speed grade (40 MHz) */
    case 0xf003: return N800_ONENAND_PAGE;
    case 0xf004: return 0x200;
    case 0xf005: return 0x201;          /* two data buffers, one boot buffer */
    case 0xf100 ... 0xf107: return s->addr[r - 0xf100];
    case 0xf200: return s->start_buffer;
    case 0xf220: return s->command;
    case 0xf221: return s->config[0];
    case 0xf222: return s->config[1];
    case 0xf240: return s->status | (s->otp_mode ? 1 << 6 : 0);
    case 0xf241:
        command_end(s);
        return s->intstatus;
    case 0xf24c: return s->unlock[0];
    case 0xf24d: return s->unlock[1];
    case 0xf24e:
        /* the state of the block in start address 1 [V Linux onenand_check_lock_status, NoLo "WP status"] */
        return s->wp[s->addr[0] & (s->blocks - 1)];
    case 0xf006:                        /* technology: NAND SLC */
    case 0xff00 ... 0xff08: return 0;   /* no ECC errors */
    }
    qemu_log_mask(LOG_GUEST_ERROR, "n800-onenand: read of unknown register %x\n", r);
    return 0;
}

static void onenand_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    N800OneNand *s = opaque;
    unsigned r = addr >> 1;

    switch (r) {
    case 0x0000 ... 0x01ff:             /* the boot partition's command window */
        if (s->boot_load) {
            s->boot_load = false;
            if (val == 0) {
                s->start_buffer = 0x0800;
                transfer(s, 0, 7, false, true);
                s->addr[7] = (s->addr[7] + 4) & 0xff;
            }
        } else if (val == 0xf0) {
            soft_reset(s, false);
        } else if (val == 0xe0) {
            s->boot_load = true;
        } else if (val == 0x90) {
            stw_le_p(s->mem, 0xec);
            stw_le_p(s->mem + 2, s->id);
            stw_le_p(s->mem + 4, s->wpstatus);
        }
        return;
    case 0xf100 ... 0xf107: s->addr[r - 0xf100] = val; return;
    case 0xf200: s->start_buffer = val & 0x0f03; return;
    case 0xf220:
        s->command = val;
        command(s);
        return;
    case 0xf221:
        s->config[0] = val;
        update_irq(s);
        return;
    case 0xf222: s->config[1] = val; return;
    case 0xf241:
        s->intstatus &= val;
        if (!(s->intstatus & INT_ALL)) {
            s->status &= ~(ERR_CMD | ERR_ERASE | ERR_PROG | ERR_LOAD);
        }
        update_irq(s);
        return;
    case 0xf24c:
        s->unlock[0] = s->unlock[1] = val & (s->blocks - 1);
        return;
    case 0xf24d: s->unlock[1] = val & (s->blocks - 1); return;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "n800-onenand: write to unknown register %x = %x\n", r, (unsigned)val);
}

static const MemoryRegionOps onenand_ops = {
    .read = onenand_read,
    .write = onenand_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

void n800_onenand_reset(void)
{
    soft_reset(&onenand, true);
}

static bool read_file(N800OneNand *s, const char *path, uint8_t *to)
{
    int fd = open(path, O_RDONLY);
    size_t at = 0, len = array_size(s);
    ssize_t n;

    while (fd >= 0 && at < len && (n = pread(fd, to + at, len - at, s->at + at)) > 0) {
        at += n;
    }
    if (fd >= 0) {
        close(fd);
    }
    return at == len;
}

MemoryRegion *n800_onenand_init(const char *image, const char *own, qemu_irq irq)
{
    N800OneNand *s = &onenand;
    bool fresh = true;

    s->irq = irq;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, command_timer, s);
    s->fd = -1;
    s->store = g_malloc(array_size(s));
    s->otp = g_malloc(N800_ONENAND_PPB * N800_ONENAND_RAW);
    memset(s->otp, 0xff, N800_ONENAND_PPB * N800_ONENAND_RAW);
    if (own) {
        off_t len;

        s->fd = open(own, O_RDWR | O_CREAT, 0644);
        len = s->fd < 0 ? -1 : lseek(s->fd, 0, SEEK_END);
        if (len != 0 && (len != s->at + (off_t)array_size(s) || !read_file(s, own, s->store))) {
            error_report("nokian800: %s is not a flash image of this board (%zu bytes)", own, (size_t)s->at + array_size(s));
            exit(1);
        }
        fresh = len == 0;
    }
    if (fresh) {
        if (!image || !read_file(s, image, s->store)) {
            error_report("nokian800: give the flash image with -M nokian800,nand=eka1/n800_2008/nand.img[,flash=FILE] "
                         "(eka1/tools/n800_flash.py)");
            exit(1);
        }
        for (uint32_t b = 0; b < s->blocks; b++) {
            flush(s, b * N800_ONENAND_PPB, N800_ONENAND_PPB);
        }
    }
    memory_region_init(&s->container, NULL, "nokian800.onenand", 0x20000);
    memory_region_init_io(&s->regs, NULL, &onenand_ops, s, "nokian800.onenand-regs", 0x20000);
    memory_region_add_subregion(&s->container, 0, &s->regs);
    memory_region_init_ram(&s->ram, NULL, "nokian800.onenand-ram", 0x18000, &error_fatal);
    s->mem = memory_region_get_ram_ptr(&s->ram);
    memory_region_init_alias(&s->ram_alias, NULL, "nokian800.onenand-data", &s->ram, 0x400, 0x17c00);
    memory_region_add_subregion_overlap(&s->container, 0x400, &s->ram_alias, 1);
    return &s->container;
}

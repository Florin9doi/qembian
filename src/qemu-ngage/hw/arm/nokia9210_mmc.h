/*
 * Nokia 9210 (RAE-3): the memory-card (MMC) host at 0x0500A000 and a card backed by a raw image file
 * (-M nokia9210,mmc=CARD.img; eka1/tools/ngage_card.py builds one: MBR + FAT). The host is the N-Gage UPP's
 * (ngage_mmc.c, docs/research/ngage-mmc-controller.md) at another address, as EpBus.dll drives it [V decompile
 * 0x5005DB7C..0x5005F074]:
 *   +04 go: written 0x40 = init, 2 = abort, 0 = off; bit 0 = start, polled until it reads 0 (<= 120 reads).
 *       Command only: response type | 1 (none 0, R1 4, R3 0x10, R2 0x0C, R1b 0x48). Data: the first block
 *       0x14 / 0x20 (| 1; the command in +1C goes with it), a middle one 0x18 / 0x24, the last 0x1C / 0x28
 *       (CMD12 in +1C goes with it) [V values; 0x20 = read, 0x10 = write: inferred from the N-Gage's log]
 *   +08 block length   +1C command index   +20 W argument / R response words (MSB first; short = 1 word of
 *       bits 39:8; R2 = 4 words, the last one shifted: the driver stores word * 2 + 1 [V 0x5005E4E8], so the host
 *       gives bits 31:1 of the 128 [inferred: the end bit dropped])
 *   +24 data FIFO, moved by the DMA engine (0x05009000; bus address 0x0080A024), any access size
 *   +18 status: bit 3 command busy, bit 2 data busy (never: everything ends at once), bit 8 a response word
 *       waits, bit 6 response timeout, bits 1 / 9 other command errors; data errors 0x20 (block length), 0x80
 *       (data timeout: outside the card), 0x400 (write error) [V bit use 0x5005EDF8]
 * Interrupt sources (the kernel's names): 29 MediaResponse = a response word waits (a level; a short pulse
 * after a timeout), 30 MediaCmdIdle and 28 MediaDataIdle always high (levels the stack enables only while it
 * waits). The card door: 12 MediaLidClosed high with a card, else 11 MediaLidOpen (no card: the drive is not
 * ready and the boot goes on, H-rae3-no-card).
 * The card: CSD v1.x, 512-byte blocks, 1 MB .. 1 GB, byte addresses. Writes change the file. A machine
 * snapshot is refused while a card is attached (its file is outside it).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA9210_MMC_H
#define NOKIA9210_MMC_H

#include "migration/blocker.h"

#define RAE3_MMC_BLK 512

typedef struct {
    int fd;
    uint64_t size;
    uint32_t reg[0x40];             /* what is written, for the registers not modelled below */
    uint32_t go, blklen, cmd, arg, status;
    uint32_t resp[4];
    int nresp, rp;
    uint32_t rca;
    uint8_t buf[RAE3_MMC_BLK * 4];  /* the block being moved through the FIFO */
    uint32_t fpos, flen;
    uint64_t addr;                  /* card byte address of the next block */
    bool reading, writing, stop_after;
    bool pulse;                     /* source 29 raised for a timeout */
    QEMUTimer *pulse_end;
    unsigned nlog;
    Error *blocker;
} Rae3Mmc;

static Rae3Mmc rae3_card = { .fd = -1 };

void rae3_set_source(int n, bool level);

static void rae3_card_irqs(Rae3Mmc *s)
{
    bool rdy = s->rp < s->nresp;

    s->status = (s->status & ~0x100u) | (rdy ? 0x100 : 0);
    rae3_set_source(29, rdy || s->pulse);
}

static void rae3_card_pulse_end(void *opaque)
{
    rae3_card.pulse = false;
    rae3_card_irqs(&rae3_card);
}

static void rae3_card_set_bits(uint32_t w[4], int hi, int lo, uint32_t v)
{
    for (int b = lo; b <= hi; b++, v >>= 1) {
        int word = 3 - b / 32, bit = b % 32;          /* w[0] = bits 127:96 */
        w[word] = (w[word] & ~(1u << bit)) | ((v & 1) << bit);
    }
}

/* CSD v1.x (as ngage_mmc.c): READ_BL_LEN 9, capacity (C_SIZE + 1) * 2^(C_SIZE_MULT + 2) blocks */
static void rae3_card_csd(Rae3Mmc *s, uint32_t w[4])
{
    uint64_t blocks = s->size / RAE3_MMC_BLK;
    int mult = 7;

    while (mult > 0 && (blocks >> (mult + 2)) < 256) {
        mult--;
    }
    uint32_t csize = MIN((blocks >> (mult + 2)) - 1, 4095u);
    memset(w, 0, 16);
    rae3_card_set_bits(w, 127, 126, 1);   /* CSD_STRUCTURE 1.1 */
    rae3_card_set_bits(w, 125, 122, 2);   /* SPEC_VERS 2 */
    rae3_card_set_bits(w, 119, 112, 0x26);
    rae3_card_set_bits(w, 103, 96, 0x2a); /* TRAN_SPEED 20 MHz */
    rae3_card_set_bits(w, 95, 84, 0x0f5); /* CCC */
    rae3_card_set_bits(w, 83, 80, 9);     /* READ_BL_LEN */
    rae3_card_set_bits(w, 79, 79, 1);
    rae3_card_set_bits(w, 73, 62, csize);
    rae3_card_set_bits(w, 61, 50, 0xfff);
    rae3_card_set_bits(w, 49, 47, mult);
    rae3_card_set_bits(w, 46, 42, 31);
    rae3_card_set_bits(w, 28, 26, 2);
    rae3_card_set_bits(w, 25, 22, 9);     /* WRITE_BL_LEN */
    rae3_card_set_bits(w, 0, 0, 1);
}

static void rae3_card_cid(uint32_t w[4])
{
    static const uint8_t cid[16] = { 0x15, 0x00, 0x00, 'Q', 'E', 'M', 'U', 'C', 'R', 0x10, 0x12, 0x34, 0x56,
                                     0x78, 0xa1, 0x01 };
    for (int i = 0; i < 4; i++) {
        w[i] = ldl_be_p(cid + 4 * i);
    }
}

static bool rae3_card_io(int fd, uint8_t *buf, uint32_t n, uint64_t at, bool wr)
{
    while (n) {
        ssize_t r = wr ? pwrite(fd, buf, n, at) : pread(fd, buf, n, at);

        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            return false;
        }
        buf += r;
        at += r;
        n -= r;
    }
    return true;
}

/* arm the FIFO for the block at s->addr (a read fills it from the card) */
static void rae3_card_load(Rae3Mmc *s)
{
    s->fpos = s->flen = 0;
    if (!s->blklen || s->blklen > sizeof(s->buf)) {
        s->status |= 0x20;
        s->reading = s->writing = false;
        return;
    }
    if (s->addr + s->blklen > s->size) {
        s->status |= 0x80;
        s->reading = s->writing = false;
        return;
    }
    s->flen = s->blklen;
    if (s->reading && !rae3_card_io(s->fd, s->buf, s->flen, s->addr, false)) {
        s->status |= 0x80;
        s->reading = false;
        s->flen = 0;
    }
}

/* the FIFO's block is done: written to the card (writes), the next block's address */
static void rae3_card_block_done(Rae3Mmc *s)
{
    if (s->writing && !rae3_card_io(s->fd, s->buf, s->flen, s->addr, true)) {
        s->status |= 0x400;
    }
    s->addr += s->flen;
    s->fpos = s->flen = 0;
    if (s->stop_after) {
        s->reading = s->writing = s->stop_after = false;
    }
}

/* the command in s->cmd: its response words; false = no answer (response timeout) */
static bool rae3_card_command(Rae3Mmc *s, bool r2_shift)
{
    s->rp = s->nresp = 0;
    s->status &= ~0x6c3u;
    if (s->fd < 0) {
        return false;
    }
    switch (s->cmd) {
    case 0:                                         /* GO_IDLE: no response */
        s->rca = 0;
        s->reading = s->writing = s->stop_after = false;
        s->fpos = s->flen = 0;
        return true;
    case 1:                                         /* SEND_OP_COND: OCR, powered up */
        s->resp[0] = 0x80ff8000;
        s->nresp = 1;
        return true;
    case 2: case 10:
        rae3_card_cid(s->resp);
        break;
    case 9:
        rae3_card_csd(s, s->resp);
        break;
    case 3:                                         /* SET_RELATIVE_ADDR (MMC: the host gives it) */
        s->rca = s->arg >> 16;
        s->resp[0] = 0x500;
        s->nresp = 1;
        return true;
    case 17: case 18: case 24: case 25:
        s->addr = s->arg;
        s->reading = s->cmd == 17 || s->cmd == 18;
        s->writing = !s->reading;
        s->stop_after = s->cmd == 17 || s->cmd == 24;
        s->resp[0] = 0x900;
        s->nresp = 1;
        return true;
    case 12:
        s->reading = s->writing = s->stop_after = false;
        s->fpos = s->flen = 0;
        /* fall through */
    default:                                        /* 7 select, 13 status, 16 block length ...: R1 */
        s->resp[0] = 0x900;
        s->nresp = 1;
        return true;
    }
    if (r2_shift) {
        s->resp[3] >>= 1;                           /* bits 31:1 (the driver: word * 2 + 1) */
    }
    s->nresp = 4;
    return true;
}

static void rae3_card_go(Rae3Mmc *s, uint32_t v)
{
    bool ok = true;

    if (s->nlog++ < 2000) {
        qemu_log_mask(LOG_UNIMP, "nokia9210: mmc go %02x cmd %u arg %08x blk %u\n", v, s->cmd, s->arg, s->blklen);
    }
    switch (v & ~1u) {
    case 0x14: case 0x20:                           /* first block: the command goes with it */
        ok = rae3_card_command(s, false);
        break;
    case 0x18: case 0x24:                           /* a middle block */
        s->rp = s->nresp = 0;
        break;
    case 0x1c: case 0x28:                           /* the last: CMD12 goes with it, its R1 after the data */
        s->rp = s->nresp = 0;
        if (s->cmd == 12 && s->fd >= 0) {
            s->resp[0] = 0x900;
            s->nresp = 1;
            s->stop_after = true;
        }
        break;
    default:                                        /* a command alone */
        ok = rae3_card_command(s, (v & 0x0c) == 0x0c);
        if (ok) {
            return;
        }
        break;
    }
    if (!ok) {
        s->status |= 0x40;                          /* no answer: response timeout */
        s->pulse = true;
        timer_mod(s->pulse_end, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100000);
        return;
    }
    if (s->reading || s->writing) {
        rae3_card_load(s);
    }
}

static uint32_t rae3_card_fifo_read(Rae3Mmc *s, unsigned size)
{
    uint32_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        if (s->reading && s->fpos < s->flen) {
            v |= (uint32_t)s->buf[s->fpos++] << (8 * i);
            if (s->fpos >= s->flen) {
                rae3_card_block_done(s);
            }
        }
    }
    return v;
}

static void rae3_card_fifo_write(Rae3Mmc *s, uint32_t v, unsigned size)
{
    for (unsigned i = 0; i < size; i++) {
        if (s->writing && s->fpos < s->flen) {
            s->buf[s->fpos++] = v >> (8 * i);
            if (s->fpos >= s->flen) {
                rae3_card_block_done(s);
            }
        }
    }
}

static uint64_t rae3_mmc_read(void *opaque, hwaddr a, unsigned size)
{
    Rae3Mmc *s = &rae3_card;
    uint32_t v;

    switch (a) {
    case 0x04: v = s->go & ~1u; break;              /* start: done at once */
    case 0x08: v = s->blklen; break;
    case 0x18: v = s->status; break;
    case 0x1c: v = s->cmd; break;
    case 0x20: v = s->rp < s->nresp ? s->resp[s->rp++] : 0; break;
    case 0x24: v = rae3_card_fifo_read(s, size); break;
    default: v = s->reg[(a >> 2) & 0x3f]; break;
    }
    rae3_card_irqs(s);
    if (a != 0x24 && s->nlog++ < 2000) {
        qemu_log_mask(LOG_UNIMP, "nokia9210: mmc R %02x %08x\n", (unsigned)a, v);
    }
    return v;
}

static void rae3_mmc_write(void *opaque, hwaddr a, uint64_t val, unsigned size)
{
    Rae3Mmc *s = &rae3_card;
    uint32_t v = val;

    if (a != 0x24 && s->nlog++ < 2000) {
        qemu_log_mask(LOG_UNIMP, "nokia9210: mmc W %02x %08x\n", (unsigned)a, v);
    }
    switch (a) {
    case 0x04:
        s->go = v;
        if (v == 2) {                               /* abort */
            s->rp = s->nresp = 0;
            s->reading = s->writing = s->stop_after = false;
            s->fpos = s->flen = 0;
        } else if ((v & 1) && v != 0x40) {
            rae3_card_go(s, v);
        }
        break;
    case 0x08: s->blklen = v; break;
    case 0x1c: s->cmd = v & 0x3f; break;
    case 0x20: s->arg = v; break;
    case 0x24: rae3_card_fifo_write(s, v, size); break;
    default: s->reg[(a >> 2) & 0x3f] = v; break;
    }
    rae3_card_irqs(s);
}

static const MemoryRegionOps rae3_mmc_ops = {
    .read = rae3_mmc_read,
    .write = rae3_mmc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },   /* the FIFO: the DMA's unit size */
};

/*
 * The card door (a monitored cover): 11 MediaLidOpen / 12 MediaLidClosed, levels: closed when there is a card (mmc=),
 * else open. (Closed from power-on the boot used to stop: that was the board's timer, H-rae3-timer-reload.)
 */
static void rae3_card_door(bool open)
{
    rae3_set_source(11, open);
    rae3_set_source(12, !open);
}

/* attach the card image (NULL: no card); the door lines; the idle levels */
static void rae3_card_init(const char *card)
{
    Rae3Mmc *s = &rae3_card;

    s->pulse_end = timer_new_ns(QEMU_CLOCK_VIRTUAL, rae3_card_pulse_end, NULL);
    if (card && *card) {
        int fd = open(card, O_RDWR);
        off_t size = fd < 0 ? -1 : lseek(fd, 0, SEEK_END);

        if (fd < 0 || size < 0) {
            error_report("nokia9210: memory card %s: %s", card, strerror(errno));
            exit(1);
        }
        if (size % RAE3_MMC_BLK || size < 1 * MiB || size > 1 * GiB) {
            error_report("nokia9210: memory card %s: %lld bytes; a card image is a whole number of 512-byte "
                         "blocks, 1 MB .. 1 GB", card, (long long)size);
            exit(1);
        }
        s->fd = fd;
        s->size = size;
        info_report("nokia9210: memory card %s, %" PRIu64 " MB", card, s->size >> 20);
        error_setg(&s->blocker, "nokia9210: the memory card image is outside machine snapshots");
        migrate_add_blocker(&s->blocker, &error_fatal);
    }
    rae3_set_source(28, true);
    rae3_set_source(30, true);
    rae3_card_door(s->fd < 0);                      /* closed on a card (mmc=), else open */
    rae3_card_irqs(s);
}

#endif

/*
 * The Nokia N91's hard disk as its driver sees it (nokia6630_hdd.c; tests/nokian91_hdd_test.c): an ATA task file behind
 * SDIO commands, on the phone's second MMC controller. From EPBUSM.DLL / EPBUSMV.DLL (RM-43 V 3.10.023) [V code]:
 *
 * - CMD5, CMD3, CMD7 find the device, CMD52 reads and writes one register, CMD53 moves sectors.
 * - Function 0: 2 = functions enabled, 3 = functions ready, 5 bit 1 = the drive's interrupt request.
 * - Function 1: 0 = data, 1 feature, 2 sector count, 3-5 LBA, 6 device / LBA 27:24, 7 command / status, 0x0E control.
 * - ATA commands: 20 read sectors, 30 write sectors, EC identify (words 60-61 = the sectors), E0 standby, C2 the maker's
 *   own: feature 21 = the temperature in degrees in the sector count register, 20 and 2C = usage counters.
 *
 * The phone polls the interrupt request before and after each transfer and, unlike a PC, also before a write's data, so
 * it is raised at every step here [inferred for the write]. A transfer's length is the host controller's business: CMD53's
 * block count is not looked at (the phone gives 0 for identify's one sector).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA6630_HDD_H
#define NOKIA6630_HDD_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define HDD_SECTOR 512
#define HDD_RCA    1
#define HDD_TEMPERATURE 25              /* degrees Celsius; above 70 the phone stops the drive [V code] */

#define ATA_ERR  0x01
#define ATA_DRQ  0x08
#define ATA_DSC  0x10
#define ATA_DF   0x20
#define ATA_DRDY 0x40

typedef struct {
    uint32_t sectors;
    bool (*read)(void *opaque, uint32_t lba, uint8_t *buf);     /* false = medium error */
    bool (*write)(void *opaque, uint32_t lba, const uint8_t *buf);
    void *opaque;

    uint8_t fn0[0x112];
    uint8_t feature, count, lba[3], dev, control, status, error;
    bool intrq;
    enum { HDD_IDLE, HDD_READ, HDD_WRITE } dir;
    uint32_t next, left;                /* sector and sectors to go, the one in buf included */
    unsigned pos;
    uint8_t buf[HDD_SECTOR];
} Hdd;

static inline void hdd_reset(Hdd *h)
{
    memset(h->fn0, 0, sizeof(h->fn0));
    h->feature = h->count = h->dev = h->control = h->error = 0;
    memset(h->lba, 0, sizeof(h->lba));
    h->status = ATA_DRDY | ATA_DSC;
    h->intrq = false;
    h->dir = HDD_IDLE;
    h->left = h->pos = 0;
}

static inline void hdd_end(Hdd *h, uint8_t error)
{
    h->dir = HDD_IDLE;
    h->error = error;
    h->status = ATA_DRDY | ATA_DSC | (error ? ATA_ERR : 0);
    h->intrq = true;
}

static inline void hdd_word(uint8_t *id, int word, uint16_t v)
{
    id[2 * word] = v;
    id[2 * word + 1] = v >> 8;
}

static inline void hdd_text(uint8_t *id, int word, int words, const char *s)
{
    for (int i = 0; i < 2 * words; i++) {
        id[2 * word + (i ^ 1)] = *s ? *s++ : ' ';
    }
}

static inline void hdd_identify(const Hdd *h, uint8_t *id)
{
    memset(id, 0, HDD_SECTOR);
    hdd_word(id, 0, 0x0040);            /* fixed drive */
    hdd_word(id, 1, 16383);
    hdd_word(id, 3, 16);
    hdd_word(id, 6, 63);
    hdd_text(id, 10, 10, "QEMBIAN0000001");
    hdd_text(id, 23, 4, "1.0");
    hdd_text(id, 27, 20, "QEMBIAN HDD");
    hdd_word(id, 49, 0x0200);           /* LBA */
    hdd_word(id, 60, h->sectors);
    hdd_word(id, 61, h->sectors >> 16);
    /* word 117 stays 0: 0x200 there means 1024-byte sectors to MEDHDD.PDD [V code] */
}

static inline void hdd_load(Hdd *h)     /* the next sector of a read */
{
    h->pos = 0;
    if (h->next >= h->sectors || !h->read(h->opaque, h->next, h->buf)) {
        hdd_end(h, h->next >= h->sectors ? 0x10 : 0x40);
    }
}

static inline void hdd_command(Hdd *h, uint8_t cmd)
{
    uint32_t lba = h->lba[0] | h->lba[1] << 8 | h->lba[2] << 16 | (uint32_t)(h->dev & 15) << 24;

    h->error = 0;
    h->left = h->count ? h->count : 256;
    h->next = lba;
    h->pos = 0;
    switch (cmd) {
    case 0x20:
    case 0x30:
        if (lba >= h->sectors || h->left > h->sectors - lba) {
            hdd_end(h, 0x10);           /* no such sector */
            return;
        }
        h->dir = cmd == 0x20 ? HDD_READ : HDD_WRITE;
        h->status = ATA_DRDY | ATA_DSC | ATA_DRQ;
        h->intrq = true;
        if (cmd == 0x20) {
            hdd_load(h);
        }
        return;
    case 0xec:
        hdd_identify(h, h->buf);
        h->left = 1;
        h->dir = HDD_READ;
        h->status = ATA_DRDY | ATA_DSC | ATA_DRQ;
        h->intrq = true;
        return;
    case 0xc2:                          /* the counters are zero: a new drive */
        memset(h->lba, 0, sizeof(h->lba));
        h->count = h->feature == 0x21 ? HDD_TEMPERATURE : 0;
        hdd_end(h, 0);
        return;
    case 0xe0: case 0xe1: case 0xe2: case 0xe3: case 0xe6: case 0xe7: case 0xef:   /* power, cache, features */
        hdd_end(h, 0);
        return;
    default:
        hdd_end(h, 0x04);               /* aborted */
    }
}

static inline uint8_t hdd_reg_read(Hdd *h, int fn, uint32_t reg)
{
    if (fn == 0) {
        switch (reg) {
        case 3: return h->fn0[2];       /* ready at once */
        case 5: return h->intrq ? 2 : 0;
        }
        return reg < sizeof(h->fn0) ? h->fn0[reg] : 0;
    }
    switch (reg) {
    case 1: return h->error;
    case 2: return h->count;
    case 3: case 4: case 5: return h->lba[reg - 3];
    case 6: return h->dev;
    case 7:
        h->intrq = false;
        return h->status;
    case 14: return h->status;
    }
    return 0;
}

static inline void hdd_reg_write(Hdd *h, int fn, uint32_t reg, uint8_t v)
{
    if (fn == 0) {
        if (reg == 6) {                 /* bit 3 = reset, 2:0 = stop the function's transfer */
            if (v & 8) {
                hdd_reset(h);
            } else if (h->dir != HDD_IDLE) {
                hdd_end(h, 0x04);
            }
        } else if (reg < sizeof(h->fn0)) {
            h->fn0[reg] = v;
        }
        return;
    }
    switch (reg) {
    case 1: h->feature = v; break;
    case 2: h->count = v; break;
    case 3: case 4: case 5: h->lba[reg - 3] = v; break;
    case 6: h->dev = v; break;
    case 7: hdd_command(h, v); break;
    case 14:
        if (v & 4) {                    /* SRST */
            uint8_t enabled = h->fn0[2];

            hdd_reset(h);
            h->fn0[2] = enabled;
        }
        h->control = v;
        break;
    }
}

static inline uint8_t hdd_data_read(Hdd *h)
{
    uint8_t b;

    if (h->dir != HDD_READ) {
        return 0xff;
    }
    b = h->buf[h->pos++];
    if (h->pos == HDD_SECTOR) {
        h->next++;
        if (!--h->left) {
            hdd_end(h, 0);
        } else {
            hdd_load(h);
        }
    }
    return b;
}

static inline void hdd_data_write(Hdd *h, uint8_t b)
{
    if (h->dir != HDD_WRITE) {
        return;
    }
    h->buf[h->pos++] = b;
    if (h->pos == HDD_SECTOR) {
        h->pos = 0;
        if (!h->write(h->opaque, h->next, h->buf)) {
            hdd_end(h, 0x40);
        } else {
            h->next++;
            if (!--h->left) {
                hdd_end(h, 0);
            }
        }
    }
}

/* a command on the bus: the 32-bit response in *resp, false = no answer (the phone's timeout) */
static inline bool hdd_bus_command(Hdd *h, uint8_t cmd, uint32_t arg, uint32_t *resp)
{
    int fn = arg >> 28 & 7;
    uint32_t reg = arg >> 9 & 0x1ffff;

    switch (cmd) {
    case 0:
        hdd_reset(h);
        *resp = 0;
        return true;
    case 5:                             /* ready, one function, every voltage */
        *resp = 0x90ffff80;
        return true;
    case 3:
        *resp = HDD_RCA << 16;
        return true;
    case 7:
        *resp = 0x1e00;
        return true;
    case 52:
        if (arg >> 31) {
            hdd_reg_write(h, fn, reg, arg);
            *resp = 0x1000 | (arg & 0xff);
        } else {
            *resp = 0x1000 | hdd_reg_read(h, fn, reg);
        }
        return true;
    case 53:
        *resp = 0x2000;
        return true;
    }
    return false;                       /* not a memory card */
}

#endif

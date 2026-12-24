/*
 * The Nokia E61i's Wi-Fi: McBSP2 (0xFFFB1000) in SPI mode, as MCBSPSPI.DLL drives it, with the Conexant CX3110x chip
 * behind it, as wlanpddumac.pdd drives that. WlanServer opens the driver while the phone starts and waits for the chip
 * without a limit, and the connection monitor and the start-up wait for WlanServer. docs/devices/nokia-e61i-rm227.
 *
 * McBSP: 16-bit registers DRR2 DRR1 DXR2 DXR1 SPCR2 SPCR1 at 00..0A. A write to DXR1 with XRST (SPCR2 bit 0) on
 * shifts one word out and one in, at once; what is written before XRST goes on is not sent [V: the driver loads a 0
 * first and then lets the DMA send the whole message]. XRDY SPCR2 bit 1, "still shifting" bit 2 never; RRDY SPCR1
 * bit 1. DMA requests 16 (send) and 17 (receive), interrupts 4 and 5 of level 1 [V kaomap binds]. Received words wait
 * in a queue: the dummy words of a read are sent by a DMA channel of their own.
 *
 * Chip: a message is an address word (register << 8, bit 15 = read) and data words, low half first; a read's data comes
 * in the next exchange (RRST on). Registers: 00 interrupts to the chip (1 wake up, 2 sleep), 08 interrupts to the
 * phone (1 ready, 2 frame taken, 4 a frame to fetch), 0C their enable, 10 acknowledge, 14 the length of the frame to
 * fetch, 26 device control (0xA000 starts the uploaded firmware), 28 data, 2C data write control, 2E its length, 30 its
 * address. An upload may be cut into pieces, only the first of which has the address word. The interrupt line is
 * GPIO 61 (module 4, line 13) [V all from the driver].
 *
 * H-rm227-wlan: the uploaded firmware is not run; see rm1_wlan_frame.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev.h"
#include "system/reset.h"
#include "hw/arm/omap.h"
#include "nokia6630_soc.h"

#define WLAN_REPLY_NS 200000

typedef struct {
    MemoryRegion mr;
    qemu_irq rxirq, txirq, rxdrq, txdrq;
    uint16_t r[0x20];
    uint16_t q[4096];                   /* words received and not read */
    unsigned qr, qn;
    /* the chip */
    bool start;                         /* the next word sent is an address */
    unsigned reg, pos;                  /* the register addressed and the bytes since */
    bool rd;
    uint8_t reg8[0x40];
    uint32_t want, got;                 /* the running data write */
    uint8_t in[4096];                   /* the frame being written, once the firmware "runs" */
    uint8_t out[4096];                  /* the frame to fetch */
    unsigned out_len;
    bool running;
    uint32_t raise;                     /* interrupt bits for the timer to set */
    QEMUTimer *t;
} Wlan;

static uint32_t reg32(Wlan *s, unsigned a)
{
    return ldl_le_p(s->reg8 + a);
}

static void chip_irq(Wlan *s)
{
    rm1_gpio_set_input(3, 13, (reg32(s, 0x08) & reg32(s, 0x0c)) != 0);
}

static void chip_raise(Wlan *s, uint32_t bits)
{
    s->raise |= bits;
    timer_mod(s->t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + WLAN_REPLY_NS);
}

static void chip_timer(void *opaque)
{
    Wlan *s = opaque;

    stl_le_p(s->reg8 + 0x08, reg32(s, 0x08) | s->raise);
    s->raise = 0;
    chip_irq(s);
}

static void rm1_wlan_frame(Wlan *s, unsigned len)
{
    GString *g = g_string_new(NULL);

    for (unsigned i = 0; i < MIN(len, 512); i++) {
        g_string_append_printf(g, " %02x", s->in[i]);
    }
    qemu_log_mask(LOG_UNIMP, "nokia6630-wlan: frame %u:%s\n", len, g->str);
    g_string_free(g, true);
}

/* a register was written whole (2 or 4 bytes; called for each word) */
static void chip_reg_done(Wlan *s, unsigned reg, unsigned bytes)
{
    uint32_t v = bytes >= 4 ? reg32(s, reg) : lduw_le_p(s->reg8 + reg);

    switch (reg) {
    case 0x00:
        if (s->running && (v & 1) && bytes == 2) {
            chip_raise(s, 1);
        }
        break;
    case 0x0c:
        if (bytes == 4) {
            chip_irq(s);
        }
        break;
    case 0x10:
        stl_le_p(s->reg8 + 0x08, reg32(s, 0x08) & ~v);
        chip_irq(s);
        break;
    case 0x26:
        if (v == 0xa000) {
            s->running = true;
            chip_raise(s, 1);
        } else {
            s->running = false;
        }
        break;
    case 0x2c:                          /* control, length and address in one message */
        if (bytes == 4) {
            s->want = lduw_le_p(s->reg8 + 0x2e);
            s->got = 0;
        }
        break;
    case 0x2e:
        s->want = v;
        s->got = 0;
        break;
    }
    if (reg != 0x28) {
        qemu_log_mask(LOG_UNIMP, "nokia6630-wlan: reg %02x = %x (%u)\n", reg, v, bytes);
    }
}

static void chip_word_out(Wlan *s, uint16_t w)
{
    if (s->start) {
        s->start = false;
        if (s->want && s->got && s->got < s->want) {
            s->reg = 0x28;              /* the next piece of an upload: data from the first word on */
            s->rd = false;
        } else {
            s->reg = (w >> 8) & 0x3f;
            s->rd = w & 0x8000;
            s->pos = 0;
            return;
        }
    }
    if (s->rd) {
        return;
    }
    if (s->reg == 0x28) {
        if (s->got + 2 <= sizeof(s->in)) {
            stw_le_p(s->in + s->got, w);
        }
        s->got += 2;
        if (s->got >= s->want) {
            unsigned len = s->want;

            s->want = s->got = 0;
            qemu_log_mask(LOG_UNIMP, "nokia6630-wlan: %u bytes written to %x\n", len, reg32(s, 0x30));
            if (s->running) {
                rm1_wlan_frame(s, MIN(len, sizeof(s->in)));
                chip_raise(s, 2);
            }
        }
        return;
    }
    if (s->reg + s->pos + 2 <= sizeof(s->reg8)) {
        stw_le_p(s->reg8 + s->reg + s->pos, w);
    }
    s->pos += 2;
    chip_reg_done(s, s->reg, s->pos);
}

static uint16_t chip_word_in(Wlan *s)
{
    uint16_t v = 0;

    if (s->reg == 0x28) {
        v = s->pos + 2 <= sizeof(s->out) ? lduw_le_p(s->out + s->pos) : 0;
    } else if (s->reg + s->pos + 2 <= sizeof(s->reg8)) {
        v = lduw_le_p(s->reg8 + s->reg + s->pos);
    }
    if (s->pos < 4) {
        qemu_log_mask(LOG_UNIMP, "nokia6630-wlan: read %02x+%u -> %04x\n", s->reg, s->pos, v);
    }
    s->pos += 2;
    return v;
}

#define SPCR2 (s->r[4])
#define SPCR1 (s->r[5])

static void mcbsp_update(Wlan *s)
{
    bool xrdy = SPCR2 & 1, rrdy = (SPCR1 & 1) && s->qn;

    SPCR2 = (SPCR2 & ~6) | xrdy << 1;
    SPCR1 = (SPCR1 & ~6) | rrdy << 1;
    qemu_set_irq(s->txdrq, xrdy);
    qemu_set_irq(s->rxdrq, rrdy);
    qemu_set_irq(s->txirq, xrdy && !(SPCR2 & 0x30));
    qemu_set_irq(s->rxirq, rrdy && !(SPCR1 & 0x30));
}

static uint64_t mcbsp_read(void *opaque, hwaddr addr, unsigned size)
{
    Wlan *s = opaque;
    uint16_t v = s->r[(addr >> 1) & 31];

    if ((addr & 0x3e) == 0x02) {
        v = 0;
        if (s->qn) {
            v = s->q[s->qr];
            s->qr = (s->qr + 1) % ARRAY_SIZE(s->q);
            s->qn--;
        }
        mcbsp_update(s);
    }
    return v;
}

static void mcbsp_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Wlan *s = opaque;
    unsigned i = (addr >> 1) & 31;
    uint16_t before = s->r[i];

    s->r[i] = val;
    switch (addr & 0x3e) {
    case 0x06:                          /* DXR1 */
        if (!(SPCR2 & 1)) {
            return;
        }
        qemu_set_irq(s->txirq, 0);      /* an edge for each word, whichever way the line is sensed */
        if (SPCR1 & 1) {
            if (s->qn < ARRAY_SIZE(s->q)) {
                s->q[(s->qr + s->qn++) % ARRAY_SIZE(s->q)] = chip_word_in(s);
            }
            qemu_set_irq(s->rxirq, 0);
        } else {
            chip_word_out(s, val);
        }
        break;
    case 0x08:                          /* SPCR2 */
        s->r[i] = (val & ~6) | (before & 6);
        if (!(before & 1) && (val & 1)) {
            s->start = true;
            s->qn = 0;
        }
        break;
    case 0x0a:                          /* SPCR1 */
        s->r[i] = (val & ~6) | (before & 6);
        break;
    default:
        return;
    }
    mcbsp_update(s);
}

static const MemoryRegionOps mcbsp_ops = {
    .read = mcbsp_read,
    .write = mcbsp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

static void wlan_reset(void *opaque)
{
    Wlan *s = opaque;

    memset(s->r, 0, sizeof(s->r));
    memset(s->reg8, 0, sizeof(s->reg8));
    s->qr = s->qn = 0;
    s->want = s->got = s->raise = 0;
    s->running = s->start = s->rd = false;
    timer_del(s->t);
    mcbsp_update(s);
}

void rm1_wlan_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu)
{
    Wlan *s = g_new0(Wlan, 1);

    s->txirq = qdev_get_gpio_in(mpu->ih[0], 4);
    s->rxirq = qdev_get_gpio_in(mpu->ih[0], 5);
    s->txdrq = mpu->drq[16];
    s->rxdrq = mpu->drq[17];
    s->t = timer_new_ns(QEMU_CLOCK_VIRTUAL, chip_timer, s);
    memory_region_init_io(&s->mr, NULL, &mcbsp_ops, s, "omap1710.mcbsp2-spi", 0x40);
    memory_region_add_subregion_overlap(sys, 0xfffb1000, &s->mr, 11);
    qemu_register_reset(wlan_reset, s);
}

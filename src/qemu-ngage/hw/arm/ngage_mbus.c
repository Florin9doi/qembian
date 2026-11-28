/*
 * N-Gage (EKA1) boards, nos=real (6600): the UPP's MBUS UART, as the NOS's MBUS driver (0x52989xxx) uses it.
 * H-nos-mbus-uart in docs/hacks.md. Nothing else is on the bus: each byte the phone sends comes back as its echo
 * (one wire) and nothing else arrives. The driver needs the echo: its receive path re-arms the idle detector, whose
 * handler ends the "sending" state 7 (0x800C008C); without it the MBUS sleep voter vetoed for ever.
 *
 *   0x0C15021C  enables, set/clear commands: 0x800 set / 0x008 clear TX done, 0x1000 set / 0x010 clear RX
 *               (0x8000 = the bit-rate strobe, H-nos-mbus); reads the enables [V: 0x52989a2c/a68/a8c test
 *               status & these bits; 0x5298975c, 0x52989798, 0x5298978c, 0x52989820 write them]
 *   0x0C15021E  status, write 1 to clear: 0x01/0x02/0x04 errors, 0x10 TX done, 0x20 RX byte [V: the driver acks with
 *               |= 7]; bit 6 = the bus line (1 = free): with the UART on (0x0C150220 bits 1-2) the line is free when
 *               nothing is being sent, with it off it follows bit 7 as written (the self-test loop, H-nos-selftest)
 *               [V: the transmit 0x52989720 starts only when bit 6 is set; I the rest]
 *   0x0C150220  control (bits 1-2 = UART on [I], set by the init 0x52989698)
 *   0x0C150222 / 0x0C150238  data (which one by the chip version, 0x8001A7B4): a write sends a byte; TX done
 *               follows one byte time later [I: 9600 baud]
 * CTSI status 1 bit 5 is the bus idle detector (ngage_keys.c): the NOS starts a frame from it.
 * The MBUS UART interrupt is CTSI FIQ-group status 0x0C1500B8 bit 0x1 [V: slot 2 of the NOS's FIQ table, handler
 * 0x529892fc]: a level of (status & enables).
 *
 * Before this the line read "busy" for ever in UART mode, the first MBUS frame (0x800C00FC = 1) never went out and
 * the MBUS sleep voter (0x5289e54c) kept the CPU at 100% on the home screen.
 *
 * GPL v2 or later.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "system/memory.h"
#include "system/reset.h"
#include "ngage_sim.h"
#include "ngage_mbus.h"
#include "ngage_keys.h"

#define MBUS_BASE     0x0c150220
#define MBUS_BYTE_NS  (10 * NANOSECONDS_PER_SECOND / 9600)
#define MBUS_IRQ_BIT  0x0001                /* 0x0C1500B8 */

enum { ST_ERR = 0x07, ST_TXDONE = 0x10, ST_RX = 0x20, ST_LINE = 0x40, ST_DRIVE = 0x80 };
enum { IE_TX = 0x800, IE_RX = 0x1000 };

static struct {
    bool on;
    MemoryRegion mr;
    uint16_t st, ie, other, drive, ctl, regs[16];
    bool tx_busy;
    uint8_t tx_byte, rx_byte;
    unsigned sent;
    QEMUTimer *t;
} mb;

static void mbus_irq(void)
{
    ngage_fiq_level(0, MBUS_IRQ_BIT, ((mb.st & (ST_ERR | ST_RX)) && (mb.ie & IE_RX)) ||
                                     ((mb.st & ST_TXDONE) && (mb.ie & IE_TX)));
}

static void mbus_tx_done(void *opaque)
{
    mb.tx_busy = false;
    mb.st |= ST_TXDONE | ST_RX;             /* the single wire: every byte sent is received back */
    mb.rx_byte = mb.tx_byte;
    mbus_irq();
    ngage_ctsi_raise(0);                    /* the idle detector (CTSI status 1 bit 5) follows */
}

bool ngage_mbus_on(void)
{
    return mb.on;
}

bool ngage_mbus_idle(void)
{
    return mb.on && (mb.ctl & 6) && !mb.tx_busy;
}

uint16_t ngage_mbus_status(void)
{
    bool line = (mb.ctl & 6) ? !mb.tx_busy : (mb.drive & ST_DRIVE) != 0;

    return mb.st | (line ? ST_LINE : 0) | mb.drive;
}

void ngage_mbus_status_write(uint16_t v)
{
    mb.st &= ~(v & (ST_ERR | ST_TXDONE | ST_RX));
    mb.drive = v & ST_DRIVE;
    mbus_irq();
}

uint16_t ngage_mbus_enables(void)
{
    return mb.ie | mb.other;
}

void ngage_mbus_enables_write(uint16_t v)
{
    mb.ie |= v & (IE_TX | IE_RX);
    mb.ie &= ~((v & 0x0008 ? IE_TX : 0) | (v & 0x0010 ? IE_RX : 0));
    mb.other = v & ~(IE_TX | IE_RX | 0x0018 | 0x8000);
    mbus_irq();
}

static uint64_t mbus_read(void *opaque, hwaddr a, unsigned size)
{
    if (a == 0x02 || a == 0x18) {
        mb.st &= ~ST_RX;
        mbus_irq();
        return mb.rx_byte;
    }
    return a == 0 ? mb.ctl : mb.regs[(a >> 1) & 15];
}

static void mbus_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    mb.regs[(a >> 1) & 15] = v;
    if (a == 0) {
        mb.ctl = v;
        ngage_ctsi_raise(0);
    } else if ((a == 0x02 || a == 0x18) && (mb.ctl & 6)) {
        if (mb.sent++ == 0) {
            qemu_log_mask(LOG_UNIMP, "ngage-mbus: first byte sent (%02x, H-nos-mbus-uart)\n", (unsigned)v & 0xff);
        }
        mb.st &= ~ST_TXDONE;
        mb.tx_byte = v;
        mb.tx_busy = true;
        timer_mod(mb.t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + MBUS_BYTE_NS);
        mbus_irq();
        ngage_ctsi_raise(0);
    }
}

static const MemoryRegionOps mbus_ops = {
    .read = mbus_read, .write = mbus_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

static void mbus_reset(void *opaque)
{
    timer_del(mb.t);
    mb.st = mb.ie = mb.other = mb.drive = mb.ctl = 0;
    mb.tx_busy = false;
    memset(mb.regs, 0, sizeof(mb.regs));
    mbus_irq();
}

void ngage_mbus_init(MemoryRegion *sys)
{
    mb.on = true;
    mb.t = timer_new_ns(QEMU_CLOCK_VIRTUAL, mbus_tx_done, NULL);
    memory_region_init_io(&mb.mr, NULL, &mbus_ops, NULL, "ngage.mbus", 0x20);
    memory_region_add_subregion_overlap(sys, MBUS_BASE, &mb.mr, 1);
    qemu_register_reset(mbus_reset, NULL);
}

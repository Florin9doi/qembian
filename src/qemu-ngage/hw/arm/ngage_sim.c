/*
 * N-Gage (EKA1) boards, nos=real (6600): the UPP's SIM UART at 0x0C150800 with the scripted GSM card
 * (semc_simcard.c, the copy shared with ../k750i) behind it. H-nos-sim in docs/hacks.md.
 *
 * Modelled from the NOS's drivers (docs/research/6600-nos-sim-interface.md, 6600-nos-sim-card-side.md):
 *   +00 STATUS  latched events, write 1 to clear: 0x04 TX FIFO emptied (refill), 0x08 TX done (FIFO emptied while
 *               CTL 0x800), 0x10 RX count > THR. Events only, never a persisting level: the ISR 0x52a08edc
 *               clears and re-reads until the FIQ-group bit drops [V].
 *   +06 LINE    reads the last write without the busy bits 0x3B (the NOS spins on them before/after a transmit) [V]
 *   +08 THR     RX threshold (count - 1); a write with more bytes already queued latches 0x10 [V use, I rule]
 *   +0C DATA    write = TX byte; read = RX byte, advances +10 [V: the NOS never writes +10]; on an empty FIFO it
 *               waits for the card's next byte [I]
 *   +0E / +10   RX write / read index (equal = empty) [V]
 *   +12 / +14   CTL set / clear; 0x800 = "TX done" mode; 0x002 set = UART reset [I]
 * The UART interrupt is CTSI FIQ-group status 0x0C1500B8 bit 0x4 = STATUS != 0 (a level) [V].
 * The card is powered by UEM (CBus 1) register 0x08: a write setting bit 0x08 (cold) or 0x20 (warm) with 0x80 and
 * 0x04 clear starts it (ATR); bit 0x08 going to 0 turns it off (after a good ATR the NOS writes 0x08: supply kept)
 * [V writes seen, I meanings]. Bytes move one per character
 * time each way; the card's bytes wait while the phone transmits (no echo) [I]. NGAGE_SIM_DEBUG=1 logs every byte.
 *
 * GPL v2 or later.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/notify.h"
#include "system/system.h"
#include "system/reset.h"
#include "system/memory.h"
#include "semc_simcard.h"
#include "ngage_sim.h"

#define SIM_BASE     0x0c150800
#define SIM_FIFO     64
#define SIM_CHAR_NS  (200 * 1000)           /* one byte; the card's 12 ETU are ~1.4 ms, any small delay works [I] */
#define SIM_IRQ_BIT  0x0004                 /* 0x0C1500B8 */

enum { ST_RXERR = 0x23, ST_TXREFILL = 0x04, ST_TXDONE = 0x08, ST_RX = 0x10 };
enum { CTL_RESET = 0x002, CTL_TXDONE = 0x800 };

static struct {
    MemoryRegion mr;
    uint16_t status, ctl, line, thr, r802, r80a;
    uint8_t rx[SIM_FIFO], rx_wr, rx_rd;
    uint8_t tx[SIM_FIFO];
    int tx_n;
    bool tx_pending;                        /* bytes written since the last TX done */
    bool card_on;
    GByteArray *from_card;                  /* the card's bytes not yet on the line */
    QEMUTimer *tx_t, *rx_t;
    Notifier exit;
} sim;

static int rx_count(void)
{
    return (uint8_t)(sim.rx_wr - sim.rx_rd) & (SIM_FIFO - 1);
}

static void sim_irq(void)
{
    ngage_fiq_level(0, SIM_IRQ_BIT, sim.status != 0);
}

static void rx_check(void)
{
    if (rx_count() > sim.thr) {
        sim.status |= ST_RX;
        sim_irq();
    }
}

static void rx_kick(void)
{
    if (sim.from_card->len && !sim.tx_pending && !timer_pending(sim.rx_t)) {
        timer_mod(sim.rx_t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SIM_CHAR_NS);
    }
}

/* the card model sends bytes toward the phone */
static void sim_from_card(const uint8_t *b, int n)
{
    g_byte_array_append(sim.from_card, b, n);
    rx_kick();
}

static void sim_rx_tick(void *opaque)
{
    if (!sim.from_card->len || sim.tx_pending) {
        if (sim.from_card->len) {
            qemu_log_mask(LOG_UNIMP, "ngage-sim: %u card byte(s) held: phone transmitting\n", sim.from_card->len);
        }
        return;
    }
    if (getenv("NGAGE_SIM_DEBUG")) {
        qemu_log_mask(LOG_UNIMP, "ngage-sim: rx %02x (count %d, thr %d, status %02x)\n", sim.from_card->data[0],
                      rx_count() + 1, sim.thr, sim.status);
    }
    if (rx_count() == SIM_FIFO - 1) {
        qemu_log_mask(LOG_GUEST_ERROR, "ngage-sim: RX FIFO full, card byte %02x dropped\n", sim.from_card->data[0]);
    } else {
        sim.rx[sim.rx_wr] = sim.from_card->data[0];
        sim.rx_wr = (sim.rx_wr + 1) & (SIM_FIFO - 1);
        rx_check();
    }
    g_byte_array_remove_index(sim.from_card, 0);
    rx_kick();
}

static void sim_tx_tick(void *opaque)
{
    if (sim.tx_n) {
        uint8_t b = sim.tx[0];

        memmove(sim.tx, sim.tx + 1, --sim.tx_n);
        if (sim.card_on) {
            simcard_rx(b);
        }
    }
    if (sim.tx_n) {
        timer_mod(sim.tx_t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SIM_CHAR_NS);
        return;
    }
    if (sim.ctl & CTL_TXDONE) {
        sim.status |= ST_TXDONE;
        sim.tx_pending = false;
        rx_kick();
    } else {
        sim.status |= ST_TXREFILL;
    }
    sim_irq();
}

static void sim_flush(void)
{
    sim.rx_wr = sim.rx_rd = 0;
    sim.tx_n = 0;
    sim.tx_pending = false;
    sim.status = 0;
    g_byte_array_set_size(sim.from_card, 0);
    timer_del(sim.tx_t);
    timer_del(sim.rx_t);
    sim_irq();
}

static uint64_t sim_read(void *opaque, hwaddr a, unsigned size)
{
    switch (a) {
    case 0x00: return sim.status;
    case 0x02: return sim.r802;
    case 0x06: return sim.line & ~0x3b;
    case 0x08: return sim.thr;
    case 0x0a: return sim.r80a;
    case 0x0c: {
        uint8_t b = 0xff;

        if (rx_count()) {
            b = sim.rx[sim.rx_rd];
            sim.rx_rd = (sim.rx_rd + 1) & (SIM_FIFO - 1);
        } else if (sim.from_card->len && !sim.tx_pending) {
            /*
             * An empty FIFO read waits for the next character [I: wait states]: for replies checked for a procedure
             * byte the NOS reads 2 bytes first, then batches of 16 with the threshold left at 1 (0x52900688,
             * 0x52a08f10), so it reads up to 14 bytes that have not arrived yet. Read as 0xFF, a 176-byte record
             * ended after 43 real bytes and the rest ran into the next command.
             */
            b = sim.from_card->data[0];
            g_byte_array_remove_index(sim.from_card, 0);
        }
        return b;
    }
    case 0x0e: return sim.rx_wr;
    case 0x10: return sim.rx_rd;
    case 0x12: case 0x14: return sim.ctl;
    }
    return 0;
}

static void sim_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    switch (a) {
    case 0x00:
        sim.status &= ~v;
        sim_irq();
        break;
    case 0x02: sim.r802 = v; break;
    case 0x06: sim.line = v; break;
    case 0x08:
        sim.thr = v;
        rx_check();
        break;
    case 0x0a: sim.r80a = v; break;
    case 0x0c:
        if (getenv("NGAGE_SIM_DEBUG")) {
            qemu_log_mask(LOG_UNIMP, "ngage-sim: tx %02x (card %s)\n", (unsigned)v & 0xff, sim.card_on ? "on" : "off");
        }
        if (!sim.card_on) {
            break;                          /* the UART init's 0x7C (reset value) with no card powered */
        }
        if (sim.tx_n < SIM_FIFO) {
            sim.tx[sim.tx_n++] = v;
        }
        sim.tx_pending = true;
        if (!timer_pending(sim.tx_t)) {
            timer_mod(sim.tx_t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SIM_CHAR_NS);
        }
        break;
    case 0x12:
        sim.ctl |= v;
        if (v & CTL_RESET) {
            sim_flush();
        }
        if ((v & CTL_TXDONE) && sim.tx_pending && !sim.tx_n && !timer_pending(sim.tx_t)) {
            sim.status |= ST_TXDONE;        /* 0x52a09104 sets the mode after the last refill went out */
            sim.tx_pending = false;
            sim_irq();
            rx_kick();
        }
        break;
    case 0x14: sim.ctl &= ~v; break;
    }
}

static const MemoryRegionOps sim_ops = {
    .read = sim_read, .write = sim_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

void ngage_sim_uem08(uint16_t old, uint16_t val)
{
    if (!sim.from_card) {
        return;
    }
    if ((old & 0x08) && !(val & 0x08)) {     /* deactivation; after a good ATR the NOS writes 0x08 (supply kept) */
        if (sim.card_on) {
            qemu_log_mask(LOG_UNIMP, "ngage-sim: card off (UEM 08 = %04x)\n", val);
        }
        sim.card_on = false;
        simcard_power(false);
        g_byte_array_set_size(sim.from_card, 0);
        return;
    }
    if (!(val & 0x84) && (val & ~old & 0x28)) {
        sim.card_on = simcard_present();
        sim_flush();
        if (sim.card_on) {
            simcard_power(true);            /* the ATR goes out through sim_from_card */
        }
    }
}

static void sim_reset(void *opaque)
{
    sim.ctl = sim.line = sim.thr = sim.r802 = sim.r80a = 0;
    sim.card_on = false;
    sim_flush();
    simcard_reset();
}

static void sim_exit(Notifier *n, void *data)
{
    simcard_save();
}

void ngage_sim_init(MemoryRegion *sys, const char *state)
{
    sim.from_card = g_byte_array_new();
    sim.tx_t = timer_new_ns(QEMU_CLOCK_VIRTUAL, sim_tx_tick, NULL);
    sim.rx_t = timer_new_ns(QEMU_CLOCK_VIRTUAL, sim_rx_tick, NULL);
    simcard_init(state, sim_from_card, "ngage-sim:");
    memory_region_init_io(&sim.mr, NULL, &sim_ops, NULL, "ngage.sim", 0x20);
    memory_region_add_subregion_overlap(sys, SIM_BASE, &sim.mr, 1);
    qemu_register_reset(sim_reset, NULL);
    sim.exit.notify = sim_exit;
    qemu_add_exit_notifier(&sim.exit);
    qemu_log_mask(LOG_UNIMP, "ngage-sim: SIM UART on, %s\n", simcard_present() ? "card in" : "slot empty");
}

/*
 * Ericsson R380: the ASIC's UARTs (five ports at 0xC0500 + 0x20 * n). 16550 register layout, byte registers 4
 * apart [V run: LCR 0x80 at +0x0C, divisor at +0/+4, LSR at +0x14], but with deeper FIFOs than a 16550:
 *   - the link driver (elhdrv.pdd) writes FCR = 0xB1 (FIFO on, bits 4-5 = 3, RX trigger select 2) through the
 *     kernel's accessors 0x81004750 / 0x8100483C / 0x81004814 [V];
 *   - on "received data available" (IIR 4) its ISR (0x808B4688) reads exactly 48 bytes without looking at LSR,
 *     on the character timeout (IIR 0x0C) it reads while LSR bit 0 is set, and on "transmitter empty" (IIR 2) it
 *     writes up to 47 bytes at once [V 0x808B4634..0x808B4850].
 * So: 64-byte FIFOs [I], trigger select 2 = 48 bytes [V by the ISR]; the other trigger levels are guesses
 * (1, 16, 56) [I]. QEMU's 16550 (16-byte FIFO, trigger 8 for select 2) made the ISR read 40 empty bytes into
 * its ring on every interrupt.
 * Interrupt priority as a 16550: line status (6) > data (4) > timeout (0x0C) > THR empty (2) > modem (0) [I].
 * The timeout fires R380_UART_TIMEOUT_US after the last received byte while the FIFO is below the trigger [I].
 * Transmit is immediate (the bytes go to the chardev at once, THR empty again right away).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "chardev/char-fe.h"
#include "system/memory.h"
#include "r380_uart.h"

#define FIFO 64
#define R380_UART_TIMEOUT_US 500

struct R380Uart {
    MemoryRegion mr;
    CharFrontend chr;
    qemu_irq irq;
    uint8_t ier, lcr, mcr, scr, fcr, dll, dlm;
    uint8_t rx[FIFO];
    unsigned rxh, rxn;
    bool timeout;       /* the character timeout is pending */
    bool thre;          /* the THR-empty interrupt is pending (cleared by an IIR read that reports it) */
    QEMUTimer *tt;
};

static const unsigned trig[4] = { 1, 16, 48, 56 };

unsigned r380_uart_trigger(uint8_t fcr)
{
    return (fcr & 1) ? trig[fcr >> 6] : 1;
}

static uint8_t uart_iir(R380Uart *u)
{
    uint8_t fifo = (u->fcr & 1) ? 0xC0 : 0;

    if ((u->ier & 1) && u->rxn >= r380_uart_trigger(u->fcr)) {
        return fifo | 0x04;
    }
    if ((u->ier & 1) && u->rxn && u->timeout) {
        return fifo | 0x0C;
    }
    if ((u->ier & 2) && u->thre) {
        return fifo | 0x02;
    }
    return fifo | 0x01;
}

static void uart_update(R380Uart *u)
{
    qemu_set_irq(u->irq, !(uart_iir(u) & 1));
}

static void uart_timeout(void *opaque)
{
    R380Uart *u = opaque;

    if (u->rxn) {
        u->timeout = true;
        uart_update(u);
    }
}

static int uart_can_receive(void *opaque)
{
    R380Uart *u = opaque;
    return FIFO - u->rxn;
}

static void uart_receive(void *opaque, const uint8_t *buf, int size)
{
    R380Uart *u = opaque;

    for (int i = 0; i < size && u->rxn < FIFO; i++) {
        u->rx[(u->rxh + u->rxn++) % FIFO] = buf[i];
    }
    u->timeout = false;
    timer_mod(u->tt, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + R380_UART_TIMEOUT_US);
    uart_update(u);
}

static uint64_t uart_read(void *opaque, hwaddr a, unsigned size)
{
    R380Uart *u = opaque;
    uint8_t v = 0;

    switch (a >> 2) {
    case 0:
        if (u->lcr & 0x80) {
            return u->dll;
        }
        if (u->rxn) {
            v = u->rx[u->rxh];
            u->rxh = (u->rxh + 1) % FIFO;
            u->rxn--;
            u->timeout = false;
            if (u->rxn) {
                timer_mod(u->tt, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + R380_UART_TIMEOUT_US);
            }
        }
        uart_update(u);
        qemu_chr_fe_accept_input(&u->chr);
        return v;
    case 1:
        return (u->lcr & 0x80) ? u->dlm : u->ier;
    case 2:
        v = uart_iir(u);
        if ((v & 0x0F) == 0x02) {
            u->thre = false;
            uart_update(u);
        }
        return v;
    case 3:
        return u->lcr;
    case 4:
        return u->mcr;
    case 5:
        return (u->rxn ? 0x01 : 0) | 0x60;     /* data ready; THR and transmitter empty */
    case 6:
        return 0xB0;                            /* DCD, DSR, CTS [I] */
    case 7:
        return u->scr;
    }
    return 0;
}

static void uart_write(void *opaque, hwaddr a, uint64_t val, unsigned size)
{
    R380Uart *u = opaque;
    uint8_t v = val;

    switch (a >> 2) {
    case 0:
        if (u->lcr & 0x80) {
            u->dll = v;
            return;
        }
        qemu_chr_fe_write_all(&u->chr, &v, 1);
        u->thre = true;
        break;
    case 1:
        if (u->lcr & 0x80) {
            u->dlm = v;
            return;
        }
        if ((v & 2) && !(u->ier & 2)) {
            u->thre = true;                     /* enabling the interrupt with the THR empty raises it */
        }
        u->ier = v & 0x0F;
        break;
    case 2:
        if (v & 2) {
            u->rxn = 0;
            u->timeout = false;
        }
        u->fcr = v & 0xF9;
        break;
    case 3:
        u->lcr = v;
        return;
    case 4:
        u->mcr = v;
        return;
    case 7:
        u->scr = v;
        return;
    default:
        return;
    }
    uart_update(u);
}

static const MemoryRegionOps uart_ops = {
    .read = uart_read,
    .write = uart_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

R380Uart *r380_uart_new(MemoryRegion *bus, hwaddr base, qemu_irq irq, Chardev *chr)
{
    R380Uart *u = g_new0(R380Uart, 1);

    u->irq = irq;
    u->tt = timer_new_us(QEMU_CLOCK_VIRTUAL, uart_timeout, u);
    memory_region_init_io(&u->mr, NULL, &uart_ops, u, "r380.uart", 0x20);
    memory_region_add_subregion(bus, base, &u->mr);
    if (chr) {
        qemu_chr_fe_init(&u->chr, chr, &error_abort);
        qemu_chr_fe_set_handlers(&u->chr, uart_can_receive, uart_receive, NULL, NULL, u, NULL, true);
    }
    return u;
}

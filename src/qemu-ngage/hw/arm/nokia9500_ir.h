/*
 * The Nokia 9500's IrDA port: OMAP UART3 (0xFFFB9800) in hardware SIR mode, as Euart3.pdd ("Comm.HelenSir",
 * COMM::3 of IrDa.esk) drives it. No QEMU types: tests/nokia9500_ir_test.c; the board glue (link, DMA request
 * lines, interrupt, the echo timer) is in nokia9500.c. Evidence: docs/research/ra2-irda.md ([V] read in the
 * firmware, [I] inferred).
 *
 * Unlike the 9210 / 6600, the UART does the SIR framing: IrDA.prt hands the PDD bare IrLAP frames, the chip
 * adds BOFs, escapes, the FCS and the EOF, and whole frames move by system DMA (TX request 18, RX 19).
 * The link outside (ngage_irlink.c) is still the raw SIR byte stream, so this file has a SIR codec.
 *
 * Registers (offset = index x 4) in SIR mode (MDR1 & 7 == 1; the PDD writes 0x21) [V uses, I OMAP names]:
 *   0x00 RHR / THR (DLL with LCR bit 7)   0x04 IER (DLH)     0x08 IIR / FCR (EFR with LCR 0xBF)
 *   0x14 LSR: bit 0 = RX FIFO empty, bits 2-4 = the frame's error (the PDD drops it), bit 7 = TX FIFO empty
 *   0x28 / 0x2C  W TXFLL / TXFLH = the frame's length, R SFLSR (frame status, popped) / RESUME
 *   0x30 / 0x34  W RXFLL / RXFLH (max RX frame), R SFREGL / SFREGH = the received frame's length (FCS included)
 *   0x3C ACREG: bit 2 (SCTX_EN) starts a TX frame   0x40 SCR: DMA mode = bit 0 and bits 1-2 != 0 (0xC3)
 *   0x48 EBLR = extra BOFs + 1
 * IIR in SIR mode is an event register with IER's layout, cleared by reading it; the interrupt is IIR & IER:
 *   bit 2 = a frame's last byte has been taken (RX frame end), bit 3 = RX overrun, bit 5 = TX status.
 *
 * TX [V StartTx 0x5011BB74..]: TXFL = buffer length - 1 (byte 0 of the buffer is the extra-BOF count, it goes
 * to EBLR), FCR 0x57 (FIFO reset), LSR bit 7 polled, the TX DMA channel gets TXFL elements from buffer + 1,
 * SCR |= 0xC3, ACREG |= 4. The model asserts the TX request until TXFL bytes are in, then wraps and sends the
 * frame once SCTX_EN is set.
 * End of a TX frame: the PDD's only way on to the next frame is its RX-frame-end path (IIR bit 2) while its
 * "TX busy" flag is set (0x5011BE74 -> 0x5011BB08); IIR bit 5 only clears that flag. With DIS_IR_RX
 * (ACREG bit 5) never set [V table 0x5011CF10..], the receiver hears the phone's own frame: the echo. The
 * model raises IIR bit 2 after the frame's wire time, with no bytes and the frame marked in error (SFLSR /
 * LSR 0x08 [I]), so a PDD that is not in TX drops it instead of reading a length. Bit 5 is never raised.
 * RX [V 0x5011BE60]: the RX DMA channel takes 0x80F elements; at IIR bit 2 the PDD reads LSR (& 0x1C: drop),
 * SFREG (length), the RX channel's progress counter (+0x18: (CPC & 0xFFF) + 1 = bytes the DMA stored) and RHR
 * while LSR bit 0 is 0; strips the 2 FCS bytes. Then it re-arms: IER &= ~0x0C, channel reprogrammed,
 * IER |= 0x0C. The model delivers one frame at a time: the next starts only after that re-arm (IER bit 2
 * cleared, then set), never from a TX frame's first byte to its echo (half duplex).
 * Baud: divisor = 115200 / baud [V table 0x5011CE9C: 9600 -> 12, 115200 -> 1].
 * Port on = SIR mode with IER bit 5 (power-up); off, light from the line is dropped.
 * Outside SIR mode the port is a minimal 16550 that drops what is written (only blanks reach it [V run]).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA9500_IR_H
#define NOKIA9500_IR_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#define RA2_IR_BASE      0xfffb9800u
#define RA2_IR_SIZE      0x400u
#define RA2_IR_DRQ_TX    18             /* OMAP_DMA_UART3_TX */
#define RA2_IR_DRQ_RX    19             /* OMAP_DMA_UART3_RX */

#define RA2_IR_RHR       0x00
#define RA2_IR_IER       0x04
#define RA2_IR_IIR       0x08
#define RA2_IR_LCR       0x0c
#define RA2_IR_MCR       0x10
#define RA2_IR_LSR       0x14
#define RA2_IR_MDR1      0x20
#define RA2_IR_TXFLL     0x28           /* R: SFLSR */
#define RA2_IR_TXFLH     0x2c           /* R: RESUME */
#define RA2_IR_RXFLL     0x30           /* R: SFREGL */
#define RA2_IR_RXFLH     0x34           /* R: SFREGH */
#define RA2_IR_ACREG     0x3c
#define RA2_IR_SCR       0x40
#define RA2_IR_SSR       0x44
#define RA2_IR_EBLR      0x48
#define RA2_IR_SYSS      0x58

#define RA2_IR_IIR_RXEND 0x04
#define RA2_IR_IIR_OVR   0x08
#define RA2_IR_IIR_TX    0x20
#define RA2_IR_ECHO_ERR  0x08           /* SFLSR / LSR of the echo: "abort" [I] */

#define RA2_IR_FRAME_MAX 0x810          /* the RX DMA's 0x80F + 1; RXFL limits further */
#define RA2_IR_QUEUE     8              /* decoded frames waiting for the phone */
#define RA2_IR_WIRE_MAX  (2 * RA2_IR_FRAME_MAX + 64)

#define SIR_BOF  0xc0
#define SIR_EOF  0xc1
#define SIR_CE   0x7d
#define SIR_XBOF 0xff

/* ---- the SIR codec ------------------------------------------------------------------------------- */

/* IrDA FCS-16 (CRC-CCITT reflected, 0x8408); over a frame and its FCS the result is 0xF0B8 */
static inline uint16_t sir_fcs(uint16_t fcs, const uint8_t *p, unsigned n)
{
    while (n--) {
        fcs ^= *p++;
        for (int i = 0; i < 8; i++) {
            fcs = (fcs & 1) ? (fcs >> 1) ^ 0x8408 : fcs >> 1;
        }
    }
    return fcs;
}

/* extra XBOFs, BOF, the escaped frame + FCS, EOF; returns the length (out holds 2 * n + xbofs + 4) */
static inline unsigned sir_wrap(const uint8_t *frame, unsigned n, unsigned xbofs, uint8_t *out)
{
    uint16_t fcs = sir_fcs(0xffff, frame, n) ^ 0xffff;
    uint8_t tail[2] = { fcs & 0xff, fcs >> 8 };
    unsigned o = 0;

    while (xbofs--) {
        out[o++] = SIR_XBOF;
    }
    out[o++] = SIR_BOF;
    for (unsigned i = 0; i < n + 2; i++) {
        uint8_t b = i < n ? frame[i] : tail[i - n];

        if (b == SIR_BOF || b == SIR_EOF || b == SIR_CE) {
            out[o++] = SIR_CE;
            b ^= 0x20;
        }
        out[o++] = b;
    }
    out[o++] = SIR_EOF;
    return o;
}

typedef struct SirDecoder {
    uint8_t buf[RA2_IR_FRAME_MAX];
    unsigned len;
    bool in_frame, esc, overflow;
} SirDecoder;

/*
 * One byte from the line. Returns the frame's length (FCS included, FCS checked) when an EOF ends a good
 * frame, 0 otherwise; -1 for a frame dropped (bad FCS, abort, too long).
 */
static inline int sir_decode(SirDecoder *d, uint8_t b)
{
    if (b == SIR_BOF) {
        d->in_frame = true;             /* a new frame (several BOFs in a row are fine) */
        d->len = 0;
        d->esc = d->overflow = false;
        return 0;
    }
    if (!d->in_frame) {
        return 0;                       /* XBOFs, noise between frames */
    }
    if (b == SIR_EOF) {
        bool abort = d->esc;            /* CE EOF = abort */
        unsigned n = d->len;

        d->in_frame = false;
        if (abort || d->overflow || n < 4 || sir_fcs(0xffff, d->buf, n) != 0xf0b8) {
            return -1;
        }
        return n;
    }
    if (b == SIR_CE) {
        d->esc = true;
        return 0;
    }
    if (d->esc) {
        b ^= 0x20;
        d->esc = false;
    }
    if (d->len < sizeof(d->buf)) {
        d->buf[d->len++] = b;
    } else {
        d->overflow = true;
    }
    return 0;
}

/* ---- the UART ------------------------------------------------------------------------------------ */

typedef struct Ra2IrFrame {
    uint16_t len;                       /* FCS included */
    uint8_t data[RA2_IR_FRAME_MAX];
} Ra2IrFrame;

typedef struct Ra2Ir {
    uint8_t ier, lcr, mcr, efr, dll, dlh, mdr1, mdr2, scr, acreg, eblr, txfll, txflh, rxfll, rxflh;
    uint8_t other[0x100];               /* everything else, as written */
    uint8_t iir;                        /* SIR events (bits as IER), cleared by reading IIR */
    /* TX */
    uint8_t tx[RA2_IR_FRAME_MAX];
    unsigned tx_len;
    bool tx_armed;                      /* FCR reset a frame: take bytes until TXFL */
    bool tx_go;                         /* SCTX_EN written since */
    bool tx_busy;                       /* a frame or its echo is under way */
    bool echo_late;                     /* the echo came while the port was out of SIR mode: raise it on return */
    /* RX */
    Ra2IrFrame q[RA2_IR_QUEUE];
    unsigned q_head, q_count;
    const uint8_t *rx;                  /* the frame being taken (q[q_head]), or NULL */
    unsigned rx_pos, rx_len;
    unsigned rx_wait;                   /* 0: may deliver; 1: frame end raised, wait for IER bit 2 off; 2: on */
    uint16_t sfreg;
    uint8_t sflsr;                      /* the last frame's status (the echo's error), popped by reading */
    SirDecoder dec;
    unsigned baud;
    /* counters */
    unsigned tx_frames, rx_frames, rx_dropped, rx_bad;
    /* callbacks */
    void (*irq)(void *opaque, bool level);
    void (*drq_tx)(void *opaque, bool level);
    void (*drq_rx)(void *opaque, bool level);
    void (*send)(void *opaque, const uint8_t *wire, unsigned n);    /* a wrapped frame for the link */
    void (*echo_after)(void *opaque, unsigned wire_bytes);  /* call ra2_ir_echo() after their wire time */
    void (*set_baud)(void *opaque, unsigned baud);
    void *opaque;
} Ra2Ir;

static inline bool ra2_ir_sir(const Ra2Ir *s)
{
    return (s->mdr1 & 7) == 1;
}

static inline bool ra2_ir_dma(const Ra2Ir *s)
{
    return (s->scr & 1) && ((s->scr >> 1) & 3);
}

/*
 * The port takes light: SIR mode and powered up. Power-up writes IER 0x20 and nothing clears that bit until
 * power-down's IER 0 [V 0x5011B9C4 / 0x5011BA58]. Not SCR: every TX frame's set-up writes SCR 1 for a moment
 * (0x5011BBE0), and taking that for "off" flushed the RX queue at each frame (regression scr_1_during_tx).
 */
static inline bool ra2_ir_open(const Ra2Ir *s)
{
    return ra2_ir_sir(s) && (s->ier & RA2_IR_IIR_TX);
}

static inline unsigned ra2_ir_txfl(const Ra2Ir *s)
{
    unsigned n = s->txfll | ((s->txflh & 0x1f) << 8);

    /*
     * TXFL is 13 bits (up to 0x1FFF) but the frame buffer holds RA2_IR_FRAME_MAX: a longer frame is cut there (the
     * PDD's frames are far shorter). Bug fixed (PR #3 review, "ir9500_txfl_overflow"): unclamped, a guest TXFL above
     * 0x810 let THR writes run past tx[] into tx_len and the heap, and sir_wrap() past its stack buffer.
     */
    return n < RA2_IR_FRAME_MAX ? n : RA2_IR_FRAME_MAX;
}

static inline unsigned ra2_ir_rxfl(const Ra2Ir *s)
{
    unsigned m = s->rxfll | ((s->rxflh & 0x0f) << 8);

    return m ? m : RA2_IR_FRAME_MAX;
}

static inline unsigned ra2_ir_baud(uint32_t divisor)
{
    return divisor ? 115200u / divisor : 0;
}

static inline void ra2_ir_update(Ra2Ir *s)
{
    bool sir = ra2_ir_sir(s), dma = ra2_ir_dma(s);

    if (s->drq_tx) {
        s->drq_tx(s->opaque, sir && dma && s->tx_armed && s->tx_len < ra2_ir_txfl(s));
    }
    if (s->drq_rx) {
        s->drq_rx(s->opaque, sir && dma && s->rx && s->rx_pos < s->rx_len);
    }
    if (s->irq) {
        s->irq(s->opaque, sir && (s->iir & s->ier));
    }
}

/* start the next queued frame if the phone is ready for one */
static inline void ra2_ir_try_rx(Ra2Ir *s)
{
    if (s->rx || !s->q_count || !ra2_ir_open(s) || !ra2_ir_dma(s) || !(s->ier & RA2_IR_IIR_RXEND) || s->rx_wait ||
        s->tx_busy) {
        return;
    }
    s->rx = s->q[s->q_head].data;
    s->rx_len = s->q[s->q_head].len;
    s->rx_pos = 0;
}

/* the frame's last byte has gone (DMA or RHR): raise the frame end, wait for the re-arm */
static inline void ra2_ir_rx_end(Ra2Ir *s)
{
    s->sfreg = s->rx_len;
    s->sflsr = 0;
    s->rx = NULL;
    s->q_head = (s->q_head + 1) % RA2_IR_QUEUE;
    s->q_count--;
    s->rx_frames++;
    s->rx_wait = 1;
    s->iir |= RA2_IR_IIR_RXEND;
}

static inline void ra2_ir_rx_flush(Ra2Ir *s)
{
    s->rx = NULL;
    s->q_head = s->q_count = 0;
    s->rx_wait = 0;
    s->dec.in_frame = false;
}

/* power-on state; the caller sets the callbacks afterwards */
static inline void ra2_ir_init(Ra2Ir *s)
{
    memset(s, 0, sizeof(*s));
    s->baud = 9600;
}

/* frames from the line: how many bytes it may hand over now (0 = the queue is full: hold them) */
static inline unsigned ra2_ir_rx_room(const Ra2Ir *s)
{
    return (!ra2_ir_open(s) || s->q_count < RA2_IR_QUEUE) ? 4096 : 0;
}

static inline void ra2_ir_line_rx(Ra2Ir *s, const uint8_t *buf, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        int len;

        if (!ra2_ir_open(s)) {
            s->rx_dropped++;            /* the port is off: light nobody receives */
            continue;
        }
        len = sir_decode(&s->dec, buf[i]);
        if (len < 0) {
            s->rx_bad++;
        } else if (len > 0) {
            if ((unsigned)len > ra2_ir_rxfl(s) || s->q_count == RA2_IR_QUEUE) {
                s->rx_dropped++;
                continue;
            }
            Ra2IrFrame *f = &s->q[(s->q_head + s->q_count) % RA2_IR_QUEUE];

            memcpy(f->data, s->dec.buf, len);
            f->len = len;
            s->q_count++;
        }
    }
    ra2_ir_try_rx(s);
    ra2_ir_update(s);
}

/* the echo of the frame just sent (the board's timer, after the wire time) */
static inline void ra2_ir_echo(Ra2Ir *s)
{
    if (!s->tx_busy) {
        return;
    }
    if (!ra2_ir_sir(s)) {
        s->echo_late = true;            /* reconfiguring (a baud change): the PDD still waits for it */
        return;
    }
    s->tx_busy = false;
    {
        s->sflsr = RA2_IR_ECHO_ERR;
        s->sfreg = 0;
        s->rx_wait = 1;                 /* the PDD re-arms RX after it, as after a received frame */
        s->iir |= RA2_IR_IIR_RXEND;
    }
    ra2_ir_try_rx(s);
    ra2_ir_update(s);
}

static inline void ra2_ir_tx_maybe_send(Ra2Ir *s)
{
    unsigned n = ra2_ir_txfl(s);
    uint8_t wire[RA2_IR_WIRE_MAX];
    unsigned xbofs = s->eblr ? s->eblr - 1u : 0;
    unsigned w;

    if (!s->tx_armed || !s->tx_go || !n || s->tx_len < n) {
        return;
    }
    s->tx_armed = s->tx_go = false;
    s->tx_busy = true;                  /* until the echo */
    if (xbofs > 48) {
        xbofs = 48;
    }
    w = sir_wrap(s->tx, n, xbofs, wire);
    s->tx_frames++;
    if (s->send) {
        s->send(s->opaque, wire, w);
    }
    if (s->echo_after) {
        s->echo_after(s->opaque, w);
    } else {
        ra2_ir_echo(s);
    }
}

static inline uint32_t ra2_ir_read(Ra2Ir *s, uint32_t off)
{
    uint32_t v = 0;

    switch (off) {
    case RA2_IR_RHR:
        if (s->lcr & 0x80) {
            return s->dll;
        }
        if (s->rx && s->rx_pos < s->rx_len) {
            v = s->rx[s->rx_pos++];
            if (s->rx_pos == s->rx_len) {
                ra2_ir_rx_end(s);
            }
            ra2_ir_update(s);
        }
        return v;
    case RA2_IR_IER:
        return (s->lcr & 0x80) ? s->dlh : s->ier;
    case RA2_IR_IIR:
        if (s->lcr == 0xbf) {
            return s->efr;
        }
        if (!ra2_ir_sir(s)) {
            return 0xc1;                /* FIFOs on, no interrupt */
        }
        v = s->iir;
        s->iir = 0;
        ra2_ir_update(s);
        return v;
    case RA2_IR_LCR:
        return s->lcr;
    case RA2_IR_MCR:
        return s->mcr;
    case RA2_IR_LSR:
        if (!ra2_ir_sir(s)) {
            return 0x60;                /* THR and shifter empty */
        }
        return 0x80 | s->sflsr | ((s->rx && s->rx_pos < s->rx_len) ? 0 : 1);
    case RA2_IR_MDR1:
        return s->mdr1;
    case 0x24:
        return s->mdr2;
    case RA2_IR_TXFLL:                  /* SFLSR: popped */
        v = s->sflsr;
        s->sflsr = 0;
        return v;
    case RA2_IR_TXFLH:                  /* RESUME */
        return 0;
    case RA2_IR_RXFLL:
        return s->sfreg & 0xff;
    case RA2_IR_RXFLH:
        return (s->sfreg >> 8) & 0x0f;
    case RA2_IR_ACREG:
        return s->acreg;
    case RA2_IR_SCR:
        return s->scr;
    case RA2_IR_SSR:                    /* TX FIFO never full */
        return 0;
    case RA2_IR_EBLR:
        return s->eblr;
    case RA2_IR_SYSS:                   /* reset done */
        return 1;
    }
    return off < sizeof(s->other) ? s->other[off] : 0;
}

static inline void ra2_ir_set_divisor(Ra2Ir *s)
{
    unsigned b = ra2_ir_baud(s->dll | (s->dlh << 8));

    if (b && b != s->baud) {
        s->baud = b;
        if (s->set_baud) {
            s->set_baud(s->opaque, b);
        }
    }
}

static inline void ra2_ir_write(Ra2Ir *s, uint32_t off, uint32_t v)
{
    bool was_open = ra2_ir_open(s);

    v &= 0xff;
    switch (off) {
    case RA2_IR_RHR:
        if (s->lcr & 0x80) {
            s->dll = v;
            ra2_ir_set_divisor(s);
        } else if (ra2_ir_sir(s) && s->tx_armed && s->tx_len < ra2_ir_txfl(s)) {
            s->tx[s->tx_len++] = v;     /* the TX DMA fills the frame */
            s->tx_busy = true;          /* half duplex: no RX frame starts until its echo */
            ra2_ir_tx_maybe_send(s);
        }
        break;                          /* outside SIR mode: dropped */
    case RA2_IR_IER:
        if (s->lcr & 0x80) {
            s->dlh = v;
            ra2_ir_set_divisor(s);
            break;
        }
        if (s->rx_wait == 1 && !(v & RA2_IR_IIR_RXEND)) {
            s->rx_wait = 2;             /* the PDD took the frame end (RX stop) */
        } else if (s->rx_wait == 2 && (v & RA2_IR_IIR_RXEND)) {
            s->rx_wait = 0;             /* ... and re-armed the RX DMA */
        }
        s->ier = v;
        break;
    case RA2_IR_IIR:
        if (s->lcr == 0xbf) {
            s->efr = v;
        } else if (v & 4) {
            /*
             * FCR TX FIFO reset: a new frame (0x57 before each [V]; the overrun recovery's 0x0F too, which only
             * raises the TX request with no channel behind it). The RX reset bit is not modelled: a frame is
             * handed over whole, and the PDD resets the RX FIFO only at TX start or after an overrun.
             */
            s->tx_len = 0;
            s->tx_go = false;
            s->tx_armed = ra2_ir_sir(s);
        }
        break;
    case RA2_IR_LCR:
        s->lcr = v;
        break;
    case RA2_IR_MCR:
        if (s->lcr != 0xbf) {
            s->mcr = v;
        }
        break;
    case RA2_IR_MDR1:
        /*
         * Out of SIR mode (Configure writes 7 ... 0x21, e.g. the 9600 -> 115200 switch after IrLAP's UA): the
         * frame on the air still ends and its echo is raised once SIR is back. Dropping it left the PDD's TX
         * busy flag set for good: every later frame from the peer was taken for an echo (regression
         * echo_across_baud_change: the 9500 connected, then sent RR until DISC).
         */
        s->mdr1 = v;
        if (!ra2_ir_sir(s)) {
            ra2_ir_rx_flush(s);
            s->tx_armed = s->tx_go = false;
            s->iir = s->sflsr = 0;
        } else if (s->echo_late) {
            s->echo_late = false;
            ra2_ir_echo(s);
        }
        break;
    case 0x24:
        s->mdr2 = v;
        break;
    case RA2_IR_TXFLL:
        s->txfll = v;
        break;
    case RA2_IR_TXFLH:
        s->txflh = v;
        break;
    case RA2_IR_RXFLL:
        s->rxfll = v;
        break;
    case RA2_IR_RXFLH:
        s->rxflh = v;
        break;
    case RA2_IR_ACREG:
        s->acreg = v;
        if (v & 4) {
            s->tx_go = true;            /* SCTX_EN */
            ra2_ir_tx_maybe_send(s);
        }
        break;
    case RA2_IR_SCR:
        s->scr = v;
        break;
    case RA2_IR_EBLR:
        s->eblr = v;
        break;
    default:
        if (off < sizeof(s->other)) {
            s->other[off] = v;
        }
        break;
    }
    if (was_open && !ra2_ir_open(s)) {
        ra2_ir_rx_flush(s);             /* power-down: what was queued is gone */
    }
    ra2_ir_try_rx(s);
    ra2_ir_update(s);
}

#endif

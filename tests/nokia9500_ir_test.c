/*
 * Host unit test of the Nokia 9500's IrDA port core (src/qemu-ngage/hw/arm/nokia9500_ir.h): OMAP UART3 in
 * SIR mode, driven the way Euart3.pdd ("Comm.HelenSir", docs/research/ra2-irda.md) drives it.
 *   cc -std=gnu11 -Wall -o build/nokia9500_ir_test tests/nokia9500_ir_test.c && build/nokia9500_ir_test
 */
#include <assert.h>
#include <stdio.h>
#include "../src/qemu-ngage/hw/arm/nokia9500_ir.h"

static uint8_t wire[RA2_IR_WIRE_MAX];
static unsigned nwire, nsent, echo_bytes, baud_set;
static bool irq, drq_tx, drq_rx, echo_due;

static void cb_irq(void *o, bool l) { (void)o; irq = l; }
static void cb_drq_tx(void *o, bool l) { (void)o; drq_tx = l; }
static void cb_drq_rx(void *o, bool l) { (void)o; drq_rx = l; }
static void cb_send(void *o, const uint8_t *w, unsigned n) { (void)o; memcpy(wire, w, n); nwire = n; nsent++; }
static void cb_echo(void *o, unsigned n) { (void)o; echo_bytes = n; echo_due = true; }
static void cb_baud(void *o, unsigned b) { (void)o; baud_set = b; }

static void setup(Ra2Ir *s)
{
    ra2_ir_init(s);
    s->irq = cb_irq;
    s->drq_tx = cb_drq_tx;
    s->drq_rx = cb_drq_rx;
    s->send = cb_send;
    s->echo_after = cb_echo;
    s->set_baud = cb_baud;
    nwire = nsent = echo_bytes = baud_set = 0;
    irq = drq_tx = drq_rx = echo_due = false;
}

static void w(Ra2Ir *s, uint32_t off, uint32_t v) { ra2_ir_write(s, off, v); }
static uint32_t r(Ra2Ir *s, uint32_t off) { return ra2_ir_read(s, off); }

/* power-up (0x5011B9A0) + configure (0x5011C004): ACREG, IER 0x20, RX armed, SCR 0xC3, ..., MDR1 0x21 */
static void power_up(Ra2Ir *s, unsigned divisor)
{
    w(s, RA2_IR_ACREG, 0xc0);
    w(s, RA2_IR_IER, 0x20);
    w(s, RA2_IR_IER, 0x20 | 0x0c);          /* RX arm (0x5011C778) */
    w(s, RA2_IR_SCR, 0xc3);
    w(s, RA2_IR_MDR1, 7);
    w(s, RA2_IR_LCR, 0xbf);
    w(s, RA2_IR_RHR, divisor & 0xff);
    w(s, RA2_IR_IER, divisor >> 8);
    w(s, RA2_IR_LCR, 0);
    w(s, RA2_IR_RXFLL, 5);
    w(s, RA2_IR_RXFLH, 8);
    w(s, RA2_IR_EBLR, 1);
    w(s, RA2_IR_MDR1, 0x21);
}

/* StartTx's frame start (0x5011BB74..): buffer = XBOF count + the IrLAP frame; the DMA writes THR */
static void send_frame(Ra2Ir *s, uint8_t xbofs, const uint8_t *f, unsigned n)
{
    w(s, RA2_IR_SCR, 1);
    w(s, RA2_IR_EBLR, xbofs + 1);
    w(s, RA2_IR_TXFLL, n & 0xff);
    w(s, RA2_IR_TXFLH, (n >> 8) & 0x1f);
    w(s, RA2_IR_IIR, 0x57);                 /* FCR */
    assert(r(s, RA2_IR_LSR) & 0x80);        /* the PDD polls TX FIFO empty */
    w(s, RA2_IR_SCR, 0xc3);
    for (unsigned i = 0; i < n; i++) {
        assert(drq_tx);
        w(s, RA2_IR_RHR, f[i]);
    }
    assert(!drq_tx);
    w(s, RA2_IR_ACREG, r(s, RA2_IR_ACREG) | 4);
}

/* the PDD's RX handler for one frame (0x5011BE60) with the DMA taking everything: returns the length */
static unsigned take_frame(Ra2Ir *s, uint8_t *out)
{
    unsigned n = 0, len;

    while (drq_rx) {
        out[n++] = r(s, RA2_IR_RHR);
    }
    assert(irq);
    assert(r(s, RA2_IR_IIR) & RA2_IR_IIR_RXEND);
    assert(!irq);
    w(s, RA2_IR_IER, 0x20);                 /* RX stop */
    assert(!(r(s, RA2_IR_LSR) & 0x1c));
    len = r(s, RA2_IR_RXFLL) | (r(s, RA2_IR_RXFLH) & 0xf) << 8;
    assert(len == n);
    assert(r(s, RA2_IR_LSR) & 1);           /* nothing left in the FIFO */
    r(s, RA2_IR_TXFLL);                     /* SFLSR */
    w(s, RA2_IR_IER, 0x2c);                 /* RX re-arm */
    return len;
}

static void line(Ra2Ir *s, const uint8_t *b, unsigned n) { ra2_ir_line_rx(s, b, n); }

static void test_fcs_and_wrap(void)
{
    /* irsend's sir_wrap(b'\xff\x3f\x01', 0): FCS-16 of the IrDA spec, the escapes */
    const uint8_t f[] = { 0xff, 0x3f, 0x01 };
    const uint8_t esc[] = { 0xc0, 0x7d, 0xc1 };
    uint8_t out[32];
    unsigned n = sir_wrap(f, 3, 2, out);
    uint16_t fcs = sir_fcs(0xffff, f, 3) ^ 0xffff;

    assert(out[0] == 0xff && out[1] == 0xff && out[2] == 0xc0);
    assert(out[n - 1] == 0xc1);
    {
        uint8_t whole[5] = { 0xff, 0x3f, 0x01, fcs & 0xff, fcs >> 8 };
        assert(sir_fcs(0xffff, whole, 5) == 0xf0b8);
    }
    n = sir_wrap(esc, 3, 0, out);
    assert(out[1] == 0x7d && out[2] == 0xe0 && out[3] == 0x7d && out[4] == 0x5d && out[5] == 0x7d &&
           out[6] == 0xe1);
}

static void test_decode_roundtrip_and_errors(void)
{
    SirDecoder d = { 0 };
    const uint8_t f[] = { 0x03, 0xc0, 0x7d, 0xc1, 0x55 };
    uint8_t out[32];
    unsigned n = sir_wrap(f, 5, 3, out);
    int len = 0;

    for (unsigned i = 0; i < n; i++) {
        len = sir_decode(&d, out[i]);
    }
    assert(len == 7 && !memcmp(d.buf, f, 5));
    /* bad FCS */
    out[4] ^= 1;                            /* the first data byte (after 3 XBOFs + BOF) */
    for (unsigned i = 0; i < n; i++) {
        len = sir_decode(&d, out[i]);
    }
    assert(len == -1);
    /* abort (CE EOF) */
    {
        const uint8_t ab[] = { 0xc0, 0x01, 0x02, 0x7d, 0xc1 };
        for (unsigned i = 0; i < sizeof(ab); i++) {
            len = sir_decode(&d, ab[i]);
        }
        assert(len == -1);
    }
    /* bytes outside a frame are ignored */
    assert(sir_decode(&d, 0x12) == 0 && sir_decode(&d, 0xc1) == 0);
}

static void test_baud_from_divisor(void)
{
    Ra2Ir s;

    setup(&s);
    assert(ra2_ir_baud(12) == 9600 && ra2_ir_baud(1) == 115200 && ra2_ir_baud(0x903) == 49);
    power_up(&s, 12);
    assert(baud_set == 0 && s.baud == 9600);    /* the reset rate: nothing to tell */
    power_up(&s, 1);
    assert(baud_set == 115200);
}

static void test_tx_frame_wrapped_and_echoed(void)
{
    Ra2Ir s;
    const uint8_t xid[] = { 0xff, 0x3f, 0x01, 0x11, 0x22 };
    SirDecoder d = { 0 };
    int len = 0;

    setup(&s);
    power_up(&s, 12);
    send_frame(&s, 2, xid, sizeof(xid));
    assert(nsent == 1 && echo_due);
    assert(wire[0] == 0xff && wire[1] == 0xff && wire[2] == 0xc0);     /* EBLR 3: two extra BOFs */
    for (unsigned i = 0; i < nwire; i++) {
        len = sir_decode(&d, wire[i]);
    }
    assert(len == (int)sizeof(xid) + 2 && !memcmp(d.buf, xid, sizeof(xid)));
    assert(echo_bytes == nwire);
    assert(!irq);                           /* nothing until the frame's wire time */
    ra2_ir_echo(&s);
    assert(irq);
    assert(r(&s, RA2_IR_IIR) == RA2_IR_IIR_RXEND);  /* the echo: RX frame end, never bit 5 */
    assert(!irq);
    /* a PDD that is not in TX reads the echo as a frame in error and drops it */
    assert(r(&s, RA2_IR_LSR) & RA2_IR_ECHO_ERR);
    assert(r(&s, RA2_IR_TXFLL) == RA2_IR_ECHO_ERR);
    assert(!(r(&s, RA2_IR_LSR) & 0x1c));
}

static void test_tx_waits_for_sctx_en(void)
{
    Ra2Ir s;
    const uint8_t f[] = { 0x01, 0x93 };

    setup(&s);
    power_up(&s, 12);
    w(&s, RA2_IR_TXFLL, 2);
    w(&s, RA2_IR_IIR, 0x57);
    w(&s, RA2_IR_RHR, f[0]);
    w(&s, RA2_IR_RHR, f[1]);
    assert(nsent == 0);                     /* the bytes are in, SCTX_EN not yet */
    w(&s, RA2_IR_RHR, 0x77);                /* beyond TXFL: not part of the frame */
    w(&s, RA2_IR_ACREG, 4);
    assert(nsent == 1);
    w(&s, RA2_IR_ACREG, 4);                 /* again: no second frame without a new FIFO reset */
    assert(nsent == 1);
}

static void test_rx_frame_by_dma(void)
{
    Ra2Ir s;
    const uint8_t ua[] = { 0x01, 0x73, 0x80, 0x01, 0x02 };
    uint8_t out[64], got[64];
    unsigned n;

    setup(&s);
    power_up(&s, 12);
    n = sir_wrap(ua, sizeof(ua), 0, out);
    line(&s, out, n);
    assert(drq_rx);
    assert(take_frame(&s, got) == sizeof(ua) + 2);  /* FCS included: the PDD strips it */
    assert(!memcmp(got, ua, sizeof(ua)));
    assert(s.rx_frames == 1);
}

static void test_rx_next_frame_waits_for_rearm(void)
{
    Ra2Ir s;
    const uint8_t a[] = { 0x01, 0x11, 0xaa }, b[] = { 0x01, 0x31, 0xbb, 0xcc };
    uint8_t out[64], got[64];
    unsigned n;

    setup(&s);
    power_up(&s, 12);
    n = sir_wrap(a, 3, 0, out);
    n += sir_wrap(b, 4, 0, out + n);
    line(&s, out, n);                       /* two frames in one datagram */
    while (drq_rx) {
        r(&s, RA2_IR_RHR);
    }
    assert(r(&s, RA2_IR_IIR) & RA2_IR_IIR_RXEND);
    assert(!drq_rx);                        /* the second waits for the PDD's re-arm */
    w(&s, RA2_IR_IER, 0x20);
    assert(!drq_rx);
    w(&s, RA2_IR_IER, 0x2c);
    assert(drq_rx);
    assert(take_frame(&s, got) == 6 && !memcmp(got, b, 4));
}

static void test_rx_held_from_tx_start_to_echo(void)
{
    Ra2Ir s;
    const uint8_t f[] = { 0x01, 0x93, 0x00 }, peer[] = { 0x01, 0x73 };
    uint8_t out[64], got[64];
    unsigned n;

    setup(&s);
    power_up(&s, 12);
    send_frame(&s, 0, f, 3);
    n = sir_wrap(peer, 2, 0, out);
    line(&s, out, n);                       /* the peer answers before the echo is due */
    assert(!drq_rx);
    ra2_ir_echo(&s);
    assert(!drq_rx);                        /* the echo is a frame end too: re-arm first */
    r(&s, RA2_IR_IIR);
    w(&s, RA2_IR_IER, 0x20);
    r(&s, RA2_IR_TXFLL);
    w(&s, RA2_IR_IER, 0x2c);
    assert(drq_rx);
    assert(take_frame(&s, got) == 4 && !memcmp(got, peer, 2));
}

/* regression: the overrun recovery's FCR 0x0F (TX reset bit set) must not hold RX back */
static void test_fcr_0f_does_not_block_rx(void)
{
    Ra2Ir s;
    const uint8_t f[] = { 0x01, 0x11, 0x22 };
    uint8_t out[64], got[64];

    setup(&s);
    power_up(&s, 12);
    w(&s, RA2_IR_IIR, 0x0f);
    line(&s, out, sir_wrap(f, 3, 0, out));
    assert(drq_rx);
    assert(take_frame(&s, got) == 5);
}

static void test_port_off_drops_and_flushes(void)
{
    Ra2Ir s;
    const uint8_t f[] = { 0x01, 0x11, 0x22 };
    uint8_t out[64];
    unsigned n;

    setup(&s);
    n = sir_wrap(f, 3, 0, out);
    line(&s, out, n);                       /* before power-up */
    assert(s.q_count == 0 && s.rx_dropped == n && !drq_rx);
    power_up(&s, 12);
    w(&s, RA2_IR_IER, 0x20);                /* RX not armed: kept */
    line(&s, out, n);
    assert(s.q_count == 1 && !drq_rx);
    w(&s, RA2_IR_ACREG, 0);                 /* power-down (0x5011BA08): ACREG 0, IER 0, SCR 1: gone */
    w(&s, RA2_IR_IER, 0);
    w(&s, RA2_IR_SCR, 1);
    assert(s.q_count == 0);
    w(&s, RA2_IR_SCR, 0xc3);
    w(&s, RA2_IR_IER, 0x2c);
    assert(!drq_rx);
}

/*
 * regression scr_1_during_tx: each TX frame's set-up writes SCR 1 before SCR |= 0xC3; the port took that for
 * power-down and flushed the frames the peer had sent (run: "port off / on" around every XID, rx 0 frames)
 */
static void test_scr_1_during_tx_keeps_rx_frames(void)
{
    Ra2Ir s;
    const uint8_t f[] = { 0x01, 0x11, 0x22 }, peer[] = { 0xfe, 0xbf, 0x01 };
    uint8_t out[64], got[64];

    setup(&s);
    power_up(&s, 12);
    w(&s, RA2_IR_IER, 0x20);                /* RX stopped for the moment: the peer's frame waits */
    line(&s, out, sir_wrap(peer, 3, 0, out));
    assert(s.q_count == 1);
    send_frame(&s, 0, f, 3);                /* writes SCR 1, then 0xC3 */
    assert(s.q_count == 1 && ra2_ir_open(&s));
    ra2_ir_echo(&s);
    r(&s, RA2_IR_IIR);
    w(&s, RA2_IR_IER, 0x20);
    w(&s, RA2_IR_IER, 0x2c);
    assert(take_frame(&s, got) == 5 && !memcmp(got, peer, 3));
}

/*
 * regression echo_across_baud_change: IrLAP's last 9600 frame (RR) was still on the air when Configure switched
 * the port to 115200 (MDR1 7 ... 0x21); its echo was dropped, the PDD stayed "TX busy" and took every frame
 * from the peer for an echo (run: connected, RR repeated, DISC)
 */
static void test_echo_across_baud_change(void)
{
    Ra2Ir s;
    const uint8_t rr[] = { 0x29, 0x11 }, peer[] = { 0x28, 0x10, 0x01, 0x02 };
    uint8_t out[64], got[64];

    setup(&s);
    power_up(&s, 12);
    send_frame(&s, 0, rr, 2);
    w(&s, RA2_IR_MDR1, 7);                  /* Configure starts before the echo is due */
    ra2_ir_echo(&s);                        /* the wire time ends while out of SIR mode */
    assert(!irq);
    w(&s, RA2_IR_LCR, 0xbf);
    w(&s, RA2_IR_RHR, 1);                   /* 115200 */
    w(&s, RA2_IR_IER, 0);
    w(&s, RA2_IR_LCR, 0);
    w(&s, RA2_IR_MDR1, 0x21);
    assert(irq && baud_set == 115200);
    assert(r(&s, RA2_IR_IIR) == RA2_IR_IIR_RXEND);  /* the echo, late: the PDD's TX busy flag clears */
    w(&s, RA2_IR_IER, 0x20);
    r(&s, RA2_IR_TXFLL);
    w(&s, RA2_IR_IER, 0x2c);
    line(&s, out, sir_wrap(peer, 4, 0, out));
    assert(drq_rx);
    assert(take_frame(&s, got) == 6 && !memcmp(got, peer, 4));
}

/* the echo of a frame sent in SIR mode, the port still in SIR mode: not deferred */
static void test_echo_not_late_in_sir(void)
{
    Ra2Ir s;
    const uint8_t rr[] = { 0x29, 0x11 };

    setup(&s);
    power_up(&s, 12);
    send_frame(&s, 0, rr, 2);
    ra2_ir_echo(&s);
    assert(!s.echo_late && !s.tx_busy && irq);
    ra2_ir_echo(&s);                        /* a second timer expiry does nothing */
    r(&s, RA2_IR_IIR);
    assert(!irq);
}

static void test_queue_full_holds_the_line(void)
{
    Ra2Ir s;
    const uint8_t f[] = { 0x01, 0x11, 0x22 };
    uint8_t out[64];
    unsigned n;

    setup(&s);
    power_up(&s, 12);
    n = sir_wrap(f, 3, 0, out);
    for (int i = 0; i < RA2_IR_QUEUE; i++) {
        assert(ra2_ir_rx_room(&s));
        line(&s, out, n);
    }
    assert(ra2_ir_rx_room(&s) == 0);
}

static void test_too_long_for_rxfl_dropped(void)
{
    Ra2Ir s;
    uint8_t f[40], out[128];

    setup(&s);
    power_up(&s, 12);
    w(&s, RA2_IR_RXFLL, 10);
    w(&s, RA2_IR_RXFLH, 0);
    memset(f, 0x11, sizeof(f));
    line(&s, out, sir_wrap(f, sizeof(f), 0, out));
    assert(s.q_count == 0 && s.rx_dropped == 1);
}

static void test_uart_mode_is_a_quiet_16550(void)
{
    Ra2Ir s;

    setup(&s);
    assert(r(&s, RA2_IR_LSR) == 0x60 && r(&s, RA2_IR_IIR) == 0xc1);
    w(&s, RA2_IR_IER, 0x0f);
    w(&s, RA2_IR_RHR, '\r');                /* the blanks the phone prints: dropped */
    assert(!irq && nsent == 0);
    w(&s, RA2_IR_LCR, 0x80);
    w(&s, RA2_IR_RHR, 0x34);
    assert(r(&s, RA2_IR_RHR) == 0x34);      /* DLL */
}

/* regression ir9500_txfl_overflow: TXFL 0x1FFF (13 bits) wrote past tx[] (RA2_IR_FRAME_MAX) */
static void test_txfl_above_buffer_is_cut(void)
{
    Ra2Ir s;

    setup(&s);
    power_up(&s, 12);
    w(&s, RA2_IR_SCR, 1);
    w(&s, RA2_IR_EBLR, 1);
    w(&s, RA2_IR_TXFLL, 0xff);
    w(&s, RA2_IR_TXFLH, 0x1f);
    w(&s, RA2_IR_IIR, 0x57);
    w(&s, RA2_IR_SCR, 0xc3);
    for (unsigned i = 0; i < 0x1fff; i++) {
        w(&s, RA2_IR_RHR, 0x55);
        assert(s.tx_len <= sizeof(s.tx));
    }
    assert(s.tx_len == RA2_IR_FRAME_MAX && !drq_tx);
    w(&s, RA2_IR_ACREG, r(&s, RA2_IR_ACREG) | 4);
    assert(nsent == 1 && nwire <= RA2_IR_WIRE_MAX);
}

int main(void)
{
    test_txfl_above_buffer_is_cut();
    test_fcs_and_wrap();
    test_decode_roundtrip_and_errors();
    test_baud_from_divisor();
    test_tx_frame_wrapped_and_echoed();
    test_tx_waits_for_sctx_en();
    test_rx_frame_by_dma();
    test_rx_next_frame_waits_for_rearm();
    test_rx_held_from_tx_start_to_echo();
    test_fcr_0f_does_not_block_rx();
    test_port_off_drops_and_flushes();
    test_scr_1_during_tx_keeps_rx_frames();
    test_echo_across_baud_change();
    test_echo_not_late_in_sir();
    test_queue_full_holds_the_line();
    test_too_long_for_rxfl_dropped();
    test_uart_mode_is_a_quiet_16550();
    printf("nokia9500_ir_test: ok\n");
    return 0;
}

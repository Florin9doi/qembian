/*
 * Nokia 6708: the modem CPU's side of the link on OMAP UART1 (docs/devices/nokia-6708/bring-up.md "Modem").
 * The phone (Muxcomm.csy, QG2.TSY [I]) speaks AT, first plain, then through a GSM 07.10 multiplexer in the
 * advanced option: 0x7E flags, 0x7D escapes (the next byte XOR 0x20), no length field, the FCS over address
 * and control [V: the phone's first frame 7e 07 ef "AT\r" 05 7e]. The same mux as the Siemens SX1's
 * (siemens_sx1_modem.c), which uses the basic option.
 *
 * Modelled so far: power (off until the board's power-key pulse, n6708_modem_set_power; off again after
 * AT$POWEROFF); plain AT lines; the frame layer; SABM/DISC -> UA, and after the UA of a data channel the
 * modem's own MSC command for it; control channel (DLCI 0) commands answered as responses; AT lines on every
 * other DLCI; after +COPS=0 the registration as an unsolicited +CREG. Replies come from n6708_at_reply (chained
 * commands answered part by part; n6708_at[], the longest prefix
 * wins; no entry = OK). Every line and frame either way is logged ("n6708-mux", "n6708-at").
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "chardev/char.h"
#include "chardev/char-fe.h"
#include "nokia6708_modem.h"

#define TYPE_CHARDEV_N6708_MODEM "chardev-n6708-modem"
OBJECT_DECLARE_SIMPLE_TYPE(N6708Modem, CHARDEV_N6708_MODEM)

#define MUX_FLAG   0x7e
#define MUX_ESC    0x7d
#define MUX_SABM   0x2f
#define MUX_UA     0x63
#define MUX_DM     0x0f
#define MUX_DISC   0x43
#define MUX_UIH    0xef
#define MUX_UI     0x03
#define MUX_PF     0x10

#define N6708_DLCIS 64
/* the modem's first words on a new channel: 30 bytes (see mux_control) */
#define N6708_HELLO "\r\nOK\r\n\r\nOK\r\n\r\nOK\r\n\r\nOK\r\n\r\nOK\r\n"
#define MUX_MSC    0x38         /* control channel message type: modem status command */

struct N6708Modem {
    Chardev parent;
    bool on;                    /* powered and running (n6708_modem_set_power) */
    uint8_t rx[2048];           /* the frame being received (between flags, escapes undone) */
    unsigned rxn;
    bool in_frame, esc;
    N6708AtState atst;          /* +COPS format, ... (n6708_at_reply) */
    GByteArray *tx;             /* bytes to the phone */
    QEMUTimer *txt;
    QEMUTimer *regt;            /* network registration after +COPS=0 (modem_registered) */
    unsigned reg_ch;            /* the channel that asked */
    struct {                    /* AT lines: [0] = plain (outside the mux), [n] = DLCI n */
        char line[512];
        unsigned n;
        bool echo;              /* ATE1 seen (off at start: N6708_ECHO=1 turns it on) */
    } at[N6708_DLCIS];
};

static void n6708_log_bytes(const char *what, const uint8_t *p, unsigned n)
{
    GString *s = g_string_new(NULL);

    for (unsigned i = 0; i < n; i++) {
        g_string_append_printf(s, " %02x", p[i]);
    }
    qemu_log_mask(LOG_UNIMP, "n6708-mux %s%s\n", what, s->str);
    g_string_free(s, true);
}

/* ---- to the phone --------------------------------------------------------------------------- */

static void modem_tx_run(void *opaque)
{
    N6708Modem *m = opaque;
    Chardev *chr = CHARDEV(m);

    while (m->tx->len) {
        int n = MIN(qemu_chr_be_can_write(chr), (int)m->tx->len);

        if (n <= 0) {
            timer_mod(m->txt, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
            return;
        }
        qemu_chr_be_write(chr, m->tx->data, n);
        g_byte_array_remove_range(m->tx, 0, n);
    }
}

/*
 * Bytes to the phone leave N6708_REPLY_MS (default 20) after they were queued: a modem CPU answers in
 * milliseconds, not at once [I]. With ~1 ms answers QG2.TSY's start-up step raced (bring-up.md stall 8).
 */
static int64_t modem_reply_ms(void)
{
    const char *e = getenv("N6708_REPLY_MS");

    return e ? atoi(e) : 20;
}

static void modem_kick(N6708Modem *m)
{
    if (!timer_pending(m->txt)) {
        timer_mod(m->txt, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + MAX(1, modem_reply_ms()));
    }
}

static void mux_send(N6708Modem *m, unsigned dlci, bool cr, uint8_t ctl, const uint8_t *data, unsigned n)
{
    size_t len = n6708_mux_frame(m->tx, dlci, cr, ctl, data, n);

    n6708_log_bytes(">", m->tx->data + m->tx->len - len, len);
    modem_kick(m);
}

/* Text to the phone on a channel: plain (0) or a UIH frame on the DLCI */
static void at_send(N6708Modem *m, unsigned ch, const char *text)
{
    if (ch == 0) {
        g_byte_array_append(m->tx, (const uint8_t *)text, strlen(text));
        modem_kick(m);
    } else {
        mux_send(m, ch, false, MUX_UIH, (const uint8_t *)text, strlen(text));
    }
}

/* ---- AT ----------------------------------------------------------------------------------- */

/*
 * The network: some time after AT+COPS=0 (automatic selection) a modem reports its registration as an
 * unsolicited result; QG2.TSY asked for the long form (+CREG=2: stat, LAC, cell) [I: 07.07]. N6708_URC
 * (| separated) replaces the lines, for experiments.
 */
#define N6708_REG_MS 1000
#define N6708_REG_URC "+CREG: 1,\"0001\",\"0001\""

static void modem_registered(void *opaque)
{
    N6708Modem *m = opaque;
    const char *urc = getenv("N6708_URC") ? getenv("N6708_URC") : N6708_REG_URC;
    gchar **v = g_strsplit(urc, "|", -1);
    GString *r = g_string_new(NULL);

    if (!m->on || !urc[0]) {          /* N6708_URC= (empty): no report */
        g_strfreev(v);
        g_string_free(r, true);
        return;
    }
    for (gchar **l = v; *l; l++) {
        g_string_append_printf(r, "\r\n%s\r\n", *l);
    }
    qemu_log_mask(LOG_UNIMP, "n6708-at %u> (unsolicited, %" PRId64 " ms) %s\n", m->reg_ch,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL), urc);
    at_send(m, m->reg_ch, r->str);
    g_strfreev(v);
    g_string_free(r, true);
}

static void at_command(N6708Modem *m, unsigned ch, const char *cmd)
{
    const char *final;
    g_autofree char *lines = n6708_at_reply(&m->atst, cmd, &final);
    GString *r = g_string_new(NULL);

    qemu_log_mask(LOG_UNIMP, "n6708-at %u< %s\n", ch, cmd);
    if (m->at[ch].echo) {
        g_string_append_printf(r, "%s\r", cmd);
    }
    if (g_ascii_strncasecmp(cmd, "ATE0", 4) == 0) {
        m->at[ch].echo = false;
        g_string_truncate(r, 0);
    } else if (g_ascii_strncasecmp(cmd, "ATE1", 4) == 0) {
        m->at[ch].echo = true;
    }
    if (lines[0]) {
        gchar **v = g_strsplit(lines, "|", -1);

        for (gchar **l = v; *l; l++) {
            g_string_append_printf(r, "\r\n%s\r\n", *l);
        }
        g_strfreev(v);
    }
    g_string_append_printf(r, "\r\n%s\r\n", final);
    qemu_log_mask(LOG_UNIMP, "n6708-at %u> %s%s\n", ch, lines, lines[0] ? " " : "");
    at_send(m, ch, r->str);
    g_string_free(r, true);
    if (strstr(cmd, "+COPS=0") || strstr(cmd, "+cops=0")) {
        m->reg_ch = ch;
        timer_mod(m->regt, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + N6708_REG_MS);
    }
    if (g_ascii_strncasecmp(cmd, "AT$POWEROFF", 11) == 0) {
        qemu_log_mask(LOG_UNIMP, "n6708-m32: modem off (AT$POWEROFF)\n");
        m->on = false;
    }
}

static void at_data(N6708Modem *m, unsigned ch, const uint8_t *p, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        if (n6708_at_feed(m->at[ch].line, &m->at[ch].n, sizeof(m->at[ch].line), p[i])) {
            at_command(m, ch, m->at[ch].line);      /* "" too: a bare CR is answered OK (n6708_at_feed) */
        }
    }
}

/* ---- frames from the phone ------------------------------------------------------------------ */

static void mux_control(N6708Modem *m, const uint8_t *d, unsigned n)
{
    uint8_t r[64];

    /* a command (C/R set) comes back as the response: the same message with C/R clear [I: as the SX1's] */
    if (n >= 2 && n <= sizeof(r) && (d[0] & 2)) {
        memcpy(r, d, n);
        r[0] &= ~2;
        mux_send(m, 0, false, MUX_UIH, r, n);
    } else if (n >= 3 && d[0] == ((MUX_MSC << 2) | 1) && (d[2] >> 2) > 0 && (d[2] >> 2) < N6708_DLCIS) {
        /*
         * The phone answered the modem's MSC: the channel is up. QG2.TSY opens MUXCOMM::1..3 and first reads 30
         * bytes from each (RComm::Read, C32 ordinal 27, no terminator: 6 bytes did not complete it [V run]) before
         * it sends anything, without looking at what it got [V 0x51DB66B0]: the modem says something first.
         * [inferred] what a real one sends; exactly 30 bytes here, so nothing is left over to be taken for the
         * answer to the first command (N6708_HELLO overrides it).
         */
        const char *hello = getenv("N6708_HELLO") ? getenv("N6708_HELLO") : N6708_HELLO;

        at_send(m, d[2] >> 2, hello);
    }
}

static void mux_frame(N6708Modem *m, const uint8_t *p, unsigned n)
{
    unsigned dlci;
    uint8_t ctl;

    n6708_log_bytes("<", p, n);
    if (n < 3) {
        return;
    }
    if (n6708_mux_fcs(p, 2) != p[n - 1]) {
        qemu_log_mask(LOG_GUEST_ERROR, "n6708-mux: bad FCS %02x (want %02x)\n", p[n - 1], n6708_mux_fcs(p, 2));
        return;
    }
    dlci = p[0] >> 2;
    ctl = p[1] & ~MUX_PF;
    switch (ctl) {
    case MUX_SABM:
        mux_send(m, dlci, true, MUX_UA | MUX_PF, NULL, 0);
        if (dlci) {
            /* the modem's own MSC for the new channel: DLCI, signals RTC + RTR + DV (07.10 5.4.6.3.7) [I] */
            const uint8_t msc[4] = { (MUX_MSC << 2) | 2 | 1, (2 << 1) | 1, (dlci << 2) | 2 | 1, 0x8d };

            mux_send(m, 0, false, MUX_UIH, msc, sizeof(msc));
        }
        break;
    case MUX_DISC:
        mux_send(m, dlci, true, MUX_UA | MUX_PF, NULL, 0);
        break;
    case MUX_UIH:
    case MUX_UI:
        if (dlci == 0) {
            mux_control(m, p + 2, n - 3);
        } else if (dlci < N6708_DLCIS) {
            at_data(m, dlci, p + 2, n - 3);
        }
        break;
    default:
        break;
    }
}

static int modem_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    N6708Modem *m = CHARDEV_N6708_MODEM(chr);

    if (!m->on) {
        return len;             /* a modem that is off hears nothing */
    }
    for (int i = 0; i < len; i++) {
        uint8_t b = buf[i];

        if (b == MUX_FLAG) {
            /*
             * A flag after frame bytes closes the frame; a flag outside a frame (or right after another) opens
             * one. The phone sends a plain "AT\r" straight after a frame's closing flag [V: UART1 bytes].
             */
            if (m->in_frame && m->rxn) {
                mux_frame(m, m->rx, m->rxn);
                m->in_frame = false;
            } else {
                m->in_frame = true;
            }
            m->rxn = 0;
            m->esc = false;
        } else if (m->in_frame) {
            if (b == MUX_ESC) {
                m->esc = true;
            } else if (m->rxn < sizeof(m->rx)) {
                m->rx[m->rxn++] = m->esc ? b ^ 0x20 : b;
                m->esc = false;
            }
        } else {
            at_data(m, 0, &b, 1);
        }
    }
    return len;
}

static void modem_init(Object *obj)
{
    N6708Modem *m = CHARDEV_N6708_MODEM(obj);

    m->tx = g_byte_array_new();
    m->txt = timer_new_ms(QEMU_CLOCK_VIRTUAL, modem_tx_run, m);
    m->regt = timer_new_ms(QEMU_CLOCK_VIRTUAL, modem_registered, m);
    for (unsigned i = 0; i < N6708_DLCIS; i++) {
        m->at[i].echo = getenv("N6708_ECHO") && atoi(getenv("N6708_ECHO"));
    }
}

static void modem_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->chr_write = modem_chr_write;
}

static const TypeInfo modem_info = {
    .name = TYPE_CHARDEV_N6708_MODEM,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(N6708Modem),
    .instance_init = modem_init,
    .class_init = modem_class_init,
};

static void modem_register(void)
{
    type_register_static(&modem_info);
}

type_init(modem_register)

void n6708_modem_set_power(Chardev *chr, bool on)
{
    N6708Modem *m = CHARDEV_N6708_MODEM(chr);

    m->on = on;
    m->rxn = 0;
    m->in_frame = m->esc = false;
    for (unsigned i = 0; i < N6708_DLCIS; i++) {
        m->at[i].n = 0;
        m->at[i].echo = getenv("N6708_ECHO") && atoi(getenv("N6708_ECHO"));
    }
}

Chardev *n6708_modem_new(void)
{
    Chardev *chr = CHARDEV(object_new(TYPE_CHARDEV_N6708_MODEM));

    /* the UART's chardev property finds it by label in /chardevs */
    chr->label = g_strdup("n6708-modem");
    object_property_add_child(object_get_container("chardevs"), chr->label, OBJECT(chr));
    object_unref(OBJECT(chr));
    return chr;
}

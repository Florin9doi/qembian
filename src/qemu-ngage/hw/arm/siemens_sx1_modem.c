/*
 * Siemens SX1: the modem (TI Calypso) side of the GSM 07.10 multiplexer on OMAP UART2.
 * docs/devices/siemens-sx1/bring-up.md. The phone's emux_k1.csy speaks 07.10 basic mode (0xF9 flags,
 * 0xF7 wake-up characters, emux.ini) to the modem; this peer answers it from the board, as a chardev
 * that QEMU's UART2 writes to (QEMU patch 0035).
 *
 * Modelled so far: the frame layer (address, control, length, FCS), SABM/DISC -> UA, control channel
 * commands (DLCI 0) answered as responses. Every frame either way is logged ("sx1-mux").
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "system/rtc.h"
#include "chardev/char.h"
#include "chardev/char-fe.h"
#include "hw/core/irq.h"
#include "siemens_sx1_modem.h"

#define TYPE_CHARDEV_SX1_MODEM "chardev-sx1-modem"
OBJECT_DECLARE_SIMPLE_TYPE(Sx1Modem, CHARDEV_SX1_MODEM)

#define MUX_FLAG   0xf9
#define MUX_WAKE   0xf7
#define MUX_SABM   0x2f
#define MUX_UA     0x63
#define MUX_DM     0x0f
#define MUX_DISC   0x43
#define MUX_UIH    0xef
#define MUX_UI     0x03
#define MUX_PF     0x10

struct Sx1Modem {
    Chardev parent;
    uint8_t rx[2048];           /* the frame being received (between flags) */
    unsigned rxn;
    GByteArray *tx;             /* bytes to the phone */
    QEMUTimer *txt;
    qemu_irq wake;              /* the modem's wake-up line to the phone (sx1_modem_set_wake) */
    QEMUTimer *indt;            /* the next modem indication (sx1_ind) */
    unsigned next_ind;
    bool ind_started;
    struct {                    /* AT channels (DLCI 1..3: PHONETSY, AMUX::101..103) */
        char line[512];
        unsigned n;
        bool quiet_echo;        /* ATE0 seen */
    } at[4];
    bool waking;
};

#define SX1_WAKE_LEAD_MS 5      /* wake-up line before the first byte [I] */

static void mux_log(const char *dir, const uint8_t *p, unsigned n)
{
    GString *s = g_string_new(NULL);

    for (unsigned i = 0; i < n; i++) {
        g_string_append_printf(s, " %02x", p[i]);
    }
    qemu_log_mask(LOG_UNIMP, "sx1-mux %s%s\n", dir, s->str);
    g_string_free(s, true);
}

/* ---- to the phone --------------------------------------------------------------------------- */

static void modem_tx_run(void *opaque)
{
    Sx1Modem *m = opaque;
    Chardev *chr = CHARDEV(m);

    if (m->wake && m->tx->len && !m->waking) {
        /* raise the wake-up line, send once the phone had time to enable its receiver */
        m->waking = true;
        qemu_irq_raise(m->wake);
        timer_mod(m->txt, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + SX1_WAKE_LEAD_MS);
        return;
    }
    while (m->tx->len) {
        int n = MIN(qemu_chr_be_can_write(chr), (int)m->tx->len);

        if (n <= 0) {
            timer_mod(m->txt, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
            return;
        }
        qemu_chr_be_write(chr, m->tx->data, n);
        g_byte_array_remove_range(m->tx, 0, n);
    }
    if (m->waking) {
        m->waking = false;
        qemu_irq_lower(m->wake);
    }
}

/* the answer time (SX1_DELAY_MS while it is being found) */
static int modem_delay_ms(void)
{
    const char *e = getenv("SX1_DELAY_MS");

    return e ? atoi(e) : 1;
}

/* One frame: address (DLCI, C/R), control, data. The modem is the responder: its commands carry
 * C/R = 0, its responses C/R = 1 (07.10 5.2.1.2). */
static void mux_send(Sx1Modem *m, unsigned dlci, bool cr, uint8_t ctl, const uint8_t *data, unsigned n)
{
    uint8_t h[4];
    unsigned hl = 0;
    uint8_t fcs;

    h[hl++] = (dlci << 2) | (cr << 1) | 1;
    h[hl++] = ctl;
    if (n < 128) {
        h[hl++] = (n << 1) | 1;
    } else {
        h[hl++] = n << 1;
        h[hl++] = n >> 7;
    }
    /* the FCS covers address, control and length, UIH included [V: the phone's own frames] */
    fcs = sx1_mux_fcs(h, hl);
    g_byte_array_append(m->tx, (const uint8_t[]){ MUX_FLAG }, 1);
    g_byte_array_append(m->tx, h, hl);
    g_byte_array_append(m->tx, data, n);
    g_byte_array_append(m->tx, &fcs, 1);
    g_byte_array_append(m->tx, (const uint8_t[]){ MUX_FLAG }, 1);
    mux_log(">", m->tx->data + m->tx->len - (hl + n + 3), hl + n + 3);
    if (!timer_pending(m->txt)) {
        timer_mod(m->txt, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + modem_delay_ms());
    }
}

/* ---- from the phone ------------------------------------------------------------------------- */

static void mux_control(Sx1Modem *m, const uint8_t *d, unsigned n)
{
    uint8_t r[64];

    if (n < 2 || n > sizeof(r)) {
        return;
    }
    /* a command (C/R set) comes back as the response: the same message with C/R clear */
    if (d[0] & 2) {
        memcpy(r, d, n);
        r[0] &= ~2;
        mux_send(m, 0, false, MUX_UIH, r, n);
    }
}

/*
 * The DSY's IPC (SiemensK1DSY.dsy / DsyReqHandler.dll) on DLCI 4. Header, 6 bytes: type, group,
 * function, status, length (LE, of the data after the header) [V: DsyReqHandler 0x506A0AC0]. A reply
 * is taken when its status byte (header[3]) is 0x30 or 0xFF [V: the reply parsers, e.g. 0x5069FB60];
 * each parser then reads its own data fields (1, 2 bytes ...) from the data.
 * Replies come from the table (isi=FILE, sx1_modem_load_replies):
 *   reply GROUP FUNC [STATUS] [: DATA...]   (hex bytes; STATUS default 30)
 * A request without a line gets the header with status 0x30 and no data, logged "no table entry".
 */
#define SX1_IPC_DLCI 4

typedef struct {
    uint8_t group, func, status;
    uint8_t data[64];
    unsigned n;
    bool time;                  /* data = the clock now, 7 u16 LE (sx1_modem_time_data) */
} Sx1IpcReply;

static GArray *sx1_ipc_replies;

/*
 * The modem's real-time clock: the host clock (-rtc) + an offset. Request 09 09 sets it (the user set
 * the date or time on the phone), reply 09 03 reads it at every start-up. clock=FILE keeps the offset
 * (seconds, text) across runs, as the real modem's RTC keeps running while the phone is off.
 */
static int64_t modem_clock_offset;
static char *modem_clock_file;

void sx1_modem_set_clock_file(const char *file)
{
    gchar *text;

    g_free(modem_clock_file);
    modem_clock_file = g_strdup(file);
    if (g_file_get_contents(file, &text, NULL, NULL)) {
        modem_clock_offset = g_ascii_strtoll(text, NULL, 10);
        g_free(text);
    }
}

static void modem_set_clock(const uint8_t *d, unsigned n)
{
    struct tm now;
    int64_t want;

    if (!sx1_modem_time_parse(d, n, &want)) {
        qemu_log_mask(LOG_GUEST_ERROR, "sx1-ipc: 09 09 with no valid date (%u bytes)\n", n);
        return;
    }
    qemu_get_timedate(&now, 0);
    modem_clock_offset = want - (int64_t)timegm(&now);
    qemu_log_mask(LOG_UNIMP, "sx1-ipc: modem clock set, %+" PRId64 " s from the host clock\n",
                  modem_clock_offset);
    if (modem_clock_file) {
        gchar *text = g_strdup_printf("%" PRId64 "\n", modem_clock_offset);

        if (!g_file_set_contents(modem_clock_file, text, -1, NULL)) {
            warn_report("sx1-modem: cannot write %s", modem_clock_file);
        }
        g_free(text);
    }
}

/*
 * AT channels: DLCI 1..3 carry PHONETSY's AT commands (AMUX::101..103 [V: PHONETSY.TSY, Atelier_TSY.ini]).
 * Table lines (isi=FILE):   at PREFIX : LINE|LINE...   (the response lines before the final OK)
 *                           at PREFIX ! ERROR-TEXT     (final result instead of OK, e.g. ERROR)
 * The longest prefix wins (case-insensitive); a command without a line gets OK. Echo is on until ATE0,
 * as after AT&F [I].
 */
typedef struct {
    char prefix[64];
    char lines[256];            /* '|' separated, empty = none */
    char final[32];             /* "OK" or the given result */
} Sx1AtReply;

static GArray *sx1_at_replies;

/*
 * Modem-originated IPC messages (indications), [I] type 2 (the phone answers them with type 3, status
 * 0x30 [V: DsyReqHandler's builders, e.g. 0x5069FB28 for 09 01]). Table lines:
 *   ind GROUP FUNC [: DATA...] @MS      sent MS ms after the DSY's first IPC request, in file order
 */
typedef struct {
    uint8_t group, func;
    uint8_t data[64];
    unsigned n;
    unsigned ms;
    unsigned dlci;              /* dlci=N, default 5 (SiemensK1DSY's AMUX::105 [V]) */
} Sx1Ind;

static GArray *sx1_inds;

static bool sx1_ind_line(const char *line)
{
    Sx1Ind r = { 0 };
    int n = sx1_modem_parse_ind(line, &r.group, &r.func, r.data, sizeof(r.data), &r.ms, &r.dlci);

    if (n < 0) {
        return false;
    }
    r.n = n;
    if (!sx1_inds) {
        sx1_inds = g_array_new(false, true, sizeof(Sx1Ind));
    }
    g_array_append_val(sx1_inds, r);
    return true;
}

static bool sx1_at_line(const char *line)
{
    const char *p = line, *c;
    Sx1AtReply r = { 0 };
    size_t n;

    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (strncmp(p, "at ", 3) != 0) {
        return false;
    }
    p += 3;
    while (*p == ' ') {
        p++;
    }
    for (c = p; *c && *c != ' ' && *c != '\t'; c++) {
    }
    n = MIN((size_t)(c - p), sizeof(r.prefix) - 1);
    memcpy(r.prefix, p, n);
    while (*c == ' ' || *c == '\t') {
        c++;
    }
    strcpy(r.final, "OK");
    if (*c == ':' || *c == '!') {
        bool fin = *c == '!';
        const char *e;

        c++;
        while (*c == ' ') {
            c++;
        }
        e = strstr(c, "  #");
        n = e ? (size_t)(e - c) : strlen(c);
        while (n && (c[n - 1] == ' ' || c[n - 1] == '\r')) {
            n--;
        }
        if (fin) {
            n = MIN(n, sizeof(r.final) - 1);
            memcpy(r.final, c, n);
            r.final[n] = 0;
        } else {
            n = MIN(n, sizeof(r.lines) - 1);
            memcpy(r.lines, c, n);
            r.lines[n] = 0;
        }
    }
    if (!sx1_at_replies) {
        sx1_at_replies = g_array_new(false, true, sizeof(Sx1AtReply));
    }
    g_array_append_val(sx1_at_replies, r);
    return true;
}

void sx1_modem_load_replies(const char *file)
{
    gchar *text;
    gchar **lines;

    if (!sx1_ipc_replies) {
        sx1_ipc_replies = g_array_new(false, true, sizeof(Sx1IpcReply));
    }
    if (!g_file_get_contents(file, &text, NULL, NULL)) {
        error_report("siemens-sx1: cannot read the modem reply table %s", file);
        exit(1);
    }
    lines = g_strsplit(text, "\n", -1);
    for (unsigned i = 0; lines[i]; i++) {
        Sx1IpcReply r = { 0 };
        int n = sx1_modem_parse_reply(lines[i], &r.group, &r.func, &r.status, r.data, sizeof(r.data));

        if (n == SX1_REPLY_TIME) {
            r.time = true;
            r.n = 14;
            g_array_append_val(sx1_ipc_replies, r);
        } else if (n >= 0) {
            r.n = n;
            g_array_append_val(sx1_ipc_replies, r);
        } else if (sx1_ind_line(lines[i])) {
            /* an indication */
        } else if (sx1_at_line(lines[i])) {
            /* an AT reply */
        } else if (g_str_has_prefix(g_strstrip(lines[i]), "reply")) {
            error_report("siemens-sx1: %s:%u: bad reply line", file, i + 1);
            exit(1);
        }
    }
    g_strfreev(lines);
    g_free(text);
}

static void modem_ind_arm(Sx1Modem *m, unsigned after_ms)
{
    if (sx1_inds && m->next_ind < sx1_inds->len) {
        const Sx1Ind *i = &g_array_index(sx1_inds, Sx1Ind, m->next_ind);

        timer_mod(m->indt, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + MAX(i->ms, after_ms));
    }
}

static void modem_ind_run(void *opaque)
{
    Sx1Modem *m = opaque;
    const Sx1Ind *i = &g_array_index(sx1_inds, Sx1Ind, m->next_ind++);
    uint8_t r[6 + 64];

    r[0] = 2;                   /* [I] modem request / indication */
    r[1] = i->group;
    r[2] = i->func;
    r[3] = 0xff;
    r[4] = i->n;
    r[5] = 0;
    memcpy(r + 6, i->data, i->n);
    qemu_log_mask(LOG_UNIMP, "sx1-ipc: indication %02x %02x (%u data bytes) on DLCI %u\n", i->group, i->func,
                  i->n, i->dlci);
    mux_send(m, i->dlci, false, MUX_UIH, r, 6 + i->n);
    if (sx1_inds && m->next_ind < sx1_inds->len) {
        const Sx1Ind *nx = &g_array_index(sx1_inds, Sx1Ind, m->next_ind);

        timer_mod(m->indt, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + MAX((int)nx->ms - (int)i->ms, 1));
    }
}

static void modem_ipc(Sx1Modem *m, const uint8_t *d, unsigned n)
{
    if (!m->ind_started) {
        m->ind_started = true;
        modem_ind_arm(m, 1);
    }
    if (n >= 6 && d[0] == 3) {
        qemu_log_mask(LOG_UNIMP, "sx1-ipc: phone answered %02x %02x status %02x\n", d[1], d[2], d[3]);
        return;
    }
    uint8_t r[6 + 64];
    const Sx1IpcReply *t = NULL;

    if (n < 6) {
        return;
    }
    for (unsigned i = 0; sx1_ipc_replies && i < sx1_ipc_replies->len; i++) {
        const Sx1IpcReply *e = &g_array_index(sx1_ipc_replies, Sx1IpcReply, i);

        if (e->group == d[1] && e->func == d[2]) {
            t = e;
            break;
        }
    }
    if (d[0] == 0 && d[1] == 9 && d[2] == 9) {
        modem_set_clock(d + 6, n - 6);
    }
    r[0] = 1;                   /* [I] reply type */
    r[1] = d[1];
    r[2] = d[2];
    r[3] = t ? t->status : 0x30;
    r[4] = t ? t->n : 0;
    r[5] = 0;
    if (t && t->time) {
        struct tm now;

        qemu_get_timedate(&now, modem_clock_offset);
        sx1_modem_time_data(&now, r + 6);
    } else if (t) {
        memcpy(r + 6, t->data, t->n);
    }
    qemu_log_mask(LOG_UNIMP, "sx1-ipc: request %02x %02x (%u data bytes)%s\n", d[1], d[2], n - 6,
                  t ? "" : ": no table entry, empty OK");
    mux_send(m, SX1_IPC_DLCI, false, MUX_UIH, r, 6 + (t ? t->n : 0));
}

static void at_send(Sx1Modem *m, unsigned dlci, const char *text)
{
    size_t n = strlen(text);

    for (size_t o = 0; o < n; o += 96) {    /* emux.ini maxframesize 104 */
        mux_send(m, dlci, false, MUX_UIH, (const uint8_t *)text + o, MIN(n - o, (size_t)96));
    }
}

static void at_command(Sx1Modem *m, unsigned dlci, const char *cmd)
{
    const Sx1AtReply *best = NULL;
    GString *out = g_string_new(NULL);

    for (unsigned i = 0; sx1_at_replies && i < sx1_at_replies->len; i++) {
        const Sx1AtReply *e = &g_array_index(sx1_at_replies, Sx1AtReply, i);

        if (!g_ascii_strncasecmp(cmd, e->prefix, strlen(e->prefix)) &&
            (!best || strlen(e->prefix) > strlen(best->prefix))) {
            best = e;
        }
    }
    if (g_ascii_strncasecmp(cmd, "ATE0", 4) == 0) {
        m->at[dlci].quiet_echo = true;
    } else if (g_ascii_strncasecmp(cmd, "ATE1", 4) == 0 || g_ascii_strncasecmp(cmd, "AT&F", 4) == 0) {
        m->at[dlci].quiet_echo = false;
    }
    if (best && best->lines[0]) {
        gchar **l = g_strsplit(best->lines, "|", -1);

        for (unsigned i = 0; l[i]; i++) {
            g_string_append_printf(out, "\r\n%s\r\n", l[i]);
        }
        g_strfreev(l);
    }
    g_string_append_printf(out, "\r\n%s\r\n", best ? best->final : "OK");
    qemu_log_mask(LOG_UNIMP, "sx1-at %u: %s -> %s%s\n", dlci, cmd, best ? best->lines : "",
                  best ? "" : " (no table entry: OK)");
    at_send(m, dlci, out->str);
    g_string_free(out, true);
}

static void at_data(Sx1Modem *m, unsigned dlci, const uint8_t *d, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        char c = d[i];

        if (!m->at[dlci].quiet_echo) {
            char e[2] = { c, 0 };

            at_send(m, dlci, e);
        }
        if (c == '\r') {
            if (m->at[dlci].n) {
                m->at[dlci].line[m->at[dlci].n] = 0;
                at_command(m, dlci, m->at[dlci].line);
                m->at[dlci].n = 0;
            }
        } else if (c != '\n' && m->at[dlci].n < sizeof(m->at[dlci].line) - 1) {
            m->at[dlci].line[m->at[dlci].n++] = c;
        }
    }
}

/*
 * The audio control channel, DLCI 6 (SoundDevice.mda, AMUX::106 [V]). The requests carry the IPC header
 * (type, group, function, status, length) [V: the boot request 00 00 01 00 02 00 + 2 data bytes]. Every
 * request is answered by a 6-byte header [V: SoundDevice reads exactly 6 bytes for each of its 11 commands,
 * 0x502FDBD4.., then takes byte 3 as the status, 0 or 0xFF = OK, 0x502FBB70]; unanswered, its read timed
 * out and MediaServer panicked "DevSound -IpcCom" 2 (critical: the phone restarted when Settings opened).
 */
#define SX1_AUDIO_DLCI 6

static void modem_audio(Sx1Modem *m, const uint8_t *d, unsigned n)
{
    uint8_t r[6] = { 1, 0, 0, 0x00, 0, 0 };    /* type 1 [I], status 0 = OK */

    if (n < 6) {
        return;
    }
    r[1] = d[1];
    r[2] = d[2];
    qemu_log_mask(LOG_UNIMP, "sx1-audio: request %02x %02x (%u data bytes): OK\n", d[1], d[2], n - 6);
    mux_send(m, SX1_AUDIO_DLCI, false, MUX_UIH, r, sizeof(r));
}

static void mux_frame(Sx1Modem *m, const uint8_t *p, unsigned n)
{
    unsigned dlci, ctl, len, hl = 3;

    mux_log("<", p, n);
    if (n < 4) {
        return;
    }
    dlci = p[0] >> 2;
    ctl = p[1];
    len = p[2] >> 1;
    if (!(p[2] & 1)) {
        len |= p[3] << 7;
        hl = 4;
    }
    if (hl + len + 1 > n) {
        qemu_log_mask(LOG_GUEST_ERROR, "sx1-mux: short frame (%u bytes, length %u)\n", n, len);
        return;
    }
    switch (ctl & ~MUX_PF) {
    case MUX_SABM:
    case MUX_DISC:
        mux_send(m, dlci, !getenv("SX1_UA_CR0"), MUX_UA | MUX_PF, NULL, 0);
        break;
    case MUX_UIH:
    case MUX_UI:
        if (dlci == 0) {
            mux_control(m, p + hl, len);
        } else if (dlci == SX1_IPC_DLCI) {
            modem_ipc(m, p + hl, len);
        } else if (dlci >= 1 && dlci <= 3) {
            at_data(m, dlci, p + hl, len);
        } else if (dlci == SX1_AUDIO_DLCI) {
            modem_audio(m, p + hl, len);
        } else if (dlci == 5 && len >= 6) {
            qemu_log_mask(LOG_UNIMP, "sx1-ipc: DLCI 5 from the phone: type %02x %02x %02x status %02x\n",
                          p[hl], p[hl + 1], p[hl + 2], p[hl + 3]);
        }
        break;
    default:
        break;
    }
}

static int modem_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    Sx1Modem *m = CHARDEV_SX1_MODEM(chr);

    for (int i = 0; i < len; i++) {
        uint8_t b = buf[i];

        if (b == MUX_FLAG) {
            if (m->rxn) {
                mux_frame(m, m->rx, m->rxn);
                m->rxn = 0;
            }
        } else if (b == MUX_WAKE && !m->rxn) {
            /* wake-up characters between frames (emux.ini wakeupchar) */
        } else if (m->rxn < sizeof(m->rx)) {
            m->rx[m->rxn++] = b;
        }
    }
    return len;
}

static void modem_init(Object *obj)
{
    Sx1Modem *m = CHARDEV_SX1_MODEM(obj);

    m->tx = g_byte_array_new();
    m->txt = timer_new_ms(QEMU_CLOCK_VIRTUAL, modem_tx_run, m);
    m->indt = timer_new_ms(QEMU_CLOCK_VIRTUAL, modem_ind_run, m);
}

static void modem_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->chr_write = modem_chr_write;
}

static const TypeInfo modem_info = {
    .name = TYPE_CHARDEV_SX1_MODEM,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(Sx1Modem),
    .instance_init = modem_init,
    .class_init = modem_class_init,
};

static void modem_register(void)
{
    type_register_static(&modem_info);
}

type_init(modem_register)

void sx1_modem_set_wake(Chardev *chr, qemu_irq wake)
{
    CHARDEV_SX1_MODEM(chr)->wake = wake;
}

Chardev *sx1_modem_new(void)
{
    Chardev *chr = CHARDEV(object_new(TYPE_CHARDEV_SX1_MODEM));

    /* the UART's chardev property finds it by label in /chardevs */
    chr->label = g_strdup("sx1-modem");
    object_property_add_child(object_get_container("chardevs"), chr->label, OBJECT(chr));
    object_unref(OBJECT(chr));
    return chr;
}

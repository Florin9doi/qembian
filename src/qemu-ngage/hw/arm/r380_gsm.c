/*
 * Ericsson R380: a stand-in for the GSM side of the PDA/GSM link (UART 0 at 0xC0500, interrupt "Uart1" = line 5).
 * The R380's GSM half runs its own firmware, which we do not have; this peer answers the PDA side's link driver
 * (elhdrv.pdd, ROM 0x808B36D0) so that the layers above it (eesp.ldd, eose.dll, ecrlp.csy) can start.
 *
 * Link frames (both directions) [V elhdrv transmit 0x808B3FF8, receive 0x808B40D8]:
 *   payload, then the XOR of the payload bytes, then 0x7E.
 *   payload = [type][len lo][len hi][seq][data...], len = data length + 2; total frame = len + 4 bytes.
 *   The receiver takes the length from the header (0x7E is not an escape-protected flag).
 * Types seen by the PDA's receiver (jump table at 0x808B4168, types 0..0x15):
 *   0x00  ignored (consumed)
 *   0x01  data: delivered upward unless seq equals the last one received (a repeat, answered with 0x06 seq);
 *         acknowledged later from 0x808B3E2C with [06][02][00][last seq]
 *   0x02  hello: no seq check, advances the PDA's transmit sequence and tells the link it is up [I: the same
 *         path as a matching 0x06]
 *   0x06  ack: if seq matches the PDA's transmit sequence, the pending data frame is done
 *   0x15  nak: the PDA resends its pending frame (at most two times)
 *   others: resynchronise (skip bytes up to a 0x01 or 0x06)
 * The PDA sends 02 07 00 00 "Hello" 47 7E repeatedly until it hears from the GSM side [V run]; the peer answers
 * each hello with its own.
 *
 * OSE signals ride in data frames: [dst pid][src pid][signo LE16][data...] [V eose.dll 0x808BCEF4 sends 0x24C8
 * with dst 0x31, src 0x80 (the OSE server); jreq.dll's stubs allocate {signo, data} and wait for a signal list,
 * e.g. 0x809B3EA4: 0x1803 {.., .., arg} -> waits for 0x1804]. The answers come from a reply table in the P910i's
 * format (p910i_gsm_peer.h: reply / unasked / every), -M r380,ose=FILE (src/qemu-ngage/r380-ose-replies.txt);
 * a reply goes to the request's src pid from its dst pid; unasked signals go dst 0 / src 0 [I].
 * Every signal the table does not answer is logged "r380-gsm: UNANSWERED".
 * The time indication 0x18B3 (R380_TIME_IND) and the clock reply 0x034D always carry the host's local time, whatever
 * the table's bytes; the contrast reply 0x17DD the last value 0x17DA set (R380_CONTRAST_*).
 *
 * Env: R380_GSM_LOG=1 logs every link frame both ways ("r380-gsm pda>"/"r380-gsm gsm>").
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "chardev/char.h"
#include "qom/object.h"
#include "r380_gsm.h"
#include "p910i_gsm_peer.h"

#define TYPE_CHARDEV_R380_GSM "chardev-r380-gsm"
OBJECT_DECLARE_SIMPLE_TYPE(R380Gsm, CHARDEV_R380_GSM)

#define T_DATA  0x01
#define T_HELLO 0x02
#define T_ACK   0x06
#define T_NAK   0x15
#define FLAG    0x7E

struct R380Gsm {
    Chardev parent;
    uint8_t rx[4096];
    unsigned rxn;
    GByteArray *tx;
    QEMUTimer *txt;
    bool up;            /* the PDA's hello was answered */
    uint8_t txseq;      /* our data sequence */
    bool log;
    P910Peer table;     /* the OSE reply table (entries only) */
    QEMUTimer *unt;     /* the next unasked signal */
    int64_t up_ms;
    int64_t due[P910_PEER_MAX_ENTRIES];
    int contrast;       /* the last 0x17DA value, -1 before any */
};

static void gsm_log(R380Gsm *g, const char *dir, const uint8_t *p, unsigned n)
{
    if (!g->log) {
        return;
    }
    GString *s = g_string_new(NULL);
    for (unsigned i = 0; i < n; i++) {
        g_string_append_printf(s, " %02x", p[i]);
    }
    qemu_log("r380-gsm %s%s\n", dir, s->str);
    g_string_free(s, true);
}

static void gsm_tx_run(void *opaque)
{
    R380Gsm *g = opaque;
    Chardev *chr = CHARDEV(g);

    while (g->tx->len) {
        int n = MIN(qemu_chr_be_can_write(chr), (int)g->tx->len);
        if (n <= 0) {
            timer_mod(g->txt, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
            return;
        }
        qemu_chr_be_write(chr, g->tx->data, n);
        g_byte_array_remove_range(g->tx, 0, n);
    }
}

size_t r380_gsm_frame(uint8_t *out, uint8_t type, uint8_t seq, const uint8_t *data, size_t n)
{
    uint8_t x = 0;
    size_t len = n + 2, k = 0;

    out[k++] = type;
    out[k++] = len & 0xff;
    out[k++] = len >> 8;
    out[k++] = seq;
    memcpy(out + k, data, n);
    k += n;
    for (size_t i = 0; i < k; i++) {
        x ^= out[i];
    }
    out[k++] = x;
    out[k++] = FLAG;
    return k;
}

static void gsm_send(R380Gsm *g, uint8_t type, uint8_t seq, const uint8_t *data, size_t n)
{
    uint8_t f[sizeof(g->rx) + 6];
    size_t k = r380_gsm_frame(f, type, seq, data, n);

    gsm_log(g, "gsm>", f, k);
    g_byte_array_append(g->tx, f, k);
    /* answer after a short delay, as a separate chip would [I] */
    timer_mod(g->txt, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 2);
}

static uint8_t bcd(unsigned v)
{
    return (v / 10) << 4 | (v % 10);
}

void r380_gsm_time(uint8_t *out, const struct tm *t)
{
    out[0] = bcd(t->tm_year % 100);
    out[1] = bcd(t->tm_mon + 1);
    out[2] = bcd(t->tm_mday);
    out[3] = (t->tm_hour / 10) << 6 | (t->tm_hour % 10) << 2;     /* 24-hour clock: bits 0, 1 clear */
    out[4] = bcd(t->tm_min);
    out[5] = bcd(t->tm_sec);
    out[6] = 0;
}

static void gsm_send_signal(R380Gsm *g, uint8_t dst, uint8_t src, uint16_t signo, const uint8_t *d, size_t n)
{
    uint8_t b[4 + P910_PEER_MAX_DATA];

    b[0] = dst;
    b[1] = src;
    b[2] = signo & 0xff;
    b[3] = signo >> 8;
    memcpy(b + 4, d, n);
    if (r380_gsm_is_time(signo) && n >= 7) {
        time_t now = time(NULL);
        struct tm t;
        localtime_r(&now, &t);
        r380_gsm_time(b + 4, &t);
    }
    if (signo == R380_CONTRAST_REPLY && n >= 1 && g->contrast >= 0) {
        b[4] = g->contrast;
    }
    g->txseq = g->txseq == 0xfe ? 1 : g->txseq + 1;     /* never 0xFF: the PDA's "nothing received yet" [I] */
    gsm_send(g, T_DATA, g->txseq, b, n + 4);
}

const P910PeerEntry *r380_gsm_lookup(const P910Peer *t, uint16_t signo, const uint8_t *d, size_t n)
{
    const P910PeerEntry *any = NULL;

    for (unsigned i = 0; i < t->n; i++) {
        const P910PeerEntry *e = &t->e[i];
        if (e->unasked || e->signo != signo) {
            continue;
        }
        if (e->sub >= 0 && n && d[0] == e->sub) {
            return e;
        }
        if (e->sub < 0 && !any) {
            any = e;
        }
    }
    return any;
}

static void gsm_signal(R380Gsm *g, const uint8_t *p, size_t n)
{
    if (n < 4) {
        qemu_log("r380-gsm: short signal (%zu bytes)\n", n);
        return;
    }
    uint8_t dst = p[0], src = p[1];
    uint16_t signo = p[2] | p[3] << 8;
    const P910PeerEntry *e = r380_gsm_lookup(&g->table, signo, p + 4, n - 4);
    GString *s = g_string_new(NULL);

    for (size_t i = 4; i < n; i++) {
        g_string_append_printf(s, " %02X", p[i]);
    }
    qemu_log("r380-gsm: %02X -> %02X signal %04X {%s }%s\n", src, dst, signo, s->str,
             e ? "" : " UNANSWERED");
    g_string_free(s, true);
    if (signo == R380_CONTRAST_SET && n > 4) {
        g->contrast = p[4];
    }
    if (e) {
        qemu_log("r380-gsm: reply %04X to %02X\n", e->rsigno, src);
        gsm_send_signal(g, src, dst, e->rsigno, e->data, e->len);
    }
}

static void gsm_unasked_tick(void *opaque)
{
    R380Gsm *g = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL), next = INT64_MAX;

    for (unsigned i = 0; i < g->table.n; i++) {
        P910PeerEntry *e = &g->table.e[i];
        if (!e->unasked || g->due[i] < 0) {
            continue;
        }
        if (g->due[i] <= now) {
            qemu_log("r380-gsm: unasked signal %04X\n", e->rsigno);
            gsm_send_signal(g, 0, 0, e->rsigno, e->data, e->len);
            g->due[i] = e->period ? now + e->period : -1;
        }
        if (g->due[i] >= 0 && g->due[i] < next) {
            next = g->due[i];
        }
    }
    if (next != INT64_MAX) {
        timer_mod(g->unt, next);
    }
}

static void gsm_frame(R380Gsm *g, const uint8_t *p, unsigned n)
{
    uint8_t type = p[0], seq = p[3];

    gsm_log(g, "pda>", p, n);
    switch (type) {
    case T_HELLO: {
        static const uint8_t hello[] = "Hello";
        gsm_send(g, T_HELLO, 0, hello, 5);
        if (!g->up) {
            g->up = true;
            g->up_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
            qemu_log("r380-gsm: link up\n");
            for (unsigned i = 0; i < g->table.n; i++) {
                g->due[i] = g->table.e[i].unasked ? g->up_ms + g->table.e[i].ms : -1;
            }
            gsm_unasked_tick(g);
        }
        break;
    }
    case T_DATA:
        gsm_send(g, T_ACK, seq, NULL, 0);
        gsm_signal(g, p + 4, n - 6);
        break;
    default:
        break;
    }
}

int r380_gsm_scan(const uint8_t *p, unsigned n, unsigned *used)
{
    /* returns 1 with *used = the frame's length, 0 for "need more", -1 to drop one byte (no frame here) */
    if (n < 3) {
        return 0;
    }
    unsigned len = p[1] | p[2] << 8;
    if (len < 2 || len + 4 > 4096) {
        return -1;
    }
    if (n < len + 4) {
        return 0;
    }
    uint8_t x = 0;
    for (unsigned i = 0; i < len + 2; i++) {
        x ^= p[i];
    }
    if (x != p[len + 2] || p[len + 3] != FLAG) {
        return -1;
    }
    *used = len + 4;
    return 1;
}

static int gsm_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    R380Gsm *g = CHARDEV_R380_GSM(chr);

    for (int i = 0; i < len; i++) {
        if (g->rxn < sizeof(g->rx)) {
            g->rx[g->rxn++] = buf[i];
        }
        for (;;) {
            unsigned used = 0;
            int r = r380_gsm_scan(g->rx, g->rxn, &used);
            if (r == 0) {
                break;
            }
            if (r > 0) {
                gsm_frame(g, g->rx, used);
            } else {
                gsm_log(g, "pda? drop", g->rx, 1);
                used = 1;
            }
            memmove(g->rx, g->rx + used, g->rxn - used);
            g->rxn -= used;
        }
    }
    return len;
}

static void gsm_init(Object *obj)
{
    R380Gsm *g = CHARDEV_R380_GSM(obj);

    g->tx = g_byte_array_new();
    g->txt = timer_new_ms(QEMU_CLOCK_VIRTUAL, gsm_tx_run, g);
    g->log = getenv("R380_GSM_LOG") != NULL;
    g->contrast = -1;
    g->unt = timer_new_ms(QEMU_CLOCK_VIRTUAL, gsm_unasked_tick, g);
}

static void gsm_class_init(ObjectClass *oc, const void *data)
{
    CHARDEV_CLASS(oc)->chr_write = gsm_chr_write;
}

static const TypeInfo gsm_info = {
    .name = TYPE_CHARDEV_R380_GSM,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(R380Gsm),
    .instance_init = gsm_init,
    .class_init = gsm_class_init,
};

static void gsm_register(void)
{
    type_register_static(&gsm_info);
}

type_init(gsm_register)

Chardev *r380_gsm_new(const char *table)
{
    Chardev *chr = CHARDEV(object_new(TYPE_CHARDEV_R380_GSM));
    R380Gsm *g = CHARDEV_R380_GSM(chr);

    if (table) {
        g_autofree gchar *text = NULL;
        int bad = 0;

        if (!g_file_get_contents(table, &text, NULL, NULL) || p910_peer_load(&g->table, text, &bad) < 0) {
            error_report("r380: OSE reply table %s: line %d", table, bad);
            exit(1);
        }
    }

    chr->label = g_strdup("r380-gsm");
    object_property_add_child(object_get_container("chardevs"), chr->label, OBJECT(chr));
    object_unref(OBJECT(chr));
    return chr;
}

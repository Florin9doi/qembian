/*
 * Nokia 9110 / 9110i: a stand-in for the phone side (CMT) on the PDA's COM2. docs/devices/nokia-9110/bring-up.md
 * "CMT link". GEOS's CMT driver (the DA4C segment of the running system) talks to the CMT in FBUS-like frames:
 *
 *   1E dst src type len_hi len_lo  payload[len]  [00 pad if len is odd]  xor_even xor_odd
 *
 * xor_even is the XOR of the bytes at even offsets from the 1E, xor_odd of those at odd offsets [V: GEOS's
 * frames]. GEOS is 28h, the CMT 00h [V: GEOS sends "1E 00 28"]. The payload's last byte is the sequence byte
 * (40h | n, bit 7 = "no ACK wanted" [I: the receive dispatcher DA4C:1024]), the one before it the number of
 * frames still to come of this message (1 = the last). Every frame but an ACK is answered with an ACK: type 7Fh,
 * payload { type, seq & 7 } [I: the FBUS ACK; GEOS stops repeating]. 0x55 bytes between frames are sync.
 *
 * Every frame either way is logged ("n9110-cmt", -d unimp).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "chardev/char.h"
#include "chardev/char-fe.h"

Chardev *n9110_cmt_new(void);    /* used by nokia9110.c (no header: the build copies only nokia9*.c) */

#define TYPE_CHARDEV_N9110_CMT "chardev-n9110-cmt"
OBJECT_DECLARE_SIMPLE_TYPE(N9110Cmt, CHARDEV_N9110_CMT)

#define FB_START    0x1e
#define FB_SYNC     0x55
#define FB_ACK      0x7f
#define ADDR_CMT    0x00
#define ADDR_PDA    0x28

struct N9110Cmt {
    Chardev parent;
    uint8_t rx[1024];           /* the frame being received */
    unsigned rxn;
    GByteArray *tx;             /* bytes to GEOS */
    QEMUTimer *txt;
    uint8_t seq;                /* our next sequence number, low 3 bits */
};

static void cmt_log(const char *dir, const uint8_t *p, unsigned n)
{
    GString *s = g_string_new(NULL);

    for (unsigned i = 0; i < n; i++) {
        g_string_append_printf(s, " %02x", p[i]);
    }
    qemu_log_mask(LOG_UNIMP, "n9110-cmt %s%s\n", dir, s->str);
    g_string_free(s, true);
}

/* ---- to GEOS --------------------------------------------------------------------------------- */

static void cmt_tx_run(void *opaque)
{
    N9110Cmt *m = opaque;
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

static void cmt_send(N9110Cmt *m, uint8_t type, const uint8_t *data, unsigned n)
{
    uint8_t f[sizeof(m->rx)];
    unsigned fl = 0;
    uint8_t x0 = 0, x1 = 0;

    assert(n + 9 <= sizeof(f));
    f[fl++] = FB_START;
    f[fl++] = ADDR_PDA;
    f[fl++] = ADDR_CMT;
    f[fl++] = type;
    f[fl++] = n >> 8;
    f[fl++] = n;
    memcpy(f + fl, data, n);
    fl += n;
    if (n & 1) {
        f[fl++] = 0;
    }
    for (unsigned i = 0; i < fl; i++) {
        if (i & 1) {
            x1 ^= f[i];
        } else {
            x0 ^= f[i];
        }
    }
    f[fl++] = x0;
    f[fl++] = x1;
    cmt_log(">", f, fl);
    g_byte_array_append(m->tx, f, fl);
    if (!timer_pending(m->txt)) {
        timer_mod(m->txt, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
    }
}

/* ---- from GEOS ------------------------------------------------------------------------------- */

static void cmt_frame(N9110Cmt *m, const uint8_t *f, unsigned fl)
{
    unsigned n = f[4] << 8 | f[5];
    const uint8_t *p = f + 6;
    uint8_t type = f[3];

    cmt_log("<", f, fl);
    if (type == FB_ACK || n < 2) {
        return;
    }
    if (!(p[n - 1] & 0x80)) {
        cmt_send(m, FB_ACK, (const uint8_t[]){ type, p[n - 1] & 7 }, 2);
    }
}

static int cmt_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    N9110Cmt *m = CHARDEV_N9110_CMT(chr);

    for (int i = 0; i < len; i++) {
        uint8_t b = buf[i];

        if (!m->rxn && b != FB_START) {
            continue;                       /* sync bytes and noise between frames */
        }
        if (m->rxn >= sizeof(m->rx)) {
            m->rxn = 0;
            continue;
        }
        m->rx[m->rxn++] = b;
        if (m->rxn >= 6) {
            unsigned n = m->rx[4] << 8 | m->rx[5];
            unsigned fl = 6 + n + (n & 1) + 2;

            if (fl > sizeof(m->rx)) {
                m->rxn = 0;
            } else if (m->rxn == fl) {
                uint8_t x0 = 0, x1 = 0;

                for (unsigned j = 0; j < fl - 2; j++) {
                    if (j & 1) {
                        x1 ^= m->rx[j];
                    } else {
                        x0 ^= m->rx[j];
                    }
                }
                if (x0 == m->rx[fl - 2] && x1 == m->rx[fl - 1]) {
                    cmt_frame(m, m->rx, fl);
                } else {
                    cmt_log("< bad checksum", m->rx, fl);
                }
                m->rxn = 0;
            }
        }
    }
    return len;
}

static void cmt_init(Object *obj)
{
    N9110Cmt *m = CHARDEV_N9110_CMT(obj);

    m->tx = g_byte_array_new();
    m->txt = timer_new_ms(QEMU_CLOCK_VIRTUAL, cmt_tx_run, m);
}

static void cmt_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->chr_write = cmt_chr_write;
}

static const TypeInfo cmt_info = {
    .name = TYPE_CHARDEV_N9110_CMT,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(N9110Cmt),
    .instance_init = cmt_init,
    .class_init = cmt_class_init,
};

static void cmt_register(void)
{
    type_register_static(&cmt_info);
}

type_init(cmt_register)

Chardev *n9110_cmt_new(void)
{
    Chardev *chr = CHARDEV(object_new(TYPE_CHARDEV_N9110_CMT));

    /* the UART's chardev property finds it by label in /chardevs */
    chr->label = g_strdup("n9110-cmt");
    object_property_add_child(object_get_container("chardevs"), chr->label, OBJECT(chr));
    object_unref(OBJECT(chr));
    return chr;
}

/*
 * Siemens SX1 modem peer: the parts without QEMU state (siemens_sx1_modem.c uses them; host unit test
 * tests/sx1_modem_test.c): the 07.10 frame check, the DSY IPC reply-table line, the clock reply.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "siemens_sx1_ipc.h"

/* ---- FCS (07.10 annex B: CRC-8, polynomial x^8+x^2+x+1 reflected) ----------------------------- */

static uint8_t mux_crc_table[256];

static void mux_crc_init(void)
{
    for (unsigned i = 0; i < 256; i++) {
        uint8_t c = i;

        for (int k = 0; k < 8; k++) {
            c = (c & 1) ? (c >> 1) ^ 0xe0 : c >> 1;
        }
        mux_crc_table[i] = c;
    }
}

uint8_t sx1_mux_fcs(const uint8_t *p, unsigned n)
{
    uint8_t fcs = 0xff;

    if (!mux_crc_table[1]) {
        mux_crc_init();
    }

    for (unsigned i = 0; i < n; i++) {
        fcs = mux_crc_table[fcs ^ p[i]];
    }
    return 0xff - fcs;
}

/*
 * The modem's clock as the DSY reads it (request 09 03, parser 0x5069FBA0 [V]): seconds, minutes, hours,
 * day of month (1..), month (1..), year, and a seventh field it skips [I: day of week], u16 LE each.
 * Taken from QEMU's -rtc clock.
 */
void sx1_modem_time_data(const struct tm *t, uint8_t *d)
{
    unsigned v[7] = { t->tm_sec, t->tm_min, t->tm_hour, t->tm_mday, t->tm_mon + 1,
                      t->tm_year + 1900, t->tm_wday };

    for (int i = 0; i < 7; i++) {
        d[2 * i] = v[i];
        d[2 * i + 1] = v[i] >> 8;
    }
}

bool sx1_modem_time_parse(const uint8_t *d, unsigned n, int64_t *secs)
{
    unsigned v[6];
    struct tm t = { 0 };

    if (n < 12) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        v[i] = d[2 * i] | d[2 * i + 1] << 8;
    }
    if (v[0] > 59 || v[1] > 59 || v[2] > 23 || v[3] < 1 || v[3] > 31 || v[4] < 1 || v[4] > 12 ||
        v[5] < 1980 || v[5] > 2099) {
        return false;
    }
    t.tm_sec = v[0];
    t.tm_min = v[1];
    t.tm_hour = v[2];
    t.tm_mday = v[3];
    t.tm_mon = v[4] - 1;
    t.tm_year = v[5] - 1900;
    *secs = timegm(&t);
    return true;
}

int sx1_modem_parse_reply(const char *line, uint8_t *group, uint8_t *func, uint8_t *status,
                          uint8_t *data, unsigned max)
{
    const char *p = line;
    char *e;
    unsigned v[3], nv = 0;
    int n = 0;

    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (strncmp(p, "reply", 5) != 0) {
        return -1;
    }
    p += 5;
    while (nv < 3) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p || *p == ':' || *p == '#' || *p == '\n') {
            break;
        }
        v[nv++] = strtoul(p, &e, 16);
        if (e == p) {
            return -1;
        }
        p = e;
    }
    if (nv < 2) {
        return -1;
    }
    *group = v[0];
    *func = v[1];
    *status = nv == 3 ? v[2] : 0x30;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p == ':') {
        p++;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strncmp(p, "time", 4) == 0) {
            return SX1_REPLY_TIME;
        }
        for (;;) {
            unsigned long b;

            while (*p == ' ' || *p == '\t') {
                p++;
            }
            if (!*p || *p == '#' || *p == '\n') {
                break;
            }
            b = strtoul(p, &e, 16);
            if (e == p || b > 0xff || (unsigned)n >= max) {
                return -1;
            }
            data[n++] = b;
            p = e;
        }
    }
    return n;
}


/*
 * An indication line "ind GROUP FUNC [: DATA...] [@MS] [dlci=N]" (hex bytes, MS decimal, DLCI default 5):
 * the modem sends it MS ms after the DSY's first IPC request. Returns the data length, or -1 when the
 * line is not an indication.
 */
int sx1_modem_parse_ind(const char *line, uint8_t *group, uint8_t *func, uint8_t *data, unsigned max,
                        unsigned *ms, unsigned *dlci)
{
    const char *p = line;
    char *e;
    int n = 0;

    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (strncmp(p, "ind ", 4) != 0) {
        return -1;
    }
    p += 4;
    *group = strtoul(p, &e, 16);
    *func = strtoul(e, &e, 16);
    p = e;
    while (*p == ' ') {
        p++;
    }
    if (*p == ':') {
        p++;
        for (;;) {
            while (*p == ' ') {
                p++;
            }
            if (!*p || *p == '@' || *p == '#' || (unsigned)n >= max) {
                break;
            }
            data[n++] = strtoul(p, &e, 16);
            if (e == p) {
                n--;
                break;
            }
            p = e;
        }
    }
    *ms = 0;
    *dlci = 5;
    if (*p == '@') {
        *ms = strtoul(p + 1, &e, 10);
        p = e;
    }
    while (*p == ' ') {
        p++;
    }
    if (strncmp(p, "dlci=", 5) == 0) {
        *dlci = strtoul(p + 5, NULL, 10);
    }
    return n;
}

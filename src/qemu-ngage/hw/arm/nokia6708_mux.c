/*
 * Nokia 6708 modem peer, the parts without QEMU objects (host unit test: tests/n6708_modem_test.c): the GSM 07.10
 * advanced-option frame (FCS, escapes) and the AT answer table. nokia6708_modem.c is the chardev around them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "nokia6708_mux.h"

#define MUX_FLAG   0x7e
#define MUX_ESC    0x7d

/*
 * The modem's AT answers: the response lines before the final result (| separated) and the final result
 * ("" = OK). [I] each: what a GSM modem of the time answers; the phone's parser decides what it needs.
 */
static const struct { const char *prefix, *lines, *final; } n6708_at[] = {
    { "AT+CMUX", "", "" },
    { "AT+CGMI", "BenQ", "" },
    { "AT+CGMM", "6708", "" },
    { "AT+CGMR", "KONB2A133014", "" },
    { "AT+CGSN", "350000000000006", "" },
    { "AT+CPIN?", "+CPIN: READY", "" },
    { "AT+CSQ", "+CSQ: 20,99", "" },
    { "AT+COPS?", "+COPS: 0,0,\"qembian\"", "" },
    { "AT+CFUN?", "+CFUN: 1", "" },
    { "AT+CIMI", "001010000000001", "" },
    { "AT+CBC", "+CBC: 0,80", "" },
    /* QG2.TSY's start-up after the network selection [V: its AT lines; the reply prefixes it parses, QG2.TSY
     * strings 0x51DBB1E4..0x51DBD420]; the values [I] */
    { "AT+CPMS?", "+CPMS: \"SM\",0,20,\"SM\",0,20,\"SM\",0,20", "" },
    { "AT+CACM?", "+CACM: \"000000\"", "" },
    { "AT+CAMM?", "+CAMM: \"000000\"", "" },
    { "AT+CPUC?", "+CPUC: \"\",\"\"", "" },
};

/* The operator in the three +COPS formats (the test network 001 01, as +CREG's "0001" area) [I] */
static const char *const n6708_operator[3] = { "qembian", "qembian", "00101" };

/* FCS (07.10 annex B: CRC-8, x^8+x^2+x+1 reflected), over address and control in the advanced option */
uint8_t n6708_mux_fcs(const uint8_t *p, unsigned n)
{
    static uint8_t table[256];
    uint8_t fcs = 0xff;

    if (!table[1]) {
        for (unsigned i = 0; i < 256; i++) {
            uint8_t c = i;

            for (int k = 0; k < 8; k++) {
                c = (c & 1) ? (c >> 1) ^ 0xe0 : c >> 1;
            }
            table[i] = c;
        }
    }
    for (unsigned i = 0; i < n; i++) {
        fcs = table[fcs ^ p[i]];
    }
    return 0xff - fcs;
}

static void put_escaped(GByteArray *out, uint8_t b)
{
    if (b == MUX_FLAG || b == MUX_ESC) {
        g_byte_array_append(out, (const uint8_t[]){ MUX_ESC, b ^ 0x20 }, 2);
    } else {
        g_byte_array_append(out, &b, 1);
    }
}

/* One frame (advanced option): flag, address, control, data, FCS, flag. The modem is the responder: its
 * commands carry C/R = 0, its responses C/R = 1 (07.10 5.2.1.2) [I: as the SX1's]. */
size_t n6708_mux_frame(GByteArray *out, unsigned dlci, bool cr, uint8_t ctl, const uint8_t *data, unsigned n)
{
    uint8_t h[2] = { (dlci << 2) | (cr << 1) | 1, ctl };
    guint start = out->len;

    g_byte_array_append(out, (const uint8_t[]){ MUX_FLAG }, 1);
    put_escaped(out, h[0]);
    put_escaped(out, h[1]);
    for (unsigned i = 0; i < n; i++) {
        put_escaped(out, data[i]);
    }
    put_escaped(out, n6708_mux_fcs(h, 2));
    g_byte_array_append(out, (const uint8_t[]){ MUX_FLAG }, 1);
    return out->len - start;
}

const char *n6708_at_lookup(const char *cmd, const char **final)
{
    int best = -1;
    size_t bestn = 0;

    for (unsigned i = 0; i < G_N_ELEMENTS(n6708_at); i++) {
        size_t n = strlen(n6708_at[i].prefix);

        if (n > bestn && g_ascii_strncasecmp(cmd, n6708_at[i].prefix, n) == 0) {
            best = i;
            bestn = n;
        }
    }
    *final = best >= 0 && n6708_at[best].final[0] ? n6708_at[best].final : "OK";
    return best >= 0 ? n6708_at[best].lines : "";
}


/*
 * QG2.TSY's network selection (its state machine at 0x51DB5F98, state at +0x24) sends "AT$GLED=1,1,3000;+COPS=0",
 * pauses 60 ms (state 6), then sends a bare CR (state 7, the empty literal 0x51DBF704) and wants a result within
 * 5 s: a time-out there fails the request (and once completed a null handle: Etel Fault 11) [V: trace, code].
 * [inferred] the modem answers an empty command line with OK, as V.250 modems that take "AT" alone do.
 */
bool n6708_at_feed(char *line, unsigned *n, size_t cap, char c)
{
    if (c == '\r' || c == '\n') {
        if (*n == 0 && c == '\n') {
            return false;
        }
        line[*n] = 0;
        *n = 0;
        return true;
    }
    if (*n < cap - 1) {
        line[(*n)++] = c;
    }
    return false;
}

/* Phonebooks: the emergency numbers (EN) the TSY reads at start-up (+CPBS="EN", +CPBS?, +CPBR=1,<n>); SIM (SM)
 * empty [I] */
static const char *const n6708_en[] = { "112", "911" };

/* +CRSM (27.007 8.18): <command>,<fileid>[,<P1>,<P2>,<P3>]. READ BINARY (176) and GET RESPONSE (192) of EF_SPN
 * (6F46: display condition, then "qembian" padded with FF, 17 bytes); every other file is absent: 94 04 [I], as on a
 * SIM without CPHS (QG2.TSY asks the CPHS files 6F13, 6F14, 6F17, 6F18 first) */
static const char *at_crsm(const char *args, char *buf, size_t cap)
{
    int cmd = 0, file = 0;

    sscanf(args, "%d,%d", &cmd, &file);
    if (file == 0x6f46 && cmd == 176) {
        snprintf(buf, cap, "+CRSM: 144,0,\"0071656D6269616EFFFFFFFFFFFFFFFFFF\"");
    } else if (file == 0x6f46 && cmd == 192) {   /* size 17, EF, transparent, read always [I] */
        snprintf(buf, cap, "+CRSM: 144,0,\"000000116F46040000FF4401020000\"");
    } else {
        snprintf(buf, cap, "+CRSM: 148,4");
    }
    return buf;
}

/* One command of a chained line ("AT" + part): settings (+COPS=3, +CREG=, +CGREG=, +CPBS=) and the answers that
 * depend on them from the state, the rest from the table */
static const char *at_part(N6708AtState *st, const char *cmd, const char **final, char *buf, size_t cap)
{
    const char *stor = st->cpbs[0] ? st->cpbs : "SM";

    *final = "OK";
    if (g_ascii_strncasecmp(cmd, "AT+CREG=", 8) == 0) {
        st->creg_n = atoi(cmd + 8);
        return "";
    }
    if (g_ascii_strncasecmp(cmd, "AT+CGREG=", 9) == 0) {
        st->cgreg_n = atoi(cmd + 9);
        return "";
    }
    if (g_ascii_strcasecmp(cmd, "AT+CREG?") == 0) {     /* registered, home, the area +CREG reports */
        snprintf(buf, cap, st->creg_n == 2 ? "+CREG: 2,1,\"0001\",\"0001\"" : "+CREG: %d,1", st->creg_n);
        return buf;
    }
    if (g_ascii_strcasecmp(cmd, "AT+CGREG?") == 0) {    /* GPRS not registered, not searching [I] */
        snprintf(buf, cap, "+CGREG: %d,0", st->cgreg_n);
        return buf;
    }
    if (g_ascii_strncasecmp(cmd, "AT+CLCK=\"", 9) == 0 && g_str_has_suffix(cmd, "\",2")) {
        return "+CLCK: 0";                              /* every facility lock off (status query, mode 2) [I] */
    }
    if (g_ascii_strncasecmp(cmd, "AT+CPBS=\"", 9) == 0 && strlen(cmd) == 12 && cmd[11] == '"') {
        memcpy(st->cpbs, cmd + 9, 2);
        st->cpbs[2] = 0;
        return "";
    }
    if (g_ascii_strcasecmp(cmd, "AT+CPBS?") == 0) {
        bool en = g_ascii_strcasecmp(stor, "EN") == 0;

        snprintf(buf, cap, "+CPBS: \"%s\",%d,%d", stor, en ? (int)G_N_ELEMENTS(n6708_en) : 0,
                 en ? (int)G_N_ELEMENTS(n6708_en) : 100);
        return buf;
    }
    if (g_ascii_strncasecmp(cmd, "AT+CPBR=", 8) == 0 && cmd[8] != '?') {
        int a = 0, b = 0;
        GString *r = g_string_new(NULL);

        if (sscanf(cmd + 8, "%d,%d", &a, &b) < 2) {
            b = a;
        }
        for (int i = MAX(a, 1); g_ascii_strcasecmp(stor, "EN") == 0 && i <= b
             && i <= (int)G_N_ELEMENTS(n6708_en); i++) {
            g_string_append_printf(r, "%s+CPBR: %d,\"%s\",129,\"\"", r->len ? "|" : "", i, n6708_en[i - 1]);
        }
        g_strlcpy(buf, r->str, cap);
        g_string_free(r, true);
        return buf;
    }
    if (g_ascii_strncasecmp(cmd, "AT+CRSM=", 8) == 0) {
        return at_crsm(cmd + 8, buf, cap);
    }
    if (g_ascii_strcasecmp(cmd, "AT+CAOC") == 0 || g_ascii_strcasecmp(cmd, "AT+CAOC=0") == 0) {
        return "+CAOC: \"000000\"";
    }
    if (g_ascii_strncasecmp(cmd, "AT+COPS=3,", 10) == 0) {
        int f = atoi(cmd + 10);

        if (f < 0 || f > 2) {
            *final = "ERROR";
        } else {
            st->cops_format = f;
        }
        return "";
    }
    if (g_ascii_strcasecmp(cmd, "AT+COPS?") == 0) {
        snprintf(buf, cap, "+COPS: 0,%d,\"%s\"", st->cops_format, n6708_operator[st->cops_format]);
        return buf;
    }
    return n6708_at_lookup(cmd, final);
}

char *n6708_at_reply(N6708AtState *st, const char *cmd, const char **final)
{
    GString *lines = g_string_new(NULL);
    GString *part = g_string_new(NULL);
    char buf[256];
    bool quoted = false;
    const char *p = cmd;

    *final = "OK";
    if (g_ascii_strncasecmp(cmd, "AT", 2) != 0) {      /* "" (a bare CR) and anything else: one part */
        const char *l = at_part(st, cmd, final, buf, sizeof(buf));

        g_string_free(part, true);
        g_string_append(lines, l);
        return g_string_free(lines, false);
    }
    p += 2;
    for (;;) {
        if (*p == '"') {
            quoted = !quoted;
        }
        if (*p == 0 || (*p == ';' && !quoted)) {
            g_autofree char *one = g_strdup_printf("AT%s", part->str);     /* "ATE0Q0V1;%CPI=2" -> AT%CPI=2 */
            const char *l = at_part(st, one, final, buf, sizeof(buf));

            if (l[0]) {
                g_string_append_printf(lines, "%s%s", lines->len ? "|" : "", l);
            }
            if (strcmp(*final, "OK") != 0 || *p == 0) {
                break;
            }
            g_string_truncate(part, 0);
        } else {
            g_string_append_c(part, *p);
        }
        p++;
    }
    g_string_free(part, true);
    return g_string_free(lines, false);
}

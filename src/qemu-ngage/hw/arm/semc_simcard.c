/*
 * Scripted GSM SIM card (ISO 7816-3 T=0, GSM 11.11 commands and file system), shared by the SEMC phone boards:
 * the board's SIM interface model passes bytes from the phone (simcard_rx) and power/reset (simcard_power),
 * and receives the card's bytes through the SimcardSend callback. Moved out of k750i_sim.c (2026-11-18);
 * the card description there still applies:
 *
 * Card: ATR 3B 02 14 50 (direct convention, T=0 implicit, no TA1 -> no PPS) [I: minimal valid ATR]; PPS
 * requests are echoed. Class A0 only (GSM 11.11); class 00 (UICC/USIM) is refused with 6E 00 so the phone
 * stays with GSM. Files: table sim_files[] below; EF contents can be overridden and are saved with the
 * board's state file (text: "3F00/7F20/6F07 0849...", one EF per line); state "none" removes the card.
 * Log (-d unimp): "PREFIX > command < response" per APDU.
 *
 * GPL v2 or later.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "semc_simcard.h"

/* ---------------------------------------------------------------- card: file system ---- */

enum { MF = 1, DF = 2, EF = 4 };
enum { TRANSP = 0, LINEAR = 1, CYCLIC = 3 };
/* access conditions (GSM 11.11 9.3): 0 ALW, 1 CHV1, 2 CHV2, 4 ADM, F NEV */
#define AC(read, update, incr, rehab, inval) { (read) << 4 | (update), (incr) << 4, (rehab) << 4 | (inval) }

typedef struct SimFile {
    const char *name;
    uint16_t parent, fid;
    uint8_t type, structure;
    uint16_t size;              /* transparent: bytes; record files: record length * records */
    uint8_t reclen;
    uint8_t ac[3];
    const char *init;           /* initial contents (hex, spaces allowed); the rest is FF */
} SimFile;

/*
 * The card. IMSI 001 01 0123456789 (test network MCC 001 MNC 01). Service table (6F38): 1 CHV1 disable,
 * 2 ADN, 4 SMS, 7 PLMN selector, 9 MSISDN, 12 SMSP, 17 SPN; no AoC, no FDN, no SIM toolkit, no GPRS files.
 */
static const SimFile sim_files[] = {
    /* name        parent  fid     type   struct  size   rlen  access         contents */
    { "MF",        0,      0x3F00, MF,    0,      0,     0,    AC(0,0,0,0,0), NULL },
    { "ICCID",     0x3F00, 0x2FE2, EF,    TRANSP, 10,    0,    AC(0,15,15,4,4), "98 10 14 30 32 54 76 98 10 F0" },
    { "ELP",       0x3F00, 0x2F05, EF,    TRANSP, 4,     0,    AC(0,1,15,4,4), "65 6E FF FF" },     /* "en" */
    { "TELECOM",   0x3F00, 0x7F10, DF,    0,      0,     0,    AC(0,0,0,0,0), NULL },
    { "ADN",       0x7F10, 0x6F3A, EF,    LINEAR, 30 * 20, 30, AC(1,1,15,2,2), NULL },
    { "SMS",       0x7F10, 0x6F3C, EF,    LINEAR, 176 * 10, 176, AC(1,1,15,4,4), NULL },  /* records start 00 (free) */
    { "MSISDN",    0x7F10, 0x6F40, EF,    LINEAR, 28 * 2, 28,  AC(1,1,15,4,4), NULL },
    { "SMSP",      0x7F10, 0x6F42, EF,    LINEAR, 40 * 1, 40,  AC(1,1,15,4,4), NULL },
    { "SMSS",      0x7F10, 0x6F43, EF,    TRANSP, 2,     0,    AC(1,1,15,4,4), "FF FF" },
    { "GSM",       0x3F00, 0x7F20, DF,    0,      0,     0,    AC(0,0,0,0,0), NULL },
    { "LP",        0x7F20, 0x6F05, EF,    TRANSP, 4,     0,    AC(0,1,15,4,4), "01 FF FF FF" },     /* English */
    { "IMSI",      0x7F20, 0x6F07, EF,    TRANSP, 9,     0,    AC(1,4,15,4,4), "08 09 10 10 10 32 54 76 98" },
    { "Kc",        0x7F20, 0x6F20, EF,    TRANSP, 9,     0,    AC(1,1,15,4,4), "FF FF FF FF FF FF FF FF 07" },
    { "PLMNsel",   0x7F20, 0x6F30, EF,    TRANSP, 24,    0,    AC(1,1,15,4,4), NULL },
    { "HPLMN",     0x7F20, 0x6F31, EF,    TRANSP, 1,     0,    AC(1,4,15,4,4), "00" },
    { "SST",       0x7F20, 0x6F38, EF,    TRANSP, 5,     0,    AC(1,4,15,4,4), "CF 30 C3 00 03" },
    { "SPN",       0x7F20, 0x6F46, EF,    TRANSP, 17,    0,    AC(0,4,15,4,4), "00 51 45 4D 55" },  /* "QEMU" */
    { "BCCH",      0x7F20, 0x6F74, EF,    TRANSP, 16,    0,    AC(1,1,15,4,4), NULL },
    { "ACC",       0x7F20, 0x6F78, EF,    TRANSP, 2,     0,    AC(1,4,15,4,4), "00 01" },
    { "FPLMN",     0x7F20, 0x6F7B, EF,    TRANSP, 12,    0,    AC(1,1,15,4,4), NULL },
    { "LOCI",      0x7F20, 0x6F7E, EF,    TRANSP, 11,    0,    AC(1,1,15,4,4), "FF FF FF FF 00 F1 10 FF FE FF 01" },
    { "AD",        0x7F20, 0x6FAD, EF,    TRANSP, 4,     0,    AC(0,4,15,4,4), "00 00 00 02" },
    { "PHASE",     0x7F20, 0x6FAE, EF,    TRANSP, 1,     0,    AC(0,4,15,4,4), "02" },
};
#define NFILES ARRAY_SIZE(sim_files)

static uint8_t *file_data[NFILES];
static char *sim_state_path;
static bool sim_present = true;
static SimcardSend card_out;        /* the interface: bytes from the card toward the phone */
static const char *card_prefix = "sim";

/* ---------------------------------------------------------------- card: state ---- */

static const uint8_t atr[] = { 0x3B, 0x02, 0x14, 0x50 };
static const char chv1[8] = "0000\xFF\xFF\xFF\xFF", chv2[8] = "0000\xFF\xFF\xFF\xFF";

static struct {
    bool on;
    bool after_atr;             /* the next byte may start a PPS */
    int cur_df, cur_ef;         /* file indexes; cur_ef -1 = a DF is selected */
    int rec;                    /* current record (1-based, 0 = none) */
    bool chv1_enabled, chv1_ok;
    uint8_t hdr[5];
    int nhdr;
    uint8_t data[256];
    int ndata, need;            /* command data expected after the procedure byte */
    bool pps;
    uint8_t resp[40];           /* GET RESPONSE buffer */
    int nresp;
    char line[1200];            /* APDU log line */
} card;

static int hexval(char c)
{
    return g_ascii_isxdigit(c) ? g_ascii_xdigit_value(c) : -1;
}

/* parse hex into buf (max len); returns bytes */
static int parse_hex(const char *s, uint8_t *buf, int len)
{
    int n = 0;
    while (s && *s && n < len) {
        if (hexval(s[0]) >= 0 && hexval(s[1]) >= 0) {
            buf[n++] = hexval(s[0]) << 4 | hexval(s[1]);
            s += 2;
        } else {
            s++;
        }
    }
    return n;
}

static void card_files_init(void)
{
    for (int i = 0; i < NFILES; i++) {
        g_free(file_data[i]);
        file_data[i] = NULL;
        if (sim_files[i].type == EF) {
            file_data[i] = g_malloc(sim_files[i].size);
            memset(file_data[i], 0xFF, sim_files[i].size);
            parse_hex(sim_files[i].init, file_data[i], sim_files[i].size);
            if (sim_files[i].fid == 0x6F3C) {
                /* SMS records: status byte 00 = free [V GSM 11.11 10.5.3] */
                for (int r = 0; r < sim_files[i].size / sim_files[i].reclen; r++) {
                    file_data[i][r * sim_files[i].reclen] = 0x00;
                }
            }
        }
    }
}

static int file_index(uint16_t fid, uint16_t parent)
{
    for (int i = 0; i < NFILES; i++) {
        if (sim_files[i].fid == fid && (parent == 0xFFFF || sim_files[i].parent == parent)) {
            return i;
        }
    }
    return -1;
}

static void file_path(int i, char *buf, size_t len)
{
    if (sim_files[i].parent) {
        file_path(file_index(sim_files[i].parent, 0xFFFF), buf, len);
        g_strlcat(buf, "/", len);
    } else {
        buf[0] = 0;
    }
    char id[8];
    snprintf(id, sizeof(id), "%04X", sim_files[i].fid);
    g_strlcat(buf, id, len);
}

/* sim=FILE: "PATH HEX" lines override EF contents */
static void card_load_state(void)
{
    g_autofree char *text = NULL;
    if (!sim_state_path || !g_file_get_contents(sim_state_path, &text, NULL, NULL)) {
        return;
    }
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    for (int l = 0; lines[l]; l++) {
        char *sp = strchr(lines[l], ' ');
        if (lines[l][0] == '#' || !sp) {
            continue;
        }
        *sp = 0;
        for (int i = 0; i < NFILES; i++) {
            char p[64];
            file_path(i, p, sizeof(p));
            if (sim_files[i].type == EF && !g_ascii_strcasecmp(p, lines[l])) {
                parse_hex(sp + 1, file_data[i], sim_files[i].size);
            }
        }
    }
}

bool simcard_save(void)
{
    if (!sim_state_path || !sim_present) {
        return true;
    }
    GString *s = g_string_new("# SIM card EF contents (semc_simcard.c): PATH HEX\n");
    for (int i = 0; i < NFILES; i++) {
        if (sim_files[i].type != EF) {
            continue;
        }
        char p[64];
        file_path(i, p, sizeof(p));
        g_string_append_printf(s, "%s ", p);
        for (int j = 0; j < sim_files[i].size; j++) {
            g_string_append_printf(s, "%02X", file_data[i][j]);
        }
        g_string_append_printf(s, "  # %s\n", sim_files[i].name);
    }
    bool ok = g_file_set_contents(sim_state_path, s->str, s->len, NULL);
    g_string_free(s, true);
    return ok;
}

/* ---------------------------------------------------------------- card: output ---- */

static void card_send(const uint8_t *b, int n)
{
    if (card_out) {
        card_out(b, n);
    }
}

static void card_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void card_log(const char *fmt, ...)
{
    va_list ap;
    size_t l = strlen(card.line);
    va_start(ap, fmt);
    vsnprintf(card.line + l, sizeof(card.line) - l, fmt, ap);
    va_end(ap);
}

static void card_log_bytes(const uint8_t *b, int n)
{
    for (int i = 0; i < n; i++) {
        card_log("%02X", b[i]);
    }
}

static void card_log_flush(void)
{
    qemu_log_mask(LOG_UNIMP, "%s %s\n", card_prefix, card.line);
    card.line[0] = 0;
}

static void card_sw(uint8_t sw1, uint8_t sw2)
{
    uint8_t sw[2] = { sw1, sw2 };
    card_log(" < %02X%02X", sw1, sw2);
    card_log_flush();
    card_send(sw, 2);
}

/* outgoing data: procedure byte (INS), data, 90 00 */
static void card_data(const uint8_t *d, int n)
{
    uint8_t ins = card.hdr[1];
    card_send(&ins, 1);
    card_send(d, n);
    card_log(" < ");
    card_log_bytes(d, n);
    card_sw(0x90, 0x00);
}

/* ---------------------------------------------------------------- card: commands ---- */

static int count_children(uint16_t fid, uint8_t type)
{
    int n = 0;
    for (int i = 0; i < NFILES; i++) {
        n += sim_files[i].parent == fid && sim_files[i].type == type;
    }
    return n;
}

/* GSM 11.11 9.2.1 response parameters of a SELECT / STATUS */
static int file_response(int i, uint8_t *r)
{
    const SimFile *f = &sim_files[i];

    memset(r, 0, 22);
    r[4] = f->fid >> 8;
    r[5] = f->fid;
    r[6] = f->type;
    if (f->type != EF) {
        r[2] = 0x10;                        /* memory not allocated: 4 KB */
        r[12] = 9;                          /* GSM specific data length (bytes 14..22) */
        /* file characteristics: b1 clock stop allowed, b5 3 V, b6 1.8 V (GSM 11.18), b8 CHV1 disabled */
        r[13] = 0x31 | (card.chv1_enabled ? 0 : 0x80);
        r[14] = count_children(f->fid, DF);
        r[15] = count_children(f->fid, EF);
        r[16] = 4;                          /* CHV1, CHV2, UNBLOCK CHV1/2 */
        r[18] = 0x83;                       /* CHV1: initialised, 3 attempts left */
        r[19] = 0x8A;                       /* UNBLOCK CHV1: initialised, 10 left */
        r[20] = 0x83;                       /* CHV2 */
        r[21] = 0x8A;                       /* UNBLOCK CHV2 */
        return 22;
    }
    r[2] = f->size >> 8;
    r[3] = f->size;
    r[8] = f->ac[0];
    r[9] = f->ac[1];
    r[10] = f->ac[2];
    r[11] = 0x01;                           /* not invalidated */
    r[12] = 2;
    r[13] = f->structure;
    r[14] = f->reclen;
    if (f->structure == CYCLIC) {
        r[7] = 0x40;                        /* INCREASE allowed */
    }
    return 15;
}

static void cmd_select(uint16_t fid)
{
    int cur = card.cur_df;
    uint16_t dfid = sim_files[cur].fid;
    uint16_t parent = sim_files[cur].parent;
    int i = -1;

    if (fid == 0x3F00 || fid == dfid) {
        i = file_index(fid, 0xFFFF);
    }
    if (i < 0) {
        i = file_index(fid, dfid);          /* a child of the current DF */
    }
    if (i < 0 && parent) {
        if (fid == parent) {
            i = file_index(fid, 0xFFFF);    /* the parent */
        } else {
            i = file_index(fid, parent);    /* a sibling */
        }
        if (i >= 0 && sim_files[i].type == EF && sim_files[i].parent != dfid) {
            i = -1;                         /* EFs only from the current DF */
        }
    }
    if (i < 0) {
        i = file_index(fid, 0x3F00);        /* a DF under the MF */
        if (i >= 0 && sim_files[i].type == EF && dfid != 0x3F00) {
            i = -1;
        }
    }
    if (i < 0) {
        card_sw(0x94, 0x04);                /* file not found */
        return;
    }
    if (sim_files[i].type == EF) {
        card.cur_ef = i;
        card.rec = 0;
    } else {
        card.cur_df = i;
        card.cur_ef = -1;
    }
    card.nresp = file_response(i, card.resp);
    card_log(" (%s)", sim_files[i].name);
    card_sw(0x9F, card.nresp);
}

static int ef_records(const SimFile *f)
{
    return f->reclen ? f->size / f->reclen : 0;
}

/* record number for READ/UPDATE RECORD (P1, P2 mode) or -1 */
static int record_for(int p1, int p2)
{
    const SimFile *f = &sim_files[card.cur_ef];
    int n = ef_records(f);

    switch (p2) {
    case 0x02:                              /* next */
        if (f->structure == CYCLIC) {
            return card.rec ? card.rec % n + 1 : 1;
        }
        return card.rec < n ? card.rec + 1 : -1;
    case 0x03:                              /* previous */
        if (f->structure == CYCLIC) {
            return card.rec ? (card.rec + n - 2) % n + 1 : n;
        }
        return card.rec > 1 ? card.rec - 1 : (card.rec == 0 ? n : -1);
    case 0x04:                              /* absolute / current */
        if (p1 == 0) {
            return card.rec ? card.rec : -1;
        }
        return p1 <= n ? p1 : -1;
    }
    return -1;
}

static bool need_ef(void)
{
    if (card.cur_ef < 0) {
        card_sw(0x94, 0x00);                /* no EF selected */
        return false;
    }
    return true;
}

/* commands that send data to the phone (case 2) */
static void cmd_out(uint8_t ins, uint8_t p1, uint8_t p2, int len)
{
    uint8_t buf[256];

    switch (ins) {
    case 0xC0:                              /* GET RESPONSE */
        if (!card.nresp) {
            card_sw(0x6F, 0x00);
            return;
        }
        if (len > card.nresp) {
            card_sw(0x67, card.nresp);
            return;
        }
        card_data(card.resp, len);
        return;
    case 0xF2: {                            /* STATUS: the current DF */
        int n = file_response(card.cur_df, buf);
        card_data(buf, MIN(len, n));
        return;
    }
    case 0xB0: {                            /* READ BINARY */
        int off = p1 << 8 | p2;
        if (!need_ef()) {
            return;
        }
        const SimFile *f = &sim_files[card.cur_ef];
        if (f->structure != TRANSP) {
            card_sw(0x94, 0x08);            /* file inconsistent with the command */
            return;
        }
        if (off >= f->size) {
            card_sw(0x6B, 0x00);
            return;
        }
        if (off + len > f->size) {
            card_sw(0x67, f->size - off);
            return;
        }
        card_data(file_data[card.cur_ef] + off, len);
        return;
    }
    case 0xB2: {                            /* READ RECORD */
        if (!need_ef()) {
            return;
        }
        const SimFile *f = &sim_files[card.cur_ef];
        if (f->structure == TRANSP) {
            card_sw(0x94, 0x08);
            return;
        }
        if (len != f->reclen) {
            card_sw(0x67, f->reclen);
            return;
        }
        int r = record_for(p1, p2);
        if (r < 0) {
            card_sw(0x94, 0x02);            /* out of range */
            return;
        }
        if (p2 != 0x04) {
            card.rec = r;
        }
        card_log(" (rec %d)", r);
        card_data(file_data[card.cur_ef] + (r - 1) * f->reclen, len);
        return;
    }
    case 0x12:                              /* FETCH: no proactive command */
        card_sw(0x6F, 0x00);
        return;
    }
    card_sw(0x6D, 0x00);
}

/* commands with data from the phone (case 3) or none (case 1) */
static void cmd_in(uint8_t ins, uint8_t p1, uint8_t p2, const uint8_t *d, int len)
{
    switch (ins) {
    case 0xA4:                              /* SELECT */
        if (len != 2) {
            card_sw(0x67, 0x02);
            return;
        }
        cmd_select(d[0] << 8 | d[1]);
        return;
    case 0xD6: {                            /* UPDATE BINARY */
        int off = p1 << 8 | p2;
        if (!need_ef()) {
            return;
        }
        const SimFile *f = &sim_files[card.cur_ef];
        if (f->structure != TRANSP) {
            card_sw(0x94, 0x08);
            return;
        }
        if (off + len > f->size) {
            card_sw(0x67, 0x00);
            return;
        }
        memcpy(file_data[card.cur_ef] + off, d, len);
        card_sw(0x90, 0x00);
        return;
    }
    case 0xDC: {                            /* UPDATE RECORD */
        if (!need_ef()) {
            return;
        }
        const SimFile *f = &sim_files[card.cur_ef];
        int r;
        if (f->structure == TRANSP) {
            card_sw(0x94, 0x08);
            return;
        }
        if (len != f->reclen) {
            card_sw(0x67, f->reclen);
            return;
        }
        if (f->structure == CYCLIC) {
            /* P2 = 03 (previous): the oldest record becomes record 1 */
            memmove(file_data[card.cur_ef] + f->reclen, file_data[card.cur_ef], f->size - f->reclen);
            r = 1;
        } else {
            r = record_for(p1, p2);
        }
        if (r < 0) {
            card_sw(0x94, 0x02);
            return;
        }
        if (p2 != 0x04 || f->structure == CYCLIC) {
            card.rec = r;                   /* absolute mode keeps the record pointer (GSM 11.11 8.8) */
        }
        memcpy(file_data[card.cur_ef] + (r - 1) * f->reclen, d, len);
        card_log(" (rec %d)", r);
        card_sw(0x90, 0x00);
        return;
    }
    case 0xA2:                              /* SEEK: pattern not found */
        card_sw(0x94, 0x04);
        return;
    case 0x32:                              /* INCREASE (no AoC files) */
        card_sw(0x94, 0x08);
        return;
    case 0x20: {                            /* VERIFY CHV */
        const char *code = p2 == 2 ? chv2 : chv1;
        if (p2 == 1 && !card.chv1_enabled) {
            card_sw(0x98, 0x08);            /* in contradiction with CHV status */
        } else if (len == 8 && !memcmp(d, code, 8)) {
            card.chv1_ok |= p2 == 1;
            card_sw(0x90, 0x00);
        } else {
            card_sw(0x98, 0x04);            /* CHV verification failed (attempts not counted) */
        }
        return;
    }
    case 0x26:                              /* DISABLE CHV1 */
    case 0x28:                              /* ENABLE CHV1 */
        if (len == 8 && !memcmp(d, chv1, 8)) {
            card.chv1_enabled = ins == 0x28;
            card_sw(0x90, 0x00);
        } else {
            card_sw(0x98, 0x04);
        }
        return;
    case 0x24:                              /* CHANGE CHV */
    case 0x2C:                              /* UNBLOCK CHV */
        card_sw(0x98, 0x04);
        return;
    case 0x88:                              /* RUN GSM ALGORITHM: SRES (4) + Kc (8) from RAND [I: any] */
        if (len != 16) {
            card_sw(0x67, 0x10);
            return;
        }
        for (int i = 0; i < 12; i++) {
            card.resp[i] = d[i] ^ d[15 - i] ^ 0x5A;
        }
        card.nresp = 12;
        card_sw(0x9F, 0x0C);
        return;
    case 0x04:                              /* INVALIDATE */
    case 0x44:                              /* REHABILITATE */
    case 0xFA:                              /* SLEEP */
        card_sw(0x90, 0x00);
        return;
    case 0x10:                              /* TERMINAL PROFILE: accepted, no proactive commands */
        card_sw(0x90, 0x00);
        return;
    case 0xC2:                              /* ENVELOPE */
    case 0x14:                              /* TERMINAL RESPONSE */
        card_sw(0x6D, 0x00);
        return;
    }
    card_sw(0x6D, 0x00);
}

static bool ins_is_outgoing(uint8_t ins)
{
    return ins == 0xC0 || ins == 0xB0 || ins == 0xB2 || ins == 0xF2 || ins == 0x12;
}

static bool ins_known(uint8_t ins)
{
    static const uint8_t in[] = { 0xA4, 0xD6, 0xDC, 0xA2, 0x32, 0x20, 0x24, 0x26, 0x28, 0x2C, 0x88,
                                  0x04, 0x44, 0xFA, 0x10, 0xC2, 0x14 };
    return ins_is_outgoing(ins) || memchr(in, ins, sizeof(in));
}

/* header complete: procedure byte or status */
static void card_header(void)
{
    uint8_t cla = card.hdr[0], ins = card.hdr[1], p3 = card.hdr[4];

    card.line[0] = 0;
    card_log("> ");
    card_log_bytes(card.hdr, 5);
    if (cla != 0xA0) {
        card_sw(0x6E, 0x00);                /* class not supported (UICC 00 -> stay GSM) */
        return;
    }
    if (!ins_known(ins) || (ins & 0xF0) == 0x60 || (ins & 0xF0) == 0x90 || (ins & 1)) {
        card_sw(0x6D, 0x00);
        return;
    }
    if (ins_is_outgoing(ins)) {
        cmd_out(ins, card.hdr[2], card.hdr[3], p3 ? p3 : 256);
        return;
    }
    if (p3 == 0) {
        cmd_in(ins, card.hdr[2], card.hdr[3], NULL, 0);
        return;
    }
    card.need = p3;
    card.ndata = 0;
    card_send(&ins, 1);                     /* procedure byte: send all remaining data */
}

/* a byte from the phone */
void simcard_rx(uint8_t b)
{
    if (!card.on) {
        qemu_log_mask(LOG_UNIMP, "%s byte 0x%02x to an unpowered card\n", card_prefix, b);
        return;
    }
    if (card.after_atr && card.nhdr == 0 && !card.need && b == 0xFF) {
        card.pps = true;                    /* PPS: echo it (accepts any proposal) */
    }
    card.after_atr = false;
    if (card.pps) {
        card.hdr[card.nhdr++] = b;
        int want = 3;                       /* PPSS PPS0 [PPS1 PPS2 PPS3] PCK */
        if (card.nhdr >= 2) {
            want = 3 + !!(card.hdr[1] & 0x10) + !!(card.hdr[1] & 0x20) + !!(card.hdr[1] & 0x40);
        }
        if (card.nhdr == want) {
            qemu_log_mask(LOG_UNIMP, "%s PPS %02X %02X ... echoed\n", card_prefix, card.hdr[0], card.hdr[1]);
            card_send(card.hdr, want);
            card.pps = false;
            card.nhdr = 0;
        }
        return;
    }
    if (card.need) {
        card.data[card.ndata++] = b;
        if (card.ndata == card.need) {
            card.need = 0;
            card_log(" ");
            card_log_bytes(card.data, card.ndata);
            cmd_in(card.hdr[1], card.hdr[2], card.hdr[3], card.data, card.ndata);
        }
        return;
    }
    card.hdr[card.nhdr++] = b;
    if (card.nhdr == 5) {
        card.nhdr = 0;
        card_header();
    }
}

void simcard_power(bool on)
{
    memset(&card, 0, sizeof(card));
    card.cur_df = file_index(0x3F00, 0xFFFF);
    card.cur_ef = -1;
    card.chv1_enabled = false;              /* PIN disabled */
    if (on && sim_present) {
        card.on = true;
        card.after_atr = true;
        qemu_log_mask(LOG_UNIMP, "%s reset -> ATR\n", card_prefix);
        card_send(atr, sizeof(atr));
    }
}


bool simcard_present(void)
{
    return sim_present;
}

/* state: NULL = default card, "none" = no card, else a file of EF contents (loaded if present, saved) */
void simcard_init(const char *state, SimcardSend send, const char *log_prefix)
{
    card_out = send;
    card_prefix = log_prefix;
    sim_present = !(state && !strcmp(state, "none"));
    sim_state_path = sim_present && state ? g_strdup(state) : NULL;
    card_files_init();
    card_load_state();
    memset(&card, 0, sizeof(card));
}

void simcard_reset(void)
{
    memset(&card, 0, sizeof(card));
}

bool simcard_powered(void)
{
    return card.on;
}

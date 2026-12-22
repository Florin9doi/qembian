/*
 * Motorola Paragon: the baseband processor's side of the modem link (docs/devices/moto-a925/bring-up.md "Modem link").
 * ipccsy.csy and acm1csy.csy each run a 27.010 multiplexer (basic option: 0xF9 flags, no escapes, length field, FCS
 * over address, control and length [V ipccsy 0x50d68348..50d68598]) over their USB interface; the channels are in
 * mux27010.ini [V]:
 *   IPC   1 Tsy (AT), 3 CopyTask, 4 AudioMan, 5 PowerMan, 6 Location, 7 TestCmd, 8 EFEM, 9 NetMon, 10 BatChrg,
 *         11 Accessory
 *   ACM1  1 TsyInteractive, 2 TsyStream, 3 TsyVideo, 4 MmeControl
 * Every frame's content is logged ("paragon-bp"). H-par-bp: the BP is a stand-in (the reply tables below).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "moto_paragon_bp.h"

#define MUX_FLAG   0xf9
#define MUX_SABM   0x2f
#define MUX_UA     0x63
#define MUX_DISC   0x43
#define MUX_UIH    0xef
#define MUX_PF     0x10
#define MUX_MSC    0xe3         /* modem status command; E1 = its response */
#define MUX_N1     512          /* the most data in one frame of ours [I] */
#define BP_DLCIS   64

typedef struct {
    uint8_t rx[4096];           /* a frame after its flag: address, control, length, data, FCS */
    unsigned n;
    bool in_frame;
    struct {
        bool open;
        char line[2048];
        unsigned n;
    } ch[BP_DLCIS];
} BpMux;

static BpMux bp_mux[BP_PIPES];
static const char *const bp_pipe_name[BP_PIPES] = { "IPC", "ACM1" };

static uint8_t bp_fcs(const uint8_t *p, unsigned n)
{
    uint8_t fcs = 0xff;

    while (n--) {
        fcs ^= *p++;
        for (int k = 0; k < 8; k++) {
            fcs = (fcs & 1) ? (fcs >> 1) ^ 0xe0 : fcs >> 1;
        }
    }
    return 0xff - fcs;
}

static void bp_log(unsigned pipe, char dir, unsigned dlci, uint8_t ctl, const uint8_t *p, unsigned n)
{
    GString *s = g_string_new(NULL);
    bool text = n > 0;

    for (unsigned i = 0; i < n; i++) {
        text = text && (p[i] == '\r' || p[i] == '\n' || (p[i] >= 0x20 && p[i] < 0x7f));
    }
    for (unsigned i = 0; i < MIN(n, 256u); i++) {
        if (!text) {
            g_string_append_printf(s, " %02x", p[i]);
        } else if (p[i] == '\r' || p[i] == '\n') {
            g_string_append(s, p[i] == '\r' ? "\\r" : "\\n");
        } else {
            g_string_append_c(s, p[i]);
        }
    }
    qemu_log_mask(LOG_UNIMP, "paragon-bp: %s %u %c %02x [%u] %s\n", bp_pipe_name[pipe], dlci, dir, ctl, n, s->str);
    g_string_free(s, true);
}

/* One frame to the phone. The BP is the responder: commands C/R = 0, responses C/R = 1 (27.010 5.2.1.2). */
static void bp_frame(unsigned pipe, unsigned dlci, bool cr, uint8_t ctl, const uint8_t *data, unsigned n)
{
    g_autofree uint8_t *f = g_malloc(n + 8);
    unsigned k = 0;

    f[k++] = MUX_FLAG;
    f[k++] = dlci << 2 | cr << 1 | 1;
    f[k++] = ctl;
    if (n < 128) {
        f[k++] = n << 1 | 1;
    } else {
        f[k++] = n << 1;
        f[k++] = n >> 7;
    }
    if (n) {
        memcpy(f + k, data, n);
    }
    f[k + n] = bp_fcs(f + 1, k - 1);
    f[k + n + 1] = MUX_FLAG;
    bp_log(pipe, '>', dlci, ctl, data, n);
    paragon_usb_send(pipe, f, k + n + 2);
}

static void bp_data(unsigned pipe, unsigned dlci, const void *p, unsigned n)
{
    const uint8_t *d = p;

    while (n) {
        unsigned k = MIN(n, MUX_N1);

        bp_frame(pipe, dlci, false, MUX_UIH, d, k);
        d += k;
        n -= k;
    }
}

/* ---- AT ------------------------------------------------------------------------------------- */

/*
 * Answers by longest prefix, lines split at '|'; anything else gets a bare OK. The values are 3GPP 27.005 / 27.007
 * forms with neutral test values (MCC 001 test network) [inferred: partsy.tsy's parsers not read for each].
 */
static const struct { const char *prefix, *lines, *final; } bp_at[] = {
    { "AT+CPIN?", "+CPIN: READY", "" },
    { "AT+CPMS=?", "+CPMS: (\"ME\",\"SM\"),(\"ME\",\"SM\"),(\"ME\",\"SM\")", "" },
    { "AT+CPMS?", "+CPMS: \"SM\",0,20,\"SM\",0,20,\"SM\",0,20", "" },
    { "AT+CPMS=", "+CPMS: 0,20,0,20,0,20", "" },
    { "AT+CSCA?", "+CSCA: \"+0010000000\",145", "" },
    { "AT+CREG?", "+CREG: 0,1", "" },
    { "AT+CGREG?", "+CGREG: 0,1", "" },
    { "AT+COPS?", "+COPS: 0,0,\"Qembian\"", "" },
    { "AT+CSQ", "+CSQ: 20,99", "" },
    { "AT+CGMI", "Motorola", "" },
    { "AT+CGMM", "A1000", "" },                 /* [inferred] the same for both models: only shown, not parsed */
    { "AT+CGMR", "R10.0", "" },
    { "AT+CGSN", "350000000000000", "" },
    { "AT+CIMI", "001010000000000", "" },
    { "AT+CMGL", "", "" },
};

static void bp_at_line(unsigned pipe, unsigned dlci, const char *cmd)
{
    int best = -1;
    size_t bestn = 0;
    GString *r = g_string_new(NULL);

    for (unsigned i = 0; i < G_N_ELEMENTS(bp_at); i++) {
        size_t n = strlen(bp_at[i].prefix);

        if (n > bestn && !g_ascii_strncasecmp(cmd, bp_at[i].prefix, n)) {
            best = i;
            bestn = n;
        }
    }
    /*
     * AT+CLCK="<facility>",2: every lock query needs its status line, 0 = off. On a bare OK phone.app asks again and
     * again: "PN" kept the RfOn power stage open (the splash stayed) and "P2" ended in the panic "GetLockInfo() ...
     * didn't get PinLockStatus", a kernel fault [V run].
     */
    if (!g_ascii_strncasecmp(cmd, "AT+CLCK=\"", 9) && strstr(cmd + 9, "\",2")) {
        g_string_append(r, "\r\n+CLCK: 0\r\n");
    }
    if (best >= 0 && bp_at[best].lines[0]) {
        g_auto(GStrv) l = g_strsplit(bp_at[best].lines, "|", -1);

        for (unsigned i = 0; l[i]; i++) {
            g_string_append_printf(r, "\r\n%s\r\n", l[i]);
        }
    }
    g_string_append_printf(r, "\r\n%s\r\n", best >= 0 && bp_at[best].final[0] ? bp_at[best].final : "OK");
    bp_data(pipe, dlci, r->str, r->len);
    g_string_free(r, true);
}

/* ---- the binary IPC (mipclink.dll) ---------------------------------------------------------- */

/*
 * One message: DE AF, class (1), function (2), length (2, header included), sequence (1), ack (1), data; big-endian
 * [V mipclink.dll A1000 0x50e8c068, 0x50e8c5f8, run]. ack: 0 = a request; in an answer 0x40, with 0x80 = refused [V 0x50e8c824 (0x80), mpowerserver's own answer 0x40]. An answer carries the request's class,
 * function and sequence. A request without an entry here gets an empty answer, logged.
 */
#define IPC_HDR   9
#define IPC_ACK   0x40

/* Channel 5, PowerMan [V mpowerserver.dll, the CMPowerIpc functions]: class 0x20: 0 SetState, 3 GetPowerOnReason,
 * 4 GetBasebandId, 6 ApSuspendAck, 7 MasterReset, 8 MasterClear, 9 GetBluetoothDeviceAddress; 0x21: 0 Ping,
 * 1 GetStatus, 2 SetMark; 0x22: 0 SetAlarm, 1 SetClock, 2 GetAlarm, 3 GetClock, 4 SetPowerCut,
 * 5 ReserveRegulators, 6 SetRegulators */
static const struct {
    uint8_t dlci, cls;
    uint16_t func;
    uint8_t n;
    uint8_t data[48];
} bp_ipc[] = {
    { 5, 0x20, 3, 1, { 1 } },                               /* power-on reason: the power key [I] */
    { 5, 0x20, 4, 4, { 0, 0, 0, 1 } },                      /* baseband id [I] */
    { 5, 0x20, 9, 6, { 0x00, 0x0a, 0x28, 0x00, 0x00, 0x01 } },     /* Bluetooth address [I] */
};

static void bp_ipc_answer(unsigned pipe, unsigned dlci, const uint8_t *req, const uint8_t *data, unsigned n)
{
    uint8_t m[IPC_HDR + 512];

    n = MIN(n, sizeof(m) - IPC_HDR);
    memcpy(m, req, IPC_HDR);
    stw_be_p(m + 5, IPC_HDR + n);
    m[8] = IPC_ACK;
    if (n) {
        memcpy(m + IPC_HDR, data, n);
    }
    bp_data(pipe, dlci, m, IPC_HDR + n);
}

static void bp_ipc_message(unsigned pipe, unsigned dlci, const uint8_t *m, unsigned n)
{
    uint8_t cls = m[2];
    uint16_t func = lduw_be_p(m + 3);

    if (m[8]) {                                 /* an answer to one of ours */
        return;
    }
    if (dlci == 5 && cls == 0x21 && func == 0) {            /* Ping: its data back */
        bp_ipc_answer(pipe, dlci, m, m + IPC_HDR, n - IPC_HDR);
        return;
    }
    for (unsigned i = 0; i < G_N_ELEMENTS(bp_ipc); i++) {
        if (bp_ipc[i].dlci == dlci && bp_ipc[i].cls == cls && bp_ipc[i].func == func) {
            bp_ipc_answer(pipe, dlci, m, bp_ipc[i].data, bp_ipc[i].n);
            return;
        }
    }
    qemu_log_mask(LOG_UNIMP, "paragon-bp: IPC %u no entry for %02x/%u: empty answer\n", dlci, cls, func);
    bp_ipc_answer(pipe, dlci, m, NULL, 0);
}

/* ---- from the phone ------------------------------------------------------------------- */

static void bp_channel_data(unsigned pipe, unsigned dlci, const uint8_t *p, unsigned n)
{
    BpMux *m = &bp_mux[pipe];

    if (pipe == BP_PIPE_IPC && dlci != 1) {     /* binary messages, in pieces or several at once */
        uint8_t *b = (uint8_t *)m->ch[dlci].line;
        unsigned *k = &m->ch[dlci].n;

        for (unsigned i = 0; i < n; i++) {
            b[(*k)++] = p[i];
            if ((*k == 1 && b[0] != 0xde) || (*k == 2 && b[1] != 0xaf)) {
                *k = 0;                         /* not a message */
            } else if (*k >= IPC_HDR && *k >= lduw_be_p(b + 5)) {
                bp_ipc_message(pipe, dlci, b, *k);
                *k = 0;
            } else if (*k == sizeof(m->ch[dlci].line)) {
                *k = 0;
            }
        }
        return;
    }
    for (unsigned i = 0; i < n; i++) {
        unsigned *k = &m->ch[dlci].n;

        if (p[i] == '\r' || p[i] == '\n') {
            m->ch[dlci].line[*k] = 0;
            if (*k) {
                *k = 0;
                bp_at_line(pipe, dlci, m->ch[dlci].line);
            }
        } else if (*k < sizeof(m->ch[dlci].line) - 1) {
            m->ch[dlci].line[(*k)++] = p[i];
        }
    }
}

static void bp_control(unsigned pipe, const uint8_t *p, unsigned n)
{
    uint8_t r[64];

    if (n < 2 || n > sizeof(r) || !(p[0] & 2)) {
        return;
    }
    memcpy(r, p, n);                            /* a command comes back as its response: C/R clear */
    r[0] &= ~2;
    bp_frame(pipe, 0, false, MUX_UIH, r, n);
}

static void bp_rx_frame(unsigned pipe, const uint8_t *f, unsigned hl, unsigned n)
{
    BpMux *m = &bp_mux[pipe];
    unsigned dlci = f[0] >> 2;
    uint8_t ctl = f[1] & ~MUX_PF;

    bp_log(pipe, '<', dlci, f[1], f + hl, n);
    switch (ctl) {
    case MUX_SABM:
        m->ch[dlci].open = true;
        m->ch[dlci].n = 0;
        bp_frame(pipe, dlci, true, MUX_UA | MUX_PF, NULL, 0);
        if (dlci) {                             /* our side's status: RTC, RTR, DV */
            const uint8_t msc[4] = { MUX_MSC, 0x05, dlci << 2 | 3, 0x8d };

            bp_frame(pipe, 0, false, MUX_UIH, msc, sizeof(msc));
        }
        break;
    case MUX_DISC:
        m->ch[dlci].open = false;
        bp_frame(pipe, dlci, true, MUX_UA | MUX_PF, NULL, 0);
        break;
    case MUX_UIH & ~MUX_PF:
        if (dlci) {
            bp_channel_data(pipe, dlci, f + hl, n);
        } else {
            bp_control(pipe, f + hl, n);
        }
        break;
    }
}

void bp_receive(unsigned pipe, const uint8_t *p, size_t len)
{
    BpMux *m = &bp_mux[pipe];

    for (size_t i = 0; i < len; i++) {
        unsigned hl, n;

        if (!m->n && p[i] == MUX_FLAG) {        /* the frame's flag; the length field finds its end */
            m->in_frame = true;
            continue;
        }
        if (!m->in_frame || m->n >= sizeof(m->rx)) {
            m->in_frame = false;
            m->n = 0;
            continue;
        }
        m->rx[m->n++] = p[i];
        if (m->n < 3) {
            continue;
        }
        hl = m->rx[2] & 1 ? 3 : 4;
        if (m->n < hl) {
            continue;
        }
        n = m->rx[2] >> 1 | (hl == 4 ? m->rx[3] << 7 : 0);
        if (m->n == hl + n + 1) {
            if (bp_fcs(m->rx, hl) == m->rx[hl + n]) {
                bp_rx_frame(pipe, m->rx, hl, n);
            } else {
                qemu_log_mask(LOG_UNIMP, "paragon-bp: %s bad FCS\n", bp_pipe_name[pipe]);
            }
            m->n = 0;
            m->in_frame = false;
        }
    }
}

void bp_reset(void)
{
    memset(bp_mux, 0, sizeof(bp_mux));
}

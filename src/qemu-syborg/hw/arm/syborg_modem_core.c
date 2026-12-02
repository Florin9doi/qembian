/*
 * Syborg fake modem (qembian): the modem core (syborg_modem_core.h), the BB5 cellular modem's ISI side.
 *
 * The guest keeps only a thin ISC/ISA channel driver (src/standins/_shared/iscpeer.inl): it forwards
 * what the phone's IscApi sends (ISI messages, indication subscriptions, channel open/close) through
 * the register window and delivers what comes back. The answers live here, so a modem change needs no ROM
 * rebuild. Protocol and every reply: docs/devices/nokia-n95-8gb-rm320/n95-isc-isi-protocol*.md,
 * platform/isi/replies-bb5.txt (+ models/<id>/isi-replies.txt), docs/hacks.md (H-modem-*).
 * Hosts: the QEMU device (syborg_modem.c) and the hosted EKA2 board (src/hosted/variant/hmodem.cpp).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later OR EPL-1.0
 * (dual licensed by its author, 2026-11-12)
 */
#include "syborg_modem_core.h"

#ifndef SYBMODEM_PRINTF
#define SYBMODEM_PRINTF(a, b) __attribute__((format(printf, a, b)))
#endif

#define RES_MTC  0x15
#define RES_SIM  0x09
#define RES_SEC  0x08
#define DEV_APE  0x6c               /* PN_DEV_SOS: the application side */

static void modem_timer_mod(SyborgModemState *s, SybModemTimer *t, int ms)
{
    s->host->timer_mod(s->host_ctx, t, ms);
}

static void modem_timer_del(SyborgModemState *s, SybModemTimer *t)
{
    s->host->timer_del(s->host_ctx, t);
}

static void SYBMODEM_PRINTF(2, 3) modem_guest_error(SyborgModemState *s, const char *fmt, ...)
{
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    s->host->guest_error(s->host_ctx, text);
}

static uint32_t modem_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

/* up to n unsigned decimals separated by sep (as sscanf "%u<sep>%u..."): how many were read */
static int modem_scan_uints(const char *p, char sep, unsigned *out, int n)
{
    int k = 0;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    while (k < n && *p >= '0' && *p <= '9') {
        unsigned v = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + (*p++ - '0');
        }
        out[k++] = v;
        if (*p != sep) {
            break;
        }
        p++;
    }
    return k;
}

static bool modem_sms_pp(SyborgModemState *s);
static void modem_sms_flush(SyborgModemState *s);
static void modem_deliver_sms(SyborgModemState *s, const uint8_t *tpdu, int n);

/* ---- board config ("key=value;...", as the guest's BoardConfig) */

static int modem_config(SyborgModemState *s, const char *key, char *buf, int max)
{
    const char *p = s->config;
    size_t klen = strlen(key);
    while (p && *p) {
        const char *end = strchr(p, ';');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        if (n > klen && !strncmp(p, key, klen) && p[klen] == '=') {
            int len = 0;
            for (size_t k = klen + 1; k < n && len < max - 1; k++) {
                buf[len++] = p[k];
            }
            buf[len] = 0;
            return len;
        }
        p = end ? end + 1 : NULL;
    }
    return -1;
}

static int modem_config_int(SyborgModemState *s, const char *key, int dflt)
{
    char b[16];
    if (modem_config(s, key, b, sizeof(b)) <= 0) {
        return dflt;
    }
    int v = 0;
    for (int i = 0; b[i] >= '0' && b[i] <= '9'; i++) {
        v = v * 10 + (b[i] - '0');
    }
    return v;
}

static int hex_nibble(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1;
}

/* ---- the receive side of a port */

/* Frames the modem produces while the guest's send runs (its replies, indications and log lines) are read
 * by the guest in that same call (iscpeer.inl Forward -> Drain), as the in-guest modem queued them: they
 * raise no interrupt. Raising it put an ISR, a DFC on DfcThread1 and a mutex hand-over between a client's
 * send and its next step, which let other threads run first and reordered start-up (N8 Belle: the SIM
 * indication after SIM_STATUS_RESP came after the TSY's next request, the state manager ran a second
 * transition to normal, phoneui never acknowledged it, start-up failed, the phone restarted). Only frames
 * that come later (timers: delayed replies, power) interrupt. */
static void modem_update_irq(ModemPort *p)
{
    p->s->host->set_irq(p->s->host_ctx, p - p->s->port, p->int_enable && p->count > p->hold);
}

static ModemChannel *modem_chan(SyborgModemState *s, uint32_t k)
{
    return &s->ch[MIN(CH_PORT(k), MODEM_PORTS - 1) * MODEM_HANDLES + CH_HANDLE(k) % MODEM_HANDLES];
}

static void modem_push(SyborgModemState *s, uint32_t kind, uint32_t channel, const uint8_t *data, uint32_t len)
{
    ModemPort *p = &s->port[MIN(CH_PORT(channel), MODEM_PORTS - 1)];
    if (p->count == MODEM_FIFO || len > MODEM_MAX_MSG) {
        modem_guest_error(s, "syborg-modem: ch %u frame dropped (queue full or %u bytes)\n", CH_NUM(channel), len);
        return;
    }
    ModemFrame *f = &p->fifo[(p->head + p->count) % MODEM_FIFO];
    f->kind = kind;
    f->channel = channel & 0xffff;
    f->len = len;
    memcpy(f->data, data, len);
    p->count++;
    if (p->in_tx) {
        p->hold++;
    }
    modem_update_irq(p);
}

static void SYBMODEM_PRINTF(3, 4) modem_log(SyborgModemState *s, uint32_t channel, const char *fmt, ...)
{
    char text[MODEM_MAX_MSG];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    modem_push(s, RX_LOG, channel, (const uint8_t *)text, MIN(n, (int)sizeof(text) - 1));
}

/* ---- the modem */

static void modem_reply(SyborgModemState *s, uint32_t ch, uint8_t res, uint8_t tid, uint8_t id,
                        const uint8_t *data, uint32_t len)
{
    uint8_t m[MODEM_MAX_MSG];
    uint32_t n = 10 + len;
    if (n > sizeof(m)) {
        return;
    }
    m[0] = 0x00;                    /* media */
    m[1] = DEV_APE;                 /* receiver device */
    m[2] = 0x00;                    /* sender device: the modem (PN_DEV_HOST) */
    m[3] = res;
    m[4] = (n - 6) & 0xff;
    m[5] = (n - 6) >> 8;
    m[6] = CH_NUM(ch);              /* receiver object */
    m[7] = 0x00;                    /* sender object */
    m[8] = tid;
    m[9] = id;
    memcpy(m + 10, data, len);
    modem_push(s, RX_DELIVER, ch, m, n);
}

void sybmodem_late_fire(void *opaque)
{
    ModemLate *e = opaque;
    if (e->snd_slot >= 0 && e->s->host->snd_pending(e->s->host_ctx, e->snd_slot, e->snd_target) > e->snd_lead) {
        modem_timer_mod(e->s, e->timer, 2);   /* still playing: look again */
        return;
    }
    e->snd_slot = -1;
    e->busy = 0;
    modem_reply(e->s, e->channel, e->res, e->tid, e->id, e->data, e->len);
}

/* reply after ms milliseconds of guest time (a virtual DSP taking real time to play a block) */
static void modem_reply_later(SyborgModemState *s, int ms, uint32_t ch, uint8_t res, uint8_t tid, uint8_t id,
                              const uint8_t *data, uint32_t len)
{
    if (ms > 0 && len <= sizeof(s->late[0].data)) {
        for (int i = 0; i < MODEM_LATE; i++) {
            ModemLate *e = &s->late[i];
            if (e->busy) {
                continue;
            }
            e->busy = 1;
            e->snd_slot = -1;
            e->channel = ch; e->res = res; e->tid = tid; e->id = id; e->len = len;
            memcpy(e->data, data, len);
            modem_timer_mod(e->s, e->timer, ms);
            return;
        }
    }
    modem_reply(s, ch, res, tid, id, data, len);
}

/* reply when syborg-snd slot `slot` has played up to `target` (less `lead` bytes) */
static void modem_reply_snd(SyborgModemState *s, int slot, uint64_t target, uint32_t lead, uint32_t ch,
                            uint8_t res, uint8_t tid, uint8_t id, const uint8_t *data, uint32_t len)
{
    for (int i = 0; i < MODEM_LATE; i++) {
        ModemLate *e = &s->late[i];
        if (e->busy) {
            continue;
        }
        e->busy = 1;
        e->channel = ch; e->res = res; e->tid = tid; e->id = id; e->len = len;
        memcpy(e->data, data, len);
        e->snd_slot = slot;
        e->snd_target = target;
        e->snd_lead = lead;
        modem_timer_mod(e->s, e->timer, 1);
        return;
    }
    modem_reply(s, ch, res, tid, id, data, len);
}

/* The BB5 modem owns the power supply: after MTC_POWER_OFF_REQ (or a reset request) it cuts power (or
 * restarts the phone) while the application side is still shutting down, after a grace period so the
 * file servers' last writes land first ([modem].power_off_delay_s -> modem.power_off_ms). */
void sybmodem_power_fire(void *opaque)
{
    SyborgModemState *s = opaque;
    if (s->power_what == 1) {
        s->host->power(s->host_ctx, 1);
    } else if (s->power_what == 2) {
        s->host->power(s->host_ctx, 2);
    }
    s->power_what = 0;
}

static void modem_power_later(SyborgModemState *s, uint32_t ch, uint32_t what)
{
    int ms = modem_config_int(s, "modem.power_off_ms", 3000);
    modem_log(s, ch, "modem %s the phone in %d ms", what == 1 ? "switches off" : "resets", ms);
    s->power_what = what;
    modem_timer_mod(s, s->power_timer, ms);
}

static bool modem_subscribed(ModemChannel *c, uint8_t res, uint8_t id)
{
    for (uint32_t i = 0; i + 1 < c->subs_len; i += 2) {
        if (c->subs[i] == res && c->subs[i + 1] == id) {
            return true;
        }
    }
    return false;
}

static uint8_t mtc_effective(SyborgModemState *s);

static void modem_mtc_state_ind(SyborgModemState *s, uint32_t ch)
{
    /* MTC_STATE_INFO_IND: NORMAL, START (RF_INACTIVE when the host's radio is off: H-modemstate) */
    const uint8_t d[2] = { mtc_effective(s), 0x03 };
    modem_reply(s, ch, RES_MTC, 0x00, 0xc0, d, 2);
}

/* [modem].indications (modem.ind = "RRMMDATA[@CH][>RRMM],..."): each sent once on a channel that subscribed
 * to RR/MM; "@CH" = on that channel only; ">RRMM" = after the first reply to request RR/MM on it (after =
 * res << 8 | id), otherwise when the channel subscribes (after = -1). E.g. the 5730's SAServer start-up
 * plugin waits for PN_SIM SIM_IND {05, 06} = no SIM (docs/devices/nokia-5730-rm465/sim-state.md). */
static void modem_profile_inds(SyborgModemState *s, uint32_t ch, int after_req)
{
    ModemChannel *c = modem_chan(s, ch);
    char cfg[128];
    int n = modem_config(s, "modem.ind", cfg, sizeof(cfg));
    int entry = 0;
    for (int i = 0; i < n && entry < 32; ++entry) {
        uint8_t b[24];
        int len = 0;
        for (; i + 1 < n && cfg[i] != ','; i += 2) {
            int hi = hex_nibble(cfg[i]), lo = hex_nibble(cfg[i + 1]);
            if (hi < 0 || lo < 0 || len == (int)sizeof(b)) {
                break;
            }
            b[len++] = hi << 4 | lo;
        }
        int only = -1;
        if (i < n && cfg[i] == '@') {
            for (only = 0, ++i; i < n && cfg[i] >= '0' && cfg[i] <= '9'; ++i) {
                only = only * 10 + (cfg[i] - '0');
            }
        }
        int after = -1;
        if (i + 4 < n && cfg[i] == '>') {
            int v = 0;
            for (int k = 1; k <= 4; ++k) {
                v = v << 4 | hex_nibble(cfg[i + k]);
            }
            after = v;
            i += 5;
        }
        while (i < n && cfg[i] != ',') {
            ++i;
        }
        ++i;
        if (len >= 2 && after == after_req && (only < 0 || only == (int)CH_NUM(ch)) && !(c->ind_sent & (1u << entry))
            && modem_subscribed(c, b[0], b[1])) {
            c->ind_sent |= 1u << entry;
            modem_reply(s, ch, b[0], 0x00, b[1], b + 2, len - 2);
            modem_log(s, ch, "ch %u profile indication %02x/%02x (%d bytes)", CH_NUM(ch), b[0], b[1], len - 2);
        }
    }
}

/* ---- the virtual SIM (board config sim.*, profile/instance [sim]; docs/research/n8-sim-present-mock.md):
 * sim.present=1 turns the no-SIM answers into an inserted, ready SIM without PIN on a registered home network.
 * Values: sim.imsi (15 digits), sim.mcc / sim.mnc, sim.rat (1 GSM, 2 UMTS), sim.lac, sim.ci. Absent: every
 * no-SIM answer below stays as it was.
 * A host modemstate (hook radio_state, docs/hostbridge/modemstate.md, H-modemstate) overrides sim.present: absent,
 * ready, or PIN/PUK-locked (PIN1 enabled; the TSY's UICC_PIN_REQ verify/unblock answered against the host's codes). */
static bool host_radio(SyborgModemState *s, SybModemRadio *r)
{
    r->sim = r->airplane = -1;
    r->pin[0] = r->puk[0] = 0;
    return s->host->radio_state && s->host->radio_state(s->host_ctx, r);
}

static int sim_state(SyborgModemState *s)
{
    SybModemRadio r;
    if (host_radio(s, &r) && r.sim >= SYB_SIM_ABSENT && r.sim <= SYB_SIM_PUK) {
        return r.sim;
    }
    return modem_config_int(s, "sim.present", 0) != 0 ? SYB_SIM_READY : SYB_SIM_ABSENT;
}

static bool sim_present(SyborgModemState *s)
{
    return sim_state(s) != SYB_SIM_ABSENT;
}

/* PIN1 asked for and not given yet (PIN or PUK state, not verified since reset) */
static bool sim_locked(SyborgModemState *s)
{
    int st = sim_state(s);
    return (st == SYB_SIM_PIN || st == SYB_SIM_PUK) && !s->pin_ok;
}

/* the MTC state the core reports: what the phone last asked for (15 01); before that, the host's radio (airplane ->
   RF_INACTIVE 0A, else NORMAL 01) when it says, else NORMAL (the reset value) */
static uint8_t mtc_effective(SyborgModemState *s)
{
    SybModemRadio r;
    if (!s->mtc_asked && host_radio(s, &r) && r.airplane >= 0) {
        return r.airplane ? 0x0a : 0x01;
    }
    return s->mtc_state;
}

static bool str_is(const char *a, const char *b)
{
    size_t n = strlen(b);
    return strlen(a) == n && !strncmp(a, b, n);
}

bool sybmodem_radio_parse(const char *text, size_t len, SybModemRadio *out)
{
    bool any = false;
    out->sim = out->airplane = -1;
    out->pin[0] = out->puk[0] = 0;
    for (size_t i = 0; i < len;) {
        size_t e = i;
        while (e < len && text[e] != '\n' && text[e] != ';') {
            e++;
        }
        char line[48];
        size_t n = 0;
        for (size_t k = i; k < e && n + 1 < sizeof(line); k++) {
            if (text[k] != ' ' && text[k] != '\t' && text[k] != '\r') {
                line[n++] = text[k];
            }
        }
        line[n] = 0;
        i = e + 1;
        char *v = strchr(line, '=');
        if (line[0] == '#' || !v) {
            continue;
        }
        *v++ = 0;
        if (str_is(line, "sim")) {
            static const char *const names[] = { "absent", "ready", "pin", "puk" };
            for (int k = 0; k < 4; k++) {
                if (str_is(v, names[k])) {
                    out->sim = k;
                }
            }
            if (str_is(v, "present")) {
                out->sim = SYB_SIM_READY;
            }
            any |= out->sim >= 0;
        } else if (str_is(line, "airplane")) {
            if (str_is(v, "1") || str_is(v, "on")) {
                out->airplane = 1;
            } else if (str_is(v, "0") || str_is(v, "off")) {
                out->airplane = 0;
            }
            any |= out->airplane >= 0;
        } else if ((str_is(line, "pin") || str_is(line, "puk")) && strlen(v) < sizeof(out->pin)) {
            strcpy(line[1] == 'i' ? out->pin : out->puk, v);
        }
    }
    return any;
}

/* 3GPP PLMN BCD (MCC 001, MNC 01 -> 00 F1 10) */
static void sim_plmn(SyborgModemState *s, uint8_t out[3])
{
    char mcc[8] = "001", mnc[8] = "01";
    if (modem_config(s, "sim.mcc", mcc, sizeof(mcc)) != 3) {
        strcpy(mcc, "001");
    }
    int nl = modem_config(s, "sim.mnc", mnc, sizeof(mnc));
    if (nl != 2 && nl != 3) {
        strcpy(mnc, "01");
        nl = 2;
    }
    out[0] = (mcc[1] - '0') << 4 | (mcc[0] - '0');
    out[1] = (nl == 3 ? mnc[2] - '0' : 0xf) << 4 | (mcc[2] - '0');
    out[2] = (mnc[1] - '0') << 4 | (mnc[0] - '0');
}

/* NET_MODEM_REG_STATUS payload: cause OK, 2 sub-blocks: NET_REG_INFO_COMMON (status 0 = HOME) and the GSM/WCDMA
 * registration info (sub-block 0x09, 24 bytes: u16 LAC @2, u32 CI @4, PLMN @8, then fields up to @0x16 that
 * nokiatsy reads (0x80e97ffc: @0x0d..0x12, 0x80e83820: @0x0c, 0x14..0x16); a 12-byte block panicked the TSY with
 * "IsiMessage OFFSET Invalid -9") [V reads, I the meaning of those fields, left 0].
 * common8: NET_REG_INFO_COMMON in the BB5 (N95) modem's 8-byte form `00 08 st mode nnames 00 00 00` (PN_NETWORK 0x0A,
 * builder 0xF01EEAA6 [V] docs/research/n95-isi-encoders.md 4.1); otherwise the 4-byte form the N8 (PN_MODEM_NETWORK
 * 0xC8) path has always sent. d holds NET_REG_PAYLOAD_MAX bytes. */
#define NET_REG_PAYLOAD_MAX 34
static int net_reg_payload(SyborgModemState *s, uint8_t *d, bool common8)
{
    int lac = modem_config_int(s, "sim.lac", 1), ci = modem_config_int(s, "sim.ci", 1);
    int c = common8 ? 8 : 4;
    uint8_t p[3];
    sim_plmn(s, p);
    memset(d, 0, NET_REG_PAYLOAD_MAX);
    /* NET_REG_INFO_COMMON {status 0 HOME, selection mode 2 AUTOMATIC} (0 showed "Operator selection: Manual");
       sub-block 0x09 @0x0d = 1, @0x0e = 1, @0x0f = 1: the cell has packet service (nokiatsy 0x80e97ec2 turned 0/0
       into capability 5: MPM saw no packet data for destinations, the browser failed, "Network unavailable") [V
       reads, I meanings]; [0x0e] is a mapped value 01..03 in the real modem, so 1 is legal [V 4.1] */
    const uint8_t hdr[6] = { 0x00, 0x02, 0x00, (uint8_t)c, 0x00, 0x02 };
    memcpy(d, hdr, sizeof(hdr));
    uint8_t *b = d + 2 + c;
    const uint8_t gsm[9] = { 0x09, 0x18, (uint8_t)(lac >> 8), (uint8_t)lac, (uint8_t)(ci >> 24), (uint8_t)(ci >> 16),
                             (uint8_t)(ci >> 8), (uint8_t)ci, p[0] };
    memcpy(b, gsm, sizeof(gsm));
    b[9] = p[1];
    b[10] = p[2];
    b[0x0d] = 1;
    b[0x0e] = 1;
    b[0x0f] = 1;
    return 2 + c + 0x18;
}

/* NET_RAT_INFO sub-block 0x2C after `00 01` (cause OK, nsb 1): rat 1 GSM / 2 UMTS. long8: the BB5 (N95) modem's
 * 8-byte form, GSM `2C 08 01 01 00 00 00 00`, UMTS `2C 08 02 00 00 00 00 00` (0xF01EF884 / 0xF01EF8BA [V]
 * n95-isi-encoders.md 4.1, 11.5 item 7); else the 4-byte `2C 04 rat 00` of the N8 path. Returns the length. */
static int net_rat_payload(SyborgModemState *s, uint8_t *d, bool long8)
{
    uint8_t rat = (uint8_t)modem_config_int(s, "sim.rat", 2);
    memset(d, 0, 10);
    d[0] = 0x00;
    d[1] = 0x01;
    d[2] = 0x2c;
    d[3] = long8 ? 0x08 : 0x04;
    d[4] = rat;
    if (long8 && rat == 1) {
        d[5] = 0x01;
    }
    return long8 ? 10 : 6;
}

/* PN_SIM with a SIM: true when answered */
static bool sim_request(SyborgModemState *s, uint32_t ch, const uint8_t *m, uint32_t len, uint8_t tid, uint8_t id)
{
    uint8_t svc = len > 10 ? m[10] : 0;
    switch (id) {
    case 0xc0:                      /* SIM_STATUS: service 0 -> the N95 modem's ready state (state 8): `00 01 01 b5 00 00`,
                                       b5 = 00 (no card flag bit 7, not the value-4 case) [V] n95-isi-encoders.md 9.1, 11.5
                                       item 12 (was {00 01 00 FF 00 00}); SIM lock service 01 -> 01 (no lock); others as
                                       configured below (modem.simst) */
        if (svc == 0x00) {
            const uint8_t d[6] = { 0x00, 0x01, 0x01, 0x00, 0x00, 0x00 };
            modem_reply(s, ch, RES_SIM, tid, 0xc1, d, 6);
            return true;
        }
        return false;
    case 0x1d: {                    /* READ_IMSI {2D 00} -> 1E {2D, 01 OK, 3GPP EF_IMSI: len 8, digit 1 + parity 9,
                                       then BCD low nibble first} (nokiatsy 0x80e7ce4a) [V] */
        char imsi[20] = "001010123456789";
        int n = modem_config(s, "sim.imsi", imsi, sizeof(imsi));
        if (n < 6 || n > 15) {
            strcpy(imsi, "001010123456789");
            n = 15;
        }
        uint8_t d[11] = { svc, 0x01, 0x08 };
        memset(d + 3, 0xff, 8);
        d[3] = (imsi[0] - '0') << 4 | (n & 1 ? 0x9 : 0x1);
        for (int i = 1; i < n; i += 2) {
            uint8_t lo = imsi[i] - '0', hi = i + 1 < n ? imsi[i + 1] - '0' : 0xf;
            d[3 + (i + 1) / 2] = hi << 4 | lo;
        }
        modem_reply(s, ch, RES_SIM, tid, 0x1e, d, sizeof(d));
        return true;
    }
    case 0x19: {                    /* SIM read service 2F -> 1A {2F, 24 data not available, 00 00 00 00}: the N95 modem's
                                       SIM-present "not available" answer is 6 data bytes [V] n95-isi-encoders.md 9.1, 11.5
                                       item 10 (no SIM: the table's {2F FB}) */
        const uint8_t d[6] = { svc, 0x24 };
        modem_reply(s, ch, RES_SIM, tid, 0x1a, d, 6);
        return true;
    }
    case 0x33: {                    /* {3E 00} at start-up -> 34 {3E, 01 OK, 50-byte name (UCS-2?), empty}: nokiatsy
                                       0x80e85720 reads [11] == 1, then 0x32 bytes from [12] [V reads, I meaning].
                                       Unanswered, the TSY waited 60 s and start-up with it (161 s instead of ~100) */
        uint8_t d[52] = { svc, 0x01 };
        modem_reply(s, ch, RES_SIM, tid, 0x34, d, sizeof(d));
        return true;
    }
    case 0x2d:                      /* SIM_NETWORK_INFO {04 00} = home PLMN (S60 3rd nokiatsy 0x808ca216 [V]) -> 2E {04,
                                       01 OK, 00 00 00, 01, sb 01A7 (id16 len16) {[4] 01, [6..8] PLMN, [0xb] name length
                                       0}}: the TSY's home-network cache; without it RMobilePhone::GetHomeNetwork
                                       gave -1 and the N95's provisioning engine left (docs/research/n95-oma-cp.md) */
        if (svc == 0x04 && modem_config_int(s, "modem.hplmn", 0)) {   /* declared: [modem] sim_home_plmn */
            uint8_t d[6 + 16] = { 0x04, 0x01, 0x00, 0x00, 0x00, 0x01, 0x01, 0xa7, 0x00, 0x10, 0x01 };
            sim_plmn(s, d + 6 + 6);
            modem_reply(s, ch, RES_SIM, tid, 0x2e, d, sizeof(d));
            return true;
        }
        return false;
    case 0xbc: {                    /* SMS parameters (SMSP) read {svc, 0} for ETel 22028 GetSmspListPhase1 ->
                                       BD {svc, 24 not available}: nokiatsy 0x80e903da completes the request with
                                       -2 and reads nothing past [11]; {01 01 00} would start a service-52 read
                                       (GPT Astra review of the decompile). Unanswered, the SMS stack waited 30 s */
        const uint8_t d[2] = { svc, 0x24 };
        modem_reply(s, ch, RES_SIM, tid, 0xbd, d, 2);
        return true;
    }
    case 0x29:                      /* mode flags: svc 35 -> 01 OK, [12] 0; svc 36 (set) -> 01 OK [V parse] */
        if (svc == 0x35) {
            const uint8_t d[6] = { 0x35, 0x01, 0x00, 0x00, 0x00, 0x00 };
            modem_reply(s, ch, RES_SIM, tid, 0x2a, d, 6);
            return true;
        }
        if (svc == 0x36) {
            const uint8_t d[2] = { 0x36, 0x01 };
            modem_reply(s, ch, RES_SIM, tid, 0x2a, d, 2);
            return true;
        }
        return false;
    }
    return false;
}

/* ---- packet data with a SIM (docs/research/n8-packet-data-mock.md 1): PN_PIPE (D9) and PN_GPDS (31), control
 * plane only. Layouts from the reference names and the TSY's requests [I where marked]. Address/DNS from
 * sim.ip / sim.dns (dotted IPv4, default slirp's 10.0.2.15 / 10.0.2.3). */
static void ip4(SyborgModemState *s, const char *key, const char *dflt, uint8_t out[4])
{
    char b[20];
    unsigned a[4];
    if (modem_config(s, key, b, sizeof(b)) <= 0 || modem_scan_uints(b, '.', a, 4) != 4) {
        modem_scan_uints(dflt, '.', a, 4);
    }
    for (int i = 0; i < 4; i++) {
        out[i] = a[i];
    }
}

/* ---- packet data, data plane: the active context's IP packets go through its DATAPORT channel as ISA data
 * (raw IPv4, rawip.nif, docs/research/n8-packet-data-mock.md 2) and to the host network as Ethernet frames:
 * to slirp's gateway, from a MAC of our own; the modem answers slirp's ARP for the context's address. */
static const uint8_t data_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x99 };
static const uint8_t gw_mac[6] = { 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02 };

/* The phone's packet-data receive buffer is 1402 bytes (iscpeer DataReceive; a 1428-byte packet from the host gave
 * KErrOverflow and the browser's TCP stalled, n8-delight 2026-11-12): MTU sim.mtu (default 1400). Outgoing SYNs get
 * their MSS clamped to MTU - 40 so the host never sends bigger TCP segments; other incoming IPv4 packets over the
 * MTU are fragmented here (the phone reassembles). */
static int data_mtu(SyborgModemState *s)
{
    int mtu = modem_config_int(s, "sim.mtu", 1400);
    return mtu < 576 ? 576 : mtu > 1402 ? 1402 : mtu;      /* the guest's DataReceive buffer is 1402 bytes */
}

static uint32_t csum_add(uint32_t sum, const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i + 1 < n; i += 2) {
        sum += p[i] << 8 | p[i + 1];
    }
    if (n & 1) {
        sum += p[n - 1] << 8;
    }
    return sum;
}

static uint16_t csum_fold(uint32_t sum)
{
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return ~sum;
}

/* the TCP checksum of an IPv4 packet d (IP header ihl bytes, total len), pseudo-header included */
static void tcp_checksum(uint8_t *d, uint32_t ihl, uint32_t len)
{
    uint8_t *t = d + ihl;
    uint32_t tl = len - ihl;
    uint32_t sum = csum_add(0, d + 12, 8) + 6 + tl;
    t[16] = t[17] = 0;
    uint16_t c = csum_fold(csum_add(sum, t, tl));
    t[16] = c >> 8;
    t[17] = c & 0xff;
}

static void data_clamp_mss(SyborgModemState *s, uint8_t *d, uint32_t len)
{
    uint32_t ihl = (d[0] & 15) * 4, tot = d[2] << 8 | d[3];
    if (ihl < 20 || tot != len || len < ihl + 20 || d[9] != 6 || (d[6] & 0x3f) || d[7]) {
        return;                     /* not TCP, or a fragment */
    }
    uint8_t *t = d + ihl;
    uint32_t doff = (t[12] >> 4) * 4;
    if (!(t[13] & 0x02) || doff < 20 || ihl + doff > len) {
        return;                     /* not a SYN */
    }
    uint16_t want = data_mtu(s) - 40;
    for (uint32_t o = 20; o + 1 < doff;) {
        uint8_t kind = t[o];
        if (kind == 0) {
            break;
        }
        if (kind == 1) {
            o++;
            continue;
        }
        uint8_t ol = t[o + 1];
        if (ol < 2 || o + ol > doff) {
            break;
        }
        if (kind == 2 && ol == 4) {
            uint16_t mss = t[o + 2] << 8 | t[o + 3];
            if (mss > want) {
                t[o + 2] = want >> 8;
                t[o + 3] = want & 0xff;
                tcp_checksum(d, ihl, len);     /* whole recompute: the option may sit at an odd offset */
            }
            return;
        }
        o += ol;
    }
}

static uint16_t ip_csum(const uint8_t *h, uint32_t n)
{
    return csum_fold(csum_add(0, h, n));
}

static void data_from_guest(SyborgModemState *s, uint32_t ch, const uint8_t *d, uint32_t len)
{
    if (s->data_tx++ < 4) {
        modem_log(s, ch, "ch %u GPDS: data out %u bytes %02x %02x %02x %02x", CH_NUM(ch), len,
                  len > 0 ? d[0] : 0, len > 1 ? d[1] : 0, len > 2 ? d[2] : 0, len > 3 ? d[3] : 0);
    }
    if (!s->host->net_present(s->host_ctx) || len == 0 || len > 1500 || (d[0] >> 4) != 4) {
        return;                     /* not IPv4 (framing to be learnt from the log above) */
    }
    uint8_t f[1514];
    memcpy(f, gw_mac, 6);
    memcpy(f + 6, data_mac, 6);
    f[12] = 0x08;
    f[13] = 0x00;
    memcpy(f + 14, d, len);
    data_clamp_mss(s, f + 14, len);
    s->host->net_send(s->host_ctx, f, 14 + len);
}

bool sybmodem_net_can_receive(SyborgModemState *s)
{
    return s->port[s->data_port].count < MODEM_FIFO - 4;
}

size_t sybmodem_net_receive(SyborgModemState *s, const uint8_t *buf, size_t size)
{
    uint8_t ip[4];
    ip4(s, "sim.ip", "10.0.2.15", ip);
    if (size >= 42 && buf[12] == 0x08 && buf[13] == 0x06 && buf[21] == 1 && !memcmp(buf + 38, ip, 4)) {
        uint8_t r[42];              /* ARP request for the context's address -> reply from our MAC */
        memcpy(r, buf + 6, 6);
        memcpy(r + 6, data_mac, 6);
        memcpy(r + 12, buf + 12, 8);
        r[21] = 2;
        memcpy(r + 22, data_mac, 6);
        memcpy(r + 28, ip, 4);
        memcpy(r + 32, buf + 22, 10);
        s->host->net_send(s->host_ctx, r, 42);
        return size;
    }
    if (size < 34 || buf[12] != 0x08 || buf[13] != 0x00 || !s->data_ch) {
        return size;                /* not IPv4, or no active context: dropped */
    }
    uint32_t key = s->chan_key[s->data_port][s->data_ch];
    if (!key) {
        return size;
    }
    if (s->data_rx++ < 4) {
        modem_log(s, key, "ch %u GPDS: data in %u bytes", s->data_ch, (unsigned)size - 14);
    }
    const uint8_t *ipp = buf + 14;
    uint32_t n = size - 14, ihl = (ipp[0] & 15) * 4, mtu = data_mtu(s);
    uint32_t tot = ipp[2] << 8 | ipp[3];
    if ((ipp[0] >> 4) != 4 || ihl < 20 || tot < ihl || tot > n) {
        return size;                /* not a well-formed IPv4 packet: dropped */
    }
    if (tot <= mtu) {
        modem_push(s, RX_DATA, key, ipp, tot);     /* the IP length: Ethernet padding is not part of it */
        return size;
    }
    if (ipp[6] & 0x40) {            /* DF set and too big (TCP is clamped, so rare): dropped */
        if (s->df_drops++ < 4) {
            modem_log(s, key, "ch %u GPDS: %u-byte packet with DF over MTU %u dropped", s->data_ch, tot, mtu);
        }
        return size;
    }
    /* IPv4 fragmentation: payload in multiples of 8 bytes, offsets added to the packet's own; options without the
       copy bit only in the first fragment */
    uint32_t payload = tot - ihl;
    uint32_t off0 = ((ipp[6] & 0x1f) << 8 | ipp[7]) * 8;
    bool more0 = ipp[6] & 0x20;
    uint8_t opts[40];
    uint32_t nopt = 0;
    for (uint32_t o = 20; o < ihl;) {
        uint8_t ty = ipp[o];
        uint32_t ol = ty == 0 || ty == 1 ? 1 : (o + 1 < ihl ? ipp[o + 1] : 0);
        if (ty == 0 || ol < 1 || o + ol > ihl) {
            break;
        }
        if (ty & 0x80) {
            memcpy(opts + nopt, ipp + o, ol);
            nopt += ol;
        }
        o += ol;
    }
    while (nopt & 3) {
        opts[nopt++] = 0;           /* end of options padding */
    }
    uint32_t ihl2 = 20 + nopt;
    uint32_t nfrag = 0;
    for (uint32_t o = 0, h = ihl; o < payload; nfrag++, h = ihl2) {
        o += MIN((mtu - h) & ~7u, payload - o);
    }
    if (off0 + payload > 0xffff || nfrag > MODEM_FIFO / 2) {
        return size;                /* impossible geometry */
    }
    if (s->port[s->data_port].count + nfrag + 1 > MODEM_FIFO) {
        return 0;                   /* no room for the whole batch: QEMU keeps it, retried when the guest reads */
    }
    uint8_t fr[1500];
    for (uint32_t o = 0, first = 1; o < payload; first = 0) {
        uint32_t h = first ? ihl : ihl2;
        uint32_t m = MIN((mtu - h) & ~7u, payload - o);
        bool more = more0 || o + m < payload;
        uint32_t fo = (off0 + o) / 8;
        memcpy(fr, ipp, 20);
        if (first) {
            memcpy(fr + 20, ipp + 20, ihl - 20);
        } else {
            memcpy(fr + 20, opts, nopt);
        }
        fr[0] = 0x40 | (h / 4);
        memcpy(fr + h, ipp + ihl + o, m);
        fr[2] = (h + m) >> 8;
        fr[3] = (h + m) & 0xff;
        fr[6] = (more ? 0x20 : 0) | ((fo >> 8) & 0x1f);
        fr[7] = fo & 0xff;
        fr[10] = fr[11] = 0;
        uint16_t c = ip_csum(fr, h);
        fr[10] = c >> 8;
        fr[11] = c & 0xff;
        modem_push(s, RX_DATA, key, fr, h + m);
        o += m;
    }
    return size;
}


static bool pipe_request(SyborgModemState *s, uint32_t ch, const uint8_t *m, uint32_t len, uint8_t tid, uint8_t id)
{
    uint8_t h = len > 10 ? m[10] : 0;
    switch (id) {
    case 0x00: {                    /* PIPE_CREATE {state_after, prio, pep1 dev obj type, fill, pep2 dev obj type,
                                       fill} -> 01 {handle, 00 ok, 00, 00} (handle 01.., never FF) [I] */
        if (++s->pipe_next == 0xff || s->pipe_next == 0) {
            s->pipe_next = 1;
        }
        const uint8_t d[4] = { s->pipe_next, 0x00, 0x00, 0x00 };
        modem_reply(s, ch, 0xd9, tid, 0x01, d, 4);
        /* the pipe controller connects each PEP: PEP_CONNECT_REQ to pep1 (a guest object, dev 6C: DATAPORT's channel,
           object = channel number) {handle, state_after, other pep type, fill, nsb 0} [I layout] */
        uint8_t obj = len > 13 ? m[13] : 0;
        uint32_t pk = len > 13 && m[12] == 0x6c && obj < MODEM_CHANNELS ? s->chan_key[CH_PORT(ch)][obj] : 0;
        s->pipe_pep_ch[s->pipe_next] = pk ? obj : 0;
        if (pk) {
            const uint8_t c[6] = { s->pipe_next, len > 10 ? m[10] : 0, len > 18 ? m[18] : 0x04, 0x00, 0x00, 0x00 };
            modem_reply(s, pk, 0xd9, 0x00, 0x40, c, 6);
            modem_log(s, pk, "ch %u GPDS: PEP_CONNECT pipe %u", obj, s->pipe_next);
        }
        modem_log(s, ch, "ch %u GPDS: pipe %u created (pep1 %02x/%02x, pep2 %02x/%02x)", CH_NUM(ch), s->pipe_next,
                  len > 13 ? m[12] : 0, len > 13 ? m[13] : 0, len > 17 ? m[16] : 0, len > 17 ? m[17] : 0);
        return true;
    }
    case 0x02: case 0x04: case 0x06: case 0x0a: {   /* REMOVE / RESET / ENABLE / DISABLE {handle} -> id+1 {handle, 00} */
        const uint8_t d[2] = { h, 0x00 };
        modem_reply(s, ch, 0xd9, tid, id + 1, d, 2);
        uint8_t obj = s->pipe_pep_ch[h];
        uint32_t pk = obj ? s->chan_key[CH_PORT(ch)][obj] : 0;
        if (pk && (id == 0x06 || id == 0x0a || id == 0x02)) {   /* PEP_ENABLE 46 / PEP_DISABLE 4A / PEP_DISCONNECT 42 */
            const uint8_t e[2] = { h, 0x00 };
            uint8_t pid = id == 0x06 ? 0x46 : id == 0x0a ? 0x4a : 0x42;
            modem_reply(s, pk, 0xd9, 0x00, pid, e, 2);
            modem_log(s, pk, "ch %u GPDS: PEP %02x pipe %u", obj, pid, h);
            if (id == 0x02) {
                s->pipe_pep_ch[h] = 0;
            }
        }
        return true;
    }
    case 0x41: case 0x43: case 0x47: case 0x4b:      /* the guest PEP's answers to ours */
        modem_log(s, ch, "ch %u GPDS: PEP answer %02x {%02x %02x}", CH_NUM(ch), id, h, len > 11 ? m[11] : 0);
        return true;
    }
    return false;
}

static bool gpds_request(SyborgModemState *s, uint32_t ch, const uint8_t *m, uint32_t len, uint8_t tid, uint8_t id)
{
    uint8_t cid = len > 10 ? m[10] : 0;
    switch (id) {
    case 0x02: {                    /* CONTEXT_ID_CREATE -> 03 {cid, 01 OK} + 04 IND {cid} */
        if (++s->gpds_cid == 0 || s->gpds_cid >= 0xfe) {
            s->gpds_cid = 1;
        }
        const uint8_t d[2] = { s->gpds_cid, 0x01 };
        modem_reply(s, ch, 0x31, tid, 0x03, d, 2);
        modem_reply(s, ch, 0x31, 0x00, 0x04, d, 1);
        modem_log(s, ch, "ch %u GPDS: context %u", CH_NUM(ch), s->gpds_cid);
        return true;
    }
    case 0x00: case 0x20: case 0x06: {   /* LL_CONFIGURE {cid, pipe, type} / LL_BIND / CONTEXT_CONFIGURE {cid, pdp
                                       type, ...sub-blocks incl. APN} -> id+1 {cid, 01 OK} */
        const uint8_t d[2] = { cid, 0x01 };
        modem_reply(s, ch, 0x31, tid, id + 1, d, 2);
        if (id == 0x06 && cid != 0xfe && len > 16) {   /* {cid, pdp type, ..., [15] nsb, sub-blocks from 16} */
            s->gpds_pdp_type = m[11];
            for (uint32_t o = 16; o + 2 <= len && m[o + 1] >= 2; o += m[o + 1]) {
                if (m[o] == 0x05 && m[o + 1] <= sizeof(s->gpds_apn) && o + m[o + 1] <= len) {
                    memcpy(s->gpds_apn, m + o, m[o + 1]);
                    s->gpds_apn_len = m[o + 1];
                }
            }
        }
        if (id == 0x06 && cid != 0xfe) {
            modem_log(s, ch, "ch %u GPDS: context %u configured (pdp type %02x)", CH_NUM(ch), cid, len > 11 ? m[11] : 0);
        }
        return true;
    }
    case 0x08: {                    /* CONTEXT_ACTIVATE {cid, ...} -> 09 {cid, 01, 00}; ACTIVATING_IND 25 (below);
                                       CONTEXT_ACTIVATE_IND 0A {cid, nsb 3: PDP address 04, primary DNS 0D,
                                       secondary DNS 0E (id, len 8, fill, addr len 4, IPv4)}; TRANSFER_STATUS_IND
                                       1E {01, 00} [I layouts] */
        const uint8_t r[3] = { cid, 0x01, 0x00 };
        modem_reply(s, ch, 0x31, tid, 0x09, r, 3);
        /* ACTIVATING_IND completes RPacketContext::Activate (nokiatsy 0x80e99b7a): {cid, fill, pdp type, fill,
           fill, nsb, APN sub-block of the configure request} (docs/research/n8-activate-completion.md) [V] */
        uint8_t a[6 + sizeof(s->gpds_apn)] = { cid, 0x00, s->gpds_pdp_type ? s->gpds_pdp_type : 0x21, 0x00, 0x00,
                                               s->gpds_apn_len ? 0x01 : 0x00 };
        memcpy(a + 6, s->gpds_apn, s->gpds_apn_len);
        modem_reply(s, ch, 0x31, 0x00, 0x25, a, 6 + s->gpds_apn_len);
        uint8_t ip[4], dns[4];
        ip4(s, "sim.ip", "10.0.2.15", ip);
        ip4(s, "sim.dns", "10.0.2.3", dns);
        const uint8_t ind[26] = { cid, 0x03,
                                  0x04, 0x08, 0x00, 0x04, ip[0], ip[1], ip[2], ip[3],
                                  0x0d, 0x08, 0x00, 0x04, dns[0], dns[1], dns[2], dns[3],
                                  0x0e, 0x08, 0x00, 0x04, dns[0], dns[1], dns[2], dns[3] };
        modem_reply(s, ch, 0x31, 0x00, 0x0a, ind, sizeof(ind));
        const uint8_t t[2] = { 0x01, 0x02 };   /* TRANSFER_STATUS_IND {01 available, cause 02 attached}: the 701's
                                                  TSY (0x80f74bca) panics TSY_GPDS 0x20D0000+cause outside 2..11 */
        modem_reply(s, ch, 0x31, 0x00, 0x1e, t, 2);
        for (int p = 255; p > 0; p--) {     /* the newest pipe with a guest PEP carries this context's data [I] */
            if (s->pipe_pep_ch[p]) {
                s->data_ch = s->pipe_pep_ch[p];
                s->data_port = CH_PORT(ch);
                break;
            }
        }
        modem_log(s, ch, "ch %u GPDS: context %u active, %u.%u.%u.%u, data on channel %u", CH_NUM(ch), cid, ip[0],
                  ip[1], ip[2], ip[3], s->data_ch);
        s->host->net_flush(s->host_ctx);
        return true;
    }
    case 0x0b: {                    /* CONTEXT_DEACTIVATE {cid} -> 0C {cid, 01} + 0D IND {cid, 00} */
        const uint8_t d[2] = { cid, 0x01 }, i[2] = { cid, 0x00 };
        s->data_ch = 0;
        modem_reply(s, ch, 0x31, tid, 0x0c, d, 2);
        modem_reply(s, ch, 0x31, 0x00, 0x0d, i, 2);
        return true;
    }
    case 0x13: {                    /* ATTACH -> 14 {01 OK, 01 attached, 00} + 15 IND {01} */
        s->gpds_attached = 1;
        s->gpds_detached = 0;
        const uint8_t d[3] = { 0x01, 0x01, 0x00 }, i[2] = { 0x01, 0x00 };
        modem_reply(s, ch, 0x31, tid, 0x14, d, 3);
        modem_reply(s, ch, 0x31, 0x00, 0x15, i, 2);
        return true;
    }
    case 0x16: {                    /* DETACH -> 17 {01, 00} + 18 IND {00} */
        s->gpds_attached = 0;
        s->gpds_detached = 1;
        s->data_ch = 0;                 /* no packet data while detached */
        const uint8_t d[2] = { 0x01, 0x00 }, i[2] = { 0x00, 0x00 };
        modem_reply(s, ch, 0x31, tid, 0x17, d, 2);
        modem_reply(s, ch, 0x31, 0x00, 0x18, i, 2);
        return true;
    }
    case 0x19: {                    /* STATUS -> 1A: nokiatsy 0x80e97b14 reads [10] (attach status) and [0x14]
                                       (left 0) [V reads]: 12 bytes (a 6-byte reply panicked the TSY, OFFS -9) */
        const uint8_t d[12] = { s->gpds_attached || (!s->gpds_detached && modem_config_int(s, "sim.attached", 1)) };   /* attached unless the phone detached: the network
                                                           attaches at registration, as most do; MPM's availability
                                                           check for a destination wants an attached packet service */
        modem_reply(s, ch, 0x31, tid, 0x1a, d, 12);
        return true;
    }
    case 0x54: {                    /* Belle FP2 (701) at start-up {02 01, sb A5 {00 00 00 01 00 00}} -> 55 {02, 01 OK,
                                       ...} [I: unknown request, answered as accepted; unanswered, the 701's TSY refused
                                       packet contexts (-4180) without asking the modem] */
        uint8_t d[8] = { len > 10 ? m[10] : 0, 0x01 };
        modem_reply(s, ch, 0x31, tid, 0x55, d, sizeof(d));
        return true;
    }
    case 0x3a: {                    /* CONTEXTS_CLEAR -> 3B {01} */
        s->data_ch = 0;
        const uint8_t d[2] = { 0x01, 0x00 };
        modem_reply(s, ch, 0x31, tid, 0x3b, d, 2);
        return true;
    }
    }
    return false;
}

/* ---- PN_UICC (0x8C) with a SIM, Belle FP2 (701, 808): a UICC card with one active USIM, PIN disabled, and the
 * elementary files the TSY reads. Layouts from the public references (docs/research/isi-external-references.md
 * sections 1-2: oFono uicc.h/uicc.c as naming/layout reference) and the 701's own requests [I where marked].
 * Responses: {svc, status (00 OK, 01 FAIL), details, fill, fill/card type, nsb, id16/len16 sub-blocks}. */
static const uint8_t usim_aid[16] = { 0xa0, 0x00, 0x00, 0x00, 0x87, 0x10, 0x02, 0xff,
                                      0xff, 0xff, 0xff, 0x89, 0x06, 0x03, 0x00, 0x00 };

/* the contents of an elementary file of the virtual SIM, NULL if absent */
static int uicc_file(SyborgModemState *s, uint16_t ef, uint8_t *out, int max)
{
    char v[24];
    int n;
    switch (ef) {
    case 0x2f05: case 0x6f05:       /* EF_PL / EF_LI: language "en" */
        memset(out, 0xff, max);
        out[0] = 'e';
        out[1] = 'n';
        return max;
    case 0x6f38:                    /* EF_UST: no optional USIM services (FDN, ACL, ... off: nothing more to check) */
        memset(out, 0x00, 8);
        return 8;
    case 0x6fad: {                  /* EF_AD: normal operation, MNC length (2 or 3) */
        const uint8_t ad[4] = { 0x00, 0x00, 0x00, (uint8_t)(modem_config(s, "sim.mnc", v, sizeof(v)) == 3 ? 3 : 2) };
        memcpy(out, ad, 4);
        return 4;
    }
    case 0x6f07: {                  /* EF_IMSI: length 8, digit 1 + parity, BCD low nibble first */
        n = modem_config(s, "sim.imsi", v, sizeof(v));
        if (n < 6 || n > 15) {
            strcpy(v, "001010123456789");
            n = 15;
        }
        memset(out, 0xff, 9);
        out[0] = 0x08;
        out[1] = (v[0] - '0') << 4 | (n & 1 ? 0x9 : 0x1);
        for (int i = 1; i < n; i += 2) {
            out[1 + (i + 1) / 2] = (i + 1 < n ? v[i + 1] - '0' : 0xf) << 4 | (v[i] - '0');
        }
        return 9;
    }
    case 0x2fe2: {                  /* EF_ICCID: 10 bytes, BCD low nibble first (test value) */
        const uint8_t iccid[10] = { 0x98, 0x00, 0x10, 0x10, 0x32, 0x54, 0x76, 0x98, 0x10, 0xf2 };
        memcpy(out, iccid, 10);
        return 10;
    }
    case 0x6f46: {                  /* EF_SPN: display condition, name (GSM default alphabet ~ ASCII), FF fill */
        memset(out, 0xff, 17);
        out[0] = 0x00;
        n = modem_config(s, "sim.spn", v, sizeof(v));
        if (n <= 0) {
            strcpy(v, "qembian");
            n = 7;
        }
        memcpy(out + 1, v, MIN(n, 16));
        return 17;
    }
    }
    return -1;
}

static void uicc_resp(SyborgModemState *s, uint32_t ch, uint8_t tid, uint8_t rid, uint8_t svc, uint8_t status,
                      uint8_t b14, const uint8_t *sbs, int sbs_len, int nsb)
{
    uint8_t d[600];
    if (sbs_len > (int)sizeof(d) - 6) {
        return;
    }
    d[0] = svc; d[1] = status; d[2] = 0x00; d[3] = 0x00; d[4] = b14; d[5] = nsb;
    memcpy(d + 6, sbs, sbs_len);
    modem_reply(s, ch, 0x8c, tid, rid, d, 6 + sbs_len);
}

/* a UICC indication (CARD_IND 05, PIN_IND 0B: {service, key/0, 0, status/type, 0, 0}) to channel ch (0 = none) and to
   every other channel that subscribed to it */
static void uicc_ind(SyborgModemState *s, uint32_t ch, uint8_t id, const uint8_t d[6], const char *what)
{
    for (unsigned p = 0; p < MODEM_PORTS; p++) {
        for (unsigned n = 0; n < MODEM_CHANNELS; n++) {
            uint32_t key = s->chan_key[p][n];
            if (key && (key == ch || modem_subscribed(modem_chan(s, key), 0x8c, id))) {
                modem_reply(s, key, 0x8c, 0x00, id, d, 6);
                modem_log(s, key, "ch %u SIM: UICC %s indication", CH_NUM(key), what);
            }
        }
    }
}

/* UICC_PIN_REQ 11 verify / 12 unblock with a host PIN- or PUK-locked card (H-modemstate). Request sub-blocks from
 * [16] [V layout: nokiatsy README "UICC_PIN_REQ"]: 08 {key, role 02 = the code / 01 = the new PIN, len, digits}, 0A
 * {key, len, PUK}; read with 16-bit (00 id, len16) or 8-bit (id, len) headers [I which one]. Right code: 0A {svc, 00
 * OK} and PIN_IND 0B {84 verified}; wrong: 0A {svc, 01} + sub-block 0020 with the card's status word (63 Cx = x tries
 * left, 69 83 blocked) [V the TSY's error table, I the sub-block bytes before SW1]; the last try blocks PIN1 (PIN_IND
 * 82: the phone asks for the PUK). */
static void uicc_pin_verify(SyborgModemState *s, uint32_t ch, uint8_t tid, uint8_t svc, const uint8_t *m, uint32_t len)
{
    SybModemRadio r;
    host_radio(s, &r);
    char code[9] = "", newpin[9] = "", puk[9] = "";
    for (uint32_t o = 16; o + 2 <= len;) {
        bool wide = m[o] == 0x00;
        uint32_t sid = wide ? (o + 4 <= len ? m[o + 1] : 0) : m[o];
        uint32_t sl = wide ? (o + 4 <= len ? (uint32_t)(m[o + 2] << 8 | m[o + 3]) : 0) : m[o + 1];
        uint32_t b = o + (wide ? 4 : 2);
        if (sl < (wide ? 4u : 2u) || o + sl > len) {
            break;
        }
        uint32_t end = o + sl;
        if (sid == 0x08 && b + 3 <= end) {
            uint32_t n = m[b + 2] < 8 ? m[b + 2] : 8;
            char *dst = m[b + 1] == 0x01 ? newpin : code;
            for (uint32_t k = 0; k < n && b + 3 + k < end; k++) {
                dst[k] = (char)m[b + 3 + k];
                dst[k + 1] = 0;
            }
        } else if (sid == 0x0a && b + 2 <= end) {
            uint32_t n = m[b + 1] < 8 ? m[b + 1] : 8;
            for (uint32_t k = 0; k < n && b + 2 + k < end; k++) {
                puk[k] = (char)m[b + 2 + k];
                puk[k + 1] = 0;
            }
        }
        o = end;
    }
    const char *want = svc == 0x11 ? (r.pin[0] ? r.pin : "1234") : (r.puk[0] ? r.puk : "12345678");
    const char *got = svc == 0x11 ? code : puk;
    bool blocked = (r.sim == SYB_SIM_PUK || !s->pin_tries) && !s->pin_ok;
    bool ok = (svc == 0x12 || !blocked) && strlen(got) == strlen(want) && !strncmp(got, want, strlen(want));
    modem_log(s, ch, "ch %u SIM: UICC PIN %s %s", CH_NUM(ch), svc == 0x11 ? "verify" : "unblock", ok ? "ok" : "wrong");
    if (ok) {
        static const uint8_t verified[6] = { 0x84, 0x01, 0x00, 0x40, 0x00, 0x00 };
        s->pin_ok = true;
        s->pin_tries = 3;
        uicc_resp(s, ch, tid, 0x0a, svc, 0x00, 0x00, NULL, 0, 0);
        uicc_ind(s, ch, 0x0b, verified, "PIN verified");
        return;
    }
    if (svc == 0x11 && !blocked && s->pin_tries) {
        s->pin_tries--;
    }
    bool now_blocked = svc == 0x11 && (blocked || !s->pin_tries);
    uint8_t sb[8] = { 0x00, 0x20, 0x00, 0x08, 0x00, 0x00, 0x63, (uint8_t)(0xc0 | (svc == 0x11 ? s->pin_tries : 9)) };
    if (now_blocked) {
        sb[6] = 0x69;
        sb[7] = 0x83;
    }
    uicc_resp(s, ch, tid, 0x0a, svc, 0x01, 0x00, sb, 8, 1);
    if (now_blocked && !blocked) {
        static const uint8_t pin_blocked[6] = { 0x82, 0x01, 0x00, 0x40, 0x00, 0x00 };
        uicc_ind(s, ch, 0x0b, pin_blocked, "PIN blocked");
    }
}

static bool uicc_request(SyborgModemState *s, uint32_t ch, const uint8_t *m, uint32_t len, uint8_t tid, uint8_t id)
{
    uint8_t svc = len > 10 ? m[10] : 0;
    switch (id) {
    case 0x21: {                    /* 808 NFC server (SWP/connector request {F7}) -> 22 {svc, 01 FAIL, 00 00 00, nsb 0}, the
                                       generic UICC failure the TSY already handles: unanswered, the NFC server's
                                       ETel requests (36000/36003) stayed pending, its rendezvous never came and
                                       Settings (which starts it synchronously) hung (review of the 808 trace,
                                       2026-11-12) [I meaning; layout as every UICC response] */
        uint8_t d[6] = { len > 10 ? m[10] : 0, 0x01, 0, 0, 0, 0 };
        modem_reply(s, ch, 0x8c, tid, 0x22, d, sizeof(d));
        return true;
    }
    case 0x03:                      /* CARD: C5 status get -> type 02 UICC, CARD_STATUS sb {.., type 02, 21 READY} */
        if (svc == 0xc5) {
            const uint8_t sb[8] = { 0x00, 0x01, 0x00, 0x08, 0x00, 0x00, 0x02, 0x21 };
            uicc_resp(s, ch, tid, 0x04, svc, 0x00, 0x02, sb, 8, 1);
            return true;
        }
        return false;
    case 0x06:                      /* APPLICATION */
        if (svc == 0x01) {          /* APPL_LIST: one USIM {.., type 02, appl id 01, status 30 ACTIVE, AID} */
            uint8_t sb[28] = { 0x00, 0x02, 0x00, 0x1c, 0x00, 0x00, 0x02, 0x01, 0x30, 0x10 };
            memcpy(sb + 10, usim_aid, 16);
            uicc_resp(s, ch, tid, 0x07, svc, 0x00, 0x00, sb, 28, 1);
        } else if (svc == 0x03) {   /* HOST_ACTIVATE -> OK, CLIENT sb (client id 01) */
            const uint8_t sb[8] = { 0x00, 0x1f, 0x00, 0x08, 0x00, 0x00, 0x00, 0x01 };
            uicc_resp(s, ch, tid, 0x07, svc, 0x00, 0x00, sb, 8, 1);
        } else if (svc == 0x07) {   /* APPL_STATUS_GET -> type 02, status 30 active [I sb layout] */
            const uint8_t sb[8] = { 0x00, 0x05, 0x00, 0x08, 0x00, 0x00, 0x02, 0x30 };
            uicc_resp(s, ch, tid, 0x07, svc, 0x00, 0x00, sb, 8, 1);
        } else {
            uicc_resp(s, ch, tid, 0x07, svc, 0x00, 0x00, NULL, 0, 0);
        }
        return true;
    case 0x09: {                    /* PIN: PIN_INFO (17) -> status 00 OK, PIN_INFO sb {41 PIN disabled, 3 PIN / 10 PUK
                                       tries}; the 701's nokiatsy maps a status byte of 41 to an error (0x80f7ea40)
                                       and reads 3E/40/41 as the PIN state (0x80f6c352); others OK */
        uint8_t sb[8] = { 0x00, 0x0c, 0x00, 0x08, 0x41, 0x03, 0x0a, 0x00 };
        int st = sim_state(s);
        if (st == SYB_SIM_PIN || st == SYB_SIM_PUK) {
            /* host modemstate pin/puk: PIN1 enabled (40), the tries left (0 = blocked: PUK) [V layout: nokiatsy
               0x80f4029c reads [sb+4] 40/41, [sb+5] PIN, [sb+6] PUK attempts] */
            sb[4] = 0x40;
            sb[5] = st == SYB_SIM_PUK && !s->pin_ok ? 0 : s->pin_tries;
        }
        if (svc == 0x17) {
            uicc_resp(s, ch, tid, 0x0a, svc, 0x00, 0x00, sb, 8, 1);
        } else if ((svc == 0x11 || svc == 0x12) && (st == SYB_SIM_PIN || st == SYB_SIM_PUK)) {
            uicc_pin_verify(s, ch, tid, svc, m, len);
        } else {
            uicc_resp(s, ch, tid, 0x0a, svc, 0x00, 0x00, NULL, 0, 0);
        }
        return true;
    }
    case 0x0c: {                    /* APPL_CMD: 21 READ_TRANSPARENT / 23 READ_LINEAR_FIXED / 25 FILE_INFO; the
                                       request's sub-blocks from [16]: 0012 {offset u16, amount u16}, 0013 {record},
                                       000D APPL_PATH {EF id u16 @4} [V 701 requests] */
        uint16_t ef = 0, off = 0, amount = 0;
        for (uint32_t o = 16; o + 4 <= len;) {
            uint16_t sid = m[o] << 8 | m[o + 1], sl = m[o + 2] << 8 | m[o + 3];
            if (sl < 4 || o + sl > len) {
                break;
            }
            if (sid == 0x000d && sl >= 6) {
                ef = m[o + 4] << 8 | m[o + 5];
            } else if (sid == 0x0012 && sl >= 8) {
                off = m[o + 4] << 8 | m[o + 5];
                amount = m[o + 6] << 8 | m[o + 7];
            }
            o += sl;
        }
        uint8_t data[256];
        int n = (svc == 0x21 || svc == 0x23) ? uicc_file(s, ef, data, sizeof(data)) : -1;
        if (n < 0 || off >= n) {    /* not on the card: FAIL (as with no card) */
            uicc_resp(s, ch, tid, 0x0d, svc, 0x01, 0x00, NULL, 0, 0);
            return true;
        }
        n -= off;
        if (amount && amount < n) {
            n = amount;
        }
        uint8_t sb[8 + 256 + 4] = { 0x00, 0x0f };   /* FILE_DATA {id, len, u32 data length, data, pad to 4} */
        int sl = (8 + n + 3) & ~3;
        sb[2] = sl >> 8; sb[3] = sl & 0xff;
        sb[4] = 0; sb[5] = 0; sb[6] = n >> 8; sb[7] = n & 0xff;
        memcpy(sb + 8, data + off, n);
        memset(sb + 8 + n, 0, sl - 8 - n);
        uicc_resp(s, ch, tid, 0x0d, svc, 0x00, 0x00, sb, sl, 1);
        modem_log(s, ch, "ch %u SIM: UICC read EF %04x: %d bytes", CH_NUM(ch), ef, n);
        return true;
    }
    }
    return false;
}

/* PN_MODEM_NETWORK with a SIM: registered on the home network */
static bool net_request(SyborgModemState *s, uint32_t ch, uint8_t tid, uint8_t id)
{
    uint8_t d[NET_REG_PAYLOAD_MAX];
    switch (id) {
    case 0x00:                      /* NET_MODEM_REG_STATUS_GET -> RESP 02 */
        modem_reply(s, ch, 0xc8, tid, 0x02, d, net_reg_payload(s, d, false));
        return true;
    case 0x1a: {                    /* {05} (sent after every registration status; the TSY's packet-service
                                       registration waits on it) -> 1B {00 OK, ...} [I layout: being probed] */
        const uint8_t r[8] = { 0x00 };
        modem_reply(s, ch, 0xc8, tid, 0x1b, r, sizeof(r));
        return true;
    }
    case 0x36: {                    /* NET_RAT -> 37 {OK, 1 sb: 2C {rat}} (1 GSM, 2 UMTS) [V N8 TSY] */
        uint8_t r[10];
        modem_reply(s, ch, 0xc8, tid, 0x37, r, net_rat_payload(s, r, false));
        return true;
    }
    }
    return false;
}

/* indications that follow a reply when a SIM is present: NET_MODEM_REG_STATUS_IND (C8 01) after every
 * registration status GET: nokiatsy's packet module (0x80e97ffc) completes RPacketService::GetNtwkRegStatus
 * (ETel 40013) on the indication and its change notification (40018) on the GET response; sent once, every later
 * GetNtwkRegStatus timed out (-33) and ConnMon reported no packet IAP available (the browser: -1) [V] */
static void sim_inds(SyborgModemState *s, uint32_t ch, int after_req)
{
    ModemChannel *c = modem_chan(s, ch);
    /* UICC (701/808): CARD_IND {C4 card ready, .., card type 02 UICC, nsb 0} after a channel's first card-status
       request: the 701's sastartupservice decides "SIM present" on the last card indication (0x80f40be2: C4
       ready, C1 removed, C2 not present, C8 rejected; 0x80f40cda) and reset the phone without one (bit 30) */
    if (sim_present(s) && after_req == (0x8c << 8 | 0x03) && !(c->ind_sent & (1u << 30))
        && modem_subscribed(c, 0x8c, 0x05)) {
        const uint8_t d[6] = { 0xc4, 0x00, 0x00, 0x00, 0x02, 0x00 };
        c->ind_sent |= 1u << 30;
        modem_reply(s, ch, 0x8c, 0x00, 0x05, d, 6);
        modem_log(s, ch, "ch %u SIM: UICC card ready indication", CH_NUM(ch));
    }
    if (after_req == (0x8c << 8 | 0x03)) {
        s->sim_told = (int8_t)sim_state(s);
        if (sim_locked(s) && !(c->ind_sent & (1u << 29))) {
            /* host modemstate pin/puk: PIN_IND 0B {81 required / 82 blocked, key PIN1} after the card status, to the
               asking channel [I: what a real card sends at power-up; V: nokiatsy raises EPin1Required / EPuk1Required
               on it (README "20095 NotifySecurityEvent")] */
            uint8_t d[6] = { 0x81, 0x01, 0x00, 0x40, 0x00, 0x00 };
            SybModemRadio r;
            if ((host_radio(s, &r) && r.sim == SYB_SIM_PUK) || !s->pin_tries) {
                d[0] = 0x82;
            }
            c->ind_sent |= 1u << 29;
            modem_reply(s, ch, 0x8c, 0x00, 0x0b, d, 6);
            modem_log(s, ch, "ch %u SIM: UICC PIN %s indication", CH_NUM(ch), d[0] == 0x81 ? "required" : "blocked");
        }
    }
    if (!sim_present(s) || after_req != (0xc8 << 8 | 0x00)) {   /* to the asking channel, subscribed or not:
                                       the N8 TSY does not subscribe to C8 01 but handles it */
        return;
    }
    uint8_t d[NET_REG_PAYLOAD_MAX];
    c->ind_sent |= 1u << 31;
    modem_reply(s, ch, 0xc8, 0x00, 0x01, d, net_reg_payload(s, d, false));
    modem_log(s, ch, "ch %u SIM: registration indication", CH_NUM(ch));
}

/* the host's modemstate changed (H-modemstate): tell the phone what differs from what it was told. SIM taken out ->
 * CARD_IND 05 {C8} (sastartupservice 0x80f320fa: C1/C8 = SIM removed -> its SIM-removed events; nokiatsy: C8 clears
 * the PIN cache) [V readers, I that a real card sends C8 here]; put in -> 05 {C4 ready}; PIN given on the host side
 * (unlocked there) -> PIN_IND 0B {84 verified}. Before the phone asked for the card (sim_told -1) nothing is sent:
 * its start-up requests get the new state. The radio (airplane) has no indication: SAServer does not subscribe to
 * MTC 15 C0 [V ch 35 subscriptions], the next 15 02 / 15 16 answer carries it. */
void sybmodem_radio_changed(SyborgModemState *s)
{
    int st = sim_state(s);
    if (s->sim_told < 0) {
        return;
    }
    SybModemRadio r;
    host_radio(s, &r);
    for (unsigned n = 0; n < MODEM_CHANNELS; n++) {
        if (s->chan_key[0][n]) {    /* the log goes out with any open channel */
            modem_log(s, s->chan_key[0][n], "host modemstate: sim %d airplane %d (the phone was told sim %d)", st,
                      r.airplane, s->sim_told);
            break;
        }
    }
    if (st == s->sim_told) {
        return;
    }
    int was = s->sim_told;
    s->sim_told = (int8_t)st;
    if (st == SYB_SIM_ABSENT) {
        static const uint8_t removed[6] = { 0xc8, 0x00, 0x00, 0x00, 0x02, 0x00 };
        s->pin_ok = false;
        uicc_ind(s, 0, 0x05, removed, "card removed");
    } else if (was == SYB_SIM_ABSENT) {
        static const uint8_t ready[6] = { 0xc4, 0x00, 0x00, 0x00, 0x02, 0x00 };
        uicc_ind(s, 0, 0x05, ready, "card ready");
    } else if (st == SYB_SIM_READY && (was == SYB_SIM_PIN || was == SYB_SIM_PUK) && !s->pin_ok) {
        static const uint8_t verified[6] = { 0x84, 0x01, 0x00, 0x40, 0x00, 0x00 };
        s->pin_ok = true;
        uicc_ind(s, 0, 0x0b, verified, "PIN verified");
    }
}

/* PN_AUDIO 0B 14 "set parameters" {01, device, 00 00 00, count, blocks 03 08 <param> <sub> <value16> 00 00}
 * (Aamm_ord5). On BB5 the cellular modem makes the key tones: the audio server sets device 5 parameter 5 (source)
 * to 0x80 and then parameter 8 (output on) to 1 for a key tone, with no PCM to the DSP (a WAV sets 0x10 and
 * plays through the DSP) [V: N95 and N8 logs 2026-11-12; meaning of 0x80 I]. So the fake modem beeps on the
 * host when the output goes on for source 0x80: [board.audio] keytone = "HZ/MS/GAIN" (audio.keytone). */
static void modem_audio_params(SyborgModemState *s, const uint8_t *m, uint32_t len)
{
    if (len < 16 || m[11] != 5) {
        return;
    }
    uint16_t src = s->aud_src, on = s->aud_on;
    for (uint32_t o = 16; o + 8 <= len && m[o] == 0x03 && m[o + 1] == 0x08; o += 8) {
        uint16_t v = m[o + 4] << 8 | m[o + 5];
        if (m[o + 2] == 0x05) {
            src = v;
        } else if (m[o + 2] == 0x08) {
            on = v;
        }
    }
    if (on && !s->aud_on && src == 0x80) {        /* output switched on for a key tone (whole update read first) */
        char c[32];
        unsigned hz = 1100, ms = 70, gain = 80;
        if (modem_config(s, "audio.keytone", c, sizeof(c)) > 0) {
            unsigned v[3] = { hz, ms, gain };
            modem_scan_uints(c, '/', v, 3);
            hz = v[0]; ms = v[1]; gain = v[2];
        }
        s->host->snd_beep(s->host_ctx, hz, ms, gain);
    }
    s->aud_src = src;
    s->aud_on = on;
}

/* the table's reply to (res, req), or NULL */
static const ModemReply *modem_table(SyborgModemState *s, uint8_t res, uint8_t req)
{
    for (unsigned i = 0; i < s->nreplies; i++) {
        if (s->replies[i].res == res && s->replies[i].req == req) {
            return &s->replies[i];
        }
    }
    return NULL;
}

/* ---- phone services: battery and charger (EM, resource 0x17), vibra (1C 9E haptics, 1C 67 SA vibra)
 * Contract: docs/research/em-battery-808.md (EM) and docs/research/haptics-isi-808.md (haptics). */

/* capacity % -> the EM bars of sub-block 16 {16 04 07 bars}: 1..7 (the 808's saemservice accepts 1..7 with max 7,
 * 0 there means "unknown") [V]; 0..100 % in seven equal steps, 0 % still one bar (the phone warns at the low end) */
int sybmodem_battery_bars(int capacity)
{
    if (capacity < 0) {
        capacity = 0;
    } else if (capacity > 100) {
        capacity = 100;
    }
    return 1 + (capacity * 6 + 50) / 100;
}

/* sub-block 15 {15 04 status 00}: the BATTERY STATUS, not a charger state (bug 2026-11-29, src/recovered/emadaptation:
 * saemservice maps 1 -> 0 ok, 2/4 -> 1 low ("Battery low" note), 3 -> 2 empty ("Recharge battery") for P&S
 * KPSUidHWRMPowerState key 2 [V]). The old stopgap sent 2 whenever a charger was plugged, so the phone saw a low
 * battery while charging. On the charger the battery is ok; unplugged, low at <= 15 %, empty at <= 5 % [I: the real
 * phone's thresholds are the modem's own]. The charger itself is only sub-blocks 13 and 14. */
uint8_t sybmodem_battery_status(const SybModemPower *p)
{
    if (p->charger > 0 || p->capacity > 15) {
        return 1;
    }
    return p->capacity <= 5 ? 3 : 2;
}

/* sub-block 13 {13 04 state 00}: the charging status. saemservice maps 0/1 -> 2, 2 -> 1, 3 -> 3, 4 -> 4, 5 -> -1,
 * 6 -> 5 [V], which are the HWRM charging status values (P&S KPSUidHWRMPowerState 0x10205041 key 3: 1 charging,
 * 2 not charging, 3 almost complete, 4 complete, -1 error, 5 continued) [V: key 3 read 2 after the table's 13 {01}].
 * Not connected is sub-block 14 below. */
uint8_t sybmodem_charging_state(const SybModemPower *p)
{
    if (p->charger <= 0) {
        return 1;
    }
    switch (p->status) {
    case SYB_BAT_FULL:
        return 4;
    case SYB_BAT_NOT_CHARGING:
    case SYB_BAT_DISCHARGING:
        return 1;
    default:
        return 2;
    }
}

/* the reply table's 4-byte sub-block `id` for EM request `req` (the value pool, hack H-em) -> true and out */
static bool em_pool(SyborgModemState *s, uint8_t req, uint8_t id, uint8_t out[4])
{
    const ModemReply *t = modem_table(s, 0x17, req);
    for (unsigned k = 2; t && k + 4 <= t->len && t->data[k + 1] >= 2; k += t->data[k + 1]) {
        if (t->data[k] == id && t->data[k + 1] == 0x04) {
            memcpy(out, t->data + k, 4);
            return true;
        }
    }
    return false;
}

/* the host's power supply values, or false (no hook, or the host has none) */
static bool em_host_power(SyborgModemState *s, SybModemPower *pw)
{
    return s->host->power_supply && s->host->power_supply(s->host_ctx, pw);
}

/* the host's value for sub-block sb (sb[0] = id, sb[2..3] hold the table's value; an unknown host value keeps it):
 * 16 battery bars, 15 battery status, 13 charging status, 14 {01} = no charger (saemservice: 14's [2] 1, 5 or 7 -> charging
 * status 0 "not connected" [V], names I) */
static void em_host_value(const SybModemPower *pw, uint8_t *sb)
{
    switch (sb[0]) {
    case 0x16:
        if (pw->capacity >= 0) {
            sb[2] = 0x07;
            sb[3] = sybmodem_battery_bars(pw->capacity);
        }
        break;
    case 0x15:
        if (pw->capacity >= 0) {                /* battery status from the capacity (and ok on the charger) */
            sb[2] = sybmodem_battery_status(pw);
            sb[3] = 0x00;
        }
        break;
    case 0x13:
    case 0x14:
        if (pw->charger >= 0) {
            sb[2] = sb[0] == 0x13 ? sybmodem_charging_state(pw) : pw->charger ? 0x00 : 0x01;
            sb[3] = 0x00;
        }
        break;
    }
}

/* what the phone was last told for sub-blocks 13..16 (replies and indications) */
static void em_told(SyborgModemState *s, const uint8_t *sb)
{
    if (sb[0] >= 0x13 && sb[0] <= 0x16) {
        s->em_told[sb[0] - 0x13][0] = sb[2];
        s->em_told[sb[0] - 0x13][1] = sb[3];
    }
}

/* EM indication 17 21 (the 808's saemservice, the TSY and one more client subscribe to it) [V]: [10..11] u16 BE flags,
 * bit 3 (0x0008) = sub-blocks 15 (battery status) and 16 (bars), bit 2 (0x0004) = 13 (charging status) and 14; [12..15] not
 * read [V] (zero here, I); sub-blocks {id8 len8} searched from offset 16 [V]. Sent when any of them changes. */
void sybmodem_power_changed(SyborgModemState *s)
{
    SybModemPower pw;
    if (!em_host_power(s, &pw)) {
        return;
    }
    uint8_t d[6 + 16] = { 0x00, 0x0c, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t ids[4] = { 0x13, 0x14, 0x15, 0x16 };
    bool changed = false;
    for (unsigned i = 0; i < 4; i++) {
        uint8_t *sb = d + 6 + 4 * i;
        if (!em_pool(s, ids[i] >= 0x15 ? 0x0a : 0x08, ids[i], sb)) {
            /* no table line: 13 {01} not charging, 14 {00}, 15 {01} no charger, 16 {07 07} full */
            sb[0] = ids[i];
            sb[1] = 0x04;
            sb[2] = ids[i] == 0x14 ? 0x00 : ids[i] == 0x16 ? 0x07 : 0x01;
            sb[3] = ids[i] == 0x16 ? 0x07 : 0x00;
        }
        em_host_value(&pw, sb);
        changed |= sb[2] != s->em_told[i][0] || sb[3] != s->em_told[i][1];
    }
    if (!changed) {
        return;
    }
    for (unsigned i = 0; i < 4; i++) {
        em_told(s, d + 6 + 4 * i);
    }
    for (unsigned p = 0; p < MODEM_PORTS; p++) {
        for (unsigned n = 0; n < MODEM_CHANNELS; n++) {
            uint32_t key = s->chan_key[p][n];
            if (key && modem_subscribed(modem_chan(s, key), 0x17, 0x21)) {
                modem_reply(s, key, 0x17, 0x00, 0x21, d, sizeof(d));
                modem_log(s, key, "ch %u EM indication: battery %u/7 bars, charger %u, charging %u/%u", CH_NUM(key),
                          d[21], d[16], d[8], d[12]);
            }
        }
    }
}

static uint32_t modem_le32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

/* VibeTonz duration/magnitude fields (little-endian s32): duration 0x7FFFFFFF (or any negative) = until stopped,
 * magnitude 0..10000 */
static void vibra_fields(SybModemVibra *v, const uint8_t *dur, const uint8_t *mag)
{
    int32_t ms = (int32_t)modem_le32(dur), m = (int32_t)modem_le32(mag);
    v->magnitude = m < 0 ? 0 : m > 10000 ? 10000 : (uint32_t)m;
    v->ms = ms < 0 || ms == 0x7fffffff ? 0 : (uint32_t)ms;
    v->on = v->magnitude > 0 && ms != 0;
}

/* 1C 9E (hapticsadaptation: packet length u16 BE at 0x14, the packet at 0x16, opcode u16 LE at its start; layouts
 * docs/research/haptics-isi-808.md 2) and 1C 67 (savibraservice: {40, intensity, command}; command 3 = start from
 * off, 1 = new intensity while running, 4 stop [V: src/recovered/savibraservice/README.md, corrected 2026-11-29];
 * both 1 and 3 mean "on at this intensity" here; intensity = the HWRM intensity's low byte, -100..100 [I]) */
int sybmodem_vibra_decode(const uint8_t *m, uint32_t len, SybModemVibra *v)
{
    if (len < 10 || m[3] != 0x1c) {
        return 0;
    }
    memset(v, 0, sizeof(*v));
    v->res = 0x1c;
    v->id = m[9];
    if (m[9] == 0x67) {
        if (len < 13 || m[10] != 0x40) {
            return 0;
        }
        v->op = m[12];
        if (m[12] == 4) {
            return 1;
        }
        if (m[12] != 1 && m[12] != 3) {
            return 0;
        }
        int in = (int8_t)m[11];
        in = in < 0 ? -in : in;
        v->magnitude = (in > 100 ? 100 : in) * 100;
        v->on = v->magnitude > 0;
        return 1;
    }
    if (m[9] != 0x9e || len < 0x18) {
        return 0;
    }
    /* a packet longer than the message (the guest's TX buffer holds MODEM_BUF bytes: the 808's first touch feedback
       sends op 04 with ~3.9 KB of IVT data, cut off here) is decoded from what arrived; the opcode is enough for 04 */
    uint32_t n = m[0x14] << 8 | m[0x15];
    const uint8_t *p = m + 0x16;
    n = MIN(n, len - 0x16);
    if (n < 2) {
        return 0;
    }
    v->op = p[0] | p[1] << 8;
    switch (v->op) {
    case 0x1c: case 0x1d:           /* (modify) mag-sweep: [6..9] duration ms, [10..13] magnitude */
    case 0x1e: case 0x1f:           /* (modify) periodic: same two fields */
        if (n < 14) {
            return 0;
        }
        vibra_fields(v, p + 6, p + 10);
        return 1;
    case 0x04: case 0x05:           /* an IVT effect (the timeline is not parsed): a short full pulse [I] */
        v->on = true;
        v->magnitude = 10000;
        v->ms = 30;
        return 1;
    case 0x07: case 0x08:           /* stop the effect / stop all [I] */
        return 1;
    }
    return 0;
}

static void vibra_request(SyborgModemState *s, uint32_t ch, const uint8_t *m, uint32_t len)
{
    SybModemVibra v;
    if (!sybmodem_vibra_decode(m, len, &v)) {
        return;
    }
    s->vibra_count++;
    modem_log(s, ch, "vibra %s magnitude %u ms %u (1c %02x op %02x)", v.on ? "on" : "off", v.magnitude, v.ms,
              v.id, v.op);
    if (s->host->vibra) {
        s->host->vibra(s->host_ctx, &v);
    }
}

/* EM server (resource 0x17, em_srv.c): request {mask, 00} -> id + 1 {01 OK, nsb, one 4-byte sub-block per set mask
 * bit, in bit order}; mask 0 or an unknown bit -> {02, 00} [V] docs/research/n95-isi-encoders.md 5 (0xF01B99E2,
 * 0xF01B9996). Bit -> sub-block: 00 -> 00 01 02 03, 08 -> 13 14, 0A -> 15 16 17 18 25. The values come from the
 * table's line for the request (its sub-blocks are the pool, looked up by id; hack H-em: battery 7/7 bars, charger
 * not connected); a sub-block not in the pool is {id, 04, 00, 00} (25: FF FF). Host values (hook power_supply) replace
 * sub-blocks 13..16 (docs/research/em-battery-808.md). Without a table line the phone's EM requests stay unanswered,
 * as before. */
static bool em_request(SyborgModemState *s, uint32_t ch, const uint8_t *m, uint32_t len, uint8_t tid, uint8_t id)
{
    static const uint8_t sb00[] = { 0x00, 0x01, 0x02, 0x03 }, sb08[] = { 0x13, 0x14 },
                         sb0a[] = { 0x15, 0x16, 0x17, 0x18, 0x25 };
    const uint8_t *map;
    unsigned nmap;
    switch (id) {
    case 0x00: map = sb00; nmap = sizeof(sb00); break;
    case 0x08: map = sb08; nmap = sizeof(sb08); break;
    case 0x0a: map = sb0a; nmap = sizeof(sb0a); break;
    default: return false;
    }
    const ModemReply *t = modem_table(s, 0x17, id);
    if (!t) {
        return false;
    }
    unsigned mask = len > 10 ? m[10] : 0;
    uint8_t d[2 + 4 * 5] = { 0x01, 0x00 };
    if (!mask || mask >> nmap) {
        d[0] = 0x02;                /* failure */
        modem_reply(s, ch, 0x17, tid, t->resp, d, 2);
        return true;
    }
    SybModemPower pw;
    bool host = id != 0x00 && em_host_power(s, &pw);     /* battery/charger from the host (phone services #3) */
    unsigned o = 2;
    for (unsigned b = 0; b < nmap; b++) {
        if (!(mask & 1u << b)) {
            continue;
        }
        uint8_t *sb = d + o;
        sb[0] = map[b];
        sb[1] = 0x04;
        sb[2] = sb[3] = map[b] == 0x25 ? 0xff : 0x00;
        for (unsigned k = 2; k + 4 <= t->len && t->data[k + 1] >= 2; k += t->data[k + 1]) {
            if (t->data[k] == map[b] && t->data[k + 1] == 0x04) {
                memcpy(sb, t->data + k, 4);
                break;
            }
        }
        if (host) {
            em_host_value(&pw, sb);
        }
        if (id != 0x00) {
            em_told(s, sb);                 /* what the phone now knows (indications report changes from here) */
        }
        o += 4;
        d[1]++;
    }
    modem_reply(s, ch, 0x17, tid, t->resp, d, o);
    return true;
}

/* days since 1970-01-01 (unsigned: 1970..2106) -> civil date (proleptic Gregorian; H. Hinnant's civil_from_days).
 * 32-bit arithmetic only: the hosted build has no 64-bit division helpers. */
static void modem_civil(uint32_t days, int *y, int *mo, int *d)
{
    days += 719468;
    uint32_t era = days / 146097;
    uint32_t doe = days - era * 146097;
    uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint32_t mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *mo = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400 + (*mo <= 2));
}

/* RTC status 19 0A -> 0B {01 OK, 02, sb 01 date/time `01 0C 01 v2 YYYY MM DD hh mm ss x`, sb 04 `04 04 v 00`}
 * [V layout] docs/research/n95-isi-encoders.md 11.1 (0xF014F356). The table line holds the whole reply with a fixed
 * date; when the host has a clock, the date/time fields are the host's UTC (the phone's RTC, H-rtc, is UTC too).
 * Without a table line, or one without sub-block 01 first, the table answers as written. */
static bool rtc_request(SyborgModemState *s, uint32_t ch, uint8_t tid)
{
    const ModemReply *t = modem_table(s, 0x19, 0x0a);
    if (!t || t->len < 14 || t->data[2] != 0x01 || t->data[3] != 0x0c || !s->host->wall_seconds) {
        return false;
    }
    uint8_t d[MODEM_REPLY_MAX];
    memcpy(d, t->data, t->len);
    int64_t w = s->host->wall_seconds(s->host_ctx);
    uint32_t now = w < 0 ? 0 : (uint32_t)w, days = now / 86400, sec = now % 86400;
    int y, mo, dd;
    modem_civil(days, &y, &mo, &dd);
    d[6] = (uint8_t)(y >> 8);
    d[7] = (uint8_t)y;
    d[8] = (uint8_t)mo;
    d[9] = (uint8_t)dd;
    d[10] = (uint8_t)(sec / 3600);
    d[11] = (uint8_t)(sec / 60 % 60);
    d[12] = (uint8_t)(sec % 60);
    modem_reply(s, ch, 0x19, tid, t->resp, d, t->len);
    return true;
}

static void modem_request(SyborgModemState *s, uint32_t ch, const uint8_t *m, uint32_t len)
{
    uint8_t res = m[3], tid = m[8], id = m[9];
    static const uint8_t z[6];

    if (res == 0x0b && id == 0x14) {
        modem_audio_params(s, m, len);      /* side effect only: the reply comes from the table */
    }

    if (res == RES_MTC) {
        switch (id) {
        case 0x02: {                /* MTC_STATE_QUERY_REQ -> current and target state: NORMAL, or the state the
                                       phone last asked for (real N8 Belle, no SIM, after 01 {0A}: 65 {0A 0A}) */
            const uint8_t st = mtc_effective(s);
            const uint8_t d[4] = { st, st, 0x00, 0x00 };
            modem_reply(s, ch, res, tid, 0x65, d, 4);
            modem_mtc_state_ind(s, ch);
            return;
        }
        case 0x01:                  /* MTC_STATE_REQ {target, 0}: e.g. RF_INACTIVE = offline -> OK */
            if (len > 10) {
                s->mtc_state = m[10];
                s->mtc_asked = true;
                if ((m[10] == 0x0a || m[10] == 0x01) && s->host->radio_request) {
                    /* offline / online in Symbian -> the host's radio (ModemManager) follows, H-modemstate */
                    s->host->radio_request(s->host_ctx, m[10] == 0x0a);
                }
            }
            modem_reply(s, ch, res, tid, 0x64, z, 2);
            return;
        case 0x0b:                  /* MTC_STARTUP_SYNQ_REQ */
            modem_reply(s, ch, res, tid, 0x6e, z, 2);
            return;
        case 0x06:                  /* MTC_RESET_GENERATE_REQ -> RESP, then the modem restarts the phone */
            modem_reply(s, ch, res, tid, 0x69, z, 2);
            modem_power_later(s, ch, 2);
            return;
        case 0x03:                  /* MTC_POWER_OFF_REQ -> RESP, then the modem cuts power */
            modem_reply(s, ch, res, tid, 0x66, z, 2);
            modem_power_later(s, ch, 1);
            return;
        case 0x04:
            modem_reply(s, ch, res, tid, 0x67, z, 2);
            return;
        case 0x12:
            modem_reply(s, ch, res, tid, 0x75, z, 2);
            return;
        case 0x16: {                /* MTC_RF_STATUS_QUERY -> 79 {x, rf}: rf = 1 in NORMAL (01), TEST (04), LOCAL (05),
                                       else 0 (0xF0176CAE); x a RAM value not identified, 00 [V rule, I x]
                                       docs/research/n95-isi-encoders.md 2 (was the table's {00 00}) */
            const uint8_t st = mtc_effective(s);
            const uint8_t d[2] = { 0x00, st == 0x01 || st == 0x04 || st == 0x05 };
            modem_reply(s, ch, res, tid, 0x79, d, 2);
            return;
        }
        }
    } else if (res == RES_SIM) {
        if (sim_present(s) && sim_request(s, ch, m, len, tid, id)) {
            return;
        }
        switch (id) {
        case 0x13: case 0x23: case 0x2d: case 0x60: case 0xba: case 0xdc: {
            /* SIM reads with no SIM: the real N8 modem answers id + 1 {first request byte, 0xFB}
             * (13 {1A 00} -> 14 {1A FB}, 23 {25} -> 24 {25 FB}, 2D, 60, BA, DC alike) [V phonet 2026-11-11] */
            uint8_t d[2] = { len > 10 ? m[10] : 0, 0xfb };
            modem_reply(s, ch, res, tid, id + 1, d, 2);
            return;
        }
        case 0xc0: {                /* SIM_STATUS_REQ {service, 0} -> SIM_SERV_SIM_DISCONNECTED (no SIM) */
            /* NokiaDSY 0x808bfb54: 0x01/0x1C/0x4B -> "card present" (then waits for SIM init forever),
             * 0x06/0x24 -> "no card"; per-service status from [modem].sim_service_status ("SS:VV,..."),
             * e.g. the 5730's SAStartupService asks service 01 (SIM lock) and needs 01 = OK */
            uint8_t svc = len > 10 ? m[10] : 0, st = 0x06;
            char c[32];
            int cn = modem_config(s, "modem.simst", c, sizeof(c));
            for (int k = 0; k + 4 < cn + 1; k += 6) {
                if (hex_nibble(c[k]) == svc >> 4 && hex_nibble(c[k + 1]) == (svc & 15) && c[k + 2] == ':') {
                    st = hex_nibble(c[k + 3]) << 4 | hex_nibble(c[k + 4]);
                }
            }
            /* service 00: the N95 modem's 6-byte form, no card = `00 06 00 FF 00 00` (state 4 with the no-card flag) [V]
               n95-isi-encoders.md 9.1, 11.5 item 11; other services: `svc st` (2 bytes, as C0 {01} -> `01 x`) [V] */
            uint8_t d[6] = { svc, st, 0x00, 0xff, 0x00, 0x00 };
            modem_reply(s, ch, res, tid, 0xc1, d, svc == 0x00 ? 6 : 2);
            return;
        }
        case 0xe4:
            modem_reply(s, ch, res, tid, 0xe5, z, 2);
            return;
        }
    } else if (res == 0xf3 && id == 0x34 && len >= 16) {
        /* RAPIDO DSP data written {u16 @10 stream type, u32 @12 write position} -> 0x35 echo (Aamm
         * 0x807fd3ce): with a DSP ring ([board.audio] ring_units) the reply waits for the time a DSP needs
         * to play half the ring, so a client writes at most twice real time
         * (docs/devices/nokia-n8-rm596/rapido-audio.md) */
        int units = modem_config_int(s, "audio.ring_units", 0);
        uint64_t target;
        int type = m[10] << 8 | m[11];             /* ISI fields are big-endian */
        if (units > 0 && s->host->snd_ring_written(s->host_ctx, type, modem_be32(m + 12), &target)) {
            /* the ring is a syborg-snd slot (aamdaifdriver, stream type = slot): answer when the host has
               played it, minus audio.lead_pct of the ring still queued */
            int lead = modem_config_int(s, "audio.lead_pct", 0);
            modem_reply_snd(s, type, target, s->host->snd_ring_size(s->host_ctx, type) / 100 * lead, ch, res, tid, 0x35,
                            m + 10, 6);
            return;
        }
        modem_reply_later(s, units > 0 ? units * 5 : 0, ch, res, tid, 0x35, m + 10, 6);
        return;
    } else if (res == RES_SEC && id == 0x11) {
        /* SEC_STATE_REQ -> SEC_STATE_RESP {05 startup OK, 16 (no code query pending), flag 00, 00 00 00}: the N95
           modem's 6 bytes (0xF01A1E52) [V layout] docs/research/n95-isi-encoders.md 3 (was {05 00 00}); 9.3
           SAStartupService reads [10], [11] and [12] */
        static const uint8_t d[6] = { 0x05, 0x16, 0x00, 0x00, 0x00, 0x00 };
        modem_reply(s, ch, res, tid, 0x12, d, 6);
        return;
    } else if (res == 0x1c && (id == 0x9e || id == 0x67)) {
        vibra_request(s, ch, m, len);       /* side effect; 1C 9E's reply comes from the table */
        if (id == 0x67 && !modem_table(s, res, id)) {
            static const uint8_t ok[2];     /* 1C 68 {status 00 = OK}: savibraservice reads [10] only [V] */
            modem_reply(s, ch, res, tid, 0x68, ok, 2);
            return;
        }
    } else if (res == 0x1c && id == 0x2d) {
        modem_reply(s, ch, res, tid, 0x2e, z, 6);
        return;
    } else if (res == 0xdb && id == 0x05) {   /* PN_NAMESERVICE NAME_ADD_REQ */
        modem_reply(s, ch, res, tid, 0x06, z, 2);
        return;
    }
    if (res == 0x1b && id == 0x00) {          /* INFO_SERIAL_NUMBER_READ (IMEI), H-host-identity */
        /* sb 41 {id, len 0x14, 00, string length incl. the NUL = 0x10, 15 digits, NUL}: the TSY copies [sb+3] - 1
           characters (808 nokiatsy 0x80f3e74a, src/recovered/nokiatsy/src/siminfo.cpp) [V]. Until 2026-12-01
           [sb+3] was 0x0f and *#06# showed 14 digits, the check digit cut off */
        uint8_t d[22] = { 0x00, 0x01, 0x41, 0x14, 0x00, 0x10,
                          '4', '9', '0', '1', '5', '4', '2', '0', '3', '2', '3', '7', '5', '1', '8', 0x00 };
        char imei[16];
        if (modem_config(s, "modem.imei", imei, sizeof(imei)) == 15) {
            memcpy(d + 6, imei, 15);
        }
        modem_reply(s, ch, res, tid, 0x01, d, sizeof(d));
        return;
    }
    if (res == 0x1b && (id == 0x23 || id == 0x17)) {
        /* radio addresses, H-radio-addr: 1B 23 -> 24 WLAN MAC (wlanhwinit 0x80d25548: [10] status 0, MAC at [11..16])
         * and 1B 17 -> 18 BD address (h4plushciv2_initialisor 0x80870602: [10] 0, [11] nsb, sub-block id 01 len 0C
         * (8-bit id/len) at [12], address at sb+4..sb+9). Both store the address least significant byte first [V
         * parsers: wlanhwinit logs [16]..[11] as "Mac Addr to use", TBTDevAddr[0] = sb+9]. Config modem.wlan_mac /
         * modem.bt_addr "aa:bb:cc:dd:ee:ff" as Linux prints it (hosted: the host's wlan0 / hci0, HOST_WLAN_MAC /
         * HOST_BT_ADDR); absent or malformed: a fixed locally administered fallback */
        char v[24];
        uint8_t a[6] = { 0x02, 0x51, 0x4d, 0x00, 0x00, id == 0x23 ? 0x01 : 0x02 };
        if (modem_config(s, id == 0x23 ? "modem.wlan_mac" : "modem.bt_addr", v, sizeof(v)) == 17) {
            uint8_t b[6];
            int k;
            for (k = 0; k < 6; k++) {
                int hi = hex_nibble(v[k * 3]), lo = hex_nibble(v[k * 3 + 1]);
                if (hi < 0 || lo < 0 || (k < 5 && v[k * 3 + 2] != ':')) {
                    break;
                }
                b[k] = hi << 4 | lo;
            }
            if (k == 6) {
                memcpy(a, b, 6);
            }
        }
        if (id == 0x23) {
            uint8_t d[8] = { 0x00, a[5], a[4], a[3], a[2], a[1], a[0], 0x00 };
            modem_reply(s, ch, res, tid, 0x24, d, sizeof(d));
        } else {
            uint8_t d[14] = { 0x00, 0x01, 0x01, 0x0c, 0x06, 0x00, a[5], a[4], a[3], a[2], a[1], a[0], 0x00, 0x00 };
            modem_reply(s, ch, res, tid, 0x18, d, sizeof(d));
        }
        return;
    }
    if (res == 0x3a && len > 10) {            /* PN_LIGHT (SALightsService), H-light: echo, [0] = 0 OK */
        uint8_t d[128];
        uint32_t n = MIN(len - 10, sizeof(d));
        memcpy(d, m + 10, n);
        d[0] = 0;
        modem_reply(s, ch, res, tid, id + 1, d, n);
        return;
    }
    if (res == 0x1b && id == 0x29) {          /* PP read: echo the request's subblocks, values from [modem]
                                               * product_profile ("modem.pp=IIII:VVVV,..."), others 0 */
        uint8_t d[256];
        uint32_t n = MIN(len - 10, sizeof(d));
        memcpy(d, m + 10, n);
        /* sub-block 0x74 {[4..5] length, [6..9] count, then count x (u16 id, u16 value)} big-endian: the 808's
         * safeatureinfoservice 0x80f2f0ec reads id << 16 | value per entry (PP 0x108 -> feature 0x6d WLAN) [V] */
        char c[128];
        int cn = modem_config(s, "modem.pp", c, sizeof(c));
        if (n >= 10 && d[2] == 0x74 && cn > 0) {
            uint32_t cnt = (uint32_t)d[6] << 24 | d[7] << 16 | d[8] << 8 | d[9];
            for (uint32_t i = 0; i < cnt && 10 + 4 * i + 4 <= n; i++) {
                uint8_t *e = d + 10 + 4 * i;
                for (int k = 0; k + 8 < cn + 1; k += 10) {
                    int ok = c[k + 4] == ':';
                    for (int j = 0; j < 4 && ok; j++) {
                        ok = hex_nibble(c[k + j]) >= 0 && hex_nibble(c[k + 5 + j]) >= 0;
                    }
                    if (ok && (hex_nibble(c[k]) << 4 | hex_nibble(c[k + 1])) == e[0]
                        && (hex_nibble(c[k + 2]) << 4 | hex_nibble(c[k + 3])) == e[1]) {
                        e[2] = hex_nibble(c[k + 5]) << 4 | hex_nibble(c[k + 6]);
                        e[3] = hex_nibble(c[k + 7]) << 4 | hex_nibble(c[k + 8]);
                    }
                }
            }
        }
        modem_reply(s, ch, res, tid, 0x2a, d, n);
        return;
    }
    if (res == RES_SIM && (id == 0x1f || id == 0x1d || id == 0x29)) {
        /* SIM language pref / READ_IMSI / service request: "data not available" (0x24) for the service
         * asked: 5800 NOKIATSY 0x809a6a8a drops a 0x2A for another service and Settings waited ~10 s
         * (docs/devices/nokia-5800-rm356/settings-delay.md) */
        uint8_t d[2] = { len > 10 ? m[10] : 0, 0x24 };
        modem_reply(s, ch, res, tid, id + 1, d, 2);
        return;
    }
    if (res == 0x53 && sim_present(s) && id == 0x00) {
        /* Belle FP2 SAServer (701 sastartupservice 0x80f4015e) at the security check with a card: {00} -> 01 {state}
           read at [10] [V read; I value: 00] */
        const uint8_t d[2] = { 0x00, 0x00 };
        modem_reply(s, ch, res, tid, 0x01, d, 2);
        return;
    }
    if (res == 0x8c && sim_present(s) && uicc_request(s, ch, m, len, tid, id)) {
        return;
    }
    if (res == 0x8c && id == 0x21) {
        /* UICC power control (UICC_PWR_CTRL [I name]) without a card, 808 NFC server. The TSY's parser [V: 701
         * nokiatsy 0x80f7c6ac]: [10] the requested service echoed, [11] status, [15] nsb, sub-block 002A (16-bit
         * id/len) at [16], [sb+7] = 0 no secure element. {F7} (at start-up: is there an SE?) -> "no SE": nfcserver
         * logs "No SE support from UICC server" and starts (2026-11-13). {F5} (once the NFC chip is up, 2026-11-28)
         * and any other service -> the generic UICC failure {svc, 01 FAIL}, as with a card (uicc_request). Until
         * 2026-11-28 a table line answered every service with F7: the TSY dropped the {F5} answer, nfcserver's ETel
         * request 36002 never completed, its server thread stopped serving and Bounce Boing Battle hung on its
         * "nfc" splash. */
        uint8_t svc = len > 10 ? m[10] : 0;
        if (svc == 0xf7) {
            const uint8_t d[14] = { 0xf7, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x2a, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00 };
            modem_reply(s, ch, res, tid, 0x22, d, sizeof(d));
        } else {
            const uint8_t d[6] = { svc, 0x01, 0x00, 0x00, 0x00, 0x00 };
            modem_reply(s, ch, res, tid, 0x22, d, sizeof(d));
        }
        return;
    }
    if (res == 0x8c && id == 0x0c) {
        /* PN_UICC application command (Belle FP1 701: EF reads): {service echoed, 01 failed, no sub-blocks},
         * there is no card; unanswered, start-up waited 40 s for the language */
        uint8_t d[6] = { len > 10 ? m[10] : 0, 0x01, 0x00, 0x00, 0x00, 0x00 };
        modem_reply(s, ch, res, tid, 0x0d, d, 6);
        return;
    }
    if (res == 0xc8 && sim_present(s) && net_request(s, ch, tid, id)) {
        return;
    }
    if (res == 0x0a && sim_present(s) && (id == 0x00 || id == 0x36)) {
        /* PN_NETWORK (S60 3rd/5th, N95): the same registration as PN_MODEM_NETWORK, in the old numbering:
           REG_STATUS_GET 00 -> 01 + REG_STATUS_IND 02 (the N95's NOKIATSY 0x808dd3c0 reads the same sub-blocks
           and offsets as the N8's); NET_RAT 36 -> 37. Both in the N95 modem's layouts: sub-block 00 is 8 bytes and
           sub-block 2C is 8 bytes [V] docs/research/n95-isi-encoders.md 4.1, 11.5 items 7-8 (realigned 2026-11-18) */
        uint8_t d[NET_REG_PAYLOAD_MAX];
        if (id == 0x00) {
            int n = net_reg_payload(s, d, true);
            modem_reply(s, ch, res, tid, 0x01, d, n);
            modem_reply(s, ch, res, 0x00, 0x02, d, n);
        } else {
            modem_reply(s, ch, res, tid, 0x37, d, net_rat_payload(s, d, true));
        }
        return;
    }
    if (res == 0x02 && sim_present(s) && modem_sms_pp(s) && (id == 0x06 || id == 0x18 || id == 0x09)) {
        /* S60 3rd (N95) "PP routing" SMS (modem.sms = pp-routing, docs/research/n95-sms-receive.md): ROUTING 06 ->
           07, 18 -> 19, RECEIVED_PP_REPORT 09 -> 0A; handlers read [10] = cause (00 OK) [V]. The channel that sets
           routing (the TSY) gets incoming SMS (02 08) */
        if (id == 0x06) {
            s->sms_key = ch;
        }
        const uint8_t d[6] = { 0 };
        modem_reply(s, ch, res, tid, id + 1, d, 6);
        if (id == 0x06 && s->sms_held) {
            modem_timer_mod(s, s->sms_timer, 2000);   /* held SMS, shortly */
        }
        return;
    }
    if (res == 0x02 && sim_present(s) && id == 0x3b) {
        /* SMS_RECEIVED_MSG_REPORT (the phone's ack/nack of a delivered SMS) -> 3C {00 OK} with its tid: nokiatsy
           0x80e907c2 reads [8] and [10] (docs/research/n8-sms-receive.md) */
        const uint8_t d[6] = { 0 };
        modem_reply(s, ch, res, tid, 0x3c, d, 6);
        return;
    }
    if (res == 0x02 && sim_present(s) && (id == 0x34 || id == 0x45)) {
        /* Belle FP2 (701/808) SMS start-up: 34 {01 00 01 00..} and 45 {02 01, sb 002B {00 00 00 01}} -> 35 / 46 {first
           byte echoed, cause 0 at [0x10]/[0x11]} [I layouts]: unanswered, the 701 activated SMS reception (41) only
           after a 60 s timeout and the 808 not at all, so incoming SMS had nowhere to go */
        uint8_t d[8] = { len > 10 ? m[10] : 0 };
        modem_reply(s, ch, res, tid, id + 1, d, 8);
        return;
    }
    if (res == 0x02 && sim_present(s) && (id == 0x30 || id == 0x41)) {
        /* PN_SMS with a SIM: SMS_SETTINGS_UPDATE 30 -> 31 {cause 00 OK}, SMS_RECEIVE_MESSAGE 41 {subject} ->
           42 {subject, cause 00} (reception on) [I layouts, reference names]; unanswered they held the SMS stack */
        if (id == 0x41) {
            s->sms_key = ch;        /* incoming SMS go to the channel that asked for reception */
        }
        uint8_t d[8] = { 0 };       /* nokiatsy 0x80e90e6e reads the cause type/cause at [0x10]/[0x11]: 8 bytes
                                       (4 panicked the TSY, OFFS -9); 0/0 = OK */
        if (id == 0x41) {
            d[0] = len > 10 ? m[10] : 0;
        }
        modem_reply(s, ch, res, tid, id + 1, d, 8);
        if (id == 0x41 && s->sms_held) {
            modem_timer_mod(s, s->sms_timer, 2000);   /* held SMS, shortly */
        }
        return;
    }
    if (res == 0xd9 && sim_present(s) && pipe_request(s, ch, m, len, tid, id)) {
        return;
    }
    if (res == 0x31 && sim_present(s) && gpds_request(s, ch, m, len, tid, id)) {
        return;
    }
    if (res == 0x17 && em_request(s, ch, m, len, tid, id)) {
        return;
    }
    if (res == 0x19 && id == 0x0a && rtc_request(s, ch, tid)) {
        return;
    }
    const ModemReply *r = modem_table(s, res, id);
    if (r) {
        modem_reply(s, ch, res, tid, r->resp, r->data, r->len);
        return;
    }
    modem_log(s, ch, "ch %u no reply for resource %02x msg %02x", CH_NUM(ch), res, id);
}

static void modem_forget_channel(SyborgModemState *s, uint32_t chn);
static void modem_link_names(SyborgModemState *s, uint32_t chn, bool add);

/* the fake CCPU's output: packets and log lines to the bridgedrv unit's open channel object on port 0 */
static void ccpu_send(void *ctx, uint32_t unit, const uint8_t *pkt, uint32_t len)
{
    SyborgModemState *s = ctx;
    uint32_t chn = unit < MODEM_CHANNELS ? s->chan_key[0][unit] : 0;
    if (!chn) {
        modem_guest_error(s, "syborg-modem: CCPU packet for closed unit %u dropped\n", (unsigned)unit);
        return;
    }
    modem_push(s, RX_CAIF, chn, pkt, len);
}

static void ccpu_log(void *ctx, uint32_t unit, const char *text)
{
    SyborgModemState *s = ctx;
    uint32_t chn = unit < MODEM_CHANNELS ? s->chan_key[0][unit] : 0;
    if (chn) {
        modem_log(s, chn, "ccpu: %s", text);
    }
}

static const SybCcpuOut ccpu_out_ops = { ccpu_send, ccpu_log, NULL };

/* ---- link mode: the phone's own modem firmware answers (n95-cmt), this core only routes */

/* a guest ISI message to the modem: the header completed as the phone's ISC driver does (receiver = the
   modem, sender = the APE, sender object = the ISC channel number, which replies come back to) */
static void modem_link_send(SyborgModemState *s, uint32_t chn, const uint8_t *m, uint32_t len)
{
    uint8_t out[MODEM_MAX_MSG];
    if (!s->host->link_send || len > sizeof(out) || s->flash_mode) {
        return;
    }
    memcpy(out, m, len);
    out[1] = 0x00;                  /* receiver device: the modem (PN_DEV_HOST) */
    out[2] = DEV_APE;               /* sender device */
    out[4] = (len - 6) & 0xff;      /* length: the bytes after it */
    out[5] = (len - 6) >> 8;
    out[7] = CH_NUM(chn);           /* sender object */
    /* remember that this object asked this resource (replace its oldest entry) */
    ModemChannel *c = modem_chan(s, chn);
    unsigned slot = 0;
    for (unsigned i = 0; i < MODEM_LINK_RES; i++) {
        if (c->link_res[i] == m[3] && c->link_seq[i]) {
            slot = i;
            break;
        }
        if (c->link_seq[i] < c->link_seq[slot]) {
            slot = i;
        }
    }
    c->link_res[slot] = m[3];
    c->link_seq[slot] = ++s->link_seq;
    s->link_sent++;
    s->host->link_send(s->host_ctx, out, len);
}

/* link mode: the open channel object a modem message for channel number obj on resource res goes to: of the
   objects open on that number, the one that sent a request to res last (several clients share a number: the
   N95's audio server and Aamm's resource-0x77 client both on 36; bug 2026-11-22: the 77/09 "route done" went to
   the other object, the key tone never finished, the key sound server and then Idle blocked: ViewSrv 11). None
   asked: the object opened last on that number (chan_key), as before. 0 = no object open on it */
uint32_t sybmodem_link_route(SyborgModemState *s, uint8_t obj, uint8_t res)
{
    uint32_t best = 0, best_seq = 0;
    for (unsigned i = 0; i < MODEM_PORTS * MODEM_HANDLES; i++) {
        ModemChannel *c = &s->ch[i];
        if (!c->link_key || CH_NUM(c->link_key) != obj) {
            continue;
        }
        for (unsigned k = 0; k < MODEM_LINK_RES; k++) {
            if (c->link_seq[k] > best_seq && c->link_res[k] == res) {
                best = c->link_key;
                best_seq = c->link_seq[k];
            }
        }
    }
    for (unsigned port = 0; !best && port < MODEM_PORTS; port++) {
        if (obj < MODEM_CHANNELS) {
            best = s->chan_key[port][obj];
        }
    }
    return best;
}

/* the indication subscription at the modem, as the phone's ISC driver keeps it: the union of the resources every
   open channel subscribed to (its (resource, message id) pairs), sent when it changes as PN_COMMGR subscribe
   (resource 0x10, message 0x10, {count, resource...}; parser FUN_f011ea64 in the N95 modem firmware, which
   replaces the sender's earlier list) from object 0, so the modem's indications come back to object 0 and
   sybmodem_link_receive hands them to the subscribed channels. Bug (2026-11-21): nothing subscribed, and the
   modem's MTC_STATE_INFO_IND after a state change (sent only to subscribers, FUN_f011ec7c) was dropped, so the
   phone waited for NORMAL forever (docs/research/n95-cmt-normal-state.md) */
static void modem_link_subscribe(SyborgModemState *s)
{
    if (s->flash_mode) {
        return;
    }
    uint8_t res[sizeof(s->link_subs)];
    uint32_t n = 0;
    for (unsigned h = 0; h < MODEM_PORTS * MODEM_HANDLES; h++) {   /* every open object, not one per number */
        ModemChannel *c = s->ch[h].link_key ? &s->ch[h] : NULL;
        for (uint32_t i = 0; c && i + 1 < c->subs_len; i += 2) {
            uint32_t k = 0;
            while (k < n && res[k] < c->subs[i]) {
                k++;
            }
            if ((k < n && res[k] == c->subs[i]) || n == sizeof(res)) {
                continue;
            }
            memmove(res + k + 1, res + k, n - k);
            res[k] = c->subs[i];
            n++;
        }
    }
    if (n == s->link_subs_n && !memcmp(res, s->link_subs, n)) {
        return;
    }
    memcpy(s->link_subs, res, n);
    s->link_subs_n = n;
    uint8_t m[12 + sizeof(res)] = { 0x00, 0x00, DEV_APE, 0x10, 0, 0, 0x00, 0x00, 0x00, 0x10, (uint8_t)n };
    memcpy(m + 11, res, n);
    uint32_t len = (11 + n + 1) & ~1u;          /* padded to an even length */
    m[4] = (len - 6) & 0xff;
    m[5] = (len - 6) >> 8;
    if (s->host->link_send) {
        s->link_sent++;
        s->host->link_send(s->host_ctx, m, len);
    }
}

void sybmodem_link_enable(SyborgModemState *s)
{
    s->link = true;
}

/* a message from the modem: to the channel its receiver object names, else (object 0: an indication) to
   every open channel subscribed to (resource, message id) */
/* ---- link mode: the application side's ADL server (PN_APE_ADL 0x21) for a PC (docs/research/n95-cmt-pc-port.md)
 * On a phone, Symbian's kernel-side SOS ADL server (sosadlserver.ldd; our ROM has a do-nothing stand-in) takes the
 * application CPU's update-server upload from the PC in normal mode, and REBOOT 21/04 00 restarts the phone into
 * flash mode: the application CPU into the uploaded server, the modem into its update agent (NOLO reads SUSD). The
 * PC's 0x21 messages arrive here from the n95-cmt machine's PC port (the application side is the PC's router, as
 * with USB on a phone); answers go back to device 0x10. Message layout as the modem's own ADL server and the RM-320
 * capture [V]: 02 init {u16 block size / 64, u32 total size} -> 22 {status, 0}; 03 data {u16 block number from 1,
 * u32 length, data} -> 23 {block number, status, 0, 0, 0}; 09 READY_FOR_REBOOT -> 29 {0, 0}; 04 REBOOT {mode}: no
 * answer. Status codes as the modem's server: 0 ok, 3 bad block number, 7 block skipped, 0x0e length mismatch [V
 * MCUSW FUN_f019c962]. The image is not kept yet (only its size and CRC-32: the application side's flash mode, step 6). */
#define RES_APE_ADL   0x21
#define APE_ADL_OBJ   0x8e          /* the server's object on the phone (RM-320 capture) */
#define DEV_PC        0x10

static void SYBMODEM_PRINTF(2, 3) ape_note(SyborgModemState *s, const char *fmt, ...);

static uint32_t ape_crc32(uint32_t crc, const uint8_t *p, size_t n)
{
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xedb88320u & -(crc & 1));
        }
    }
    return ~crc;
}

static void ape_adl_answer(SyborgModemState *s, const uint8_t *req, uint8_t id, const uint8_t *data, uint32_t n)
{
    /* the update server of flash mode answers from object 0 (RM-320 capture), the normal-mode server from 0x8e */
    uint8_t m[96] = { 0x00, req[2], 0x00, RES_APE_ADL, 0, 0, req[7], s->flash_mode ? 0x00 : APE_ADL_OBJ, req[8], id };
    if (n > sizeof m - 10) {
        return;
    }
    memcpy(m + 10, data, n);
    uint32_t len = 10 + n;
    m[4] = (len - 6) & 0xff;
    m[5] = (len - 6) >> 8;
    if (s->host->link_send) {
        s->host->link_send(s->host_ctx, m, len);
    }
}

/* the PC asked to restart into flash mode: the modem is warm-reset (a link control message: 0xFE 0x01) and the
   Symbian side stops (the board pauses it; nothing it sends reaches the modem any more) */
static void ape_adl_flash_mode(SyborgModemState *s)
{
    static const uint8_t warm_reset[2] = { 0xfe, 0x01 };
    s->flash_mode = true;
    s->ape_blk_addr = s->ape_blk_left = s->ape_regions = s->ape_blocks = s->ape_bad = 0;
    s->ape_flash_end = false;
    ape_note(s, "REBOOT 00: flash mode");
    modem_guest_error(s, "syborg-modem: APE ADL: REBOOT to flash mode (update server %u of %u bytes, crc32 %08x): "
                      "modem warm reset, Symbian stopped\n", s->ape_ups_bytes, s->ape_ups_size, s->ape_ups_crc);
    if (s->host->link_send) {
        s->host->link_send(s->host_ctx, warm_reset, sizeof warm_reset);
    }
    s->host->power(s->host_ctx, 3);
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static bool modem_config_bytes(SyborgModemState *s, const char *key, uint8_t *out, int n)
{
    char b[2 * 32 + 2];
    if (modem_config(s, key, b, sizeof b) != 2 * n) {
        return false;
    }
    for (int i = 0; i < n; i++) {
        int h = hex_nibble(b[2 * i]), l = hex_nibble(b[2 * i + 1]);
        if (h < 0 || l < 0) {
            return false;
        }
        out[i] = h << 4 | l;
    }
    return true;
}

static void ape_note(SyborgModemState *s, const char *fmt, ...)
{
    char t[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (s->host->ape_flash) {
        s->host->ape_flash(s->host_ctx, 'N', 0, (const uint8_t *)t, MIN(n, (int)sizeof t - 1));
    }
}

/* Flash mode: the application side's update server (the one the PC uploaded before REBOOT 21/04 00; on a phone it
 * runs on the application CPU and programs its OneNAND). Not emulated: played here, as the RM-320 capture answers
 * [V every answer below, layouts as the modem's agent]: 80 -> 81 {00 02 00 00 00 00}; 84 {count, types} -> 85 as
 * 6F/84 with types 1 (the APE's root key hash) and 3 (PAPUB ID), all or nothing; 86 (hash table) -> 87 {00 00}; 10
 * -> 30 {00 00}; 01 (memory info) -> 21 {00 01 01 08 00 00 00 02 00 00}; 08 -> 28 {00 00}; 42 erase {count, then
 * per sub-block: 12 0c dev 00 start end (u32 big-endian, end inclusive)} -> 62 {00 x6}; 4c BLOCK_ADDR {dev u8, 00,
 * length u32, address u32 (bytes), name[16]} -> 6c {00 00}; 4b DATA {length u16, 00 00, data} -> 6b {00 x6}; 09
 * FLASH_END -> 29 {00 00}; 04 02 REBOOT after flashing: no answer, the phone restarts. 10 carries the partition
 * table {01 01 00 count ...10 bytes, then per partition 06 14 00 00 id u32, attribute u32, start u32, length u32}
 * (RM-320: 3 and 4 attribute 2 = the SOS core and ROFS images, 8 and 9 attribute 1 = FAT areas); a BLOCK_ADDR whose
 * name is "SOS-USER" is relative to the first attribute-1 partition [I: the name's meaning; the regions fit it and
 * that range was erased before], an unnamed one is absolute. Erases and data go to the
 * host's model of the application flash (host->ape_flash) and its journal. Refusals [I: codes not seen]: data with
 * no BLOCK_ADDR or beyond its length -> 6b {01 ...}, the bytes dropped. docs/research/n95-cmt-pc-port.md "Step 6" */
static bool ape_update_server(SyborgModemState *s, const uint8_t *m, size_t len)
{
    uint8_t a[64] = { 0 };
    switch (m[9]) {
    case 0x80:
        a[1] = 0x02;
        ape_adl_answer(s, m, 0x81, a, 6);
        break;
    case 0x84: {
        uint8_t b[60];
        uint32_t bn = 0, cnt = len > 10 ? m[10] : 0, found = 0;
        for (uint32_t i = 0; i < cnt && 12 + i < len; i++) {
            uint8_t t = m[12 + i];
            const uint8_t *d = t == 1 && s->ape_rkh_ok ? s->ape_rkh : t == 3 && s->ape_papub_ok ? s->ape_papub : NULL;
            uint32_t dl = t == 1 ? 16 : 20;
            if (!d || bn + 4 + dl > sizeof b) {
                continue;
            }
            b[bn] = 0x13;
            b[bn + 1] = 4 + dl;
            b[bn + 2] = t;
            b[bn + 3] = dl;
            memcpy(b + bn + 4, d, dl);
            bn += 4 + dl;
            found++;
        }
        uint8_t ans[62] = { found < cnt ? 1 : 0, found < cnt ? 0 : found };
        if (found == cnt) {
            memcpy(ans + 2, b, bn);
        } else {
            bn = 0;
        }
        ape_adl_answer(s, m, 0x85, ans, 2 + bn);
        break;
    }
    case 0x86:
        ape_adl_answer(s, m, 0x87, a, 2);
        break;
    case 0x10:
        s->ape_nparts = 0;
        for (size_t p = 24; p + 20 <= len && s->ape_nparts < 8 && m[p] == 0x06 && m[p + 1] == 0x14; p += 20) {
            s->ape_part[s->ape_nparts].id = be32(m + p + 4);
            s->ape_part[s->ape_nparts].attr = be32(m + p + 8);
            s->ape_part[s->ape_nparts].start = be32(m + p + 12);
            s->ape_part[s->ape_nparts].len = be32(m + p + 16);
            ape_note(s, "PARTITION %u attribute %u %#x-%#x", s->ape_part[s->ape_nparts].id,
                     s->ape_part[s->ape_nparts].attr, s->ape_part[s->ape_nparts].start,
                     s->ape_part[s->ape_nparts].start + s->ape_part[s->ape_nparts].len);
            s->ape_nparts++;
        }
        ape_adl_answer(s, m, 0x30, a, 2);
        break;
    case 0x01: {
        static const uint8_t info[10] = { 0x00, 0x01, 0x01, 0x08, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00 };
        ape_adl_answer(s, m, 0x21, info, sizeof info);
        break;
    }
    case 0x08:
        ape_note(s, "PREPARE");
        ape_adl_answer(s, m, 0x28, a, 2);
        break;
    case 0x42: {
        uint32_t n = len >= 12 ? (uint32_t)m[10] << 8 | m[11] : 0;
        for (uint32_t i = 0, p = 12; i < n && p + 12 <= len; i++, p += 2 + m[p + 1]) {
            uint64_t st = be32(m + p + 4), en = be32(m + p + 8);
            if (m[p] == 0x12 && en >= st && s->host->ape_flash) {
                s->host->ape_flash(s->host_ctx, 'E', st, NULL, en + 1 - st);
            }
        }
        ape_adl_answer(s, m, 0x62, a, 6);
        break;
    }
    case 0x4c:
        if (s->ape_blk_left) {
            ape_note(s, "BLOCK_ADDR before the last region was complete (%u bytes missing)", s->ape_blk_left);
        }
        s->ape_blk_left = len >= 20 ? be32(m + 12) : 0;
        s->ape_blk_addr = len >= 20 ? be32(m + 16) : 0;
        s->ape_regions++;
        if (len >= 36 && m[20]) {                       /* a named region: relative to its partition */
            uint32_t i = 0;
            if (!memcmp(m + 20, "SOS-USER", 9)) {
                while (i < s->ape_nparts && s->ape_part[i].attr != 1) {
                    i++;
                }
            } else {
                i = s->ape_nparts;
            }
            if (i < s->ape_nparts && s->ape_blk_addr + s->ape_blk_left <= s->ape_part[i].len) {
                s->ape_blk_addr += s->ape_part[i].start;
            } else {
                ape_note(s, "BLOCK_ADDR %.16s %#llx: no partition for it, data refused", (const char *)m + 20,
                         (unsigned long long)s->ape_blk_addr);
                s->ape_blk_left = 0;
                a[0] = 0x01;
            }
        }
        ape_adl_answer(s, m, 0x6c, a, 2);
        break;
    case 0x4b: {
        uint32_t n = len >= 14 ? (uint32_t)m[10] << 8 | m[11] : 0;
        if (s->ape_fail_at && s->ape_blocks + s->ape_bad + 1 == s->ape_fail_at) {
            s->ape_bad++;                               /* fault injection: a failing write (step 7) */
            ape_note(s, "DATA block %u refused (fault injected)", s->ape_fail_at);
            a[0] = 0x01;
        } else if (n + 14 > len || n > s->ape_blk_left) {
            s->ape_bad++;
            ape_note(s, "DATA of %u bytes refused (%u left in the region)", n, s->ape_blk_left);
            a[0] = 0x01;
        } else {
            if (s->host->ape_flash) {
                s->host->ape_flash(s->host_ctx, 'W', s->ape_blk_addr, m + 14, n);
            }
            s->ape_blk_addr += n;
            s->ape_blk_left -= n;
            s->ape_blocks++;
        }
        ape_adl_answer(s, m, 0x6b, a, 6);
        break;
    }
    case 0x09:
        s->ape_flash_end = true;
        ape_note(s, "FLASH_END (%u regions, %u data blocks, %u refused)", s->ape_regions, s->ape_blocks, s->ape_bad);
        ape_adl_answer(s, m, 0x29, a, 2);
        break;
    case 0x04:
        ape_note(s, "REBOOT %02x", len >= 11 ? m[10] : 0xff);
        modem_guest_error(s, "syborg-modem: APE update server: REBOOT %02x (FLASH_END %s): the phone restarts\n",
                          len >= 11 ? m[10] : 0xff, s->ape_flash_end ? "received" : "NOT received");
        s->flash_mode = false;
        s->host->power(s->host_ctx, 4);
        break;
    default:
        ape_note(s, "message %02x not handled", m[9]);
        modem_guest_error(s, "syborg-modem: APE update server: message %02x not handled\n", m[9]);
        break;
    }
    return true;
}

/* true when m was the ADL server's */
static bool sybmodem_ape_adl(SyborgModemState *s, const uint8_t *m, size_t len)
{
    if (m[3] != RES_APE_ADL || m[2] != DEV_PC) {
        return false;
    }
    if (s->flash_mode) {
        return ape_update_server(s, m, len);
    }
    uint8_t a[6] = { 0 };
    switch (m[9]) {
    case 0x02:                          /* update server upload starts */
        s->ape_ups_size = len >= 16 ? (uint32_t)m[12] << 24 | m[13] << 16 | m[14] << 8 | m[15] : 0;
        s->ape_ups_bytes = s->ape_ups_crc = 0;
        s->ape_ups_next = 1;
        ape_adl_answer(s, m, 0x22, a, 2);
        break;
    case 0x03: {                        /* one block */
        uint32_t blk = len >= 12 ? m[10] << 8 | m[11] : 0;
        uint32_t n = len >= 16 ? (uint32_t)m[12] << 24 | m[13] << 16 | m[14] << 8 | m[15] : 0;
        a[0] = m[10];
        a[1] = len >= 12 ? m[11] : 0;
        if (!blk || !s->ape_ups_next) {
            a[2] = 0x03;
        } else if (blk != s->ape_ups_next) {
            a[2] = 0x07;
        } else if (n != len - 16) {
            a[2] = 0x0e;
        } else {
            s->ape_ups_crc = ape_crc32(s->ape_ups_crc, m + 16, n);
            s->ape_ups_bytes += n;
            s->ape_ups_next++;
        }
        ape_adl_answer(s, m, 0x23, a, 6);
        break;
    }
    case 0x09:                          /* READY_FOR_REBOOT */
        a[0] = s->ape_ups_next && s->ape_ups_bytes == s->ape_ups_size ? 0x00 : 0x01;
        ape_adl_answer(s, m, 0x29, a, 2);
        break;
    case 0x04:                          /* REBOOT: 00 = into flash mode (02, after flashing: not handled yet) */
        if (len >= 11 && m[10] == 0x00) {
            ape_adl_flash_mode(s);
        } else {
            modem_guest_error(s, "syborg-modem: APE ADL: REBOOT mode %02x not handled\n", len >= 11 ? m[10] : 0xff);
        }
        break;
    default:
        modem_guest_error(s, "syborg-modem: APE ADL: message %02x not handled\n", m[9]);
        break;
    }
    return true;
}

void sybmodem_link_receive(SyborgModemState *s, const uint8_t *m, size_t len)
{
    if (len < 10 || len > MODEM_LINK_MAX) {
        s->link_dropped++;
        return;
    }
    s->link_received++;
    if (sybmodem_ape_adl(s, m, len)) {
        return;
    }
    if (s->flash_mode) {
        s->link_dropped++;                  /* Symbian is gone: nothing for its channels */
        return;
    }
    uint8_t obj = m[6];
    if (!obj && m[3] == 0xdb && (m[9] == 0x06 || m[9] == 0x08)) {
        return;                             /* the name service's answer to our own add/remove (modem_link_names) */
    }
    if (m[3] == 0x15 && m[9] == 0xc0) {
        /* MTC_STATE_INFO_IND: the modem's servers are up. Servers that opened before (EInfoServer does, early) were
           registered while the modem was still starting and the name service dropped that add [V: no DB 06 for
           it, 6F/01 then never reached 0x62], so register every served resource again (a repeated add for the same
           name is answered and changes nothing [I]) */
        for (unsigned h = 0; h < MODEM_PORTS * MODEM_HANDLES; h++) {
            if (s->ch[h].link_key && s->ch[h].served_len) {
                modem_link_names(s, s->ch[h].link_key, true);
            }
        }
    }
    bool sent = false;
    if (obj) {
        uint32_t key = sybmodem_link_route(s, obj, m[3]);
        if (key) {
            modem_push(s, RX_DELIVER, key, m, len);
            sent = true;
        }
    } else {
        for (unsigned h = 0; h < MODEM_PORTS * MODEM_HANDLES; h++) {
            ModemChannel *c = &s->ch[h];
            if (c->link_key && modem_subscribed(c, m[3], m[9])) {
                modem_push(s, RX_DELIVER, c->link_key, m, len);
                sent = true;
            }
        }
    }
    if (!sent) {
        s->link_dropped++;
        modem_guest_error(s, "syborg-modem: link: no channel for res %02x id %02x obj %02x\n", m[3], m[9], obj);
    }
}

static void modem_tx(SyborgModemState *s, unsigned port, uint32_t kind)
{
    ModemPort *p = &s->port[port];
    uint32_t v = p->tx_channel, len = MIN(p->tx_len, MODEM_BUF);
    if (CH_NUM(v) >= MODEM_CHANNELS || CH_HANDLE(v) == 0 || CH_HANDLE(v) >= MODEM_HANDLES || v >> 16) {
        modem_guest_error(s, "syborg-modem: port %u bad channel %u handle %u\n", port, CH_NUM(v), CH_HANDLE(v));
        return;
    }
    uint32_t chn = port << 16 | v;
    ModemChannel *c = modem_chan(s, chn);
    p->in_tx = 1;                   /* what this send produces is read back by the guest in the same call */
    switch (kind) {
    case TX_SEND:
        if (len >= 10 && s->link) {
            modem_link_send(s, chn, p->tx, len);
        } else if (len >= 10) {
            modem_request(s, chn, p->tx, len);
            modem_profile_inds(s, chn, p->tx[3] << 8 | p->tx[9]);  /* indications that follow this reply */
            sim_inds(s, chn, p->tx[3] << 8 | p->tx[9]);
        }
        break;
    case TX_DATA:
        data_from_guest(s, chn, p->tx, len);
        break;
    case TX_CAIF: {
        SybCcpuOut out = ccpu_out_ops;
        out.ctx = s;
        sybccpu_packet(&s->ccpu, &out, CH_NUM(v), p->tx, len);
        break;
    }
    case TX_SUBSCRIBE:
        c->subs_len = MIN(len, MODEM_SUBS);
        memcpy(c->subs, p->tx, c->subs_len);
        if (!s->link && modem_subscribed(c, RES_MTC, 0xc0) && !c->mtc_ind_sent) {
            modem_mtc_state_ind(s, chn);
            c->mtc_ind_sent = 1;
        }
        if (!s->link) {
            modem_profile_inds(s, chn, -1);
        } else {
            modem_link_subscribe(s);
        }
        break;
    case TX_SERVE:
        if (s->link && c->served_len) {
            modem_link_names(s, chn, false);
        }
        c->served_len = MIN(len, MODEM_SERVED);
        memcpy(c->served, p->tx, c->served_len);
        if (s->link) {
            modem_link_names(s, chn, true);
        }
        break;
    case TX_OPEN:
    case TX_CLOSE:
        if (s->link && c->served_len) {
            modem_link_names(s, chn, false);        /* the object's resources go with it */
        }
        /* a channel object opened or closed: nothing addressed to its earlier life reaches it (the guest reuses
           handles): delayed replies cancelled, queued frames purged, SMS registration and data route dropped */
        memset(c, 0, sizeof(*c));
        modem_forget_channel(s, chn);
        if (kind == TX_OPEN) {
            s->chan_key[port][CH_NUM(v)] = chn;
            c->link_key = chn;
        } else if (s->chan_key[port][CH_NUM(v)] == chn) {
            s->chan_key[port][CH_NUM(v)] = 0;
        }
        if (s->link && kind == TX_CLOSE) {
            modem_link_subscribe(s);        /* its resources may no longer be wanted */
        }
        break;
    default:
        modem_guest_error(s, "syborg-modem: port %u bad kind %u\n", port, kind);
    }
    p->in_tx = 0;
}

/* link mode: the resources a channel object serves, registered with (add) or removed from the modem's PhoNet name
   service (PN_NAMESERVICE 0xDB: PNS_NAME_ADD_REQ 0x05 {00 00, name u32 = the resource, device, object, flags 00,
   00}, PNS_NAME_REMOVE_REQ 0x07 {00 00, name u32}). The modem's router sends a request for a resource that is not
   its own to the entry's device and object; without the entry it drops it [V: the ADL server's 6F/01 asks
   PN_EPOC_INFO 0x62 (EInfoServer) and got nothing until 0x62 -> 6c/0b was added]. On a phone the APE side registers
   its resources the same way [I: the N95's Symbian side sends its own PNS_NAME_ADD_REQ, docs/research/
   n95-cmt-recorded-isi.md; which component does it for ISC servers is not known]. The router's answer (DB 06 /
   DB 08) is addressed to object 0 and dropped in sybmodem_link_receive. docs/research/n95-cmt-pc-port.md */
static void modem_link_names(SyborgModemState *s, uint32_t chn, bool add)
{
    ModemChannel *c = modem_chan(s, chn);
    for (uint32_t i = 0; i < c->served_len && s->host->link_send && !s->flash_mode; i++) {
        uint8_t m[20] = { 0x00, 0x00, DEV_APE, 0xdb, 0, 0, 0x00, 0x00, (uint8_t)++s->link_names_tid,
                          add ? 0x05 : 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, c->served[i],
                          DEV_APE, (uint8_t)CH_NUM(chn), 0x00, 0x00 };
        uint32_t len = add ? 20 : 16;
        m[4] = (len - 6) & 0xff;
        m[5] = (len - 6) >> 8;
        s->link_sent++;
        s->host->link_send(s->host_ctx, m, len);
    }
}

/* everything pending for channel object chn: delayed replies, queued frames, SMS and data routing */
static void modem_forget_channel(SyborgModemState *s, uint32_t chn)
{
    for (int i = 0; i < MODEM_LATE; i++) {
        if (s->late[i].busy && s->late[i].channel == chn) {
            modem_timer_del(s, s->late[i].timer);
            s->late[i].busy = 0;
            s->late[i].snd_slot = -1;
        }
    }
    ModemPort *p = &s->port[CH_PORT(chn)];
    uint32_t kept = 0, hold = 0;
    for (uint32_t i = 0; i < p->count; i++) {
        ModemFrame *f = &p->fifo[(p->head + i) % MODEM_FIFO];
        if (f->channel == chn) {
            continue;
        }
        if (kept != i) {
            p->fifo[(p->head + kept) % MODEM_FIFO] = *f;
        }
        hold += i >= p->count - p->hold;    /* still in the held tail (frames of the guest's own send) */
        kept++;
    }
    p->count = kept;
    p->hold = MIN(hold, kept);
    modem_update_irq(p);
    if (s->sms_key == chn) {
        s->sms_key = 0;
    }
    if (s->data_ch && s->chan_key[s->data_port][s->data_ch] == chn) {
        s->data_ch = 0;
    }
}


/* ---- SMS */

static bool modem_sms_pp(SyborgModemState *s)
{
    char v[16];
    return modem_config(s, "modem.sms", v, sizeof(v)) > 0 && v[0] == 'p';
}

/* SMS kept while reception was off: delivered once the phone switches it on */
static void modem_sms_flush(SyborgModemState *s)
{
    for (uint32_t i = 0; i < s->sms_held && s->sms_key; i++) {
        modem_deliver_sms(s, s->sms_hold[i], s->sms_hold_len[i]);
    }
    s->sms_held = 0;
}

void sybmodem_sms_fire(void *opaque)
{
    modem_sms_flush(opaque);
}

static void modem_deliver_sms(SyborgModemState *s, const uint8_t *tpdu, int n)
{
    if (modem_sms_pp(s)) {
        /* 02 08 PP_ROUTING_NTF {00 01, sb 11 container, sb 82 SMSC (04.11 form), sb 80 {N, 0, TPDU}}: 8-bit sub-block
           ids and lengths (N95 nokiatsy 0x808d7a0c) [V] */
        uint8_t d[4 + 4 + 12 + 4 + 200 + 4];
        int l2 = (4 + n + 3) & ~3, o = 0;
        d[o++] = 0x00; d[o++] = 0x01;
        d[o++] = 0x11; d[o++] = 4 + 12 + l2; d[o++] = 0x00; d[o++] = 0x00;
        const uint8_t sc[12] = { 0x82, 0x0c, 0x02, 0x08, 0x07, 0x91, 0x01, 0x00, 0x00, 0x00, 0x00, 0xf0 };
        memcpy(d + o, sc, 12);
        o += 12;
        d[o++] = 0x80; d[o++] = l2; d[o++] = n; d[o++] = 0x00;
        memcpy(d + o, tpdu, n);
        memset(d + o + n, 0, l2 - 4 - n);
        o += l2 - 4;
        modem_reply(s, s->sms_key, 0x02, 0x00, 0x08, d, o);
        modem_log(s, s->sms_key, "ch %u SIM: incoming SMS (pp-routing), %d-byte TPDU", CH_NUM(s->sms_key), n);
        return;
    }
    uint8_t d[8 + 16 + 8 + 200];
    int o = 0, tl = (6 + n + 3) & ~3;
    d[o++] = 0x00; d[o++] = 0x02;
    const uint8_t sc[16] = { 0x00, 0x82, 0x00, 0x10, 0x02, 0x08, 0x07, 0x91, 0x01, 0x00, 0x00, 0x00, 0x00, 0xf0 };
    memcpy(d + o, sc, 16);
    o += 16;
    d[o++] = 0x00; d[o++] = 0x1c; d[o++] = tl >> 8; d[o++] = tl & 0xff; d[o++] = n; d[o++] = 0x00;
    memcpy(d + o, tpdu, n);
    memset(d + o + n, 0, tl - 6 - n);
    o += tl - 6;
    modem_reply(s, s->sms_key, 0x02, 0x00, 0x43, d, o);
    modem_log(s, s->sms_key, "ch %u SIM: incoming SMS, %d-byte TPDU", CH_NUM(s->sms_key), n);
}

/* ---- the register window */

uint32_t sybmodem_read(SyborgModemState *s, unsigned port, uint32_t off, unsigned size)
{
    ModemPort *p = &s->port[port];
    ModemFrame *f = p->count ? &p->fifo[p->head] : NULL;
    if (off >= 0x1800 && off < 0x1800 + MODEM_BUF) {
        uint32_t v = 0;
        for (unsigned i = 0; i < size; i++) {
            uint32_t k = off - 0x1800 + i;
            if (f && k < f->len) {
                v |= (uint32_t)f->data[k] << (8 * i);
            }
        }
        return v;
    }
    switch (off) {
    case 0x000: return SYBMODEM_ID;
    case 0x010: return p->count;
    case 0x014: return f ? f->channel : 0;
    case 0x018: return f ? f->len : 0;
    case 0x01c: return f ? f->kind : 0;
    case 0x024: return p->int_enable;
    }
    modem_guest_error(s, "syborg-modem: bad read 0x%x\n", (int)off);
    return 0;
}

void sybmodem_write(SyborgModemState *s, unsigned port, uint32_t off, uint32_t value, unsigned size)
{
    ModemPort *p = &s->port[port];
    if (off >= 0x1000 && off < 0x1000 + MODEM_BUF) {
        for (unsigned i = 0; i < size && off - 0x1000 + i < MODEM_BUF; i++) {
            p->tx[off - 0x1000 + i] = value >> (8 * i);
        }
        return;
    }
    switch (off) {
    case 0x004: p->tx_channel = value; return;
    case 0x008: p->tx_len = value; return;
    case 0x00c: modem_tx(s, port, value); return;
    case 0x020:
        if (p->count) {
            p->head = (p->head + 1) % MODEM_FIFO;
            p->count--;
            p->hold = MIN(p->hold, p->count);   /* frames queued before the send come first */
            if (port == s->data_port && p->count <= MODEM_FIFO / 2 && s->host->net_present(s->host_ctx)) {
                s->host->net_flush(s->host_ctx);   /* packets held back for room */
            }
        }
        modem_update_irq(p);
        return;
    case 0x024:
        p->int_enable = value & 1;
        modem_update_irq(p);
        return;
    }
    modem_guest_error(s, "syborg-modem: bad write 0x%x\n", (int)off);
}

/* ---- set-up, the reply table, reset, migration */

void sybmodem_init(SyborgModemState *s, const SybModemHost *host, void *ctx, const char *config)
{
    s->host = host;
    s->host_ctx = ctx;
    s->config = config;
    for (int i = 0; i < MODEM_PORTS; i++) {
        s->port[i].s = s;
    }
    for (int i = 0; i < MODEM_LATE; i++) {
        s->late[i].s = s;
        s->late[i].snd_slot = -1;
    }
    s->ape_rkh_ok = modem_config_bytes(s, "ape.rkh", s->ape_rkh, 16);
    s->ape_papub_ok = modem_config_bytes(s, "ape.papub", s->ape_papub, 20);
    s->ape_fail_at = modem_config_int(s, "ape.fail_data", 0);
}

static unsigned hex_value(const char *w)
{
    unsigned v = 0;
    for (; hex_nibble(*w) >= 0; w++) {
        v = v * 16 + hex_nibble(*w);
    }
    return v;
}

int sybmodem_load_replies(SyborgModemState *s, char *text)
{
    unsigned lines = 1;
    for (const char *c = text; *c; c++) {
        lines += *c == '\n';
    }
    s->replies = SYBMODEM_ALLOC_ZERO(lines * sizeof(ModemReply));
    s->nreplies = 0;
    if (!s->replies) {
        return -1;
    }
    for (char *l = text; l && *l;) {
        char *nl = strchr(l, '\n');
        if (nl) {
            *nl = 0;
        }
        char *hash = strchr(l, '#');
        if (hash) {
            *hash = 0;
        }
        static unsigned v[4 + MODEM_REPLY_MAX];     /* at set-up only: not re-entered */
        unsigned nf = 0;
        for (char *w = l; *w && nf < sizeof(v) / sizeof(v[0]);) {
            while (*w == ' ' || *w == '\t' || *w == '\r') {
                w++;
            }
            if (!*w) {
                break;
            }
            v[nf++] = hex_value(w);
            while (*w && *w != ' ' && *w != '\t' && *w != '\r') {
                w++;
            }
        }
        if (nf >= 4) {
            ModemReply *r = &s->replies[s->nreplies++];
            r->res = v[0]; r->req = v[1]; r->resp = v[2]; r->len = MIN(v[3], MODEM_REPLY_MAX);
            for (unsigned i = 4; i < nf && i - 4 < MODEM_REPLY_MAX; i++) {
                r->data[i - 4] = v[i];
            }
        }
        l = nl ? nl + 1 : NULL;
    }
    return s->nreplies;
}

void sybmodem_reset(SyborgModemState *s)
{
    for (int i = 0; i < MODEM_PORTS; i++) {
        s->port[i].head = s->port[i].count = s->port[i].int_enable = 0;
        modem_update_irq(&s->port[i]);
    }
    memset(s->ch, 0, sizeof(s->ch));
    for (int i = 0; i < MODEM_LATE; i++) {
        modem_timer_del(s, s->late[i].timer);
        s->late[i].busy = 0;
    }
    modem_timer_del(s, s->power_timer);
    s->power_what = 0;
    s->mtc_state = 0x01;
    s->mtc_asked = false;
    s->sim_told = -1;
    s->pin_ok = false;
    s->pin_tries = 3;
    for (int i = 0; i < MODEM_PORTS; i++) {
        s->port[i].hold = 0;
    }
    for (int i = 0; i < MODEM_LATE; i++) {
        s->late[i].snd_slot = -1;
    }
    memset(s->chan_key, 0, sizeof(s->chan_key));
    memset(s->pipe_pep_ch, 0, sizeof(s->pipe_pep_ch));
    s->sms_key = 0;
    s->sms_held = 0;
    modem_timer_del(s, s->sms_timer);
    s->data_ch = s->data_port = 0;
    s->gpds_cid = s->pipe_next = 0;
    s->gpds_attached = s->gpds_detached = 0;
    s->gpds_pdp_type = s->gpds_apn_len = 0;
    s->aud_src = s->aud_on = 0;
    memset(s->em_told, 0, sizeof(s->em_told));
    sybccpu_reset(&s->ccpu);
}

int sybmodem_post_load(SyborgModemState *s)
{
    for (int i = 0; i < MODEM_PORTS; i++) {
        if (s->port[i].head >= MODEM_FIFO || s->port[i].count > MODEM_FIFO) {
            return -1;
        }
        for (int k = 0; k < MODEM_FIFO; k++) {
            if (s->port[i].fifo[k].len > MODEM_MAX_MSG) {
                return -1;
            }
        }
        if (s->port[i].hold > s->port[i].count) {
            return -1;
        }
        modem_update_irq(&s->port[i]);
    }
    if (s->data_port >= MODEM_PORTS || s->data_ch >= MODEM_CHANNELS || s->gpds_apn_len > sizeof(s->gpds_apn)) {
        return -1;
    }
    for (int i = 0; i < MODEM_PORTS * MODEM_HANDLES; i++) {
        if (s->ch[i].subs_len > MODEM_SUBS) {
            return -1;
        }
    }
    for (int i = 0; i < 256; i++) {
        if (s->pipe_pep_ch[i] >= MODEM_CHANNELS) {
            return -1;
        }
    }
    for (int i = 0; i < MODEM_LATE; i++) {
        if (s->late[i].len > sizeof(s->late[i].data) || s->late[i].snd_slot < -1 || s->late[i].snd_slot >= 16) {
            return -1;
        }
    }
    return 0;
}

/* An incoming SMS (SMS-DELIVER TPDU in hex): SMS_RECEIVED_MSG_IND (02 43) {00, 02 sub-blocks: 0082 SMSC
 * address, 001C TPDU} (or PP_ROUTING_NTF for pp-routing phones) to the channel that activated reception
 * (nokiatsy 0x80e90e0e; docs/research/n8-sms-receive.md). tools/sms_provision.py builds the operator
 * settings message. */
const char *sybmodem_sms(SyborgModemState *s, const char *value)
{
    uint8_t tpdu[200];
    int n = 0;
    size_t hl = strlen(value);
    if (hl & 1) {
        return "odd number of hex digits";
    }
    if (hl / 2 > sizeof(tpdu)) {
        return "TPDU over 200 bytes";
    }
    for (const char *p = value; p[0] && p[1] && n < (int)sizeof(tpdu); p += 2) {
        int hi = hex_nibble(p[0]), lo = hex_nibble(p[1]);
        if (hi < 0 || lo < 0) {
            return "not hex";
        }
        tpdu[n++] = hi << 4 | lo;
    }
    if (!sim_present(s) || n < 2 || (tpdu[0] & 3) != 0) {
        return "no SIM, or not an SMS-DELIVER";
    }
    if (!s->sms_key) {
        /* the phone has not switched SMS reception on yet (the 808's messaging stack does that ~60 s after
           boot): kept, delivered when it does (as a network holds a message for a phone that is not ready) */
        if (s->sms_held >= MODEM_SMS_HELD) {
            return "reception not active yet and 8 messages already waiting";
        }
        memcpy(s->sms_hold[s->sms_held], tpdu, n);
        s->sms_hold_len[s->sms_held++] = n;
        return NULL;
    }
    modem_deliver_sms(s, tpdu, n);
    return NULL;
}

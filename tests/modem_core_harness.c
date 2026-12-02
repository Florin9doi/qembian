/*
 * Host-side harness for the fake modem core (src/qemu-syborg/hw/arm/syborg_modem_core.c), built as the hosted
 * board builds it (SYBMODEM_HOSTED, src/hosted/include/board/syborg_modem_env.h) with stub host callbacks.
 * Used by tests/modem_unit_test.py (class ModemCoreReplies); no QEMU, no phone.
 *
 *   modem_core_harness CONFIG TABLE WALLSECONDS REQ...
 *
 * CONFIG: the board config string ("sim.present=1;..."), TABLE: a reply table file in the .tab format
 * ("RR QQ PP LEN DATA..", tools/isi.py gen-table) or "-", WALLSECONDS: host UTC for the RTC reply (-1 = no clock).
 * Each REQ is "RES,ID,DATA..." in hex (e.g. "17,0A,03,00"); it is sent with tid 0x42 on ISC channel 7. Every
 * delivered frame is printed as "RES ID TID DATA.." (hex, data = the bytes after the message id).
 * Link mode (CONFIG contains "harness.link=1"): requests go out through the link (printed "LINK <hex message>"),
 * "<HEX" delivers a whole PhoNet message from the modem (sybmodem_link_receive), "<<FILE" one read from a file (raw
 * bytes, up to MODEM_LINK_MAX: a PC's 64 KB flash blocks), "S,RES,ID" subscribes channel 7,
 * "+RES,RES" says the current channel object serves those resources (TX_SERVE).
 * "@H,N" opens channel object handle H on ISC channel N and makes it the current one (requests and "S" after it);
 * with "harness.showch=1" in CONFIG every delivered frame starts with "hH " (the handle it went to).
 * Phone services: the vibra hook prints "VIBRA on|off MAG MS RES ID OP" (hex RES ID OP); "P,CAP,CHARGER,STATUS"
 * (decimal, -1 = unknown) gives the host's power supply values and calls sybmodem_power_changed, "P-" takes them
 * away (no host values: the table's stand). "R=TEXT" gives the host's modemstate file text (';' for new lines, e.g.
 * "R=sim=pin;pin=4321") and calls sybmodem_radio_changed, "R-" takes it away; the radio_request hook prints
 * "RADIO airplane N" when CONFIG has "harness.radio=1". "harness.inds=1" in CONFIG: each request is followed by the indications TX_SEND sends after
 * it (modem_profile_inds, sim_inds).
 *
 * Original work for qembian.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "syborg_modem_core.c"
#undef vsnprintf                        /* the env header maps it to hvsnprintf: here that is the C library's */

int hvsnprintf(char *buf, size_t n, const char *fmt, va_list ap)
{
    return vsnprintf(buf, n, fmt, ap);
}

void *sybmodem_host_alloc_zero(size_t n)
{
    return calloc(1, n);
}

static int64_t wall = -1;

static void h_irq(void *c, int p, int l) {}
static void h_mod(void *c, SybModemTimer *t, int ms) {}
static void h_del(void *c, SybModemTimer *t) {}
static void h_err(void *c, const char *t) { fprintf(stderr, "guest error: %s", t); }
static void h_power(void *c, int w) { printf("POWER %d\n", w); }
static bool h_net_present(void *c) { return false; }
static void h_net_send(void *c, const uint8_t *f, size_t n) {}
static void h_net_flush(void *c) {}
static bool h_ring_written(void *c, int s, uint32_t p, uint64_t *t) { return false; }
static uint32_t h_pending(void *c, int s, uint64_t t) { return 0; }
static uint32_t h_ring_size(void *c, int s) { return 0; }
static void h_beep(void *c, uint32_t hz, uint32_t ms, uint32_t g) {}
static int64_t h_wall(void *c) { return wall; }
static void h_vibra(void *c, const SybModemVibra *v)
{
    printf("VIBRA %s %u %u %02X %02X %02X\n", v->on ? "on" : "off", v->magnitude, v->ms, v->res, v->id, v->op);
}
static bool power_set;
static SybModemPower power;
static bool h_power_supply(void *c, SybModemPower *out)
{
    if (power_set) {
        *out = power;
    }
    return power_set;
}
static bool radio_set;
static SybModemRadio radio;
static bool h_radio_state(void *c, SybModemRadio *out)
{
    if (radio_set) {
        *out = radio;
    }
    return radio_set;
}
static bool radio_print;               /* "harness.radio=1": print the radio_request hook's calls */
static void h_radio_request(void *c, int airplane)
{
    if (radio_print) {
        printf("RADIO airplane %d\n", airplane);
    }
}
static void h_link(void *c, const uint8_t *m, size_t n)
{
    printf("LINK");
    for (size_t i = 0; i < n; i++) {
        printf(" %02X", m[i]);
    }
    printf("\n");
}

static void h_ape(void *c, char kind, uint64_t off, const uint8_t *d, size_t n)
{
    if (kind == 'N') {
        printf("APE N %.*s\n", (int)n, (const char *)d);
    } else {
        printf("APE %c %llx %zx%s", kind, (unsigned long long)off, n, kind == 'W' ? ":" : "\n");
        for (size_t i = 0; kind == 'W' && i < n && i < 8; i++) {
            printf(" %02X", d[i]);
        }
        if (kind == 'W') {
            printf("\n");
        }
    }
}

int main(int argc, char **argv)
{
    static SyborgModemState s;
    static SybModemHost host = { h_irq, h_mod, h_del, h_err, h_power, h_net_present, h_net_send, h_net_flush,
                                 h_ring_written, h_pending, h_ring_size, h_beep, h_wall };
    host.vibra = h_vibra;
    host.power_supply = h_power_supply;
    host.radio_state = h_radio_state;
    host.radio_request = h_radio_request;
    if (argc < 4) {
        fprintf(stderr, "usage: %s CONFIG TABLE WALLSECONDS REQ...\n", argv[0]);
        return 2;
    }
    wall = strtoll(argv[3], NULL, 10);
    if (wall < 0) {
        host.wall_seconds = NULL;
    }
    bool link = strstr(argv[1], "harness.link=1") != NULL;
    if (link) {
        host.link_send = h_link;
        host.ape_flash = h_ape;     /* the application side's flash in flash mode: printed "APE E/W/N ..." */
    }
    sybmodem_init(&s, &host, NULL, argv[1]);
    sybmodem_reset(&s);
    if (link) {
        sybmodem_link_enable(&s);
    }
    if (strcmp(argv[2], "-")) {
        FILE *f = fopen(argv[2], "r");
        if (!f) {
            perror(argv[2]);
            return 2;
        }
        static char text[1 << 20];
        size_t n = fread(text, 1, sizeof(text) - 1, f);
        fclose(f);
        text[n] = 0;
        sybmodem_load_replies(&s, text);
    }
    uint32_t ch = 1 << 8 | 7;           /* port 0, handle 1, ISC channel 7 */
    s.chan_key[0][7] = ch;              /* channel 7 open (as TX_OPEN records it) */
    modem_chan(&s, ch)->link_key = ch;
    bool showch = strstr(argv[1], "harness.showch=1") != NULL;
    bool inds = strstr(argv[1], "harness.inds=1") != NULL;     /* TX_SEND's follow-up indications too */
    radio_print = strstr(argv[1], "harness.radio=1") != NULL;
    for (int a = 4; a < argc; a++) {
        uint8_t m[4096] = { 0 };
        if (argv[a][0] == '@') {        /* open another channel object, as TX_OPEN does */
            char *p = argv[a] + 1;
            unsigned h = strtoul(p, &p, 16), num = strtoul(p + (*p == ','), NULL, 16);
            ch = (h & 0xff) << 8 | (num & 0xff);
            memset(modem_chan(&s, ch), 0, sizeof(ModemChannel));
            s.chan_key[0][num & 0xff] = ch;
            modem_chan(&s, ch)->link_key = ch;
            continue;
        }
        if (argv[a][0] == '+') {        /* the current channel object serves these resources (TX_SERVE) */
            ModemPort *tp = &s.port[0];
            unsigned n = 0;
            for (char *p = argv[a] + 1; *p && n < sizeof(tp->tx);) {
                tp->tx[n++] = (uint8_t)strtoul(p, &p, 16);
                while (*p == ',') {
                    p++;
                }
            }
            tp->tx_channel = ch & 0xffff;
            tp->tx_len = n;
            modem_tx(&s, 0, TX_SERVE);
            continue;
        }
        if (argv[a][0] == 'P') {        /* the host's power supply */
            power_set = argv[a][1] == ',';
            if (power_set && sscanf(argv[a] + 2, "%d,%d,%d", &power.capacity, &power.charger, &power.status) != 3) {
                return 2;
            }
            sybmodem_power_changed(&s);
            goto drain;
        }
        if (argv[a][0] == 'R' && (argv[a][1] == '=' || argv[a][1] == '-')) {   /* the host's modemstate file text */
            radio_set = argv[a][1] == '=' && sybmodem_radio_parse(argv[a] + 2, strlen(argv[a] + 2), &radio);
            sybmodem_radio_changed(&s);
            goto drain;
        }
        if (argv[a][0] == '<' && argv[a][1] == '<') {    /* link mode: a whole message from a file */
            static uint8_t big[MODEM_LINK_MAX + 1];
            FILE *f = fopen(argv[a] + 2, "rb");
            if (!f) {
                perror(argv[a] + 2);
                return 2;
            }
            size_t n = fread(big, 1, sizeof(big), f);
            fclose(f);
            sybmodem_link_receive(&s, big, n);
            goto drain;
        }
        if (argv[a][0] == '<' || argv[a][0] == 'S') {    /* link mode: from the modem / a subscription */
            unsigned n = 0;
            for (char *p = argv[a] + 1 + (argv[a][0] == 'S'); *p && n < sizeof(m);) {
                m[n++] = (uint8_t)strtoul(p, &p, 16);
                while (*p == ',') {
                    p++;
                }
            }
            if (argv[a][0] == 'S') {
                ModemChannel *c = modem_chan(&s, ch);
                memcpy(c->subs + c->subs_len, m, 2);
                c->subs_len += 2;
                if (s.link) {
                    modem_link_subscribe(&s);    /* as TX_SUBSCRIBE does: the modem gets the resource set */
                }
                continue;
            }
            sybmodem_link_receive(&s, m, n);
            goto drain;
        }
        unsigned v[246], n = 0;
        for (char *p = argv[a]; *p && n < 246;) {
            v[n++] = (unsigned)strtoul(p, &p, 16);
            while (*p == ',') {
                p++;
            }
        }
        if (n < 2) {
            return 2;
        }
        m[3] = v[0];
        m[8] = 0x42;
        m[9] = v[1];
        for (unsigned i = 2; i < n; i++) {
            m[10 + i - 2] = v[i];
        }
        uint32_t len = 10 + n - 2;
        m[4] = (len - 6) & 0xff;
        if (link) {
            modem_link_send(&s, ch, m, len);
        } else {
            modem_request(&s, ch, m, len);
            if (inds) {                 /* as TX_SEND: the indications that follow a reply */
                modem_profile_inds(&s, ch, m[3] << 8 | m[9]);
                sim_inds(&s, ch, m[3] << 8 | m[9]);
            }
        }
drain:;
        ModemPort *p = &s.port[0];
        while (p->count) {
            ModemFrame *f = &p->fifo[p->head];
            p->head = (p->head + 1) % MODEM_FIFO;
            p->count--;
            if (f->kind != RX_DELIVER) {
                continue;
            }
            if (showch) {
                printf("h%X ", CH_HANDLE(f->channel));
            }
            printf("%02X %02X %02X", f->data[3], f->data[9], f->data[8]);
            for (uint32_t i = 10; i < f->len; i++) {
                printf(" %02X", f->data[i]);
            }
            printf("\n");
        }
    }
    return 0;
}

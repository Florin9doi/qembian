/*
 * Host unit test of src/qemu-ngage/hw/arm/siemens_sx1_ipc.c (the Siemens SX1 modem peer's frame check,
 * DSY IPC reply-table lines and clock reply).
 *   cc -std=gnu11 -Wall -Itests/ngage_shim $(pkg-config --cflags glib-2.0) -o build/sx1_modem_test \
 *      tests/sx1_modem_test.c src/qemu-ngage/hw/arm/siemens_sx1_ipc.c $(pkg-config --libs glib-2.0) \
 *      && build/sx1_modem_test
 */
#include "qemu/osdep.h"
#include <assert.h>
#include "../src/qemu-ngage/hw/arm/siemens_sx1_ipc.h"

/* The phone's own frames from a run (emux_k1.csy): the FCS covers address, control and length */
static void fcs_matches_the_phones_sabm(void)
{
    const uint8_t sabm[] = { 0x03, 0x3f, 0x01 };    /* F9 03 3F 01 1C F9 */

    assert(sx1_mux_fcs(sabm, 3) == 0x1c);
}

/* Bug: the peer computed the UIH FCS over address and control only (0x65): the phone's UIH frames
 * carry the FCS over the length byte too (0x4E), so its replies would have been dropped. */
static void uih_fcs_includes_the_length_byte(void)
{
    const uint8_t uih[] = { 0x13, 0xef, 0x2d };     /* DLCI 4 UIH, 22 data bytes */

    assert(sx1_mux_fcs(uih, 3) == 0x4e);
    assert(sx1_mux_fcs(uih, 2) != 0x4e);
}

static void ua_fcs_as_sent(void)
{
    const uint8_t ua[] = { 0x03, 0x73, 0x01 };      /* UA, F set, DLCI 0, C/R 1 */

    assert(sx1_mux_fcs(ua, 3) == 0xd7);
}

static void reply_line_with_data(void)
{
    uint8_t g, f, st, d[8];

    assert(sx1_modem_parse_reply("reply 09 04 : 00 01   # u16", &g, &f, &st, d, sizeof(d)) == 2);
    assert(g == 9 && f == 4 && st == 0x30 && d[0] == 0 && d[1] == 1);
}

static void reply_line_with_status_no_data(void)
{
    uint8_t g, f, st, d[8];

    assert(sx1_modem_parse_reply("  reply 0a 04 ff", &g, &f, &st, d, sizeof(d)) == 0);
    assert(g == 0x0a && f == 4 && st == 0xff);
}

static void reply_line_time(void)
{
    uint8_t g, f, st, d[8];

    assert(sx1_modem_parse_reply("reply 09 03 : time  # clock", &g, &f, &st, d, sizeof(d)) == SX1_REPLY_TIME);
    assert(g == 9 && f == 3);
}

static void reply_line_rejects_bad_input(void)
{
    uint8_t g, f, st, d[2];

    assert(sx1_modem_parse_reply("# reply 09 04", &g, &f, &st, d, sizeof(d)) == -1);
    assert(sx1_modem_parse_reply("reply 09", &g, &f, &st, d, sizeof(d)) == -1);
    assert(sx1_modem_parse_reply("reply 09 04 : 100", &g, &f, &st, d, sizeof(d)) == -1);    /* > 0xff */
    assert(sx1_modem_parse_reply("reply 09 04 : 1 2 3", &g, &f, &st, d, sizeof(d)) == -1);  /* > max */
    assert(sx1_modem_parse_reply("reply 09 04 : zz", &g, &f, &st, d, sizeof(d)) == -1);
}

/* Bug: request 09 03 got an empty reply and the DSY built a TDateTime from stack garbage (data abort
 * in EUser's date code): the reply is 7 u16 LE, s, min, h, day, month 1.., year, (day of week) */
static void clock_reply_layout(void)
{
    struct tm t = { .tm_sec = 42, .tm_min = 28, .tm_hour = 23, .tm_mday = 29, .tm_mon = 10,
                    .tm_year = 126, .tm_wday = 0 };
    uint8_t d[14];
    const uint8_t want[14] = { 42, 0, 28, 0, 23, 0, 29, 0, 11, 0, 0xea, 0x07, 0, 0 };

    sx1_modem_time_data(&t, d);
    assert(memcmp(d, want, sizeof(d)) == 0);
}

/* Request 09 09 as the phone sent it when the owner set 04:00 on 01/01/2015 (a Thursday): s, min, h,
 * day, month, year, day of week, + 1 byte. The modem keeps it and answers 09 03 with it at the next boot. */
static void set_clock_request_parses(void)
{
    const uint8_t d[15] = { 0, 0, 0, 0, 4, 0, 1, 0, 1, 0, 0xdf, 0x07, 4, 0, 0 };
    int64_t s;

    assert(sx1_modem_time_parse(d, sizeof(d), &s));
    assert(s == 1420084800);            /* 2015-01-01 04:00:00 */
}

static void set_clock_request_rejects_bad_dates(void)
{
    const uint8_t month13[15] = { 0, 0, 0, 0, 4, 0, 1, 0, 13, 0, 0xdf, 0x07, 4, 0, 0 };
    const uint8_t day0[15] = { 0, 0, 0, 0, 4, 0, 0, 0, 1, 0, 0xdf, 0x07, 4, 0, 0 };
    int64_t s;

    assert(!sx1_modem_time_parse(month13, sizeof(month13), &s));
    assert(!sx1_modem_time_parse(day0, sizeof(day0), &s));
    assert(!sx1_modem_time_parse(day0, 11, &s));     /* short */
}

int main(void)
{
    fcs_matches_the_phones_sabm();
    uih_fcs_includes_the_length_byte();
    ua_fcs_as_sent();
    reply_line_with_data();
    reply_line_with_status_no_data();
    reply_line_time();
    reply_line_rejects_bad_input();
    clock_reply_layout();
    set_clock_request_parses();
    set_clock_request_rejects_bad_dates();
    printf("sx1_modem_test: ok\n");
    return 0;
}

/*
 * Host unit test of src/qemu-ngage/hw/arm/ngage_isi.c: the reply table and the frames the board
 * queues, for the N-Gage's NOSDRIVER channels and the Nokia 6600's ISA_IF path (isa_chan).
 *   cc -std=gnu11 -Wall -Itests/ngage_shim $(pkg-config --cflags glib-2.0) -o build/ngage_isi_test \
 *      tests/ngage_isi_test.c src/qemu-ngage/hw/arm/ngage_isi.c $(pkg-config --libs glib-2.0) \
 *      && build/ngage_isi_test
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/core/cpu.h"
#include <assert.h>
#include <unistd.h>
#include <sys/wait.h>
#include "../src/qemu-ngage/hw/arm/ngage_isi.h"
#include "system/rtc.h"
#include "qemu/timer.h"

GString *shim_log;
static CPUState cpu0;
CPUState *first_cpu = &cpu0;
uint8_t shim_mem[65536];
uint32_t shim_mem_base = 0x80000000;
struct tm shim_rtc_tm;

static uint8_t got[8192];
static uint32_t gotlen;

/* the stub's DFC: fetch one delivery, copy its bytes */
static bool fetch(void)
{
    uint32_t dlc = 0, a1 = 0, req = 0;

    if (!ngage_isi_fetch(&dlc, &a1, &req, &gotlen)) {
        return false;
    }
    for (uint32_t i = 0; i < gotlen; i += 4) {
        uint32_t w = ngage_isi_fetched_word(i);
        memcpy(got + i, &w, 4);
    }
    ngage_isi_done(0);
    return true;
}

static void load(const char *text)
{
    char path[] = "/tmp/ngage_isi_testXXXXXX";
    int fd = mkstemp(path);

    assert(fd >= 0);
    assert(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
    close(fd);
    ngage_isi_load(path);
    unlink(path);
}

/* 6600 CRC handshake (isaapi CheckCrcMsgL): request to object 0x10 from 0x37, reply data[1] = 0x82 */
static void test_isa_crc_reply(void)
{
    static const uint8_t req[] = { 0x01, 0x00, 0x00, 0x00, 0x06, 0x00, 0x10, 0x37, 0x05, 0x01, 0x00, 0x00 };

    ngage_isi_isa_send(req, sizeof(req));
    assert(ngage_isi_ready());
    assert(fetch());
    assert(gotlen == 12);
    assert(got[0] == 0x01);                     /* media kept */
    assert(got[3] == 0x00);                     /* resource */
    assert(got[4] == 6 && got[5] == 0);         /* length: objects + tid + msg + 2 data bytes */
    assert(got[6] == 0x37);                     /* receiver = the request's sender object */
    assert(got[8] == 0x05);                     /* transaction id */
    assert(got[9] == 0x02);
    assert(got[10] == 0x00 && got[11] == 0x82);
    assert(!fetch());
}

/*
 * Regression "isa_reply_sender_object": the first ISA version set the reply's sender object and
 * then the shared N-Gage code cleared byte 7 again, so replies came from object 0.
 */
static void test_isa_reply_sender_object(void)
{
    static const uint8_t req[] = { 0x01, 0x00, 0x00, 0x00, 0x06, 0x00, 0x10, 0x37, 0x00, 0x01, 0x00, 0x00 };

    ngage_isi_isa_send(req, sizeof(req));
    assert(fetch());
    assert(got[7] == 0x10);
}

/* devices are swapped: the reply goes back to the request's sender device */
static void test_isa_devices_swapped(void)
{
    static const uint8_t req[] = { 0x01, 0x12, 0x34, 0x00, 0x06, 0x00, 0x10, 0x37, 0x00, 0x01, 0x00, 0x00 };

    ngage_isi_isa_send(req, sizeof(req));
    assert(fetch());
    assert(got[1] == 0x34 && got[2] == 0x12);
}

/*
 * Regression "rm10_two_tone_ends" (Nokia E70, folding the keyboard while a key tone began): 77 01 (play) and 77 07 (stop)
 * came before the first answer was taken; the phone got 77 09 (ended) twice, AudioServer.dll closed its stream twice and
 * the kernel restarted the phone.
 */
static void test_rm10_two_tone_ends(void)
{
    static const uint8_t play[] = { 0, 0, 0, 0x7d, 6, 0, 0, 0x24, 0, 0x01, 0, 0 };
    static const uint8_t stop[] = { 0, 0, 0, 0x7d, 6, 0, 0, 0x24, 0, 0x07, 0, 0 };
    static const uint8_t other[] = { 0, 0, 0, 0x7d, 6, 0, 0, 0x25, 0, 0x01, 0, 0 };

    load("reply 7D 01 09 00 00\nreply 7D 07 09 00 00 once\n");
    ngage_isi_isa_send(play, sizeof(play));
    ngage_isi_isa_send(other, sizeof(other));
    ngage_isi_isa_send(stop, sizeof(stop));
    assert(fetch() && got[6] == 0x25);          /* another object's answer stays */
    assert(fetch() && got[6] == 0x24 && got[9] == 0x09);
    assert(!fetch());
    ngage_isi_isa_send(play, sizeof(play));     /* the first one was taken: the stop has its own */
    assert(fetch());
    ngage_isi_isa_send(stop, sizeof(stop));
    assert(fetch() && !fetch());
}

/* the ISA pseudo channel stays ready after a delivery (the NOS can always hand frames up) */
static void test_isa_always_ready(void)
{
    static const uint8_t req[] = { 0x01, 0x00, 0x00, 0x00, 0x06, 0x00, 0x10, 0x37, 0x00, 0x01, 0x00, 0x00 };

    ngage_isi_isa_send(req, sizeof(req));
    ngage_isi_isa_send(req, sizeof(req));
    assert(fetch());
    assert(ngage_isi_ready());
    assert(fetch());
    assert(!ngage_isi_ready());
}

/* unanswered requests queue nothing and are logged UNANSWERED */
static void test_isa_unanswered(void)
{
    static const uint8_t req[] = { 0x01, 0x00, 0x00, 0x7f, 0x06, 0x00, 0x10, 0x37, 0x00, 0x42, 0x00, 0x00 };

    g_string_truncate(shim_log, 0);
    ngage_isi_isa_send(req, sizeof(req));
    assert(!ngage_isi_ready());
    assert(strstr(shim_log->str, "UNANSWERED"));
}

/* short frames (under 10 bytes) are logged, never answered */
static void test_isa_short_frame(void)
{
    static const uint8_t req[] = { 0x01, 0x00, 0x00 };

    ngage_isi_isa_send(req, sizeof(req));
    assert(!ngage_isi_ready());
}

/* the N-Gage path keeps its frame: first bytes 0, sender object 0 */
static void test_ngage_frame_unchanged(void)
{
    /* a NOSDRIVER channel: ctor, open (channel +0x38 = object), a receive, a send by DoControl 4 */
    uint32_t obj = 0x80001000, dlc = 0x80002000, desc = 0x80003000, rxdesc = 0x80004000;
    static const uint8_t req[] = { 0x00, 0x00, 0x00, 0x00, 0x06, 0x00, 0x10, 0x4f, 0x07, 0x01, 0x00, 0x00 };
    uint32_t w;

    w = obj; memcpy(shim_mem + (dlc + 0x38 - shim_mem_base), &w, 4);
    w = 0x00000000 | sizeof(req);              /* TBufC: length, data at +4 */
    memcpy(shim_mem + (desc - shim_mem_base), &w, 4);
    memcpy(shim_mem + (desc + 4 - shim_mem_base), req, sizeof(req));
    ngage_isi_ctor(obj, 3);
    ngage_isi_open(dlc, 3);
    ngage_isi_call(obj, 4, 0, rxdesc, 0);       /* DoRequest(0): a receive */
    ngage_isi_call(obj, 5, 4, desc, 0);         /* DoControl(4): the send */
    assert(fetch());
    assert(got[0] == 0 && got[1] == 0 && got[2] == 0);
    assert(got[6] == 0x4f);
    assert(got[7] == 0x00);
    assert(got[9] == 0x02);
}

/*
 * 6600: a subscription (resource 0, msg 0) from object 0x54 brings the indications for unit 84.
 * Regression "isa_ind_format": `ind` lines keep the N-Gage layout UNIT OBJ RES MSG; the first ISA
 * version read them as OBJ RES MSG and sent resource C0 message 01.
 */
static void test_isa_subscription_indications(void)
{
    static const uint8_t sub[] = { 0x01, 0x00, 0x00, 0x00, 0x09, 0x00, 0x10, 0x54, 0x00, 0x00,
                                   0x00, 0x01, 0x15, 0xc0 };
    bool ind = false, reply = false;

    ngage_isi_isa_send(sub, sizeof(sub));
    while (fetch()) {
        if (got[3] == 0x15 && got[9] == 0xc0) {
            ind = true;
            assert(got[6] == 0x54);             /* to the subscriber */
            assert(got[7] == 0x10);             /* from the ISA service object */
            assert(got[10] == 0x01 && got[11] == 0x03);
        } else if (got[3] == 0x00 && got[9] == 0x01) {
            reply = true;
        }
    }
    if (!(ind && reply)) {
        fprintf(stderr, "%s", shim_log->str);
    }
    assert(ind && reply);
}

/*
 * Regression "isi_reply_subtype": the 6600's Nokia.dsy (0B 11 {05 08}) and phonetsy (0B 11 {06 01})
 * share resource and message id; the N-Gage line for subtype 06 answered the DSY too, and its
 * parser (0x504159cc) took the wrong branch. "@XX" picks the reply by request byte 10.
 */
static void test_reply_subtype(void)
{
    static const uint8_t dsy[] = { 0x00, 0x00, 0x00, 0x0b, 0x06, 0x00, 0x00, 0x54, 0x09, 0x11, 0x05, 0x08 };
    static const uint8_t tsy[] = { 0x00, 0x00, 0x00, 0x0b, 0x06, 0x00, 0x00, 0x45, 0x03, 0x11, 0x06, 0x01 };
    static const uint8_t other[] = { 0x00, 0x00, 0x00, 0x0b, 0x06, 0x00, 0x00, 0x45, 0x03, 0x11, 0x07, 0x01 };

    ngage_isi_isa_send(dsy, sizeof(dsy));
    assert(fetch());
    assert(got[8] == 0x09);                     /* transaction id echoed */
    assert(got[10] == 0x05 && got[12] == 0x02);
    ngage_isi_isa_send(tsy, sizeof(tsy));
    assert(fetch());
    assert(got[10] == 0x06 && got[12] == 0x06);
    ngage_isi_isa_send(other, sizeof(other));   /* no subtype line: the generic one */
    assert(fetch());
    assert(got[10] == 0xee);
}

/*
 * Regression "locked_after_restart" (owner, 2026-11-18): on a restart the 6600's Phone.app called
 * RMobilePhone::GetALSLine synchronously (SIM 09 29 {35 00}); unanswered, the view server killed Phone
 * (ViewSrv 11) and the idle screen stayed unpainted. The phone's own table must answer it (and the
 * custom TSY's SIM list count 09 23 {25}) with the layouts in docs/research/6600-tsy-sim-replies.md.
 */
static void test_nhl10_als_line(void)
{
    static const uint8_t als[] = { 0x00, 0x00, 0x00, 0x09, 0x06, 0x00, 0x00, 0x45, 0x06, 0x29, 0x35, 0x00 };
    static const uint8_t cnt[] = { 0x00, 0x00, 0x00, 0x09, 0x05, 0x00, 0x00, 0x45, 0x07, 0x23, 0x25 };

    ngage_isi_load("src/qemu-ngage/isi-replies-nhl10.txt");
    ngage_isi_isa_send(als, sizeof(als));
    assert(fetch());
    assert(got[8] == 0x06 && got[9] == 0x2a);   /* the request's transaction id, response 2A */
    assert(got[10] == 0x35 && got[11] == 0xff); /* service 35, status FF: no ALS, no error */
    ngage_isi_isa_send(cnt, sizeof(cnt));
    assert(fetch());
    assert(got[8] == 0x07 && got[9] == 0x24);
    assert(got[10] == 0x25 && got[11] == 0x01 && got[12] == 0x00);    /* OK, count 0 */
}

/*
 * Regression isi_reply_len_capped_at_64: "len=70" gave 64 data bytes (the reply buffer size), so
 * the Nokia 9500's SIM 09 31 reply stayed short and PhoneTsy panicked USER 22.
 */
static void test_reply_len_above_64(void)
{
    uint8_t req[] = { 0, 0, 0, 0x09, 0x07, 0x00, 0x00, 0x4b, 0x04, 0x31, 0x3b, 0x00, 0x00 };
    uint8_t out[512];
    uint32_t n;

    load("reply 09 31 32 len=70 3B 01\n");
    ngage_isi_isa_send(req, sizeof(req));
    n = ngage_isi_isa_take(out, sizeof(out));
    assert(n == 10 + 70);
}

/*
 * reply_plus: "reply+" lines queue further frames after the request's reply, in table order, and never
 * answer a request on their own (a DevSound play start: E8 20 -> 21 started, then 2B ended).
 */
static void test_reply_plus(void)
{
    static const uint8_t play[] = { 0x00, 0x00, 0x00, 0xe8, 0x06, 0x00, 0x00, 0x55, 0x00, 0x20, 0x82, 0x02 };
    static const uint8_t lone[] = { 0x00, 0x00, 0x00, 0xe8, 0x06, 0x00, 0x00, 0x55, 0x00, 0x30, 0x00, 0x00 };

    load("reply E8 20 21\n"
         "reply+ E8 20 2B 00 00\n"
         "reply+ E8 30 31\n");
    ngage_isi_isa_send(play, sizeof(play));
    assert(fetch());
    assert(got[9] == 0x21 && got[6] == 0x55);
    assert(fetch());
    assert(got[9] == 0x2b && got[6] == 0x55 && gotlen == 12);
    assert(!fetch());
    ngage_isi_isa_send(lone, sizeof(lone));       /* a reply+ alone answers nothing */
    assert(!fetch());
}

/*
 * Regression rm51_agentv_sound_loop (Nokia 3230): the game Agent V never drew: each sound "ended" the moment it
 * started, so it started its music again and again. A block's end ("pcm") now comes after the block's length,
 * and a stop ("cancel") forgets the one still to come.
 */
static void test_rm51_agentv_sound_loop(void)
{
    static const uint8_t block[] = { 0, 0, 0, 0xe8, 0x0a, 0, 0, 0x55, 0, 0x73, 0x00, 0x02, 0x02, 0x00, 0, 0 };
    static const uint8_t last[] = { 0, 0, 0, 0xe8, 0x0a, 0, 0, 0x55, 0, 0x73, 0x00, 0x01, 0x10, 0xb4, 0, 0 };
    static const uint8_t stop[] = { 0, 0, 0, 0xe8, 0x06, 0, 0, 0x55, 0, 0x7a, 0x00, 0x00 };
    static const uint8_t stop_other[] = { 0, 0, 0, 0xe8, 0x06, 0, 0, 0x56, 0, 0x7a, 0x00, 0x00 };
    uint8_t out[64];

    load("reply E8 73 24 00 00\n"
         "reply+ E8 73 d1=01 2B 00 00 pcm\n"
         "reply+ E8 73 d1=02 26 01 00 pcm\n"
         "reply E8 7A 2B 00 00 cancel\n");
    shim_now_ns = 1000;
    assert(ngage_isi_next_due() == -1);
    ngage_isi_isa_send(block, sizeof(block));
    assert(fetch() && got[9] == 0x24);
    assert(!ngage_isi_ready() && !fetch() && !ngage_isi_isa_take(out, sizeof(out)));
    assert(ngage_isi_next_due() == 1000 + 64000000);    /* 0x200 words at 8000 a second */
    shim_now_ns = 1000 + 64000000;
    assert(ngage_isi_next_due() == -1 && ngage_isi_ready());
    assert(fetch() && got[9] == 0x26 && got[10] == 0x01);
    ngage_isi_isa_send(last, sizeof(last));
    assert(fetch() && got[9] == 0x24);
    assert(!fetch());
    ngage_isi_isa_send(stop_other, sizeof(stop_other)); /* another object's stop: ours is still to come */
    assert(fetch() && got[6] == 0x56);
    assert(ngage_isi_next_due() > 0);
    ngage_isi_isa_send(stop, sizeof(stop));             /* the stop is answered at once, the block's end is not sent */
    assert(fetch() && got[9] == 0x2b && got[6] == 0x55);
    shim_now_ns += 10 * NANOSECONDS_PER_SECOND;
    assert(ngage_isi_next_due() == -1 && !fetch());
    shim_now_ns = 0;
}

/*
 * Regression rm84_estart_waits_channel_open (Nokia N70, ISC): the channel open 00 01 {channel, 00} (media 01,
 * objects 0) is answered by the ISC peer as a control message: media 0, from the peer object, data {channel,
 * object}. "rq10" puts the request's byte 10 there, "media=" / "sobj=" override the mirrored bytes.
 */
static void test_isc_channel_open(void)
{
    static const uint8_t req[] = { 0x01, 0x00, 0x00, 0x00, 0x06, 0x00, 0x01, 0x00, 0x00, 0x01, 0x41, 0x21 };
    uint8_t out[512];
    uint32_t n;

    load("reply 00 01 02 rq10 rq10 media=00 sobj=01   # ISC\n");
    ngage_isi_isa_send(req, sizeof(req));
    n = ngage_isi_isa_take(out, sizeof(out));
    assert(n == 12);
    assert(out[0] == 0x00);                     /* media overridden */
    assert(out[7] == 0x01);                     /* sender = the peer object */
    assert(out[6] == 0x00);                     /* receiver = the request's sender object, as always */
    assert(out[9] == 0x02);
    assert(out[10] == 0x41 && out[11] == 0x41); /* {channel, object = channel} */
    assert(out[4] == 6);                        /* length counts the two rq10 bytes */
}

/* without media= / sobj= a reply still mirrors the request's media and its receiver object */
static void test_isc_defaults_mirror(void)
{
    static const uint8_t req[] = { 0x01, 0x00, 0x00, 0x00, 0x06, 0x00, 0x10, 0x37, 0x00, 0x05, 0x00, 0x00 };
    uint8_t out[512];

    load("reply 00 05 06 20 00 00 01 01\n");
    ngage_isi_isa_send(req, sizeof(req));
    assert(ngage_isi_isa_take(out, sizeof(out)) == 15);
    assert(out[0] == 0x01 && out[7] == 0x10 && out[6] == 0x37);
    assert(out[10] == 0x20 && out[12] == 0x00 && out[13] == 0x01 && out[14] == 0x01);
}

/* "robj=XX": a reply+ to a third party (another object than the requester), with its own media byte. Resource 7E:
   used by no table (the tables loaded by earlier tests stay loaded) */
static void test_reply_plus_robj(void)
{
    static const uint8_t req[] = { 0x00, 0x00, 0x00, 0x7e, 0x06, 0x00, 0x00, 0x54, 0x02, 0x01, 0x08, 0x00 };

    load("reply 7E 01 02 00 00\n"
         "reply+ 7E 01 01 09 09 media=00 robj=38\n");
    ngage_isi_isa_send(req, sizeof(req));
    assert(fetch());
    assert(got[9] == 0x02 && got[6] == 0x54);           /* the reply: to the requester */
    assert(fetch());
    assert(got[0] == 0x00 && got[3] == 0x7e && got[6] == 0x38 && got[9] == 0x01);
    assert(got[8] == 0x02 && got[10] == 0x09 && got[11] == 0x09);
    assert(!fetch());
}

/* "media=XX" on an indication: the frame's media byte; without it, the subscription's (01) */
static void test_ind_media(void)
{
    static const uint8_t sub[] = { 0x01, 0x00, 0x00, 0x00, 0x09, 0x00, 0x10, 0x54, 0x00, 0x00,
                                   0x00, 0x01, 0x15, 0xc0 };
    int seen = 0;

    load("ind 84 54 7E 01 09 00 media=00\n");
    ngage_isi_isa_send(sub, sizeof(sub));
    while (fetch()) {
        if (got[3] == 0x15) {
            assert(got[0] == 0x01);
            seen |= 1;
        } else if (got[3] == 0x7e) {
            assert(got[0] == 0x00 && got[6] == 0x54 && got[10] == 0x09);
            seen |= 2;
        }
    }
    assert(seen == 3);
}

/*
 * Regression rm84_time_query_every_boot (Nokia N70): custom.ldd (object 0x40) and NokiaDSY (0x18) send the RTC
 * time read 19 0A and nobody answered, so the clock stayed unset and Startup asked for the time and date at every
 * boot (docs/research/n70-rtc.md). "rtc" puts QEMU's RTC date and time in the reply: YYYY BE, MM, DD, hh, mm, ss.
 */
static void test_rtc_time_read(void)
{
    static const uint8_t req[] = { 0x00, 0x00, 0x00, 0x19, 0x06, 0x00, 0x00, 0x40, 0x50, 0x0a, 0x00, 0x00 };
    static const uint8_t want[] = { 0x01, 0x02, 0x01, 0x0c, 0x01, 0x00, 0x07, 0xd5, 0x06, 0x0f, 0x0f, 0x14, 0x00,
                                    0x00, 0x04, 0x04, 0x01, 0x00 };
    uint8_t out[512];

    load("reply 19 0A 0B 01 02 01 0C 01 00 rtc 00 04 04 01 00   # isi-replies-rm84.txt\n");
    shim_rtc_tm = (struct tm){ .tm_year = 105, .tm_mon = 5, .tm_mday = 15, .tm_hour = 15, .tm_min = 20 };
    ngage_isi_isa_send(req, sizeof(req));
    assert(ngage_isi_isa_take(out, sizeof(out)) == 10 + sizeof(want));
    assert(out[3] == 0x19 && out[6] == 0x40 && out[8] == 0x50 && out[9] == 0x0b);
    assert(out[4] == 4 + sizeof(want));                 /* length counts the 7 rtc bytes */
    assert(!memcmp(out + 10, want, sizeof(want)));      /* sb 01 first (custom.ldd reads it at [12]), sb 04 at [24] */

    /* the clock is read when the reply is queued, not when the table is loaded; a year past 255 is big-endian */
    shim_rtc_tm = (struct tm){ .tm_year = 199, .tm_mon = 11, .tm_mday = 31, .tm_hour = 23, .tm_min = 59,
                               .tm_sec = 59 };
    ngage_isi_isa_send(req, sizeof(req));
    assert(ngage_isi_isa_take(out, sizeof(out)) == 10 + sizeof(want));
    assert(out[16] == 0x08 && out[17] == 0x33 && out[18] == 12 && out[19] == 31);
    assert(out[20] == 23 && out[21] == 59 && out[22] == 59 && out[23] == 0x00 && out[24] == 0x04);
}

/*
 * Regression rm180_rtc_is_utc (N72, N90): the phones take sb 01 as universal time and add the home city's offset;
 * the first "rtc" sent QEMU's local fields (-rtc base=localtime), so with the host at UTC+2 and Abu Dhabi (UTC+4)
 * as home city a phone showed 27/11 at 22:48 on 26/11. Local fields (tm_gmtoff set) are turned into UTC, also
 * across a day, month and year boundary; UTC fields (gmtoff 0: base=utc or a fixed date) are sent as they are.
 */
static void test_rtc_sends_utc(void)
{
    static const uint8_t req[] = { 0x00, 0x00, 0x00, 0x19, 0x06, 0x00, 0x00, 0x18, 0x20, 0x0a, 0x00, 0x00 };
    uint8_t out[512];

    load("reply 19 0A 0B 01 02 01 0C 01 00 rtc 00 04 04 01 00\n");
    shim_rtc_tm = (struct tm){ .tm_year = 127, .tm_mon = 0, .tm_mday = 1, .tm_hour = 1, .tm_min = 30,
                               .tm_sec = 5, .tm_gmtoff = 2 * 3600 };       /* 2027-01-01 01:30:05 at UTC+2 */
    ngage_isi_isa_send(req, sizeof(req));
    assert(ngage_isi_isa_take(out, sizeof(out)) == 28);
    assert(out[16] == 0x07 && out[17] == 0xea && out[18] == 12 && out[19] == 31);   /* 2026-12-31 */
    assert(out[20] == 23 && out[21] == 30 && out[22] == 5);

    shim_rtc_tm = (struct tm){ .tm_year = 126, .tm_mon = 10, .tm_mday = 26, .tm_hour = 22, .tm_min = 0,
                               .tm_gmtoff = -5 * 3600 };                    /* 22:00 at UTC-5 */
    ngage_isi_isa_send(req, sizeof(req));
    assert(ngage_isi_isa_take(out, sizeof(out)) == 28);
    assert(out[18] == 11 && out[19] == 27 && out[20] == 3 && out[21] == 0);         /* 27/11 03:00 UTC */
}

/*
 * "dN=XX": a reply picked by request data byte N (the 9300/9500 product-profile read 1B 02 always has data[0] 00, the
 * item is at data[6], so "@XX" cannot tell items apart). Frames are the 9300's reads of item 0x19 (obj 0x66, one
 * item) and of {19, 1A, 1B} (obj 0x69); other items, other blocks and short frames keep the generic echo line.
 */
static void test_reply_data_byte_match(void)
{
    static const uint8_t item19[] = { 0x00, 0x00, 0x00, 0x1b, 0x0e, 0x00, 0x00, 0x66, 0x7d, 0x02,
                                      0x00, 0x01, 0x47, 0x08, 0x00, 0x01, 0x19, 0x00, 0x00, 0x00 };
    static const uint8_t item12[] = { 0x00, 0x00, 0x00, 0x1b, 0x0e, 0x00, 0x00, 0x4b, 0x02, 0x02,
                                      0x00, 0x01, 0x47, 0x08, 0x00, 0x01, 0x12, 0x05, 0x00, 0x00 };
    static const uint8_t block0c[] = { 0x00, 0x00, 0x00, 0x1b, 0x12, 0x00, 0x00, 0x69, 0x9b, 0x02,
                                       0x00, 0x01, 0x47, 0x0c, 0x00, 0x03, 0x19, 0x00, 0x1a, 0x00 };
    static const uint8_t shortreq[] = { 0x00, 0x00, 0x00, 0x1b, 0x06, 0x00, 0x00, 0x66, 0x01, 0x02, 0x00, 0x01 };

    ngage_isi_isa_send(item19, sizeof(item19));
    assert(fetch());
    assert(got[8] == 0x7d && got[9] == 0x03);
    assert(got[16] == 0x19 && got[17] == 0x01);     /* the dummy value */
    ngage_isi_isa_send(item12, sizeof(item12));     /* another item: the generic echo */
    assert(fetch());
    assert(got[10] == 0x00 && got[16] == 0x12 && got[17] == 0x05);
    ngage_isi_isa_send(block0c, sizeof(block0c));   /* the three-item block has its own line */
    assert(fetch());
    assert(got[13] == 0x0c && got[16] == 0x19 && got[17] == 0x01 && got[18] == 0x1a && got[19] == 0x00);
    ngage_isi_isa_send(shortreq, sizeof(shortreq)); /* too short for d6: echo, no overread */
    assert(fetch());
    assert(got[9] == 0x03 && got[11] == 0x01);
}

/*
 * Regression "ra2_startup_never_finishes" (owner, 2026-11-29): on the 9300's second boot Startup asked the
 * language again (product-profile item 0x19 read back as the echo's 00), the Desk then rebuilt its shortcuts
 * and Images said "Unable to find the specified object"; answered 01, Startup hung in state 4 on DosServer
 * fn 304 -> Custom.ldd request 3 -> modem 19 0A (network time), which the table never answered. The real
 * table (src/qemu-ngage/isi-replies-ra2.txt, run from the repository root) must answer both: item 0x19 = 01
 * and 19 0A -> 0B with data[0] 01, data[16] 01 (network time available) and an invalid month (frame byte 18
 * = 0), because a valid date sets the clock and that froze the kernel's tick queue.
 */
static void test_ra2_table_startup(void)
{
    static const uint8_t lang[] = { 0x00, 0x00, 0x00, 0x1b, 0x0e, 0x00, 0x00, 0x66, 0x7d, 0x02,
                                    0x00, 0x01, 0x47, 0x08, 0x00, 0x01, 0x19, 0x00, 0x00, 0x00 };
    static const uint8_t other[] = { 0x00, 0x00, 0x00, 0x1b, 0x0e, 0x00, 0x00, 0x4b, 0x02, 0x02,
                                     0x00, 0x01, 0x47, 0x08, 0x00, 0x01, 0x12, 0x00, 0x00, 0x00 };
    static const uint8_t nitz[] = { 0x00, 0x00, 0x00, 0x19, 0x06, 0x00, 0x00, 0x69, 0x98, 0x0a, 0x00, 0x00 };

    ngage_isi_load("src/qemu-ngage/isi-replies-ra2.txt");
    ngage_isi_isa_send(lang, sizeof(lang));
    assert(fetch());
    assert(got[3] == 0x1b && got[9] == 0x03 && got[16] == 0x19 && got[17] == 0x01);
    ngage_isi_isa_send(other, sizeof(other));       /* other items: still the echo */
    assert(fetch());
    assert(got[16] == 0x12 && got[17] == 0x00);
    ngage_isi_isa_send(nitz, sizeof(nitz));
    assert(fetch());
    assert(got[3] == 0x19 && got[8] == 0x98 && got[9] == 0x0b);
    assert(gotlen >= 27 && got[10] == 0x01 && got[26] == 0x01);
    assert(got[18] == 0x00);                        /* month 0: the clock is not set */
}

/*
 * The 6630's secure storage (ngage_secstore.h). rm1_drm_server_never_started: `41 08` was unanswered, so UNIPERTAR
 * (the DRM rights server) never registered and each DRM client lost 15 s looking for it. What it does at its first
 * start: list (none), create "DRM entry"; at the next one: list (one), read.
 */
static uint32_t sec_ask(uint8_t tid, uint8_t msg, const uint8_t *d, uint32_t n)
{
    uint8_t f[2100] = { 0, 0, 0, 0x41, n + 4, (n + 4) >> 8, 0, 0x6b, tid, msg };

    memcpy(f + 10, d, n);
    ngage_isi_isa_send(f, 10 + n);
    if (!fetch()) {
        return 0;
    }
    assert(got[3] == 0x41 && got[6] == 0x6b && got[8] == tid);
    assert((got[4] | got[5] << 8) == (int)gotlen - 6);
    return gotlen;
}

static const uint8_t sec_list_all[] = { 2, 0, 0, 0, 0, 1, 0xff, 0xff, 0xff, 0xff };
static const uint8_t sec_drm_entry[] = {
    2, 0,
    1, 0, 0, 0x10, 0xff, 0xff, 0, 6, 'D', 0, 'R', 0, 'M', 0, 0, 0,
    2, 0, 0, 0x10, 0, 0, 0, 7, 1, 2, 3, 4, 5, 6, 7, 0,
};

static void test_rm1_drm_server_never_started(void)
{
    static const uint8_t read1[] = { 2, 0, 0, 0, 0, 1 };

    load("secstore 41\n");
    assert(sec_ask(1, 0x08, sec_list_all, sizeof(sec_list_all)) == 20);
    assert(got[9] == 0x09 && got[10] == 0 && got[12] == 1 && got[13] == 1 && got[15] == 2 && got[19] == 0);
    assert(sec_ask(2, 0x04, sec_drm_entry, sizeof(sec_drm_entry)) == 16);
    assert(got[9] == 0x05 && got[10] == 0 && got[15] == 1);
    assert(sec_ask(3, 0x08, sec_list_all, sizeof(sec_list_all)) == 20 + 16 + 8);
    assert(got[12] == 1 && got[13] == 1 && got[19] == 1);
    assert(got[20] == 0 && got[27] == 1 && got[30] == 0 && got[31] == 6 && !memcmp(got + 36, "D\0R\0M", 6));
    assert(sec_ask(4, 0x06, read1, sizeof(read1)) == 48);
    assert(got[9] == 0x07 && got[10] == 0 && got[15] == 1 && !memcmp(got + 16, sec_drm_entry + 2, 32));
}

static void test_secstore_errors(void)
{
    static const uint8_t none[] = { 2, 0, 0, 0, 0, 99 }, othertype[] = { 1, 0, 0, 0, 0, 1 };
    static const uint8_t badsize[] = { 2, 0, 1, 0, 0xff, 0xff, 0, 0, 0, 0 };
    static const uint8_t badname[] = { 2, 0, 1, 0, 0, 8, 0, 0, 0, 9 };
    static const uint8_t ack[] = { 0, 0 };

    assert(sec_ask(5, 0x06, none, sizeof(none)) == 12 && got[9] == 0x07 && got[10] == 0x05);
    assert(sec_ask(5, 0x06, othertype, sizeof(othertype)) == 12 && got[10] == 0x05);
    assert(sec_ask(5, 0x06, none, 1) == 12 && got[10] == 0x05);
    assert(sec_ask(5, 0x04, badsize, sizeof(badsize)) == 12 && got[9] == 0x05 && got[10] == 0x03);
    assert(sec_ask(5, 0x04, badname, sizeof(badname)) == 12 && got[10] == 0x03);
    assert(sec_ask(5, 0x08, none, 0) == 12 && got[9] == 0x09 && got[10] == 0x03);
    assert(!sec_ask(5, 0x1a, ack, sizeof(ack)));                    /* nothing left to send */
    /* a wallet code request: the common "not supported", so the client fails instead of waiting */
    assert(sec_ask(6, 0x00, ack, sizeof(ack)) == 12 && got[9] == 0xf0 && got[10] == 0x01 && got[11] == 0x00);
}

static void test_secstore_update_delete(void)
{
    static const uint8_t upd[] = { 2, 0, 0, 0, 0, 1, 0, 0, 0, 1, 2, 0, 0, 12, 0, 0, 0, 4, 9, 9, 9, 9 };
    static const uint8_t read1[] = { 2, 0, 0, 0, 0, 1 }, del[] = { 2, 1, 0, 0, 0, 1, 0, 0, 0, 1 };

    assert(sec_ask(7, 0x0c, upd, sizeof(upd)) == 12 && got[9] == 0x0d && got[10] == 0);
    assert(sec_ask(7, 0x06, read1, sizeof(read1)) == 44);           /* the name stays, the body is new */
    assert(got[22] == 0 && got[24] == 'D' && got[32] == 2 && got[40] == 9);
    assert(sec_ask(7, 0x0a, del, sizeof(del)) == 12 && got[9] == 0x0b && got[10] == 0);
    assert(sec_ask(7, 0x0a, del, sizeof(del)) == 12 && got[10] == 0x05);
    assert(sec_ask(7, 0x06, read1, sizeof(read1)) == 12 && got[10] == 0x05);
}

/* more items than one answer holds: the next fragment follows the phone's acknowledgement 1A {0} */
static void test_secstore_fragments(void)
{
    static const uint8_t ok[] = { 0, 0 }, bad[] = { 1, 0 };
    unsigned items, frags, k;

    for (int i = 0; i < 90; i++) {
        assert(sec_ask(8, 0x04, sec_drm_entry, sizeof(sec_drm_entry)) == 16 && got[10] == 0);
    }
    assert(sec_ask(9, 0x08, sec_list_all, sizeof(sec_list_all)));
    frags = got[12];
    items = got[18] << 8 | got[19];
    assert(frags == 3 && gotlen <= 0x7f8);
    for (k = 2; k <= frags; k++) {
        assert(sec_ask(9, 0x1a, ok, 2) && got[9] == 0x09 && got[12] == frags && got[13] == k);
        items += got[18] << 8 | got[19];
    }
    assert(items == 90 && !sec_ask(9, 0x1a, ok, 2));
    assert(sec_ask(9, 0x08, sec_list_all, sizeof(sec_list_all)));
    assert(!sec_ask(9, 0x1a, bad, 2) && !sec_ask(9, 0x1a, ok, 2));  /* refused: the rest is dropped */
}

/* kept next to the flash: there at the next boot, gone with a new flash; a foreign file is not overwritten */
static void test_secstore_kept(void)
{
    char dir[] = "/tmp/ngage_secstoreXXXXXX";
    g_autofree char *p = NULL, *t = NULL;

    assert(mkdtemp(dir));
    p = g_build_filename(dir, "phone.flash.secstore", NULL);
    ngage_isi_secstore_open(p, true);
    assert(sec_ask(1, 0x08, sec_list_all, sizeof(sec_list_all)) == 20);
    assert(sec_ask(1, 0x04, sec_drm_entry, sizeof(sec_drm_entry)) == 16 && got[15] == 1);
    ngage_isi_secstore_open(p, true);
    assert(sec_ask(1, 0x08, sec_list_all, sizeof(sec_list_all)) == 44 && got[27] == 1);
    assert(sec_ask(1, 0x04, sec_drm_entry, sizeof(sec_drm_entry)) == 16 && got[15] == 2);
    ngage_isi_secstore_open(p, false);
    assert(sec_ask(1, 0x08, sec_list_all, sizeof(sec_list_all)) == 20);
    ngage_isi_secstore_open(p, true);
    assert(sec_ask(1, 0x08, sec_list_all, sizeof(sec_list_all)) == 20);
    /* a file cut short anywhere is refused, never read past its end */
    assert(sec_ask(1, 0x04, sec_drm_entry, sizeof(sec_drm_entry)) == 16);
    {
        g_autofree char *whole = NULL;
        gsize n;

        assert(g_file_get_contents(p, &whole, &n, NULL) && n == 16 + 12 + 32);
        for (gsize k = 0; k < n; k++) {
            assert(g_file_set_contents(p, whole, k, NULL));
            ngage_isi_secstore_open(p, true);
            assert(sec_ask(1, 0x08, sec_list_all, sizeof(sec_list_all)) == 20);
        }
    }
    assert(g_file_set_contents(p, "something else entirely", -1, NULL));
    ngage_isi_secstore_open(p, true);
    assert(sec_ask(1, 0x04, sec_drm_entry, sizeof(sec_drm_entry)) == 16 && got[10] == 0);
    assert(g_file_get_contents(p, &t, NULL, NULL) && !strcmp(t, "something else entirely"));
    unlink(p);
    rmdir(dir);
}

/*
 * Regression rm1_settings_kills_ctelserver (owner, 2026-12-24): opening Settings on the 6680 and 6630 sends SIM
 * 09 31 {3B}; the table still had the N-Gage's 23-byte reply, NOKIATSY reads Mid(16,60) of the frame and
 * CTelServer died. Both BB5 tables, each in a child process: loading appends, and the first match wins.
 */
static void test_rm1_settings_kills_ctelserver(void)
{
    static const char *const tables[] = { "src/qemu-ngage/isi-replies-rm1.txt", "src/qemu-ngage/isi-replies-rm84.txt" };
    static const uint8_t req[] = { 0x00, 0x00, 0x00, 0x09, 0x07, 0x00, 0x00, 0x56, 0x06, 0x31, 0x3b, 0x00, 0x00, 0x00,
                                   0x00, 0x03 };

    for (int i = 0; i < 2; i++) {
        int st;
        pid_t pid = fork();

        assert(pid >= 0);
        if (pid == 0) {
            ngage_isi_load(tables[i]);
            ngage_isi_isa_send(req, sizeof(req));
            while (fetch()) {
                if (got[3] == 0x09 && got[9] == 0x32) {
                    assert(got[8] == 0x06 && got[10] == 0x3b && got[11] == 0x01);
                    /* the ISI length (after byte 5) and the bytes delivered both cover Mid(16,60) */
                    assert(6 + (got[4] | got[5] << 8) >= 76 && gotlen >= 76);
                    _exit(0);
                }
            }
            _exit(1);
        }
        assert(waitpid(pid, &st, 0) == pid);
        assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
}

/*
 * Regression ra2_sound_server_dies (Nokia 9500 and 7710, 2026-12-24): with the DSP running, ASC1510.dll asks the modem
 * 1C 2D and waits 10 s for 1C 2E; unanswered, its open fails (-33) and DeviceManagementServer dies on a null object.
 */
static void test_ra2_sound_server_dies(void)
{
    static const char *const tables[] = { "src/qemu-ngage/isi-replies-ra2.txt", "src/qemu-ngage/isi-replies-rm12.txt" };
    static const uint8_t req[] = { 0x00, 0x00, 0x00, 0x1c, 0x0a, 0x00, 0x00, 0x65, 0x01, 0x2d, 0x00, 0x00, 0, 0, 0, 0 };

    for (int i = 0; i < 2; i++) {
        int st;
        pid_t pid = fork();

        assert(pid >= 0);
        if (pid == 0) {
            ngage_isi_load(tables[i]);
            ngage_isi_isa_send(req, sizeof(req));
            while (fetch()) {
                if (got[3] == 0x1c && got[9] == 0x2e) {
                    assert(got[8] == 0x01 && got[10] == 0x01 && got[11] == 0x01);
                    _exit(0);
                }
            }
            _exit(1);
        }
        assert(waitpid(pid, &st, 0) == pid);
        assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
}

int main(void)
{
    shim_log = g_string_new(NULL);
    test_rm1_settings_kills_ctelserver();   /* first: no table loaded yet */
    test_ra2_sound_server_dies();
    load("reply 00 01 02 00 82   # comment\n"
         "reply 00 00 01 00 00 00\n"
         "ind 84 54 15 C0 01 03\n"
         "reply 0B 11 12 @05 05 01 02 08 08 00 00 00\n"
         "reply 0B 11 12 EE\n"
         "reply 0B 11 12 @06 06 01 06 08 00 00\n"
         "reply 1B 02 03 echo\n"
         "reply 1B 02 03 d2=47 d3=08 d6=19 00 01 47 08 00 01 19 01 00 00\n"
         "reply 1B 02 03 d2=47 d3=0C d6=19 00 01 47 0C 00 03 19 01 1A 00 1B 00\n");
    test_isa_crc_reply();
    test_isa_reply_sender_object();
    test_isa_devices_swapped();
    test_isa_always_ready();
    test_rm10_two_tone_ends();
    test_isa_unanswered();
    test_isa_short_frame();
    test_isa_subscription_indications();
    test_reply_subtype();
    test_ngage_frame_unchanged();
    test_nhl10_als_line();
    test_reply_len_above_64();
    test_reply_plus();
    test_rm51_agentv_sound_loop();
    test_isc_channel_open();
    test_isc_defaults_mirror();
    test_reply_plus_robj();
    test_ind_media();
    test_rtc_time_read();
    test_rtc_sends_utc();
    test_reply_data_byte_match();
    test_rm1_drm_server_never_started();
    test_secstore_errors();
    test_secstore_update_delete();
    test_secstore_fragments();
    test_secstore_kept();
    test_ra2_table_startup();         /* last: it appends the real 9300 table */
    printf("ngage_isi_test: all passed\n");
    return 0;
}

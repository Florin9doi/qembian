/*
 * Host unit test of src/qemu-ngage/hw/arm/nokia6708_mux.c (the Nokia 6708 modem peer's 07.10 advanced-option
 * frames and AT answers).
 *   cc -std=gnu11 -Wall -Itests/ngage_shim $(pkg-config --cflags glib-2.0) -o build/n6708_modem_test \
 *      tests/n6708_modem_test.c src/qemu-ngage/hw/arm/nokia6708_mux.c $(pkg-config --libs glib-2.0) \
 *      && build/n6708_modem_test
 */
#include "qemu/osdep.h"
#include <assert.h>
#include "../src/qemu-ngage/hw/arm/nokia6708_mux.h"

/* The phone's own first frame (Ecmux.dll's precomposed probe 7e 07 ef "AT\r" 05 7e): the FCS covers address and
 * control only, no length byte in the advanced option */
static void fcs_matches_the_phones_probe(void)
{
    const uint8_t h[] = { 0x07, 0xef };

    assert(n6708_mux_fcs(h, 2) == 0x05);
}

static void frame_as_the_phone_builds_it(void)
{
    GByteArray *out = g_byte_array_new();
    const uint8_t want[] = { 0x7e, 0x07, 0xef, 'A', 'T', '\r', 0x05, 0x7e };
    size_t n = n6708_mux_frame(out, 1, true, 0xef, (const uint8_t *)"AT\r", 3);

    assert(n == sizeof(want) && out->len == sizeof(want));
    assert(memcmp(out->data, want, sizeof(want)) == 0);
    g_byte_array_free(out, true);
}

/* A flag or escape byte inside a frame goes out as 7d, byte ^ 0x20 (the FCS too) */
static void flag_and_escape_bytes_are_escaped(void)
{
    GByteArray *out = g_byte_array_new();
    const uint8_t data[] = { 0x7e, 0x7d, 0x41 };

    n6708_mux_frame(out, 1, false, 0xef, data, 3);
    assert(out->data[0] == 0x7e && out->data[out->len - 1] == 0x7e);
    for (guint i = 1; i < out->len - 1; i++) {
        assert(out->data[i] != 0x7e);
    }
    assert(out->data[3] == 0x7d && out->data[4] == 0x5e);
    assert(out->data[5] == 0x7d && out->data[6] == 0x5d);
    assert(out->data[7] == 0x41);
    g_byte_array_free(out, true);
}

/* The modem's UA for the phone's SABM on DLCI 0 and its data frames on DLCI 1 carry the FCS the phone checks */
static void ua_and_responder_data_fcs(void)
{
    const uint8_t ua0[] = { 0x03, 0x73 }, uih1[] = { 0x05, 0xef }, uih0[] = { 0x01, 0xef };

    assert(n6708_mux_fcs(ua0, 2) == 0x85);      /* 7e 03 73 85 7e: answered by the phone's SABM on DLCI 1 */
    assert(n6708_mux_fcs(uih1, 2) == 0xdf);     /* 7e 05 ef ... df 7e: the phone sent AT next */
    assert(n6708_mux_fcs(uih0, 2) == 0xaa);     /* the modem's MSC on DLCI 0, answered by the phone */
}

static void at_answers(void)
{
    const char *final;

    assert(strcmp(n6708_at_lookup("AT+CPIN?", &final), "+CPIN: READY") == 0 && strcmp(final, "OK") == 0);
    assert(strcmp(n6708_at_lookup("at+cgmm", &final), "6708") == 0);
    /* no entry: no lines, OK */
    assert(strcmp(n6708_at_lookup("AT%CPRI=1", &final), "") == 0 && strcmp(final, "OK") == 0);
    /* the longest prefix wins: AT+CMUX=... is not taken for AT+C... */
    assert(strcmp(n6708_at_lookup("AT+CMUX=1,0,5,512", &final), "") == 0 && strcmp(final, "OK") == 0);
}

static unsigned feed(char *line, unsigned *n, const char *bytes, char lines[][64])
{
    unsigned k = 0;

    for (const char *b = bytes; *b; b++) {
        if (n6708_at_feed(line, n, 64, *b)) {
            strcpy(lines[k++], line);
        }
    }
    return k;
}

/* Regression bare_cr_unanswered: QG2.TSY sends a bare CR after "AT$GLED=1,1,3000;+COPS=0" and waits 5 s for a
 * result; the peer dropped empty lines, so the request timed out (stall 9; once Etel Fault 11). A CR alone is a
 * command line ("", answered OK); a LF after a CR is not. */
static void bare_cr_is_a_command_line(void)
{
    char line[64], lines[4][64];
    unsigned n = 0;
    const char *final;

    assert(feed(line, &n, "\r", lines) == 1 && strcmp(lines[0], "") == 0);
    assert(strcmp(n6708_at_lookup(lines[0], &final), "") == 0 && strcmp(final, "OK") == 0);
    assert(feed(line, &n, "AT+CGMI\r\n", lines) == 1 && strcmp(lines[0], "AT+CGMI") == 0);
    assert(feed(line, &n, "AT\nAT+CSQ\r", lines) == 2 && strcmp(lines[1], "AT+CSQ") == 0);
    /* an over-long line is cut, not overrun */
    assert(feed(line, &n, "AT+0123456789012345678901234567890123456789012345678901234567890123456789\r", lines) == 1
           && strlen(lines[0]) == 63);
}

/* Regression cops_chain_unanswered: QG2.TSY asks the operator in all three formats in one line and then waits for
 * the +COPS lines; the peer answered the whole line from one table entry (OK alone). Each part is answered in turn,
 * +COPS? in the format the last +COPS=3,<f> chose. */
static void chained_commands_answered_part_by_part(void)
{
    N6708AtState st = { 0 };
    const char *final;
    g_autofree char *cops = n6708_at_reply(&st, "AT+COPS=3,2;+COPS?;+COPS=3,1;+COPS?;+COPS=3,0;+COPS?", &final);
    g_autofree char *one = n6708_at_reply(&st, "AT+CGMI", &final);
    g_autofree char *init = n6708_at_reply(&st, "ATE0Q0V1;%CPI=2;+CMEE=1", &final);
    g_autofree char *quoted = n6708_at_reply(&st, "AT+CPIN?;+CLCK=\"SC\",2", &final);
    g_autofree char *bad = n6708_at_reply(&st, "AT+COPS=3,7;+CGMI", &final);
    const char *bad_final = final;
    g_autofree char *bare = n6708_at_reply(&st, "", &final);

    assert(strcmp(cops, "+COPS: 0,2,\"00101\"|+COPS: 0,1,\"qembian\"|+COPS: 0,0,\"qembian\"") == 0);
    assert(strcmp(one, "BenQ") == 0);
    assert(strcmp(init, "") == 0);
    assert(strcmp(quoted, "+CPIN: READY|+CLCK: 0") == 0);
    /* the first failing part ends the line: its result is the final one, the rest is not run */
    assert(strcmp(bad, "") == 0 && strcmp(bad_final, "ERROR") == 0);
    assert(strcmp(bare, "") == 0 && strcmp(final, "OK") == 0);
    assert(st.cops_format == 0);
}

/* The answers QG2.TSY's start-up parses after the network selection (it got a bare OK before): registration in the
 * form +CREG=/+CGREG= chose, phonebook storage and entries, SIM files through +CRSM, every +CLCK query */
static void start_up_answers_follow_the_settings(void)
{
    N6708AtState st = { 0 };
    const char *final;
    g_autofree char *creg0 = n6708_at_reply(&st, "AT+CREG?", &final);
    g_autofree char *init = n6708_at_reply(&st, "AT+CRC=1;+CREG=2;+CUSD=1;+CGREG=1;%CGAATT=0,1;%BAND=1,15", &final);
    g_autofree char *creg = n6708_at_reply(&st, "AT+CREG?", &final);
    g_autofree char *cgreg = n6708_at_reply(&st, "AT+CGREG?", &final);
    g_autofree char *sm = n6708_at_reply(&st, "AT+CPBS?", &final);
    g_autofree char *sel = n6708_at_reply(&st, "AT+CPBS=\"EN\"", &final);
    g_autofree char *en = n6708_at_reply(&st, "AT+CPBS?", &final);
    g_autofree char *all = n6708_at_reply(&st, "AT+CPBR=1,2", &final);
    g_autofree char *none = n6708_at_reply(&st, "AT+CPBR=1,0", &final);
    g_autofree char *one = n6708_at_reply(&st, "AT+CPBR=2", &final);
    g_autofree char *spn = n6708_at_reply(&st, "AT+CRSM=176,28486,0,0,17", &final);
    g_autofree char *cphs = n6708_at_reply(&st, "AT+CRSM=192,28436", &final);
    g_autofree char *pn = n6708_at_reply(&st, "AT+CLCK=\"PN\",2", &final);
    g_autofree char *set = n6708_at_reply(&st, "AT+CLCK=\"SC\",0,\"1234\"", &final);
    g_autofree char *aoc = n6708_at_reply(&st, "AT+CACM?;+CAMM?;+CPUC?;+CAOC", &final);
    g_autofree char *aoc2 = n6708_at_reply(&st, "AT+CAOC=2", &final);

    assert(strcmp(creg0, "+CREG: 0,1") == 0 && strcmp(init, "") == 0);
    assert(strcmp(creg, "+CREG: 2,1,\"0001\",\"0001\"") == 0);
    assert(strcmp(cgreg, "+CGREG: 1,0") == 0);
    assert(strcmp(sm, "+CPBS: \"SM\",0,100") == 0 && strcmp(sel, "") == 0);
    assert(strcmp(en, "+CPBS: \"EN\",2,2") == 0);
    assert(strcmp(all, "+CPBR: 1,\"112\",129,\"\"|+CPBR: 2,\"911\",129,\"\"") == 0);
    assert(strcmp(none, "") == 0 && strcmp(one, "+CPBR: 2,\"911\",129,\"\"") == 0);
    /* EF_SPN: 17 bytes, display condition 00, "qembian", FF padding */
    assert(strcmp(spn, "+CRSM: 144,0,\"0071656D6269616EFFFFFFFFFFFFFFFFFF\"") == 0);
    assert(strlen(spn) - strlen("+CRSM: 144,0,\"\"") == 34);
    assert(strcmp(cphs, "+CRSM: 148,4") == 0);
    assert(strcmp(pn, "+CLCK: 0") == 0 && strcmp(set, "") == 0);
    assert(strcmp(aoc, "+CACM: \"000000\"|+CAMM: \"000000\"|+CPUC: \"\",\"\"|+CAOC: \"000000\"") == 0);
    assert(strcmp(aoc2, "") == 0 && strcmp(final, "OK") == 0);
}

int main(void)
{
    fcs_matches_the_phones_probe();
    frame_as_the_phone_builds_it();
    flag_and_escape_bytes_are_escaped();
    ua_and_responder_data_fcs();
    at_answers();
    bare_cr_is_a_command_line();
    chained_commands_answered_part_by_part();
    start_up_answers_follow_the_settings();
    printf("n6708_modem_test: OK\n");
    return 0;
}

/* Nokia 6708 modem peer: the 07.10 advanced-option frame and the AT table (nokia6708_mux.c) */
#ifndef NOKIA6708_MUX_H
#define NOKIA6708_MUX_H

/* The 07.10 FCS over n bytes (address and control in the advanced option) */
uint8_t n6708_mux_fcs(const uint8_t *p, unsigned n);
/* Append one advanced-option frame (flags, escapes, FCS) to out; returns its length */
size_t n6708_mux_frame(GByteArray *out, unsigned dlci, bool cr, uint8_t ctl, const uint8_t *data, unsigned n);
/* The answer to an AT command: response lines ('|' separated, "" = none); *final = OK or the table's result */
const char *n6708_at_lookup(const char *cmd, const char **final);
/* The modem's settings that change answers */
typedef struct N6708AtState {
    int cops_format;            /* +COPS=3,<format>: 0 long, 1 short, 2 numeric operator name in +COPS? */
    int creg_n, cgreg_n;        /* +CREG=<n>, +CGREG=<n>: the form of +CREG? / +CGREG? */
    char cpbs[4];               /* +CPBS="<storage>" ("" = SM) */
} N6708AtState;
/* The answer to a command line, chained commands too (AT+A;+B: each part answered in turn, the first final result
 * other than OK ends it): the response lines ('|' separated, g_free them), *final = OK or the failing result */
char *n6708_at_reply(N6708AtState *st, const char *cmd, const char **final);
/* Feed one byte of an AT channel into line[cap] (*n chars so far). Returns true when a command line is complete
 * (line NUL-terminated, *n back to 0): at a CR, even with nothing before it (QG2.TSY's bare CR wants an answer);
 * a LF ends a line too, but a LF alone (after a CR) is no command. */
bool n6708_at_feed(char *line, unsigned *n, size_t cap, char c);

#endif

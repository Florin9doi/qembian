/* c55x_rowid: reads hex byte strings (one per line) on stdin, prints "ROW LEN" per line (my table's row index and
 * decoded length, -1 0 if unknown). "-u" takes fused words
 * (88h-8Fh) and prints "WORD HALF1 HALF2", the two instructions the core rebuilds, or "WORD - -": fused_check.py. */
#include <stdio.h>
#include <string.h>
#include "c55x.h"
#include "c55x_fused.h"

static int hex(const char *p, uint8_t *b)
{
    int n = 0;
    for (unsigned v; n < 12 && sscanf(p, "%2x", &v) == 1; p += 2) {
        b[n++] = v;
    }
    return n;
}

/* "WORD" lines on stdin -> "WORD HALF1 HALF2", or "WORD - -" */
static int take_apart(void)
{
    char w[32];
    while (scanf("%31s", w) == 1) {
        uint8_t fb[12] = { 0 }, h[2][12];
        int l[2] = { 0, 0 }, n = hex(w, fb);
        printf("%s", w);
        if (c55x_unfuse(fb, n, h[0], &l[0], h[1], &l[1]) != n) {
            l[0] = l[1] = 0;
        }
        for (int k = 0; k < 2; k++) {
            printf(l[k] ? " " : " -");
            for (int i = 0; i < l[k]; i++) {
                printf("%02x", h[k][i]);
            }
        }
        printf("\n");
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "-u")) {
        return take_apart();
    }
    char line[256];
    while (fgets(line, sizeof(line), stdin)) {
        uint8_t b[16] = { 0 };
        int n = 0;
        for (char *p = line; p[0] && p[1] && n < 16; p += 2) {
            unsigned v;
            if (sscanf(p, "%2x", &v) != 1) {
                break;
            }
            b[n++] = v;
        }
        C55xInsn in;
        int l = c55x_decode(b, n, &in);
        printf("%d %d\n", l > 0 ? in.idx : -1, l > 0 ? l : 0);
    }
    return 0;
}

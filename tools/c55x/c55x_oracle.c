/*
 * c55x_oracle: compares the decoder with a dis55 listing (TI's disassembler output, kept outside the repo).
 * For every instruction line of a TEXT section ("ADDR: HEX[_HEX] TEXT"; '_' separates the halves of a pair) it
 * checks the decoded length of each half and of fused pairs (88h-8Fh). With -u it prints, for each fused line,
 * "HEX\tTEXT\tHALF1HEX HALF2HEX" so a script can assemble TEXT's halves and compare.
 * Usage: c55x_oracle LISTING.dis [-u] [-v]
 */
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include "c55x.h"
#include "c55x_fused.h"
#include "c55x_ops.h"

static int hexbytes(const char *h, uint8_t *b)
{
    int n = 0;
    while (isxdigit((unsigned char)h[0]) && isxdigit((unsigned char)h[1]) && n < 16) {
        unsigned v;
        sscanf(h, "%2x", &v);
        b[n++] = v;
        h += 2;
    }
    return n;
}

int main(int argc, char **argv)
{
    FILE *f = argc > 1 ? fopen(argv[1], "r") : NULL;
    int unfuse = 0, verbose = 0, names = 0;
    long name_bad = 0;
    for (int i = 2; i < argc; i++) {
        unfuse |= !strcmp(argv[i], "-u");
        verbose |= !strcmp(argv[i], "-v");
        names |= !strcmp(argv[i], "-n");
    }
    if (!f) {
        fprintf(stderr, "usage: c55x_oracle LISTING.dis [-u] [-v]\n");
        return 2;
    }
    char line[512];
    int text = 0;
    long lines = 0, ok = 0, bad = 0, unknown = 0, fused = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "TEXT section", 12) || !strncmp(line, "DATA section", 12)) {
            text = line[0] == 'T';
            continue;
        }
        unsigned addr;
        char hex[64], rest[400];
        if (!text || sscanf(line, "%x: %63s %399[^\n]", &addr, hex, rest) != 3 || !isxdigit((unsigned char)hex[0])) {
            continue;
        }
        if (rest[0] == '.' || strchr(hex, ':')) {
            continue;                                   /* .word/.byte data inside code */
        }
        char *us = strchr(hex, '_');
        uint8_t b1[16], b2[16];
        int n2 = 0;
        if (us) {
            *us = 0;
            n2 = hexbytes(us + 1, b2);
        }
        int n1 = hexbytes(hex, b1);
        lines++;
        C55xInsn in;
        int l1 = c55x_decode(b1, n1, &in), l2 = n2 ? c55x_decode(b2, n2, &in) : 0;
        int good = l1 == n1 && (!n2 || l2 == n2);
        if (!l1 || (n2 && !l2)) {
            unknown++;
        }
        if (b1[0] >= 0x88 && b1[0] <= 0x8F && n1 >= 4) {
            fused++;
            if (unfuse && l1 == n1) {
                uint8_t h1[12], h2[12];
                int a, c;
                c55x_unfuse(b1, n1, h1, &a, h2, &c);
                printf("%s\t%s\t", hex, rest);
                for (int i = 0; i < a; i++) printf("%02x", h1[i]);
                printf(" ");
                for (int i = 0; i < c; i++) printf("%02x", h2[i]);
                printf("\n");
            }
        }
        if (names && l1 == n1 && in.id != OP_FUSED) {
            /* the first mnemonic word, and whether RETA / XAR appear, of dis55's first half and of my row */
            C55xInsn i1;
            c55x_decode(b1, n1, &i1);
            char theirs[32] = "", mine[32] = "";
            sscanf(rest, "%31[A-Za-z0-9[]]", theirs);
            sscanf(i1.mnem, "%31[A-Za-z0-9[]]", mine);
            char *bar = strstr(rest, "||");
            if (bar) {
                *bar = 0;
            }
            int t_reta = strstr(rest, "RETA") != NULL, m_reta = strstr(i1.mnem, "RETA") != NULL;
            int t_xa = strstr(rest, "XAR") || strstr(rest, "XSP") || strstr(rest, "XCDP") || strstr(rest, "XDP");
            int m_xa = strstr(i1.mnem, "XA") != NULL || strstr(i1.mnem, "xsrc") || strstr(i1.mnem, "xdst");
            if (strcmp(theirs, mine) || t_reta != m_reta || (t_xa && !m_xa)) {
                printf("NAME %06x %s: dis55 \"%s\" mine \"%s\"\n", addr, hex, rest, i1.mnem);
                name_bad++;
            }
        }
        if (good) {
            ok++;
        } else {
            bad++;
            if (verbose) {
                fprintf(stderr, "%06x: %s%s%s  mine %d/%d  %s\n", addr, hex, n2 ? "_" : "", n2 ? us + 1 : "", l1, l2,
                        rest);
            }
        }
    }
    fprintf(stderr, "oracle: %ld instruction lines, %ld agree, %ld differ (%ld not decoded), %ld fused\n", lines, ok,
            bad, unknown, fused);
    if (names) {
        fprintf(stderr, "oracle: %ld first halves whose mnemonic or RETA/XAR operand differs\n", name_bad);
    }
    return bad != 0;
}

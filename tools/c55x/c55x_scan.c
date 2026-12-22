/*
 * c55x_scan: decode the code sections of a TI COFF (C55x .out) DSP image with the c55x core's decoder and
 * report (1) what the decoder knows / what the interpreter implements, weighted by how often the code uses it,
 * and (2) which PC base makes the PC-relative branches land on instruction starts.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Read-only: it only reads the image. Usage: c55x_scan IMAGE.out [-v]
 * COFF layout used: TI COFF2 file header (22 bytes, magic 0x00C2), 48-byte section headers, 18-byte symbols
 * [inferred from the 770's avs_kernel.out: the headers parse and the section names are sensible].
 */
#include "../../src/c55x/c55x.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static uint8_t *img;
static long img_n;

static uint32_t rd32(long o) { return img[o] | (img[o + 1] << 8) | (img[o + 2] << 16) | ((uint32_t)img[o + 3] << 24); }
static uint16_t rd16(long o) { return (uint16_t)(img[o] | (img[o + 1] << 8)); }

typedef struct { char name[64]; uint32_t addr, size, raw; int idx; } Sec;
static Sec secs[256];
static int nsecs;

/* program image: byte address -> byte, and instruction-start marks */
#define PMAX 0x1000000
static uint8_t *pmem, *pvalid, *pstart;

static long counts[1024], unknown_stops, insns, pairs;

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s IMAGE.out [-v]\n", argv[0]);
        return 2;
    }
    int verbose = argc > 2 && !strcmp(argv[2], "-v");
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        perror(argv[1]);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    img_n = ftell(f);
    fseek(f, 0, SEEK_SET);
    img = malloc(img_n);
    if (fread(img, 1, img_n, f) != (size_t)img_n) {
        return 1;
    }
    fclose(f);
    if (rd16(0) != 0x00C2) {
        fprintf(stderr, "not a TI COFF2 file\n");
        return 1;
    }
    int ns = rd16(2);
    uint32_t symptr = rd32(8), nsym = rd32(12);
    int opthdr = rd16(16);
    long strtab = symptr + (long)nsym * 18;
    pmem = calloc(PMAX, 1);
    pvalid = calloc(PMAX, 1);
    pstart = calloc(PMAX, 1);

    long off = 22 + opthdr;
    for (int i = 0; i < ns; i++, off += 48) {
        Sec s = { 0 };
        if (rd32(off) == 0) {
            snprintf(s.name, sizeof(s.name), "%s", (char *)img + strtab + rd32(off + 4));
        } else {
            memcpy(s.name, img + off, 8);
        }
        s.addr = rd32(off + 8);
        s.size = rd32(off + 16);
        s.raw = rd32(off + 20);
        uint32_t flags = rd32(off + 40);
        s.idx = i + 1;
        if (!(flags & 0x20) || !s.raw || !s.size) {
            continue;                                   /* STYP_TEXT with contents only */
        }
        for (uint32_t k = 0; k < s.size && s.addr + k < PMAX && s.raw + k < (uint32_t)img_n; k++) {
            pmem[s.addr + k] = img[s.raw + k];
            pvalid[s.addr + k] = 1;
        }
        secs[nsecs++] = s;
    }

    /* resync points: every symbol in a code section, plus each section start */
    static uint32_t starts[200000];
    int nstarts = 0;
    for (int i = 0; i < nsecs; i++) {
        starts[nstarts++] = secs[i].addr;
    }
    for (uint32_t i = 0; i < nsym; i++) {
        long o = symptr + (long)i * 18;
        int16_t sec = (int16_t)rd16(o + 12);
        uint32_t v = rd32(o + 8);
        int naux = img[o + 17];
        for (int k = 0; k < nsecs; k++) {
            if (secs[k].idx == sec && v >= secs[k].addr && v < secs[k].addr + secs[k].size) {
                starts[nstarts++] = v;
            }
        }
        i += naux;
    }

    if (argc > 3 && !strcmp(argv[2], "-d")) {        /* disassemble: -d ADDR [COUNT] */
        uint32_t pc = strtoul(argv[3], NULL, 16);
        int cnt = argc > 4 ? atoi(argv[4]) : 40;
        for (int k = 0; k < cnt; k++) {
            uint8_t b[8];
            for (int j = 0; j < 8; j++) {
                b[j] = pmem[(pc + j) & 0xFFFFFF];
            }
            C55xInsn in;
            char line[200];
            int l = c55x_decode(b, 8, &in);
            if (!l) {
                printf("%06x: %02x %02x %02x ???\n", pc, b[0], b[1], b[2]);
                pc++;
                continue;
            }
            c55x_disas(&in, pc, line, sizeof(line));
            printf("%s%s\n", line, (in.has_e && (b[0] & 1)) ? "   [||]" : "");
            pc += l;
        }
        return 0;
    }
    int nrows = c55x_table_size();
    for (int si = 0; si < nstarts; si++) {
        uint32_t pc = starts[si];
        while (pc < PMAX && pvalid[pc] && !pstart[pc]) {
            uint8_t b[8];
            int avail = 0;
            while (avail < 8 && pc + avail < PMAX && pvalid[pc + avail]) {
                b[avail] = pmem[pc + avail];
                avail++;
            }
            C55xInsn in;
            int l = c55x_decode(b, avail, &in);
            if (!l) {
                unknown_stops++;
                if (verbose) {
                    fprintf(stderr, "unknown at %06x: %02x %02x %02x\n", pc, b[0], b[1], b[2]);
                }
                break;
            }
            pstart[pc] = 1;
            counts[in.idx]++;
            insns++;
            if (in.has_e && (b[0] & 1)) {
                pairs++;
            }
            pc += l;
        }
    }

    /* branch-base hypotheses: target = next + off  vs  target = pc + off */
    long hits_next = 0, hits_pc = 0, total = 0, p24_hits = 0, p24_total = 0;
    for (uint32_t pc = 0; pc < PMAX; pc++) {
        if (!pstart[pc]) {
            continue;
        }
        uint8_t b[8];
        int avail = 0;
        while (avail < 8 && pc + avail < PMAX && pvalid[pc + avail]) {
            b[avail] = pmem[pc + avail];
            avail++;
        }
        C55xInsn in;
        int l = c55x_decode(b, avail, &in);
        const char *m = in.mnem;
        int32_t rel;
        int has = 0;
        if (!strcmp(m, "B L16") || !strcmp(m, "CALL L16")) {
            rel = (int16_t)((b[1] << 8) | b[2]), has = 1;
        } else if (!strcmp(m, "BCC L16, cond") || !strcmp(m, "CALLCC L16, cond")) {
            rel = (int16_t)((b[2] << 8) | b[3]), has = 1;
        } else if (!strcmp(m, "BCC L8, cond")) {
            rel = (int8_t)b[2], has = 1;
        } else if (!strcmp(m, "B L7")) {
            rel = ((int32_t)(b[1] & 0x7f) ^ 0x40) - 0x40, has = 1;
        }
        if (has) {
            total++;
            uint32_t tn = pc + l + rel, tp = pc + rel;
            hits_next += tn < PMAX && pstart[tn];
            hits_pc += tp < PMAX && pstart[tp];
        }
        if (!strcmp(m, "CALL P24") || !strcmp(m, "B P24")) {
            uint32_t t = ((uint32_t)b[1] << 16) | (b[2] << 8) | b[3];
            p24_total++;
            p24_hits += t < PMAX && pstart[t];
        }
    }

    long code = 0, decoded = 0;
    for (int i = 0; i < nsecs; i++) {
        code += secs[i].size;
    }
    for (uint32_t pc = 0; pc < PMAX; pc++) {
        if (pstart[pc]) {
            C55xInsn in;
            uint8_t b[8];
            int avail = 0;
            while (avail < 8 && pc + avail < PMAX && pvalid[pc + avail]) {
                b[avail] = pmem[pc + avail];
                avail++;
            }
            decoded += c55x_decode(b, avail, &in);
        }
    }
    long impl = 0;
    for (int i = 0; i < nrows; i++) {
        if (c55x_table_id(i)) {
            impl += counts[i];
        }
    }
    int rows_used = 0, rows_used_impl = 0;
    for (int i = 0; i < nrows; i++) {
        if (counts[i]) {
            rows_used++;
            rows_used_impl += c55x_table_id(i) != 0;
        }
    }
    printf("image: %s\n", argv[1]);
    printf("code sections: %d, %ld bytes; decoded by linear sweep from %d symbols: %ld bytes (%.1f%%)\n",
           nsecs, code, nstarts, decoded, 100.0 * decoded / code);
    printf("instructions: %ld, unknown-opcode stops: %ld, E-bit (parallel second halves): %ld\n",
           insns, unknown_stops, pairs);
    printf("table rows: %d, implemented %d; rows used by this image: %d, of them implemented %d\n",
           nrows, c55x_table_implemented(), rows_used, rows_used_impl);
    printf("dynamic-free static coverage: %ld of %ld instructions use an implemented row (%.1f%%)\n",
           impl, insns, 100.0 * impl / (insns ? insns : 1));
    printf("PC-relative branches: %ld; target on an instruction start if base = next insn: %ld (%.1f%%), "
           "base = this insn: %ld (%.1f%%)\n", total, hits_next, 100.0 * hits_next / (total ? total : 1),
           hits_pc, 100.0 * hits_pc / (total ? total : 1));
    printf("absolute P24 branches/calls: %ld, on an instruction start: %ld (%.1f%%)\n", p24_total, p24_hits,
           100.0 * p24_hits / (p24_total ? p24_total : 1));

    /* most used rows that trap */
    printf("\nmost used unimplemented rows:\n");
    for (int k = 0; k < 25; k++) {
        int best = -1;
        for (int i = 0; i < nrows; i++) {
            if (!c55x_table_id(i) && counts[i] && (best < 0 || counts[i] > counts[best])) {
                best = i;
            }
        }
        if (best < 0) {
            break;
        }
        printf("  %6ld  %s\n", counts[best], c55x_table_mnem(best));
        counts[best] = -counts[best];
    }
    return 0;
}

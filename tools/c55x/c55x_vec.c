/*
 * c55x_vec: runs one instruction per input line on the core and compares the machine state. Input lines (hex values):
 *   LABEL|BYTES|REG=VALUE ...|REG=VALUE ...|      before, expected after
 * REG: ACn Tn ARn XARn SP SSP DP CDP BKnn BRCn BRSn CSR RPTC TRNn CARRY TC1 TC2 ACOVn M40 SXMD SATD FRCT C54CM RDM SMUL
 * SATA, or a hex data address. tools/c55x/spru374_check.py feeds it with the examples of TI's manual.
 */
#define _POSIX_C_SOURCE 200809L                 /* strtok_r */
#include "c55x.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t data[1 << 23];
static uint8_t prog[64];
static uint16_t io[65536];
static int trapped;
static uint8_t pf(void *o, uint32_t b) { (void)o; return b >= 0x10000 && b < 0x10040 ? prog[b - 0x10000] : 0x20; }
static uint16_t dr(void *o, uint32_t w) { (void)o; return data[w]; }
static void dw(void *o, uint32_t w, uint16_t v) { (void)o; data[w] = v; }
static uint16_t ior(void *o, uint16_t a) { (void)o; return io[a]; }
static void iow(void *o, uint16_t a, uint16_t v) { (void)o; io[a] = v; }
static void tr(void *o, uint32_t pc, const uint8_t *b, int n, const char *w) { (void)o; (void)pc; (void)b; (void)n; (void)w; trapped = 1; }
static const C55xBus bus = { NULL, pf, dr, dw, ior, iow, tr, NULL, NULL };
static C55x c;

static uint16_t *bitreg(const char *n, uint16_t *bit)
{
    static const struct { const char *n; int st; uint16_t b; } t[] = {
        { "CARRY", 0, ST0_CARRY }, { "TC1", 0, ST0_TC1 }, { "TC2", 0, ST0_TC2 }, { "ACOV0", 0, ST0_ACOV0 },
        { "ACOV1", 0, ST0_ACOV1 }, { "ACOV2", 0, ST0_ACOV2 }, { "ACOV3", 0, ST0_ACOV3 }, { "M40", 1, ST1_M40 },
        { "SXMD", 1, ST1_SXMD }, { "SATD", 1, ST1_SATD }, { "FRCT", 1, ST1_FRCT }, { "C54CM", 1, ST1_C54CM },
        { "RDM", 2, ST2_RDM }, { "SMUL", 3, ST3_SMUL }, { "SATA", 3, ST3_SATA },
    };
    uint16_t *st[4] = { &c.r.st0, &c.r.st1, &c.r.st2, &c.r.st3 };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        if (!strcmp(n, t[i].n)) {
            *bit = t[i].b;
            return st[t[i].st];
        }
    }
    return NULL;
}

/* set (write = 1) or read a register or memory word; 0 when the name is unknown */
static int access_reg(const char *n, uint64_t *v, int write)
{
    uint16_t bit, *p = bitreg(n, &bit);
    if (p) {
        if (write) {
            *p = *v ? *p | bit : *p & ~bit;
        }
        *v = (*p & bit) != 0;
        return 1;
    }
    int k = n[strlen(n) - 1] - '0';
    if (!strncmp(n, "XAR", 3)) {
        if (write) {
            c.r.arh[k] = *v >> 16;
            c.r.ar[k] = *v;
        }
        *v = (uint64_t)c.r.arh[k] << 16 | c.r.ar[k];
        return 1;
    }
    if (!strncmp(n, "AC", 2) && strlen(n) == 3) {
        if (write) {
            c.r.ac[k] = *v & 0xffffffffffull;
        }
        *v = c.r.ac[k];
        return 1;
    }
    static const struct { const char *n; size_t off; } r[] = {
        { "SP", offsetof(C55xRegs, sp) }, { "SSP", offsetof(C55xRegs, ssp) }, { "DP", offsetof(C55xRegs, dp) },
        { "CDP", offsetof(C55xRegs, cdp) }, { "BK03", offsetof(C55xRegs, bk03) }, { "BK47", offsetof(C55xRegs, bk47) },
        { "BKC", offsetof(C55xRegs, bkc) }, { "BRC0", offsetof(C55xRegs, brc0) }, { "BRC1", offsetof(C55xRegs, brc1) },
        { "BRS1", offsetof(C55xRegs, brs1) }, { "CSR", offsetof(C55xRegs, csr) }, { "RPTC", offsetof(C55xRegs, rptc) },
        { "TRN0", offsetof(C55xRegs, trn0) }, { "TRN1", offsetof(C55xRegs, trn1) }, { "PDP", offsetof(C55xRegs, pdp) },
    };
    p = NULL;
    for (size_t i = 0; i < sizeof(r) / sizeof(r[0]); i++) {
        if (!strcmp(n, r[i].n)) {
            p = (uint16_t *)((char *)&c.r + r[i].off);
        }
    }
    if (!p && n[0] == 'T' && strlen(n) == 2 && k >= 0 && k < 4) {
        p = &c.r.t[k];
    }
    if (!p && !strncmp(n, "AR", 2) && strlen(n) == 3) {
        p = &c.r.ar[k];
    }
    if (!p) {
        char *e;
        unsigned long a = strtoul(n, &e, 16);
        if (*e || a >= (1u << 23)) {
            return 0;
        }
        p = &data[a];
    }
    if (write) {
        *p = *v;
    }
    *v = *p;
    return 1;
}

int main(void)
{
    static char line[4096];
    int bad = 0, n = 0;
    while (fgets(line, sizeof(line), stdin)) {
        char *f[4], *q = line, *sv;
        for (int i = 0; i < 4; i++) {
            f[i] = q;
            q = strchr(q, '|');
            if (!q) {
                return 2;
            }
            *q++ = 0;
        }
        c55x_init(&c, &bus);
        memset(data, 0, sizeof(data));
        c.r.pc = 0x10000;
        c.r.st1 = ST1_INTM | ST1_SXMD;          /* everything else a page does not mention is 0 */
        c.stack_mode = 0;
        memset(prog, 0x20, sizeof(prog));       /* NOPs, not the previous line's bytes */
        int len = 0;
        for (char *h = f[1]; h[0] && h[1] && len < 64; h += 2) {
            sscanf(h, "%2hhx", &prog[len++]);
        }
        for (char *t = strtok_r(f[2], " ", &sv); t; t = strtok_r(NULL, " ", &sv)) {
            char *e = strchr(t, '=');
            *e = 0;
            uint64_t v = strtoull(e + 1, NULL, 16);
            access_reg(t, &v, 1);
        }
        trapped = 0;
        c55x_step(&c);
        n++;
        int fail = trapped;
        char msg[1024] = "";
        for (char *t = strtok_r(f[3], " ", &sv); t; t = strtok_r(NULL, " ", &sv)) {
            char *e = strchr(t, '=');
            *e = 0;
            uint64_t want = strtoull(e + 1, NULL, 16), got = 0;
            if (access_reg(t, &got, 0) && got != want) {
                fail = 1;
                snprintf(msg + strlen(msg), sizeof(msg) - strlen(msg), " %s=%llx want %llx;", t, (unsigned long long)got,
                         (unsigned long long)want);
            }
        }
        if (fail) {
            bad++;
            printf("DIFF %s%s%s\n", f[0], trapped ? " TRAP" : "", msg);
        }
    }
    printf("%d vectors, %d differ\n", n, bad);
    return bad != 0;
}

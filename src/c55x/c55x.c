/*
 * TMS320C55x DSP core: decoder and interpreter (draft). See c55x.h and README.md.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Markers: [V spru374 ...] / [V spru371 ...] read in TI's documents; [inferred] a best guess with its reason;
 * [doubt] open; [X debauer] cross-checked against, or adapted from, debauer/c55x_emulator (MIT,
 * https://github.com/debauer/c55x_emulator, rust/c55x_core/src/ files), an emulator that runs a Zen Touch's
 * C55x code from TI dis55 text: same semantics found there, independently of TI's text.
 * The interpreter is functional, not cycle-exact: no pipeline, one instruction (or one parallel pair) per
 * step, every documented pipeline hazard ignored.
 */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize ("O3")             /* the DSP has to keep up with its sound */
#endif
#include "c55x.h"
#include "c55x_fused.h"
#include "c55x_ops.h"
#include "c55x_deps.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ======================================================================================================
 * Decoder: the table's patterns compiled into mask/value per first byte
 * ====================================================================================================== */

typedef struct {
    uint64_t mask, val;     /* over the base bytes, first byte in the top bits */
    int len;                /* base bytes */
    int has_e;              /* 'E' at bit 0 of the first byte */
    int smem;               /* AAAAAAAI at byte 1: may carry an extension */
    int nfixed;
} Pat;

static Pat pats[512];
static int by_first[256][48];
static int n_by_first[256];
static int compiled;

static void compile_table(void)
{
    if (compiled) {
        return;
    }
    for (int i = 0; i < c55x_optab_n; i++) {
        const char *p = c55x_optab[i].pattern;
        Pat *t = &pats[i];
        int bits = 0;
        memset(t, 0, sizeof(*t));
        for (const char *c = p; *c; c++) {
            if (*c == ' ') {
                continue;
            }
            t->mask <<= 1;
            t->val <<= 1;
            if (*c == '0' || *c == '1') {
                t->mask |= 1;
                t->val |= (*c == '1');
                t->nfixed++;
            }
            if (*c == 'E' && bits == 7) {
                t->has_e = 1;
            }
            bits++;
        }
        t->len = bits / 8;
        t->smem = strstr(p, "AAAAAAAI") != NULL;
        int sh = (t->len - 1) * 8;
        uint8_t m0 = (uint8_t)(t->mask >> sh), v0 = (uint8_t)(t->val >> sh);
        for (int b = 0; b < 256; b++) {
            if ((b & m0) == v0 && n_by_first[b] < 48) {
                by_first[b][n_by_first[b]++] = i;
            }
        }
    }
    /* most specific first: a row with more fixed bits wins over a looser one */
    for (int b = 0; b < 256; b++) {
        for (int i = 1; i < n_by_first[b]; i++) {
            for (int j = i; j > 0 && pats[by_first[b][j]].nfixed > pats[by_first[b][j - 1]].nfixed; j--) {
                int t = by_first[b][j];
                by_first[b][j] = by_first[b][j - 1];
                by_first[b][j - 1] = t;
            }
        }
    }
    compiled = 1;
}

/* extension bytes of an Smem/Lmem operand byte (Table 6-2 AAAAAAAI) [V spru374 table 6-2, spru371 6.2] */
static int smem_ext(uint8_t a)
{
    if (!(a & 1)) {
        return 0;                               /* @dma */
    }
    int mode = (a >> 1) & 0xf, n = a >> 5;
    if (mode == 8) {                            /* xxx1 0001: absolute / CDP modes */
        if (n == 1) {
            return 3;                           /* *(#k23) */
        }
        return (n == 0 || n == 2 || n == 6 || n == 7) ? 2 : 0;
    }
    return (mode == 6 || mode == 7) ? 2 : 0;    /* *ARn(#K16), *+ARn(#K16) */
}

int c55x_decode(const uint8_t *b, int avail, C55xInsn *out)
{
    compile_table();
    memset(out, 0, sizeof(*out));
    out->idx = -1;
    if (avail < 1) {
        return 0;
    }
    C55xHweInsn hw;
    int hl = c55x_hwe_decode(b, avail, &hw);
    if (hl && !((hw.kind == HWE_LOAD_LMEM || hw.kind == HWE_STORE) && smem_ext(b[1]))) {
        out->id = OP_COPR;          /* with an extended address the bytes lie otherwise: not seen, not decoded here */
        out->len = out->base_len = hl;
        out->mnem = "COPR";
        out->pattern = "";
        memcpy(out->b, b, hl);
        return hl;
    }
    if (b[0] >= 0x88 && b[0] <= 0x8F) {
        /* a fused parallel pair: one unit; unit_len rebuilds and runs the two halves [V masm55/dis55 4.4.1] */
        uint8_t h1[12], h2[12];
        int l1, l2, l = c55x_unfuse(b, avail, h1, &l1, h2, &l2);
        if (!l) {
            return 0;
        }
        out->id = OP_FUSED;
        out->len = out->base_len = l;
        out->mnem = "(fused pair)";
        out->pattern = "";
        memcpy(out->b, b, l);
        return l;
    }
    for (int k = 0; k < n_by_first[b[0]]; k++) {
        int i = by_first[b[0]][k];
        const Pat *t = &pats[i];
        if (t->len > avail) {
            continue;
        }
        uint64_t v = 0;
        for (int j = 0; j < t->len; j++) {
            v = (v << 8) | b[j];
        }
        if ((v & t->mask) != t->val) {
            continue;
        }
        int ext = t->smem ? smem_ext(b[1]) : 0;
        if (t->len + ext > avail) {
            return 0;
        }
        out->idx = i;
        out->id = c55x_optab[i].id;
        out->base_len = t->len;
        out->len = t->len + ext;
        out->has_e = t->has_e;
        out->mnem = c55x_optab[i].mnem;
        out->pattern = c55x_optab[i].pattern;
        memcpy(out->b, b, out->len);
        return out->len;
    }
    return 0;
}

int c55x_table_size(void) { return c55x_optab_n; }
const char *c55x_table_mnem(int idx) { return c55x_optab[idx].mnem; }
int c55x_table_id(int idx) { return c55x_optab[idx].id; }

int c55x_table_implemented(void)
{
    int n = 0;
    for (int i = 0; i < c55x_optab_n; i++) {
        n += c55x_optab[i].id != OP_UNIMPL;
    }
    return n;
}

/* rows that could both match the same bytes (same length, no fixed bit telling them apart) */
int c55x_table_overlaps(void (*report)(const char *a, const char *b))
{
    compile_table();
    int n = 0;
    for (int i = 0; i < c55x_optab_n; i++) {
        for (int j = i + 1; j < c55x_optab_n; j++) {
            if (pats[i].len != pats[j].len) {
                continue;
            }
            if (((pats[i].val ^ pats[j].val) & pats[i].mask & pats[j].mask) == 0) {
                n++;
                if (report) {
                    report(c55x_optab[i].mnem, c55x_optab[j].mnem);
                }
            }
        }
    }
    return n;
}

int c55x_disas(const C55xInsn *in, uint32_t pc, char *buf, size_t n)
{
    int o = snprintf(buf, n, "%06x:", pc);
    for (int i = 0; i < 7; i++) {
        o += snprintf(buf + o, n > (size_t)o ? n - o : 0, i < in->len ? " %02x" : "   ", in->b[i]);
    }
    o += snprintf(buf + o, n > (size_t)o ? n - o : 0, "  %s", in->mnem ? in->mnem : "???");
    return o;
}

/* ======================================================================================================
 * Helpers: 40-bit arithmetic, status bits
 * ====================================================================================================== */

#define M40MASK 0xFFFFFFFFFFull

static inline int64_t sx40(uint64_t v) { return (int64_t)(v << 24) >> 24; }
static inline uint64_t m40(int64_t v) { return (uint64_t)v & M40MASK; }
static inline int64_t sx16(uint16_t v) { return (int16_t)v; }
static inline int64_t sxn(uint32_t v, int bits) { return (int64_t)((uint64_t)v << (64 - bits)) >> (64 - bits); }

#define R (s->r)
#define ST1(b) ((R.st1 & (b)) != 0)

static const uint16_t acov_bit[4] = { ST0_ACOV0, ST0_ACOV1, ST0_ACOV2, ST0_ACOV3 };

static void set_bit16(uint16_t *reg, uint16_t bit, int on)
{
    *reg = on ? (*reg | bit) : (*reg & ~bit);
}

/* 16-bit operand into the D unit: sign- or zero-extended by SXMD [V spru371 2.10.2.11] */
static int64_t d_ext16(C55x *s, uint16_t v)
{
    return ST1(ST1_SXMD) ? sx16(v) : (int64_t)v;
}

/* overflow check + saturation of a D-unit result into accumulator acx: bounds 32 bits (M40=0) or 40 (M40=1)
 * [V spru371 M40/SATD tables] [X debauer dsp.rs saturate_acc: same test on the full result] */
static uint64_t d_result(C55x *s, int acx, int64_t r)
{
    int ovf;
    if (ST1(ST1_M40)) {
        ovf = r > 0x7FFFFFFFFFll || r < -0x8000000000ll;
        if (ovf && ST1(ST1_SATD)) {
            r = r < 0 ? -0x8000000000ll : 0x7FFFFFFFFFll;
        }
    } else {
        ovf = r > 0x7FFFFFFFll || r < -0x80000000ll;
        if (ovf && ST1(ST1_SATD)) {
            r = r < 0 ? -0x80000000ll : 0x7FFFFFFFll;
        }
    }
    ovf |= s->mul_ovf;
    s->mul_ovf = 0;
    if (ovf && acx >= 0) {
        R.st0 |= acov_bit[acx];
    }
    return m40(r);
}

/* D-unit add/sub: CARRY out of bit 31 (M40=0) or 39 (M40=1) [V spru371 M40]; for a subtraction CARRY =
 * no borrow (a >= b unsigned) [X debauer expr.rs AddSub: identical].
 * shifted16 (the "<< #16" forms): an addition only sets CARRY, a subtraction only clears it
 * [X debauer expr.rs carry_of shifted16; adapted from debauer/c55x_emulator, MIT, expr.rs] */
static uint64_t d_addsub_x(C55x *s, int acx, int64_t a, int64_t b, int sub, int shifted16)
{
    int w = ST1(ST1_M40) ? 40 : 32;
    uint64_t mw = (w == 40) ? M40MASK : 0xFFFFFFFFull;
    uint64_t ua = (uint64_t)a & mw, ub = (uint64_t)b & mw;
    int carry = sub ? (ua >= ub) : (int)(((ua + ub) >> w) & 1);
    if (!shifted16) {
        set_bit16(&R.st0, ST0_CARRY, carry);
    } else if (!sub && carry) {
        R.st0 |= ST0_CARRY;
    } else if (sub && !carry) {
        R.st0 &= ~ST0_CARRY;
    }
    return d_result(s, acx, sub ? a - b : a + b);
}

static uint64_t d_addsub(C55x *s, int acx, int64_t a, int64_t b, int sub)
{
    return d_addsub_x(s, acx, a, b, sub, 0);
}

static int64_t ac_val(C55x *s, int i) { return sx40(R.ac[i]); }

/* accumulator as the sign test sees it: bits 31-0 when M40=0 and C54CM=0, else 39-0 [V spru371 M40] */
static int64_t ac_test(C55x *s, int i)
{
    if (!ST1(ST1_M40) && !ST1(ST1_C54CM)) {
        return (int32_t)(uint32_t)R.ac[i];
    }
    return sx40(R.ac[i]);
}

/* A-unit 16-bit result with SATA [V spru371 ST3 SATA; bounds inferred] */
static uint16_t a_result(C55x *s, int32_t r)
{
    if (R.st3 & ST3_SATA) {
        if (r > 32767) {
            r = 32767;
        } else if (r < -32768) {
            r = -32768;
        }
    }
    return (uint16_t)r;
}

/* rnd(): RDM=0 add 2^15; RDM=1 round to nearest even; then clear bits 15-0
 * [X debauer dsp.rs rnd, citing SPRU375G; adapted from debauer/c55x_emulator, MIT, dsp.rs] */
static int64_t rnd(C55x *s, int64_t v)
{
    int64_t low = v & 0xFFFF;
    int up = !(R.st2 & ST2_RDM) || low > 0x8000 || (low == 0x8000 && ((v >> 16) & 1));
    return (up ? v + 0x8000 : v) & ~(int64_t)0xFFFF;
}

/* 17x17 product: FRCT shifts left 1; with SMUL, 8000h*8000h reports an overflow and saturates to 7FFFFFFFh
 * only when SATD [V spru371 ST1/ST3] [X debauer dsp.rs product; adapted from debauer/c55x_emulator, MIT] */
static int64_t mul17(C55x *s, int64_t x, int64_t y)
{
    if (!ST1(ST1_FRCT)) {
        return x * y;
    }
    if (x == -32768 && y == -32768 && (R.st3 & ST3_SMUL)) {
        s->mul_ovf = 1;
        if (ST1(ST1_SATD)) {
            return 0x7FFFFFFF;
        }
    }
    return (x * y) * 2;
}

/* the high operand of an accumulator in a multiply: ACx(32-16) [V spru374 MPY/MAC pages] */
static int64_t ac_hi17(C55x *s, int i) { return sxn((uint32_t)(R.ac[i] >> 16) & 0x1ffff, 17); }

/* the end of a multiply or multiply-accumulate: acc + p or acc - p, rounded, then the overflow test. CARRY is not touched
 * [V spru374 MAC/MAS/MPY "Affects: ACOVx"; rounding before the saturation: inferred] */
static uint64_t mac_result(C55x *s, int acx, int64_t acc, int64_t p, int sub, int r)
{
    int64_t v = sub ? acc - p : acc + p;
    return d_result(s, acx, r ? rnd(s, v) : v);
}

/* ---- FSSS / FDDD registers (Table 6-2) ---- */

static int is_ac(int f) { return f < 4; }

static uint16_t reg16(C55x *s, int f)
{
    if (f < 4) {
        return (uint16_t)R.ac[f];
    }
    if (f < 8) {
        return R.t[f - 4];
    }
    return R.ar[f - 8];
}

static void set_reg16(C55x *s, int f, uint16_t v)
{
    if (f < 4) {
        R.ac[f] = m40(d_ext16(s, v));       /* a 16-bit load into an accumulator: SXMD extension [inferred] */
    } else if (f < 8) {
        R.t[f - 4] = v;
    } else {
        R.ar[f - 8] = v;
    }
}

/* value of src for a D-unit operation: AC 40-bit, TA extended per SXMD [inferred] */
static int64_t dsrc(C55x *s, int f)
{
    return is_ac(f) ? ac_val(s, f) : d_ext16(s, reg16(s, f));
}

/* ======================================================================================================
 * Memory: MMRs, data, I/O, stacks
 * ====================================================================================================== */

static uint16_t *mmr_ptr(C55x *s, uint32_t a)
{
    switch (a) {        /* [V spru371 table 2-2] */
    case 0x00: return &R.ier0;   case 0x01: return &R.ifr0;
    case 0x02: case 0x06: return &R.st0;
    case 0x03: case 0x07: return &R.st1;
    case 0x04: case 0x1D: return &R.st3;
    case 0x0E: case 0x23: return &R.t[3];
    case 0x0F: return &R.trn0;
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17: return &R.ar[a - 0x10];
    case 0x18: case 0x4D: return &R.sp;
    case 0x19: return &R.bk03;   case 0x1A: return &R.brc0;
    case 0x20: case 0x21: case 0x22: return &R.t[a - 0x20];
    case 0x27: return &R.cdp;    case 0x2E: return &R.dp;     case 0x2F: return &R.pdp;
    case 0x30: return &R.bk47;   case 0x31: return &R.bkc;
    case 0x32: return &R.bsa01;  case 0x33: return &R.bsa23;  case 0x34: return &R.bsa45;
    case 0x35: return &R.bsa67;  case 0x36: return &R.bsac;
    case 0x38: return &R.trn1;   case 0x39: return &R.brc1;   case 0x3A: return &R.brs1;
    case 0x3B: return &R.csr;    case 0x44: return &R.rptc;
    case 0x45: return &R.ier1;   case 0x46: return &R.ifr1;
    case 0x47: return &R.dbier0; case 0x48: return &R.dbier1;
    case 0x49: return &R.ivpd;   case 0x4A: return &R.ivph;
    case 0x4B: return &R.st2;    case 0x4C: return &R.ssp;
    default: return NULL;
    }
}

static int ac_of_mmr(uint32_t a, int *part)
{
    static const uint8_t base[4] = { 0x08, 0x0B, 0x24, 0x28 };
    for (int i = 0; i < 4; i++) {
        if (a >= base[i] && a < base[i] + 3u) {
            *part = (int)(a - base[i]);     /* 0 L, 1 H, 2 G */
            return i;
        }
    }
    return -1;
}

static uint16_t mmr_read(C55x *s, uint32_t a)
{
    uint16_t *p = mmr_ptr(s, a);
    int part, i;
    if (p) {
        return *p;
    }
    if ((i = ac_of_mmr(a, &part)) >= 0) {
        return part == 2 ? (uint16_t)((R.ac[i] >> 32) & 0xff) : (uint16_t)(R.ac[i] >> (16 * part));
    }
    switch (a) {
    case 0x1B: case 0x3D: return (uint16_t)R.rsa0;
    case 0x1C: case 0x3F: return (uint16_t)R.rea0;
    case 0x3C: return (uint16_t)(R.rsa0 >> 16);
    case 0x3E: return (uint16_t)(R.rea0 >> 16);
    case 0x40: return (uint16_t)(R.rsa1 >> 16);
    case 0x41: return (uint16_t)R.rsa1;
    case 0x42: return (uint16_t)(R.rea1 >> 16);
    case 0x43: return (uint16_t)R.rea1;
    case 0x2B: return R.dph;
    case 0x4E: return R.sph;
    case 0x4F: return R.cdph;
    default: return s->mmr_mem[a];  /* reserved / XPC / 37h "reserved for BIOS": plain storage [inferred] */
    }
}

static void mark_loop_end(C55x *s, uint32_t pc);

static void mmr_write1(C55x *s, uint32_t a, uint16_t v)
{
    uint16_t *p = mmr_ptr(s, a);
    int part, i;
    if (a == 0x01 || a == 0x46) {
        /* IFR0/IFR1: writing 1 clears the flag, 0 leaves it [V spru371 interrupt flag registers; image: _C55_clearIFR0,
         * and DSP/BIOS's start clears all with MOV #-1,mmap(@IFR0)] */
        *p &= (uint16_t)~v;
        return;
    }
    if (p) {
        *p = v;
        R.st3 &= ~ST3_CACLR;    /* see OP_BITST */
        return;
    }
    if ((i = ac_of_mmr(a, &part)) >= 0) {
        if (part == 2) {
            R.ac[i] = (R.ac[i] & 0xFFFFFFFFull) | ((uint64_t)(v & 0xff) << 32);
        } else {
            R.ac[i] = (R.ac[i] & ~(0xFFFFull << (16 * part))) | ((uint64_t)v << (16 * part));
        }
        return;
    }
    switch (a) {
    case 0x1B: case 0x3D: R.rsa0 = (R.rsa0 & 0xFF0000) | v; return;
    case 0x1C: case 0x3F: R.rea0 = (R.rea0 & 0xFF0000) | v; return;
    case 0x3C: R.rsa0 = (R.rsa0 & 0xFFFF) | ((uint32_t)(v & 0xff) << 16); return;
    case 0x3E: R.rea0 = (R.rea0 & 0xFFFF) | ((uint32_t)(v & 0xff) << 16); return;
    case 0x40: R.rsa1 = (R.rsa1 & 0xFFFF) | ((uint32_t)(v & 0xff) << 16); return;
    case 0x41: R.rsa1 = (R.rsa1 & 0xFF0000) | v; return;
    case 0x42: R.rea1 = (R.rea1 & 0xFFFF) | ((uint32_t)(v & 0xff) << 16); return;
    case 0x43: R.rea1 = (R.rea1 & 0xFF0000) | v; return;
    case 0x2B: R.dph = v & 0x7f; return;
    case 0x4E: R.sph = v & 0x7f; return;
    case 0x4F: R.cdph = v & 0x7f; return;
    default: s->mmr_mem[a] = v; s->effects++; return;
    }
}

#define LIKELY(x)   __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

static inline uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

static uint32_t code_gen = 1;
static void code_written(uint32_t word);
static int page_has_code(uint32_t page);

/* The memory of a page for reading, asked for at the first access since c55x_pages_changed; NULL: a device */
static const uint8_t *read_page(C55x *s, uint32_t n)
{
    uint8_t **slot = n ? &s->rd_page[n] : &s->rd_page0;         /* page 0 has the CPU's registers in front */
    if (!*slot && s->bus->page && !s->reference) {
        *slot = s->bus->page(s->bus->opaque, n * C55X_PAGE_WORDS * 2, 0);
        if (*slot && n) {
            s->pages_used[s->npages++] = (uint16_t)n;
        }
    }
    return *slot;
}

/* Program bytes.  prog_copy keeps them as they lie in memory (from an even address, up to n + 2 of them, the two bytes of
 * a word the other way round), so that prog_same can compare whole pages' worth at once: all code is checked again
 * after each message from the ARM, byte by byte that took a tenth of the time. */
static inline uint8_t prog_byte(C55x *s, uint32_t a)
{
    a &= 0xFFFFFF;
    const uint8_t *p = read_page(s, a / (C55X_PAGE_WORDS * 2));
    return p ? p[(a ^ 1) % (C55X_PAGE_WORDS * 2)] : s->bus->pfetch(s->bus->opaque, a);
}

static void prog_copy(C55x *s, uint32_t a, uint8_t *raw, uint32_t n)
{
    uint32_t from = a & ~1u;
    n = (a + n + 1 - from) & ~1u;
    for (uint32_t i = 0; i < n; i++) {
        raw[i] = prog_byte(s, (from + i) ^ 1);
    }
}

static int prog_same(C55x *s, uint32_t a, const uint8_t *raw, uint32_t n)
{
    uint32_t from = a & ~1u;
    n = (a + n + 1 - from) & ~1u;
    while (n) {
        uint32_t at = from & 0xFFFFFF, off = at % (C55X_PAGE_WORDS * 2), k = C55X_PAGE_WORDS * 2 - off;
        const uint8_t *p = read_page(s, at / (C55X_PAGE_WORDS * 2));
        k = k < n ? k : n;
        if (p) {
            if (memcmp(p + off, raw, k)) {
                return 0;
            }
        } else {
            for (uint32_t i = 0; i < k; i++) {
                if (raw[i] != prog_byte(s, (at + i) ^ 1)) {
                    return 0;
                }
            }
        }
        from += k, raw += k, n -= k;
    }
    return 1;
}

/* The recompiler (c55x_x86.h) needs to know every address that ends a block repeat: its blocks end there too */
#if defined(__x86_64__) && !defined(C55X_NO_JIT)
#define C55X_X86 1
#endif
static uint8_t loop_end[(1 << 24) / 8];
static uint32_t jit_gen;                /* moves with every new mark: all blocks go */

static inline int is_loop_end(uint32_t pc) { return loop_end[pc >> 3 & 0x1FFFFF] >> (pc & 7) & 1; }

static void mark_loop_end(C55x *s, uint32_t pc)
{
    pc &= 0xFFFFFF;
    if (!is_loop_end(pc)) {
        loop_end[pc >> 3] |= (uint8_t)(1u << (pc & 7));
        jit_gen++;
        s->brk = 1;
    }
}

static __attribute__((noinline)) uint16_t dread_slow(C55x *s, uint32_t a)
{
    uint32_t n = a / C55X_PAGE_WORDS;
    if (a < 0x60) {
        uint16_t v = mmr_read(s, a);
        if (s->in_pair && !s->q_mmap && s->nmmr < 4) {
            s->mmr_a[s->nmmr] = (uint8_t)a;
            s->mmr_v[s->nmmr++] = v;
        }
        return v;      /* data words 00 0000h-00 005Fh are the MMRs [V spru371 2.2] */
    }
    const uint8_t *p = read_page(s, n);
    return p ? le16(p + a % C55X_PAGE_WORDS * 2) : s->bus->dread(s->bus->opaque, a);
}

static inline uint16_t rd16(C55x *s, uint32_t a)
{
    a &= 0x7FFFFF;
    const uint8_t *p = s->rd_page[a / C55X_PAGE_WORDS];
    return LIKELY(p) ? le16(p + a % C55X_PAGE_WORDS * 2) : dread_slow(s, a);
}

static void mmr_write(C55x *s, uint32_t a, uint16_t v)
{
    mmr_write1(s, a, v);
    s->brk = 1;                         /* a status or interrupt register, perhaps */
    mark_loop_end(s, R.rea0);
    mark_loop_end(s, R.rea1);
}

uint16_t c55x_dread(C55x *s, uint32_t a) { return rd16(s, a); }

void c55x_writes_changed(C55x *s)
{
    for (int i = 0; i < s->nwr; i++) {
        s->wr_page[s->wr_used[i]] = NULL;
    }
    s->nwr = 0;
}

void c55x_pages_changed(C55x *s)
{
    c55x_writes_changed(s);
    for (int i = 0; i < s->npages; i++) {
        s->rd_page[s->pages_used[i]] = NULL;
    }
    s->rd_page0 = NULL;
    s->npages = 0;
}

static __attribute__((noinline)) void commit_write_slow(C55x *s, uint32_t a, uint16_t v, int io)
{
    if (io) {
        s->effects++;
        s->brk = 1;                     /* a device: interrupts, DMA into anything */
        s->bus->iowrite(s->bus->opaque, (uint16_t)a, v);
    } else if (a < 0x60) {
        mmr_write(s, a, v);
    } else {
        if (s->watch_hi && a >= s->watch_lo && a <= s->watch_hi) {
            char line[80];
            snprintf(line, sizeof(line), "WATCH %06x: [%06x] = %04x", s->insn_pc, a, v);
            if (s->bus->trace) {
                s->bus->trace(s->bus->opaque, line);
            } else {
                fprintf(stderr, "%s\n", line);
            }
        }
        s->effects++;
        uint32_t gen = code_gen;
        code_written(a);
        uint32_t n = a / C55X_PAGE_WORDS;
        s->brk |= gen != code_gen;
        /* pages without decoded code only: a write there has nothing to check */
        if (n && !s->wr_page[n] && s->bus->page && !s->reference && !s->watch_hi && !page_has_code(n)) {
            uint8_t *p = s->bus->page(s->bus->opaque, n * C55X_PAGE_WORDS * 2, 1);
            if (p) {
                s->wr_used[s->nwr++] = (uint16_t)n;
                s->wr_page[n] = p;
            } else {
                s->brk = 1;             /* a device */
            }
        }
        s->bus->dwrite(s->bus->opaque, a, v);
    }
}

static inline void commit_write(C55x *s, uint32_t a, uint16_t v, int io)
{
    uint8_t *p = io ? NULL : s->wr_page[a / C55X_PAGE_WORDS];
    if (LIKELY(p)) {
        s->effects++;
        p += a % C55X_PAGE_WORDS * 2;
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
        return;
    }
    commit_write_slow(s, a, v, io);
}

static inline void queue_or_write(C55x *s, uint32_t a, uint16_t v, int io)
{
    if (s->in_pair && s->npend < 8) {
        /* in a parallel pair the writes wait until both instructions have read their operands */
        s->pend[s->npend].addr = a;
        s->pend[s->npend].val = v;
        s->pend[s->npend].io = (uint8_t)io;
        s->npend++;
        return;
    }
    commit_write(s, a, v, io);
}

static inline void wr16(C55x *s, uint32_t a, uint16_t v) { queue_or_write(s, a & 0x7FFFFF, v, 0); }

void c55x_dwrite(C55x *s, uint32_t a, uint16_t v) { wr16(s, a, v); }

/* dbl(Lmem): the addressed word is the MSW, the LSW is at address XOR 1
 * [X debauer mem.rs read32, citing SWPU073E 3.3.2; adapted from debauer/c55x_emulator, MIT, mem.rs] */
static uint32_t ld32(C55x *s, uint32_t a)
{
    return ((uint32_t)rd16(s, a) << 16) | rd16(s, a ^ 1);
}

static void st32(C55x *s, uint32_t a, uint32_t v)
{
    wr16(s, a, (uint16_t)(v >> 16));
    wr16(s, a ^ 1, (uint16_t)v);
}

/* stacks [V spru371 ch.4; SP/SSP share SPH] */
static void push_sp(C55x *s, uint16_t v)
{
    R.sp--;
    if (s->stack_mode == 2) {
        R.ssp--;                                    /* 32-bit stack: both move [V table 4-2] */
    }
    wr16(s, ((uint32_t)R.sph << 16) | R.sp, v);
}

static uint16_t pop_sp(C55x *s)
{
    uint16_t v = rd16(s, ((uint32_t)R.sph << 16) | R.sp);
    R.sp++;
    if (s->stack_mode == 2) {
        R.ssp++;
    }
    return v;
}

static void push_ssp(C55x *s, uint16_t v)
{
    R.ssp--;
    wr16(s, ((uint32_t)R.sph << 16) | R.ssp, v);
}

static uint16_t pop_ssp(C55x *s)
{
    uint16_t v = rd16(s, ((uint32_t)R.sph << 16) | R.ssp);
    R.ssp++;
    return v;
}

/* ======================================================================================================
 * Addressing modes
 * ====================================================================================================== */

typedef struct {
    uint32_t addr;
    int io;
} Ea;

/* POP into a register: an accumulator keeps its bits 39-16 [V spru374 POP] */
static void pop_reg16(C55x *s, int f)
{
    uint16_t v = pop_sp(s);
    if (is_ac(f)) {
        R.ac[f] = (R.ac[f] & ~0xFFFFull) | v;
    } else {
        set_reg16(s, f, v);
    }
}

static uint16_t bk_for(C55x *s, int n) { return n < 4 ? R.bk03 : R.bk47; }

static uint16_t bsa_for(C55x *s, int n)
{
    const uint16_t b[4] = { R.bsa01, R.bsa23, R.bsa45, R.bsa67 };
    return b[n >> 1];
}

static int ar_circ(C55x *s, int n)
{
    if (s->q_lr) {
        return 0;
    }
    return s->q_cr || ((R.st2 >> n) & 1);
}

/* ARn index + delta; circular: kept in [0, BK) [X debauer addr.rs circ_step: one wrap by +/-BK] */
static uint16_t ar_add(C55x *s, int n, uint16_t base, int32_t delta)
{
    if (ar_circ(s, n)) {
        uint16_t bk = bk_for(s, n);
        if (bk) {
            int32_t v = ((int32_t)base + delta) % bk;
            return (uint16_t)(v < 0 ? v + bk : v);
        }
    }
    return (uint16_t)(base + delta);
}

/* TAx + delta as AADD / ASUB do it: "if the destination register is an auxiliary register and ARnLC is set, the
 * circular buffer management controls the result" [V spru374 AADD, ASUB] (a plain add put the MP3 filter's index at
 * -64: its first word went below the ring, into a DSP/BIOS task object) */
static uint16_t ta_add(C55x *s, int f, uint16_t base, int32_t delta)
{
    return f >= 8 && f < 16 ? ar_add(s, f - 8, base, delta) : (uint16_t)(base + delta);
}

/* data address of ARn index v: ARnH:(BSAxx + v) when circular, ARnH:v when linear [V spru371 6.4]
 * [X debauer addr.rs ptr: same; indexed forms also wrap the index in circular mode] */
static uint32_t ar_addr(C55x *s, int n, uint16_t v)
{
    uint16_t lo = ar_circ(s, n) ? (uint16_t)(bsa_for(s, n) + v) : v;
    return ((uint32_t)R.arh[n] << 16) | lo;
}

/* reverse-carry add for *(ARn +/- T0B) [inferred] */
static uint16_t revcarry(uint16_t a, uint16_t b, int sub)
{
    uint16_t ra = 0, rb = 0, r = 0;
    for (int i = 0; i < 16; i++) {
        ra |= (uint16_t)(((a >> i) & 1) << (15 - i));
        rb |= (uint16_t)(((b >> i) & 1) << (15 - i));
    }
    uint16_t x = sub ? (uint16_t)(ra - rb) : (uint16_t)(ra + rb);
    for (int i = 0; i < 16; i++) {
        r |= (uint16_t)(((x >> i) & 1) << (15 - i));
    }
    return r;
}

static int cdp_circ(C55x *s) { return !s->q_lr && (s->q_cr || (R.st2 & ST2_CDPLC)); }

static uint32_t cdp_addr(C55x *s, uint16_t v)
{
    return ((uint32_t)R.cdph << 16) | (cdp_circ(s) ? (uint16_t)(R.bsac + v) : v);
}

static uint16_t cdp_add(C55x *s, uint16_t base, int32_t d)
{
    if (cdp_circ(s) && R.bkc) {
        int32_t v = ((int32_t)base + d) % R.bkc;
        return (uint16_t)(v < 0 ? v + R.bkc : v);
    }
    return (uint16_t)(base + d);
}

/* Smem/Lmem effective address (step 1 for Smem, 2 for Lmem); applies the modifier side effects.
 * Encodings: Table 6-2 AAAAAAAI [V spru374]. Direct: DPH:(DP + Doffset), or SPH:(SP + Doffset) when CPL=1
 * [V spru371 6.3]; with mmap() the MMR page [inferred: address = Doffset]. */
/* QEMU builds with -ftrivial-auto-var-init: zeroing three register sets per instruction would cost more than running it */
#if defined(__has_attribute)
#if __has_attribute(uninitialized)
#define NO_INIT __attribute__((uninitialized))
#endif
#endif
#ifndef NO_INIT
#define NO_INIT
#endif

static __attribute__((noinline)) Ea smem_ea1(C55x *s, uint8_t a, const uint8_t *ext, int step)
{
    Ea e = { 0, 0 };
    if (!(a & 1)) {
        uint16_t off = a >> 1;
        if (s->q_mmap) {
            e.addr = off;
        } else if (s->q_port_rd || s->q_port_wr) {
            e.addr = (uint32_t)(R.pdp << 7) | off;  /* [inferred: PDP:Poffset] */
            e.io = 1;
        } else if (ST1(ST1_CPL)) {
            e.addr = ((uint32_t)R.sph << 16) | (uint16_t)(R.sp + off);
        } else {
            e.addr = ((uint32_t)R.dph << 16) | (uint16_t)(R.dp + off);
        }
        return e;
    }
    int mode = (a >> 1) & 0xf, n = a >> 5;
    int arms = (R.st2 & ST2_ARMS) && !s->ea_xy, c54 = ST1(ST1_C54CM);
    uint16_t k16 = (uint16_t)((ext[0] << 8) | ext[1]);
    uint16_t v = R.ar[n];
    uint16_t t0 = c54 ? R.ar[0] : R.t[0];
    switch (mode) {
    case 0: e.addr = ar_addr(s, n, v); break;                                         /* *ARn */
    case 1: e.addr = ar_addr(s, n, v); R.ar[n] = ar_add(s, n, v, step); break;        /* *ARn+ */
    case 2: e.addr = ar_addr(s, n, v); R.ar[n] = ar_add(s, n, v, -step); break;       /* *ARn- */
    case 3: e.addr = ar_addr(s, n, v); R.ar[n] = ar_add(s, n, v, (int16_t)t0); break; /* *(ARn + T0) */
    case 4: e.addr = ar_addr(s, n, v); R.ar[n] = ar_add(s, n, v, -(int16_t)t0); break;
    case 5: e.addr = ar_addr(s, n, ar_add(s, n, v, (int16_t)t0)); break;              /* *ARn(T0) */
    case 6: e.addr = ar_addr(s, n, ar_add(s, n, v, (int16_t)k16)); break;             /* *ARn(#K16) */
    case 7: R.ar[n] = ar_add(s, n, v, (int16_t)k16); e.addr = ar_addr(s, n, R.ar[n]); break;
    case 8:
        switch (n) {
        case 0: e.addr = ((uint32_t)R.dph << 16) | k16; break;                        /* *abs16(#k16) */
        case 1: e.addr = (((uint32_t)ext[0] << 16) | ((uint32_t)ext[1] << 8) | ext[2]) & 0x7FFFFF; break;
        case 2: e.addr = k16; e.io = 1; break;                                        /* port(#k16) */
        case 3: e.addr = cdp_addr(s, R.cdp); break;
        case 4: e.addr = cdp_addr(s, R.cdp); R.cdp = cdp_add(s, R.cdp, step); break;
        case 5: e.addr = cdp_addr(s, R.cdp); R.cdp = cdp_add(s, R.cdp, -step); break;
        case 6: e.addr = cdp_addr(s, cdp_add(s, R.cdp, (int16_t)k16)); break;
        case 7: R.cdp = cdp_add(s, R.cdp, (int16_t)k16); e.addr = cdp_addr(s, R.cdp); break;
        }
        break;
    default:
        if (arms) {                                 /* *ARn(short(#k)), k = mode - 8 */
            e.addr = ar_addr(s, n, ar_add(s, n, v, mode - 8));
            break;
        }
        switch (mode) {
        case 9: e.addr = ar_addr(s, n, v); R.ar[n] = ar_add(s, n, v, (int16_t)R.t[1]); break;
        case 10: e.addr = ar_addr(s, n, v); R.ar[n] = ar_add(s, n, v, -(int16_t)R.t[1]); break;
        case 11: e.addr = ar_addr(s, n, ar_add(s, n, v, (int16_t)R.t[1])); break;
        case 12: R.ar[n] = ar_add(s, n, v, step); e.addr = ar_addr(s, n, R.ar[n]); break;   /* *+ARn */
        case 13: R.ar[n] = ar_add(s, n, v, -step); e.addr = ar_addr(s, n, R.ar[n]); break;  /* *-ARn */
        case 14: e.addr = ar_addr(s, n, v); R.ar[n] = revcarry(v, R.t[0], 0); break;
        case 15: e.addr = ar_addr(s, n, v); R.ar[n] = revcarry(v, R.t[0], 1); break;
        }
    }
    if (s->q_port_rd || s->q_port_wr) {
        e.io = 1;
        e.addr &= 0xFFFF;
    }
    return e;
}

_Static_assert(sizeof(C55xPtrs) == 32 && offsetof(C55xRegs, arh) == offsetof(C55xRegs, t) + 24 &&
               offsetof(C55xRegs, ar) == offsetof(C55xRegs, t) + 8, "C55xPtrs is a piece of C55xRegs");
static inline void get_ptrs(C55x *s, C55xPtrs *p) { memcpy(p, (uint8_t *)&R + offsetof(C55xRegs, t), sizeof(*p)); }
static inline void set_ptrs(C55x *s, const C55xPtrs *p) { memcpy((uint8_t *)&R + offsetof(C55xRegs, t), p, sizeof(*p)); }

/* the same, noting which pointer it modified (XCCPART keeps the address phase, see c55x_step) */
static __attribute__((noinline)) Ea smem_ea_slow(C55x *s, uint8_t a, const uint8_t *ext, int step)
{
    int n = a >> 5;
    const C55xPtrs *b = s->ea_base;
    NO_INIT C55xPtrs cur;
    if (b) {                            /* the pointers as they were before the parallel address-phase instruction */
        get_ptrs(s, &cur);
        set_ptrs(s, b);
    }
    uint16_t ar = R.ar[n], cdp = R.cdp;
    Ea e = smem_ea1(s, a, ext, step);
    s->ea_mod |= (R.ar[n] != ar ? 1u << n : 0) | (R.cdp != cdp ? 1u << 8 : 0);
    if (b) {
        uint16_t moved = R.ar[n];
        set_ptrs(s, &cur);
        if (moved != ar) {
            R.ar[n] = moved;
        }
    }
    return e;
}

/* the usual modes at once: no qualifier, no old pointers to use, a linear pointer */
static inline __attribute__((always_inline)) Ea smem_ea(C55x *s, uint8_t a, const uint8_t *ext, int step)
{
    if (LIKELY(!s->q_any && !s->ea_base)) {
        if (!(a & 1)) {
            uint16_t off = a >> 1;
            return (Ea){ ST1(ST1_CPL) ? ((uint32_t)R.sph << 16) | (uint16_t)(R.sp + off)
                                      : ((uint32_t)R.dph << 16) | (uint16_t)(R.dp + off), 0 };
        }
        int mode = (a >> 1) & 0xf, n = a >> 5;
        if (LIKELY(!((R.st2 >> n) & 1))) {
            uint32_t h = (uint32_t)R.arh[n] << 16;
            uint16_t v = R.ar[n];
            switch (mode) {
            case 0: return (Ea){ h | v, 0 };
            case 1: case 2: {
                R.ar[n] = (uint16_t)(mode == 1 ? v + step : v - step);
                s->ea_mod |= 1u << n;
                return (Ea){ h | v, 0 };
            }
            case 6: return (Ea){ h | (uint16_t)(v + ((ext[0] << 8) | ext[1])), 0 };
            case 9: case 10: case 11: case 12: case 13: case 14: case 15:
                if ((R.st2 & ST2_ARMS) && !s->ea_xy) {
                    return (Ea){ h | (uint16_t)(v + mode - 8), 0 };
                }
                break;
            default: break;
            }
        }
    }
    return smem_ea_slow(s, a, ext, step);
}

/* Cmem: *CDP, *CDP+, *CDP-, *(CDP + T0) [V spru374 table 6-2 mm] */
static uint32_t cmem_ea(C55x *s, int mm, int step)
{
    uint32_t a = cdp_addr(s, R.cdp);
    if (mm) {
        R.cdp = cdp_add(s, R.cdp, mm == 1 ? step : mm == 2 ? -step : (int16_t)R.t[0]);
        s->ea_mod |= 1u << 8;
    }
    return a;
}

/* Xmem/Ymem: XXX MMM [V spru374 table 6-2 MMM] */
static uint32_t xy_ea(C55x *s, int n, int mmm, int step)
{
    uint16_t v = R.ar[n];
    uint16_t t0 = ST1(ST1_C54CM) ? R.ar[0] : R.t[0];
    uint32_t a = ar_addr(s, n, v);
    switch (mmm) {
    case 0: break;
    case 1: R.ar[n] = ar_add(s, n, v, step); break;
    case 2: R.ar[n] = ar_add(s, n, v, -step); break;
    case 3: R.ar[n] = ar_add(s, n, v, (int16_t)t0); break;
    case 4: R.ar[n] = ar_add(s, n, v, (int16_t)R.t[1]); break;
    case 5: R.ar[n] = ar_add(s, n, v, -(int16_t)t0); break;
    case 6: R.ar[n] = ar_add(s, n, v, -(int16_t)R.t[1]); break;
    case 7: a = ar_addr(s, n, ar_add(s, n, v, (int16_t)t0)); break;
    }
    s->ea_mod |= R.ar[n] != v ? 1u << n : 0;
    return a;
}

/* Xmem and Ymem of one instruction, each a 6-bit XXXMMM.  Both addresses come from the pointers as they were before it:
 * the same ARn may serve both when one of them is *ARn or *ARn(T0) [V spru374 3.4.2, the note].  So an operand that
 * moves nothing goes first.  When both name the same ARn with the same modifier, both read the same word and the pointer
 * moves once: the Nokia 6630's AMR encoder walks its LPC coefficients with MPY *AR2+,*CDP,AC1 :: MPY *AR2+,*CDP,AC2
 * [verified: Az_lsp needs a[1]..a[5] from five passes].  The same ARn moved in two different ways: Y's update stays
 * [doubt: no program seen that does it]. */
static void xy_pair(C55x *s, int x, int y, int step, uint32_t *xa, uint32_t *ya)
{
    int ym = y & 7;
    if (x >> 3 == y >> 3 && ym != 0 && ym != 7 && (x & 7) != 0 && (x & 7) != 7) {
        uint16_t v = R.ar[x >> 3];
        *xa = xy_ea(s, x >> 3, x & 7, step);
        R.ar[x >> 3] = v;
        *ya = xy_ea(s, y >> 3, ym, step);
    } else if (ym == 0 || ym == 7) {
        *ya = xy_ea(s, y >> 3, ym, step);
        *xa = xy_ea(s, x >> 3, x & 7, step);
    } else {
        *xa = xy_ea(s, x >> 3, x & 7, step);
        *ya = xy_ea(s, y >> 3, ym, step);
    }
}

static uint16_t ea_read(C55x *s, Ea e)
{
    if (e.io) {
        s->effects++;                   /* reading a device may change it */
        s->brk = 1;
        return s->bus->ioread(s->bus->opaque, (uint16_t)e.addr);
    }
    return rd16(s, e.addr);
}

static void ea_write(C55x *s, Ea e, uint16_t v)
{
    queue_or_write(s, e.io ? (e.addr & 0xFFFF) : (e.addr & 0x7FFFFF), v, e.io);
}

/* ======================================================================================================
 * Conditions (Table 6-2 CCCCCCC and cc)
 * ====================================================================================================== */

static int src_cmp0(C55x *s, int f, int op)
{
    int64_t v = is_ac(f) ? ac_test(s, f) : sx16(reg16(s, f));
    switch (op) {
    case 0: return v == 0;
    case 1: return v != 0;
    case 2: return v < 0;
    case 3: return v <= 0;
    case 4: return v > 0;
    default: return v >= 0;
    }
}

static int cond(C55x *s, int c)
{
    int top = (c >> 4) & 7, lo = c & 15;
    int tc1 = (R.st0 & ST0_TC1) != 0, tc2 = (R.st0 & ST0_TC2) != 0, cy = (R.st0 & ST0_CARRY) != 0;
    if (top < 6) {
        return src_cmp0(s, lo, top);
    }
    int neg = top == 7;
    if (lo < 4) {
        int ov = (R.st0 & acov_bit[lo]) != 0;
        R.st0 &= ~acov_bit[lo];         /* the tested ACOVx is cleared [inferred] */
        return neg ? !ov : ov;
    }
    switch (lo) {
    case 4: return neg ? !tc1 : tc1;
    case 5: return neg ? !tc2 : tc2;
    case 6: return neg ? !cy : cy;
    case 8: return neg ? (tc1 || tc2) : (tc1 && tc2);
    case 9: return neg ? (tc1 || !tc2) : (tc1 && !tc2);
    case 10: return neg ? (!tc1 || tc2) : (!tc1 && tc2);
    case 11: return neg ? (!tc1 || !tc2) : (!tc1 && !tc2);
    case 12: return neg ? (tc1 != tc2) : 0;
    case 13: return neg ? (tc1 == tc2) : 0;
    case 14: return neg ? (tc1 == tc2) : 0;
    case 15: return neg ? (tc1 != tc2) : 0;
    }
    return 0;           /* reserved encodings [doubt] */
}

static int relop(int64_t a, int64_t b, int cc);

/* CMP/CMPAND/CMPOR [V spru374 CMP table]: two accumulators in the D unit over 32 or 40 bits, every other mix over 16
 * bits in the A unit; u: unsigned */
static int cmp_regs(C55x *s, int f1, int f2, int cc, int u)
{
    if (is_ac(f1) && is_ac(f2)) {
        uint64_t mask = ST1(ST1_M40) || ST1(ST1_C54CM) ? M40MASK : 0xFFFFFFFFull;
        return u ? relop((int64_t)(R.ac[f1] & mask), (int64_t)(R.ac[f2] & mask), cc)
                 : relop(ac_test(s, f1), ac_test(s, f2), cc);
    }
    return u ? relop(reg16(s, f1), reg16(s, f2), cc) : relop(sx16(reg16(s, f1)), sx16(reg16(s, f2)), cc);
}

static int relop(int64_t a, int64_t b, int cc)
{
    switch (cc) {
    case 0: return a == b;
    case 1: return a < b;
    case 2: return a >= b;
    default: return a != b;
    }
}

/* ======================================================================================================
 * Control flow
 * ====================================================================================================== */

/* the loop context saved by calls and interrupts [doubt: real layout of the 8 "loop bits" unknown] */
static uint8_t loop_ctx(C55x *s) { return (uint8_t)((R.loop_level & 3) | (R.rpt_on ? 4 : 0)); }

static void set_loop_ctx(C55x *s, uint8_t c)
{
    R.loop_level = c & 3;
    R.rpt_on = (c >> 2) & 1;
    set_bit16(&R.st1, ST1_BRAF, R.loop_level != 0);
}

static void jump(C55x *s, uint32_t target)
{
    target &= 0xFFFFFF;
    /* a branch out of the active block-repeat ends it [V spru374 RPTB]; nested levels: [inferred] */
    while (R.loop_level) {
        uint32_t rs = R.loop_level == 2 ? R.rsa1 : R.rsa0, re = R.loop_level == 2 ? R.rea1 : R.rea0;
        if (target >= rs && target <= re) {
            break;
        }
        R.loop_level--;
    }
    set_bit16(&R.st1, ST1_BRAF, R.loop_level != 0);
    s->npc = target;
    s->branched = 1;
}

/* calls: slow return pushes PC(15:0) on SP and loop bits:PC(23:16) on SSP [V spru374 CALL 5-125] */
static void do_call(C55x *s, uint32_t target, uint32_t ret)
{
    if (s->stack_mode == 0) {           /* fast return: RETA/CFCT, their old values to the stacks [inferred] */
        push_sp(s, (uint16_t)R.reta);
        push_ssp(s, (uint16_t)((R.cfct << 8) | ((R.reta >> 16) & 0xff)));
        R.reta = ret;
        R.cfct = loop_ctx(s);
    } else {
        push_sp(s, (uint16_t)ret);
        push_ssp(s, (uint16_t)((loop_ctx(s) << 8) | ((ret >> 16) & 0xff)));
    }
    R.loop_level = 0;
    R.rpt_on = 0;
    set_bit16(&R.st1, ST1_BRAF, 0);
    s->npc = target & 0xFFFFFF;
    s->branched = 1;
}

static void do_ret(C55x *s)
{
    uint32_t pc;
    uint8_t ctx;
    uint16_t lo = pop_sp(s), hi = pop_ssp(s);
    if (s->stack_mode == 0) {
        pc = R.reta;
        ctx = R.cfct;
        R.reta = ((uint32_t)(hi & 0xff) << 16) | lo;
        R.cfct = hi >> 8;
    } else {
        pc = ((uint32_t)(hi & 0xff) << 16) | lo;
        ctx = hi >> 8;
    }
    set_loop_ctx(s, ctx);
    s->npc = pc;
    s->branched = 1;
}

static void exec_vector_tail(C55x *s, uint32_t a);
static void exec(C55x *s, const C55xInsn *in, uint32_t pc, uint32_t next);

/* interrupt entry: ST2, ST0(15:9), ST1, DBSTAT, then PC as a call [V spru374 INTR 5-157] */
static void take_interrupt(C55x *s, int vec, uint32_t ret)
{
    push_sp(s, R.st2);
    push_ssp(s, R.st0 & 0xFE00);
    push_sp(s, R.st1);
    push_ssp(s, R.dbstat);
    do_call(s, 0, ret);
    uint32_t base = (vec >= 16 && vec <= 23) ? R.ivph : R.ivpd;
    uint32_t va = (base << 8) | ((uint32_t)vec << 3);
    /* the vector: byte 0 ignored, bytes 1-3 the ISR byte address [V spru371 5.2; byte order inferred] */
    uint32_t isr = ((uint32_t)s->bus->pfetch(s->bus->opaque, va + 1) << 16) |
                   ((uint32_t)s->bus->pfetch(s->bus->opaque, va + 2) << 8) |
                   s->bus->pfetch(s->bus->opaque, va + 3);
    R.st1 |= ST1_INTM;
    R.st2 |= ST2_DBGM;                  /* [inferred] */
    R.st2 &= ~ST2_EALLOW;               /* [inferred] */
    /* bytes 4-7 of the vector hold an instruction that runs before the ISR: DSP/BIOS puts
     * "MOV #vec, mmap(@37h)" there for its dispatcher [inferred from the 770 image's vector table; SPRU371 5.2
     * only says "must be filled with NOP instructions"] */
    exec_vector_tail(s, va + 4);
    s->npc = isr;
    s->branched = 1;
}

static void do_reti(C55x *s)
{
    do_ret(s);
    uint32_t pc = s->npc;
    uint8_t level = R.loop_level;
    R.dbstat = pop_ssp(s);
    R.st1 = pop_sp(s);
    uint16_t st0hi = pop_ssp(s);
    R.st0 = (uint16_t)((R.st0 & 0x01FF) | (st0hi & 0xFE00));
    R.st2 = pop_sp(s);
    R.loop_level = level;
    set_bit16(&R.st1, ST1_BRAF, R.loop_level != 0);
    s->npc = pc;
}

static void start_rptb(C55x *s, uint32_t first, uint32_t last)
{
    if (R.loop_level == 0) {
        R.rsa0 = first;
        R.rea0 = last;
        R.loop_level = 1;
    } else {
        R.brc1 = R.brs1;                    /* [V spru374 RPTB] */
        R.rsa1 = first;
        R.rea1 = last;
        R.loop_level = 2;
    }
    R.st1 |= ST1_BRAF;
    mark_loop_end(s, last);
}

/* ======================================================================================================
 * Execution of one decoded instruction
 * ====================================================================================================== */

/* XCCPART with a false condition: the address phase still happens (pointer updates, AMAR/AADD/ASUB/AMOV), the execute
 * phase does not [V spru374 XCCPART] */
static void exec_addr_phase(C55x *s, const C55xInsn *in, uint32_t pc, uint32_t next)
{
    NO_INIT C55xRegs base, after;
    base = R;
    int id = in->id, np = s->npend, pair = s->in_pair;
    s->in_pair = 1;                     /* writes are queued, then dropped */
    s->ea_mod = 0;
    exec(s, in, pc, next);
    s->in_pair = pair;
    s->npend = np;
    s->npc = next;
    s->branched = 0;
    s->mul_ovf = 0;
    if (id == OP_AMAR_SMEM || id == OP_AMAR_XA || id == OP_AADD_RR || id == OP_ASUB_RR || id == OP_AMOV_RR ||
        id == OP_AADD_P8 || id == OP_ASUB_P8 || id == OP_AMOV_P8 || id == OP_AMOV_D16 || id == OP_AMOV_XAC ||
        id == OP_AADD_XAC || id == OP_ASUB_XAC) {
        return;
    }
    after = R;
    R = base;
    for (int n = 0; n < 8; n++) {
        if (s->ea_mod & (1u << n)) {
            R.ar[n] = after.ar[n];
        }
    }
    if (s->ea_mod & (1u << 8)) {
        R.cdp = after.cdp;
    }
}

static void trap(C55x *s, uint32_t pc, const C55xInsn *in, const char *why)
{
    if (s->bus->trap) {
        s->bus->trap(s->bus->opaque, pc, in->b, in->len, why);
    } else {
        fprintf(stderr, "c55x: trap at %06x (%s): %s\n", pc, in->mnem ? in->mnem : "?", why);
    }
    s->trapped = 1;
}

#define B(i) (in->b[i])
#define EXT (in->b + in->base_len)
#define SMEM() smem_ea(s, B(1), EXT, 1)
#define LMEM() smem_ea(s, B(1), EXT, 2)
#define K16AT(i) ((uint16_t)((B(i) << 8) | B((i) + 1)))

static void logic40(C55x *s, int dst, uint64_t a, uint64_t b, int kind)
{
    uint64_t r = kind == 0 ? (a & b) : kind == 1 ? (a | b) : (a ^ b);
    R.ac[dst] = r & M40MASK;
}

static uint16_t logic16(uint16_t a, uint16_t b, int kind)
{
    return kind == 0 ? (a & b) : kind == 1 ? (a | b) : (a ^ b);
}

/* signed shift of an accumulator value by n (-32..31) [V spru371 M40/SXMD rules; overflow on a left shift
 * and its saturation: inferred, agrees with debauer dsp.rs d_unit_result listing Shl] */
static uint64_t sfts(C55x *s, int acx, int64_t v, int n)
{
    if (!ST1(ST1_M40) && !ST1(ST1_C54CM)) {
        v = ST1(ST1_SXMD) ? (int64_t)(int32_t)(uint32_t)v : (int64_t)(uint32_t)v;
    }
    if (n >= 0) {
        return d_result(s, acx, v * ((int64_t)1 << n));
    }
    if (!ST1(ST1_SXMD)) {
        uint64_t u = (uint64_t)v & (ST1(ST1_M40) ? M40MASK : 0xFFFFFFFFull);
        return u >> (-n);
    }
    return m40(v >> (-n));
}

/* logical shift: 32 bits when M40=0 (guard bits cleared), 40 when M40=1 [V spru371 M40] */
static uint64_t sftl(C55x *s, uint64_t v, int n)
{
    uint64_t mask = ST1(ST1_M40) ? M40MASK : 0xFFFFFFFFull;
    v &= mask;
    v = n >= 0 ? (v << n) : (v >> (-n));
    return v & mask;
}

/* the bit a shift pushes out last, for CARRY: SFTL, SFTSC; a shift by 0 gives 0 [V spru374 SFTL] */
static void shift_carry(C55x *s, uint64_t v, int n, int top)
{
    int c = n == 0 ? 0 : (int)((v >> (n > 0 ? top - n : -n - 1)) & 1);
    set_bit16(&R.st0, ST0_CARRY, c);
}

static uint64_t sftl_c(C55x *s, uint64_t v, int n)
{
    shift_carry(s, v, n, ST1(ST1_M40) ? 40 : 32);
    return sftl(s, v, n);
}

static int shiftw(uint8_t b) { return (int)sxn(b & 0x3f, 6); }

static int clamp_shift(int n) { return n > 31 ? 31 : n < -32 ? -32 : n; }  /* [doubt: Tx shift range] */

static void set_xa(C55x *s, int xd, uint32_t v)
{
    v &= 0x7FFFFF;
    switch (xd) {
    case 0: case 1: case 2: case 3: R.ac[xd] = v; break;
    case 4: R.sph = (v >> 16) & 0x7f; R.sp = (uint16_t)v; break;
    case 5: R.sph = (v >> 16) & 0x7f; R.ssp = (uint16_t)v; break;
    case 6: R.dph = (v >> 16) & 0x7f; R.dp = (uint16_t)v; break;
    case 7: R.cdph = (v >> 16) & 0x7f; R.cdp = (uint16_t)v; break;
    default: R.arh[xd - 8] = (v >> 16) & 0x7f; R.ar[xd - 8] = (uint16_t)v; break;
    }
}

static uint32_t get_xa(C55x *s, int xs)
{
    switch (xs) {
    case 0: case 1: case 2: case 3: return (uint32_t)R.ac[xs] & 0x7FFFFF;
    case 4: return ((uint32_t)R.sph << 16) | R.sp;
    case 5: return ((uint32_t)R.sph << 16) | R.ssp;
    case 6: return ((uint32_t)R.dph << 16) | R.dp;
    case 7: return ((uint32_t)R.cdph << 16) | R.cdp;
    default: return ((uint32_t)R.arh[xs - 8] << 16) | R.ar[xs - 8];
    }
}

/* ---- the rows below follow the SPRU374G instruction page of their mnemonic [V spru374 ch.5] unless marked ---- */

static int64_t sat_to(int64_t v, int64_t lo, int64_t hi) { return v < lo ? lo : v > hi ? hi : v; }

/* HI(saturate(uns(rnd(ACx << n)))) and its shorter forms */
static uint16_t hi_store(C55x *s, int acx, int n, int uns, int r, int sat)
{
    /* the input is signed (bit 39) with SXMD, else the 40 bits as they are; uns: unsigned [inferred: also with SXMD = 1] */
    int64_t a = !uns && ST1(ST1_SXMD) ? sx40(R.ac[acx]) : (int64_t)R.ac[acx];
    a = n >= 0 ? a * ((int64_t)1 << n) : a >> (-n);     /* 40 + 31 bits: overflow of int64 only beyond n = 23 ... */
    if (n > 23) {                                       /* ... where the 128-bit product decides the saturation */
        __int128 w = (__int128)(!uns && ST1(ST1_SXMD) ? sx40(R.ac[acx]) : (int64_t)R.ac[acx]) << n;
        __int128 lim = (__int128)1 << 62;
        a = !sat ? (int64_t)(uint64_t)w : w > lim ? (int64_t)lim : w < -lim ? -(int64_t)lim : (int64_t)w;
    }
    if (r) {
        a = rnd(s, a);
    }
    if (sat) {
        a = uns ? sat_to(a, 0, 0xFFFFFFFFll) : sat_to(a, -0x80000000ll, 0x7FFFFFFFll);
    }
    return (uint16_t)((uint64_t)a >> 16);
}

/* a dual 16-bit ALU operation: the high path has 24 bits (ah, bh sign-extended by the caller), the low one 16; CARRY from
 * bit 31, overflow at bits 31 and 15, saturation of each path with SATD. C54CM = 1: no saturation, low overflow unseen */
static uint64_t dual16(C55x *s, int acd, int64_t ah, uint16_t al, int64_t bh, uint16_t bl, int subh, int subl)
{
    int64_t h = subh ? ah - bh : ah + bh;
    int32_t l = subl ? (int16_t)al - (int16_t)bl : (int16_t)al + (int16_t)bl;
    uint32_t ua = (uint32_t)ah & 0xffff, ub = (uint32_t)bh & 0xffff;
    int c54 = ST1(ST1_C54CM), satd = ST1(ST1_SATD) && !c54;
    set_bit16(&R.st0, ST0_CARRY, subh ? ua >= ub : (int)((ua + ub) >> 16));
    int oh = h > 32767 || h < -32768, ol = l > 32767 || l < -32768;
    if (oh || (ol && !c54)) {
        R.st0 |= acov_bit[acd];
    }
    if (satd) {
        h = sat_to(h, -32768, 32767);
        l = (int32_t)sat_to(l, -32768, 32767);
    }
    return m40(h * 65536) | (uint16_t)l;
}

static int64_t ac_h24(C55x *s, int i) { return sx40(R.ac[i]) >> 16; }

/* 82h-85h: two multiplies sharing Cmem, FIRSADD/FIRSSUB, AMAR Xmem, Ymem, Cmem. Byte 3 = uuDDDDg%: bit 7 uns(Xmem and
 * Ymem), bit 6 uns(Cmem) [verified: masm55, which rejects different qualifiers] */
static void exec_dualmac(C55x *s, const C55xInsn *in)
{
    enum { AMAR = 0, MPY, MAC, MAS, MAC16 };
    static const uint8_t kind[4][4][2] = {
        { { MPY, MPY }, { MAC, MPY }, { MAS, MPY }, { AMAR, MPY } },
        { { MAC, MAC }, { MAS, MAC }, { MAC16, MAC }, { AMAR, MAC } },
        { { MAS, MAC16 }, { AMAR, MAC16 }, { MPY, MAC16 }, { MAC16, MAC16 } },
        { { AMAR, MAS }, { MAS, MAS }, { AMAR, AMAR }, { AMAR, AMAR } },
    };
    uint32_t xa, ya;
    xy_pair(s, B(1) >> 2, (B(1) & 3) << 4 | B(2) >> 4, 1, &xa, &ya);
    /* the suffix 98h, "mmap" elsewhere, makes the coefficient a pair here: LO(Cmem) for the first operation, HI(Cmem)
     * for the second [verified: dis55 4.4.1 on "82 EB 20 A0 98"; in no SPRU374 revision we have].  [inferred] The pair
     * lies like a dbl() (HI at the address, LO at address XOR 1) and *CDP+/- moves by 2 */
    int hilo = s->q_mmap;
    uint32_t ca = cmem_ea(s, B(2) & 3, hilo ? 2 : 1);
    uint8_t m = B(3);
    int row = B(0) & 3, sel = (B(2) >> 2) & 3, r = m & 1;
    row = B(0) - 0x82;
    if (row == 3 && sel == 2) {
        return;                                     /* three pointer updates */
    }
    uint16_t c = rd16(s, ca);
    if (row == 3 && sel == 3) {                     /* FIRSADD / FIRSSUB: DDx0DDU% */
        int acx = m >> 6, acy = (m >> 2) & 3, sub = (m >> 4) & 1;
        int64_t p = mul17(s, ac_hi17(s, acx), sx16(c));
        uint64_t y = mac_result(s, acy, ac_val(s, acy), p, 0, r);
        R.ac[acx] = d_addsub(s, acx, d_ext16(s, rd16(s, xa)) * 65536, d_ext16(s, rd16(s, ya)) * 65536, sub);
        R.ac[acy] = y;
        return;
    }
    uint16_t st1 = R.st1;
    uint16_t c1 = hilo ? rd16(s, ca ^ 1) : c;             /* the first operation's */
    uint16_t v2[2] = { kind[row][sel][0] == AMAR ? 0 : rd16(s, xa), rd16(s, ya) };        /* a pointer may lead to ST1 */
    if (m & 2) {
        R.st1 |= ST1_M40;                           /* "40" */
    }
    uint64_t res[2] = { 0, 0 };
    int acd[2] = { (m >> 4) & 3, (m >> 2) & 3 };
    for (int k = 0; k < 2; k++) {
        int op = kind[row][sel][k];
        if (op == AMAR) {
            continue;
        }
        uint16_t v = v2[k], ck = k ? c : c1;
        int64_t cv = (m & 0x40) ? (int64_t)ck : sx16(ck);
        int64_t acc = op == MPY ? 0 : op == MAC16 ? ac_val(s, acd[k]) >> 16 : ac_val(s, acd[k]);
        res[k] = mac_result(s, acd[k], acc, mul17(s, (m & 0x80) ? (int64_t)v : sx16(v), cv), op == MAS, r);
    }
    for (int k = 0; k < 2; k++) {
        if (kind[row][sel][k] != AMAR) {
            R.ac[acd[k]] = res[k];
        }
    }
    R.st1 = (uint16_t)((R.st1 & ~ST1_M40) | (st1 & ST1_M40));
}

/* 86h/87h: an Xmem multiply or add in parallel with a Ymem load or store; LMS, SQDST, ABDST */
static void exec_xypar(C55x *s, const C55xInsn *in)
{
    uint32_t xa, ya;
    xy_pair(s, B(1) >> 2, (B(1) & 3) << 4 | B(2) >> 4, 1, &xa, &ya);
    uint8_t m = B(3);
    int hi = (B(2) >> 2) & 3, lo = B(2) & 3, op = m >> 5, r = m & 1;
    uint16_t x = rd16(s, xa);
    int64_t x16 = d_ext16(s, x) * 65536;
    if (B(0) == 0x86) {                             /* DDDD: ACx = hi, ACy = lo */
        uint16_t y = rd16(s, ya);
        int64_t y16 = d_ext16(s, y) * 65536;
        uint64_t nx, ny;
        if (op <= 5) {                              /* MASM / MACM Xmem, Tx, ACx :: MOV Ymem << #16, ACy */
            nx = mac_result(s, hi, ac_val(s, hi), mul17(s, sx16(x), sx16(R.t[(m >> 2) & 3])), op == 4, r);
            ny = m40(y16);
            if (m & 2) {
                R.t[3] = x;
            }
        } else if (op == 6) {                       /* LMS */
            ny = mac_result(s, lo, ac_val(s, lo), mul17(s, sx16(x), sx16(y)), 0, 0);
            nx = m40(rnd(s, sx40(d_addsub(s, hi, ac_val(s, hi), x16, 0))));
        } else {                                    /* SQDST, ABDST: ACy += ACx(32-16)^2 or |ACx(32-16)| */
            int64_t h = ac_hi17(s, hi);
            int64_t p = (m & 0x10) ? (h < 0 ? -h : h) * (ST1(ST1_FRCT) ? 2 : 1) : mul17(s, h, h);
            ny = mac_result(s, lo, ac_val(s, lo), p, 0, 0);
            nx = d_addsub(s, hi, x16, y16, 1);
        }
        R.ac[hi] = nx;
        R.ac[lo] = ny;
        return;
    }
    /* 87h, SSDD: ACx = hi, ACy = lo; the store takes the accumulator from before the instruction */
    uint16_t st = hi_store(s, op == 4 || op == 5 ? lo : hi, clamp_shift((int16_t)R.t[2]), 0, 0, 0);
    if (op <= 2) {                                  /* MPYM / MACM / MASM */
        R.ac[lo] = mac_result(s, lo, op ? ac_val(s, lo) : 0, mul17(s, sx16(x), sx16(R.t[(m >> 2) & 3])), op == 2, r);
        if (m & 2) {
            R.t[3] = x;
        }
    } else if (op == 4) {
        R.ac[lo] = d_addsub(s, lo, ac_val(s, hi), x16, 0);
    } else if (op == 5) {
        R.ac[lo] = d_addsub(s, lo, x16, ac_val(s, hi), 1);
    } else {
        R.ac[lo] = m40(x16);
    }
    wr16(s, ya, st);
}

/* SFTSC: SFTS, with the last bit shifted out in CARRY */
static uint64_t sftsc(C55x *s, int dd, int ss, int n)
{
    shift_carry(s, R.ac[ss], n, ST1(ST1_M40) ? 40 : 32);
    return sfts(s, dd, ac_val(s, ss), n);
}

/* ADD/SUB/ADDSUB/SUBADD dual(Lmem): sd the source, d the destination, op the form, l the operand */
static void dual16_lmem(C55x *s, int sd, int d, int op, uint32_t l)
{
    uint16_t lh = (uint16_t)(l >> 16), ll = (uint16_t)l, t = R.t[sd], al = (uint16_t)R.ac[sd];
    int64_t mh = d_ext16(s, lh), th = d_ext16(s, t), ah = ac_h24(s, sd);
    switch (op) {
    case 0: R.ac[d] = dual16(s, d, ah, al, mh, ll, 0, 0); break;        /* ACx + Lmem */
    case 1: R.ac[d] = dual16(s, d, ah, al, mh, ll, 1, 1); break;        /* ACx - Lmem */
    case 2: R.ac[d] = dual16(s, d, mh, ll, ah, al, 1, 1); break;        /* Lmem - ACx */
    case 3: R.ac[d] = dual16(s, d, th, t, mh, ll, 1, 1); break;         /* Tx - Lmem */
    case 4: R.ac[d] = dual16(s, d, mh, ll, th, t, 0, 0); break;         /* Lmem + Tx */
    case 5: R.ac[d] = dual16(s, d, mh, ll, th, t, 1, 1); break;         /* Lmem - Tx */
    case 6: R.ac[d] = dual16(s, d, mh, ll, th, t, 0, 1); break;         /* ADDSUB */
    case 7: R.ac[d] = dual16(s, d, mh, ll, th, t, 1, 0); break;         /* SUBADD */
    }
}

static int exec2(C55x *s, const C55xInsn *in)
{
    int f1, f2, dd = B(1) >> 6, ss = (B(1) >> 4) & 3;       /* DDSS of the register forms */
    int sd = B(2) >> 6, d = (B(2) >> 4) & 3;                /* SSDD of the Smem/Lmem forms */
    Ea e;
    uint16_t v;
    int64_t x;
    switch (in->id) {
    case OP_SFTSC: R.ac[dd] = sftsc(s, dd, ss, shiftw(B(2))); break;
    case OP_SFTSC_T: R.ac[dd] = sftsc(s, dd, ss, clamp_shift((int16_t)R.t[(B(1) >> 2) & 3])); break;
    case OP_SFTCC: {
        uint64_t a = R.ac[dd];
        int stay = a == 0 || (((a >> 31) ^ (a >> 30)) & 1);
        set_bit16(&R.st0, (B(1) & 1) ? ST0_TC2 : ST0_TC1, stay);
        if (!stay) {                                        /* guard bits kept as the sign [inferred] */
            R.ac[dd] = m40((int64_t)(int32_t)((uint32_t)a << 1));
        }
        break;
    }
    case OP_MANT: {
        int64_t a = ac_val(s, ss);
        int n = 0, t = (B(2) >> 4) & 3;
        if (a == 0) {
            R.ac[dd] = 0;
            R.t[t] = 0x8000;
            break;
        }
        while (n < 39 && ((a >> (38 - n)) & 1) == ((a >> 39) & 1)) {
            n++;
        }
        n = 8 - n;                                          /* > 0: shift right */
        R.ac[dd] = m40(n >= 0 ? a >> n : a * ((int64_t)1 << -n));
        R.t[t] = (uint16_t)n;
        break;
    }
    case OP_BCNT: {
        uint64_t a = R.ac[ss] & R.ac[B(2) >> 6];
        int n = 0;
        for (; a; a &= a - 1) {
            n++;
        }
        R.t[(B(2) >> 4) & 3] = (uint16_t)n;
        set_bit16(&R.st0, (B(2) & 1) ? ST0_TC2 : ST0_TC1, n & 1);
        break;
    }
    case OP_DIFF: {
        /* DDSS op SSDD: ACz = bits 7-6, ACx = 5-4 of byte 1; ACy = 7-6, ACw = 5-4 of byte 2 [verified: masm55] */
        int z = dd, ax = ss, ay = B(2) >> 6, w = (B(2) >> 4) & 3, op = B(1) & 15;
        int min = op >= 14;
        uint64_t vx = R.ac[ax], vy = R.ac[ay];
        if (op & 1) {                                       /* DMAXDIFF / DMINDIFF */
            int64_t cx = ac_test(s, ax), cy = ac_test(s, ay);
            int takex = min ? cx < cy : cx > cy;
            uint16_t *trn = (B(2) & 1) ? &R.trn1 : &R.trn0;
            uint64_t diff = d_addsub(s, w, sx40(vy), sx40(vx), 1);
            *trn = (uint16_t)((*trn >> 1) | (takex ? 0 : 0x8000));
            R.ac[z] = takex ? vx : vy;
            R.ac[w] = diff;                                 /* ACz = ACw is not a sensible program [inferred order] */
        } else {
            int16_t hx = (int16_t)(vx >> 16), hy = (int16_t)(vy >> 16), lx = (int16_t)vx, ly = (int16_t)vy;
            int th = min ? hx < hy : hx > hy, tl = min ? lx < ly : lx > ly;
            uint64_t diff = dual16(s, w, sx40(vy) >> 16, (uint16_t)ly, sx40(vx) >> 16, (uint16_t)lx, 1, 1);
            R.trn0 = (uint16_t)((R.trn0 >> 1) | (th ? 0 : 0x8000));
            R.trn1 = (uint16_t)((R.trn1 >> 1) | (tl ? 0 : 0x8000));
            R.ac[z] = ((th ? vx : vy) & ~0xFFFFull) | (uint16_t)(tl ? lx : ly);
            R.ac[w] = diff;
        }
        break;
    }
    case OP_CMPLOG: {
        /* FSSScc01 / cc10, FDDD n u tt: TCx = (src RELOP dst) AND/OR [!]TCy; bit 0 TCx, bit 1 TCy */
        int t = cmp_regs(s, B(1) >> 4, B(2) >> 4, (B(1) >> 2) & 3, (B(2) >> 2) & 1);
        int y = (R.st0 & ((B(2) & 2) ? ST0_TC2 : ST0_TC1)) != 0;
        y ^= (B(2) >> 3) & 1;
        set_bit16(&R.st0, (B(2) & 1) ? ST0_TC2 : ST0_TC1, (B(1) & 3) == 1 ? t && y : t || y);
        break;
    }
    case OP_ROT: {
        f1 = B(1) >> 4, f2 = B(2) >> 4;
        int right = (B(2) >> 3) & 1, w = is_ac(f2) ? (ST1(ST1_M40) ? 40 : 32) : 16;
        uint16_t obit = (B(2) & 1) ? ST0_TC2 : ST0_CARRY, ibit = (B(2) & 2) ? ST0_TC2 : ST0_CARRY;
        uint64_t a = is_ac(f1) && is_ac(f2) ? R.ac[f1] : reg16(s, f1), bin = (R.st0 & ibit) != 0;
        a &= (1ull << w) - 1;
        int out = (int)((right ? a : a >> (w - 1)) & 1);
        a = right ? (a >> 1) | (bin << (w - 1)) : ((a << 1) | bin) & ((1ull << w) - 1);
        if (is_ac(f2)) {
            R.ac[f2] = a;
        } else {
            set_reg16(s, f2, (uint16_t)a);
        }
        set_bit16(&R.st0, obit, out);
        break;
    }
    case OP_RPTADD_TA: case OP_RPTADD_K4: case OP_RPTSUB_K4:
        /* RPT CSR, then CSR is changed */
        R.rptc = R.csr;
        R.rpt_on = 1;
        R.csr = (uint16_t)(in->id == OP_RPTADD_TA ? R.csr + reg16(s, B(1) >> 4) :
                           in->id == OP_RPTADD_K4 ? R.csr + (B(1) >> 4) : R.csr - (B(1) >> 4));
        break;
    case OP_ACMUL: {
        /* DDSS000% ADDV, 001% SQA, 010% SQS, 100% SQR */
        int op = (B(1) >> 1) & 7;
        x = ac_hi17(s, ss);
        int64_t p = op == 0 ? (x < 0 ? -x : x) * (ST1(ST1_FRCT) ? 2 : 1) : mul17(s, x, x);
        R.ac[dd] = mac_result(s, dd, op == 4 ? 0 : ac_val(s, dd), p, op == 2, B(1) & 1);
        break;
    }
    case OP_MAS_T:
        R.ac[dd] = mac_result(s, dd, ac_val(s, dd), mul17(s, ac_hi17(s, ss), sx16(R.t[(B(1) >> 2) & 3])), 1, B(1) & 1);
        break;
    case OP_BFX: {
        uint16_t k = K16AT(1), a = (uint16_t)R.ac[B(3) & 3], r = 0;
        int n = 0, expand = (B(3) >> 2) & 1;
        for (int i = 0; i < 16; i++) {
            if (k & (1u << i)) {
                if (expand) {
                    r |= (uint16_t)(((a >> n) & 1) << i);
                } else {
                    r |= (uint16_t)(((a >> i) & 1) << n);
                }
                n++;
            }
        }
        f2 = B(3) >> 4;
        if (is_ac(f2)) {
            R.ac[f2] = r;                                   /* zero-extended [inferred] */
        } else {
            set_reg16(s, f2, r);
        }
        break;
    }

    case OP_DUALMAC: exec_dualmac(s, in); break;
    case OP_XYPAR: exec_xypar(s, in); break;
    case OP_MOV_AC_XY: {                                    /* Xmem = LO(ACx), Ymem = HI(ACx) */
        uint32_t xa, ya;
        xy_pair(s, B(1) >> 2, (B(1) & 3) << 4 | B(2) >> 4, 1, &xa, &ya);
        uint64_t a = R.ac[B(2) & 3];
        wr16(s, xa, (uint16_t)a);
        wr16(s, ya, (uint16_t)(a >> 16));
        break;
    }

    case OP_DELAY:                                          /* (Smem) copied to the next higher address */
        e = SMEM();
        wr16(s, e.addr + 1, rd16(s, e.addr));
        break;
    case OP_MACM_CMEM: {
        /* D1h U%DDopmm: MPYM, MACM, MASM Smem, Cmem, ACx; D0h: MACMZ, MACM with DELAY */
        int z = B(0) == 0xD0, op = z ? 1 : (B(2) >> 2) & 3;
        e = SMEM();
        uint32_t ca = cmem_ea(s, B(2) & 3, 1);
        v = ea_read(s, e);
        uint16_t c = rd16(s, ca);
        if (B(2) & 0x80) {
            R.t[3] = v;
        }
        R.ac[d] = mac_result(s, d, op ? ac_val(s, d) : 0, mul17(s, sx16(v), sx16(c)), op == 2, (B(2) >> 6) & 1);
        if (z) {
            wr16(s, e.addr + 1, v);
        }
        break;
    }
    case OP_SMEM_AC: {
        /* D2h U%DDopSS: 00 ACy += Smem*ACx, 01 ACy -= Smem*ACx, 10 ACy = ACx + Smem^2, 11 ACy = ACx - Smem^2;
         * D3h U%DD10xx: ACx = Smem^2 */
        int op = (B(2) >> 2) & 3, a = B(2) & 3;
        e = SMEM();
        v = ea_read(s, e);
        if (B(2) & 0x80) {
            R.t[3] = v;
        }
        int64_t p = mul17(s, sx16(v), B(0) == 0xD2 && op < 2 ? ac_hi17(s, a) : sx16(v));
        int64_t acc = B(0) == 0xD3 ? 0 : ac_val(s, op < 2 ? d : a);
        R.ac[d] = mac_result(s, d, acc, p, B(0) == 0xD2 && (op & 1), (B(2) >> 6) & 1);
        break;
    }
    case OP_SMEM_SHT: {                                     /* DDh SSDDssop: ADD, SUB, (ADDSUB2CC), MOV with Smem << Tx */
        int op = B(2) & 3, n = clamp_shift((int16_t)R.t[(B(2) >> 2) & 3]);
        e = SMEM();
        x = d_ext16(s, ea_read(s, e));
        x = n >= 0 ? x * ((int64_t)1 << n) : x >> (-n);
        if (op == 3) {
            R.ac[d] = d_result(s, d, (B(2) & 0x40) ? rnd(s, x) : x);
        } else {
            R.ac[d] = d_addsub(s, d, ac_val(s, sd), x, op == 1);
        }
        break;
    }
    case OP_ADDSUB2CC: {
        int n = (R.st0 & ST0_TC2) ? 16 : clamp_shift((int16_t)R.t[(B(2) >> 2) & 3]);
        e = SMEM();
        x = d_ext16(s, ea_read(s, e));
        x = n >= 0 ? x * ((int64_t)1 << n) : x >> (-n);
        R.ac[d] = d_addsub(s, d, ac_val(s, sd), x, !(R.st0 & ST0_TC1));
        break;
    }
    case OP_ADDSUBCC: {
        int op = B(2) & 15;
        e = SMEM();
        x = d_ext16(s, ea_read(s, e)) * 65536;
        if (op == 2 && (R.st0 & ST0_TC2)) {
            R.ac[d] = d_result(s, d, ac_val(s, sd));
        } else {
            R.ac[d] = d_addsub(s, d, ac_val(s, sd), x, !(R.st0 & (op == 1 ? ST0_TC2 : ST0_TC1)));
        }
        break;
    }
    case OP_SUBC: {
        e = SMEM();
        int64_t a = ac_val(s, sd), r;
        x = d_ext16(s, ea_read(s, e)) * 32768;
        r = a - x;
        set_bit16(&R.st0, ST0_CARRY, (uint32_t)a >= (uint32_t)x);
        if (r > 0x7FFFFFFFll || r < -0x80000000ll) {
            R.st0 |= acov_bit[d];                           /* reported, never saturated */
        }
        R.ac[d] = sx40(m40(r)) >= 0 ? m40(r * 2 + 1) : m40(a * 2);
        break;
    }
    case OP_SUB_SMEM16_R:                                   /* ACy = (Smem << #16) - ACx */
        e = SMEM();
        R.ac[d] = d_addsub(s, d, d_ext16(s, ea_read(s, e)) * 65536, ac_val(s, sd), 1);
        break;
    case OP_DUAL16_SMEM: {                                  /* ssDD100x: ADDSUB / SUBADD Tx, Smem, ACx */
        int sub = B(2) & 1;
        uint16_t t = R.t[sd];
        e = SMEM();
        v = ea_read(s, e);
        R.ac[d] = dual16(s, d, d_ext16(s, v), v, d_ext16(s, t), t, sub, !sub);
        break;
    }
    case OP_DUAL16_LMEM: e = LMEM(); dual16_lmem(s, sd, d, (B(2) >> 1) & 7, ld32(s, e.addr)); break;
    case OP_LDBYTE: {                                       /* FDDD 00 l u: l = 1 low byte */
        e = SMEM();
        v = ea_read(s, e);
        uint8_t b = (B(2) & 2) ? (uint8_t)v : (uint8_t)(v >> 8);
        f2 = B(2) >> 4;
        if (is_ac(f2)) {                                    /* sign extension by SXMD */
            R.ac[f2] = m40((B(2) & 1) || !ST1(ST1_SXMD) ? (int64_t)b : (int64_t)(int8_t)b);
        } else {
            set_reg16(s, f2, (B(2) & 1) ? b : (uint16_t)(int16_t)(int8_t)b);
        }
        break;
    }
    case OP_LDBYTE_SH: {                                    /* E1h low, E2h high byte; DDSHIFTW */
        int n = shiftw(B(2));
        e = SMEM();
        v = ea_read(s, e);
        uint8_t b = B(0) == 0xE1 ? (uint8_t)v : (uint8_t)(v >> 8);
        x = ST1(ST1_SXMD) ? (int64_t)(int8_t)b : (int64_t)b;
        R.ac[sd] = d_result(s, sd, n >= 0 ? x * ((int64_t)1 << n) : x >> (-n));
        break;
    }
    case OP_STBYTE:                                         /* the other byte of the word is kept */
        e = SMEM();
        v = ea_read(s, e);
        f1 = reg16(s, B(2) >> 4);
        ea_write(s, e, (B(2) & 1) ? (uint16_t)((v & 0xFF00) | (f1 & 0xFF)) : (uint16_t)((f1 << 8) | (v & 0xFF)));
        break;
    case OP_ADDC: {                                         /* DFh SSDD10su: s = 1 SUB with BORROW */
        int sub = (B(2) >> 1) & 1, c = (R.st0 & ST0_CARRY) != 0, w = ST1(ST1_M40) ? 40 : 32;
        uint64_t mw = w == 40 ? M40MASK : 0xFFFFFFFFull;
        e = SMEM();
        v = ea_read(s, e);
        x = (B(2) & 1) ? (int64_t)v : d_ext16(s, v);
        int64_t a = ac_val(s, sd);
        uint64_t ua = (uint64_t)a & mw, ux = (uint64_t)x & mw;
        /* the carry of the three-operand sum, which adding x + c first would lose for x = -1 */
        int cy = sub ? ua >= ux + (uint64_t)!c : (int)((ua + ux + (uint64_t)c) >> w);
        R.ac[d] = d_result(s, d, sub ? a - x - !c : a + x + c);
        set_bit16(&R.st0, ST0_CARRY, cy);
        break;
    }
    case OP_PSH_SRC_SMEM: {                                 /* src at the new top, Smem above it */
        e = SMEM();
        v = ea_read(s, e);
        push_sp(s, v);
        push_sp(s, reg16(s, B(2) >> 4));
        break;
    }
    case OP_POP_DST_SMEM: {
        pop_reg16(s, B(2) >> 4);
        v = pop_sp(s);
        e = SMEM();
        ea_write(s, e, v);
        break;
    }
    case OP_ST_SHT: {                                       /* E7h SSss: 00xx LO, 10x% [rnd]HI, 11u% saturated HI */
        int n = clamp_shift((int16_t)R.t[d]), op = (B(2) >> 2) & 3;
        e = SMEM();
        if (op == 0) {
            x = ac_val(s, sd);
            ea_write(s, e, (uint16_t)(n >= 0 ? (uint64_t)x << n : (uint64_t)(x >> (-n))));
        } else {
            ea_write(s, e, hi_store(s, sd, n, op == 3 && (B(2) & 2), B(2) & 1, op == 3));
        }
        break;
    }
    case OP_ST_SAT_SHW:                                     /* FAh uxSHIFTW SSxxx1x% */
        e = SMEM();
        ea_write(s, e, hi_store(s, B(3) >> 6, shiftw(B(2)), B(2) >> 7, B(3) & 1, 1));
        break;
    case OP_ST_SATDBL: {
        e = LMEM();
        st32(s, e.addr, (uint32_t)((B(2) & 2) ? sat_to((int64_t)R.ac[d], 0, 0xFFFFFFFFll)
                                             : sat_to(ac_val(s, d), -0x80000000ll, 0x7FFFFFFFll)));
        break;
    }
    case OP_ST_DUAL_SH1: {
        e = LMEM();
        uint32_t a = (uint32_t)R.ac[d], sx = ST1(ST1_SXMD) ? a & 0x80008000u : 0;
        st32(s, e.addr, ((a >> 1) & 0x7FFF7FFFu) | sx);
        break;
    }
    case OP_ST_PAIR: {                                      /* 1110 HI, 1111 LO of ACx and AC(x+1) */
        int sh = (B(2) & 1) ? 0 : 16;
        e = LMEM();
        st32(s, e.addr, ((uint32_t)(uint16_t)(R.ac[d] >> sh) << 16) | (uint16_t)(R.ac[(d + 1) & 3] >> sh));
        break;
    }
    case OP_LD_PAIR: {                                      /* 101x HI, 110x LO */
        int hi = ((B(2) >> 1) & 7) == 5;
        e = LMEM();
        uint32_t l = ld32(s, e.addr);
        R.ac[d] = m40(d_ext16(s, (uint16_t)(l >> 16)) * (hi ? 65536 : 1));
        R.ac[(d + 1) & 3] = m40(d_ext16(s, (uint16_t)l) * (hi ? 65536 : 1));
        break;
    }
    case OP_SUB_LMEM_R: {                                   /* ACy = dbl(Lmem) - ACx */
        e = LMEM();
        uint32_t l = ld32(s, e.addr);
        R.ac[d] = d_addsub(s, d, ST1(ST1_SXMD) ? (int64_t)(int32_t)l : (int64_t)l, ac_val(s, sd), 1);
        break;
    }
    case OP_CMEM_MOV: {                                     /* EFh opmm */
        int op = (B(2) >> 2) & 3;
        e = op >= 2 ? LMEM() : SMEM();
        uint32_t ca = cmem_ea(s, B(2) & 3, op >= 2 ? 2 : 1);
        switch (op) {
        case 0: ea_write(s, e, rd16(s, ca)); break;
        case 1: wr16(s, ca, ea_read(s, e)); break;
        case 2: st32(s, e.addr, ld32(s, ca)); break;
        case 3: st32(s, ca, ld32(s, e.addr)); break;
        }
        break;
    }
    default:
        return 0;
    }
    return 1;
}

/* the video extensions: ACy = copr(k8, ACx[, memory]) [:: dbl(Lmem) = ACz], ACz as it was before */
static void exec_copr1(C55x *s, const C55xInsn *in, uint32_t pc, const C55xHweInsn *hw)
{
    C55xHweInsn h = *hw;
    uint32_t load = 0, store = 0;
    uint64_t res = 0, old;

    old = R.ac[h.st];
    switch (h.kind) {
    case HWE_LOAD_XY: {
        uint32_t x, y;
        xy_pair(s, h.x, h.y, 1, &x, &y);
        load = (uint32_t)rd16(s, x) << 16;
        load |= rd16(s, y);
        break;
    }
    case HWE_ME: {
        uint32_t x, y;
        uint64_t ac[2] = { R.ac[h.src], R.ac[h.dst] };
        xy_pair(s, h.x, h.y, 1, &x, &y);
        uint16_t c = rd16(s, cmem_ea(s, h.cm, 1));
        uint16_t xv = rd16(s, x), yv = rd16(s, y);
        s->effects++;
        if (!c55x_hwe_me(&s->hwe, h.k8, ac, xv, yv, c)) {
            trap(s, pc, in, "a function of the video extensions that is not modelled");
            return;
        }
        R.ac[h.src] = ac[0];
        R.ac[h.dst] = ac[1];
        return;
    }
    case HWE_LOAD_LMEM: load = ld32(s, LMEM().addr); break;
    case HWE_LOAD_STORE: {
        uint32_t x;
        xy_pair(s, h.x, h.y, 2, &x, &store);
        load = ld32(s, x);
        break;
    }
    }
    s->effects++;
    if (!c55x_hwe_op(&s->hwe, h.k8, R.ac[h.src], load, &res)) {
        trap(s, pc, in, "a function of the video extensions that is not modelled");
        return;
    }
    if (h.kind == HWE_STORE) {
        st32(s, LMEM().addr, (uint32_t)old);
    } else if (h.kind == HWE_LOAD_STORE) {
        st32(s, store, (uint32_t)old);
    }
    R.ac[h.dst] = res;
}

static void exec_copr(C55x *s, const C55xInsn *in, uint32_t pc)
{
    C55xHweInsn h;
    c55x_hwe_decode(in->b, in->len, &h);
    exec_copr1(s, in, pc, &h);
}

static void exec(C55x *s, const C55xInsn *in, uint32_t pc, uint32_t next)
{
    int f1, f2, dd, ss;
    Ea e;
    int64_t a, b;
    s->ea_xy = in->xy;
    switch (in->id) {
    case OP_COPR: exec_copr(s, in, pc); break;
    case OP_NOP:
    case OP_Q_MMAP: case OP_Q_PORTR: case OP_Q_PORTW: case OP_Q_LR: case OP_Q_CR:
        break;

    /* ---- branches: PC-relative offsets count from the next instruction [inferred; tested on the 770's DSP
     * image by tools/c55x/c55x_scan, see README] ---- */
    case OP_B_L7: jump(s, next + (int32_t)sxn(B(1) & 0x7f, 7)); break;
    case OP_B_L16: jump(s, next + (int16_t)K16AT(1)); break;
    case OP_B_P24: jump(s, ((uint32_t)B(1) << 16) | K16AT(2)); break;
    case OP_BCC_L4:
        if (cond(s, B(1) & 0x7f)) {
            jump(s, next + (uint32_t)(((B(0) & 7) << 1) | (B(1) >> 7)));  /* l4 unsigned [V table 6-2] */
        }
        break;
    case OP_BCC_L8: if (cond(s, B(1) & 0x7f)) { jump(s, next + (int8_t)B(2)); } break;
    case OP_BCC_L16: if (cond(s, B(1) & 0x7f)) { jump(s, next + (int16_t)K16AT(2)); } break;
    case OP_BCC_P24: if (cond(s, B(1) & 0x7f)) { jump(s, ((uint32_t)B(2) << 16) | K16AT(3)); } break;
    case OP_BCC_CMPK8: {
        f1 = B(1) >> 4;
        int cc = (B(1) >> 2) & 3, u = B(1) & 1;
        int64_t k = u ? (int64_t)B(2) : (int64_t)(int8_t)B(2);
        int64_t v;
        if (is_ac(f1)) {
            v = u ? (int64_t)(R.ac[f1] & (ST1(ST1_M40) ? M40MASK : 0xFFFFFFFFull)) : ac_test(s, f1);
        } else {
            v = u ? (int64_t)reg16(s, f1) : sx16(reg16(s, f1));
        }
        if (relop(v, k, cc)) {
            jump(s, next + (int8_t)B(3));
        }
        break;
    }
    case OP_BCC_ARN: {
        /* "BCC L16, ARn_mod != #0": ARn is tested after a premodification (*+ARn, *-ARn, *+ARn(#K16)), before a
         * postmodification [V spru374 BCC ARn_mod] */
        uint16_t v = R.ar[B(1) >> 5];
        int mode = (B(1) >> 1) & 15;
        (void)SMEM();
        if (mode == 7 || ((mode == 12 || mode == 13) && !(R.st2 & ST2_ARMS))) {
            v = R.ar[B(1) >> 5];
        }
        if (v != 0) {
            jump(s, next + (int16_t)K16AT(2));
        }
        break;
    }
    case OP_B_AC: jump(s, (uint32_t)R.ac[B(1) & 3] & 0xFFFFFF); break;
    case OP_CALL_L16: do_call(s, next + (int16_t)K16AT(1), next); break;
    case OP_CALL_P24: do_call(s, ((uint32_t)B(1) << 16) | K16AT(2), next); break;
    case OP_CALL_AC: do_call(s, (uint32_t)R.ac[B(1) & 3] & 0xFFFFFF, next); break;
    case OP_CALLCC_L16: if (cond(s, B(1) & 0x7f)) { do_call(s, next + (int16_t)K16AT(2), next); } break;
    case OP_CALLCC_P24: if (cond(s, B(1) & 0x7f)) { do_call(s, ((uint32_t)B(2) << 16) | K16AT(3), next); } break;
    case OP_RET: do_ret(s); break;
    case OP_RETCC: if (cond(s, B(1) & 0x7f)) { do_ret(s); } break;
    case OP_RETI: do_reti(s); break;
    case OP_INTR: take_interrupt(s, B(1) & 0x1f, next); s->branched = 1; break;
    case OP_TRAP: {
        uint16_t st1 = R.st1;           /* TRAP: as INTR, INTM unchanged [inferred] */
        take_interrupt(s, B(1) & 0x1f, next);
        R.st1 = (uint16_t)((R.st1 & ~ST1_INTM) | (st1 & ST1_INTM));
        s->branched = 1;
        break;
    }
    case OP_IDLE: s->idle = 1; break;
    case OP_XCC: case OP_XCCPART:
        /* alone (96h/97h) or after a paralleled instruction (9Fh): conditions the next unit [V spru374 XCC] */
        if (!cond(s, B(1) & 0x7f)) {
            if (in->id == OP_XCC) {
                s->branched = 2;
            } else {
                s->xpart = 1;           /* the next step runs only the address phase */
            }
        }
        break;

    /* ---- repeats ---- */
    case OP_RPT_K8: R.rptc = B(1); R.rpt_on = 1; break;
    case OP_RPT_K16: R.rptc = K16AT(1); R.rpt_on = 1; break;
    case OP_RPT_CSR: R.rptc = R.csr; R.rpt_on = 1; break;
    case OP_RPTB:
        /* pmad = address of the last instruction of the loop; unsigned offset from the next instruction
         * [inferred; see README scan] */
        start_rptb(s, next, next + K16AT(1));
        break;
    case OP_RPTBLOCAL: start_rptb(s, next, next + (B(1) & 0x7f)); break;

    /* ---- register moves and A-unit arithmetic ---- */
    case OP_MOV_RR:
        f1 = B(1) >> 4, f2 = B(1) & 15;
        if (is_ac(f2)) {
            R.ac[f2] = d_result(s, f2, dsrc(s, f1));    /* a move saturates and reports overflow [V spru374 MOV] */
        } else {
            set_reg16(s, f2, reg16(s, f1));
        }
        break;
    case OP_MOV_K4: set_reg16(s, B(1) & 15, B(1) >> 4); break;
    case OP_MOV_NK4: set_reg16(s, B(1) & 15, (uint16_t)-(int)(B(1) >> 4)); break;
    case OP_MOV_K16_DST: set_reg16(s, B(3) >> 4, K16AT(1)); break;
    case OP_AMOV_D16: set_reg16(s, B(3) >> 4, K16AT(1)); break;
    case OP_ADD_RR: case OP_SUB_RR: case OP_ADD_K4: case OP_SUB_K4: {
        int sub = in->id == OP_SUB_RR || in->id == OP_SUB_K4;
        int k4 = in->id == OP_ADD_K4 || in->id == OP_SUB_K4;
        f1 = B(1) >> 4, f2 = B(1) & 15;
        if (is_ac(f2)) {
            b = k4 ? (int64_t)f1 : dsrc(s, f1);
            R.ac[f2] = d_addsub(s, f2, ac_val(s, f2), b, sub);
        } else {
            int32_t x = (int32_t)sx16(reg16(s, f2)), y = k4 ? f1 : (int32_t)sx16(reg16(s, f1));
            set_reg16(s, f2, a_result(s, sub ? x - y : x + y));
        }
        break;
    }
    case OP_ADD_K16: case OP_SUB_K16: {
        int sub = in->id == OP_SUB_K16;
        f2 = B(3) >> 4, f1 = B(3) & 15;
        if (is_ac(f2)) {
            R.ac[f2] = d_addsub(s, f2, dsrc(s, f1), d_ext16(s, K16AT(1)), sub);
        } else {
            int32_t x = (int32_t)sx16(reg16(s, f1)), y = (int16_t)K16AT(1);
            set_reg16(s, f2, a_result(s, sub ? x - y : x + y));
        }
        break;
    }
    case OP_AND_RR: case OP_OR_RR: case OP_XOR_RR: {
        int kind = in->id - OP_AND_RR;
        f1 = B(1) >> 4, f2 = B(1) & 15;
        if (is_ac(f2)) {
            logic40(s, f2, R.ac[f2], is_ac(f1) ? R.ac[f1] : reg16(s, f1), kind);
        } else {
            set_reg16(s, f2, logic16(reg16(s, f2), reg16(s, f1), kind));
        }
        break;
    }
    case OP_AND_K8: case OP_OR_K8: case OP_XOR_K8: case OP_AND_K16: case OP_OR_K16: case OP_XOR_K16: {
        int k8 = in->id <= OP_XOR_K8;
        int kind = k8 ? in->id - OP_AND_K8 : in->id - OP_AND_K16;
        uint8_t regs = k8 ? B(2) : B(3);
        uint16_t k = k8 ? B(1) : K16AT(1);
        f2 = regs >> 4, f1 = regs & 15;
        if (is_ac(f2)) {
            logic40(s, f2, is_ac(f1) ? R.ac[f1] : reg16(s, f1), k, kind);
        } else {
            set_reg16(s, f2, logic16(reg16(s, f1), k, kind));
        }
        break;
    }
    case OP_MAX: case OP_MIN: {
        f1 = B(1) >> 4, f2 = B(1) & 15;
        if (is_ac(f2)) {
            a = ac_test(s, f2), b = is_ac(f1) ? ac_test(s, f1) : d_ext16(s, reg16(s, f1));
            int take = in->id == OP_MAX ? b > a : b < a;
            set_bit16(&R.st0, ST0_CARRY, !take);        /* [inferred: CARRY = dst kept] */
            if (take) {     /* the whole 40-bit source, though bits 31-0 are compared [V spru374 MAX/MIN step2] */
                R.ac[f2] = is_ac(f1) ? R.ac[f1] : m40(b);
            }
        } else {
            int16_t x = (int16_t)reg16(s, f2), y = (int16_t)reg16(s, f1);
            if (in->id == OP_MAX ? y > x : y < x) {
                set_reg16(s, f2, (uint16_t)y);
            }
        }
        break;
    }
    case OP_ABS: case OP_NEG: case OP_NOT: {
        f1 = B(1) >> 4, f2 = B(1) & 15;
        if (is_ac(f2)) {
            if (in->id == OP_NOT) {     /* a TAx source is zero-extended [V spru374 NOT] */
                R.ac[f2] = m40(~(int64_t)(is_ac(f1) ? R.ac[f1] : reg16(s, f1)));
            } else {
                /* ABS takes the sign at bit 31 or 39 (M40); CARRY = the result is 0 [V spru374 ABS, NEG] */
                a = dsrc(s, f1);
                int neg = in->id == OP_NEG || (is_ac(f1) ? (R.ac[f1] >> (ST1(ST1_M40) ? 39 : 31)) & 1 : a < 0);
                R.ac[f2] = d_result(s, f2, neg ? -a : a);
                set_bit16(&R.st0, ST0_CARRY, R.ac[f2] == 0);
            }
        } else {
            int32_t x = (int16_t)reg16(s, f1);
            set_reg16(s, f2, in->id == OP_NOT ? (uint16_t)~x : a_result(s, (in->id == OP_NEG || x < 0) ? -x : x));
        }
        break;
    }
    case OP_AMOV_XAC: {
        int a = B(1) >> 4, d = B(2) >> 4;
        uint32_t v;
        if (a & 8) {
            v = ((uint32_t)R.arh[a & 7] << 16) | R.ar[a & 7];
        } else if (a == 7) {
            v = ((uint32_t)R.cdph << 16) | R.cdp;
        } else {
            trap(s, pc, in, "AMOV XAC: register code not modelled");
            break;
        }
        if (d & 8) {
            R.arh[d & 7] = (v >> 16) & 0x7f;
            R.ar[d & 7] = v;
        } else if (d == 7) {
            R.cdph = (v >> 16) & 0x7f;
            R.cdp = v;
        } else {
            trap(s, pc, in, "AMOV XAC: register code not modelled");
        }
        break;
    }
    case OP_AADD_XAC: case OP_ASUB_XAC: {       /* always linear [doubt: the ARnLC bits] */
        int a = B(1) >> 4, d = B(2) >> 4;
        uint32_t v = get_xa(s, a);
        set_xa(s, d, (get_xa(s, d) + (in->id == OP_AADD_XAC ? v : -v)) & 0x7fffff);
        break;
    }
    case OP_AADD_RR: case OP_ASUB_RR: case OP_AMOV_RR: {
        f1 = B(1) >> 4, f2 = B(2) >> 4;
        uint16_t x = reg16(s, f2), y = reg16(s, f1);
        set_reg16(s, f2, in->id == OP_AMOV_RR ? y : ta_add(s, f2, x, in->id == OP_AADD_RR ? (int16_t)y : -(int16_t)y));
        break;
    }
    case OP_AADD_P8: case OP_ASUB_P8: case OP_AMOV_P8: {
        f2 = B(2) >> 4;
        uint16_t x = reg16(s, f2), p = B(1);
        set_reg16(s, f2, in->id == OP_AMOV_P8 ? p : ta_add(s, f2, x, in->id == OP_AADD_P8 ? p : -(int32_t)p));
        break;
    }
    case OP_AADD_K8_SP:
        R.sp = (uint16_t)(R.sp + (int8_t)B(1));
        if (s->stack_mode == 2) {
            R.ssp = (uint16_t)(R.ssp + (int8_t)B(1));
        }
        break;
    case OP_MOV_K7_DPH: R.dph = (uint8_t)(((B(1) & 7) << 4) | (B(2) >> 4)); break;
    case OP_MOV_K9_PDP: R.pdp = (uint16_t)(((B(1) & 0x1f) << 4) | (B(2) >> 4)); break;
    case OP_MOV_K12: {
        uint16_t k = (uint16_t)((B(1) << 4) | (B(2) >> 4));
        switch (B(2) & 15) {
        case 4: R.bk03 = k; break;
        case 5: R.bk47 = k; break;
        case 6: R.bkc = k; break;
        case 8: R.csr = k; break;
        case 9: R.brc0 = k; break;
        case 10: R.brc1 = k; R.brs1 = k; break;     /* BRS1 loaded too [inferred] */
        }
        break;
    }
    case OP_MOV_K16_X: {
        uint16_t k = K16AT(1);
        uint16_t *dst[9] = { &R.dp, &R.ssp, &R.cdp, &R.bsa01, &R.bsa23, &R.bsa45, &R.bsa67, &R.bsac, &R.sp };
        int sel = (B(3) >> 1) & 15;
        if (sel < 9) {
            *dst[sel] = k;
        }
        break;
    }
    case OP_MOV_HI_TA: set_reg16(s, B(1) & 15, (uint16_t)(R.ac[(B(1) >> 4) & 3] >> 16)); break;
    case OP_MOV_TA_HI: {
        int acx = B(1) & 3;
        a = d_ext16(s, reg16(s, B(1) >> 4)) * 65536;
        R.ac[acx] = m40(a);                     /* the low half becomes 0 [verified: cl55 4.4.1 compiles (long)a << 16 to
                                                 * this alone; the 770's DSP kernel ORs a low word in after it] */
        break;
    }
    case OP_MOV_SPEC_TA: {
        const uint16_t vals[8] = { R.sp, R.ssp, R.cdp, 0, R.brc0, R.brc1, R.rptc, 0 };
        set_reg16(s, B(1) & 15, vals[(B(1) >> 4) & 7]);
        break;
    }
    case OP_MOV_TA_SPEC: {
        uint16_t v = reg16(s, B(1) >> 4);
        switch (B(1) & 15) {
        case 8: R.sp = v; break;
        case 9: R.ssp = v; break;
        case 10: R.cdp = v; break;
        case 12: R.csr = v; break;
        case 13: R.brc1 = R.brs1 = v; break;     /* BRS1 too [V spru374 MOV TAx, BRC1] */
        case 14: R.brc0 = v; break;
        }
        break;
    }
    case OP_MOV_XSRC: set_xa(s, B(1) & 15, get_xa(s, B(1) >> 4)); break;
    case OP_SWAP: {
        int k = B(1) & 0x3f;
        uint16_t t;
        uint64_t u;
        switch (k) {
        case 0x00: u = R.ac[0]; R.ac[0] = R.ac[2]; R.ac[2] = u; break;
        case 0x01: u = R.ac[1]; R.ac[1] = R.ac[3]; R.ac[3] = u; break;
        case 0x04: t = R.t[0]; R.t[0] = R.t[2]; R.t[2] = t; break;
        case 0x05: t = R.t[1]; R.t[1] = R.t[3]; R.t[3] = t; break;
        case 0x08: t = R.ar[0]; R.ar[0] = R.ar[2]; R.ar[2] = t; break;
        case 0x09: t = R.ar[1]; R.ar[1] = R.ar[3]; R.ar[3] = t; break;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F:
            t = R.ar[4 + (k & 3)]; R.ar[4 + (k & 3)] = R.t[k & 3]; R.t[k & 3] = t; break;
        case 0x38: t = R.ar[0]; R.ar[0] = R.ar[1]; R.ar[1] = t; break;
        case 0x10:                                                      /* SWAPP: register pairs, SWAP4: four */
            for (int i = 0; i < 2; i++) {
                u = R.ac[i]; R.ac[i] = R.ac[i + 2]; R.ac[i + 2] = u;
            }
            break;
        case 0x14: case 0x18: {
            uint16_t *p = k == 0x14 ? R.t : R.ar;
            for (int i = 0; i < 2; i++) {
                t = p[i]; p[i] = p[i + 2]; p[i + 2] = t;
            }
            break;
        }
        case 0x1C: case 0x1E: case 0x2C:
            for (int i = k & 2; i < (k == 0x2C ? 4 : (k & 2) + 2); i++) {
                t = R.ar[4 + i]; R.ar[4 + i] = R.t[i]; R.t[i] = t;
            }
            break;
        default: trap(s, pc, in, "SWAP variant not modelled"); break;
        }
        break;
    }
    case OP_BITST: {
        uint16_t *st[4] = { &R.st0, &R.st1, &R.st2, &R.st3 };
        set_bit16(st[(B(1) >> 1) & 3], (uint16_t)(1u << (B(1) >> 4)), B(1) & 1);
        s->brk |= (B(1) & 6) != 0;      /* not ST0: the recompiled code was made for the old ones */
        R.st3 &= ~ST3_CACLR;    /* no cache model: a flush completes at once (DSP/BIOS's _init_icache polls the bit) */
        break;
    }

    /* ---- stack ---- */
    case OP_PSH1: push_sp(s, reg16(s, B(1) >> 4)); break;
    case OP_POP1: pop_reg16(s, B(1) >> 4); break;
    case OP_PSH2: push_sp(s, reg16(s, B(1) & 15)); push_sp(s, reg16(s, B(1) >> 4)); break;  /* [inferred order] */
    case OP_POP2: pop_reg16(s, B(1) >> 4); pop_reg16(s, B(1) & 15); break;
    case OP_PSHDBL_AC: {
        uint32_t v = (uint32_t)R.ac[(B(1) >> 4) & 3];
        push_sp(s, (uint16_t)v);
        push_sp(s, (uint16_t)(v >> 16));       /* MSW at the lower address [inferred] */
        break;
    }
    case OP_POPDBL_AC: {
        uint32_t hi = pop_sp(s), lo = pop_sp(s), v = (hi << 16) | lo;
        uint64_t *ac = &R.ac[(B(1) >> 4) & 3];
        *ac = (*ac & ~0xFFFFFFFFull) | v;       /* the guard bits stay [V spru374 POP dbl] */
        break;
    }
    case OP_PSH_SMEM: e = SMEM(); push_sp(s, ea_read(s, e)); break;
    case OP_POP_SMEM: { uint16_t v = pop_sp(s); e = SMEM(); ea_write(s, e, v); break; }
    case OP_PSH_LMEM: {
        e = LMEM();
        uint32_t v = ld32(s, e.addr);
        push_sp(s, (uint16_t)v);
        push_sp(s, (uint16_t)(v >> 16));
        break;
    }
    case OP_POP_LMEM: {
        uint32_t hi = pop_sp(s), lo = pop_sp(s);
        e = LMEM();
        st32(s, e.addr, (hi << 16) | lo);
        break;
    }

    case OP_PSHBOTH: {
        /* low 16 bits to the data stack, bits 31-16 to the system stack [inferred] */
        uint32_t v = get_xa(s, (B(1) >> 4) & 15);
        if (((B(1) >> 4) & 15) < 4) {
            v = (uint32_t)R.ac[(B(1) >> 4) & 3];
        }
        push_sp(s, (uint16_t)v);
        push_ssp(s, (uint16_t)(v >> 16));
        break;
    }
    case OP_POPBOTH: {
        int xd = (B(1) >> 4) & 15;
        uint32_t lo = pop_sp(s), hi = pop_ssp(s), v = (hi << 16) | lo;
        if (xd < 4) {
            R.ac[xd] = (R.ac[xd] & ~0xFFFFFFFFull) | v;     /* the guard bits stay [V spru374 POPBOTH] */
        } else {
            set_xa(s, xd, v);
        }
        break;
    }

    /* ---- accumulator shifts and constants ---- */
    case OP_ACC_SHIFTW: {
        dd = B(1) >> 6, ss = (B(1) >> 4) & 3;
        int sub = B(1) & 15, n = shiftw(B(2));
        switch (sub) {
        case 0: case 1: case 2: logic40(s, dd, R.ac[dd], sftl(s, R.ac[ss], n), sub); break;  /* [inferred] */
        case 3: case 4:
            R.ac[dd] = d_addsub(s, dd, ac_val(s, dd), sx40(sfts(s, -1, ac_val(s, ss), n)), sub == 4);
            break;
        case 5: R.ac[dd] = sfts(s, dd, ac_val(s, ss), n); break;
        case 7: R.ac[dd] = sftl_c(s, R.ac[ss], n); break;
        }
        break;
    }
    case OP_SFTS_T: case OP_SFTL_T: {
        dd = B(1) >> 6, ss = (B(1) >> 4) & 3;
        int n = clamp_shift((int16_t)R.t[(B(1) >> 2) & 3]);
        R.ac[dd] = in->id == OP_SFTS_T ? sfts(s, dd, ac_val(s, ss), n) : sftl_c(s, R.ac[ss], n);
        break;
    }
    case OP_SFTS_1: {
        f2 = B(1) & 15;
        int left = (B(1) >> 4) & 1;
        if (is_ac(f2)) {
            R.ac[f2] = sfts(s, f2, ac_val(s, f2), left ? 1 : -1);
        } else {
            int32_t x = (int16_t)reg16(s, f2);
            set_reg16(s, f2, left ? a_result(s, x * 2) : (uint16_t)(x >> 1));
        }
        break;
    }
    case OP_SFTL_1: {
        f2 = B(1) >> 4;
        int right = B(1) & 1;
        if (is_ac(f2)) {
            R.ac[f2] = sftl_c(s, R.ac[f2], right ? -1 : 1);
        } else {
            uint16_t x = reg16(s, f2);
            shift_carry(s, x, right ? -1 : 1, 16);
            set_reg16(s, f2, right ? (uint16_t)(x >> 1) : (uint16_t)(x << 1));
        }
        break;
    }
    case OP_ADD_SHT: case OP_SUB_SHT: {
        dd = B(1) >> 6, ss = (B(1) >> 4) & 3;
        int n = clamp_shift((int16_t)R.t[(B(1) >> 2) & 3]);
        R.ac[dd] = d_addsub(s, dd, ac_val(s, dd), sx40(sfts(s, -1, ac_val(s, ss), n)), in->id == OP_SUB_SHT);
        break;
    }
    case OP_K16SHFT: {
        ss = B(3) >> 6, dd = (B(3) >> 4) & 3;
        int sh = B(3) & 15, op = B(0) & 7;
        if (op <= 1 || op == 5) {
            int64_t k = (int64_t)(int16_t)K16AT(1) * ((int64_t)1 << sh);
            R.ac[dd] = op == 5 ? m40(k) : d_addsub(s, dd, ac_val(s, ss), k, op == 1);
        } else {
            logic40(s, dd, R.ac[ss], (uint64_t)K16AT(1) << sh, op - 2);
        }
        break;
    }
    case OP_K16_16: {
        ss = B(3) >> 6, dd = (B(3) >> 4) & 3;
        int op = (B(3) >> 1) & 7;
        int64_t k = (int64_t)(int16_t)K16AT(1) * 65536;
        switch (op) {
        case 0: case 1: R.ac[dd] = d_addsub_x(s, dd, ac_val(s, ss), k, op, 1); break;
        case 2: case 3: case 4: logic40(s, dd, R.ac[ss], (uint64_t)K16AT(1) << 16, op - 2); break;
        case 5: R.ac[dd] = m40(k); break;
        }
        break;
    }
    case OP_ROUND: case OP_SAT: {
        dd = B(1) >> 6, ss = (B(1) >> 4) & 3;
        a = ac_val(s, ss);
        if (in->id == OP_ROUND || (B(1) & 1)) {
            a = rnd(s, a);
        }
        if (in->id == OP_SAT) {
            /* SAT: to 32 bits whatever SATD/M40 say [inferred] */
            uint16_t st1 = R.st1;
            R.st1 = (uint16_t)((R.st1 | ST1_SATD) & ~ST1_M40);
            R.ac[dd] = d_result(s, dd, a);
            if (B(1) & 1) {
                R.ac[dd] &= ~0xffffull;         /* SATR clears them after the saturation too [V SPRU374G SATR example] */
            }
            R.st1 = st1;
        } else {
            R.ac[dd] = d_result(s, dd, a);
        }
        break;
    }

    /* ---- multiply ---- */
    case OP_MPY_AC: case OP_MPY_T: case OP_MAC_T: case OP_MAC_T2: {
        dd = B(1) >> 6, ss = (B(1) >> 4) & 3;
        int tx = (B(1) >> 2) & 3, r = B(1) & 1;
        int64_t tv = sx16(R.t[tx]);
        if (in->id == OP_MPY_AC) {                                                     /* ACy = ACy*ACx */
            R.ac[dd] = mac_result(s, dd, 0, mul17(s, ac_hi17(s, dd), ac_hi17(s, ss)), 0, r);
        } else if (in->id == OP_MPY_T) {                                               /* ACy = ACx*Tx */
            R.ac[dd] = mac_result(s, dd, 0, mul17(s, ac_hi17(s, ss), tv), 0, r);
        } else if (in->id == OP_MAC_T) {                                               /* ACy += ACx*Tx */
            R.ac[dd] = mac_result(s, dd, ac_val(s, dd), mul17(s, ac_hi17(s, ss), tv), 0, r);
        } else {                                                                       /* ACy = ACy*Tx + ACx */
            R.ac[dd] = mac_result(s, dd, ac_val(s, ss), mul17(s, ac_hi17(s, dd), tv), 0, r);
        }
        break;
    }
    case OP_MPYK8: case OP_MACK8: case OP_MPYK16: case OP_MACK16: {
        int k16 = in->id == OP_MPYK16 || in->id == OP_MACK16;
        uint8_t m = k16 ? B(3) : B(2);
        int64_t k = k16 ? (int16_t)K16AT(1) : (int8_t)B(1);
        ss = m >> 6, dd = (m >> 4) & 3;
        int tx = (m >> 2) & 3, r = m & 1;
        if (in->id == OP_MPYK8 || in->id == OP_MPYK16) {
            R.ac[dd] = mac_result(s, dd, 0, mul17(s, ac_hi17(s, ss), k), 0, r);
        } else {
            R.ac[dd] = mac_result(s, dd, ac_val(s, ss), mul17(s, sx16(R.t[tx]), k), 0, r);
        }
        break;
    }
    case OP_BITMEM: {
        /* E3h: BTSTSET/BTSTCLR/BTSTNOT k4, Smem, TCx (TCx = the old bit, then set/clear/toggle it) and
         * BSET/BCLR/BNOT src, Smem (bit src[3:0]) [inferred bit number: low 4 bits, as BTST src, Smem] */
        uint8_t m = B(2);
        e = SMEM();
        uint16_t v = ea_read(s, e), bit, nv;
        int kind;
        if ((m & 0x0c) == 0x0c) {
            bit = (uint16_t)(1u << (reg16(s, m >> 4) & 15));
            kind = (m & 3) == 0 ? 0 : (m & 3) == 1 ? 1 : 2;
        } else {
            bit = (uint16_t)(1u << (m >> 4));
            kind = (m >> 2) & 3;
            set_bit16(&R.st0, ((m >> 1) & 1) ? ST0_TC2 : ST0_TC1, (v & bit) != 0);
        }
        nv = kind == 0 ? (v | bit) : kind == 1 ? (v & ~bit) : (v ^ bit);
        ea_write(s, e, nv);
        break;
    }
    case OP_EXP: {
        /* EXP ACx, Tx: Tx = leading redundant sign bits of the 40-bit ACx minus 8; 0 for ACx = 0 [inferred zero case;
         * the rest checked against DSP/BIOS's SWI_F_run, which takes ABS(EXP - 30) as the top bit number] */
        int64_t v = sx40(R.ac[(B(1) >> 4) & 3]);
        int n = 0;
        if (v != 0) {
            int sign = (v >> 39) & 1;
            for (int b = 38; b >= 0 && (((v >> b) & 1) == sign); b--) {
                n++;
            }
            n -= 8;
        }
        R.t[(B(2) >> 4) & 3] = (uint16_t)n;
        break;
    }
    case OP_MPYMK: {
        /* MPYMK[R] [T3 = ]Smem, K8, ACx / MACMK[R] [T3 = ]Smem, K8, [ACx,] ACy: byte 3 = SSDD x op U % */
        uint8_t m = B(3);
        int mac = (m >> 2) & 1, upd = (m >> 1) & 1, r = m & 1;
        ss = m >> 6, dd = (m >> 4) & 3;
        e = SMEM();
        uint16_t v = ea_read(s, e);
        if (upd) {
            R.t[3] = v;
        }
        int64_t p = mul17(s, sx16(v), (int8_t)B(2));
        R.ac[dd] = mac_result(s, dd, mac ? ac_val(s, ss) : 0, p, 0, r);
        break;
    }
    case OP_MPYM_SMEM_AC: case OP_MPYM_T: case OP_MACM_T: case OP_MASM_T: {
        uint8_t m = B(2);
        int upd = m >> 7, r = (m >> 6) & 1;
        dd = (m >> 4) & 3;
        e = SMEM();
        uint16_t v = ea_read(s, e);
        if (in->id == OP_MPYM_SMEM_AC) {
            R.ac[dd] = mac_result(s, dd, 0, mul17(s, sx16(v), ac_hi17(s, m & 3)), 0, r);
        } else if (in->id == OP_MPYM_T) {
            /* [U]: both operands unsigned [V spru374 MPYM[U] page] */
            int u = (m >> 3) & 1;
            R.ac[dd] = mac_result(s, dd, 0, mul17(s, u ? (int64_t)v : sx16(v),
                                                  u ? (int64_t)R.t[m & 3] : sx16(R.t[m & 3])), 0, r);
        } else {
            R.ac[dd] = mac_result(s, dd, ac_val(s, m & 3), mul17(s, sx16(v), sx16(R.t[(m >> 2) & 3])),
                                  in->id == OP_MASM_T, r);
        }
        if (upd) {
            R.t[3] = v;                     /* last: Tx may be T3 itself, and it is the old one that is multiplied */
        }
        break;
    }
    case OP_MPYM_XY: case OP_MACM_XY: {
        uint32_t xa, ya;
        xy_pair(s, B(1) >> 2, (B(1) & 3) << 4 | B(2) >> 4, 1, &xa, &ya);
        uint8_t m = B(3);
        int g = (m >> 4) & 1, ux = (m >> 3) & 1, uy = (m >> 2) & 1, upd = (m >> 1) & 1, r = m & 1;
        uint16_t xv = rd16(s, xa), yv = rd16(s, ya);
        dd = B(2) & 3, ss = (B(2) >> 2) & 3;
        if (upd) {
            R.t[3] = xv;
        }
        uint16_t st1 = R.st1;
        if (g) {
            R.st1 |= ST1_M40;                       /* "40": M40 locally 1 [V table 6-2 g] */
        }
        int64_t p = mul17(s, ux ? (int64_t)xv : sx16(xv), uy ? (int64_t)yv : sx16(yv));
        int op = m >> 5;                            /* 0 MPYM, 1 MACM, 2 MACM ACx >> #16, 3 MASM */
        R.ac[dd] = mac_result(s, dd, op == 0 ? 0 : op == 2 ? ac_val(s, ss) >> 16 : ac_val(s, ss), p, op == 3, r);
        R.st1 = (uint16_t)((R.st1 & ~ST1_M40) | (st1 & ST1_M40));
        break;
    }

    /* ---- Xmem/Ymem moves ---- */
    case OP_MOV_XY: case OP_MOV_DBLXY: case OP_ADD_XY: case OP_SUB_XY: case OP_MOV_XY_AC: {
        int dbl = in->id == OP_MOV_DBLXY;
        uint32_t xa, ya;
        xy_pair(s, B(1) >> 2, (B(1) & 3) << 4 | B(2) >> 4, dbl ? 2 : 1, &xa, &ya);
        dd = B(2) & 3;
        if (in->id == OP_MOV_XY) {
            wr16(s, ya, rd16(s, xa));
        } else if (dbl) {
            st32(s, ya, ld32(s, xa));
        } else if (in->id == OP_MOV_XY_AC) {
            /* LO(ACx) = Xmem, HI(ACx) = Ymem [doubt: which operand is which half] */
            R.ac[dd] = m40((int64_t)(int16_t)rd16(s, ya) * 65536 + rd16(s, xa));
        } else {
            a = (int64_t)(int16_t)rd16(s, xa) * 65536;
            b = (int64_t)(int16_t)rd16(s, ya) * 65536;
            R.ac[dd] = d_addsub(s, dd, a, b, in->id == OP_SUB_XY);
        }
        break;
    }

    /* ---- Smem ---- */
    case OP_MOV_SMEM_DST: e = SMEM(); set_reg16(s, B(0) & 15, ea_read(s, e)); break;
    case OP_MOV_SMEM16_AC: e = SMEM(); R.ac[B(0) & 3] = m40(d_ext16(s, ea_read(s, e)) * 65536); break;
    case OP_MOV_SMEM_AC_U: {
        e = SMEM();
        uint16_t v = ea_read(s, e);
        R.ac[(B(2) >> 4) & 3] = m40((B(2) & 1) ? (int64_t)v : d_ext16(s, v));
        break;
    }
    case OP_SMEM_SHIFTW: {
        e = SMEM();
        uint16_t v = ea_read(s, e);
        int u = B(2) >> 7, n = shiftw(B(2));
        ss = B(3) >> 6, dd = (B(3) >> 4) & 3;
        int op = (B(3) >> 2) & 3;
        int64_t x = u ? (int64_t)v : d_ext16(s, v);
        x = n >= 0 ? x * ((int64_t)1 << n) : x >> (-n);
        R.ac[dd] = op == 2 ? m40(x) : d_addsub(s, dd, ac_val(s, ss), x, op == 1);
        break;
    }
    case OP_AMAR_SMEM: (void)SMEM(); break;
    case OP_AMAR_XA: e = SMEM(); set_xa(s, B(2) >> 4, e.addr); break;      /* XAdst = the address [inferred] */
    case OP_MOV_HI_SMEM: e = SMEM(); ea_write(s, e, (uint16_t)(R.ac[B(0) & 3] >> 16)); break;
    case OP_MOV_SRC_SMEM: e = SMEM(); ea_write(s, e, reg16(s, B(0) & 15)); break;
    case OP_MOV_K8_SMEM: e = SMEM(); ea_write(s, e, (uint16_t)(int16_t)(int8_t)B(2)); break;  /* sx [inferred] */
    case OP_MOV_K16_SMEM: e = SMEM(); ea_write(s, e, K16AT(2)); break;
    case OP_MOV_HI_AC_SMEM: {
        e = SMEM();
        ea_write(s, e, hi_store(s, B(2) >> 6, 0, (B(2) & 4) && (B(2) & 2), B(2) & 1, (B(2) & 4) != 0));
        break;
    }
    case OP_MOV_ACSHW_SMEM: case OP_MOV_HIACSHW_SMEM: {
        e = SMEM();
        int n = shiftw(B(2));
        a = ac_val(s, B(2) >> 6);
        a = n >= 0 ? a * ((int64_t)1 << n) : a >> (-n);
        ea_write(s, e, (uint16_t)(in->id == OP_MOV_HIACSHW_SMEM ? a >> 16 : a));
        break;
    }
    case OP_MOV_HI_ACSHW_SMEM: {
        e = SMEM();
        int n = shiftw(B(2));
        a = ac_val(s, B(3) >> 6);
        a = n >= 0 ? a * ((int64_t)1 << n) : a >> (-n);
        if (B(3) & 1) {
            a = rnd(s, a);
        }
        ea_write(s, e, (uint16_t)(a >> 16));
        break;
    }
    case OP_ADD_SMEM: case OP_SUB_SMEM: case OP_SUB_SMEM_R: {
        /* D7h "SUB Smem, [src,] dst": dst = src - Smem; D8h "SUB src, Smem, dst": dst = Smem - src [V spru374 SUB] */
        e = SMEM();
        uint16_t v = ea_read(s, e);
        int rev = in->id == OP_SUB_SMEM_R, sub = in->id != OP_ADD_SMEM;
        f2 = B(2) >> 4, f1 = B(2) & 15;
        if (is_ac(f2)) {
            a = dsrc(s, f1), b = d_ext16(s, v);
            R.ac[f2] = d_addsub(s, f2, rev ? b : a, rev ? a : b, sub);
        } else {
            int32_t x = (int16_t)reg16(s, f1), y = (int16_t)v;
            set_reg16(s, f2, a_result(s, rev ? y - x : sub ? x - y : x + y));
        }
        break;
    }
    case OP_AND_SMEM: case OP_OR_SMEM: case OP_XOR_SMEM: {
        e = SMEM();
        uint16_t v = ea_read(s, e);
        int kind = in->id - OP_AND_SMEM;
        f2 = B(2) >> 4, f1 = B(2) & 15;
        if (is_ac(f2)) {
            logic40(s, f2, is_ac(f1) ? R.ac[f1] : reg16(s, f1), v, kind);
        } else {
            set_reg16(s, f2, logic16(reg16(s, f1), v, kind));
        }
        break;
    }
    case OP_ADD_SMEM16: case OP_SUB_SMEM16: {
        e = SMEM();
        ss = B(2) >> 6, dd = (B(2) >> 4) & 3;
        R.ac[dd] = d_addsub_x(s, dd, ac_val(s, ss), d_ext16(s, ea_read(s, e)) * 65536, in->id == OP_SUB_SMEM16, 1);
        break;
    }
    case OP_ADD_SMEM_U: case OP_SUB_SMEM_U: {
        e = SMEM();
        uint16_t v = ea_read(s, e);
        ss = B(2) >> 6, dd = (B(2) >> 4) & 3;
        R.ac[dd] = d_addsub(s, dd, ac_val(s, ss), (B(2) & 1) ? (int64_t)v : d_ext16(s, v), in->id == OP_SUB_SMEM_U);
        break;
    }
    case OP_ADD_K16_SMEM: case OP_AND_K16_SMEM: case OP_OR_K16_SMEM: case OP_XOR_K16_SMEM: {
        e = SMEM();
        uint16_t v = ea_read(s, e), k = K16AT(2);
        uint16_t r = in->id == OP_ADD_K16_SMEM ? a_result(s, (int16_t)v + (int16_t)k)
                                               : logic16(v, k, in->id - OP_AND_K16_SMEM);
        ea_write(s, e, r);
        break;
    }
    case OP_CMP_SMEM_K16:
        e = SMEM();
        set_bit16(&R.st0, (B(0) & 1) ? ST0_TC2 : ST0_TC1, ea_read(s, e) == K16AT(2));
        break;
    case OP_BAND:
        e = SMEM();
        set_bit16(&R.st0, (B(0) & 1) ? ST0_TC2 : ST0_TC1, (ea_read(s, e) & K16AT(2)) != 0);
        break;
    case OP_BADDR: {
        /* BSET/BCLR/BNOT/BTST/BTSTP Baddr, src: a bit of a register. Baddr is the address the operand computes, not
         * memory: @#k is bit k [inferred: _init_wdt sets bit 0 with BSET @#00h,AR1], *ARn the low bits of ARn
         * (with its post-modification). TAx: bit Baddr[3:0]; ACx: bit Baddr[5:0] within 40 bits [inferred] */
        int n, op = (B(2) >> 1) & 7, f = B(2) >> 4;
        if (!(B(1) & 1)) {
            n = B(1) >> 1;
        } else {
            n = (int)(SMEM().addr & 0xffff);
        }
        if (f < 4) {
            n &= 63;
            if (n >= 40) {
                trap(s, pc, in, "Baddr beyond the 40-bit accumulator");
                break;
            }
            uint64_t m = 1ull << n, v = R.ac[f];
            switch (op) {
            case 0: R.ac[f] = v | m; break;
            case 1: R.ac[f] = v & ~m; break;
            case 3: R.ac[f] = v ^ m; break;
            case 2:
                set_bit16(&R.st0, ST0_TC1, (v >> n) & 1);
                set_bit16(&R.st0, ST0_TC2, n + 1 < 40 ? (v >> (n + 1)) & 1 : 0);
                break;
            default: set_bit16(&R.st0, (B(2) & 1) ? ST0_TC2 : ST0_TC1, (v >> n) & 1); break;
            }
        } else {
            n &= 15;
            uint16_t v = reg16(s, f), m = (uint16_t)(1u << n);
            switch (op) {
            case 0: set_reg16(s, f, v | m); break;
            case 1: set_reg16(s, f, v & ~m); break;
            case 3: set_reg16(s, f, v ^ m); break;
            case 2:
                set_bit16(&R.st0, ST0_TC1, (v >> n) & 1);
                set_bit16(&R.st0, ST0_TC2, n < 15 ? (v >> (n + 1)) & 1 : 0);
                break;
            default: set_bit16(&R.st0, (B(2) & 1) ? ST0_TC2 : ST0_TC1, (v >> n) & 1); break;
            }
        }
        break;
    }
    case OP_BTST_K4:
        e = SMEM();
        set_bit16(&R.st0, (B(2) & 1) ? ST0_TC2 : ST0_TC1, (ea_read(s, e) >> (B(2) >> 4)) & 1);
        break;
    case OP_BTST_SRC: {
        e = SMEM();
        int bit = reg16(s, B(2) >> 4) & 15;     /* [inferred: low 4 bits of src] */
        set_bit16(&R.st0, (B(2) & 1) ? ST0_TC2 : ST0_TC1, (ea_read(s, e) >> bit) & 1);
        break;
    }
    case OP_MOV_SMEM_REG: {
        e = SMEM();
        uint16_t v = ea_read(s, e);
        int sel = B(2) >> 4;
        if ((B(2) & 3) == 2) {
            uint16_t *d[16] = { &R.dp, &R.cdp, &R.bsa01, &R.bsa23, &R.bsa45, &R.bsa67, &R.bsac, &R.sp,
                                &R.ssp, &R.bk03, &R.bk47, &R.bkc, NULL, NULL, NULL, &R.pdp };
            if (sel == 12) {
                R.dph = v & 0x7f;
            } else if (sel == 13 || sel == 14) {
                /* main data page of AR0-AR5 / AR6-AR7: the high parts of these pointers, all at once [inferred: mpeg4.o
                 * loads MDP67 from the high word of a buffer's address, then AR6 with 16 bits; it saves XAR0 and XAR5
                 * around MDP05] */
                for (int n = sel == 13 ? 0 : 6; n < (sel == 13 ? 6 : 8); n++) {
                    R.arh[n] = v & 0x7f;
                }
            } else if (d[sel]) {
                *d[sel] = sel == 15 ? (v & 0x1ff) : v;
            }
        } else {
            uint16_t *d[8] = { &R.csr, &R.brc0, &R.brc1, &R.trn0, &R.trn1, NULL, NULL, NULL };
            if (d[sel & 7]) {
                *d[sel & 7] = v;
            }
            if ((sel & 7) == 2) {
                R.brs1 = v;
            }
        }
        break;
    }
    case OP_MOV_REG_SMEM: {
        e = SMEM();
        int sel = B(2) >> 4;
        uint16_t v;
        if (((B(2) >> 2) & 3) == 2) {
            const uint16_t vals[16] = { R.dp, R.cdp, R.bsa01, R.bsa23, R.bsa45, R.bsa67, R.bsac, R.sp,
                                        R.ssp, R.bk03, R.bk47, R.bkc, R.dph, 0, 0, R.pdp };
            v = vals[sel];
        } else {
            const uint16_t vals[8] = { R.csr, R.brc0, R.brc1, R.trn0, R.trn1, 0, 0, 0 };
            v = vals[sel & 7];
        }
        ea_write(s, e, v);
        break;
    }

    /* ---- Lmem ---- */
    case OP_MOV_LMEM_AC: {
        e = LMEM();
        uint32_t v = ld32(s, e.addr);
        R.ac[(B(2) >> 4) & 3] = m40(ST1(ST1_SXMD) ? (int64_t)(int32_t)v : (int64_t)v);
        break;
    }
    case OP_MOV_AC_LMEM: e = LMEM(); st32(s, e.addr, (uint32_t)R.ac[(B(2) >> 4) & 3]); break;
    case OP_ADD_LMEM: case OP_SUB_LMEM: {
        e = LMEM();
        uint32_t v = ld32(s, e.addr);
        ss = B(2) >> 6, dd = (B(2) >> 4) & 3;
        R.ac[dd] = d_addsub(s, dd, ac_val(s, ss), ST1(ST1_SXMD) ? (int64_t)(int32_t)v : (int64_t)v,
                            in->id == OP_SUB_LMEM);
        break;
    }
    case OP_MOV_PAIRTA_LMEM: {
        e = LMEM();
        f1 = B(2) >> 4;
        st32(s, e.addr, ((uint32_t)reg16(s, f1) << 16) | reg16(s, (f1 + 1) & 15));
        break;
    }
    case OP_MOV_LMEM_PAIRTA: {
        e = LMEM();
        uint32_t v = ld32(s, e.addr);
        f2 = B(2) >> 4;
        set_reg16(s, f2, (uint16_t)(v >> 16));
        set_reg16(s, (f2 + 1) & 15, (uint16_t)v);
        break;
    }
    case OP_MOV_LMEM_XA: e = LMEM(); set_xa(s, B(2) >> 4, ld32(s, e.addr)); break;
    case OP_MOV_XA_LMEM: e = LMEM(); st32(s, e.addr, get_xa(s, B(2) >> 4)); break;
    case OP_MOV_RETA_LMEM: e = LMEM(); st32(s, e.addr, ((uint32_t)R.cfct << 24) | (R.reta & 0xFFFFFF)); break;
    case OP_MOV_LMEM_RETA: {
        e = LMEM();
        uint32_t v = ld32(s, e.addr);
        R.reta = v & 0xFFFFFF;
        R.cfct = (uint8_t)(v >> 24);
        break;
    }
    case OP_CMP: {
        f1 = B(1) >> 4, f2 = B(2) >> 4;
        int cc = (B(1) >> 2) & 3, u = (B(2) >> 2) & 1, tc = B(2) & 1;
        set_bit16(&R.st0, tc ? ST0_TC2 : ST0_TC1, cmp_regs(s, f1, f2, cc, u));
        break;
    }
    default:
        if (!exec2(s, in)) {
            trap(s, pc, in, "decoded, not implemented");
        }
        break;
    }
}

/* ======================================================================================================
 * Fetch, parallel pairs, repeats, interrupts
 * ====================================================================================================== */

static int fetch_decode(C55x *s, uint32_t pc, C55xInsn *in)
{
    uint8_t b[8];
    for (int i = 0; i < 8; i++) {
        b[i] = prog_byte(s, pc + i);
    }
    return c55x_decode(b, 8, in);
}

static int is_qualifier(int id) { return id >= OP_Q_MMAP && id <= OP_Q_CR; }

static void set_qualifier(C55x *s, int id)
{
    s->q_any = 1;
    switch (id) {
    case OP_Q_MMAP: s->q_mmap = 1; break;
    case OP_Q_PORTR: s->q_port_rd = 1; break;
    case OP_Q_PORTW: s->q_port_wr = 1; break;
    case OP_Q_LR: s->q_lr = 1; break;
    case OP_Q_CR: s->q_cr = 1; break;
    }
}

/* length of the instruction (with its qualifier bytes and a parallel partner) at pc */
static uint32_t unit_len(C55x *s, uint32_t pc, C55xInsn *i1, C55xInsn *i2, int *have2)
{
    C55xInsn q;
    uint32_t p = pc;
    int l = fetch_decode(s, p, i1);
    if (!l) {
        return 0;
    }
    if (i1->id == OP_FUSED) {
        uint8_t h1[12], h2[12];
        int l1, l2, xy[2];
        if (!c55x_unfuse_xy(i1->b, l, h1, &l1, h2, &l2, xy) || !c55x_decode(h1, l1, i1) || !c55x_decode(h2, l2, i2)) {
            return 0;
        }
        i1->xy = xy[0];
        i2->xy = xy[1];
        *have2 = 1;
        p += l;
        while (fetch_decode(s, p, &q) && is_qualifier(q.id)) {
            p += q.len;
        }
        return p - pc;
    }
    p += l;
    while (fetch_decode(s, p, &q) && is_qualifier(q.id)) {
        p += q.len;
    }
    *have2 = 0;
    /* XCC / XCCPART paired with an instruction, stored after it [V spru374 XCC + dis55/masm55 4.4.1]:
     * 9Eh is "XCC cond || insn": conditions its partner ("eb41c5_9e64  XCC TC1 || MOV XAR4,dbl(*AR2)");
     * 9Fh is "insn || XCC cond": the partner always runs and the NEXT unit is conditioned */
    /* only 9Eh/9Fh: 96h/97h XCC stands alone and conditions the NEXT instruction (dis55: "9674  XCC !TC1" on its
     * own line before BCLR ST1_INTM in _QUE_get) [verified: dis55 4.4.1] */
    if (fetch_decode(s, p, i2) && (i2->id == OP_XCC || i2->id == OP_XCCPART) && i2->b[0] >= 0x9E) {
        *have2 = 1;
        p += i2->len;
        while (fetch_decode(s, p, &q) && is_qualifier(q.id)) {
            p += q.len;
        }
        return p - pc;
    }
    /* parallel pair: the SECOND instruction carries E=1 [inferred from spru374 RPTBLOCAL notes: "the CPU must
     * confirm that the next instruction does not have a parallel enable bit"] */
    if (fetch_decode(s, p, i2) && i2->has_e && (i2->b[0] & 1)) {
        *have2 = 1;
        p += i2->len;
        while (fetch_decode(s, p, &q) && is_qualifier(q.id)) {
            p += q.len;
        }
    }
    return p - pc;
}

/* The decoded units.  An entry is used while its bytes are known to be the same: checked again whenever something may
 * have changed them, that is at each c55x_run (the ARM loads code and the DSP reads it later) and after a write of the
 * DSP into a line that holds decoded code. */
enum { UNIT_SPAN = 32, UNIT_LINE = 64 };        /* bytes looked at to decode a unit, at most; bytes in a line */
typedef struct {
    uint32_t pc, gen, len, p2;                  /* p2: the second half, after the first and its qualifiers */
    uint8_t kind, ap1, ap2;                     /* UNIT_*; what a false XCCPART leaves of each half: AP_* */
    int have2;
    uint8_t q1, q2, used;                       /* qualifiers of the halves, bit n = OP_Q_MMAP + n */
    uint8_t raw[UNIT_SPAN + 2];                 /* prog_copy */
    C55xInsn i1, i2;
} Unit;
static Unit units[16384];
static uint8_t code_line[(1 << 24) / UNIT_LINE];
static uint32_t code_lines = 1;                 /* counts the lines marked: a page may hold code that did not before */

static int page_has_code(uint32_t page)
{
    const uint8_t *l = &code_line[page * (C55X_PAGE_WORDS * 2 / UNIT_LINE)];
    for (int i = 0; i < C55X_PAGE_WORDS * 2 / UNIT_LINE; i++) {
        if (l[i]) {
            return 1;
        }
    }
    return 0;
}

static void code_written(uint32_t word)
{
    if (code_line[(word * 2 & 0xFFFFFF) / UNIT_LINE]) {
        code_gen++;
    }
}

/* Instructions that the A-unit address generators run in the address phase [V spru374 1187 "A", AADD, AMOV, AMAR].
 * Paired with an instruction of a later phase, that one finds the new register value as its operand, while its own
 * addresses are still generated from the old pointers (same phase).  [verified on the 770's DSP/BIOS: 10126Eh
 * "MOV XAR3,dbl(*(AR5+6)) || AADD #4,AR3" makes a queue head point to itself, 100774h frees up to the moved AR5,
 * 112C2Ah "AMAR *AR0,XAR3 || ADD #3,AR3" adds to the address just loaded; 1038DAh "MOV T3,*AR1 || AADD #2,AR1"
 * stores at the old AR1].  The same for a pointer that the first half post-modifies: reads_moved, below. */
static int is_addr_phase(int id)
{
    switch (id) {
    case OP_AADD_RR: case OP_ASUB_RR: case OP_AMOV_RR: case OP_AADD_P8: case OP_ASUB_P8: case OP_AMOV_P8:
    case OP_AMOV_D16: case OP_AMOV_XAC: case OP_AADD_XAC: case OP_ASUB_XAC: case OP_AMAR_SMEM: case OP_AMAR_XA:
        return 1;
    default:
        return 0;
    }
}

/* Second halves that find the pointer their partner has post-modified: its new value, for the address phase is over when
 * they read it [verified on the N800's program: 12CA54h "MOV *AR3+ << #16,AC0 || MOV XAR3,dbl(*AR5)" steps through the
 * sound mixer's list, two words an entry; 20CCDEh (AMR) "MASM .. *(AR3+AR0) .. || MOV AR3,AR0" with a step of 5 is
 * followed by a write at offset -5].  These two instructions are all that the programs of the 770, N800 and N810 have
 * there; a FIRST half that reads such a pointer occurs in none and sees the old value [doubt]. */
static int reads_moved(int id)
{
    return id == OP_MOV_XA_LMEM || id == OP_MOV_RR;
}

/* A limit of the kinds without copies: a half that reads a CPU register through a pointer into words 0-5Fh finds what the
 * other half has just written there, not the old value.  Programs name these registers with mmap(), a qualifier, and
 * then the pair runs the general way.  The 6630's video encoder does read T2 (word 22h) through pointers in pairs, but no
 * partner writes it there.  C55x.pair_mmr counts, in the general way, the pairs where the old and the new value differ:
 * 0 in every program replayed so far [verified: c55x_run -C prints it]. */
/* How a unit runs.  The kinds below UNIT_GENERAL are the ones that need no copy of the registers. */
enum {
    UNIT_ONE,           /* one instruction */
    UNIT_12, UNIT_21,   /* a pair whose halves do not see each other: one after the other, in this order, the writes held */
    UNIT_12S, UNIT_21S, /* the same without a write to memory */
    UNIT_XCC,           /* 9Eh: a condition on the first half */
    UNIT_ADDR,          /* an address-phase instruction first, its partner's addresses from the old pointers */
    UNIT_ADDR12, UNIT_ADDR21,           /* ... which are the same: nothing to keep */
    UNIT_GENERAL,
    UNIT_BAD,           /* not decoded */
};
enum { AP_GENERAL, AP_NONE, AP_SMEM, AP_LMEM };

static uint8_t addr_phase_left(const C55xInsn *in, uint8_t q)
{
    Deps d;
    if (q || is_addr_phase(in->id) || in->id == OP_XCC || in->id == OP_XCCPART || !deps(in, &d)) {
        return AP_GENERAL;
    }
    if (d.ea == 0) {
        return AP_NONE;
    }
    if (d.wr & d.awr) {                         /* a pointer moved and loaded at once: no sensible program */
        return AP_GENERAL;
    }
    if (d.ea == 3 || smem_ext(in->b[1])) {      /* extensions: port(), and rare */
        return AP_GENERAL;
    }
    return d.ea == 1 ? AP_SMEM : AP_LMEM;
}

static void classify(Unit *u)
{
    Deps a, b;
    u->ap1 = u->ap2 = AP_GENERAL;
    u->kind = u->len ? UNIT_GENERAL : UNIT_BAD;
    if (!u->len) {
        return;
    }
    u->ap1 = addr_phase_left(&u->i1, u->q1);
    if (!u->have2) {
        u->kind = UNIT_ONE;
        return;
    }
    u->ap2 = addr_phase_left(&u->i2, u->q2);
    if ((u->i2.id == OP_XCC || u->i2.id == OP_XCCPART) && u->i2.b[0] == 0x9E) {
        u->kind = UNIT_XCC;
        return;
    }
    int ad1 = is_addr_phase(u->i1.id), ad2 = is_addr_phase(u->i2.id), known = deps(&u->i1, &a) && deps(&u->i2, &b);
    if (ad1 != ad2) {
        u->kind = UNIT_ADDR;
        if (known && !(ad1 ? (a.wr | a.awr) & b.ard : (b.wr | b.awr) & a.ard)) {
            u->kind = ad1 ? UNIT_ADDR12 : UNIT_ADDR21;
        }
        return;
    }
    if (!known || u->q1 || u->q2) {
        return;
    }
    uint32_t w1 = a.wr | a.awr, r1 = a.rd | a.ard, w2 = b.wr | b.awr, r2 = b.rd | b.ard;
    int moved = reads_moved(u->i2.id) && (a.awr & b.rd);        /* there the second half does see the first */
    int stores = a.store || b.store;
    if (w1 & w2) {
        return;
    }
    if (!(w1 & r2) || (moved && u->i2.id == OP_MOV_RR && !(a.wr & b.rd))) {
        u->kind = stores ? UNIT_12 : UNIT_12S;
    } else if (!(w2 & r1) && !moved && !(a.store && b.store)) {
        u->kind = stores ? UNIT_21 : UNIT_21S;
    }
}

static uint8_t qualifiers(C55x *s, uint32_t p, uint32_t *end)
{
    C55xInsn q;
    uint8_t m = 0;
    while (fetch_decode(s, p, &q) && is_qualifier(q.id)) {
        m |= (uint8_t)(1u << (q.id - OP_Q_MMAP));
        p += q.len;
    }
    if (end) {
        *end = p;
    }
    return m;
}

static __attribute__((noinline)) const Unit *decode_unit(C55x *s, uint32_t pc)
{
    Unit *u = &units[pc % 16384];
    if (!u->used || u->pc != pc || !prog_same(s, pc, u->raw, UNIT_SPAN)) {
        u->used = 1;
        u->pc = pc;
        prog_copy(s, pc, u->raw, UNIT_SPAN);
        u->len = unit_len(s, pc, &u->i1, &u->i2, &u->have2);
        u->q1 = u->q2 = 0;
        u->p2 = pc;
        if (u->len) {
            C55xInsn whole;
            if (fetch_decode(s, pc, &whole) && whole.id == OP_FUSED) {
                /* the halves are not stored one after the other: only what follows the whole pair is a qualifier */
                u->q1 = u->q2 = qualifiers(s, pc + whole.len, NULL);
            } else {
                u->q1 = qualifiers(s, pc + u->i1.len, &u->p2);
            }
            if (u->have2 && whole.id != OP_FUSED) {
                u->q2 = qualifiers(s, u->p2 + u->i2.len, NULL);
            }
        }
        for (int i = 0; i < UNIT_SPAN; i++) {
            uint8_t *l = &code_line[((pc + i) & 0xFFFFFF) / UNIT_LINE];
            if (!*l) {
                *l = 1;
                code_lines++;
            }
        }
        if (s->code_lines_seen != code_lines) {         /* writes there have to be noticed from now on */
            c55x_pages_changed(s);
            s->code_lines_seen = code_lines;
        }
        classify(u);
    }
    u->gen = code_gen;
    return u;
}

static inline const Unit *get_unit(C55x *s, uint32_t pc)
{
    const Unit *u = &units[pc % 16384];
    return LIKELY(u->pc == pc && u->gen == code_gen) ? u : decode_unit(s, pc);     /* code_gen is never 0 */
}

static inline void use_qualifiers(C55x *s, uint8_t m)
{
    if (LIKELY(m == s->q_any)) {
        return;
    }
    s->q_any = m;       /* bit 7: nothing but "the general way", C55x.reference */
    s->q_mmap = m & 1;
    s->q_port_rd = m >> (OP_Q_PORTR - OP_Q_MMAP) & 1;
    s->q_port_wr = m >> (OP_Q_PORTW - OP_Q_MMAP) & 1;
    s->q_lr = m >> (OP_Q_LR - OP_Q_MMAP) & 1;
    s->q_cr = m >> (OP_Q_CR - OP_Q_MMAP) & 1;
}

_Static_assert(sizeof(C55xRegs) % 8 == 0, "merge_regs works in 8-byte words");

static void merge_regs(C55xRegs *out, const C55xRegs *base, const C55xRegs *a, const C55xRegs *b)
{
    /* bitwise: changes of b win where both changed (a resource conflict the assembler rejects [V spru374 2.3]) */
    uint64_t p0[sizeof(C55xRegs) / 8], p1[sizeof(C55xRegs) / 8], p2[sizeof(C55xRegs) / 8];
    memcpy(p0, base, sizeof(p0));
    memcpy(p1, a, sizeof(p1));
    memcpy(p2, b, sizeof(p2));
    for (size_t i = 0; i < sizeof(C55xRegs) / 8; i++) {
        uint64_t d2 = p2[i] ^ p0[i];
        p1[i] = (p1[i] & ~d2) | (p2[i] & d2);
    }
    memcpy(out, p1, sizeof(p1));
}

static void emit_trace(C55x *s, const C55xInsn *in, uint32_t pc, const char *prefix)
{
    char line[200];
    int o = snprintf(line, sizeof(line), "%s", prefix);
    c55x_disas(in, pc, line + o, sizeof(line) - o);
    if (s->bus->trace) {
        s->bus->trace(s->bus->opaque, line);
    } else {
        fprintf(stderr, "%s\n", line);
    }
}

static void apply_qualifiers(C55x *s, uint32_t p)
{
    C55xInsn q;
    s->q_any = s->q_mmap = s->q_port_rd = s->q_port_wr = s->q_lr = s->q_cr = 0;
    while (fetch_decode(s, p, &q) && is_qualifier(q.id)) {
        set_qualifier(s, q.id);
        p += q.len;
    }
}

static void exec_vector_tail(C55x *s, uint32_t a)
{
    C55xInsn in;
    uint32_t npc = s->npc;
    int br = s->branched;
    if (fetch_decode(s, a, &in) && in.id != OP_NOP && !is_qualifier(in.id)) {
        apply_qualifiers(s, a + in.len);
        exec(s, &in, a, a + in.len);
        s->q_any = s->q_mmap = s->q_port_rd = s->q_port_wr = s->q_lr = s->q_cr = 0;
    }
    s->npc = npc;
    s->branched = br;
}

static inline uint32_t irq_pending(const C55x *s)
{
    return ((uint32_t)(R.ifr1 & R.ier1) << 16) | (R.ifr0 & R.ier0);
}

static __attribute__((noinline)) int check_interrupts(C55x *s)
{
    uint32_t pend = irq_pending(s);
    s->idle = 0;                        /* any enabled interrupt ends IDLE [inferred] */
    if (R.st1 & ST1_INTM) {
        return 0;
    }
    /* lowest vector first [inferred: real priorities are per device, spru371 table 5-2] */
    for (int v = 2; v < 32; v++) {
        if (pend & (1u << v)) {
            if (v < 16) {
                R.ifr0 &= (uint16_t)~(1u << v);
            } else {
                R.ifr1 &= (uint16_t)~(1u << (v - 16));
            }
            s->irq_taken[v]++;
            take_interrupt(s, v, R.pc);
            R.pc = s->npc;
            return 1;
        }
    }
    return 0;
}

static void probe_line(C55x *s, uint32_t pc)
{
    char line[240];
    snprintf(line, sizeof(line), "PROBE %06x T0 %04x T1 %04x AC0 %010llx AC1 %010llx XAR0 %02x%04x XAR1 %02x%04x "
             "XAR2 %02x%04x XAR3 %02x%04x XAR4 %02x%04x XAR5 %02x%04x RETA %06x", pc, R.t[0], R.t[1],
             (unsigned long long)(R.ac[0] & 0xffffffffffull), (unsigned long long)(R.ac[1] & 0xffffffffffull),
             R.arh[0], R.ar[0], R.arh[1], R.ar[1], R.arh[2], R.ar[2], R.arh[3], R.ar[3], R.arh[4], R.ar[4],
             R.arh[5], R.ar[5], R.reta);
    if (s->bus->trace) {
        s->bus->trace(s->bus->opaque, line);
    } else {
        fprintf(stderr, "%s\n", line);
    }
}

/* stop addresses and probes; not 0: stop */
static int debug_stop(C55x *s, uint32_t pc)
{
    for (int k = 0; k < 4; k++) {
        if (s->stop_pc[k] && s->stop_pc[k] == pc) {
            if (s->stop_skip[k]) {
                s->stop_skip[k]--;
                continue;
            }
            s->stop_pc[k] = 0;          /* once: a resume goes on */
            C55xInsn none;
            memset(&none, 0, sizeof(none));
            trap(s, pc, &none, "stop address reached");
            return 1;
        }
    }
    for (int k = 0; k < 8; k++) {
        if (s->probe_pc[k] && s->probe_pc[k] == pc) {
            probe_line(s, pc);
        }
    }
    return 0;
}

static int debugging(const C55x *s)
{
    uint32_t any = (uint32_t)s->trace;
    for (int k = 0; k < 4; k++) {
        any |= s->stop_pc[k];
    }
    for (int k = 0; k < 8; k++) {
        any |= s->probe_pc[k];
    }
    return any != 0;
}

/* a pair with one address-phase instruction: that one first, its partner's operand addresses use the old pointers */
static void exec_addr_pair(C55x *s, const Unit *u, uint32_t pc, uint32_t next)
{
    NO_INIT C55xPtrs base;
    int first = is_addr_phase(u->i1.id);
    get_ptrs(s, &base);
    uint8_t ref = s->reference ? 0x80 : 0;
    use_qualifiers(s, (first ? u->q1 : u->q2) | ref);
    exec(s, first ? &u->i1 : &u->i2, first ? pc : u->p2, next);
    s->ea_base = &base;
    use_qualifiers(s, (first ? u->q2 : u->q1) | ref);
    exec(s, first ? &u->i2 : &u->i1, first ? u->p2 : pc, next);
    s->ea_base = NULL;
}

/* any other pair: both halves start from the same registers and memory */
static __attribute__((noinline)) void exec_pair(C55x *s, const Unit *u, uint32_t pc, uint32_t next)
{
    NO_INIT C55xRegs base, r1, r2;
    NO_INIT C55xPtrs ptrs;
    base = R;
    s->in_pair = 1;
    s->nmmr = 0;
    s->npend = 0;
    use_qualifiers(s, u->q1 | (s->reference ? 0x80 : 0));
    s->ea_mod = 0;
    exec(s, &u->i1, pc, next);
    r1 = R;
    uint32_t npc1 = s->npc;
    int br1 = s->branched;
    R = base;
    s->npc = next;
    s->branched = 0;
    use_qualifiers(s, u->q2 | (s->reference ? 0x80 : 0));
    if (s->ea_mod && reads_moved(u->i2.id)) {
        for (int n = 0; n < 8; n++) {
            if (s->ea_mod & (1u << n)) {
                R.ar[n] = r1.ar[n];
            }
        }
        memcpy(&ptrs, (uint8_t *)&base + offsetof(C55xRegs, t), sizeof(ptrs));
        s->ea_base = &ptrs;
    }
    exec(s, &u->i2, u->p2, next);
    s->ea_base = NULL;
    if (br1 && !s->branched) {
        s->npc = npc1;
        s->branched = br1;
    }
    r2 = R;
    merge_regs(&R, &base, &r1, &r2);
    s->in_pair = 0;
    for (int k = 0; k < s->nmmr; k++) {
        if (mmr_read(s, s->mmr_a[k]) != s->mmr_v[k]) {
            s->pair_mmr++;              /* the limit described at UNIT_ONE */
            break;
        }
    }
    for (int k = 0; k < s->npend; k++) {
        commit_write(s, s->pend[k].addr, s->pend[k].val, s->pend[k].io);
    }
}

static void part_address(C55x *s, const Unit *u, int second, uint32_t next)
{
    const C55xInsn *in = second ? &u->i2 : &u->i1;
    int ap = second ? u->ap2 : u->ap1;
    use_qualifiers(s, (second ? u->q2 : u->q1) | (s->reference ? 0x80 : 0));
    if (ap == AP_GENERAL || s->reference) {
        exec_addr_phase(s, in, second ? u->p2 : u->pc, next);
    } else if (ap != AP_NONE) {
        s->ea_xy = in->xy;
        smem_ea(s, B(1), EXT, ap == AP_LMEM ? 2 : 1);
    }
}

static inline void run_two(C55x *s, const C55xInsn *a, uint32_t pa, const C55xInsn *b, uint32_t pb, uint32_t next)
{
    use_qualifiers(s, 0);
    exec(s, a, pa, next);
    exec(s, b, pb, next);
}

static inline __attribute__((always_inline)) void run_unit(C55x *s, const Unit *u, uint32_t pc, uint32_t next)
{
    int kind = u->kind;
    uint8_t ref = 0;
    if (UNLIKELY(s->reference)) {
        kind = kind == UNIT_ADDR12 || kind == UNIT_ADDR21 ? UNIT_ADDR : kind >= UNIT_12 && kind <= UNIT_21S ? UNIT_GENERAL : kind;
        ref = 0x80;
    }
    switch (kind) {
    case UNIT_ONE:
        use_qualifiers(s, u->q1 | ref);
        exec(s, &u->i1, pc, next);
        break;
    case UNIT_12: case UNIT_21:
        s->in_pair = 1;
        s->npend = 0;
        if (kind == UNIT_12) {
            run_two(s, &u->i1, pc, &u->i2, u->p2, next);
        } else {
            run_two(s, &u->i2, u->p2, &u->i1, pc, next);
        }
        s->in_pair = 0;
        for (int k = 0; k < s->npend; k++) {
            commit_write(s, s->pend[k].addr, s->pend[k].val, s->pend[k].io);
        }
        break;
    case UNIT_12S: run_two(s, &u->i1, pc, &u->i2, u->p2, next); break;
    case UNIT_21S: run_two(s, &u->i2, u->p2, &u->i1, pc, next); break;
    case UNIT_XCC:
        /* the condition is read before the instruction runs; false: the instruction does nothing */
        if (cond(s, u->i2.b[1] & 0x7f)) {
            use_qualifiers(s, u->q1 | ref);
            exec(s, &u->i1, pc, next);
        } else if (u->i2.id == OP_XCCPART) {
            part_address(s, u, 0, next);
        }
        break;
    case UNIT_ADDR: exec_addr_pair(s, u, pc, next); break;
    case UNIT_ADDR12:
        use_qualifiers(s, u->q1);
        exec(s, &u->i1, pc, next);
        use_qualifiers(s, u->q2);
        exec(s, &u->i2, u->p2, next);
        break;
    case UNIT_ADDR21:
        use_qualifiers(s, u->q2);
        exec(s, &u->i2, u->p2, next);
        use_qualifiers(s, u->q1);
        exec(s, &u->i1, pc, next);
        break;
    default: exec_pair(s, u, pc, next); break;
    }
}

/* What follows a unit: a skipped one, a repeat, the end of a block repeat.  Returns the next PC */
static uint32_t finish_unit(C55x *s, uint32_t pc, uint32_t next, int repeating)
{
    uint32_t npc = s->npc, last = pc;   /* last: the unit that counts for the end of a block repeat */
    if (s->branched == 2) {             /* XCC false: skip the following unit */
        /* it was fetched all the same, so a loop that ends with it goes on [verified: the Nokia 6630's AMR encoder writes its
         * bits in an RPTBLOCAL that ends with XCC TC1 / MOV #1,*AR0] */
        if (!R.loop_level || pc != (R.loop_level == 2 ? R.rea1 : R.rea0)) {
            last = next;
        }
        npc = next + get_unit(s, next)->len;
        s->branched = 0;
    }
    /* RPT: the instruction after RPT runs RPTC+1 times [V spru374 RPT] */
    if (repeating && !s->branched) {
        if (R.rptc) {
            R.rptc--;
            npc = pc;
        } else {
            R.rpt_on = 0;
        }
    }
    /* block repeat: after the last instruction (at REA) back to RSA while BRC > 0 [V spru371 BRAF text] */
    if (!s->branched && npc != pc) {
        while (R.loop_level) {
            int lv = R.loop_level;
            if (last != (lv == 2 ? R.rea1 : R.rea0)) {
                break;
            }
            uint16_t *brc = lv == 2 ? &R.brc1 : &R.brc0;
            if (*brc) {
                (*brc)--;
                s->looped = 1;
                npc = lv == 2 ? R.rsa1 : R.rsa0;
                break;
            }
            /* the inner loop is done; the outer one may end at the same instruction [V 6630 video encoder: its six blocks'
             * forward DCT loops, RPTB and RPTBLOCAL both to 6C9Dh of the module] */
            R.loop_level--;
            set_bit16(&R.st1, ST1_BRAF, R.loop_level != 0);
        }
    }
    return npc & 0xFFFFFF;
}

#ifdef C55X_X86
#include "c55x_x86.h"
#endif

/* One unit.  max > 1: a single repeat of a lone instruction may run up to max times at once (nothing can come between
 * its rounds: an interrupt waits for the end of the repeat). */
static inline __attribute__((always_inline)) int step(C55x *s, int max, int debug)
{
    s->trapped = 0;
    if (UNLIKELY(irq_pending(s)) && !R.rpt_on && !s->xpart && check_interrupts(s)) {        /* not inside a single repeat [inferred] */
        return C55X_OK;
    }
    if (s->idle) {
        return C55X_IDLE;
    }
    uint32_t pc = R.pc;
    if (debug && debug_stop(s, pc)) {
        return C55X_TRAP;
    }
    s->insn_pc = pc;
    const Unit *u = get_unit(s, pc);
    if (UNLIKELY(u->kind == UNIT_BAD)) {
        trap(s, pc, &u->i1, "unknown or reserved opcode: no row in SPRU374G or SWPU067E Table 6-1 (a wrong PC, or an undocumented instruction)");
        return C55X_TRAP;
    }
    uint32_t next = pc + u->len;
    s->npc = next;
    s->branched = 0;
    if (debug && s->trace) {
        emit_trace(s, &u->i1, pc, "");
        if (u->have2) {
            emit_trace(s, &u->i2, u->p2, " || ");
        }
    }
    int repeating = R.rpt_on, xpart = s->xpart;
    s->xpart = 0;
    if (UNLIKELY(xpart)) {
        part_address(s, u, 0, next);
        if (u->have2) {
            part_address(s, u, 1, next);
        }
    } else {
        run_unit(s, u, pc, next);
        if (UNLIKELY(repeating) && u->kind == UNIT_ONE) {
            while (R.rptc && --max > 0 && !s->branched && !s->trapped && !s->yield && R.rpt_on) {
                R.rptc--;
                s->insns++;
                exec(s, &u->i1, pc, next);
            }
        }
    }
    s->insns++;
    if (s->trapped) {
        return C55X_TRAP;
    }
    R.pc = finish_unit(s, pc, next, repeating);
    return s->idle ? C55X_IDLE : C55X_OK;
}

/* what may have happened between two calls */
static void outside_changed(C55x *s)
{
    code_gen += !s->mem_private;
    if (!s->mem_private || s->code_lines_seen != code_lines) {
        c55x_pages_changed(s);
        s->code_lines_seen = code_lines;
    }
}

/* Runs up to max_insns units.  A loop that comes back to the same PC with the same registers, with no write and no
 * device access on the way, can only be ended from outside (an interrupt, the ARM writing memory, both of which happen
 * between two calls): the rest of the slice is skipped.  DSP/BIOS idles that way, polling IFR and IER. */
int c55x_run(C55x *s, int max_insns)
{
    outside_changed(s);
    NO_INIT C55xRegs seen;
    int debug = debugging(s);
    uint64_t effects = 0;
    int have = 0;
#ifdef C55X_X86
    int jit_on = !debug && !s->reference && !s->no_jit && !s->watch_hi && jit_start();
    mark_loop_end(s, R.rea0);
    mark_loop_end(s, R.rea1);
    s->link = NULL;
#endif
    uint64_t end = s->run_end = s->insns + (uint64_t)max_insns;
    while (s->insns < end) {
        uint32_t pc = R.pc;
        if (UNLIKELY(s->pages_mpnmc != (R.st3 & ST3_MPNMC))) {
            c55x_pages_changed(s);
            s->pages_mpnmc = R.st3 & ST3_MPNMC;
        }
        s->looped = 0;
#ifdef C55X_X86
        const Block *b;
        if (jit_on && !R.rpt_on && !s->xpart && !s->idle && (!irq_pending(s) || (R.st1 & ST1_INTM)) &&
            (b = find_block(s, pc)) && (uint64_t)b->n <= end - s->insns) {
            s->brk = 0;
            s->trapped = 0;
            set_link(s, b);
            b->fn(s);
            if (UNLIKELY(s->trapped)) {
                return C55X_TRAP;
            }
            if (UNLIKELY(s->idle)) {
                return C55X_IDLE;
            }
            pc = s->insn_pc;
        } else
#endif
        {
            int r = debug ? step(s, 1, 1) : step(s, (int)(end - s->insns), 0);
            if (r != C55X_OK) {
                return r;
            }
        }
        if (s->yield) {
            s->yield = 0;
            return C55X_OK;
        }
        if (s->looped) {
            have = 0;                   /* BRCx went down: not the state of any earlier round */
        } else if (R.pc <= pc && !R.rpt_on && !s->xpart) {
            if (have && s->effects == effects && !memcmp(&seen, &R, sizeof(seen))) {
                s->spins++;
                return C55X_OK;
            }
            memcpy(&seen, &R, sizeof(seen));
            effects = s->effects;
            have = 1;
        }
    }
    return C55X_OK;
}

int c55x_step(C55x *s)
{
    outside_changed(s);
    return step(s, 1, debugging(s));
}

int c55x_page_has_code(uint32_t byte_addr) { return page_has_code((byte_addr & 0xFFFFFF) / (C55X_PAGE_WORDS * 2)); }

void c55x_code_changed(void) { code_gen++; }

void c55x_mem_written(uint32_t word) { code_written(word & 0x7FFFFF); }

void c55x_set_irq(C55x *s, int vector, int level)
{
    if (vector < 2 || vector > 31 || !level) {
        return;     /* IFR bits are cleared by taking the interrupt or by software writing 1 [inferred] */
    }
    if (vector < 16) {
        R.ifr0 |= (uint16_t)(1u << vector);
    } else {
        R.ifr1 |= (uint16_t)(1u << (vector - 16));
    }
}

void c55x_init(C55x *s, const C55xBus *bus)
{
    memset(s, 0, sizeof(*s));
    code_gen++;
    s->bus = bus;
    compile_table();
}

void c55x_reset(C55x *s)
{
    c55x_reset_vec(s, 0xFFFF00);
}

void c55x_reset_vec(C55x *s, uint32_t va)
{
    const C55xBus *bus = s->bus;
    int trace = s->trace;
    int ref = s->reference, no_jit = s->no_jit;
    c55x_init(s, bus);
    s->trace = trace;
    s->reference = ref;
    s->no_jit = no_jit;
    /* reset values [V spru371 fig 2-16]; MPNMC (ST3 bit 6) depends on pins: 0 here */
    R.st0 = ST0_TC1 | ST0_TC2 | ST0_CARRY;
    R.st1 = ST1_XF | ST1_INTM | ST1_SXMD | ST1_C54CM;
    R.st2 = 0x6000 | ST2_DBGM;
    R.st3 = 0x1C00 | (1u << 12);
    R.ivpd = R.ivph = 0xFFFF;           /* [inferred: the 770 image links .hwi_vec at FFFF00h] */
    s->stack_mode = (bus->pfetch(bus->opaque, va) >> 4) & 3;  /* bits 29:28 of the reset vector [V spru371 4-2] */
    if (s->stack_mode == 3) {
        s->stack_mode = 1;
    }
    R.pc = ((uint32_t)bus->pfetch(bus->opaque, va + 1) << 16) | ((uint32_t)bus->pfetch(bus->opaque, va + 2) << 8) |
           bus->pfetch(bus->opaque, va + 3);
}

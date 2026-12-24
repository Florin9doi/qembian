/*
 * Host unit tests of the C55x core (src/c55x). Programs are hand-assembled from SPRU374G Table 6-1.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "../../src/qemu-ngage/hw/arm/nokia770_dsp_dma.h"
#include "../../src/c55x/c55x.h"
#include "../../src/c55x/c55x_boot.h"
#include "../../src/c55x/c55x_fused.h"
#include "../../src/qemu-ngage/hw/arm/nokia770_dsp_timer.h"
#include "../../src/qemu-ngage/hw/arm/nokian800_dsp_io.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t prog[1 << 24];
static uint16_t data[1 << 23];
static uint16_t io[1 << 16];
static int traps;
static char trap_why[128];
static int fails, checks;

static uint8_t pf(void *o, uint32_t a) { (void)o; return prog[a & 0xFFFFFF]; }
static uint16_t dr(void *o, uint32_t a) { (void)o; return data[a & 0x7FFFFF]; }
static void dw(void *o, uint32_t a, uint16_t v) { (void)o; data[a & 0x7FFFFF] = v; }
static uint16_t ir(void *o, uint16_t a) { (void)o; return io[a]; }
static void iw(void *o, uint16_t a, uint16_t v) { (void)o; io[a] = v; }
static void tr(void *o, uint32_t pc, const uint8_t *b, int len, const char *why)
{
    (void)o; (void)b; (void)len;
    traps++;
    snprintf(trap_why, sizeof(trap_why), "%06x %s", pc, why);
}
static const C55xBus bus = { NULL, pf, dr, dw, ir, iw, tr, NULL, NULL };

#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKEQ(a, b) do { checks++; unsigned long long _a = (a), _b = (b); if (_a != _b) { fails++; \
    printf("FAIL %s:%d: %s = %llx, want %llx\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

#define ORG 0x10000
static C55x cpu;

/* a fresh CPU at ORG with the given program; data and stacks zeroed, SP=SSP=0x8000, M40=0 SATD=0 C54CM=0 */
static C55x *load(const uint8_t *code, int n)
{
    memset(prog, 0, sizeof(prog));
    memset(data, 0, sizeof(data));
    memcpy(prog + ORG, code, n);
    /* reset vector at FFFF00h: stack mode 01 (dual, slow return), ISR = ORG */
    prog[0xFFFF00] = 0x10;
    prog[0xFFFF01] = 0x01;
    prog[0xFFFF02] = 0x00;
    prog[0xFFFF03] = 0x00;
    c55x_init(&cpu, &bus);
    c55x_reset(&cpu);
    cpu.r.sp = 0x8000;
    cpu.r.ssp = 0x9000;
    cpu.r.st1 &= ~(ST1_C54CM | ST1_INTM);
    traps = 0;
    return &cpu;
}

static int run(C55x *s, int max)
{
    return c55x_run(s, max);
}

#define IDLE 0x7A, 0x00, 0x00, 0x0C

static void report_overlap(const char *a, const char *b) { printf("  overlap: %s <-> %s\n", a, b); }

static void test_decode_lengths(void)
{
    C55xInsn in;
    uint8_t nop[] = { 0x20 };
    CHECKEQ(c55x_decode(nop, 1, &in), 1);
    /* MOV K16, *abs16(#k16): 4 bytes + 2-byte extension [V spru371 6.2.1] */
    uint8_t movk[] = { 0xFB, 0x11, 0x12, 0x34, 0x01, 0x00 };
    CHECKEQ(c55x_decode(movk, 6, &in), 6);
    /* the same with *(#k23): "4-byte instructions extended to 7 bytes" [V spru371 table 1-1] */
    uint8_t movk23[] = { 0xFB, 0x31, 0x12, 0x34, 0x00, 0x01, 0x00 };
    CHECKEQ(c55x_decode(movk23, 7, &in), 7);
    /* *AR0+ has no extension */
    uint8_t mov[] = { 0xA4, 0x03 };
    CHECKEQ(c55x_decode(mov, 2, &in), 2);
    uint8_t bp24[] = { 0x6A, 0x01, 0x23, 0x45 };
    CHECKEQ(c55x_decode(bp24, 4, &in), 4);
    /* truncated input is not a decode */
    CHECKEQ(c55x_decode(movk, 4, &in), 0);
    int ov = c55x_table_overlaps(report_overlap);
    printf("table: %d rows, %d implemented, %d ambiguous pairs\n", c55x_table_size(), c55x_table_implemented(), ov);
    /* seven ambiguous pairs; the row with more fixed bits wins [verified: dis55 4.4.1 agrees on the 770 image]:
     * FDDD111x MOV dbl(Lmem), pair(TAx) vs  XDDD1111 MOV dbl(Lmem), XAdst;
     * 14h FSSSxxxx FDDD0001 AMOV TAx, TAy vs XXXX0001 XXXX0001 AMOV XACsrc, XACdst (and the 1001 alt);
     * the same for AADD and ASUB */
    CHECKEQ(ov, 7);
    uint8_t xa[] = { 0xEB, 0x03, 0x85 };
    c55x_decode(xa, 3, &in);
    CHECK(!strcmp(in.mnem, "MOV XAsrc, dbl(Lmem)"));
    uint8_t sub[] = { 0xED, 0x03, 0x85 };            /* no longer the XAsrc store (Table 6-1's misplaced row) */
    c55x_decode(sub, 3, &in);
    CHECK(!strcmp(in.mnem, "SUB ACx, dbl(Lmem), ACy"));
    uint8_t xd[] = { 0xED, 0x03, 0x8F };
    c55x_decode(xd, 3, &in);
    CHECK(!strcmp(in.mnem, "MOV dbl(Lmem), XAdst"));
    uint8_t pt[] = { 0xED, 0x03, 0x8E };
    c55x_decode(pt, 3, &in);
    CHECK(!strcmp(in.mnem, "MOV dbl(Lmem), pair(TAx)"));
}

static void test_mov_add_k4(void)
{
    uint8_t p[] = { 0x3C, 0x50,         /* MOV #5, AC0 */
                    0x40, 0x30,         /* ADD #3, AC0 */
                    0x3C, 0x74,         /* MOV #7, T0 */
                    0x42, 0x24,         /* SUB #2, T0 */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    CHECKEQ(run(s, 100), C55X_IDLE);
    CHECKEQ(s->r.ac[0], 8);
    CHECKEQ(s->r.t[0], 5);
}

/* 40-bit overflow edge cases: M40=0 detects at bit 31, M40=1 at bit 39; SATD saturates [V spru371] */
static void test_overflow_saturation(void)
{
    uint8_t p[] = { 0x40, 0x10, IDLE };     /* ADD #1, AC0 */
    C55x *s = load(p, sizeof(p));
    s->r.ac[0] = 0x7FFFFFFF;
    run(s, 10);
    CHECKEQ(s->r.ac[0], 0x0080000000ull);   /* no saturation: the guard bits keep the true sum */
    CHECK(s->r.st0 & ST0_ACOV0);

    s = load(p, sizeof(p));
    s->r.st1 |= ST1_SATD;
    s->r.ac[0] = 0x7FFFFFFF;
    run(s, 10);
    CHECKEQ(s->r.ac[0], 0x007FFFFFFFull);
    CHECK(s->r.st0 & ST0_ACOV0);

    s = load(p, sizeof(p));
    s->r.st1 |= ST1_SATD | ST1_M40;
    s->r.ac[0] = 0x7FFFFFFFFFull;
    run(s, 10);
    CHECKEQ(s->r.ac[0], 0x7FFFFFFFFFull);
    CHECK(s->r.st0 & ST0_ACOV0);

    s = load(p, sizeof(p));
    s->r.st1 |= ST1_M40;
    s->r.ac[0] = 0x7FFFFFFFFFull;
    run(s, 10);
    CHECKEQ(s->r.ac[0], 0x8000000000ull);   /* wraps in 40 bits */

    /* M40=1: no overflow at bit 31 */
    s = load(p, sizeof(p));
    s->r.st1 |= ST1_M40 | ST1_SATD;
    s->r.ac[0] = 0x7FFFFFFF;
    run(s, 10);
    CHECKEQ(s->r.ac[0], 0x80000000ull);
    CHECK(!(s->r.st0 & ST0_ACOV0));

    /* negative saturation, M40=0 */
    uint8_t q[] = { 0x42, 0x10, IDLE };     /* SUB #1, AC0 */
    s = load(q, sizeof(q));
    s->r.st1 |= ST1_SATD;
    s->r.ac[0] = 0xFF80000000ull;
    run(s, 10);
    CHECKEQ(s->r.ac[0], 0xFF80000000ull);
    CHECK(s->r.st0 & ST0_ACOV0);
}

/* CARRY: out of bit 31 (M40=0); a subtraction sets CARRY when there is no borrow */
static void test_carry(void)
{
    uint8_t p[] = { 0x40, 0x10, IDLE };
    C55x *s = load(p, sizeof(p));
    s->r.ac[0] = 0xFFFFFFFFull;
    s->r.st0 &= ~ST0_CARRY;
    run(s, 10);
    CHECK(s->r.st0 & ST0_CARRY);
    uint8_t q[] = { 0x42, 0x10, IDLE };     /* SUB #1, AC0 from 0: borrow */
    s = load(q, sizeof(q));
    s->r.ac[0] = 0;
    run(s, 10);
    CHECK(!(s->r.st0 & ST0_CARRY));
}

/* BSET k4, ST1_55: 0100011E kkkk0011 */
static void test_bset_st1(void)
{
    uint8_t p[] = { 0x46, 0x93,             /* BSET #9 (SATD), ST1_55 */
                    0x46, 0xA3,             /* BSET #10 (M40), ST1_55 */
                    0x46, 0xA2,             /* BCLR #10, ST1_55 */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    run(s, 10);
    CHECK(s->r.st1 & ST1_SATD);
    CHECK(!(s->r.st1 & ST1_M40));
}

static void test_rpt(void)
{
    uint8_t p[] = { 0x4C, 0x03,             /* RPT #3 */
                    0x40, 0x10,             /* ADD #1, AC0: 4 times */
                    0x40, 0x11,             /* ADD #1, AC1: once */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    run(s, 100);
    CHECKEQ(s->r.ac[0], 4);
    CHECKEQ(s->r.ac[1], 1);
}

static void test_block_repeat(void)
{
    uint8_t p[] = { 0x16, 0x00, 0x29,       /* MOV #2, BRC0 */
                    0x4A, 0x82,             /* RPTBLOCAL: last instruction at next+2 */
                    0x40, 0x10,             /* ADD #1, AC0 */
                    0x40, 0x11,             /* ADD #1, AC1   <- last */
                    0x40, 0x12,             /* ADD #1, AC2 (after the loop) */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    run(s, 100);
    CHECKEQ(s->r.ac[0], 3);
    CHECKEQ(s->r.ac[1], 3);
    CHECKEQ(s->r.ac[2], 1);
    CHECKEQ(s->r.loop_level, 0);
    CHECK(!(s->r.st1 & ST1_BRAF));
}

static void test_nested_block_repeat(void)
{
    uint8_t p[] = { 0x16, 0x00, 0x19,       /* 0: MOV #1, BRC0: outer twice */
                    0x16, 0x00, 0x2A,       /* 3: MOV #2, BRC1 (and BRS1): inner 3 times */
                    0x4A, 0x88,             /* 6: RPTBLOCAL outer, last at 8+8 = 16 */
                    0x40, 0x10,             /* 8: ADD #1, AC0 */
                    0x4A, 0x82,             /* 10: RPTBLOCAL inner, last at 12+2 = 14 */
                    0x40, 0x11,             /* 12: ADD #1, AC1 */
                    0x40, 0x12,             /* 14: ADD #1, AC2  <- inner last */
                    0x40, 0x13,             /* 16: ADD #1, AC3  <- outer last */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    run(s, 200);
    CHECKEQ(s->r.ac[0], 2);
    CHECKEQ(s->r.ac[1], 6);
    CHECKEQ(s->r.ac[2], 6);
    CHECKEQ(s->r.ac[3], 2);
}

/* parallel pair: both read before either writes (MOV AC0,AC1 || MOV AC1,AC0 swaps) */
static void test_parallel_pair(void)
{
    uint8_t p[] = { 0x22, 0x01,             /* MOV AC0, AC1 */
                    0x23, 0x10,             /* || MOV AC1, AC0 (E=1) */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    s->r.ac[0] = 0x111;
    s->r.ac[1] = 0x222;
    CHECKEQ(c55x_step(s), C55X_OK);
    CHECKEQ(s->insns, 1);                   /* one step for the pair */
    CHECKEQ(s->r.ac[0], 0x222);
    CHECKEQ(s->r.ac[1], 0x111);
    CHECKEQ(s->r.pc, ORG + 4);
}

static void test_smem_modes(void)
{
    uint8_t p[] = { 0xFB, 0x11, 0x12, 0x34, 0x01, 0x00,    /* MOV #1234h, *abs16(#0100h) */
                    0x76, 0x01, 0x00, 0x88,                /* MOV #0100h, AR0 */
                    0xA4, 0x03,                            /* MOV *AR0+, T0 */
                    0xC5, 0x03,                            /* MOV T1, *AR0+ */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    s->r.t[1] = 0xBEEF;
    run(s, 10);
    CHECKEQ(data[0x100], 0x1234);
    CHECKEQ(s->r.t[0], 0x1234);
    CHECKEQ(data[0x101], 0xBEEF);
    CHECKEQ(s->r.ar[0], 0x102);
}

/* bug: nested loops that end at the same instruction: the outer one was left when the inner one was done, so that the 6630's
 * video encoder transformed one block of six */
static void test_nested_loops_same_end(void)
{
    uint8_t p[] = { 0x16, 0x00, 0x29,       /* 0: MOV #2, BRC0 */
                    0x16, 0x00, 0x3A,       /* 3: MOV #3, BRC1 */
                    0x4A, 0x86,             /* 6: RPTBLOCAL outer, last at 8+6 = 14 */
                    0x40, 0x11,             /* 8: ADD #1, AC1 (outer body) */
                    0x4A, 0x82,             /* 10: RPTBLOCAL inner, last at 12+2 = 14 */
                    0x40, 0x12,             /* 12: ADD #1, AC2 */
                    0x40, 0x13,             /* 14: ADD #1, AC3 (the end of both) */
                    0x40, 0x10,             /* 16: ADD #1, AC0 */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    run(s, 100);
    CHECKEQ(s->r.ac[1], 3);
    CHECKEQ(s->r.ac[2], 12);
    CHECKEQ(s->r.ac[3], 12);
    CHECKEQ(s->r.ac[0], 1);
    CHECKEQ(s->r.loop_level, 0);
}

/* amr_encoder_bits_lost: a block repeat was left when XCC skipped its last instruction, so the 6630's AMR encoder stopped
 * writing a parameter at its first 0 bit and the recorded sound was noise */
static void test_loop_ends_with_skipped_insn(void)
{
    uint8_t p[] = { 0x16, 0x00, 0x39,       /* 0: MOV #3, BRC0 */
                    0x4A, 0x84,             /* 3: RPTBLOCAL, last at 5+4 = 9 */
                    0x40, 0x11,             /* 5: ADD #1, AC1 */
                    0x96, 0x64,             /* 7: XCC TC1 */
                    0x40, 0x12,             /* 9: ADD #1, AC2 (the end) */
                    0x40, 0x10,             /* 11: ADD #1, AC0 */
                    IDLE };
    for (int tc1 = 0; tc1 < 2; tc1++) {
        C55x *s = load(p, sizeof(p));
        s->r.st0 = (uint16_t)((s->r.st0 & ~ST0_TC1) | (tc1 ? ST0_TC1 : 0));
        run(s, 100);
        CHECKEQ(s->r.ac[1], 4);
        CHECKEQ(s->r.ac[2], tc1 ? 4 : 0);
        CHECKEQ(s->r.ac[0], 1);
        CHECKEQ(s->r.loop_level, 0);
    }
}

/* amr_encoder_pitch_too_short: MPYM T3 = Smem, T3, ACx multiplied by the new T3, so Lag_max's test "max1 * 0.85 < max2"
 * was max1 * max1 and the 6630's AMR encoder took the shortest pitch lag */
static void test_mpym_t3_loads_after_multiply(void)
{
    uint8_t p[] = { 0xD3, 0x81, 0x87,       /* MPYM T3 = *AR4, T3, AC0 */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    s->r.st1 |= ST1_FRCT;
    s->r.ar[4] = 0x200;
    data[0x200] = 1182;
    s->r.t[3] = 27853;
    c55x_step(s);
    CHECKEQ(s->r.ac[0], 2 * 1182 * 27853);
    CHECKEQ(s->r.t[3], 1182);
}

/* circular: AR1 with BK03 = 3, BSA01 = 200h: index 2, *AR1+ reads 202h and wraps to 0 */
static void test_circular(void)
{
    uint8_t p[] = { 0xA5, 0x23,             /* MOV *AR1+, T1 */
                    0xA6, 0x23,             /* MOV *AR1+, T2 */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    s->r.st2 |= 1u << 1;                    /* AR1LC */
    s->r.bk03 = 3;
    s->r.bsa01 = 0x200;
    s->r.ar[1] = 2;
    data[0x202] = 0xAAAA;
    data[0x200] = 0x5555;
    run(s, 10);
    CHECKEQ(s->r.t[1], 0xAAAA);
    CHECKEQ(s->r.t[2], 0x5555);
    CHECKEQ(s->r.ar[1], 1);
}

/* dbl(Lmem): the addressed word is the MSW, the other is address ^ 1 */
static void test_lmem_odd(void)
{
    uint8_t p[] = { 0xED, 0x11, 0x08, 0x03, 0x01,          /* MOV dbl(*abs16(#0301h)), AC0 */
                    0xED, 0x11, 0x18, 0x03, 0x02,          /* MOV dbl(*abs16(#0302h)), AC1 */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    data[0x300] = 0x2222;
    data[0x301] = 0x1111;
    data[0x302] = 0x3333;
    data[0x303] = 0x4444;
    run(s, 10);
    CHECKEQ(s->r.ac[0], 0x11112222ull);
    CHECKEQ(s->r.ac[1], 0x33334444ull);
}

/* MPY with FRCT; SMUL saturates 8000h*8000h only with SATD */
static void test_multiply(void)
{
    uint8_t p[] = { 0x58, 0x00, IDLE };
    /* 0101100E DDSSss0%: DD=00, SS=01 (AC1), ss=00 (T0), %=0 -> 0x58, 0x10 */
    p[1] = 0x10;
    C55x *s = load(p, sizeof(p));
    s->r.st1 |= ST1_FRCT;
    s->r.t[0] = 0x4000;
    s->r.ac[1] = 0x40000000;
    run(s, 10);
    CHECKEQ(s->r.ac[0], 0x20000000ull);

    s = load(p, sizeof(p));
    s->r.st1 |= ST1_FRCT | ST1_SATD;
    s->r.st3 |= ST3_SMUL;
    s->r.t[0] = 0x8000;
    s->r.ac[1] = 0xFF80000000ull;           /* HI = 8000h */
    run(s, 10);
    CHECKEQ(s->r.ac[0], 0x7FFFFFFFull);
    CHECK(s->r.st0 & ST0_ACOV0);

    s = load(p, sizeof(p));
    s->r.st1 |= ST1_FRCT;
    s->r.st3 |= ST3_SMUL;
    s->r.t[0] = 0x8000;
    s->r.ac[1] = 0xFF80000000ull;
    run(s, 10);
    CHECKEQ(s->r.ac[0], 0x0080000000ull);   /* no SATD: 2^31, overflow reported */
    CHECK(s->r.st0 & ST0_ACOV0);
}

/* MAC with rounding, RDM=0: add 8000h, clear the low 16 bits */
static void test_mac_round(void)
{
    uint8_t p[] = { 0x56, 0x11, IDLE };     /* MACR AC1, T0, AC0: 0101011E DDSSss0% DD=00 SS=01 ss=00 %=1 */
    C55x *s = load(p, sizeof(p));
    s->r.t[0] = 3;
    s->r.ac[1] = 0x00020000;                /* HI = 2 */
    s->r.ac[0] = 0x00008000;
    run(s, 10);
    CHECKEQ(s->r.ac[0], 0x00010000ull);     /* 8000h + 6 + 8000h -> 10006h & ~FFFFh */
}

static void test_call_ret(void)
{
    /* CALL L16 offset from the next instruction (3): target 3+4 = 7 -> "0x00"? keep it simple: */
    uint8_t q[] = { 0x08, 0x00, 0x06,       /* 0: CALL -> 3+6 = 9 */
                    0x40, 0x11,             /* 3: ADD #1, AC1 */
                    IDLE,                   /* 5..8 */
                    0x40, 0x10,             /* 9: ADD #1, AC0 */
                    0x48, 0x04 };           /* 11: RET */
    C55x *s = load(q, sizeof(q));
    run(s, 20);
    CHECKEQ(s->r.ac[0], 1);
    CHECKEQ(s->r.ac[1], 1);
    CHECKEQ(s->r.sp, 0x8000);
    CHECKEQ(s->r.ssp, 0x9000);
}

/* B L7 and BCC: offsets count from the next instruction */
static void test_branches(void)
{
    uint8_t p[] = { 0x4A, 0x02,             /* 0: B +2 -> 4 */
                    0x40, 0x10,             /* 2: skipped */
                    0x3C, 0x04,             /* 4: MOV #0, T0 */
                    0x04, 0x04, 0x02,       /* 6: BCC +2, T0 == 0  (cond 000 0100 = T0 == 0) -> 11 */
                    0x40, 0x11,             /* 9: skipped */
                    IDLE };                 /* 11 */
    C55x *s = load(p, sizeof(p));
    run(s, 20);
    CHECKEQ(s->r.ac[0], 0);
    CHECKEQ(s->r.ac[1], 0);
    CHECKEQ(s->r.pc, ORG + 15);            /* IDLE at 11 leaves PC on the next instruction */
}

/* XCC false skips the next instruction */
static void test_xcc(void)
{
    uint8_t p[] = { 0x96, 0x14,             /* XCC T0 != 0 (cond 001 0100) */
                    0x40, 0x10,             /* ADD #1, AC0: skipped while T0 == 0 */
                    0x40, 0x11,             /* ADD #1, AC1 */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    run(s, 20);
    CHECKEQ(s->r.ac[0], 0);
    CHECKEQ(s->r.ac[1], 1);
}

/* hardware interrupt: frame, ISR address from the vector, INTM; RETI restores */
static void test_interrupt(void)
{
    uint8_t p[] = { 0x20, 0x20, 0x20, 0x20, IDLE };
    C55x *s = load(p, sizeof(p));
    s->r.ivpd = 0x0200;                     /* vectors at 020000h */
    prog[0x020000 + 5 * 8 + 1] = 0x03;      /* vector 5 -> ISR 030000h */
    /* bytes 4-7 as DSP/BIOS fills them: MOV #5, mmap(@37h) (regression: these bytes ran nowhere before) */
    memcpy(prog + 0x020000 + 5 * 8 + 4, (const uint8_t[]){ 0xE6, 0x6E, 0x05, 0x98 }, 4);
    prog[0x030000] = 0x40;                  /* ADD #1, AC2 */
    prog[0x030001] = 0x12;
    prog[0x030002] = 0x48;                  /* RETI */
    prog[0x030003] = 0x05;
    s->r.ier0 = 1u << 5;
    c55x_step(s);                           /* NOP */
    c55x_set_irq(s, 5, 1);
    c55x_step(s);                           /* takes the interrupt */
    CHECKEQ(s->r.pc, 0x030000);
    CHECK(s->r.st1 & ST1_INTM);
    CHECKEQ(c55x_dread(s, 0x37), 5);        /* the vector's tail ran: MMR 37h holds the vector number */
    CHECK(!(s->r.ifr0 & (1u << 5)));
    c55x_step(s);
    c55x_step(s);                           /* RETI */
    CHECKEQ(s->r.pc, ORG + 1);
    CHECK(!(s->r.st1 & ST1_INTM));
    CHECKEQ(s->r.ac[2], 1);
    CHECKEQ(s->r.sp, 0x8000);
    /* masked by INTM: stays pending */
    s->r.st1 |= ST1_INTM;
    c55x_set_irq(s, 5, 1);
    c55x_step(s);
    CHECKEQ(s->r.pc, ORG + 2);
}

/* NOP_16 (5E80h): a 2-byte NOP the 770's DSP image pads with [inferred]; regression: it was an unknown opcode */
static void test_nop16(void)
{
    uint8_t p[] = { 0x5E, 0x80, 0x5F, 0x80, 0x40, 0x10, IDLE };
    C55x *s = load(p, sizeof(p));
    CHECKEQ(run(s, 10), C55X_IDLE);
    CHECKEQ(s->r.ac[0], 1);
    CHECKEQ(traps, 0);
}

/* PSHBOTH/POPBOTH: low word on SP, high on SSP [inferred]; regression: they trapped */
static void test_pshboth(void)
{
    uint8_t p[] = { 0x50, 0x95,             /* PSHBOTH XAR1 */
                    0x50, 0xA4,             /* POPBOTH XAR2 */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    s->r.ar[1] = 0x1234;
    s->r.arh[1] = 0x56;
    run(s, 10);
    CHECKEQ(s->r.ar[2], 0x1234);
    CHECKEQ(s->r.arh[2], 0x56);
    CHECKEQ(s->r.sp, 0x8000);
    CHECKEQ(s->r.ssp, 0x9000);
    CHECKEQ(traps, 0);
}

/* IDLE is left on an enabled interrupt */
static void test_idle_wakeup(void)
{
    uint8_t p[] = { IDLE, 0x20 };
    C55x *s = load(p, sizeof(p));
    CHECKEQ(c55x_step(s), C55X_IDLE);
    CHECKEQ(c55x_step(s), C55X_IDLE);
    s->r.st1 |= ST1_INTM;
    s->r.ier0 = 1u << 4;
    c55x_set_irq(s, 4, 1);
    CHECKEQ(c55x_step(s), C55X_OK);         /* woke, INTM=1: no ISR, executes the NOP */
    CHECKEQ(s->r.pc, ORG + 5);
}

/* an opcode that decodes but is not implemented traps loudly; so does an unknown one */
static void test_traps(void)
{
    uint8_t p[] = { 0x94, 0x00, 0x20 };     /* RESET (not implemented) */
    C55x *s = load(p, sizeof(p));
    CHECKEQ(c55x_step(s), C55X_TRAP);
    CHECKEQ(traps, 1);
    CHECK(strstr(trap_why, "not implemented") != NULL);
    uint8_t q[] = { 0xFF, 0x10, 0xBB };     /* no row starts with FFh */
    s = load(q, sizeof(q));
    CHECKEQ(c55x_step(s), C55X_TRAP);
    CHECK(strstr(trap_why, "unknown") != NULL);
}

/* regression: the 770 DSP once started at ACC03Fh from a vector read mid-write (BF AC C0 3F, 1 TLB entry); a
 * vector counts only when it reads the same twice */
static void test_boot_vector_stable(void)
{
    C55xBootWatch w = { 0 };
    CHECKEQ(c55x_boot_stable(&w, 0xacc03f), 0);      /* garbage, seen once */
    CHECKEQ(c55x_boot_stable(&w, 0xfffe00), 0);      /* the real one, first read */
    CHECKEQ(c55x_boot_stable(&w, 0xfffe00), 0xfffe00);
    CHECKEQ(c55x_boot_stable(&w, 0), 0);
    CHECKEQ(c55x_boot_stable(&w, 0), 0);             /* zero is never a vector */
}

/* regression: the 770 kernel stopped at 101700h in _DEV_match on 8E 21 8B 10 C5 60, taken for a reserved opcode;
 * it is the fused pair MOV XAR4,dbl(*AR1) || AADD T2,AR0 [verified: dis55 4.4.1] */
/* regression: EB 00 B5 (MOV XAR3,dbl(@#00h), hundreds in the 770 image) ran as MOV RETA,dbl(Lmem), because Table
 * 6-1 gives RETA as EB xxxx01xx and XAsrc under EDh; dis55: RETA is EB xxxx0100, XAsrc EB XSSS0101 */
static void test_eb_xar_store(void)
{
    uint8_t b[] = { 0xEB, 0x00, 0xB5, 0x14, 0x91, 0xF1, IDLE };   /* + AMOV XAR1,XAR7 */
    C55x *s = load(b, sizeof(b));
    s->r.arh[3] = 0x05;
    s->r.ar[3] = 0x6789;
    s->r.reta = 0x111111;
    s->r.arh[1] = 0x02;
    s->r.ar[1] = 0xABCD;
    uint32_t dp = s->r.dp = 0x200;          /* DP 0 would write the IFR0 register */
    run(s, 3);
    CHECKEQ(traps, 0);
    CHECKEQ(c55x_dread(s, dp), 0x0005);
    CHECKEQ(c55x_dread(s, dp + 1), 0x6789);
    CHECKEQ(s->r.arh[7], 0x02);
    CHECKEQ(s->r.ar[7], 0xABCD);
}

/* regression: DSP/BIOS's _init_icache sets ST3 CACLR (BSET ST3_CACLR = 46 D7) and polls bit 13 of ST3 (data word 4)
 * until the flush is done; with no cache model the bit stayed set and the 770 kernel spun there forever */
static void test_caclr_completes(void)
{
    uint8_t b[] = { 0x46, 0xD7, 0xDC, 0x11, 0xD0, 0x00, 0x04, IDLE };    /* BSET ST3_CACLR; BTST #13,*abs16(#4),TC1 */
    C55x *s = load(b, sizeof(b));
    run(s, 3);
    CHECKEQ(traps, 0);
    CHECKEQ(s->r.st3 & ST3_CACLR, 0);
    CHECKEQ(s->r.st0 & ST0_TC1, 0);
}

/* BSET/BCLR/BNOT/BTST/BTSTP Baddr, src (were not implemented; the 770 kernel stopped at 10E13Bh in _init_wdt on
 * EC 00 90 = BSET @#00h,AR1) */
static void test_baddr(void)
{
    uint8_t b[] = { 0xEC, 0x00, 0x90,           /* BSET @#00h,AR1 */
                    0xEC, 0x06, 0x92,           /* BCLR @#03h,AR1 */
                    0xEC, 0x0A, 0x96,           /* BNOT @#05h,AR1 */
                    0xEC, 0x0A, 0x98,           /* BTST @#05h,AR1,TC1 */
                    0xEC, 0x02, 0x94,           /* BTSTP @#01h,AR1: TC1 = bit 1, TC2 = bit 2 */
                    IDLE };
    C55x *s = load(b, sizeof(b));
    s->r.ar[1] = 0x000E;                        /* bits 1, 2, 3 */
    run(s, 6);
    CHECKEQ(traps, 0);
    CHECKEQ(s->r.ar[1], 0x0027);                /* +bit0, -bit3, +bit5 */
    CHECK(s->r.st0 & ST0_TC1);
    CHECK(s->r.st0 & ST0_TC2);
}

/* MPYMK / MACMK (were not implemented; the 770 kernel stopped at 10A625h on MPYMK *(#089f6eh),#34,AC0) */
static void test_mpymk(void)
{
    uint8_t b[] = { 0xF8, 0x31, 0x22, 0x00, 0x00, 0x10, 0x00,   /* MPYMK *(#001000h),#34,AC0 */
                    0xF8, 0x31, 0xFE, 0x14, 0x00, 0x10, 0x00,   /* MACMK *(#001000h),#-2,AC0,AC1 */
                    IDLE };
    C55x *s = load(b, sizeof(b));
    c55x_dwrite(s, 0x1000, 32);
    run(s, 3);
    CHECKEQ(traps, 0);
    CHECKEQ((int64_t)s->r.ac[0], 32 * 34);
    CHECKEQ((int64_t)s->r.ac[1], 32 * 34 - 64);
}

/* E3h bit operations on memory (were not implemented; the 770 kernel stopped at 1026F1h in CLK_F_start32 on
 * BSET T1,port(#02800h)) */
static void test_bitmem(void)
{
    uint8_t b[] = { 0xE3, 0x11, 0x5C, 0x10, 0x00,   /* BSET T1,*abs16(#1000h)      (T1 = 5) */
                    0xE3, 0x11, 0x00, 0x10, 0x00,   /* BTSTSET #0,*abs16(#1000h),TC1 */
                    0xE3, 0x11, 0x56, 0x10, 0x00,   /* BTSTCLR #5,*abs16(#1000h),TC2 */
                    IDLE };
    C55x *s = load(b, sizeof(b));
    s->r.t[1] = 5;
    run(s, 4);
    CHECKEQ(traps, 0);
    CHECKEQ(c55x_dread(s, 0x1000), 0x0001);         /* bit 5 set then cleared, bit 0 set */
    CHECK(!(s->r.st0 & ST0_TC1));                   /* bit 0 was clear */
    CHECK(s->r.st0 & ST0_TC2);                      /* bit 5 was set */
}

/* regression: an XCC after an instruction conditions THAT instruction (dis55 pairs them: eb41c5_9e64 = XCC TC1 ||
 * MOV XAR4,dbl(*AR2)). The core ran the MOV unconditionally and applied the condition to the next unit, so
 * DSP/BIOS's _MEM_alloc unlinked a partly used free block and the 770's second allocation failed (78C0 00FE) */
static void test_xcc_after_insn(void)
{
    uint8_t b[] = { 0x3C, 0x59, 0x9E, 0x64,        /* XCC TC1 || MOV #5,AR1   (TC1 = 0: skipped) */
                    0x3C, 0x6A, 0x9E, 0x74,        /* XCC !TC1 || MOV #6,AR2  (runs) */
                    0x3C, 0x7B,                    /* MOV #7,AR3 (always: not the condition's) */
                    IDLE };
    C55x *s = load(b, sizeof(b));
    s->r.st0 &= ~ST0_TC1;
    run(s, 4);
    CHECKEQ(traps, 0);
    CHECKEQ(s->r.ar[1], 0);
    CHECKEQ(s->r.ar[2], 6);
    CHECKEQ(s->r.ar[3], 7);
}

/* regression: 96h/97h XCC conditions the instruction AFTER it (_QUE_get: XCC !TC1 / BCLR ST1_INTM); the 9Eh/9Fh
 * rule had paired it with the instruction before, so the 770 kernel's _QUE_get skipped its last store */
static void test_xcc96_before_insn(void)
{
    uint8_t b[] = { 0x3C, 0x59,                    /* MOV #5,AR1 (unconditional) */
                    0x96, 0x64,                    /* XCC TC1 (TC1 = 0) */
                    0x3C, 0x6A,                    /* MOV #6,AR2: skipped */
                    0x3C, 0x7B,                    /* MOV #7,AR3 */
                    IDLE };
    C55x *s = load(b, sizeof(b));
    s->r.st0 &= ~ST0_TC1;
    run(s, 5);
    CHECKEQ(traps, 0);
    CHECKEQ(s->r.ar[1], 5);
    CHECKEQ(s->r.ar[2], 0);
    CHECKEQ(s->r.ar[3], 7);
}

/* EXP (was not implemented; the 770 kernel stopped in SWI_F_run at 101FB1h on EXP AC1,T1) */
static void test_exp(void)
{
    static const struct { uint64_t ac; int16_t t; } c[] = {
        { 0x0000000001ull, 30 }, { 0x0000008000ull, 15 }, { 0x0040000000ull, 0 }, { 0x0080000000ull, -1 },
        { 0xFFFFFFFFFFull, 31 }, { 0xFF80000000ull, 0 }, { 0xFFC0000000ull, 1 }, { 0, 0 },
    };
    for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        uint8_t b[] = { 0x10, 0x18, 0x10, IDLE };        /* EXP AC1,T1 */
        C55x *s = load(b, sizeof(b));
        s->r.ac[1] = c[i].ac;
        run(s, 2);
        CHECKEQ(traps, 0);
        CHECKEQ((int16_t)s->r.t[1], c[i].t);
    }
}

/* DSP/BIOS _QUE_put body (queue XAR0, element XAR1): links of a doubly linked list through dbl() with *AR1+,
 * *+AR0(#2), *AR1- [the 770 kernel's ready queue went wrong] */
static void test_que_put(void)
{
    uint8_t b[] = { 0xEB, 0x23, 0x85,                     /* MOV XAR0,dbl(*AR1+) */
                    0xED, 0x0F, 0xAF, 0x00, 0x02,         /* MOV dbl(*+AR0(#0002h)),XAR2 */
                    0xEB, 0x25, 0xA5,                     /* MOV XAR2,dbl(*AR1-) */
                    0xEB, 0x41, 0x95,                     /* MOV XAR1,dbl(*AR2) */
                    0xEB, 0x01, 0x95,                     /* MOV XAR1,dbl(*AR0) */
                    IDLE };
    C55x *s = load(b, sizeof(b));
    /* empty queue at 0x100: next = prev = 0x100; element at 0x200 */
    c55x_dwrite(s, 0x100, 0); c55x_dwrite(s, 0x101, 0x100);
    c55x_dwrite(s, 0x102, 0); c55x_dwrite(s, 0x103, 0x100);
    s->r.arh[0] = 0; s->r.ar[0] = 0x100;
    s->r.arh[1] = 0; s->r.ar[1] = 0x200;
    s->r.st2 |= 0x8000;                     /* ARMS = 1, as the 770 kernel runs (ST2 = F000h) */
    run(s, 6);
    CHECKEQ(traps, 0);
    CHECKEQ(c55x_dread(s, 0x101), 0x200);   /* queue->next */
    CHECKEQ(c55x_dread(s, 0x103), 0x200);   /* queue->prev */
    CHECKEQ(c55x_dread(s, 0x201), 0x100);   /* elem->next */
    CHECKEQ(c55x_dread(s, 0x203), 0x100);   /* elem->prev */
    CHECKEQ(s->r.ar[1], 0x200);
    CHECKEQ(s->r.ar[0], 0x102);
}

static void test_fused_devmatch(void)
{
    uint8_t b[] = { 0x8E, 0x21, 0x8B, 0x10, 0xC5, 0x60, IDLE };
    C55xInsn in;
    CHECKEQ(c55x_decode(b, 6, &in), 6);
    uint8_t h1[12], h2[12];
    int l1, l2;
    CHECKEQ(c55x_unfuse(b, 6, h1, &l1, h2, &l2), 6);
    CHECKEQ(l1, 3);
    CHECKEQ(l2, 3);
    CHECK(!memcmp(h1, "\xEB\x21\xC5", 3));          /* MOV XAR4,dbl(*AR1) [masm55] */
    CHECK(!memcmp(h2, "\x14\x60\x80", 3));          /* AADD T2,AR0 [masm55] */
    C55x *s = load(b, sizeof(b));
    s->r.arh[4] = 0x12;
    s->r.ar[4] = 0x3456;
    s->r.arh[1] = 0;
    s->r.ar[1] = 0x0200;
    s->r.t[2] = 5;
    s->r.ar[0] = 0x10;
    CHECKEQ(c55x_step(s), C55X_OK);
    CHECKEQ(traps, 0);
    CHECKEQ(c55x_dread(s, 0x200), 0x0012);
    CHECKEQ(c55x_dread(s, 0x201), 0x3456);
    CHECKEQ(s->r.ar[0], 0x15);
    CHECKEQ(s->r.pc, ORG + 6);
}

/* one fused pair per family rebuilds the two ordinary encodings masm55 gives for dis55's halves */
static void test_fused_rebuild(void)
{
    static const struct { uint8_t f[6]; int fl; uint8_t h1[4]; int l1; uint8_t h2[4]; int l2; } t[] = {
        /* MOV T3,*AR1 || AADD #2,AR1 */
        { { 0x8C, 0x21, 0x97, 0x14, 0x02 }, 5, { 0xC7, 0x21 }, 2, { 0x14, 0x02, 0x94 }, 3 },
        /* MOV *AR0,AR4 || MOV T2,*AR2 */
        { { 0x8A, 0x01, 0x0C, 0xC6 }, 4, { 0xAC, 0x01 }, 2, { 0xC6, 0x41 }, 2 },
        /* ADD *AR3,AC0,T1 || MOV AC0,*AR2+ */
        { { 0x8D, 0x61, 0x16, 0xC0, 0x50 }, 5, { 0xD6, 0x61, 0x50 }, 3, { 0xC0, 0x43 }, 2 },
        /* MACM *(AR1+AR0),*CDP,AC0 || MOV AC2 << #-8,*(AR2+AR0): masm55 refuses the pair, dis55 shows it */
        { { 0x8D, 0x2D, 0x31, 0xE9, 0x04, 0xB8 }, 6, { 0xD1, 0x27, 0x04 }, 3, { 0xE9, 0x47, 0xB8 }, 3 },
        /* MOV dbl(*AR0),AC2 || AMOV XAR0,XAR6 (dis55 only) */
        { { 0x8E, 0x01, 0xED, 0x19, 0x28, 0x81 }, 6, { 0xED, 0x01, 0x28 }, 3, { 0x14, 0x81, 0xE1 }, 3 },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        uint8_t h1[12], h2[12];
        int l1 = 0, l2 = 0;
        CHECKEQ(c55x_unfuse(t[i].f, t[i].fl, h1, &l1, h2, &l2), t[i].fl);
        CHECKEQ(l1, t[i].l1);
        CHECKEQ(l2, t[i].l2);
        CHECK(!memcmp(h1, t[i].h1, t[i].l1));
        CHECK(!memcmp(h2, t[i].h2, t[i].l2));
    }
    uint8_t junk[] = { 0x88, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    C55xInsn in;
    CHECKEQ(c55x_decode(junk, sizeof(junk), &in), 0);    /* no form: still refused */
}

/* MOV T3,*AR1 || AADD #2,AR1: both halves see AR1 before the pair (the store goes to the old address) */
static void test_fused_store_advance(void)
{
    uint8_t b[] = { 0x8C, 0x21, 0x97, 0x14, 0x02, IDLE };
    C55x *s = load(b, sizeof(b));
    s->r.t[3] = 0x55;
    s->r.arh[1] = 0;
    s->r.ar[1] = 0x300;
    CHECKEQ(c55x_step(s), C55X_OK);
    CHECKEQ(c55x_dread(s, 0x300), 0x55);
    CHECKEQ(s->r.ar[1], 0x302);
    CHECKEQ(s->r.pc, ORG + 5);
}

/* the MMRs are data words 0-5Fh: MOV via *abs16(#3) reads ST1_55 */
static void test_mmr(void)
{
    uint8_t p[] = { 0xA4, 0x11, 0x00, 0x03,                /* MOV *abs16(#0003h), T0 */
                    0xFB, 0x11, 0x00, 0x05, 0x00, 0x21,    /* MOV #5, *abs16(#0021h) = T1 */
                    IDLE };
    C55x *s = load(p, sizeof(p));
    run(s, 10);
    CHECKEQ(s->r.t[0], s->r.st1);
    CHECKEQ(s->r.t[1], 5);
}

/* trace mode prints one line per instruction */
static int tlines;
static void tracecb(void *o, const char *l) { (void)o; tlines++; if (tlines <= 3) printf("  trace: %s\n", l); }

static void test_trace(void)
{
    static C55xBus tbus;
    tbus = bus;
    tbus.trace = tracecb;
    uint8_t p[] = { 0x3C, 0x50, 0x22, 0x01, 0x23, 0x10, IDLE };
    memset(prog, 0, sizeof(prog));
    memcpy(prog + ORG, p, sizeof(p));
    prog[0xFFFF01] = 0x01;
    c55x_init(&cpu, &tbus);
    c55x_reset(&cpu);
    cpu.trace = 1;
    tlines = 0;
    c55x_run(&cpu, 10);
    CHECKEQ(tlines, 4);                     /* MOV, MOV || MOV, IDLE */
}

/* Regression: the 770's DSP timer fired its first tick at once when started more than 1 ms after the DSP's boot,
 * so DSP/BIOS ran _prd_10ms -> _TSK_yield before TSK_startup and _KNL_run later called a queue head (089C7Ch). */
static void test_timer_starts_on_start_bit(void)
{
    int64_t next = 1000;                                        /* set at the DSP's boot (time 0) */
    next = c55_timer_after_write(0x0000, 0x0020, 50000, next);  /* period set-up, not started */
    CHECKEQ(next, 1000);
    next = c55_timer_after_write(0x0020, 0x0021, 50000, next);  /* started at 50 ms: first tick 1 ms later */
    CHECKEQ(next, 51000);
    next = c55_timer_after_write(0x0021, 0x0023, 50500, next);  /* already running: unchanged */
    CHECKEQ(next, 51000);
    next = c55_timer_after_write(0x0023, 0x0022, 50600, next);  /* stopped */
    next = c55_timer_after_write(0x0022, 0x0023, 70000, next);  /* restarted */
    CHECKEQ(next, 71000);
}

/* ---- regressions found by running the 770's DSP/BIOS and TI's own examples (tools/c55x/spru374_check.py) ---- */

/* the operands every case below starts from; one unit is executed */
static C55x *one(const uint8_t *code, int n)
{
    C55x *s = load(code, n);
    s->r.ar[1] = 0x1000;
    s->r.ar[3] = 0x2000;
    s->r.ar[5] = 0x3000;
    s->r.t[0] = 6;
    return s;
}
#define ONE(...) one((const uint8_t[]){ __VA_ARGS__, IDLE }, sizeof((const uint8_t[]){ __VA_ARGS__, IDLE }))

/* the first timer tick came before TSK_startup: a write to IFR0/IFR1 stored the value; it clears the 1 bits */
static void test_ifr_write_one_clears(void)
{
    C55x *s = ONE(0xE6, 0x11, 0xFF, 0x00, 0x01);
    s->r.ifr0 = 0x0024;
    c55x_dwrite(s, 1, 0x0020);
    CHECKEQ(s->r.ifr0, 0x0004);
    s->r.ifr1 = 0x0081;
    c55x_dwrite(s, 0x46, 0xFFFF);
    CHECKEQ(s->r.ifr1, 0);
}

/* the mailbox SWI never ran: D7h (register - memory) and D8h (memory - register) SUB were swapped */
static void test_sub_smem_direction(void)
{
    C55x *s = ONE(0xD7, 0x21, 0x10);            /* SUB *AR1, AC0, AC1 = AC0 - mem */
    data[0x1000] = 3;
    s->r.ac[0] = 10;
    c55x_step(s);
    CHECKEQ(s->r.ac[1], 7);
    s = ONE(0xD8, 0x21, 0x10);                  /* SUB AC0, *AR1, AC1 = mem - AC0 */
    data[0x1000] = 30;
    s->r.ac[0] = 10;
    c55x_step(s);
    CHECKEQ(s->r.ac[1], 20);
}

/* 9Fh "insn || XCC cond" conditioned its partner; it conditions the next unit */
static void test_xcc_9f_conditions_next(void)
{
    for (int tc = 0; tc < 2; tc++) {
        C55x *s = ONE(0x40, 0x10, 0x9F, 0x64, 0x40, 0x11, 0x40, 0x12);  /* ADD #1,AC0 || XCC TC1; ADD #1,AC1; ADD #1,AC2 */
        s->r.st0 = tc ? ST0_TC1 : 0;
        run(s, 10);
        CHECKEQ(s->r.ac[0], 1);
        CHECKEQ(s->r.ac[1], tc);
        CHECKEQ(s->r.ac[2], 1);
    }
}

/* XCCPART false: the pointer still moves, memory does not change */
static void test_xccpart_address_phase(void)
{
    C55x *s = ONE(0x20, 0x9F, 0xE4, 0xE6, 0x63, 0x01);  /* NOP || XCCPART TC1; MOV #1, *AR3+ */
    s->r.st0 = 0;
    data[0x2000] = 0x55;
    run(s, 10);
    CHECKEQ(data[0x2000], 0x55);
    CHECKEQ(s->r.ar[3], 0x2001);
}

/* SEM_post took the semaphore itself for a waiting task: MOV XAR3,dbl(*AR5) || AADD #10,AR3 stored the AR3 before the
 * AADD, which runs in the earlier address phase (DSP/BIOS _SEM_pendEnterKnl 100A45h) */
/* AADD / ASUB of 23-bit pointers ran as their 16-bit forms and lost the carry into the upper half: the Nokia 6630's DSP
 * program took its shared memory's output buffer for 008026h instead of 088026h and aborted on an empty message */
static void test_aadd_xar_carries(void)
{
    C55x *s = ONE(0x14, 0x81, 0xB0);                /* AADD XAR0,XAR3 (2DD6C0h) */
    s->r.arh[0] = 0x08, s->r.ar[0] = 0x0154;
    s->r.arh[3] = 0x00, s->r.ar[3] = 0x7ED2;
    c55x_step(s);
    CHECKEQ(traps, 0);
    CHECKEQ(s->r.arh[3], 0x08);
    CHECKEQ(s->r.ar[3], 0x8026);
    s = ONE(0x14, 0xA1, 0xB0);                      /* a carry out of the lower half */
    s->r.arh[2] = 0x01, s->r.ar[2] = 0x9000;
    s->r.arh[3] = 0x10, s->r.ar[3] = 0x8000;
    c55x_step(s);
    CHECKEQ(s->r.arh[3], 0x12);
    CHECKEQ(s->r.ar[3], 0x1000);
    s = ONE(0x14, 0xA1, 0xB2);                      /* ASUB XAR2,XAR3 */
    s->r.arh[2] = 0x01, s->r.ar[2] = 0x9000;
    s->r.arh[3] = 0x10, s->r.ar[3] = 0x8000;
    c55x_step(s);
    CHECKEQ(s->r.arh[3], 0x0E);
    CHECKEQ(s->r.ar[3], 0xF000);
    /* fused with a store: MOV XAR3,dbl(@#0ah) || AADD XAR2,XAR3 */
    s = ONE(0x8E, 0x14, 0xBB, 0x10, 0xB5, 0xA1);
    s->r.arh[2] = 0x17, s->r.ar[2] = 0x0004;
    s->r.arh[3] = 0x00, s->r.ar[3] = 0x0010;
    c55x_step(s);
    CHECKEQ(traps, 0);
    CHECKEQ(s->r.arh[3], 0x17);
    CHECKEQ(s->r.ar[3], 0x0014);
}

static void test_pair_aadd_before_store_value(void)
{
    C55x *s = ONE(0x8E, 0xA1, 0xBB, 0x14, 0xB5, 0x0A);
    c55x_step(s);
    CHECKEQ(traps, 0);
    CHECKEQ(data[0x3001], 0x200A);
    CHECKEQ(s->r.ar[3], 0x200A);
    /* ... but an address in the partner comes from the old pointer: MOV T3,*AR1 || AADD #2,AR1 (1038DAh) */
    s = ONE(0x8C, 0x21, 0x97, 0x14, 0x02);
    s->r.t[3] = 0x77;
    c55x_step(s);
    CHECKEQ(traps, 0);
    CHECKEQ(data[0x1000], 0x77);
    CHECKEQ(data[0x1002], 0);
    CHECKEQ(s->r.ar[1], 0x1002);
    /* register to register: ASUB #4,AR5 || MOV AR5,T1 (_MEM_alloc's tail, 100774h) */
    s = ONE(0x14, 0x04, 0xD6, 0x23, 0xD5);
    c55x_step(s);
    CHECKEQ(s->r.ar[5], 0x2FFC);
    CHECKEQ(s->r.t[1], 0x2FFC);
    /* two address-phase instructions still swap: AMOV AR6,AR1 || AMOV AR1,AR6 (11200Eh) */
    s = ONE(0x14, 0xE0, 0x91, 0x15, 0x90, 0xE9);
    s->r.ar[6] = 0x66;
    c55x_step(s);
    CHECKEQ(s->r.ar[1], 0x66);
    CHECKEQ(s->r.ar[6], 0x1000);
}

/* CARRY of ABS, NEG and SFTL was left alone */
static void test_carry_of_abs_neg_sftl(void)
{
    C55x *s = ONE(0x34, 0x01);                  /* NEG AC0, AC1 */
    s->r.st0 = 0;
    c55x_step(s);
    CHECK(s->r.st0 & ST0_CARRY);                /* only zero leaves no borrow */
    s = ONE(0x34, 0x01);
    s->r.st0 = ST0_CARRY;
    s->r.ac[0] = 1;
    c55x_step(s);
    CHECK(!(s->r.st0 & ST0_CARRY));
    CHECKEQ(s->r.ac[1], 0xFFFFFFFFFFull);
    s = ONE(0x50, 0x00);                        /* SFTL AC0, #1: bit 31 goes to CARRY, the guard bits to 0 */
    s->r.st0 = 0;
    s->r.ac[0] = 0x8FE3405678ull;
    c55x_step(s);
    CHECKEQ(s->r.ac[0], 0x00C680ACF0ull);
    CHECK(s->r.st0 & ST0_CARRY);
}

/* POP into an accumulator cleared bits 39-16 */
static void test_pop_keeps_high_part(void)
{
    C55x *s = ONE(0x50, 0x02);                  /* POP AC0 */
    s->r.ac[0] = 0x1234567890ull;
    data[0x8000] = 0xABCD;
    c55x_step(s);
    CHECKEQ(s->r.ac[0], 0x123456ABCDull);
    CHECKEQ(s->r.sp, 0x8001);
}

/* loading BRC1 left BRS1, the value the inner loop is reloaded from, unchanged */
static void test_brc1_loads_brs1(void)
{
    C55x *s = ONE(0x52, 0x4D);                  /* MOV T0, BRC1 */
    c55x_step(s);
    CHECKEQ(s->r.brc1, 6);
    CHECKEQ(s->r.brs1, 6);
}

/* SWAPP was a trap */
static void test_swapp(void)
{
    C55x *s = ONE(0x5E, 0x18);                  /* SWAPP AR0, AR2 */
    for (int i = 0; i < 4; i++) {
        s->r.ar[i] = (uint16_t)(0x10 + i);
    }
    c55x_step(s);
    CHECKEQ(s->r.ar[0], 0x12);
    CHECKEQ(s->r.ar[1], 0x13);
    CHECKEQ(s->r.ar[2], 0x10);
    CHECKEQ(s->r.ar[3], 0x11);
}

/* SATR left FFFFh in the low half of a saturated value */
static void test_satr_clears_low(void)
{
    C55x *s = ONE(0x54, 0x4D);                  /* SATR AC0, AC1 */
    s->r.ac[0] = 0x7FFF8000;
    c55x_step(s);
    CHECKEQ(s->r.ac[1], 0x7FFF0000);
    CHECK(s->r.st0 & ST0_ACOV1);
}

/* c55x_run's loop check: a pure polling loop ends the slice, one that writes or counts does not, and an interrupt or
 * a change of memory between two calls still gets out of it */
static void test_poll_loop_skipped(void)
{
    uint8_t p[] = { 0xA9, 0x61, 0x04, 0x09, 0xFB, 0x40, 0x10, IDLE };   /* MOV *AR3,AR1; BCC #-5,AR1==#0; ADD #1,AC0 */
    C55x *s = load(p, sizeof(p));
    s->r.ar[3] = 0x2000;
    CHECKEQ(c55x_run(s, 1000000), C55X_OK);
    CHECK(s->insns < 100);
    CHECKEQ(s->spins, 1);
    data[0x2000] = 1;
    CHECKEQ(c55x_run(s, 1000), C55X_IDLE);
    CHECKEQ(s->r.ac[0], 1);
    uint8_t q[] = { 0xE6, 0x61, 0x00, 0x04, 0x09, 0xFA, IDLE };         /* MOV #0,*AR3; BCC #-6,AR1==#0: writes */
    s = load(q, sizeof(q));
    s->r.ar[3] = 0x2000;
    CHECKEQ(c55x_run(s, 1000), C55X_OK);
    CHECKEQ(s->insns, 1000);
    CHECKEQ(s->spins, 0);
}

/* the decode memo must notice code that was replaced at the same address */
static void test_decode_memo_checks_bytes(void)
{
    C55x *s = ONE(0x40, 0x10);
    c55x_step(s);
    CHECKEQ(s->r.ac[0], 1);
    prog[ORG] = 0x42;                           /* SUB #1, AC0 */
    s->r.pc = ORG;
    c55x_step(s);
    CHECKEQ(s->r.ac[0], 0);
}

/* sound came out as noise: in a fused word with dual-operand pointers (_a_mumdrc_qmf_resynthesize, 110C4Fh) *(AR6+T1)
 * ran as *AR6(short(#1)) when ARMS = 1; a fused word with an ordinary pointer byte still follows ARMS */
static void test_fused_dual_pointer_ignores_arms(void)
{
    for (int arms = 0; arms < 2; arms++) {
        /* MOV dbl(*AR4(T0)),AC1 || MOV AC1,dbl(*(AR6+T1)) */
        C55x *s = ONE(0x8E, 0x9F, 0x4D, 0xEB, 0x18, 0x18);
        s->r.st2 = (uint16_t)(arms ? s->r.st2 | ST2_ARMS : s->r.st2 & ~ST2_ARMS);
        s->r.ar[4] = 0x4000;
        s->r.ar[6] = 0x6000;
        s->r.t[0] = 2;
        s->r.t[1] = 1;
        s->r.ac[1] = 0x12345678;
        data[0x4002] = 0x0011;
        data[0x4003] = 0x2233;
        c55x_step(s);
        CHECKEQ(traps, 0);
        CHECKEQ(s->r.ac[1], 0x00112233);
        CHECKEQ(data[0x6000], 0x1234);
        CHECKEQ(data[0x6001], 0x5678);
        CHECKEQ(s->r.ar[6], 0x6001);
    }
    C55x *s = ONE(0x8E, 0xBD, 0xBB, 0x14, 0xB5, 0x04);  /* MOV XAR3,dbl(*AR5(short(#6))) || AADD #4,AR3 */
    s->r.st2 |= ST2_ARMS;
    c55x_step(s);
    CHECKEQ(data[0x3007], 0x2004);
    CHECKEQ(s->r.ar[5], 0x3000);
}

/* _EAP_copyChToCh 108B05h: the third byte of this pair is 9Ah, the code of the port-write qualifier.  It was taken for one,
 * so the load read an I/O port, the rest of every sound block counted as empty and the music came out in pieces */
static void test_fused_pair_middle_byte_is_no_qualifier(void)
{
    C55x *s = ONE(0x8A, 0x04, 0x9A, 0x18, 0xA0);        /* MOV @#02h,AR2 || AADD AR2,AR1 */
    s->r.st1 |= ST1_CPL;
    s->r.sp = 0x7000;
    data[0x7002] = 0x00DC;
    s->r.ar[1] = 0xD000;
    s->r.ar[2] = 0x0040;
    c55x_step(s);
    CHECKEQ(traps, 0);
    CHECKEQ(s->r.ar[2], 0x00DC);
    CHECKEQ(s->r.ar[1], 0xD040);
}

/* the same filters: the suffix 98h of a dual MAC takes LO(Cmem) for the first operation, HI(Cmem) for the second */
static void test_dualmac_hi_lo_coefficients(void)
{
    /* MPY uns(*AR7-),LO(*CDP),AC2 :: MPY uns(*AR6-),HI(*CDP),AC0 */
    C55x *s = ONE(0x82, 0xEB, 0x20, 0xA0, 0x98);
    s->r.ar[7] = 0x7000;
    s->r.ar[6] = 0x6000;
    s->r.cdp = 0x5000;
    data[0x7000] = 10;
    data[0x6000] = 100;
    data[0x5000] = 3;                           /* HI */
    data[0x5001] = 7;                           /* LO */
    c55x_step(s);
    CHECKEQ(traps, 0);
    CHECKEQ(s->r.ac[2], 70);
    CHECKEQ(s->r.ac[0], 300);
    CHECKEQ(s->r.ar[7], 0x6FFF);
}

/* ---- the DSP's DMA controller as the 770's board models it (src/qemu-ngage/hw/arm/nokia770_dsp_dma.h) ---- */
static uint16_t dma_mem[256], dma_port[16];
static int dma_writes;
static uint16_t dma_rd(void *o, int port, uint32_t a) { (void)o; return port == 3 ? 0 : dma_mem[a / 2 & 255]; }
static void dma_wr(void *o, int port, uint32_t a, uint16_t v)
{
    (void)o;
    dma_writes++;
    if (port == 3) {
        dma_port[a / 2 & 15] = v;
    } else {
        dma_mem[a / 2 & 255] = v;
    }
}
static const C55DmaBus dma_bus = { NULL, dma_rd, dma_wr, NULL };

#define DMA1 (C55_DMA_BASE + 0x20)
#define DMA_XMIT(d) c55_dma_event(d, C55_EVT_XMIT1, &dma_bus)

/* channel 1 as _Configure_DMA sets it for playing: frames of 2 words to DXR2, DXR1 (byte address 4) at each event */
static void dma_play(C55Dma *d, int frames, uint16_t cicr, uint16_t ccr)
{
    memset(d, 0, sizeof(*d));
    dma_writes = 0;
    for (int i = 0; i < 256; i++) {
        dma_mem[i] = (uint16_t)(0x100 + i);
    }
    c55_dma_write(d, DMA1 + DMA_CSDP, 3 << 9 | 1);          /* 16-bit elements, destination: peripherals */
    c55_dma_write(d, DMA1 + DMA_CICR, cicr);
    c55_dma_write(d, DMA1 + DMA_CSSA_L, 0x20);              /* words 10h... */
    c55_dma_write(d, DMA1 + DMA_CDSA_L, 4);
    c55_dma_write(d, DMA1 + DMA_CEN, 2);
    c55_dma_write(d, DMA1 + DMA_CFN, (uint16_t)frames);
    c55_dma_write(d, DMA1 + DMA_CDEI, 1);
    c55_dma_write(d, DMA1 + DMA_CDFI, (uint16_t)-3);
    c55_dma_write(d, DMA1 + DMA_CCR, ccr);
}

static void test_dma_frames_and_interrupts(void)
{
    C55Dma d;
    dma_play(&d, 4, C55_DMA_BLOCK | C55_DMA_LAST | C55_DMA_HALF, 0xD9E8);       /* CCR [V 770 program] */
    CHECKEQ(c55_dma_event(&d, C55_EVT_RECV1, &dma_bus), 0); /* another event: nothing */
    CHECKEQ(dma_writes, 0);
    CHECKEQ(DMA_XMIT(&d), 0);
    CHECKEQ(dma_port[2], 0x110);
    CHECKEQ(dma_port[3], 0x111);
    CHECKEQ(DMA_XMIT(&d), 2);                               /* half the frames: channel 1's bit */
    CHECKEQ(dma_port[2], 0x112);                            /* the frame index goes back to DXR2 */
    CHECKEQ(c55_dma_read(&d, DMA1 + DMA_CSR), C55_DMA_HALF);
    CHECKEQ(c55_dma_read(&d, DMA1 + DMA_CSR), 0);           /* reading clears */
    CHECKEQ(DMA_XMIT(&d), 0);
    CHECKEQ(DMA_XMIT(&d), 2);
    CHECKEQ(c55_dma_read(&d, DMA1 + DMA_CSR), C55_DMA_BLOCK | C55_DMA_LAST);
}

/* The model took a register set and left ENDPROG set, so at the end of a block it started again from the old address,
 * before the interrupt routine could write the next: the DSP then refilled the half that was still playing. */
static void test_dma_waits_for_endprog(void)
{
    C55Dma d;
    dma_play(&d, 2, C55_DMA_BLOCK, 0xD9E8);
    CHECKEQ(c55_dma_read(&d, DMA1 + DMA_CCR) & C55_DMA_ENDPROG, 0);
    DMA_XMIT(&d);
    CHECKEQ(DMA_XMIT(&d), 2);
    CHECKEQ(dma_writes, 4);
    CHECKEQ(DMA_XMIT(&d), 0);                               /* waits */
    CHECKEQ(dma_writes, 4);
    c55_dma_write(&d, DMA1 + DMA_CSSA_L, 0x40);
    c55_dma_write(&d, DMA1 + DMA_CCR, c55_dma_read(&d, DMA1 + DMA_CCR) | C55_DMA_ENDPROG);
    DMA_XMIT(&d);
    CHECKEQ(dma_port[2], 0x120);
    /* programmed while a block still runs: taken at its end, without a gap */
    c55_dma_write(&d, DMA1 + DMA_CSSA_L, 0x60);
    c55_dma_write(&d, DMA1 + DMA_CCR, c55_dma_read(&d, DMA1 + DMA_CCR) | C55_DMA_ENDPROG);
    DMA_XMIT(&d);
    CHECKEQ(dma_port[2], 0x122);
    DMA_XMIT(&d);
    CHECKEQ(dma_port[2], 0x130);
    c55_dma_write(&d, DMA1 + DMA_CCR, 0);                   /* disabled */
    dma_writes = 0;
    CHECKEQ(DMA_XMIT(&d), 0);
    CHECKEQ(dma_writes, 0);
}

/* Regression dma_next_block_length (Nokia 9500 / 7710, 2026-12-24): all 44.1 kHz sound was distorted (-21 dB). The program
 * writes the next block's count and indexes while a block runs; the model read them live, so the running block ended a
 * frame early or late whenever 839 and 840 frames alternated. */
static void test_dma_next_block_length(void)
{
    C55Dma d;
    dma_play(&d, 3, C55_DMA_BLOCK, 0xD9E8);
    DMA_XMIT(&d);
    c55_dma_write(&d, DMA1 + DMA_CSSA_L, 0x40);             /* the next block: 2 frames */
    c55_dma_write(&d, DMA1 + DMA_CFN, 2);
    c55_dma_write(&d, DMA1 + DMA_CDFI, (uint16_t)-1);       /* and DXR1 first in its second frame */
    c55_dma_write(&d, DMA1 + DMA_CCR, c55_dma_read(&d, DMA1 + DMA_CCR) | C55_DMA_ENDPROG);
    CHECKEQ(DMA_XMIT(&d), 0);                               /* the running block keeps its 3 frames ... */
    CHECKEQ(dma_port[2], 0x112);
    CHECKEQ(DMA_XMIT(&d), 2);
    CHECKEQ(dma_port[2], 0x114);                            /* ... and its indexes */
    CHECKEQ(dma_port[3], 0x115);
    CHECKEQ(DMA_XMIT(&d), 0);
    CHECKEQ(dma_port[2], 0x120);
    CHECKEQ(DMA_XMIT(&d), 2);
    CHECKEQ(dma_port[3], 0x122);
}

/* The board hands the DMA host pointers for RAM (C55DmaBus.page): every element size and index mode has to leave the same
 * memory, interrupts and end state as the word-by-word callbacks, over a page border too. */
static uint8_t dma_ram[2][0x4000];
static int dma_pages;
static uint16_t dma_ram_rd(void *o, int port, uint32_t a)
{
    uint8_t *m = o;
    (void)port;
    return (uint16_t)(m[a & 0x3ffe] | m[(a & 0x3ffe) + 1] << 8);
}
static void dma_ram_wr(void *o, int port, uint32_t a, uint16_t v)
{
    uint8_t *m = o;
    (void)port;
    m[a & 0x3ffe] = (uint8_t)v;
    m[(a & 0x3ffe) + 1] = v >> 8;
}
static uint8_t *dma_ram_page(void *o, uint32_t a, int write)
{
    dma_pages++;
    /* one page is somebody's: only the callback may write to it */
    return write && (a & 0x3000) == 0x3000 ? NULL : (uint8_t *)o + (a & 0x3000);
}

static void test_dma_pages_as_callbacks(void)
{
    static const uint16_t sets[][8] = {         /* CSDP, modes (CCR bits 12-15), CEN, CFN, SEI, SFI, DEI, DFI */
        { 1, 0x5, 40, 5, 1, 1, 1, 1 }, { 2, 0x5, 33, 4, 1, 1, 1, 1 }, { 0, 0x5, 31, 7, 1, 1, 1, 1 },
        { 1, 0xf, 16, 8, 3, 101, 1, (uint16_t)-61 }, { 0, 0xf, 8, 9, 2, 57, 2, 41 }, { 1, 0xa, 60, 3, 5, 0, 3, 0 },
        { 2, 0xf, 7, 6, 5, (uint16_t)-29, 9, 77 }, { 1, 0x4, 50, 2, 1, 1, 1, 1 },
    };
    for (unsigned k = 0; k < sizeof(sets) / sizeof(sets[0]); k++) {
        C55Dma d[2];
        unsigned irq[2];
        for (int i = 0; i < 0x4000; i++) {
            dma_ram[0][i] = dma_ram[1][i] = (uint8_t)(i * 7 + (i >> 5));
        }
        memset(d, 0, sizeof(d));
        dma_pages = 0;
        for (int p = 0; p < 2; p++) {
            C55DmaBus b = { dma_ram[p], dma_ram_rd, dma_ram_wr, p ? dma_ram_page : NULL };
            const uint16_t *t = sets[k];
            c55_dma_write(&d[p], DMA1 + DMA_CSDP, t[0]);
            c55_dma_write(&d[p], DMA1 + DMA_CICR, C55_DMA_BLOCK | C55_DMA_HALF);
            c55_dma_write(&d[p], DMA1 + DMA_CSSA_L, 0x0fc0);
            c55_dma_write(&d[p], DMA1 + DMA_CDSA_L, 0x2fa0);
            c55_dma_write(&d[p], DMA1 + DMA_CEN, t[2]);
            c55_dma_write(&d[p], DMA1 + DMA_CFN, t[3]);
            c55_dma_write(&d[p], DMA1 + DMA_CSEI, t[4]);
            c55_dma_write(&d[p], DMA1 + DMA_CSFI, t[5]);
            c55_dma_write(&d[p], DMA1 + DMA_CDEI, t[6]);
            c55_dma_write(&d[p], DMA1 + DMA_CDFI, t[7]);
            c55_dma_write(&d[p], DMA1 + DMA_CCR, (uint16_t)(t[1] << 12 | C55_DMA_EN));
            irq[p] = c55_dma_start(&d[p], DMA1 + DMA_CCR, &b);
        }
        CHECKEQ(irq[0], 2);
        CHECKEQ(irq[1], irq[0]);
        CHECK(dma_pages > 0);
        CHECK(!memcmp(dma_ram[0], dma_ram[1], sizeof(dma_ram[0])));
        CHECK(!memcmp(&d[0], &d[1], sizeof(d[0])));
    }
}

/* Regression n8_channels_swapped (N800, OS 2008, 2026-12-24): in some runs left and right were exchanged.  The side came
 * from a count of all samples ever played, which a transfer stopped after an odd number leaves out of step. */
static uint16_t n8_none(void *o, uint32_t a) { (void)o; (void)a; return 0; }
static void n8_drop(void *o, uint32_t a, uint16_t v) { (void)o; (void)a; (void)v; }

static void test_n8_channels_swapped(void)
{
    static const N8DmaBus b = { NULL, n8_none, n8_drop };
    N8Dma d;
    memset(&d, 0, sizeof(d));
    d.r[1][N8D_CSDP] = 1;                       /* the sound channel [V run]: 16-bit elements, CEN 1, CFN 1E0h */
    d.r[1][N8D_CEN] = 1;
    d.r[1][N8D_CFN] = 0x1e0;
    n8_dma_load(&d, 1);
    for (uint32_t i = 0; i < 3; i++) {
        CHECKEQ(n8_dma_samples(&d, 1), i);
        n8_dma_element(&d, 1, &b);
    }
    n8_dma_load(&d, 1);                         /* stopped after three samples, started again: left */
    CHECKEQ(n8_dma_samples(&d, 1), 0);
    d.r[1][N8D_CSDP] = 2;                       /* a whole frame an element */
    n8_dma_element(&d, 1, &b);
    CHECKEQ(n8_dma_samples(&d, 1), 2);
}

/* Regression dualmac_40_reads_st1 (2026-12-24): the "40" of a dual MAC sets M40 for the operation only; an operand that is
 * ST1 itself (a pointer into the CPU's registers) was read with that bit set. */
static void test_dualmac_40_reads_st1(void)
{
    /* MPY *AR7-,*CDP,AC1 :: MPY *AR6-,*CDP,AC0 with "40" */
    C55x *s = ONE(0x82, 0xEB, 0x20, 0x12);
    s->r.st1 &= ~(ST1_M40 | ST1_FRCT);
    uint16_t st1 = s->r.st1;
    s->r.ar[7] = 3;                             /* ST1_55 [V spru371 memory map] */
    s->r.ar[6] = 0x6000;
    s->r.cdp = 0x5000;
    data[0x6000] = 5;
    data[0x5000] = 2;
    c55x_step(s);
    CHECKEQ(traps, 0);
    CHECKEQ(s->r.ac[1], (uint64_t)((int64_t)(int16_t)st1 * 2) & 0xFFFFFFFFFFull);
    CHECKEQ(s->r.ac[0], 10);
    CHECKEQ(s->r.st1 & ST1_M40, 0);
}

static void test_dma_one_shot_and_repeat(void)
{
    C55Dma d;
    dma_play(&d, 1, C55_DMA_BLOCK, 0xD9E8 & ~C55_DMA_AUTO);
    CHECKEQ(DMA_XMIT(&d), 2);
    CHECKEQ(c55_dma_read(&d, DMA1 + DMA_CCR) & C55_DMA_EN, 0);  /* no auto-initialisation: the channel stops */
    CHECKEQ(DMA_XMIT(&d), 0);
    dma_play(&d, 1, C55_DMA_BLOCK, 0xD9E8 | C55_DMA_REPEAT);
    CHECKEQ(DMA_XMIT(&d), 2);
    dma_port[2] = 0;
    CHECKEQ(DMA_XMIT(&d), 2);                               /* REPEAT: does not wait for ENDPROG */
    CHECKEQ(dma_port[2], 0x110);
}

/* The video player showed a black picture for ever: the MPEG-4 decoder copies each macroblock with a channel that has
 * no event (ACPY2_start: CCR D0C0h) and polls until its interrupt has come; only channels with an event were run. */
static void test_dma_memory_to_memory(void)
{
    enum { CH4 = C55_DMA_BASE + 4 * 0x20 };
    static const uint16_t set[][2] = {
        { DMA_CSDP, 0xA545 }, { DMA_CICR, 0x21 }, { DMA_CSSA_L, 0x20 }, { DMA_CDSA_L, 0x80 }, { DMA_CEN, 2 },
        { DMA_CFN, 3 }, { DMA_CDEI, 1 }, { DMA_CDFI, 13 },  /* 4 bytes a line, lines 16 bytes apart */
    };
    C55Dma d;
    memset(&d, 0, sizeof(d));
    for (int i = 0; i < 256; i++) {
        dma_mem[i] = (uint16_t)(0x100 + i);
    }
    for (unsigned i = 0; i < sizeof(set) / sizeof(set[0]); i++) {
        c55_dma_write(&d, (uint16_t)(CH4 + set[i][0]), set[i][1]);
        CHECKEQ(c55_dma_start(&d, (uint16_t)(CH4 + set[i][0]), &dma_bus), 0);
    }
    dma_writes = 0;
    c55_dma_write(&d, CH4 + DMA_CCR, 0xD040);               /* not enabled */
    CHECKEQ(c55_dma_start(&d, CH4 + DMA_CCR, &dma_bus), 0);
    CHECKEQ(dma_writes, 0);
    c55_dma_write(&d, CH4 + DMA_CCR, 0xD0C0);
    CHECKEQ(c55_dma_start(&d, CH4 + DMA_CCR, &dma_bus), 1 << 4);
    CHECKEQ(dma_writes, 6);
    for (int y = 0; y < 3; y++) {
        CHECKEQ(dma_mem[0x40 + 8 * y], 0x110 + 2 * y);
        CHECKEQ(dma_mem[0x41 + 8 * y], 0x111 + 2 * y);
        CHECKEQ(dma_mem[0x42 + 8 * y], 0x142 + 8 * y);      /* past the line: untouched */
    }
    CHECKEQ(c55_dma_read(&d, CH4 + DMA_CSR), C55_DMA_BLOCK);
    CHECKEQ(c55_dma_read(&d, CH4 + DMA_CCR) & C55_DMA_EN, 0);
    c55_dma_write(&d, CH4 + DMA_CCR, 0xD0C8);               /* waits for an event: not at once */
    CHECKEQ(c55_dma_start(&d, CH4 + DMA_CCR, &dma_bus), 0);
    CHECKEQ(dma_writes, 6);
    c55_dma_write(&d, CH4 + DMA_CCR, 0);
    c55_dma_write(&d, CH4 + DMA_CCR, 0xD0C0 | C55_DMA_AUTO | C55_DMA_REPEAT);   /* endless on the device: one block */
    CHECKEQ(c55_dma_start(&d, CH4 + DMA_CCR, &dma_bus), 1 << 4);
    CHECKEQ(dma_writes, 12);
}

/* The video scaler (_startLoad_Yline: CSDP A348h) loads pixels as 8-bit elements, one into the low byte of each word.
 * They were copied as 16-bit ones: twice the length, over the scaler's own object; its pointers became pixels, a filter
 * loop ran through the memory-mapped registers and the DSP jumped away with the first picture. */
static void test_dma_bytes(void)
{
    enum { CH2 = C55_DMA_BASE + 2 * 0x20 };
    static const uint16_t set[][2] = {
        { DMA_CSDP, 0xA348 }, { DMA_CICR, 0x21 }, { DMA_CSSA_L, 0x21 }, { DMA_CDSA_L, 0x81 }, { DMA_CEN, 4 },
        { DMA_CFN, 1 }, { DMA_CDEI, 2 }, { DMA_CDFI, 2 }, { DMA_CCR, 0xD0C0 },
    };
    C55Dma d;
    memset(&d, 0, sizeof(d));
    for (int i = 0; i < 256; i++) {
        dma_mem[i] = i < 0x40 ? (uint16_t)((2 * i) << 8 | (2 * i + 1)) : 0xEE00;    /* byte n holds n */
    }
    for (unsigned i = 0; i < sizeof(set) / sizeof(set[0]); i++) {
        c55_dma_write(&d, (uint16_t)(CH2 + set[i][0]), set[i][1]);
    }
    CHECKEQ(c55_dma_start(&d, CH2 + DMA_CCR, &dma_bus), 1 << 2);
    for (int i = 0; i < 4; i++) {
        CHECKEQ(dma_mem[0x40 + i], 0xEE21 + i);             /* the high byte stays */
    }
    CHECKEQ(dma_mem[0x44], 0xEE00);                         /* nothing past the line */
    c55_dma_write(&d, CH2 + DMA_CDSA_L, 0x90);              /* to even addresses: the high bytes */
    c55_dma_write(&d, CH2 + DMA_CCR, 0xD0C0);
    CHECKEQ(c55_dma_start(&d, CH2 + DMA_CCR, &dma_bus), 1 << 2);
    CHECKEQ(dma_mem[0x48], 0x2100);
    CHECKEQ(dma_mem[0x4b], 0x2400);
}

/* the 770's video player stopped the DSP: mpeg4.o uses the video extensions ("COPR"), fused pairs that the kernel image
 * has not, and MOV Smem, MDPxx; none was decoded.  The next tests are that case. */
static uint64_t hwe(C55xHwe *h, int k8, uint64_t src, uint16_t hi, uint16_t lo)
{
    uint64_t r = 0;
    CHECK(c55x_hwe_op(h, k8, src, (uint32_t)hi << 16 | lo, &r));
    return r;
}

/* one pass of f_vd_idct / HWE_IDCT_8x8: columns of in to rows of out, last = 2Ch or 2Ah */
static void idct_pass(const int16_t in[8][8], int16_t out[8][8], int last)
{
    static C55xHwe h;
    uint16_t o[8];
    #define LD(k, r, c) hwe(&h, k, 0, (c) < 8 ? in[(r) + 1][c] : 0, (c) < 8 ? in[r][c] : 0)
    LD(0x2d, 0, 0); LD(0x29, 2, 0); LD(0x28, 4, 0); LD(last, 6, 0);
    for (int c = 0; c <= 8; c++) {
        uint64_t r[4] = { LD(0x2d, 0, c + 1), hwe(&h, 0x2f, 0, 0, 0), hwe(&h, 0x2e, 0, 0, 0), hwe(&h, 0x3a, 0, 0, 0) };
        hwe(&h, 0x3b, 0, 0, 0); LD(0x29, 2, c + 1); LD(0x28, 4, c + 1); LD(last, 6, c + 1);
        for (int i = 0; i < 8; i++) {
            o[i] = (uint16_t)(r[i / 2] >> (i & 1 ? 0 : 16));
        }
        if (c) {
            memcpy(out[c - 1], o, sizeof(o));
        }
    }
    #undef LD
}

static void test_copr_idct(void)
{
    double pi = 3.14159265358979323846, cs[8][8];
    unsigned seed = 1;
    int worst = 0, wrong = 0;
    for (int k = 0; k < 8; k++) {
        for (int n = 0; n < 8; n++) {
            /* cos((2n + 1) k pi / 16) by its series, no libm here */
            double x = (2 * n + 1) * k * pi / 16, t = 1, v = 1;
            for (int i = 1; i < 60; i++) {
                t *= -x * x / ((2 * i - 1) * (2 * i));
                v += t;
            }
            cs[k][n] = v * (k ? 0.5 : 0.35355339059327376);
        }
    }
    for (int t = 0; t < 2000; t++) {
        int16_t in[8][8] = { { 0 } }, mid[8][8], out[8][8];
        for (int i = 0; i < 64; i++) {
            seed = seed * 1103515245 + 12345;
            int amp = t % 2 ? 40 : 300;
            if ((seed >> 28) < 5) {
                in[i / 8][i % 8] = (int16_t)(((int)(seed >> 8 & 0xffff) % (2 * amp + 1) - amp) * 8);
            }
        }
        idct_pass(in, mid, 0x2c);
        idct_pass(mid, out, 0x2a);
        for (int y = 0; y < 8; y++) {
            for (int x = 0; x < 8; x++) {
                double v = 0;
                for (int k = 0; k < 64; k++) {
                    v += in[k / 8][k % 8] / 8.0 * cs[k / 8][y] * cs[k % 8][x];
                }
                int want = (int)(v + 4096.5) - 4096, d = abs(out[y][x] - want);
                worst = d > worst ? d : worst;
                wrong += d != 0;
            }
        }
    }
    CHECK(worst <= 1);
    CHECK(wrong < 128000 / 20);
    int16_t dc[8][8] = { { 8 * 100 } }, mid[8][8], out[8][8];     /* the program's shortcut: (DC + 32) >> 6 */
    idct_pass(dc, mid, 0x2c);
    idct_pass(mid, out, 0x2a);
    CHECKEQ((uint16_t)out[0][0], (800 + 32) >> 6);
    CHECKEQ((uint16_t)out[7][7], (800 + 32) >> 6);
}

/* the operation order of the loops in f_vd_InterpolateBlock, for every vector, alignment and rounding */
static void test_copr_half_pel(void)
{
    uint8_t src[17][24];
    unsigned seed = 7;
    for (int i = 0; i < 17 * 24; i++) {
        seed = seed * 1103515245 + 12345;
        src[i / 24][i % 24] = (uint8_t)(seed >> 16);
    }
    for (int vec = 1; vec <= 3; vec++) {
        for (int al = 0; al < 4; al++) {
            for (int rnd = 0; rnd < 2; rnd++) {
                static C55xHwe h;
                int bad = 0, first = al < 2 ? 6 : 7;
                #define WORD(row, w) src[row][4 * (w)] << 8 | src[row][4 * (w) + 1], src[row][4 * (w) + 2] << 8 | src[row][4 * (w) + 3]
                hwe(&h, 0, (uint64_t)(rnd << 4 | vec << 2 | al), WORD(0, 0));
                for (int n = 1; n < 10 * 16 + first; n++) {
                    int row = n / 10, w = n % 10 / 2, below = n & 1;
                    uint64_t r = row < 16 ? hwe(&h, below ? 0x10 : 0x11, 0, WORD(row + below, w))
                                          : hwe(&h, below ? 0x12 : 0x13, 0, 0, 0);
                    int k = n - first, y = k / 10, x = k % 10 * 2 + al;
                    if (k < 0 || k % 10 > 7) {
                        continue;
                    }
                    for (int i = 0; i < 2; i++, x++) {
                        const uint8_t *a = &src[y][x], *c = &src[y + 1][x];
                        int want = vec == 1 ? (a[0] + a[1] + rnd) / 2 : vec == 2 ? (a[0] + a[1] + c[0] + c[1] + 1 + rnd) / 4
                                                                                 : (a[1] + c[1] + rnd) / 2;
                        bad += (int)(r >> (i ? 0 : 16) & 0xffff) != want;
                    }
                }
                CHECKEQ(bad, 0);
                #undef WORD
            }
        }
    }
}

/* bug: the 6630's encoder interpolates V right after U, without 00h: V's first word is read by U's last 13h, which took no
 * load, and the first line of V blocks was wrong (red dashes in the recorded clip).  Operations as at 006978h. */
static void test_copr_half_pel_chained(void)
{
    uint8_t src[2][9][12];
    unsigned seed = 11;
    for (int i = 0; i < 2 * 9 * 12; i++) {
        seed = seed * 1103515245 + 12345;
        src[i / 108][i / 12 % 9][i % 12] = (uint8_t)(seed >> 16);
    }
    #define WORD(p, i) src[p][(i) / 3][(i) % 3 * 4] << 8 | src[p][(i) / 3][(i) % 3 * 4 + 1], \
                       src[p][(i) / 3][(i) % 3 * 4 + 2] << 8 | src[p][(i) / 3][(i) % 3 * 4 + 3]
    for (int vec = 1; vec <= 3; vec++) {
        static C55xHwe h;
        int bad = 0;
        hwe(&h, 0, (uint64_t)(vec << 2), WORD(0, 0));
        for (int p = 0; p < 2; p++) {
            for (int n = 1; n <= 52; n++) {
                int i = (n - 1) / 2;                        /* the word of the line below: 3 words on */
                uint64_t r = n <= 48 ? n & 1 ? hwe(&h, 0x10, 0, WORD(p, i + 3)) : hwe(&h, 0x11, 0, WORD(p, i + 1))
                           : n < 52 ? hwe(&h, n & 1 ? 0x12 : 0x13, 0, 0xdead, 0xbeef) : hwe(&h, 0x13, 0, WORD(1, 0));
                int k = n - 6, y = k / 6, x = k % 6 * 2;
                for (int j = 0; k >= 0 && k % 6 < 4 && j < 2; j++, x++) {
                    const uint8_t *a = &src[p][y][x], *c = &src[p][y + 1][x];
                    int want = vec == 1 ? (a[0] + a[1]) / 2 : vec == 2 ? (a[0] + a[1] + c[0] + c[1] + 1) / 4 : (a[1] + c[1]) / 2;
                    bad += (int)(r >> (j ? 0 : 16) & 0xffff) != want;
                }
            }
        }
        CHECKEQ(bad, 0);
    }
    #undef WORD
}

/* Both passes as the program chains them (SPRU098 A.2): the second one loads its first line before the first one has
 * stored its last column.  2Bh was a no-op, so input 7 of that line was what the buffer held before: dots along the first
 * line of 8x8 blocks in the 770's video player. */
static void test_copr_idct_passes_overlap(void)
{
    static C55xHwe h;
    int16_t in[8][8] = { { 0 } }, mid[8][8], want[8][8], buf[9 * 8 + 1];
    uint16_t o[8];
    for (int r = 0; r < 8; r++) {
        for (int c = 0; c < 8; c++) {
            in[r][c] = (int16_t)((r * 37 + c * 91) % 401 - 200);
        }
    }
    in[0][7] = 1500;
    idct_pass(in, mid, 0x2c);
    idct_pass(mid, want, 0x2a);
    for (unsigned i = 0; i < sizeof(buf) / sizeof(buf[0]); i++) {
        buf[i] = 0x5555;                                    /* an older block's values */
    }
    int16_t *st = buf;
    #define IN(r, c) hwe(&h, r == 0 ? 0x2d : r == 2 ? 0x29 : r == 4 ? 0x28 : 0x2c, 0, (uint16_t)in[r + 1][c], (uint16_t)in[r][c])
    #define LINE(k, r) hwe(&h, k, 0, (uint16_t)buf[8 + 8 * (r + 1)], (uint16_t)buf[8 + 8 * (r)])
    #define OUT(r0) do { uint64_t v[4] = { r0, hwe(&h, 0x2f, 0, 0, 0), hwe(&h, 0x2e, 0, 0, 0), hwe(&h, 0x3a, 0, 0, 0) }; \
        hwe(&h, 0x3b, 0, 0, 0); for (int i = 0; i < 8; i++) { o[i] = (uint16_t)(v[i / 2] >> (i & 1 ? 0 : 16)); } \
        for (int i = 0; i < 8; i++) { *st++ = (int16_t)o[i]; } } while (0)
    IN(0, 0); IN(2, 0); IN(4, 0); IN(6, 0);
    for (int c = 1; c < 8; c++) {
        OUT(IN(0, c));
        IN(2, c); IN(4, c); IN(6, c);
    }
    OUT(LINE(0x2d, 0));                                     /* load line 0, store column 6 */
    LINE(0x29, 2); LINE(0x28, 4); LINE(0x2c, 6);            /* input 7: column 7 is not stored yet */
    hwe(&h, 0x2b, 0, 0, 0);
    uint64_t r0 = hwe(&h, 0x2d, 0, 0, 0);
    OUT(r0);                                                /* store column 7 */
    hwe(&h, 0x29, 0, 0, 0); hwe(&h, 0x28, 0, 0, 0); hwe(&h, 0x2a, 0, 0, 0);
    int16_t line0[8];
    st = line0;
    OUT(hwe(&h, 0x2d, 0, 0, 0));
    #undef IN
    #undef LINE
    #undef OUT
    for (int n = 0; n < 8; n++) {
        CHECKEQ((uint16_t)line0[n], (uint16_t)want[0][n]);
    }
    CHECKEQ((uint16_t)buf[8 + 7 * 8], (uint16_t)mid[7][0]);
}

static void test_copr_encodings(void)
{
    static const struct { uint8_t b[6]; int len, k8, src, dst, st; } T[] = {     /* dis55 4.4.1 */
        { { 0x86, 0x4c, 0xb1, 0x49, 0x9b }, 5, 41, 0, 1, 0 }, { { 0x54, 0x44, 0x5f, 0x6b }, 4, 43, 0, 1, 0 },
        { { 0xed, 0x43, 0x10, 0x5f, 0x51 }, 5, 17, 0, 1, 0 }, { { 0xeb, 0x63, 0xd2, 0x55, 0x12 }, 5, 46, 1, 0, 1 },
        { { 0xeb, 0x03, 0x13, 0x55, 0x41 }, 5, 19, 0, 1, 1 }, { { 0x8e, 0x4c, 0x1d, 0xeb, 0x11, 0x11 }, 6, 17, 0, 1, 1 },
    };
    C55xHweInsn h;
    C55xInsn in;
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
        CHECKEQ(c55x_hwe_decode(T[i].b, 6, &h), T[i].len);
        CHECKEQ(c55x_decode(T[i].b, 6, &in), T[i].len);
        CHECKEQ(h.k8, T[i].k8);
        CHECKEQ(h.src, T[i].src);
        CHECKEQ(h.dst, T[i].dst);
        CHECKEQ(h.st, T[i].st);
    }
    /* MOV AC0,dbl(*AR3+) || SQA AC0,AC1 is no COPR */
    uint8_t mov[] = { 0xeb, 0x63, 0x08, 0x55, 0x42 };
    CHECKEQ(c55x_hwe_decode(mov, 5, &h), 0);
    CHECKEQ(c55x_decode(mov, 5, &in), 3);
}

/* memory operands: the store takes the accumulator as it was before; pointers move by a long word */
static void test_copr_memory(void)
{
    uint8_t p[] = { 0xed, 0x43, 0x10, 0x5f, 0x40,           /* COPR #0,AC0,dbl(*AR2+),AC1 */
                    0x8e, 0x64, 0x1d, 0xeb, 0x11, 0x10,     /* COPR #16,AC0,dbl(*AR3+),AC1 :: MOV AC1,dbl(*AR0+) */
                    0xeb, 0x03, 0x13, 0x55, 0x41,           /* COPR #19,AC0,AC1 :: MOV AC1,dbl(*AR0+) */
                    0x54, 0x44, 0x5f, 0x7d };               /* COPR #61: the 4x4 DCT, not modelled */
    C55x *s = load(p, sizeof(p));
    s->r.ac[0] = 0x14;
    s->r.ar[0] = 0x100;
    s->r.ar[2] = 0x200;
    s->r.ar[3] = 0x300;
    CHECKEQ((unsigned)c55x_step(s), C55X_OK);
    s->r.ac[1] = 0x12345678;
    CHECKEQ((unsigned)c55x_step(s), C55X_OK);
    CHECKEQ(data[0x100], 0x1234);
    CHECKEQ(data[0x101], 0x5678);
    CHECKEQ((unsigned)c55x_step(s), C55X_OK);
    CHECKEQ(s->r.ar[0], 0x104);
    CHECKEQ(s->r.ar[2], 0x202);
    CHECKEQ(s->r.ar[3], 0x302);
    CHECKEQ(traps, 0);
    CHECK(c55x_step(s) == C55X_TRAP);
    CHECKEQ(traps, 1);
}

/* The Nokia 6630 recording a video stopped the DSP: its MPEG-4 / H.263 encoder uses the video extensions the players do
 * not (forward DCT, interpolation of a whole block, motion estimation).  The next three tests are that case, each against
 * a plain calculation.  The transform's input is samples << 3 (bug: taken as samples, every INTRADC of the clip was 254). */
static void test_copr_fdct(void)
{
    enum { ONE = 1 << 15 };
    static const int c[8] = { 11585, 16069, 15137, 13623, 11585, 9102, 6270, 3196 };    /* cos(k pi / 16) / 2 (k = 0: 1/sqrt 8) */
    unsigned seed = 7;
    int worst = 0;
    for (int t = 0; t < 500; t++) {
        int16_t in[8][8], tr[9][8], out[9][8];
        for (int i = 0; i < 64; i++) {
            seed = seed * 1103515245 + 12345;
            in[i / 8][i % 8] = (int16_t)(8 * (t == 0 ? 255 : (int)(seed >> 16) % 511 - 255));
        }
        C55xHwe h = { 0 };
        #define LD(k, m, r, col) hwe(&h, k, 0, (uint16_t)(m)[(r) + 1][col], (uint16_t)(m)[r][col])
        #define LINE(dst, first) do { uint64_t v[4] = { first, hwe(&h, 0x20, 0, 0, 0), hwe(&h, 0x21, 0, 0, 0), \
            hwe(&h, 0x33, 0, 0, 0) }; hwe(&h, 0x32, 0, 0, 0); \
            for (int q = 0; q < 8; q++) { (dst)[q] = (int16_t)(v[q / 2] >> (q & 1 ? 0 : 16)); } } while (0)
        /* HWE_DCT_8x8 [V spru098 A.1]: a column's results are stored while the next one is computed */
        LD(0x24, in, 0, 0); LD(0x26, in, 2, 0); LD(0x27, in, 4, 0); LD(0x25, in, 6, 0);
        for (int i = 0; i < 7; i++) {
            LINE(tr[i], LD(0x24, in, 0, i + 1));
            LD(0x26, in, 2, i + 1); LD(0x27, in, 4, i + 1); LD(0x25, in, 6, i + 1);
        }
        int16_t (*mid)[8] = tr + 1;
        LINE(tr[7], LD(0x24, mid, 0, 0));
        LD(0x26, mid, 2, 0); LD(0x27, mid, 4, 0);
        mid[7][0] = 0x5555;                         /* not stored yet: 23h supplies it */
        LD(0x25, mid, 6, 0);
        hwe(&h, 0x23, 0, 0, 0);
        /* (24h reads the next row before the last column is stored; that row's last word is loaded after it) */
        uint64_t r0 = LD(0x24, mid, 0, 1);
        LINE(tr[8], r0);
        for (int i = 0; i < 8; i++) {
            int n = i < 7 ? i + 1 : 7;
            LD(0x26, mid, 2, n); LD(0x27, mid, 4, n); LD(0x22, mid, 6, n);
            r0 = i < 6 ? LD(0x24, mid, 0, i + 2) : hwe(&h, 0x24, 0, 0, 0);
            LINE(out[i], r0);
        }
        #undef LD
        #undef LINE
        for (int v = 0; v < 8; v++) {
            for (int u = 0; u < 8; u++) {
                int64_t sum = 0;
                for (int y = 0; y < 8; y++) {
                    for (int x = 0; x < 8; x++) {
                        int64_t f = in[y][x];
                        for (int d = 0; d < 2; d++) {
                            int k = d ? v : u, a = (2 * (d ? y : x) + 1) * k % 32;
                            int sign = 1;
                            a = a > 16 ? 32 - a : a;
                            if (a > 8) {
                                a = 16 - a;
                                sign = -1;
                            }
                            f *= sign * (k == 0 ? c[0] : a == 8 ? 0 : a == 0 ? ONE / 2 : c[a]);
                        }
                        sum += f;
                    }
                }
                int want = (int)((sum + (1ll << 32)) >> 33), got = out[v][u], e = got - want;
                if (e < 0) {
                    e = -e;
                }
                worst = e > worst ? e : worst;
            }
        }
    }
    CHECK(worst <= 1);
}

/* HWE_PI_16x16_0 to _3 [V spru098 A.13-A.16]: "k8.operands"; a, b: load *AR2+, *AR3+; A, B: load, then + T0 (the next line);
 * u, r: store *AR0+, *AR1+; U, R: store, then + T1; [ ] sixteen times */
static const char *const interp_macro[4] = {
    "0.a 10.b 11. 12. 13.a 10.b 11. 12. 13.a 10.b 11. 12.u 13.ar 10.bu 11.r 12.u 13.Ar [ 10.Bu 11.ar 10.bu 11.r 12.u 13.ar "
    "10.bu 11.r 12.u 13.ar 10.bU 11.R 12.u 13.ar 10.bu 11.r 12.u 13.Ar ] 10.Bu 11.r 10.u 11.r 12.u 13.r 10.u 11.r 12.u 13.r "
    "10.u 11.r",
    "0.a 16.b 17. 12.a 14.b 15. 13. 12.a 14.b 15. 13. [ 12.au 14.br 15.u 13.r 12.Au 14.Br 15.u 13.ar 16.bu 17.r 12.au 14.br "
    "15.u 13.r 12.au 14.br 15.U 13.R ] 12.au 14.br 15.u 13.r 12.au 14.br 15.u 13.r 16.u 17.r 12.u 14.r 15.u 13.r 12.u 14.r "
    "15.u 13.r",
    "0.a 18.b 19.a 10.b 11. 12. 13.a 10.b 11. 12. 13.a [ 10.bu 11.r 12.u 13.Ar 10.Bu 11.r 12.u 13.ar 18.bu 19.ar 10.bu 11.r "
    "12.u 13.ar 10.bu 11.r 12.U 13.aR ] 10.bu 11.r 12.u 13.ar 10.bu 11.r 12.u 13.r 18.u 19.r 10.u 11.r 12.u 13.r 10.u 11.r "
    "12.u 13.r",
    "0.a 1a.b 1b.a 14.b 15. 13. 12.a 14.b 15. 13. 12.a 14.b [ 15.u 13.r 12.au 14.br 15.Au 1c.Br 1d.au 1a.br 1b.au 14.br "
    "15.u 13.r 12.au 14.br 15.u 13.r 12.aU 14.bR ] 15.u 13.r 12.au 14.br 15.au 1c.br 1d.au 1a.br 1b.u 14.r 15.u 13.r 12.u "
    "14.r 15.u 13.r 12.u 14.r",
};

enum { WIN = 48 };                      /* a window of 48 x 48 pixels, two in a word */
static uint8_t win[WIN + 4][WIN + 8];
static uint16_t interp[2048];

static uint16_t win_word(int w) { return (uint16_t)(win[w / (WIN / 2)][w % (WIN / 2) * 2] << 8 | win[w / (WIN / 2)][w % (WIN / 2) * 2 + 1]); }

static void fill_win(unsigned seed)
{
    for (int i = 0; i < WIN + 4; i++) {
        for (int j = 0; j < WIN + 8; j++) {
            seed = seed * 1103515245 + 12345;
            win[i][j] = (uint8_t)(seed >> 20);
        }
    }
}

/* the block around (x0, y0) interpolated into interp[] */
static void run_interp(int x0, int y0, int round, int alternate)
{
    int al = x0 & 3, left = 0;
    int p[4] = { 0, 18, (y0 * WIN + x0 - al) / 2, ((y0 + 1) * WIN + x0 - al) / 2 }, step = al == 3 ? 14 : 16;
    C55xHwe h = { 0 };
    uint64_t ac1 = 0;
    const char *loop = NULL;
    memset(interp, 0, sizeof(interp));
    for (const char *s = interp_macro[al]; *s; s++) {
        if (*s == ' ') {
            continue;
        } else if (*s == '[') {
            loop = s;
            left = 15;
        } else if (*s == ']') {
            s = left-- ? loop : s;
        } else {
            int k = 0, src = -1;
            uint64_t old = ac1, r = 0;
            uint32_t mem = 0;
            for (; *s != '.'; s++) {
                k = k * 16 + (*s <= '9' ? *s - '0' : *s - 'a' + 10);
            }
            for (; s[1] && s[1] != ' '; s++) {
                char o = s[1] | 0x20;
                int jump = !(s[1] & 0x20);
                if (o == 'a' || o == 'b') {
                    src = o == 'a' ? 2 : 3;
                    mem = (uint32_t)win_word(p[src]) << 16 | win_word(p[src] + 1);
                    p[src] += jump ? step : 2;
                } else {
                    int d = o == 'r';
                    interp[p[d]] = (uint16_t)(old >> 16);
                    interp[p[d] + 1] = (uint16_t)old;
                    p[d] += jump ? 20 : 2;
                }
            }
            CHECK(c55x_hwe_op(&h, k, (uint64_t)(0x20 | round << 4 | alternate << 2 | al), mem, &r));
            ac1 = r;
        }
    }
}

/* the half-pixel plane: hx, hy in half pixels */
static int half_pixel(int hx, int hy, int round)
{
    int x = hx >> 1, y = hy >> 1, a = win[y][x], b = win[y][x + 1], c = win[y + 1][x], d = win[y + 1][x + 1];
    return !(hx & 1) ? (hy & 1 ? (a + c + round) >> 1 : a) : hy & 1 ? (a + b + c + d + 1 + round) >> 2 : (a + b + round) >> 1;
}

static void test_copr_interp_encoder(void)
{
    for (int al = 0; al < 4; al++) {
        for (int v = 0; v < 4; v++) {
            int x0 = 8 + al, y0 = 5 + v, bad = 0;
            fill_win((unsigned)(al * 4 + v + 1));
            run_interp(x0, y0, v & 1, v >> 1);
            /* 34 lines of 36 pixels from (x0 + 1/2, y0); the last ones have no right neighbour loaded */
            for (int hy = 0; hy < 34; hy++) {
                for (int i = 0; i < 34; i++) {
                    int at = v >> 1 ? (i & ~3) | (i & 1) << 1 | (i >> 1 & 1) : i;      /* pixels 1 and 2 change places */
                    int got = interp[hy * 18 + at / 2] >> (at & 1 ? 0 : 8) & 0xff;
                    bad += got != half_pixel(2 * x0 + 1 + i, 2 * y0 + hy, v & 1);
                }
            }
            CHECKEQ((unsigned)bad, 0);
        }
    }
    /* another block size than 16x16 is refused, not computed wrongly */
    C55xHwe h = { 0 };
    uint64_t r;
    CHECK(c55x_hwe_op(&h, 0, 0x24, 0, &r));
    for (int i = 0; i < 18; i++) {
        CHECK(c55x_hwe_op(&h, 0x10 + i % 4, 0, 0, &r));
    }
    CHECK(!c55x_hwe_op(&h, 0x12, 0, 0, &r));
}

/* motion estimation macros [V spru098 appendix A; the last two: V the encoder at 004BA4h and 00492Ch]: k8, count, steps of
 * X, Y and the reference pointer (100: + T0); a loop runs seven times */
typedef struct { uint8_t k, n, x, y, c; } Me;
enum { LOOP = 1, END = 2 };
static const Me me8[] = { { 0x5c, 1, 1, 0, 1 }, { 0x43, 4, 1, 0, 1 }, { 0x47, 3, 1, 0, 1 }, { 0x47, 1, 1, 1, 1 }, { LOOP, 0, 0, 0, 0 },
    { 0x4e, 6, 1, 1, 1 }, { 0x4e, 1, 100, 1, 1 }, { 0x4e, 1, 1, 1, 1 }, { 0x4f, 6, 1, 1, 1 }, { 0x4f, 1, 1, 100, 1 }, { 0x4f, 1, 1, 1, 1 },
    { END, 0, 0, 0, 0 }, { 0x4e, 8, 1, 1, 1 }, { 0x4d, 4, 0, 1, 0 }, { 0x49, 4, 0, 1, 0 }, { 0x40, 1, 0, 0, 0 }, { 0 } };
static const Me me4[] = { { 0x5a, 1, 1, 0, 1 }, { 0x43, 2, 1, 0, 1 }, { 0x47, 2, 1, 0, 1 }, { 0x4f, 3, 1, 0, 1 }, { 0x4f, 1, 1, 1, 1 },
    { LOOP, 0, 0, 0, 0 }, { 0x4e, 6, 1, 1, 1 }, { 0x4e, 1, 100, 1, 1 }, { 0x4e, 1, 1, 1, 1 }, { 0x4f, 6, 1, 1, 1 }, { 0x4f, 1, 1, 100, 1 },
    { 0x4f, 1, 1, 1, 1 }, { END, 0, 0, 0, 0 }, { 0x4e, 8, 1, 1, 1 }, { 0x4d, 2, 0, 1, 0 }, { 0x49, 2, 0, 1, 0 }, { 0x40, 1, 0, 0, 0 }, { 0 } };
static const Me me2[] = { { 0x58, 1, 1, 0, 1 }, { 0x43, 1, 1, 0, 1 }, { 0x47, 1, 1, 0, 1 }, { 0x4f, 5, 1, 0, 1 }, { 0x4f, 1, 1, 1, 1 },
    { LOOP, 0, 0, 0, 0 }, { 0x4e, 6, 1, 1, 1 }, { 0x4e, 1, 100, 1, 1 }, { 0x4e, 1, 1, 1, 1 }, { 0x4f, 6, 1, 1, 1 }, { 0x4f, 1, 1, 100, 1 },
    { 0x4f, 1, 1, 1, 1 }, { END, 0, 0, 0, 0 }, { 0x4e, 8, 1, 1, 1 }, { 0x4d, 1, 0, 1, 0 }, { 0x49, 1, 0, 1, 0 }, { 0x40, 1, 0, 0, 0 }, { 0 } };
static const Me me1[] = { { 0x54, 1, 1, 0, 0 }, { 0x40, 1, 1, 0, 1 }, { 0x47, 1, 1, 0, 1 }, { 0x4f, 5, 1, 0, 1 }, { 0x4f, 2, 1, 1, 1 },
    { LOOP, 0, 0, 0, 0 }, { 0x4e, 5, 1, 1, 1 }, { 0x4e, 1, 100, 1, 1 }, { 0x4e, 2, 1, 1, 1 }, { 0x4f, 5, 1, 1, 1 }, { 0x4f, 1, 1, 100, 1 },
    { 0x4f, 2, 1, 1, 1 }, { END, 0, 0, 0, 0 }, { 0x4e, 8, 1, 1, 1 }, { 0x49, 1, 0, 1, 0 }, { 0x40, 1, 0, 0, 0 }, { 0 } };
static const Me me_odd[] = { { 0x52, 1, 1, 0, 1 }, { 0x43, 1, 1, 0, 1 }, { 0x4f, 6, 1, 0, 1 }, { 0x4f, 1, 1, 1, 1 },
    { LOOP, 0, 0, 0, 0 }, { 0x4e, 5, 1, 1, 1 }, { 0x4e, 1, 100, 1, 1 }, { 0x4e, 2, 1, 1, 1 }, { 0x4f, 5, 1, 1, 1 }, { 0x4f, 1, 1, 100, 1 },
    { 0x4f, 2, 1, 1, 1 }, { END, 0, 0, 0, 0 }, { 0x4e, 8, 1, 1, 1 }, { 0x4d, 1, 0, 0, 0 }, { 0x40, 1, 0, 0, 0 }, { 0 } };
static const Me me_half1[] = { { 0x52, 1, 2, 0, 1 }, { 0x43, 1, 2, 0, 1 }, { 0x47, 6, 2, 0, 1 }, { 0x47, 1, 2, 2, 1 },
    { LOOP, 0, 0, 0, 0 }, { 0x46, 5, 2, 2, 1 }, { 0x46, 1, 100, 2, 1 }, { 0x46, 2, 2, 2, 1 }, { 0x47, 5, 2, 2, 1 }, { 0x47, 1, 2, 100, 1 },
    { 0x47, 2, 2, 2, 1 }, { END, 0, 0, 0, 0 }, { 0x46, 8, 2, 2, 1 }, { 0x45, 1, 0, 2, 0 }, { 0x40, 1, 0, 0, 0 }, { 0 } };

static void run_me(const Me *m, const uint8_t ref[16][16], int x, int y, int step, const uint16_t *mem, unsigned sad[3])
{
    C55xHwe h = { 0 };
    uint64_t ac[2] = { 0xffaa12345678ull, 0x11223344ull };      /* the start clears what was there */
    int c = 0, left = 6;
    const Me *loop = NULL;
    for (; m->k; m++) {
        if (m->k == LOOP) {
            loop = m;
            continue;
        }
        if (m->k == END) {
            m = left-- ? loop : m;
            continue;
        }
        for (int i = 0; i < m->n; i++) {
            uint16_t xv = mem ? mem[x] : win_word(x), yv = mem ? mem[y] : win_word(y);
            uint16_t cv = c < 128 ? (uint16_t)(ref[c / 8][c % 8 * 2] << 8 | ref[c / 8][c % 8 * 2 + 1]) : 0xa5c3;
            CHECK(c55x_hwe_me(&h, m->k, ac, xv, yv, cv));
            x += m->x == 100 ? step : m->x;
            y += m->y == 100 ? step : m->y;
            c += m->c;
        }
    }
    sad[0] = ac[0] & 0xffff;
    sad[1] = (unsigned)(ac[0] >> 16);
    sad[2] = (unsigned)ac[1];
}

static void test_copr_motion(void)
{
    static const struct { const Me *m; int off[3]; } T[] = {
        { me8, { 0, 8, 16 } }, { me4, { 0, 4, 8 } }, { me2, { 0, 2, 4 } }, { me1, { 1, 2, 3 } }, { me_odd, { 0, 1, 2 } },
    };
    uint8_t ref[16][16];
    unsigned seed = 99, sad[3];
    for (int i = 0; i < 256; i++) {
        seed = seed * 1103515245 + 12345;
        ref[i / 16][i % 16] = (uint8_t)(seed >> 20);
    }
    for (size_t t = 0; t < sizeof(T) / sizeof(T[0]); t++) {
        fill_win((unsigned)t + 50);
        int w = 3 * (WIN / 2) + 2;                              /* line 3, pixel 4 */
        run_me(T[t].m, ref, w, w + WIN / 2, WIN - 15, NULL, sad);
        for (int k = 0; k < 3; k++) {
            unsigned want = 0;
            for (int i = 0; i < 256; i++) {
                int d = win[3 + i / 16][4 + T[t].off[k] + i % 16] - ref[i / 16][i % 16];
                want += (unsigned)(d < 0 ? -d : d);
            }
            CHECKEQ(sad[k], want & 0xffff);
        }
    }
    /* half pixels: the block interpolated, then the search for each kind of position.  Of the four words of a cell (U, the
     * original; a line below M, R) the first two results are one whole pixel apart */
    fill_win(77);
    run_interp(9, 4, 1, 1);
    static const struct { int at, hx, hy; } P[] = { { 18, 1, 1 }, { 19, 2, 1 }, { 36, 1, 2 }, { 37, 2, 2 }, { 54, 1, 3 }, { 55, 2, 3 } };
    for (size_t t = 0; t < sizeof(P) / sizeof(P[0]); t++) {
        run_me(me_half1, ref, P[t].at, P[t].at + 36, 42, interp, sad);
        for (int k = 0; k < 2 - (P[t].hx & 1 ? 0 : 1); k++) {
            unsigned want = 0;
            for (int i = 0; i < 256; i++) {
                int d = half_pixel(2 * 9 + P[t].hx + 2 * k + i % 16 * 2, 2 * 4 + P[t].hy + i / 16 * 2, 1) - ref[i / 16][i % 16];
                want += (unsigned)(d < 0 ? -d : d);
            }
            CHECKEQ(sad[k], want & 0xffff);
        }
    }
}

/* the instruction itself: three pointers, both accumulators; from the encoder at 00492Ch */
static void test_copr_motion_memory(void)
{
    uint8_t p[] = { 0x85, 0x04, 0x85, 0x06, 0x9b,               /* COPR2 #82,AC0,AC1,*AR0+,*AR1,*CDP+,AC0,AC1 */
                    0x84, 0x04, 0x91, 0xc7, 0x9b,               /* AC0, AC1 = copr(#79, AC0, AC1, *AR0+, *AR1+, *CDP+) */
                    0x84, 0x00, 0x80, 0x04, 0x9b };             /* AC0, AC1 = copr(#64, AC0, AC1, *AR0, *AR1, *CDP) */
    C55xHweInsn d;
    CHECKEQ(c55x_hwe_decode(p, 5, &d), 5);
    CHECKEQ(d.k8, 82);
    CHECKEQ(c55x_hwe_decode(p + 5, 5, &d), 5);
    CHECKEQ(d.k8, 79);
    CHECKEQ(d.src, 0);
    CHECKEQ(d.dst, 1);
    C55x *s = load(p, sizeof(p));
    s->r.ac[0] = s->r.ac[1] = 0x55aa55aa;
    s->r.ar[0] = 0x100;
    s->r.ar[1] = 0x200;
    s->r.cdp = 0x300;
    data[0x100] = 0x1020;
    data[0x300] = 0x0f25;
    for (int i = 0; i < 3; i++) {
        CHECKEQ((unsigned)c55x_step(s), C55X_OK);
    }
    CHECKEQ(s->r.ac[0] & 0xffff, 1 + 5);
    CHECKEQ(s->r.ar[0], 0x102);
    CHECKEQ(s->r.ar[1], 0x201);
    CHECKEQ(s->r.cdp, 0x302);
    CHECKEQ(traps, 0);
}

/* pairs of the BB5 phones' DSP programs that the table lacked (it came from the Nokia tablets' programs only) [V dis55].  The
 * first stopped the 6630's DSP at the first video frame */
static void test_fused_bb5(void)
{
    static const struct { uint8_t b[6]; int len; uint8_t h1[4], h2[4]; int l1, l2; } T[] = {
        { { 0x8d, 0x41, 0x8f, 0xdf, 0x25, 0x35 }, 6, { 0xdf, 0x41, 0x25 }, { 0xdf, 0x61, 0x35 }, 3, 3 },     /* MOV uns(*AR2),AC2 || MOV uns(*AR3),AC3: dis55 leaves
         * the second uns out, masm55 makes this word only with it; the core ran it without */
        { { 0x8a, 0x00, 0x80, 0xe6, 0x00 }, 5, { 0xa0, 0x01 }, { 0xe6, 0x21, 0x00 }, 2, 3 },           /* MOV *AR0,AC0 || MOV #0,*AR1 */
        { { 0x8a, 0x10, 0x8a, 0x1a, 0xb1 }, 5, { 0xaa, 0x10 }, { 0x14, 0xb1, 0x82 }, 2, 3 },           /* MOV @#08h,AR2 || ASUB XAR3,XAR0 */
        { { 0x8e, 0x63, 0x7b, 0x11, 0x18, 0xc1 }, 6, { 0xeb, 0x63, 0x18 }, { 0x14, 0xc1, 0x71 }, 3, 3 }, /* MOV AC1,dbl(*AR3+) || AMOV XAR4,XCDP */
        /* bug: dis55 shows this one and 8e841eeb1208 (AC0 - memory) alike, and the table made it the other: half-pixel macroblocks of the 6630's
         * videos had a residual with the wrong sign [V masm55] */
        { { 0x8e, 0x84, 0x1e, 0xeb, 0x14, 0x08 }, 6, { 0xee, 0x83, 0x14 }, { 0xeb, 0x03, 0x08 }, 3, 3 }, /* SUB AC0,dual(*AR4+),AC1 || MOV AC0,dbl(*AR0+) */
    };
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
        uint8_t h1[12], h2[12];
        int l1 = 0, l2 = 0;
        CHECKEQ(c55x_unfuse(T[i].b, 6, h1, &l1, h2, &l2), T[i].len);
        CHECKEQ(l1, T[i].l1);
        CHECKEQ(l2, T[i].l2);
        for (int k = 0; k < l1; k++) {
            CHECKEQ(h1[k], T[i].h1[k]);
        }
        for (int k = 0; k < l2; k++) {
            CHECKEQ(h2[k], T[i].h2[k]);
        }
    }
}

static void test_mov_smem_mdp(void)
{
    uint8_t p[] = { 0xdc, 0x01, 0xe2, 0xdc, 0x21, 0xd2 };   /* MOV *AR0,MDP67; MOV *AR1,MDP05 */
    C55x *s = load(p, sizeof(p));
    s->r.ar[0] = 0x100;
    s->r.ar[1] = 0x101;
    data[0x100] = 0x21;
    data[0x101] = 0x03;
    c55x_step(s);
    CHECKEQ(s->r.arh[6], 0x21);
    CHECKEQ(s->r.arh[7], 0x21);
    CHECKEQ(s->r.arh[5], 0);
    c55x_step(s);
    CHECKEQ(s->r.arh[0], 3);
    CHECKEQ(s->r.arh[5], 3);
    CHECKEQ(s->r.arh[6], 0x21);
}

/* bug: the table of fused pairs was made from the programs at hand, and making it again from the BB5 phones' lost the
 * N800's pairs: its DSP stopped at the start-up tune.  The word is regular, so any two instructions fuse: here half 1 x
 * half 2 of each kind, with every pointer mode [V dis55 of the words] */
static void test_fused_any_pair(void)
{
    static const uint8_t mode[8] = { 0x01, 0x03, 0x05, 0x07, 0x13, 0x09, 0x15, 0x0B };
    static const struct { uint8_t op, tail[2]; int n; } H[] = {
        { 0xA2, { 0 }, 0 }, { 0xB1, { 0 }, 0 }, { 0xC7, { 0 }, 0 },     /* MOV Smem,T2 / Smem << #16,AC1 / T3,Smem */
        { 0xD6, { 0x50 }, 1 }, { 0xEB, { 0xC5 }, 1 }, { 0xF9, { 0x08, 0x38 }, 2 },
    };
    for (int i = 0; i < 6; i++) {
        for (int j = 0; j < 6; j++) {
            for (int p = 0; p < 64; p++) {
                int q = (p * 5 + 3) & 63, n = 4;
                uint8_t w[8] = { 0x80 | H[i].op >> 4, p << 2 | q >> 4, (q & 15) << 4 | (H[i].op & 15), H[j].op };
                uint8_t h1[12], h2[12];
                int l1, l2, xy[2] = { 0, 0 };
                for (int k = 0; k < H[i].n; k++) {
                    w[n++] = H[i].tail[k];
                }
                for (int k = 0; k < H[j].n; k++) {
                    w[n++] = H[j].tail[k];
                }
                if (n > 7) {
                    continue;
                }
                CHECKEQ(c55x_unfuse_xy(w, n, h1, &l1, h2, &l2, xy), n);
                CHECKEQ(l1, 2 + H[i].n);
                CHECKEQ(l2, 2 + H[j].n);
                CHECKEQ(h1[0], H[i].op);
                CHECKEQ(h2[0], H[j].op);
                CHECKEQ(h1[1], (p >> 3) << 5 | mode[p & 7]);
                CHECKEQ(h2[1], (q >> 3) << 5 | mode[q & 7]);
                CHECK(!memcmp(h1 + 2, H[i].tail, H[i].n) && !memcmp(h2 + 2, H[j].tail, H[j].n));
                CHECK(xy[0] && xy[1]);
                CHECKEQ(c55x_unfuse_xy(w, n - 1, h1, &l1, h2, &l2, xy) == n, 0);   /* cut short */
            }
        }
    }
}

/* fused pairs of the codec modules (dis55 4.4.1): MPYM *AR7,T3,AC3 || ASUB #3,AR2 and MOV AC0,*AR3+ || MOV AC1,*AR4+ */
static void test_fused_codec_forms(void)
{
    uint8_t p[] = { 0x8d, 0xe1, 0xa3, 0x1e, 0x37, 0x03, 0x8c, 0x66, 0x10, 0xc1 };
    C55x *s = load(p, sizeof(p));
    s->r.ar[7] = 0x100;
    s->r.ar[2] = 0x50;
    s->r.ar[3] = 0x200;
    s->r.ar[4] = 0x300;
    s->r.t[3] = 7;
    s->r.ac[0] = 0x11;
    s->r.ac[1] = 0x22;
    data[0x100] = 6;
    CHECKEQ((unsigned)c55x_step(s), C55X_OK);
    CHECKEQ(s->r.ac[3], 42);
    CHECKEQ(s->r.ar[2], 0x4d);
    CHECKEQ((unsigned)c55x_step(s), C55X_OK);
    CHECKEQ(data[0x200], 0x11);
    CHECKEQ(data[0x300], 0x22);
    CHECKEQ(s->r.ar[3], 0x201);
}

/* the 770's gateway refused most TADDs (BADADR): MOV AR1,HI(AC0) kept the old low half of AC0, which the program then
 * ORed into the address of the task */
static void test_mov_ta_hi_clears_low(void)
{
    uint8_t p[] = { 0x52, 0x90, 0x52, 0x91 };       /* MOV AR1,HI(AC0); MOV AR1,HI(AC1) */
    C55x *s = load(p, sizeof(p));
    s->r.ar[1] = 0x8;
    s->r.ac[0] = 0x15;
    c55x_step(s);
    CHECKEQ(s->r.ac[0], 0x80000);
    s->r.ar[1] = 0x8000;
    s->r.ac[1] = 0x1234;
    s->r.st1 |= ST1_SXMD;
    c55x_step(s);
    CHECKEQ(s->r.ac[1], 0xff80000000ull);
}

/* The MP3 decoder's synthesis filter (mp3.o 1039B1h) steps back through its 1024-word ring with ASUB #128,AR4 while
 * AR4LC is set: the index stayed at -64, and the first word of the copy was written below the ring, over the priority
 * and mask of a DSP/BIOS task object. The scheduler then ran an empty ready queue and the DSP jumped to 080000h
 * (Nokia 770 Video player). AADD / ASUB wrap like *ARn+ does; the same instructions on a linear ARn or on Tn do not */
/* A board that sets mem_private says itself when memory changed: a DMA write over decoded code, the ARM's loader */
static void test_code_changed_behind_the_core(void)
{
    uint8_t p[] = { 0x3c, 0x15, 0x4a, 0xfc };       /* loop: MOV #1,T1; B loop */
    C55x *s = load(p, sizeof(p));
    uint32_t pc = s->r.pc;
    s->mem_private = 1;
    c55x_step(s);
    CHECKEQ(s->r.t[1], 1);
    prog[pc + 1] = 0x25;
    c55x_mem_written(pc / 2);
    s->r.pc = pc;
    c55x_step(s);
    CHECKEQ(s->r.t[1], 2);
    prog[pc + 1] = 0x35;
    c55x_code_changed();
    s->r.pc = pc;
    c55x_step(s);
    CHECKEQ(s->r.t[1], 3);
}

/* amr_encoder_lsp_not_found: with the same *ARn+ as Xmem and Ymem the pointer moved twice and Ymem read the next word, so
 * Az_lsp of the Nokia 6630's AMR encoder built wrong polynomials, found no roots and recorded speech was noise */
static void test_dual_operands_same_moving_pointer(void)
{
    uint8_t p[] = {
        0x82, 0x45, 0x10, 0x18,         /* MPY *AR2+,*CDP,AC1 :: MPY *AR2+,*CDP,AC2 */
        0x83, 0x69, 0xa4, 0x24,         /* MAS *AR3-,*CDP,AC2 :: MAC *AR3-,*CDP,AC1 */
    };
    C55x *s = load(p, sizeof(p));
    s->r.ar[2] = 0x2000;
    s->r.ar[3] = 0x2008;
    s->r.cdp = 0x2100;
    for (int i = 0; i < 9; i++) {
        c55x_dwrite(s, 0x2000 + i, (uint16_t)(0x10 + i * i));
    }
    c55x_dwrite(s, 0x2100, 1);
    c55x_step(s);
    CHECKEQ(s->r.ac[1], 0x10);
    CHECKEQ(s->r.ac[2], 0x10);
    CHECKEQ(s->r.ar[2], 0x2001);
    c55x_step(s);
    CHECKEQ(s->r.ac[1], 0x10 + 0x50);
    CHECKEQ(s->r.ac[2], (0x10 - 0x50) & 0xFFFFFFFFFFull);
    CHECKEQ(s->r.ar[3], 0x2007);
}

/* The video scaler's chroma filter reads U at *AR2+ and V at *AR2(T0) in one instruction; V came from one word further
 * on (the pointer had moved already), so the V line was shifted and ended in 0: a green stripe at the right edge */
static void test_dual_operands_same_pointer(void)
{
    uint8_t p[] = {
        0x83, 0x45, 0x71, 0x04,         /* MAC *AR2+,*CDP+,AC0 :: MAC *AR2(T0),*CDP+,AC1 */
        0x83, 0x5d, 0x11, 0x04,         /* the operands the other way round: X = *AR2(T0), Y = *AR2+ */
    };
    C55x *s = load(p, sizeof(p));
    s->r.ar[2] = 0x2000;
    s->r.t[0] = 4;
    s->r.cdp = 0x2100;
    for (int i = 0; i < 8; i++) {
        c55x_dwrite(s, 0x2000 + i, (uint16_t)(0x10 + i));
        c55x_dwrite(s, 0x2100 + i, 1);
    }
    c55x_step(s);
    CHECKEQ(s->r.ac[0], 0x10);
    CHECKEQ(s->r.ac[1], 0x14);
    CHECKEQ(s->r.ar[2], 0x2001);
    c55x_step(s);
    CHECKEQ(s->r.ac[0], 0x10 + 0x15);
    CHECKEQ(s->r.ac[1], 0x14 + 0x11);
    CHECKEQ(s->r.ar[2], 0x2002);
}

static void test_aadd_asub_circular(void)
{
    uint8_t p[] = {
        0x14, 0x80, 0xc6,       /* ASUB #128,AR4 */
        0x14, 0x60, 0xc2,       /* ASUB T2,AR4 */
        0x14, 0x80, 0xc4,       /* AADD #128,AR4 */
        0x14, 0x60, 0xc0,       /* AADD T2,AR4 */
        0x14, 0x70, 0xc0,       /* AADD T3,AR4: a negative step */
        0x14, 0x80, 0xb6,       /* ASUB #128,AR3: linear */
        0x14, 0x80, 0x56,       /* ASUB #128,T1 */
    };
    C55x *s = load(p, sizeof(p));
    s->r.st2 = 1 << 4;
    s->r.bk47 = 1024;
    s->r.bk03 = 1024;
    s->r.bsa45 = 0x9780;
    s->r.t[1] = 0x40;
    s->r.t[2] = 64;
    s->r.t[3] = 0xfff0;
    s->r.ar[4] = 0x40;
    s->r.ar[3] = 0x40;
    c55x_step(s);
    CHECKEQ(s->r.ar[4], 0x3c0);
    s->r.ar[4] = 0x20;
    c55x_step(s);
    CHECKEQ(s->r.ar[4], 0x3e0);
    c55x_step(s);
    CHECKEQ(s->r.ar[4], 0x60);
    s->r.ar[4] = 0x3c0;
    c55x_step(s);
    CHECKEQ(s->r.ar[4], 0);
    c55x_step(s);
    CHECKEQ(s->r.ar[4], 0x3f0);
    c55x_step(s);
    CHECKEQ(s->r.ar[3], 0xffc0);
    c55x_step(s);
    CHECKEQ(s->r.t[1], 0xffc0);
}

int main(void)
{
    test_decode_lengths();
    test_mov_add_k4();
    test_overflow_saturation();
    test_carry();
    test_bset_st1();
    test_rpt();
    test_block_repeat();
    test_nested_block_repeat();
    test_parallel_pair();
    test_smem_modes();
    test_nested_loops_same_end();
    test_loop_ends_with_skipped_insn();
    test_mpym_t3_loads_after_multiply();
    test_circular();
    test_lmem_odd();
    test_multiply();
    test_mac_round();
    test_call_ret();
    test_branches();
    test_xcc();
    test_interrupt();
    test_idle_wakeup();
    test_nop16();
    test_pshboth();
    test_traps();
    test_eb_xar_store();
    test_caclr_completes();
    test_baddr();
    test_mpymk();
    test_bitmem();
    test_xcc_after_insn();
    test_xcc96_before_insn();
    test_exp();
    test_timer_starts_on_start_bit();
    test_que_put();
    test_fused_devmatch();
    test_fused_rebuild();
    test_fused_store_advance();
    test_boot_vector_stable();
    test_mmr();
    test_ifr_write_one_clears();
    test_sub_smem_direction();
    test_xcc_9f_conditions_next();
    test_xccpart_address_phase();
    test_pair_aadd_before_store_value();
    test_aadd_xar_carries();
    test_carry_of_abs_neg_sftl();
    test_pop_keeps_high_part();
    test_brc1_loads_brs1();
    test_swapp();
    test_satr_clears_low();
    test_poll_loop_skipped();
    test_decode_memo_checks_bytes();
    test_fused_dual_pointer_ignores_arms();
    test_fused_pair_middle_byte_is_no_qualifier();
    test_dualmac_hi_lo_coefficients();
    test_dma_frames_and_interrupts();
    test_dma_waits_for_endprog();
    test_dma_next_block_length();
    test_dma_one_shot_and_repeat();
    test_dma_pages_as_callbacks();
    test_n8_channels_swapped();
    test_dualmac_40_reads_st1();
    test_dma_memory_to_memory();
    test_dma_bytes();
    test_copr_idct();
    test_copr_idct_passes_overlap();
    test_copr_half_pel();
    test_copr_half_pel_chained();
    test_copr_encodings();
    test_copr_memory();
    test_copr_fdct();
    test_copr_interp_encoder();
    test_copr_motion();
    test_copr_motion_memory();
    test_fused_bb5();
    test_fused_any_pair();
    test_mov_smem_mdp();
    test_fused_codec_forms();
    test_mov_ta_hi_clears_low();
    test_aadd_asub_circular();
    test_dual_operands_same_pointer();
    test_dual_operands_same_moving_pointer();
    test_code_changed_behind_the_core();
    test_trace();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}

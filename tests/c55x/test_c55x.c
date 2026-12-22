/*
 * Host unit tests of the C55x core (src/c55x). Programs are hand-assembled from SPRU374G Table 6-1.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "../../src/qemu-ngage/hw/arm/nokia770_dsp_dma.h"
#include "../../src/c55x/c55x.h"
#include "../../src/c55x/c55x_boot.h"
#include "../../src/c55x/c55x_fused.h"
#include "../../src/qemu-ngage/hw/arm/nokia770_dsp_timer.h"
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
static const C55xBus bus = { NULL, pf, dr, dw, ir, iw, tr, NULL };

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
    /* three ambiguous pairs; the row with more fixed bits wins [verified: dis55 4.4.1 agrees on the 770 image]:
     * FDDD111x MOV dbl(Lmem), pair(TAx) vs  XDDD1111 MOV dbl(Lmem), XAdst;
     * 14h FSSSxxxx FDDD0001 AMOV TAx, TAy vs XXXX0001 XXXX0001 AMOV XACsrc, XACdst (and the 1001 alt) */
    CHECKEQ(ov, 3);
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
static const C55DmaBus dma_bus = { NULL, dma_rd, dma_wr };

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
    test_dma_one_shot_and_repeat();
    test_trace();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}

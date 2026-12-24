/*
 * What an instruction reads and writes, for the parallel pairs: included by c55x.c only.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Both halves of a pair start from the same registers.  When no half touches what the other writes they can simply run one
 * after the other, without copies of the register set: that is the case for nearly every pair a compiler writes.  The sets
 * may name too much (the pair then runs the general, slow way) but never too little: tests/c55x/test_c55x_fast.c changes
 * each register before an instruction and looks which others follow.
 */
#include <string.h>

enum {
    /* bits 0-15: the FSSS/FDDD registers, AC0-3, T0-3, AR0-7 (with their high parts) */
    D_CDP = 1u << 16, D_SP = 1u << 17, D_TC1 = 1u << 18, D_TC2 = 1u << 19, D_CY = 1u << 20, D_OV0 = 1u << 21,
    D_CTL = 1u << 25,           /* PC, repeats and loops, the return registers */
    D_DP = 1u << 26,
    D_MISC = 1u << 27,          /* BKxx, BSAxx, PDP, CSR, BRCx, BRS1, TRNx */
    D_TC = D_TC1 | D_TC2, D_FLAGS = D_TC | D_CY | 15u << 21, D_AC = 15, D_T = 0xF0, D_AR = 0xFF00,
};

typedef struct {
    uint32_t rd, wr;            /* operands and results */
    uint32_t ard, awr;          /* for the addresses: read, and moved */
    uint8_t load, store;
    uint8_t ea;                 /* the only address is an Smem (1) or Lmem (2) at byte 1, 3: others, 0: none */
} Deps;

static uint32_t d_ov(int ac) { return D_OV0 << (ac & 3); }

/* a D-unit result in ACx: overflow, and CARRY for additions */
static uint32_t d_ac(int ac) { return 1u << (ac & 3) | d_ov(ac); }

/* the result of an ALU operation in any register */
static uint32_t d_dst(int f) { return f < 4 ? d_ac(f) | D_CY : 1u << (f & 15); }

static uint32_t d_xa(int x) { return x < 4 ? 1u << x : x < 6 ? D_SP : x == 6 ? D_DP : x == 7 ? D_CDP : 1u << x; }

static void d_smem(Deps *d, uint8_t a, int kind)
{
    int mode = (a >> 1) & 15, n = a >> 5;
    d->ea = (uint8_t)kind;
    d->ard |= D_MISC;
    if (!(a & 1)) {
        d->ard |= D_SP | D_DP;
    } else if (mode == 8) {
        d->ard |= D_CDP | D_DP;
        d->awr |= n == 4 || n == 5 || n == 7 ? D_CDP : 0;
    } else {
        d->ard |= 1u << (8 + n) | 1u << 4 | 1u << 5 | 1u << 8;          /* T0, T1; AR0 for T0 with C54CM */
        d->awr |= (mode >= 1 && mode <= 4) || mode == 7 || mode >= 9 ? 1u << (8 + n) : 0;
    }
}

static void d_xy(Deps *d, const uint8_t *b, int two)
{
    int x = b[1] >> 5, y = ((b[1] & 3) << 1) | b[2] >> 7;
    d->ea = 3;
    d->ard |= D_MISC | 1u << 4 | 1u << 5 | 1u << 8 | 1u << (8 + x) | (two ? 1u << (8 + y) : 0);
    d->awr |= 1u << (8 + x) | (two ? 1u << (8 + y) : 0);
}

static void d_cmem(Deps *d)
{
    d->ea = 3;
    d->ard |= D_CDP | D_MISC | 1u << 4;
    d->awr |= D_CDP;
}

static void d_cond(Deps *d, int c)
{
    int top = (c >> 4) & 7, lo = c & 15;
    if (top < 6) {
        d->rd |= 1u << lo;
    } else {
        d->rd |= D_FLAGS;
        d->wr |= lo < 4 ? d_ov(lo) : 0;
    }
}

/* 0: not described, the pair runs the general way */
static int deps(const C55xInsn *in, Deps *d)
{
    const uint8_t *b = in->b;
    int f1 = b[1] >> 4, f2 = b[1] & 15, dd = b[1] >> 6, ss = (b[1] >> 4) & 3;       /* register forms */
    int g1 = b[2] >> 4, g2 = b[2] & 15, sd = b[2] >> 6, md = (b[2] >> 4) & 3;       /* Smem forms */
    int h1 = b[3] >> 4, h2 = b[3] & 15, hs = b[3] >> 6, hd = (b[3] >> 4) & 3;       /* byte 3 */

    memset(d, 0, sizeof(*d));
#define S1(x) (1u << (x))
#define SM(load_, store_) (d_smem(d, b[1], 1), d->load = load_, d->store = store_)
#define LM(load_, store_) (d_smem(d, b[1], 2), d->load = load_, d->store = store_)
    switch (in->id) {
    case OP_NOP: break;

    case OP_MOV_RR: d->rd = S1(f1); d->wr = d_dst(f2); break;
    case OP_MOV_K4: case OP_MOV_NK4: d->wr = S1(f2); break;
    case OP_MOV_K16_DST: case OP_AMOV_D16: d->wr = S1(h1); break;
    case OP_ADD_RR: case OP_SUB_RR: case OP_AND_RR: case OP_OR_RR: case OP_XOR_RR: case OP_MAX: case OP_MIN:
        d->rd = S1(f1) | S1(f2);
        d->wr = d_dst(f2);
        break;
    case OP_ADD_K4: case OP_SUB_K4: d->rd = S1(f2); d->wr = d_dst(f2); break;
    case OP_ABS: case OP_NEG: case OP_NOT: d->rd = S1(f1); d->wr = d_dst(f2); break;
    case OP_ADD_K16: case OP_SUB_K16: case OP_AND_K16: case OP_OR_K16: case OP_XOR_K16:
        d->rd = S1(h2);
        d->wr = d_dst(h1);
        break;
    case OP_AND_K8: case OP_OR_K8: case OP_XOR_K8: d->rd = S1(g2); d->wr = S1(g1); break;
    case OP_AADD_RR: case OP_ASUB_RR: case OP_AMOV_RR: d->rd = S1(f1) | S1(g1) | D_MISC; d->wr = S1(g1); break;
    case OP_AADD_P8: case OP_ASUB_P8: case OP_AMOV_P8: d->rd = S1(g1) | D_MISC; d->wr = S1(g1); break;
    case OP_AMOV_XAC: case OP_AADD_XAC: case OP_ASUB_XAC: d->rd = d_xa(f1) | d_xa(g1); d->wr = d_xa(g1); break;
    case OP_AADD_K8_SP: d->rd = d->wr = D_SP; break;
    case OP_MOV_K7_DPH: d->wr = D_DP; break;
    case OP_MOV_K9_PDP: case OP_MOV_K12: d->wr = D_MISC; break;
    case OP_MOV_K16_X: d->wr = D_DP | D_SP | D_CDP | D_MISC; break;
    case OP_MOV_HI_TA: d->rd = S1(ss); d->wr = S1(f2); break;
    case OP_MOV_TA_HI: d->rd = S1(f1); d->wr = S1(b[1] & 3); break;
    case OP_MOV_SPEC_TA: d->rd = D_SP | D_CDP | D_MISC | D_CTL; d->wr = S1(f2); break;
    case OP_MOV_TA_SPEC: d->rd = S1(f1); d->wr = D_SP | D_CDP | D_MISC; break;
    case OP_MOV_XSRC: d->rd = d_xa(f1); d->wr = d_xa(f2); break;
    case OP_SWAP: {
        int k = b[1] & 0x3f;
        if (!strchr("\x04\x05\x08\x09\x0C\x0D\x0E\x0F\x10\x14\x18\x1C\x1E\x2C\x38", k) && k != 1) {
            return 0;                           /* no such exchange: it traps */
        }
        d->rd = d->wr = k == 0 || k == 1 || k == 0x10 ? D_AC : k == 4 || k == 5 || k == 0x14 ? D_T :
                        k == 8 || k == 9 || k == 0x18 || k == 0x38 ? D_AR : D_T | D_AR;
        break;
    }
    case OP_BITST: {
        int k = f1;                             /* the flags of ST0; the other status bits steer everything */
        if (((b[1] >> 1) & 3) || k < 9) {
            return 0;
        }
        d->wr = k == 13 ? D_TC1 : k == 12 ? D_TC2 : k == 11 ? D_CY : k == 10 ? d_ov(0) : k == 9 ? d_ov(1) :
                k == 15 ? d_ov(2) : d_ov(3);
        break;
    }

    /* the stacks */
    case OP_PSH1: d->rd = S1(f1) | D_SP; d->wr = D_SP; d->store = 1; break;
    case OP_PSH2: d->rd = S1(f1) | S1(f2) | D_SP; d->wr = D_SP; d->store = 1; break;
    case OP_POP1: d->rd = S1(f1) | D_SP; d->wr = S1(f1) | D_SP; d->load = 1; break;
    case OP_POP2: d->rd = d->wr = S1(f1) | S1(f2) | D_SP; d->load = 1; break;
    case OP_PSHDBL_AC: d->rd = S1(ss) | D_SP; d->wr = D_SP; d->store = 1; break;
    case OP_POPDBL_AC: d->rd = d->wr = S1(ss) | D_SP; d->load = 1; break;
    case OP_PSHBOTH: d->rd = d_xa(f1) | D_SP; d->wr = D_SP; d->store = 1; break;
    case OP_POPBOTH: d->rd = d->wr = d_xa(f1) | D_SP; d->load = 1; break;
    case OP_PSH_SMEM: SM(1, 1); d->rd = d->wr = D_SP; break;
    case OP_PSH_LMEM: LM(1, 1); d->rd = d->wr = D_SP; break;

    /* shifts and constants */
    case OP_ACC_SHIFTW: d->rd = S1(ss) | S1(dd); d->wr = d_dst(dd); break;
    case OP_SFTSC: d->rd = S1(ss); d->wr = d_dst(dd); break;
    case OP_SFTS_T: case OP_SFTL_T: case OP_SFTSC_T: d->rd = S1(ss) | S1(4 + ((b[1] >> 2) & 3)); d->wr = d_dst(dd); break;
    case OP_SFTS_1: d->rd = S1(f2); d->wr = d_dst(f2); break;
    case OP_SFTL_1: d->rd = S1(f1); d->wr = d_dst(f1) | D_CY; break;
    case OP_ADD_SHT: case OP_SUB_SHT:
        d->rd = S1(ss) | S1(dd) | S1(4 + ((b[1] >> 2) & 3));
        d->wr = d_dst(dd);
        break;
    case OP_K16SHFT: case OP_K16_16: d->rd = S1(hs) | D_CY; d->wr = d_dst(hd); break;
    case OP_ROUND: case OP_SAT: d->rd = S1(ss); d->wr = d_ac(dd); break;
    case OP_EXP: d->rd = S1(ss); d->wr = S1(4 + md); break;
    case OP_BFX: d->rd = S1(b[3] & 3); d->wr = S1(h1); break;
    case OP_CMP: d->rd = S1(f1) | S1(g1); d->wr = b[2] & 1 ? D_TC2 : D_TC1; break;
    case OP_CMPLOG: d->rd = S1(f1) | S1(g1) | D_TC; d->wr = b[2] & 1 ? D_TC2 : D_TC1; break;

    /* multiplies */
    case OP_MPY_AC: d->rd = S1(ss) | S1(dd); d->wr = d_ac(dd); break;
    case OP_ACMUL: d->rd = S1(ss) | S1(dd); d->wr = d_ac(dd); break;
    case OP_MPY_T: case OP_MAC_T: case OP_MAC_T2: case OP_MAS_T:
        d->rd = S1(ss) | S1(dd) | S1(4 + ((b[1] >> 2) & 3));
        d->wr = d_ac(dd);
        break;
    case OP_MPYK8: case OP_MACK8: d->rd = S1(sd) | S1(4 + ((b[2] >> 2) & 3)); d->wr = d_ac(md); break;
    case OP_MPYK16: case OP_MACK16: d->rd = S1(hs) | S1(4 + ((b[3] >> 2) & 3)); d->wr = d_ac(hd); break;
    case OP_MPYMK: SM(1, 0); d->rd = S1(hs); d->wr = d_ac(hd) | (b[3] & 2 ? S1(7) : 0); break;
    case OP_MPYM_SMEM_AC: SM(1, 0); d->rd = S1(b[2] & 3); d->wr = d_ac(md) | (b[2] & 0x80 ? S1(7) : 0); break;
    case OP_MPYM_T: SM(1, 0); d->rd = S1(4 + (b[2] & 3)); d->wr = d_ac(md) | (b[2] & 0x80 ? S1(7) : 0); break;
    case OP_MACM_T: case OP_MASM_T:
        SM(1, 0);
        d->rd = S1(b[2] & 3) | S1(4 + ((b[2] >> 2) & 3));
        d->wr = d_ac(md) | (b[2] & 0x80 ? S1(7) : 0);
        break;
    case OP_SMEM_AC: SM(1, 0); d->rd = S1(b[2] & 3) | S1(md); d->wr = d_ac(md) | (b[2] & 0x80 ? S1(7) : 0); break;
    case OP_MACM_CMEM:
        SM(1, b[0] == 0xD0);
        d_cmem(d);
        d->rd = S1(md);
        d->wr = d_ac(md) | (b[2] & 0x80 ? S1(7) : 0);
        break;
    case OP_MPYM_XY: case OP_MACM_XY:
        d_xy(d, b, 1);
        d->load = 1;
        d->rd = S1((b[2] >> 2) & 3);
        d->wr = d_ac(b[2] & 3) | (b[3] & 2 ? S1(7) : 0);
        break;
    case OP_MOV_XY: case OP_MOV_DBLXY: d_xy(d, b, 1); d->load = d->store = 1; break;
    case OP_ADD_XY: case OP_SUB_XY: case OP_MOV_XY_AC: d_xy(d, b, 1); d->load = 1; d->wr = d_dst(b[2] & 3); break;
    case OP_MOV_AC_XY: d_xy(d, b, 1); d->store = 1; d->rd = S1(b[2] & 3); break;

    /* Smem */
    case OP_AMAR_SMEM: SM(0, 0); break;
    case OP_AMAR_XA: SM(0, 0); d->wr = d_xa(g1); break;
    case OP_MOV_SMEM_DST: SM(1, 0); d->wr = S1(b[0] & 15); break;
    case OP_MOV_SMEM16_AC: SM(1, 0); d->wr = S1(b[0] & 3); break;
    case OP_MOV_SMEM_AC_U: SM(1, 0); d->wr = S1(md); break;
    case OP_LDBYTE: SM(1, 0); d->wr = S1(g1); break;
    case OP_LDBYTE_SH: SM(1, 0); d->wr = d_ac(sd); break;
    case OP_SMEM_SHIFTW: SM(1, 0); d->rd = S1(hs); d->wr = d_dst(hd); break;
    case OP_MOV_HI_SMEM: SM(0, 1); d->rd = S1(b[0] & 3); break;
    case OP_MOV_SRC_SMEM: SM(0, 1); d->rd = S1(b[0] & 15); break;
    case OP_MOV_K8_SMEM: case OP_MOV_K16_SMEM: SM(0, 1); break;
    case OP_STBYTE: SM(1, 1); d->rd = S1(g1); break;
    case OP_MOV_HI_AC_SMEM: case OP_MOV_ACSHW_SMEM: case OP_MOV_HIACSHW_SMEM: SM(0, 1); d->rd = S1(sd); break;
    case OP_MOV_HI_ACSHW_SMEM: case OP_ST_SAT_SHW: SM(0, 1); d->rd = S1(hs); break;
    case OP_ST_SHT: SM(0, 1); d->rd = S1(sd) | S1(4 + md); break;
    case OP_ADD_SMEM: case OP_SUB_SMEM: case OP_SUB_SMEM_R: case OP_AND_SMEM: case OP_OR_SMEM: case OP_XOR_SMEM:
        SM(1, 0);
        d->rd = S1(g2);
        d->wr = d_dst(g1);
        break;
    case OP_ADD_SMEM16: case OP_SUB_SMEM16: case OP_ADD_SMEM_U: case OP_SUB_SMEM_U: case OP_SUB_SMEM16_R:
        SM(1, 0);
        d->rd = S1(sd) | D_CY;                  /* CARRY may stay as it was: "<< #16" */
        d->wr = d_dst(md);
        break;
    case OP_SMEM_SHT: SM(1, 0); d->rd = S1(sd) | S1(4 + ((b[2] >> 2) & 3)); d->wr = d_dst(md); break;
    case OP_ADD_K16_SMEM: case OP_AND_K16_SMEM: case OP_OR_K16_SMEM: case OP_XOR_K16_SMEM: SM(1, 1); break;
    case OP_CMP_SMEM_K16: case OP_BAND: SM(1, 0); d->wr = b[0] & 1 ? D_TC2 : D_TC1; break;
    case OP_BTST_K4: SM(1, 0); d->wr = b[2] & 1 ? D_TC2 : D_TC1; break;
    case OP_BTST_SRC: SM(1, 0); d->rd = S1(g1); d->wr = b[2] & 1 ? D_TC2 : D_TC1; break;
    case OP_BITMEM: SM(1, 1); d->rd = S1(g1); d->wr = D_TC; break;
    case OP_MOV_SMEM_REG:
        SM(1, 0);
        d->wr = D_DP | D_CDP | D_SP | D_MISC | ((b[2] & 3) == 2 && g1 >= 13 ? D_AR : 0);
        break;
    case OP_MOV_REG_SMEM: SM(0, 1); d->rd = D_DP | D_CDP | D_SP | D_MISC; break;

    /* Lmem */
    case OP_MOV_LMEM_AC: LM(1, 0); d->wr = S1(md); break;
    case OP_MOV_AC_LMEM: LM(0, 1); d->rd = S1(md); break;
    case OP_ADD_LMEM: case OP_SUB_LMEM: case OP_SUB_LMEM_R: LM(1, 0); d->rd = S1(sd); d->wr = d_dst(md); break;
    case OP_DUAL16_LMEM: LM(1, 0); d->rd = S1(sd) | S1(4 + sd); d->wr = d_dst(md); break;
    case OP_DUAL16_SMEM: SM(1, 0); d->rd = S1(4 + sd); d->wr = d_dst(md); break;
    case OP_MOV_PAIRTA_LMEM: LM(0, 1); d->rd = S1(g1) | S1((g1 + 1) & 15); break;
    case OP_MOV_LMEM_PAIRTA: LM(1, 0); d->wr = S1(g1) | S1((g1 + 1) & 15); break;
    case OP_MOV_LMEM_XA: LM(1, 0); d->wr = d_xa(g1); break;
    case OP_MOV_XA_LMEM: LM(0, 1); d->rd = d_xa(g1); break;
    case OP_ST_SATDBL: case OP_ST_DUAL_SH1: LM(0, 1); d->rd = S1(md); break;
    case OP_ST_PAIR: LM(0, 1); d->rd = S1(md) | S1((md + 1) & 3); break;
    case OP_LD_PAIR: LM(1, 0); d->wr = S1(md) | S1((md + 1) & 3); break;

    /* control */
    case OP_B_L7: case OP_B_L16: case OP_B_P24: d->rd = d->wr = D_CTL; break;
    case OP_BCC_L4: case OP_BCC_L8: case OP_BCC_L16: case OP_BCC_P24:
        d_cond(d, b[1] & 0x7f);
        d->rd |= D_CTL;
        d->wr |= D_CTL;
        break;
    case OP_BCC_CMPK8: d->rd = S1(f1) | D_CTL; d->wr = D_CTL; break;
    case OP_RET: d->rd = d->wr = D_CTL | D_SP; d->load = 1; break;
    case OP_RETCC: d_cond(d, b[1] & 0x7f); d->rd |= D_CTL | D_SP; d->wr |= D_CTL | D_SP; d->load = 1; break;
    case OP_CALL_L16: case OP_CALL_P24: d->rd = d->wr = D_CTL | D_SP; d->store = 1; break;
    case OP_CALLCC_L16: case OP_CALLCC_P24:
        d_cond(d, b[1] & 0x7f);
        d->rd |= D_CTL | D_SP;
        d->wr |= D_CTL | D_SP;
        d->store = 1;
        break;
    case OP_XCC: case OP_XCCPART: d_cond(d, b[1] & 0x7f); d->wr |= D_CTL; break;
    case OP_RPT_K8: case OP_RPT_K16: d->wr = D_CTL; break;
    case OP_RPT_CSR: d->rd = D_MISC; d->wr = D_CTL; break;
    case OP_RPTB: case OP_RPTBLOCAL: d->rd = D_CTL | D_MISC; d->wr = D_CTL | D_MISC; break;
    default: return 0;
    }
#undef S1
#undef SM
#undef LM
    return 1;
}

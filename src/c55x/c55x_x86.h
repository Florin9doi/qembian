/*
 * The recompiler for x86-64 hosts: included by c55x.c only.  Other hosts run the interpreter.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A block is a run of units (an instruction or a pair) up to a branch, the end of a block repeat, or BLOCK_UNITS.  The
 * common instructions become host code; every other unit is a call of the interpreter's own run_unit, so nothing has to be
 * modelled twice to work.  The DSP's registers stay in C55xRegs: a block holds none of them from one unit to the next.
 *
 * What a block takes for granted, and what guards it:
 *  - the status bits that steer the arithmetic (jit_mode): part of the block's key; whatever writes them raises C55x.brk;
 *  - the program's bytes: compared again when code_gen has moved, as the decoded units;
 *  - which addresses end a block repeat (loop_end[]): marked by RPTB when it is translated and by every other write of
 *    REA0/REA1; a new mark drops all blocks.
 * C55x.brk ends the block after the running unit: an interrupt may be due, or one of the above has changed.  So interrupts
 * are taken at the same instruction as in the interpreter.
 */
#include <sys/mman.h>

enum { BLOCK_UNITS = 48, JIT_CODE = 128 << 20, JIT_BLOCKS = 32768, JIT_ROOM = 48 << 10, JIT_REPEAT = 512 };

typedef struct Block {
    uint32_t pc, gen, bytes;
    uint64_t key;                   /* jit_key: the status bits it was made for */
    uint8_t *entry;                 /* behind the prologue: where another block jumps to */
    int n;                          /* instructions it may run, at most */
    void (*fn)(C55x *s);
    struct Block *next;             /* the same slot */
    uint8_t *raw;                   /* the program bytes it was made of */
} Block;

typedef struct { uint8_t *jump, *back; int kind; uint32_t pc; int pend; } Slow;
enum { SLOW_READ, SLOW_READ2, SLOW_WRITE, SLOW_SAT };

typedef struct {
    C55x *s;
    uint8_t *p, *end;
    Slow slow[1024];
    int nslow;
    uint8_t *out[512];              /* jumps to the end of the block */
    int nout;
    uint32_t mode;
    uint64_t key;                   /* jit_key */
    int pend;                       /* instructions run but not yet counted in s->insns */
    uint32_t pc;                    /* the unit being translated */
    int nstore;                     /* writes waiting in stack slots */
    int ea_slot;                    /* the operand address is in this slot already, -1: compute it */
    int failed;
    uint32_t old;                   /* D_*: registers whose loads go to C55x.old, for the second half of a pair */
    uint32_t next;                  /* the address behind the unit */
    int hilo;                       /* mmap() on a dual multiply */
} Jit;

static struct {
    uint8_t *code, *p;
    Block *hash[JIT_BLOCKS];
    uint8_t *data, *d;              /* Blocks, their bytes, the Units that helpers get */
    uint32_t gen;                   /* jit_gen of the blocks */
    int off;                        /* no memory for code, or switched off */
    uint64_t made, flushed;
    uint8_t heat[1 << 16];          /* how often the code at an address was wanted and not there */
} jit;
/* Code is interpreted this often before a block is made of it.  Making one takes as long as interpreting it some hundred
 * times, and a program that starts runs most of its code once or twice: with a block for everything the 9500's DSP needed
 * 500 us for 7 us of its time, and the ARM's messages came faster than it could take them [V ra2_dsp_cold_code]. */
static int jit_cold = 16;
enum { JIT_DATA = 64 << 20 };

/* ---- the status bits a block is made for ---- */

enum {
    JM_M40 = 1, JM_SXMD = 2, JM_SATD = 4, JM_FRCT = 8, JM_C54 = 16, JM_CPL = 32, JM_ARMS = 64, JM_RDM = 128,
    JM_SATA = 256, JM_SMUL = 512, JM_CIRC = 1024 /* and up: ST2 bits 8-0, CDP and AR7-0 */
};

static inline uint32_t jit_mode(const C55x *s)
{
    uint16_t a = R.st1, b = R.st2, c = R.st3;
    return (uint32_t)((a >> 10 & 1) | (a >> 8 & 1) << 1 | (a >> 9 & 1) << 2 | (a >> 6 & 1) << 3 | (a >> 5 & 1) << 4 |
                      (a >> 14 & 1) << 5 | (b >> 15 & 1) << 6 | (b >> 10 & 1) << 7 | (c >> 5 & 1) << 8 | (c >> 1 & 1) << 9 |
                      (b & 0x1FF) << 10 | s->stack_mode << 20);
}

/* the same bits where they are, ST0 to ST3 in one word: quick to compare */
_Static_assert(offsetof(C55xRegs, st3) == offsetof(C55xRegs, st0) + 6, "ST0-ST3 lie together");
static inline uint64_t jit_key(const C55x *s)
{
    uint64_t w;
    memcpy(&w, &R.st0, 8);
    return (w & ((uint64_t)(ST1_M40 | ST1_SXMD | ST1_SATD | ST1_FRCT | ST1_C54CM | ST1_CPL) << 16 |
                 (uint64_t)(ST2_ARMS | ST2_RDM | 0x1FF) << 32 | (uint64_t)(ST3_SATA | ST3_SMUL) << 48)) | (uint64_t)s->stack_mode;
}

/* ---- the assembler ---- */

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum { ADD = 0x01, OR = 0x09, AND = 0x21, SUB = 0x29, XOR = 0x31, CMP = 0x39, TEST = 0x85, MOV = 0x89 };
enum { CC_B = 2, CC_AE = 3, CC_E = 4, CC_NE = 5, CC_BE = 6, CC_A = 7, CC_L = 12, CC_GE = 13, CC_LE = 14, CC_G = 15 };
enum { SHL = 4, SHR = 5, SAR = 7 };

#define OFF(f) ((int32_t)offsetof(C55x, f))
#define OFF_AC(n) (OFF(r.ac) + 8 * (n))
#define OFF_ARH(n) (OFF(r.arh) + (n))

static void e1(Jit *j, int b) { *j->p++ = (uint8_t)b; }
static void e4(Jit *j, uint32_t v) { memcpy(j->p, &v, 4); j->p += 4; }

static void rex(Jit *j, int w, int reg, int idx, int base, int force)
{
    int r = 0x40 | w << 3 | (reg >> 3) << 2 | (idx >> 3) << 1 | base >> 3;
    if (r != 0x40 || force) {
        e1(j, r);
    }
}

/* op reg, [base + disp]; op up to two bytes, 0F first; prefix 66h for 16 bits */
static void op_m(Jit *j, int p66, int w, int op, int reg, int base, int32_t disp)
{
    if (p66) {
        e1(j, 0x66);
    }
    rex(j, w, reg, 0, base, op == 0x88);
    if (op > 0xFF) {
        e1(j, op >> 8);
    }
    e1(j, op);
    e1(j, 0x80 | (reg & 7) << 3 | (base & 7));
    if ((base & 7) == RSP) {
        e1(j, 0x24);
    }
    e4(j, (uint32_t)disp);
}

/* where to load a register from: all loads of AC, T, AR and CDP come through here */
static int32_t from(const Jit *j, int32_t off)
{
    int32_t o = off - OFF(r);
    uint32_t bit = 0;
    if (!j->old || o < 0 || o >= (int32_t)sizeof(C55xRegs)) {
        return off;
    }
    if (o < (int32_t)offsetof(C55xRegs, t)) {
        bit = 1u << (o - (int32_t)offsetof(C55xRegs, ac)) / 8;
    } else if (o < (int32_t)offsetof(C55xRegs, ar)) {
        bit = 16u << (o - (int32_t)offsetof(C55xRegs, t)) / 2;
    } else if (o < (int32_t)offsetof(C55xRegs, arh)) {
        bit = 256u << (o - (int32_t)offsetof(C55xRegs, ar)) / 2;
    } else if (o < (int32_t)offsetof(C55xRegs, arh) + 8) {
        bit = 256u << (o - (int32_t)offsetof(C55xRegs, arh));
    } else if (o == offsetof(C55xRegs, cdp) || o == offsetof(C55xRegs, cdph)) {
        bit = D_CDP;
    }
    return j->old & bit ? off - OFF(r) + OFF(old) : off;
}

static void ld8z(Jit *j, int r, int32_t off) { op_m(j, 0, 0, 0x0FB6, r, RBX, from(j, off)); }
static void ld16z(Jit *j, int r, int32_t off) { op_m(j, 0, 0, 0x0FB7, r, RBX, from(j, off)); }
static void ld16s(Jit *j, int r, int32_t off) { op_m(j, 0, 1, 0x0FBF, r, RBX, from(j, off)); }
static void ld32z(Jit *j, int r, int32_t off) { op_m(j, 0, 0, 0x8B, r, RBX, from(j, off)); }
static void ld32s(Jit *j, int r, int32_t off) { op_m(j, 0, 1, 0x63, r, RBX, from(j, off)); }
static void ld64(Jit *j, int r, int32_t off) { op_m(j, 0, 1, 0x8B, r, RBX, from(j, off)); }
static void st8(Jit *j, int r, int32_t off) { op_m(j, 0, 0, 0x88, r, RBX, off); }
static void st16(Jit *j, int r, int32_t off) { op_m(j, 1, 0, 0x89, r, RBX, off); }
static void st64(Jit *j, int r, int32_t off) { op_m(j, 0, 1, 0x89, r, RBX, off); }
static void slot_st(Jit *j, int r, int k) { op_m(j, 0, 0, 0x89, r, RSP, 4 * k); }
static void slot_ld(Jit *j, int r, int k) { op_m(j, 0, 0, 0x8B, r, RSP, 4 * k); }
static void st32i(Jit *j, uint32_t v, int32_t off) { op_m(j, 0, 0, 0xC7, 0, RBX, off); e4(j, v); }
static void st8i(Jit *j, int v, int32_t off) { op_m(j, 0, 0, 0xC6, 0, RBX, off); e1(j, v); }
static void st16i(Jit *j, uint16_t v, int32_t off) { op_m(j, 1, 0, 0xC7, 0, RBX, off); e1(j, v); e1(j, v >> 8); }

/* op dst, src */
static void rr(Jit *j, int w, int op, int dst, int src)
{
    rex(j, w, src, 0, dst, 0);
    e1(j, op);
    e1(j, 0xC0 | (src & 7) << 3 | (dst & 7));
}

static void ri(Jit *j, int w, int op, int dst, int32_t v)      /* op: ADD, OR, AND, SUB, XOR, CMP */
{
    rex(j, w, 0, 0, dst, 0);
    int ext = op >> 3;
    if (v >= -128 && v <= 127) {
        e1(j, 0x83);
        e1(j, 0xC0 | ext << 3 | (dst & 7));
        e1(j, v);
    } else {
        e1(j, 0x81);
        e1(j, 0xC0 | ext << 3 | (dst & 7));
        e4(j, (uint32_t)v);
    }
}

static void testi(Jit *j, int r, uint32_t v)
{
    rex(j, 0, 0, 0, r, 0);
    e1(j, 0xF7);
    e1(j, 0xC0 | (r & 7));
    e4(j, v);
}

static void movi(Jit *j, int r, uint32_t v) { rex(j, 0, 0, 0, r, 0); e1(j, 0xB8 | (r & 7)); e4(j, v); }

static void movi64(Jit *j, int r, int64_t v)
{
    if (v >= 0 && v <= 0xFFFFFFFFll) {
        movi(j, r, (uint32_t)v);
    } else {
        rex(j, 1, 0, 0, r, 0);
        e1(j, 0xB8 | (r & 7));
        memcpy(j->p, &v, 8);
        j->p += 8;
    }
}

static void shi(Jit *j, int w, int op, int r, int n)
{
    if (n) {
        rex(j, w, 0, 0, r, 0);
        e1(j, 0xC1);
        e1(j, 0xC0 | op << 3 | (r & 7));
        e1(j, n);
    }
}

static void neg(Jit *j, int w, int r) { rex(j, w, 0, 0, r, 0); e1(j, 0xF7); e1(j, 0xD8 | (r & 7)); }
static void not_(Jit *j, int w, int r) { rex(j, w, 0, 0, r, 0); e1(j, 0xF7); e1(j, 0xD0 | (r & 7)); }

/* two-byte opcodes, reg = dst */
static void rr0f(Jit *j, int w, int op, int dst, int src)
{
    rex(j, w, dst, 0, src, (op == 0xB6 || op == 0xBE) && src >= RSP);
    e1(j, 0x0F);
    e1(j, op);
    e1(j, 0xC0 | (dst & 7) << 3 | (src & 7));
}

static void imul(Jit *j, int dst, int src) { rr0f(j, 1, 0xAF, dst, src); }
static void movzx16(Jit *j, int dst, int src) { rr0f(j, 0, 0xB7, dst, src); }
static void movsx16(Jit *j, int dst, int src) { rr0f(j, 1, 0xBF, dst, src); }
static void movsx32(Jit *j, int dst, int src)
{
    rex(j, 1, dst, 0, src, 0);
    e1(j, 0x63);
    e1(j, 0xC0 | (dst & 7) << 3 | (src & 7));
}
static void cmov(Jit *j, int cc, int dst, int src) { rr0f(j, 1, 0x40 | cc, dst, src); }

/* r = the condition, 0 or 1; r: RAX to RDX */
static void setcc(Jit *j, int cc, int r)
{
    e1(j, 0x0F);
    e1(j, 0x90 | cc);
    e1(j, 0xC0 | r);
    rr0f(j, 0, 0xB6, r, r);
}

static uint8_t *jcc(Jit *j, int cc) { e1(j, 0x0F); e1(j, 0x80 | cc); e4(j, 0); return j->p; }
static uint8_t *jmp(Jit *j) { e1(j, 0xE9); e4(j, 0); return j->p; }

static void land_at(uint8_t *from, const uint8_t *to)
{
    int32_t d = (int32_t)(to - from);
    memcpy(from - 4, &d, 4);
}

static void land(Jit *j, uint8_t *from) { land_at(from, j->p); }

static void call(Jit *j, uintptr_t fn)
{
    rex(j, 1, 0, 0, RAX, 0);
    e1(j, 0xB8);
    memcpy(j->p, &fn, 8);
    j->p += 8;
    e1(j, 0xFF);
    e1(j, 0xD0);
}
#define CALL(fn) call(j, (uintptr_t)(fn))

static void out_if(Jit *j, int cc)
{
    if (j->nout < 512) {
        j->out[j->nout++] = jcc(j, cc);
    } else {
        j->failed = 1;
    }
}

static void add_insns(Jit *j, int n)
{
    if (n) {
        op_m(j, 0, 1, 0x81, 0, RBX, OFF(insns));
        e4(j, (uint32_t)n);
    }
}

static void count_now(Jit *j) { add_insns(j, j->pend); j->pend = 0; }

static void slow(Jit *j, uint8_t *jump, int kind)
{
    if (j->nslow < 1024) {
        j->slow[j->nslow++] = (Slow){ jump, j->p, kind, j->pc, j->pend };
    } else {
        j->failed = 1;
    }
}

/* ---- memory: nothing is kept in a caller-saved register across these ---- */

/* eax = the word at edx */
static void read16(Jit *j)
{
    rr(j, 0, MOV, RCX, RDX);
    shi(j, 0, SHR, RCX, 11);
    e1(j, 0x48), e1(j, 0x8B), e1(j, 0x8C), e1(j, 0xCB), e4(j, (uint32_t)OFF(rd_page));    /* mov rcx,[rbx+rcx*8+..] */
    rr(j, 1, TEST, RCX, RCX);
    uint8_t *s = jcc(j, CC_E);
    ri(j, 0, AND, RDX, 0x7FF);
    e1(j, 0x0F), e1(j, 0xB7), e1(j, 0x04), e1(j, 0x51);                                   /* movzx eax,word [rcx+rdx*2] */
    slow(j, s, SLOW_READ);
}

/* eax = dbl() at edx: this word above the one at the address XOR 1 */
static void read32(Jit *j)
{
    rr(j, 0, MOV, RCX, RDX);
    shi(j, 0, SHR, RCX, 11);
    e1(j, 0x48), e1(j, 0x8B), e1(j, 0x8C), e1(j, 0xCB), e4(j, (uint32_t)OFF(rd_page));
    rr(j, 1, TEST, RCX, RCX);
    uint8_t *s = jcc(j, CC_E);
    ri(j, 0, AND, RDX, 0x7FF);
    e1(j, 0x0F), e1(j, 0xB7), e1(j, 0x04), e1(j, 0x51);
    ri(j, 0, XOR, RDX, 1);
    e1(j, 0x0F), e1(j, 0xB7), e1(j, 0x14), e1(j, 0x51);                                   /* movzx edx,word [rcx+rdx*2] */
    shi(j, 0, SHL, RAX, 16);
    rr(j, 0, OR, RAX, RDX);
    slow(j, s, SLOW_READ2);
}

/* a write waits in stack slots 2k, 2k+1 until the unit's end: the address in edx, the value in eax */
static void store16(Jit *j)
{
    if (j->nstore >= 5) {              /* slots 0-9; 11-15 are addresses */
        j->failed = 1;
        return;
    }
    slot_st(j, RDX, 2 * j->nstore);
    slot_st(j, RAX, 2 * j->nstore + 1);
    j->nstore++;
}

static void store32(Jit *j)
{
    rr(j, 0, MOV, RCX, RAX);
    shi(j, 0, SHR, RAX, 16);
    store16(j);
    ri(j, 0, XOR, RDX, 1);
    rr(j, 0, MOV, RAX, RCX);
    store16(j);
}

static void commit_stores(Jit *j)
{
    for (int k = 0; k < j->nstore; k++) {
        slot_ld(j, RDX, 2 * k);
        slot_ld(j, RAX, 2 * k + 1);
        rr(j, 0, MOV, RCX, RDX);
        shi(j, 0, SHR, RCX, 11);
        e1(j, 0x48), e1(j, 0x8B), e1(j, 0x8C), e1(j, 0xCB), e4(j, (uint32_t)OFF(wr_page));
        rr(j, 1, TEST, RCX, RCX);
        uint8_t *s = jcc(j, CC_E);
        ri(j, 0, AND, RDX, 0x7FF);
        e1(j, 0x66), e1(j, 0x89), e1(j, 0x04), e1(j, 0x51);                               /* mov [rcx+rdx*2],ax */
        op_m(j, 0, 1, 0x83, 0, RBX, OFF(effects)), e1(j, 1);
        slow(j, s, SLOW_WRITE);
    }
}

/* ---- registers ---- */

static int32_t off16(int f) { return f < 4 ? OFF_AC(f) : f < 8 ? OFF(r.t) + 2 * (f - 4) : OFF(r.ar) + 2 * (f - 8); }

static void sx40_r(Jit *j, int r) { shi(j, 1, SHL, r, 24); shi(j, 1, SAR, r, 24); }
static void ld_ac(Jit *j, int r, int ac) { ld64(j, r, OFF_AC(ac)); sx40_r(j, r); }

static void ld_ac_test(Jit *j, int r, int ac)
{
    if (j->mode & (JM_M40 | JM_C54)) {
        ld_ac(j, r, ac);
    } else {
        ld32s(j, r, OFF_AC(ac));
    }
}

/* ACx(32-16), signed */
static void ld_hi17(Jit *j, int r, int ac) { ld64(j, r, OFF_AC(ac)); shi(j, 1, SHL, r, 31); shi(j, 1, SAR, r, 47); }

static void ld_ext16(Jit *j, int r, int32_t off) { j->mode & JM_SXMD ? ld16s(j, r, off) : ld16z(j, r, off); }
static void ext16(Jit *j, int r) { j->mode & JM_SXMD ? movsx16(j, r, r) : movzx16(j, r, r); }

static void ld_dsrc(Jit *j, int r, int f) { f < 4 ? ld_ac(j, r, f) : ld_ext16(j, r, off16(f)); }

static void st_ac(Jit *j, int ac, int r) { shi(j, 1, SHL, r, 24); shi(j, 1, SHR, r, 24); st64(j, r, OFF_AC(ac)); }

/* set_reg16: eax, any upper half */
static void st_reg16(Jit *j, int f)
{
    if (f < 4) {
        ext16(j, RAX);
        st_ac(j, f, RAX);
    } else {
        st16(j, RAX, off16(f));
    }
}

static void or16i(Jit *j, uint16_t v, int32_t off) { op_m(j, 1, 0, 0x81, 1, RBX, off); e1(j, v); e1(j, v >> 8); }
static void and16i(Jit *j, uint16_t v, int32_t off) { op_m(j, 1, 0, 0x81, 4, RBX, off); e1(j, v); e1(j, v >> 8); }

/* a flag of ST0 = ecx, 0 or 1 */
static void st_flag(Jit *j, uint16_t bit)
{
    shi(j, 0, SHL, RCX, __builtin_ctz(bit));
    ld16z(j, RSI, OFF(r.st0));
    ri(j, 0, AND, RSI, (int32_t)(uint16_t)~bit);
    rr(j, 0, OR, RSI, RCX);
    st16(j, RSI, OFF(r.st0));
}

/* d_result: rax into ACx */
static void d_res(Jit *j, int ac)
{
    if (j->mode & JM_M40) {
        rr(j, 1, MOV, RCX, RAX);
        sx40_r(j, RCX);
    } else {
        movsx32(j, RCX, RAX);
    }
    rr(j, 1, CMP, RCX, RAX);
    uint8_t *ok = jcc(j, CC_E);
    or16i(j, acov_bit[ac], OFF(r.st0));
    if (j->mode & JM_SATD) {
        shi(j, 1, SAR, RAX, 63);                    /* 0 or -1 */
        movi64(j, RCX, j->mode & JM_M40 ? 0x7FFFFFFFFFll : 0x7FFFFFFFll);
        rr(j, 1, XOR, RAX, RCX);
    }
    land(j, ok);
    st_ac(j, ac, RAX);
}

/* d_addsub_x: ACd = rax +- rcx */
static void d_add(Jit *j, int ac, int sub, int shifted16)
{
    rr(j, 1, MOV, RDX, RAX);
    if (j->mode & JM_M40) {
        rr(j, 1, MOV, RSI, RCX);
        shi(j, 1, SHL, RDX, 24);
        shi(j, 1, SHL, RSI, 24);
        rr(j, 1, sub ? CMP : ADD, RDX, RSI);
    } else {
        rr(j, 0, sub ? CMP : ADD, RDX, RCX);
    }
    if (shifted16) {                                /* only sets it (ADD), only clears it (SUB) */
        uint8_t *stay = jcc(j, CC_AE);
        sub ? and16i(j, (uint16_t)~ST0_CARRY, OFF(r.st0)) : or16i(j, ST0_CARRY, OFF(r.st0));
        land(j, stay);
        rr(j, 1, sub ? SUB : ADD, RAX, RCX);
    } else {
        setcc(j, sub ? CC_AE : CC_B, RDX);
        rr(j, 1, sub ? SUB : ADD, RAX, RCX);
        rr(j, 0, MOV, RCX, RDX);
        st_flag(j, ST0_CARRY);
    }
    d_res(j, ac);
}

/* a_result: eax, a 32-bit sum, into TAx */
static void a_res(Jit *j, int f)
{
    if (j->mode & JM_SATA) {
        movi(j, RCX, 32767);
        rr(j, 0, CMP, RAX, RCX);
        rr0f(j, 0, 0x40 | CC_G, RAX, RCX);
        movi(j, RCX, (uint32_t)-32768);
        rr(j, 0, CMP, RAX, RCX);
        rr0f(j, 0, 0x40 | CC_L, RAX, RCX);
    }
    st_reg16(j, f);
}

/* mac_result(ACd, acc in rcx (have_acc), rax * r8, sub, round) */
static void mac_res(Jit *j, int ac, int have_acc, int sub, int r)
{
    imul(j, RAX, R8);
    if (j->mode & JM_FRCT) {
        rr(j, 1, ADD, RAX, RAX);
        if (j->mode & JM_SMUL) {                    /* 8000h * 8000h: the only product with r8 = -32768 that gives 2^31 */
            movi(j, RDX, 0x80000000u);
            rr(j, 1, CMP, RAX, RDX);
            uint8_t *no = jcc(j, CC_NE);
            ri(j, 1, CMP, R8, -32768);
            uint8_t *no2 = jcc(j, CC_NE);
            or16i(j, acov_bit[ac], OFF(r.st0));
            if (j->mode & JM_SATD) {
                movi(j, RAX, 0x7FFFFFFF);
            }
            land(j, no2);
            land(j, no);
        }
    }
    if (have_acc) {
        if (sub) {
            rr(j, 1, SUB, RCX, RAX);
            rr(j, 1, MOV, RAX, RCX);
        } else {
            rr(j, 1, ADD, RAX, RCX);
        }
    } else if (sub) {
        neg(j, 1, RAX);
    }
    if (r) {
        ri(j, 1, ADD, RAX, 0x8000);
        ri(j, 1, AND, RAX, -65536);
    }
    d_res(j, ac);
}

/* the modes mac_res does not know */
static int mac_ok(const Jit *j, int r)
{
    return !(r && (j->mode & JM_RDM));
}

/* rax shifted by n */
static void sh_n(Jit *j, int n) { n >= 0 ? shi(j, 1, SHL, RAX, n) : shi(j, 1, SAR, RAX, -n); }

/* ---- addresses ---- */

static int circ(const Jit *j, int n) { return (j->mode / JM_CIRC >> n) & 1; }

/* eax = an index of ARn (8: CDP) moved, kept inside the ring: ar_add.  cx, dx, si are lost */
static void wrap(Jit *j, int n)
{
    ld16z(j, RCX, n == 8 ? OFF(r.bkc) : n < 4 ? OFF(r.bk03) : OFF(r.bk47));
    rr(j, 0, CMP, RAX, RCX);
    uint8_t *in = jcc(j, CC_B);                     /* 0 <= index < BK */
    rr(j, 0, TEST, RCX, RCX);
    uint8_t *none = jcc(j, CC_E);
    e1(j, 0x99);                                    /* cdq */
    e1(j, 0xF7), e1(j, 0xF9);                       /* idiv ecx */
    rr(j, 0, MOV, RAX, RDX);
    rr(j, 0, TEST, RAX, RAX);
    uint8_t *pos = jcc(j, CC_GE);
    rr(j, 0, ADD, RAX, RCX);
    land(j, pos);
    land(j, none);
    land(j, in);
}

/* edx = the address of index eax of a circular ARn (8: CDP): ar_addr */
static void ring_addr(Jit *j, int n)
{
    static const int32_t bsa[5] = { OFF(r.bsa01), OFF(r.bsa23), OFF(r.bsa45), OFF(r.bsa67), OFF(r.bsac) };
    ld16z(j, RDX, bsa[n >> 1]);
    rr(j, 0, ADD, RDX, RAX);
    movzx16(j, RDX, RDX);
    ld8z(j, RCX, n == 8 ? OFF(r.cdph) : OFF_ARH(n));
    shi(j, 0, SHL, RCX, 16);
    rr(j, 0, OR, RDX, RCX);
}

static void ld_delta(Jit *j, int reg, int k, int minus)       /* eax += a signed step */
{
    if (reg >= 0) {
        ld16s(j, RCX, off16(reg));
        rr(j, 0, minus ? SUB : ADD, RAX, RCX);
    } else if (k) {
        ri(j, 0, ADD, RAX, k);
    }
}

/* edx = XXh:word */
static void ptr_addr(Jit *j, int r, int32_t hi, int32_t lo) { (void)r; ld8z(j, RDX, hi); shi(j, 0, SHL, RDX, 16); ld16z(j, RAX, lo); }

/* the address of an Smem (step 1) or Lmem (step 2) in edx, the pointer moved; 0: a mode left to the interpreter */
static int ea(Jit *j, const C55xInsn *in, int step)
{
    uint8_t a = B(1);
    if (j->ea_slot >= 0) {
        slot_ld(j, RDX, j->ea_slot);
        return 1;
    }
    if (!(a & 1)) {
        j->mode & JM_CPL ? ptr_addr(j, RDX, OFF(r.sph), OFF(r.sp)) : ptr_addr(j, RDX, OFF(r.dph), OFF(r.dp));
        ri(j, 0, ADD, RAX, a >> 1);
        movzx16(j, RAX, RAX);
        rr(j, 0, OR, RDX, RAX);
        return 1;
    }
    int mode = (a >> 1) & 15, n = a >> 5, k = 0, move = 0, pre = 0, reg = -1, minus = 0;
    const uint8_t *ext = EXT;
    int t0 = j->mode & JM_C54 ? 8 : 4;
    if (mode == 8) {
        switch (n) {
        case 0:
            ld8z(j, RDX, OFF(r.dph));
            shi(j, 0, SHL, RDX, 16);
            ri(j, 0, OR, RDX, ext[0] << 8 | ext[1]);
            return 1;
        case 1: movi(j, RDX, (uint32_t)(ext[0] << 16 | ext[1] << 8 | ext[2]) & 0x7FFFFF); return 1;
        case 3: case 4: case 5:
            if (circ(j, 8)) {
                ld16z(j, RAX, OFF(r.cdp));
                ring_addr(j, 8);
                if (n != 3) {
                    rr(j, 0, MOV, RDI, RDX);
                    ri(j, 0, ADD, RAX, n == 4 ? step : -step);
                    wrap(j, 8);
                    st16(j, RAX, OFF(r.cdp));
                    rr(j, 0, MOV, RDX, RDI);
                }
                return 1;
            }
            ptr_addr(j, RDX, OFF(r.cdph), OFF(r.cdp));
            rr(j, 0, OR, RDX, RAX);
            if (n != 3) {
                ri(j, 0, ADD, RAX, n == 4 ? step : -step);
                st16(j, RAX, OFF(r.cdp));
            }
            return 1;
        default: return 0;
        }
    }
    if (mode >= 9 && (j->mode & JM_ARMS) && !in->xy) {
        k = mode - 8;
    } else {
        switch (mode) {
        case 0: break;
        case 1: k = step, move = 1; break;
        case 2: k = -step, move = 1; break;
        case 3: case 4: reg = t0, move = 1, minus = mode == 4; break;
        case 5: reg = t0; break;
        case 6: k = (int16_t)(ext[0] << 8 | ext[1]); break;
        case 7: k = (int16_t)(ext[0] << 8 | ext[1]), move = pre = 1; break;
        case 9: case 10: reg = 5, move = 1, minus = mode == 10; break;
        case 11: reg = 5; break;
        case 12: k = step, move = pre = 1; break;
        case 13: k = -step, move = pre = 1; break;
        default: return 0;
        }
    }
    if (circ(j, n)) {
        ld16z(j, RAX, off16(8 + n));
        if (!move || pre) {
            if (k || reg >= 0) {
                ld_delta(j, reg, k, minus);
                wrap(j, n);
                movzx16(j, RAX, RAX);
            } else {                                /* ar_addr alone: no wrap */
            }
            if (move) {
                st16(j, RAX, off16(8 + n));
            }
            ring_addr(j, n);
        } else {
            ring_addr(j, n);
            rr(j, 0, MOV, RDI, RDX);
            ld_delta(j, reg, k, minus);
            wrap(j, n);
            st16(j, RAX, off16(8 + n));
            rr(j, 0, MOV, RDX, RDI);
        }
        return 1;
    }
    ptr_addr(j, RDX, OFF_ARH(n), off16(8 + n));
    if (move && !pre) {
        rr(j, 0, OR, RDX, RAX);
    }
    if (reg >= 0) {
        ld16z(j, RCX, off16(reg));
        rr(j, 0, minus ? SUB : ADD, RAX, RCX);
    } else if (k) {
        ri(j, 0, ADD, RAX, k);
    }
    if (move) {
        st16(j, RAX, off16(8 + n));
    }
    if (!move || pre) {
        if (k || reg >= 0) {
            movzx16(j, RAX, RAX);
        }
        rr(j, 0, OR, RDX, RAX);
    }
    return 1;
}

/* Xmem or Ymem, XXXMMM, into slot k */
static int xy1(Jit *j, int x, int step, int k, int keep)
{
    int n = x >> 3, m = x & 7, t0 = j->mode & JM_C54 ? 8 : 4;
    if (circ(j, n)) {
        int reg = m < 3 ? -1 : m == 4 || m == 6 ? 5 : t0, d = m == 1 ? step : m == 2 ? -step : 0;
        ld16z(j, RAX, off16(8 + n));
        if (m == 7) {
            ld_delta(j, reg, 0, 0);
            wrap(j, n);
            movzx16(j, RAX, RAX);
        }
        ring_addr(j, n);
        slot_st(j, RDX, k);
        if (m && m != 7 && !keep) {
            ld_delta(j, reg, d, m == 5 || m == 6);
            wrap(j, n);
            st16(j, RAX, off16(8 + n));
        }
        return 1;
    }
    ptr_addr(j, RDX, OFF_ARH(n), off16(8 + n));
    if (m != 7) {
        rr(j, 0, OR, RDX, RAX);
    }
    if (m == 1 || m == 2) {
        ri(j, 0, ADD, RAX, m == 1 ? step : -step);
    } else if (m) {
        ld16z(j, RCX, off16(m == 4 || m == 6 ? 5 : t0));
        rr(j, 0, m == 5 || m == 6 ? SUB : ADD, RAX, RCX);
    }
    if (m == 7) {
        movzx16(j, RAX, RAX);
        rr(j, 0, OR, RDX, RAX);
    } else if (m && !keep) {
        st16(j, RAX, off16(8 + n));
    }
    slot_st(j, RDX, k);
    return 1;
}

/* xy_pair: X in slot 12, Y in slot 13 */
static int xy2(Jit *j, const C55xInsn *in, int step)
{
    int x = B(1) >> 2, y = (B(1) & 3) << 4 | B(2) >> 4, ym = y & 7, xm = x & 7;
    if (x >> 3 == y >> 3 && ym != 0 && ym != 7 && xm != 0 && xm != 7) {
        return xy1(j, x, step, 12, 1) && xy1(j, y, step, 13, 0);
    }
    if (ym == 0 || ym == 7) {
        return xy1(j, y, step, 13, 0) && xy1(j, x, step, 12, 0);
    }
    return xy1(j, x, step, 12, 0) && xy1(j, y, step, 13, 0);
}

static int cmem(Jit *j, int mm, int k, int step)
{
    if (circ(j, 8)) {
        ld16z(j, RAX, OFF(r.cdp));
        ring_addr(j, 8);
        slot_st(j, RDX, k);
        if (mm) {
            ld_delta(j, mm == 3 ? 4 : -1, mm == 1 ? step : -step, 0);
            wrap(j, 8);
            st16(j, RAX, OFF(r.cdp));
        }
        return 1;
    }
    ptr_addr(j, RDX, OFF(r.cdph), OFF(r.cdp));
    rr(j, 0, OR, RDX, RAX);
    if (mm == 3) {
        ld16z(j, RCX, off16(4));
        rr(j, 0, ADD, RAX, RCX);
    } else if (mm) {
        ri(j, 0, ADD, RAX, mm == 1 ? step : -step);
    }
    if (mm) {
        st16(j, RAX, OFF(r.cdp));
    }
    slot_st(j, RDX, k);
    return 1;
}

static void read_slot(Jit *j, int k) { slot_ld(j, RDX, k); read16(j); }

/* ---- XAxx registers ---- */

static int xa_off(int x, int32_t *hi, int32_t *lo)
{
    if (x < 4) {
        return 0;
    }
    *hi = x < 6 ? OFF(r.sph) : x == 6 ? OFF(r.dph) : x == 7 ? OFF(r.cdph) : OFF_ARH(x - 8);
    *lo = x == 4 ? OFF(r.sp) : x == 5 ? OFF(r.ssp) : x == 6 ? OFF(r.dp) : x == 7 ? OFF(r.cdp) : off16(x);
    return 1;
}

static void get_xa_r(Jit *j, int x)                 /* eax */
{
    int32_t hi, lo;
    if (xa_off(x, &hi, &lo)) {
        ld8z(j, RCX, hi);
        ld16z(j, RAX, lo);
        shi(j, 0, SHL, RCX, 16);
        rr(j, 0, OR, RAX, RCX);
    } else {
        ld32z(j, RAX, OFF_AC(x));
        ri(j, 0, AND, RAX, 0x7FFFFF);
    }
}

static void set_xa_r(Jit *j, int x)
{
    int32_t hi, lo;
    if (xa_off(x, &hi, &lo)) {
        st16(j, RAX, lo);
        shi(j, 0, SHR, RAX, 16);
        ri(j, 0, AND, RAX, 0x7F);
        st8(j, RAX, hi);
    } else {
        ri(j, 0, AND, RAX, 0x7FFFFF);
        st64(j, RAX, OFF_AC(x));
    }
}

/* ---- conditions: jumps to the returned place when it is false; NULL: left to the interpreter ---- */

static uint8_t *cond_false(Jit *j, int c)
{
    static const uint8_t inv[6] = { CC_NE, CC_E, CC_GE, CC_G, CC_LE, CC_L };
    int top = (c >> 4) & 7, lo = c & 15, neg_ = top == 7;
    if (top < 6) {
        lo < 4 ? ld_ac_test(j, RAX, lo) : ld16s(j, RAX, off16(lo));
        rr(j, 1, TEST, RAX, RAX);
        return jcc(j, inv[top]);
    }
    if (lo >= 4 && lo <= 6) {
        ld16z(j, RAX, OFF(r.st0));
        testi(j, RAX, lo == 4 ? ST0_TC1 : lo == 5 ? ST0_TC2 : ST0_CARRY);
        return jcc(j, neg_ ? CC_NE : CC_E);
    }
    if (lo >= 8 && lo <= 11) {
        static const uint16_t is[4] = { ST0_TC1 | ST0_TC2, ST0_TC1, ST0_TC2, 0 };
        ld16z(j, RAX, OFF(r.st0));
        ri(j, 0, AND, RAX, ST0_TC1 | ST0_TC2);
        ri(j, 0, CMP, RAX, is[neg_ ? 11 - lo : lo - 8]);        /* !(a && b) in the table's order [see cond()] */
        return jcc(j, neg_ ? CC_E : CC_NE);
    }
    return NULL;
}

/* ---- one instruction ---- */

/* the logic operations: 0 AND, 1 OR, 2 XOR */
static const int logic_op[3] = { AND, OR, XOR };

/* f2 = f1 op the constant k (up to 40 bits, not negative) */
static void logic_k(Jit *j, int f2, int f1, uint64_t k, int kind)
{
    if (f2 < 4) {
        f1 < 4 ? ld64(j, RAX, OFF_AC(f1)) : ld16z(j, RAX, off16(f1));
        movi64(j, RCX, (int64_t)k);
        rr(j, 1, logic_op[kind], RAX, RCX);
        st_ac(j, f2, RAX);
    } else {
        ld16z(j, RAX, off16(f1));
        ri(j, 0, logic_op[kind], RAX, (int32_t)k);
        st16(j, RAX, off16(f2));
    }
}

/* sfts: ACd = ACs << n */
static void sfts_n(Jit *j, int dd, int ss, int n)
{
    if (j->mode & (JM_M40 | JM_C54)) {
        ld_ac(j, RAX, ss);
    } else {
        j->mode & JM_SXMD ? ld32s(j, RAX, OFF_AC(ss)) : ld32z(j, RAX, OFF_AC(ss));
    }
    if (n >= 0) {
        shi(j, 1, SHL, RAX, n);
        if (dd >= 0) {
            d_res(j, dd);
        }
        return;
    }
    if (!(j->mode & JM_SXMD)) {
        if (j->mode & JM_M40) {
            shi(j, 1, SHL, RAX, 24);
            shi(j, 1, SHR, RAX, 24);
        } else {
            rr(j, 0, MOV, RAX, RAX);
        }
        shi(j, 1, SHR, RAX, -n);
    } else {
        shi(j, 1, SAR, RAX, -n);
    }
    if (dd >= 0) {
        st_ac(j, dd, RAX);
    }
}

/* the logical shift with its CARRY: f = f << n for an accumulator */
static void sftl_n(Jit *j, int dd, int ss, int n, int carry)
{
    int w = j->mode & JM_M40 ? 40 : 32;
    ld64(j, RAX, OFF_AC(ss));
    if (carry) {
        if (n) {
            rr(j, 1, MOV, RCX, RAX);
            shi(j, 1, SHR, RCX, n > 0 ? w - n : -n - 1);
            ri(j, 0, AND, RCX, 1);
        } else {
            movi(j, RCX, 0);
        }
        st_flag(j, ST0_CARRY);
    }
    if (n >= 0) {
        shi(j, 1, SHL, RAX, 64 - w + n);
        shi(j, 1, SHR, RAX, 64 - w);
    } else {
        shi(j, 1, SHL, RAX, 64 - w);
        w + n > 0 ? shi(j, 1, SHR, RAX, 64 - w - n) : movi(j, RAX, 0);
    }
    if (dd >= 0) {
        st64(j, RAX, OFF_AC(dd));
    }
}

/* TCx = al compared: the flag from cc */
static void tc_from(Jit *j, int cc, int two) { setcc(j, cc, RCX); st_flag(j, two ? ST0_TC2 : ST0_TC1); }

static int push_on(Jit *j, int32_t sp)              /* eax onto the data or the system stack */
{
    rr(j, 0, MOV, RDI, RAX);
    ld16z(j, RDX, sp);
    ri(j, 0, SUB, RDX, 1);
    st16(j, RDX, sp);
    movzx16(j, RDX, RDX);
    ld8z(j, RAX, OFF(r.sph));
    shi(j, 0, SHL, RAX, 16);
    rr(j, 0, OR, RDX, RAX);
    rr(j, 0, MOV, RAX, RDI);
    store16(j);
    return 1;
}

static int pushes(Jit *j) { return j->s->stack_mode == 2 ? 0 : push_on(j, OFF(r.sp)); }

static void pop_off(Jit *j, int32_t sp)             /* eax = the word popped */
{
    ptr_addr(j, RDX, OFF(r.sph), sp);
    rr(j, 0, OR, RDX, RAX);
    ri(j, 0, ADD, RAX, 1);
    st16(j, RAX, sp);
    read16(j);
}

static int pops(Jit *j)
{
    if (j->s->stack_mode == 2) {
        return 0;
    }
    pop_off(j, OFF(r.sp));
    return 1;
}

/* pieces of the interpreter that the code calls: the result comes back in rax */
static uint64_t jit_sfts(C55x *s, int dd, int ss, int64_t t) { return sfts(s, dd, ac_val(s, ss), clamp_shift((int)t)); }
static uint64_t jit_sftl(C55x *s, int dd, int ss, int64_t t) { (void)dd; return sftl_c(s, R.ac[ss], clamp_shift((int)t)); }

static uint32_t jit_bfxtr(uint32_t a, uint32_t k)   /* the bits of a where k has ones, close together */
{
    uint32_t r = 0;
    for (int n = 0; k; k &= k - 1, n++) {
        r |= (a >> __builtin_ctz(k) & 1) << n;
    }
    return r;
}

static uint32_t jit_bfxpa(uint32_t a, uint32_t k)   /* the other way */
{
    uint32_t r = 0;
    for (; k; k &= k - 1, a >>= 1) {
        r |= (a & 1) << __builtin_ctz(k);
    }
    return r;
}

static void jit_dual16(C55x *s, uint32_t l, uint32_t how) { dual16_lmem(s, how & 3, how >> 2 & 3, how >> 4, l); }

static void pop_to(Jit *j, int f)                   /* pop_reg16 */
{
    st16(j, RAX, off16(f));                         /* bits 15-0 of an accumulator only */
}

/* The host code of one instruction, its writes left in the slots (commit_stores).  0: not known here, whatever was put
 * out is thrown away. */
static int native(Jit *j, const C55xInsn *in)
{
    int f1, f2, dd = B(1) >> 6, ss = (B(1) >> 4) & 3, sd = B(2) >> 6, md = (B(2) >> 4) & 3, hs = B(3) >> 6, hd = (B(3) >> 4) & 3;
    int id = in->id, sxmd = j->mode & JM_SXMD;
#define EA(st) if (!ea(j, in, st)) { return 0; }
#define LOAD() EA(1) read16(j)
#define LOAD2() EA(2) read32(j)
    switch (id) {
    case OP_NOP: return 1;
    case OP_MOV_RR:
        f1 = B(1) >> 4, f2 = B(1) & 15;
        if (f2 < 4) {
            ld_dsrc(j, RAX, f1);
            d_res(j, f2);
        } else {
            ld16z(j, RAX, off16(f1));
            st16(j, RAX, off16(f2));
        }
        return 1;
    case OP_MOV_K4: movi(j, RAX, B(1) >> 4); st_reg16(j, B(1) & 15); return 1;
    case OP_MOV_NK4: movi(j, RAX, (uint32_t)-(B(1) >> 4)); st_reg16(j, B(1) & 15); return 1;
    case OP_MOV_K16_DST: case OP_AMOV_D16: movi(j, RAX, K16AT(1)); st_reg16(j, B(3) >> 4); return 1;
    case OP_ADD_RR: case OP_SUB_RR: case OP_ADD_K4: case OP_SUB_K4: {
        int sub = id == OP_SUB_RR || id == OP_SUB_K4, k4 = id == OP_ADD_K4 || id == OP_SUB_K4;
        f1 = B(1) >> 4, f2 = B(1) & 15;
        if (f2 < 4) {
            k4 ? movi(j, RCX, (uint32_t)f1) : ld_dsrc(j, RCX, f1);
            ld_ac(j, RAX, f2);
            d_add(j, f2, sub, 0);
        } else {
            ld16s(j, RAX, off16(f2));
            k4 ? movi(j, RCX, (uint32_t)f1) : ld16s(j, RCX, off16(f1));
            rr(j, 0, sub ? SUB : ADD, RAX, RCX);
            a_res(j, f2);
        }
        return 1;
    }
    case OP_ADD_K16: case OP_SUB_K16: {
        int sub = id == OP_SUB_K16;
        f2 = B(3) >> 4, f1 = B(3) & 15;
        if (f2 < 4) {
            ld_dsrc(j, RAX, f1);
            movi64(j, RCX, sxmd ? (int64_t)(int16_t)K16AT(1) : (int64_t)K16AT(1));
            d_add(j, f2, sub, 0);
        } else {
            ld16s(j, RAX, off16(f1));
            ri(j, 0, sub ? SUB : ADD, RAX, (int16_t)K16AT(1));
            a_res(j, f2);
        }
        return 1;
    }
    case OP_AND_RR: case OP_OR_RR: case OP_XOR_RR:
        f1 = B(1) >> 4, f2 = B(1) & 15;
        if (f2 < 4) {
            ld64(j, RAX, OFF_AC(f2));
            f1 < 4 ? ld64(j, RCX, OFF_AC(f1)) : ld16z(j, RCX, off16(f1));
            rr(j, 1, logic_op[id - OP_AND_RR], RAX, RCX);
            st64(j, RAX, OFF_AC(f2));
        } else {
            ld16z(j, RAX, off16(f2));
            ld16z(j, RCX, off16(f1));
            rr(j, 0, logic_op[id - OP_AND_RR], RAX, RCX);
            st16(j, RAX, off16(f2));
        }
        return 1;
    case OP_AND_K8: case OP_OR_K8: case OP_XOR_K8: logic_k(j, B(2) >> 4, B(2) & 15, B(1), id - OP_AND_K8); return 1;
    case OP_AND_K16: case OP_OR_K16: case OP_XOR_K16:
        logic_k(j, B(3) >> 4, B(3) & 15, K16AT(1), id - OP_AND_K16);
        return 1;
    case OP_MAX: case OP_MIN: {
        f1 = B(1) >> 4, f2 = B(1) & 15;
        int cc = id == OP_MAX ? CC_G : CC_L;
        if (f2 < 4) {
            ld_ac_test(j, RAX, f2);
            f1 < 4 ? ld_ac_test(j, RCX, f1) : ld_ext16(j, RCX, off16(f1));
            if (f1 < 4) {
                ld64(j, RDI, OFF_AC(f1));
            } else {
                rr(j, 1, MOV, RDI, RCX);
                shi(j, 1, SHL, RDI, 24);
                shi(j, 1, SHR, RDI, 24);
            }
            ld64(j, RDX, OFF_AC(f2));
            rr(j, 1, CMP, RCX, RAX);
            cmov(j, cc, RDX, RDI);
            st64(j, RDX, OFF_AC(f2));               /* a mov: the flags stay */
            setcc(j, cc ^ 1, RCX);                  /* CARRY = kept */
            st_flag(j, ST0_CARRY);
        } else {
            ld16s(j, RAX, off16(f2));
            ld16s(j, RCX, off16(f1));
            rr(j, 1, CMP, RCX, RAX);
            cmov(j, cc, RAX, RCX);
            st16(j, RAX, off16(f2));
        }
        return 1;
    }
    case OP_ABS: case OP_NEG: case OP_NOT:
        f1 = B(1) >> 4, f2 = B(1) & 15;
        if (f2 < 4) {
            if (id == OP_NOT) {
                f1 < 4 ? ld64(j, RAX, OFF_AC(f1)) : ld16z(j, RAX, off16(f1));
                not_(j, 1, RAX);
                st_ac(j, f2, RAX);
                return 1;
            }
            ld_dsrc(j, RAX, f1);
            if (id == OP_NEG) {
                neg(j, 1, RAX);
            } else {
                if (f1 < 4 && !(j->mode & JM_M40)) {
                    ld32s(j, RCX, OFF_AC(f1));
                    rr(j, 1, TEST, RCX, RCX);
                } else {
                    rr(j, 1, TEST, RAX, RAX);
                }
                uint8_t *pos = jcc(j, CC_GE);
                neg(j, 1, RAX);
                land(j, pos);
            }
            d_res(j, f2);
            rr(j, 1, TEST, RAX, RAX);               /* what d_res stored */
            setcc(j, CC_E, RCX);
            st_flag(j, ST0_CARRY);
        } else {
            ld16s(j, RAX, off16(f1));
            if (id == OP_NOT) {
                not_(j, 0, RAX);
                st16(j, RAX, off16(f2));
                return 1;
            }
            if (id == OP_NEG) {
                neg(j, 0, RAX);
            } else {
                rr(j, 0, TEST, RAX, RAX);
                uint8_t *pos = jcc(j, CC_GE);
                neg(j, 0, RAX);
                land(j, pos);
            }
            a_res(j, f2);
        }
        return 1;
    case OP_AMOV_RR: ld16z(j, RAX, off16(B(1) >> 4)); st_reg16(j, B(2) >> 4); return 1;
    case OP_AMOV_P8: movi(j, RAX, B(1)); st_reg16(j, B(2) >> 4); return 1;
    case OP_AADD_RR: case OP_ASUB_RR: case OP_AADD_P8: case OP_ASUB_P8: {
        int sub = id == OP_ASUB_RR || id == OP_ASUB_P8;
        f2 = B(2) >> 4;
        if (f2 >= 8 && circ(j, f2 - 8)) {
            int p8 = id == OP_AADD_P8 || id == OP_ASUB_P8;
            ld16z(j, RAX, off16(f2));
            ld_delta(j, p8 ? -1 : B(1) >> 4, sub ? -B(1) : B(1), sub);
            wrap(j, f2 - 8);
            st16(j, RAX, off16(f2));
            return 1;
        }
        ld16z(j, RAX, off16(f2));
        id == OP_AADD_P8 || id == OP_ASUB_P8 ? movi(j, RCX, B(1)) : ld16z(j, RCX, off16(B(1) >> 4));
        rr(j, 0, sub ? SUB : ADD, RAX, RCX);
        st_reg16(j, f2);
        return 1;
    }
    case OP_AMOV_XAC:
        f1 = B(1) >> 4, f2 = B(2) >> 4;
        if (f1 < 7 || f2 < 7) {
            return 0;
        }
        get_xa_r(j, f1);
        set_xa_r(j, f2);
        return 1;
    case OP_AADD_K8_SP:
        if (j->s->stack_mode == 2) {
            return 0;
        }
        ld16z(j, RAX, OFF(r.sp));
        ri(j, 0, ADD, RAX, (int8_t)B(1));
        st16(j, RAX, OFF(r.sp));
        return 1;
    case OP_MOV_HI_TA: ld16z(j, RAX, OFF_AC(ss) + 2); st_reg16(j, B(1) & 15); return 1;
    case OP_MOV_TA_HI: ld_ext16(j, RAX, off16(B(1) >> 4)); shi(j, 1, SHL, RAX, 16); st_ac(j, B(1) & 3, RAX); return 1;
    case OP_MOV_XSRC: get_xa_r(j, B(1) >> 4); set_xa_r(j, B(1) & 15); return 1;
    case OP_SWAP: {
        int k = B(1) & 0x3f, a, b, two = 0;
        switch (k) {
        case 0x00: case 0x01:
            ld64(j, RAX, OFF_AC(k));
            ld64(j, RCX, OFF_AC(k + 2));
            st64(j, RAX, OFF_AC(k + 2));
            st64(j, RCX, OFF_AC(k));
            return 1;
        case 0x04: case 0x05: a = k, b = k + 2; break;
        case 0x08: case 0x09: a = k, b = k + 2; break;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: a = k, b = 4 + (k & 3); break;
        case 0x38: a = 8, b = 9; break;
        case 0x14: a = 4, b = 6, two = 1; break;
        case 0x18: a = 8, b = 10, two = 1; break;
        case 0x1C: a = 12, b = 4, two = 1; break;
        case 0x1E: a = 14, b = 6, two = 1; break;
        default: return 0;
        }
        for (int i = 0; i <= two; i++) {
            ld16z(j, RAX, off16(a + i));
            ld16z(j, RCX, off16(b + i));
            st16(j, RAX, off16(b + i));
            st16(j, RCX, off16(a + i));
        }
        return 1;
    }
    case OP_BITST: {
        int k = B(1) >> 4;
        if (((B(1) >> 1) & 3) || k < 9) {
            return 0;
        }
        B(1) & 1 ? or16i(j, (uint16_t)(1u << k), OFF(r.st0)) : and16i(j, (uint16_t)~(1u << k), OFF(r.st0));
        return 1;
    }

    /* the stack */
    case OP_PSH1: ld16z(j, RAX, off16(B(1) >> 4)); return pushes(j);
    case OP_PSH2:
        ld16z(j, RAX, off16(B(1) & 15));
        if (!pushes(j)) {
            return 0;
        }
        ld16z(j, RAX, off16(B(1) >> 4));
        return pushes(j);
    case OP_POP1: if (!pops(j)) { return 0; } pop_to(j, B(1) >> 4); return 1;
    case OP_POP2:
        if (!pops(j)) {
            return 0;
        }
        pop_to(j, B(1) >> 4);
        pops(j);
        pop_to(j, B(1) & 15);
        return 1;

    case OP_PSHDBL_AC:
        ld16z(j, RAX, OFF_AC(ss));
        if (!pushes(j)) {
            return 0;
        }
        ld16z(j, RAX, OFF_AC(ss) + 2);
        return pushes(j);
    case OP_POPDBL_AC:
        if (!pops(j)) {
            return 0;
        }
        st16(j, RAX, OFF_AC(ss) + 2);
        pops(j);
        st16(j, RAX, OFF_AC(ss));
        return 1;
    case OP_PSHBOTH: case OP_POPBOTH: {
        int x = (B(1) >> 4) & 15;
        int32_t hi, lo;
        if (x < 4) {
            lo = OFF_AC(x), hi = lo + 2;
        } else if (x == 4 || x == 5 || !xa_off(x, &hi, &lo)) {
            return 0;
        }
        if (id == OP_PSHBOTH) {
            ld16z(j, RAX, lo);
            if (!pushes(j)) {
                return 0;
            }
            x < 4 ? ld16z(j, RAX, hi) : ld8z(j, RAX, hi);
            return push_on(j, OFF(r.ssp));
        }
        if (!pops(j)) {
            return 0;
        }
        rr(j, 0, MOV, R12, RAX);
        pop_off(j, OFF(r.ssp));
        if (x < 4) {
            st16(j, RAX, hi);
        } else {
            ri(j, 0, AND, RAX, 0x7F);
            st8(j, RAX, hi);
        }
        st16(j, R12, lo);
        return 1;
    }
    case OP_PSH_SMEM: LOAD(); return pushes(j);
    case OP_PSH_LMEM:
        LOAD2();
        rr(j, 0, MOV, R12, RAX);
        if (!pushes(j)) {                           /* the slot gets 32 bits: only 16 count */
            return 0;
        }
        rr(j, 0, MOV, RAX, R12);
        shi(j, 0, SHR, RAX, 16);
        return pushes(j);
    case OP_MOV_K12: {
        static const int32_t to[16] = { [4] = OFF(r.bk03), [5] = OFF(r.bk47), [6] = OFF(r.bkc), [8] = OFF(r.csr),
                                        [9] = OFF(r.brc0), [10] = OFF(r.brc1) };
        int w = B(2) & 15;
        uint16_t k = (uint16_t)((B(1) << 4) | (B(2) >> 4));
        if (!to[w]) {
            return 0;
        }
        st16i(j, k, to[w]);
        if (w == 10) {
            st16i(j, k, OFF(r.brs1));
        }
        return 1;
    }
    case OP_MOV_SPEC_TA: {
        static const int32_t of[8] = { OFF(r.sp), OFF(r.ssp), OFF(r.cdp), 0, OFF(r.brc0), OFF(r.brc1) };
        int w = (B(1) >> 4) & 7;
        if (!of[w]) {
            return 0;
        }
        ld16z(j, RAX, of[w]);
        st_reg16(j, B(1) & 15);
        return 1;
    }
    case OP_RPTB: case OP_RPTBLOCAL:                /* its end is marked already: marks_of */
        rr(j, 1, MOV, RDI, RBX);
        movi(j, RSI, j->next);
        movi(j, RDX, j->next + (id == OP_RPTB ? K16AT(1) : B(1) & 0x7f));
        CALL(start_rptb);
        return 1;
    case OP_MOV_TA_SPEC: {
        int w = B(1) & 15;
        if (w != 8 && w != 9 && w != 10 && w != 12 && w != 13 && w != 14) {
            return 0;
        }
        ld16z(j, RAX, off16(B(1) >> 4));
        st16(j, RAX, w == 8 ? OFF(r.sp) : w == 9 ? OFF(r.ssp) : w == 10 ? OFF(r.cdp) : w == 12 ? OFF(r.csr) :
                     w == 13 ? OFF(r.brc1) : OFF(r.brc0));
        if (w == 13) {
            st16(j, RAX, OFF(r.brs1));
        }
        return 1;
    }

    /* shifts and constants */
    case OP_SFTS_T: case OP_SFTL_T: case OP_ADD_SHT: case OP_SUB_SHT: {
        int add = id == OP_ADD_SHT || id == OP_SUB_SHT;
        rr(j, 1, MOV, RDI, RBX);
        movi(j, RSI, (uint32_t)(add ? -1 : dd));
        movi(j, RDX, (uint32_t)ss);
        ld16s(j, RCX, off16(4 + ((B(1) >> 2) & 3)));
        CALL(id == OP_SFTL_T ? (uintptr_t)jit_sftl : (uintptr_t)jit_sfts);
        if (add) {
            rr(j, 1, MOV, RCX, RAX);
            sx40_r(j, RCX);
            ld_ac(j, RAX, dd);
            d_add(j, dd, id == OP_SUB_SHT, 0);
        } else {
            st64(j, RAX, OFF_AC(dd));
        }
        return 1;
    }
    case OP_BFX:
        ld16z(j, RDI, OFF_AC(B(3) & 3));
        movi(j, RSI, K16AT(1));
        CALL((B(3) >> 2) & 1 ? (uintptr_t)jit_bfxpa : (uintptr_t)jit_bfxtr);
        f2 = B(3) >> 4;
        movzx16(j, RAX, RAX);
        f2 < 4 ? st64(j, RAX, OFF_AC(f2)) : st16(j, RAX, off16(f2));
        return 1;
    case OP_ACMUL: {
        int op = (B(1) >> 1) & 7, r = B(1) & 1;
        if (!mac_ok(j, r)) {
            return 0;
        }
        ld_hi17(j, RAX, ss);
        if (op == 0) {                              /* |x| */
            rr(j, 1, TEST, RAX, RAX);
            uint8_t *pos = jcc(j, CC_GE);
            neg(j, 1, RAX);
            land(j, pos);
            movi(j, R8, 1);
        } else {
            rr(j, 1, MOV, R8, RAX);
        }
        if (op != 4) {
            ld_ac(j, RCX, dd);
        }
        mac_res(j, dd, op != 4, op == 2, r);
        return 1;
    }
    case OP_ACC_SHIFTW: {
        int sub = B(1) & 15, n = shiftw(B(2));
        switch (sub) {
        case 0: case 1: case 2:
            sftl_n(j, -1, ss, n, 0);
            ld64(j, RCX, OFF_AC(dd));
            rr(j, 1, logic_op[sub], RAX, RCX);
            st64(j, RAX, OFF_AC(dd));
            return 1;
        case 5: sfts_n(j, dd, ss, n); return 1;
        case 7: sftl_n(j, dd, ss, n, 1); return 1;
        case 3: case 4:                             /* the shifted one saturates too, but reports nothing */
            /* without SXMD 32 bits are unsigned: 80000000h and more are too large also when shifted by 0 */
            if ((j->mode & JM_SATD) && (n > 0 || (j->mode & JM_C54) || (n == 0 && !(j->mode & JM_SXMD)))) {
                return 0;
            }
            sfts_n(j, -1, ss, n);
            sx40_r(j, RAX);
            rr(j, 1, MOV, RCX, RAX);
            ld_ac(j, RAX, dd);
            d_add(j, dd, sub == 4, 0);
            return 1;
        default: return 0;
        }
    }
    case OP_SFTS_1:
        f2 = B(1) & 15;
        if (f2 < 4) {
            sfts_n(j, f2, f2, (B(1) >> 4) & 1 ? 1 : -1);
        } else {
            ld16s(j, RAX, off16(f2));
            if ((B(1) >> 4) & 1) {
                rr(j, 0, ADD, RAX, RAX);
                a_res(j, f2);
            } else {
                shi(j, 0, SAR, RAX, 1);
                st16(j, RAX, off16(f2));
            }
        }
        return 1;
    case OP_SFTL_1: {
        int right = B(1) & 1;
        f2 = B(1) >> 4;
        if (f2 < 4) {
            sftl_n(j, f2, f2, right ? -1 : 1, 1);
        } else {
            ld16z(j, RAX, off16(f2));
            rr(j, 0, MOV, RCX, RAX);
            right ? ri(j, 0, AND, RCX, 1) : shi(j, 0, SHR, RCX, 15);
            right ? shi(j, 0, SHR, RAX, 1) : rr(j, 0, ADD, RAX, RAX);
            st16(j, RAX, off16(f2));
            st_flag(j, ST0_CARRY);
        }
        return 1;
    }
    case OP_K16SHFT: {
        int sh = B(3) & 15, op = B(0) & 7;
        if (op <= 1 || op == 5) {
            movi64(j, RCX, (int64_t)(int16_t)K16AT(1) * ((int64_t)1 << sh));
            if (op == 5) {
                st_ac(j, hd, RCX);
            } else {
                ld_ac(j, RAX, hs);
                d_add(j, hd, op == 1, 0);
            }
        } else {
            logic_k(j, hd, hs, (uint64_t)K16AT(1) << sh, op - 2);
        }
        return 1;
    }
    case OP_K16_16: {
        int op = (B(3) >> 1) & 7;
        if (op == 0 || op == 1 || op == 5) {
            movi64(j, RCX, (int64_t)(int16_t)K16AT(1) * 65536);
            if (op == 5) {
                st_ac(j, hd, RCX);
            } else {
                ld_ac(j, RAX, hs);
                d_add(j, hd, op, 1);
            }
        } else if (op <= 4) {
            logic_k(j, hd, hs, (uint64_t)K16AT(1) << 16, op - 2);
        } else {
            return 0;
        }
        return 1;
    }
    case OP_ROUND:
        if (j->mode & JM_RDM) {
            return 0;
        }
        ld_ac(j, RAX, ss);
        ri(j, 1, ADD, RAX, 0x8000);
        ri(j, 1, AND, RAX, -65536);
        d_res(j, dd);
        return 1;
    case OP_CMP: {
        f1 = B(1) >> 4, f2 = B(2) >> 4;
        int cc = (B(1) >> 2) & 3, u = (B(2) >> 2) & 1, d = f1 < 4 && f2 < 4;
        static const uint8_t ccs[4] = { CC_E, CC_L, CC_GE, CC_NE };         /* relop */
        if (d && u && !(j->mode & (JM_M40 | JM_C54))) {
            ld32z(j, RAX, OFF_AC(f1)), ld32z(j, RCX, OFF_AC(f2));
        } else if (d && u) {
            ld64(j, RAX, OFF_AC(f1)), ld64(j, RCX, OFF_AC(f2));
        } else if (d) {
            ld_ac_test(j, RAX, f1), ld_ac_test(j, RCX, f2);
        } else if (u) {
            ld16z(j, RAX, off16(f1)), ld16z(j, RCX, off16(f2));
        } else {
            ld16s(j, RAX, off16(f1)), ld16s(j, RCX, off16(f2));
        }
        rr(j, 1, CMP, RAX, RCX);
        tc_from(j, ccs[cc], B(2) & 1);
        return 1;
    }

    /* multiplies: mac_res(rax * r8, acc in rcx) */
    case OP_MPY_AC: case OP_MPY_T: case OP_MAC_T: case OP_MAC_T2: case OP_MAS_T: {
        int r = B(1) & 1;
        if (!mac_ok(j, r)) {
            return 0;
        }
        id == OP_MPY_AC ? ld_hi17(j, R8, dd) : ld16s(j, R8, off16(4 + ((B(1) >> 2) & 3)));
        ld_hi17(j, RAX, id == OP_MAC_T2 ? dd : ss);
        if (id == OP_MAC_T || id == OP_MAS_T || id == OP_MAC_T2) {
            ld_ac(j, RCX, id == OP_MAC_T2 ? ss : dd);
        }
        mac_res(j, dd, id != OP_MPY_AC && id != OP_MPY_T, id == OP_MAS_T, r);
        return 1;
    }
    case OP_MPYK8: case OP_MACK8: case OP_MPYK16: case OP_MACK16: {
        int k16 = id == OP_MPYK16 || id == OP_MACK16, mac = id == OP_MACK8 || id == OP_MACK16;
        uint8_t m = k16 ? B(3) : B(2);
        if (!mac_ok(j, m & 1)) {
            return 0;
        }
        movi64(j, R8, k16 ? (int16_t)K16AT(1) : (int8_t)B(1));
        if (mac) {
            ld16s(j, RAX, off16(4 + ((m >> 2) & 3)));
            ld_ac(j, RCX, m >> 6);
        } else {
            ld_hi17(j, RAX, m >> 6);
        }
        mac_res(j, (m >> 4) & 3, mac, 0, m & 1);
        return 1;
    }
    case OP_MPYMK: {
        int mac = (B(3) >> 2) & 1;
        if (!mac_ok(j, B(3) & 1)) {
            return 0;
        }
        LOAD();
        if (B(3) & 2) {
            st16(j, RAX, off16(7));
        }
        movsx16(j, RAX, RAX);
        movi64(j, R8, (int8_t)B(2));
        if (mac) {
            ld_ac(j, RCX, hs);
        }
        mac_res(j, hd, mac, 0, B(3) & 1);
        return 1;
    }
    case OP_MPYM_SMEM_AC: case OP_MPYM_T: case OP_MACM_T: case OP_MASM_T: {
        uint8_t m = B(2);
        int r = (m >> 6) & 1, mac = id == OP_MACM_T || id == OP_MASM_T, u = id == OP_MPYM_T && (m & 8);
        int32_t t = off16(4 + (mac ? (m >> 2) & 3 : m & 3));
        if (!mac_ok(j, r)) {
            return 0;
        }
        LOAD();
        if (id == OP_MPYM_SMEM_AC) {
            ld_hi17(j, R8, m & 3);
        } else {
            u ? ld16z(j, R8, t) : ld16s(j, R8, t);
        }
        if (m & 0x80) {
            st16(j, RAX, off16(7));
        }
        if (!u) {
            movsx16(j, RAX, RAX);
        }
        if (mac) {
            ld_ac(j, RCX, m & 3);
        }
        mac_res(j, md, mac, id == OP_MASM_T, r);
        return 1;
    }
    case OP_MACM_CMEM: {
        int op = (B(2) >> 2) & 3, r = (B(2) >> 6) & 1;
        if (B(0) == 0xD0 || j->ea_slot >= 0 || !mac_ok(j, r)) {
            return 0;
        }
        EA(1);
        slot_st(j, RDX, 12);
        if (!cmem(j, B(2) & 3, 13, 1)) {
            return 0;
        }
        read_slot(j, 12);
        rr(j, 0, MOV, R12, RAX);
        read_slot(j, 13);
        movsx16(j, R8, RAX);
        if (B(2) & 0x80) {
            st16(j, R12, off16(7));
        }
        movsx16(j, RAX, R12);
        if (op) {
            ld_ac(j, RCX, md);
        }
        mac_res(j, md, op != 0, op == 2, r);
        return 1;
    }
    case OP_MPYM_XY: case OP_MACM_XY: {
        uint8_t m = B(3);
        int op = m >> 5, r = m & 1, mode = j->mode;
        if (!mac_ok(j, r) || !xy2(j, in, 1)) {
            return 0;
        }
        read_slot(j, 12);
        rr(j, 0, MOV, R12, RAX);
        read_slot(j, 13);
        m & 4 ? movzx16(j, R8, RAX) : movsx16(j, R8, RAX);
        if (m & 2) {
            st16(j, R12, off16(7));
        }
        m & 8 ? movzx16(j, RAX, R12) : movsx16(j, RAX, R12);
        if (op) {
            ld_ac(j, RCX, (B(2) >> 2) & 3);
            if (op == 2) {
                shi(j, 1, SAR, RCX, 16);
            }
        }
        j->mode |= m & 0x10 ? JM_M40 : 0;           /* "40" */
        mac_res(j, B(2) & 3, op != 0, op == 3, r);
        j->mode = mode;
        return 1;
    }
    case OP_DUALMAC: {
        uint8_t m = B(3);
        int row = B(0) - 0x82, sel = (B(2) >> 2) & 3, mode = j->mode;
        /* kind[][] in exec_dualmac: 0 only the pointer, 1 MPY, 2 MAC, 3 MAS, 4 MAC with ACx >> 16; not here: 00, FIRS */
        static const uint8_t k[4][4] = { { 0x11, 0x21, 0x31, 0x01 }, { 0x22, 0x32, 0x42, 0x02 }, { 0x34, 0x04, 0x14, 0x44 },
                                         { 0x03, 0x33, 0, 0 } };
        int two = k[row][sel], a1 = (m >> 4) & 3, a2 = (m >> 2) & 3;
        if (!two || (a1 == a2 && two >> 4) || !mac_ok(j, m & 1) || !xy2(j, in, 1) || !cmem(j, B(2) & 3, 14, j->hilo ? 2 : 1)) {
            return 0;
        }
        read_slot(j, 14);
        m & 0x40 ? movzx16(j, R13, RAX) : movsx16(j, R13, RAX);
        if (j->hilo && two >> 4) {                  /* LO(Cmem) for the first one */
            slot_ld(j, RDX, 14);
            ri(j, 0, XOR, RDX, 1);
            read16(j);
            m & 0x40 ? movzx16(j, R15, RAX) : movsx16(j, R15, RAX);
        }
        if (two >> 4) {
            read_slot(j, 12);
            rr(j, 0, MOV, R12, RAX);
        }
        read_slot(j, 13);
        rr(j, 0, MOV, R14, RAX);
        j->mode |= m & 2 ? JM_M40 : 0;              /* "40" */
        for (int i = 0; i < 2; i++) {
            int op = i ? two & 15 : two >> 4, v = i ? R14 : R12, ac = i ? a2 : a1;
            if (!op) {
                continue;
            }
            m & 0x80 ? movzx16(j, RAX, v) : movsx16(j, RAX, v);
            rr(j, 1, MOV, R8, j->hilo && !i ? R15 : R13);
            if (op != 1) {
                ld_ac(j, RCX, ac);
                if (op == 4) {
                    shi(j, 1, SAR, RCX, 16);
                }
            }
            mac_res(j, ac, op != 1, op == 3, m & 1);
        }
        j->mode = mode;
        return 1;
    }

    /* Xmem, Ymem */
    case OP_MOV_XY: case OP_MOV_DBLXY: {
        int two = id == OP_MOV_DBLXY;
        if (!xy2(j, in, two ? 2 : 1)) {
            return 0;
        }
        slot_ld(j, RDX, 12);
        two ? read32(j) : read16(j);
        slot_ld(j, RDX, 13);
        two ? store32(j) : store16(j);
        return 1;
    }
    case OP_ADD_XY: case OP_SUB_XY: case OP_MOV_XY_AC:
        if (!xy2(j, in, 1)) {
            return 0;
        }
        read_slot(j, 12);
        rr(j, 0, MOV, R12, RAX);
        read_slot(j, 13);
        if (id == OP_MOV_XY_AC) {
            movsx16(j, RAX, RAX);
            shi(j, 1, SHL, RAX, 16);
            movzx16(j, RCX, R12);
            rr(j, 1, ADD, RAX, RCX);
            st_ac(j, B(2) & 3, RAX);
            return 1;
        }
        movsx16(j, RCX, RAX);
        shi(j, 1, SHL, RCX, 16);
        movsx16(j, RAX, R12);
        shi(j, 1, SHL, RAX, 16);
        d_add(j, B(2) & 3, id == OP_SUB_XY, 0);
        return 1;
    case OP_MOV_AC_XY:
        if (!xy2(j, in, 1)) {
            return 0;
        }
        ld16z(j, RAX, OFF_AC(B(2) & 3));
        slot_ld(j, RDX, 12);
        store16(j);
        ld16z(j, RAX, OFF_AC(B(2) & 3) + 2);
        slot_ld(j, RDX, 13);
        store16(j);
        return 1;

    /* Smem */
    case OP_AMAR_SMEM: EA(1); return 1;
    case OP_AMAR_XA: EA(1); rr(j, 0, MOV, RAX, RDX); set_xa_r(j, B(2) >> 4); return 1;
    case OP_MOV_SMEM_DST: LOAD(); st_reg16(j, B(0) & 15); return 1;
    case OP_MOV_SMEM16_AC: LOAD(); ext16(j, RAX); shi(j, 1, SHL, RAX, 16); st_ac(j, B(0) & 3, RAX); return 1;
    case OP_MOV_SMEM_AC_U:
        LOAD();
        if (!(B(2) & 1)) {
            ext16(j, RAX);
        }
        st_ac(j, md, RAX);
        return 1;
    case OP_LDBYTE:
        LOAD();
        if (!(B(2) & 2)) {
            shi(j, 0, SHR, RAX, 8);
        }
        f2 = B(2) >> 4;
        rr0f(j, 1, (B(2) & 1) || (f2 < 4 && !sxmd) ? 0xB6 : 0xBE, RAX, RAX);
        f2 < 4 ? st_ac(j, f2, RAX) : st16(j, RAX, off16(f2));
        return 1;
    case OP_STBYTE:
        LOAD();
        ld16z(j, RCX, off16(B(2) >> 4));
        if (B(2) & 1) {
            ri(j, 0, AND, RAX, 0xFF00);
            ri(j, 0, AND, RCX, 0xFF);
        } else {
            ri(j, 0, AND, RAX, 0xFF);
            shi(j, 0, SHL, RCX, 8);
        }
        rr(j, 0, OR, RAX, RCX);
        movzx16(j, RAX, RAX);
        rr(j, 0, MOV, R12, RAX);
        return 2;                                   /* the address again: see the caller */
    case OP_SMEM_SHIFTW: {
        int n = shiftw(B(2)), op = (B(3) >> 2) & 3;
        LOAD();
        if (!(B(2) & 0x80)) {
            ext16(j, RAX);
        }
        sh_n(j, n);
        if (op == 2) {
            st_ac(j, hd, RAX);
        } else {
            rr(j, 1, MOV, RCX, RAX);
            ld_ac(j, RAX, hs);
            d_add(j, hd, op == 1, 0);
        }
        return 1;
    }
    case OP_MOV_SMEM_REG: case OP_MOV_REG_SMEM: {
        static const int32_t to[16] = { OFF(r.dp), OFF(r.cdp), OFF(r.bsa01), OFF(r.bsa23), OFF(r.bsa45), OFF(r.bsa67), OFF(r.bsac),
                                        OFF(r.sp), OFF(r.ssp), OFF(r.bk03), OFF(r.bk47), OFF(r.bkc), OFF(r.dph), 0, 0, OFF(r.pdp) };
        static const int32_t to2[8] = { OFF(r.csr), OFF(r.brc0), OFF(r.brc1), OFF(r.trn0), OFF(r.trn1) };
        int load = id == OP_MOV_SMEM_REG, sel = B(2) >> 4, first = (load ? B(2) & 3 : (B(2) >> 2) & 3) == 2;
        int32_t off = first ? to[sel] : to2[sel & 7];
        if (!off) {
            return 0;
        }
        if (!load) {
            EA(1);
            first && sel == 12 ? ld8z(j, RAX, off) : ld16z(j, RAX, off);
            store16(j);
            return 1;
        }
        LOAD();
        if (first && sel == 12) {
            ri(j, 0, AND, RAX, 0x7F);
            st8(j, RAX, off);
            return 1;
        }
        if (first && sel == 15) {
            ri(j, 0, AND, RAX, 0x1FF);
        }
        st16(j, RAX, off);
        if (!first && (sel & 7) == 2) {
            st16(j, RAX, OFF(r.brs1));
        }
        return 1;
    }
    case OP_MOV_HI_SMEM: EA(1); ld16z(j, RAX, OFF_AC(B(0) & 3) + 2); store16(j); return 1;
    case OP_MOV_SRC_SMEM: EA(1); ld16z(j, RAX, off16(B(0) & 15)); store16(j); return 1;
    case OP_MOV_K8_SMEM: EA(1); movi(j, RAX, (uint16_t)(int8_t)B(2)); store16(j); return 1;
    case OP_MOV_K16_SMEM: EA(1); movi(j, RAX, K16AT(2)); store16(j); return 1;
    case OP_MOV_ACSHW_SMEM: case OP_MOV_HIACSHW_SMEM: case OP_MOV_HI_ACSHW_SMEM: {
        int r = id == OP_MOV_HI_ACSHW_SMEM && (B(3) & 1);
        if (r && (j->mode & JM_RDM)) {
            return 0;
        }
        EA(1);
        ld_ac(j, RAX, id == OP_MOV_HI_ACSHW_SMEM ? hs : sd);
        sh_n(j, shiftw(B(2)));
        if (r) {
            ri(j, 1, ADD, RAX, 0x8000);
        }
        if (id != OP_MOV_ACSHW_SMEM) {
            shi(j, 1, SAR, RAX, 16);
        }
        movzx16(j, RAX, RAX);
        store16(j);
        return 1;
    }
    case OP_ADD_SMEM: case OP_SUB_SMEM: case OP_SUB_SMEM_R: {
        int rev = id == OP_SUB_SMEM_R, sub = id != OP_ADD_SMEM;
        LOAD();
        f2 = B(2) >> 4, f1 = B(2) & 15;
        if (f2 < 4) {
            ext16(j, RAX);
            if (rev) {
                ld_dsrc(j, RCX, f1);
            } else {
                rr(j, 1, MOV, RCX, RAX);
                ld_dsrc(j, RAX, f1);
            }
            d_add(j, f2, sub, 0);
        } else {
            movsx16(j, RAX, RAX);
            if (rev) {
                ld16s(j, RCX, off16(f1));
            } else {
                rr(j, 1, MOV, RCX, RAX);
                ld16s(j, RAX, off16(f1));
            }
            rr(j, 0, sub ? SUB : ADD, RAX, RCX);
            a_res(j, f2);
        }
        return 1;
    }
    case OP_AND_SMEM: case OP_OR_SMEM: case OP_XOR_SMEM:
        LOAD();
        f2 = B(2) >> 4, f1 = B(2) & 15;
        f1 < 4 && f2 < 4 ? ld64(j, RCX, OFF_AC(f1)) : ld16z(j, RCX, off16(f1));
        rr(j, 1, logic_op[id - OP_AND_SMEM], RAX, RCX);
        f2 < 4 ? st64(j, RAX, OFF_AC(f2)) : st16(j, RAX, off16(f2));
        return 1;
    case OP_ADD_SMEM16: case OP_SUB_SMEM16: case OP_ADD_SMEM_U: case OP_SUB_SMEM_U: {
        int hi = id == OP_ADD_SMEM16 || id == OP_SUB_SMEM16;
        LOAD();
        if (hi || !(B(2) & 1)) {
            ext16(j, RAX);
        }
        if (hi) {
            shi(j, 1, SHL, RAX, 16);
        }
        rr(j, 1, MOV, RCX, RAX);
        ld_ac(j, RAX, sd);
        d_add(j, md, id == OP_SUB_SMEM16 || id == OP_SUB_SMEM_U, hi);
        return 1;
    }
    case OP_ADD_K16_SMEM: case OP_AND_K16_SMEM: case OP_OR_K16_SMEM: case OP_XOR_K16_SMEM:
        if (id == OP_ADD_K16_SMEM && (j->mode & JM_SATA)) {
            return 0;
        }
        LOAD();
        ri(j, 0, id == OP_ADD_K16_SMEM ? ADD : logic_op[id - OP_AND_K16_SMEM], RAX, K16AT(2));
        movzx16(j, RAX, RAX);
        rr(j, 0, MOV, R12, RAX);
        return 2;
    case OP_CMP_SMEM_K16: LOAD(); ri(j, 0, CMP, RAX, K16AT(2)); tc_from(j, CC_E, B(0) & 1); return 1;
    case OP_BAND: LOAD(); testi(j, RAX, K16AT(2)); tc_from(j, CC_NE, B(0) & 1); return 1;
    case OP_BTST_K4: LOAD(); testi(j, RAX, 1u << (B(2) >> 4)); tc_from(j, CC_NE, B(2) & 1); return 1;

    /* Lmem */
    case OP_MOV_LMEM_AC:
        LOAD2();
        if (sxmd) {
            movsx32(j, RAX, RAX);
        }
        st_ac(j, md, RAX);
        return 1;
    case OP_ADD_LMEM: case OP_SUB_LMEM:
        LOAD2();
        sxmd ? movsx32(j, RCX, RAX) : rr(j, 0, MOV, RCX, RAX);
        ld_ac(j, RAX, sd);
        d_add(j, md, id == OP_SUB_LMEM, 0);
        return 1;
    case OP_MOV_AC_LMEM: EA(2); ld32z(j, RAX, OFF_AC(md)); store32(j); return 1;
    case OP_MOV_PAIRTA_LMEM: case OP_ST_PAIR: {
        int32_t hi, lo;
        if (id == OP_ST_PAIR) {
            int h = B(2) & 1 ? 0 : 2;
            hi = OFF_AC(md) + h, lo = OFF_AC((md + 1) & 3) + h;
        } else {
            hi = off16(B(2) >> 4), lo = off16(((B(2) >> 4) + 1) & 15);
        }
        EA(2);
        ld16z(j, RAX, hi);
        store16(j);
        ld16z(j, RAX, lo);
        ri(j, 0, XOR, RDX, 1);
        store16(j);
        return 1;
    }
    case OP_MOV_LMEM_PAIRTA:
        LOAD2();
        rr(j, 0, MOV, RDI, RAX);
        shi(j, 0, SHR, RAX, 16);
        st_reg16(j, B(2) >> 4);
        rr(j, 0, MOV, RAX, RDI);
        st_reg16(j, ((B(2) >> 4) + 1) & 15);
        return 1;
    case OP_LD_PAIR: {
        int hi = ((B(2) >> 1) & 7) == 5;
        LOAD2();
        rr(j, 0, MOV, RCX, RAX);
        shi(j, 0, SHR, RAX, 16);
        ext16(j, RAX);
        ext16(j, RCX);
        shi(j, 1, SHL, RAX, hi ? 16 : 0);
        shi(j, 1, SHL, RCX, hi ? 16 : 0);
        st_ac(j, md, RAX);
        st_ac(j, (md + 1) & 3, RCX);
        return 1;
    }
    case OP_DUAL16_LMEM: {
        LOAD2();
        rr(j, 0, MOV, RSI, RAX);
        rr(j, 1, MOV, RDI, RBX);
        movi(j, RDX, (uint32_t)(sd | md << 2 | ((B(2) >> 1) & 7) << 4));
        CALL(jit_dual16);
        return 1;
    }
    case OP_LDBYTE_SH:
        LOAD();
        if (B(0) != 0xE1) {
            shi(j, 0, SHR, RAX, 8);
        }
        rr0f(j, 1, sxmd ? 0xBE : 0xB6, RAX, RAX);
        sh_n(j, shiftw(B(2)));
        d_res(j, sd);
        return 1;
    case OP_MOV_LMEM_XA: LOAD2(); set_xa_r(j, B(2) >> 4); return 1;
    case OP_MOV_XA_LMEM: EA(2); get_xa_r(j, B(2) >> 4); store32(j); return 1;
    }
    return 0;
#undef EA
#undef LOAD
#undef LOAD2
}

/* native() with the writes back to the operand's own place.  The address was in edx before the read, which used it up:
 * keep it in a slot for these */
static int native_half(Jit *j, const C55xInsn *in)
{
    if (in->id == OP_STBYTE || in->id == OP_ADD_K16_SMEM || in->id == OP_AND_K16_SMEM || in->id == OP_OR_K16_SMEM ||
        in->id == OP_XOR_K16_SMEM) {
        int was = j->ea_slot;
        if (!ea(j, in, 1)) {
            return 0;
        }
        slot_st(j, RDX, 15);
        j->ea_slot = 15;
        int r = native(j, in);
        j->ea_slot = was;
        if (!r) {
            return 0;
        }
        slot_ld(j, RDX, 15);
        rr(j, 0, MOV, RAX, R12);
        store16(j);
        return 1;
    }
    return native(j, in);
}

/* ---- units ---- */

static uint32_t finish_unit(C55x *s, uint32_t pc, uint32_t next, int repeating);

/* a unit for the interpreter's code; not 0: leave the block, R.pc is set */
static int jit_unit(C55x *s, const Unit *u)
{
    uint32_t pc = u->pc, next = pc + u->len;
    R.pc = s->insn_pc = pc;
    s->npc = next;
    s->branched = 0;
    s->trapped = 0;
    run_unit(s, u, pc, next);
    s->insns++;
    if (LIKELY(!(s->branched | s->brk | s->trapped | s->idle | R.rpt_on | s->xpart))) {
        return 0;
    }
    if (!s->trapped) {
        R.pc = finish_unit(s, pc, next, 0);
    }
    return 1;
}

/* a video extension, its fields taken apart in advance */
typedef struct { uint32_t pc, next; C55xInsn in; C55xHweInsn h; } CoprUnit;

static int jit_copr(C55x *s, const CoprUnit *u)
{
    s->trapped = 0;
    R.pc = s->insn_pc = u->pc;
    use_qualifiers(s, 0);
    s->ea_xy = 0;
    exec_copr1(s, &u->in, u->pc, &u->h);
    s->insns++;
    if (UNLIKELY(s->trapped)) {
        return 1;
    }
    if (UNLIKELY(s->brk)) {
        R.pc = u->next & 0xFFFFFF;
        return 1;
    }
    return 0;
}

static void jit_unit_last(C55x *s, const Unit *u)       /* the end of a block repeat, or a branch */
{
    if (!jit_unit(s, u)) {
        R.pc = finish_unit(s, u->pc, u->pc + u->len, 0);
    }
}

static void jit_loop_end(C55x *s, uint32_t pc, uint32_t next)
{
    s->npc = next;
    s->branched = 0;
    s->insn_pc = pc;
    R.pc = finish_unit(s, pc, next, 0);
}

/* these halves read registers in C code, or change what the other one stands on */
static int plain_half(int id)
{
    switch (id) {
    case OP_SFTS_T: case OP_SFTL_T: case OP_ADD_SHT: case OP_SUB_SHT: case OP_DUAL16_LMEM: case OP_RPTB: case OP_RPTBLOCAL:
        return 0;
    default: return 1;
    }
}

/* A pair in which each half reads what the other one writes: a, then b with the old values, put aside before.  ST0 is
 * merged as merge_regs does, for both halves may set flags. */
static int native_general(Jit *j, const C55xInsn *a, const C55xInsn *b)
{
    Deps x, y;
    if (!deps(a, &x) || !deps(b, &y) || !plain_half(a->id) || !plain_half(b->id)) {
        return 0;
    }
    uint32_t wa = x.wr | x.awr, wb = y.wr | y.awr, ra = x.rd | x.ard, rb = y.rd | y.ard, see = wa & rb & ~D_FLAGS;
    (void)ra;
    if ((wa & wb & ~D_FLAGS) || (see & ~(D_AC | D_T | D_AR | D_CDP)) || (reads_moved(b->id) && (x.awr & rb))) {
        return 0;
    }
    int flags = (wa & (wb | rb) & D_FLAGS) != 0;
    for (int n = 0; n < 4; n++) {
        if (see >> n & 1) {
            ld64(j, RAX, OFF_AC(n));
            st64(j, RAX, OFF_AC(n) - OFF(r) + OFF(old));
        }
    }
    for (int n = 4; n < 16; n++) {
        if (see >> n & 1) {
            ld16z(j, RAX, off16(n));
            st16(j, RAX, off16(n) - OFF(r) + OFF(old));
            if (n >= 8) {
                ld8z(j, RAX, OFF_ARH(n - 8));
                st8(j, RAX, OFF_ARH(n - 8) - OFF(r) + OFF(old));
            }
        }
    }
    if (see & D_CDP) {
        ld16z(j, RAX, OFF(r.cdp));
        st16(j, RAX, OFF(old.cdp));
        ld8z(j, RAX, OFF(r.cdph));
        st8(j, RAX, OFF(old.cdph));
    }
    if (flags) {
        ld16z(j, RAX, OFF(r.st0));
        st16(j, RAX, OFF(old.st0));
    }
    if (!native_half(j, a)) {
        return 0;
    }
    if (flags) {                                    /* old.st1: what the first one made of ST0 */
        ld16z(j, RAX, OFF(r.st0));
        st16(j, RAX, OFF(old.st1));
        ld16z(j, RAX, OFF(old.st0));
        st16(j, RAX, OFF(r.st0));
    }
    j->old = see;
    int ok = native_half(j, b);
    j->old = 0;
    if (ok && flags) {
        ld16z(j, RAX, OFF(r.st0));                  /* the second one's; its changes win, bit by bit */
        ld16z(j, RCX, OFF(old.st0));
        ld16z(j, RDX, OFF(old.st1));
        rr(j, 0, XOR, RCX, RAX);                    /* cx = what it changed */
        rr(j, 0, AND, RAX, RCX);
        not_(j, 0, RCX);
        rr(j, 0, AND, RDX, RCX);
        rr(j, 0, OR, RAX, RDX);
        st16(j, RAX, OFF(r.st0));
    }
    return ok;
}

/* the unit as host code, its writes done; 0: nothing put out.  *stores: it may have raised brk */
static int unit_native(Jit *j, const Unit *u, int *stores)
{
    uint8_t *p = j->p, *skip = NULL;
    int nslow = j->nslow, nout = j->nout, ok = 0;
    const C55xInsn *a = &u->i1, *b = &u->i2;
    j->nstore = 0;
    j->ea_slot = -1;
    j->next = u->pc + u->len;
    if (u->kind == UNIT_ONE && u->q1 == 1 && a->id == OP_DUALMAC) {
        j->hilo = 1;
        ok = native_half(j, a);
        j->hilo = 0;
        if (!ok) {
            j->p = p, j->nslow = nslow, j->nout = nout;
        }
        return ok;
    }
    if (u->q1 || (u->have2 && u->q2)) {
        return 0;
    }
    switch (u->kind) {
    case UNIT_ONE: ok = native_half(j, a); break;
    case UNIT_12: case UNIT_12S: ok = native_half(j, a) && native_half(j, b); break;
    case UNIT_21: case UNIT_21S: ok = native_half(j, b) && native_half(j, a); break;
    /* here the first one's write is done before the second one starts */
    case UNIT_ADDR12: ok = native_half(j, a) && native_half(j, b); break;
    case UNIT_ADDR21: ok = native_half(j, b) && native_half(j, a); break;
    case UNIT_ADDR: {
        /* the partner's address first, from the old pointers; not when it moves one that the other half looks at */
        int first = is_addr_phase(a->id);
        const C55xInsn *f = first ? a : b, *o = first ? b : a;
        Deps df, d;
        if (!deps(f, &df) || !deps(o, &d) || (d.ea != 1 && d.ea != 2) || (d.awr & (df.rd | df.wr | df.ard | df.awr)) ||
            ((df.wr | df.awr) & d.ard & (D_CDP | D_DP | D_SP))) {       /* the interpreter keeps the old ARn only [doubt] */
            break;
        }
        if (!ea(j, o, d.ea)) {
            break;
        }
        slot_st(j, RDX, 11);
        ok = native_half(j, f);
        j->ea_slot = 11;
        ok = ok && native_half(j, o);
        j->ea_slot = -1;
        break;
    }
    case UNIT_GENERAL: ok = native_general(j, a, b); break;
    case UNIT_XCC: {
        uint8_t ap = u->ap1;
        if (b->id == OP_XCCPART && ap == AP_GENERAL) {
            break;
        }
        skip = cond_false(j, b->b[1] & 0x7f);
        ok = skip && native_half(j, a);
        if (ok) {
            commit_stores(j);
            if (b->id == OP_XCCPART && ap != AP_NONE) {
                uint8_t *over = jmp(j);
                land(j, skip);
                if (!ea(j, a, ap == AP_LMEM ? 2 : 1)) {
                    ok = 0;
                    break;
                }
                skip = over;
            }
            land(j, skip);
            *stores = j->nstore;
            j->nstore = 0;
            return !j->failed;
        }
        break;
    }
    }
    if (!ok) {
        j->p = p;
        j->nslow = nslow;
        j->nout = nout;
        return 0;
    }
    commit_stores(j);
    *stores = j->nstore;
    j->nstore = 0;
    return 1;
}

static void set_pc(Jit *j, uint32_t pc) { st32i(j, pc & 0xFFFFFF, OFF(r.pc)); }

/* A jump from one block to the next, past c55x_run.  Only forwards: c55x_run looks for waiting loops at each jump back.
 * Good while nothing raised brk (no status bit, interrupt or loaded code changed) and the code is known to be the same. */
typedef struct { uint8_t *entry; uint32_t gen; int n; uint64_t key; uint32_t to; } Link;

static void link_jump(Jit *j, uint32_t to)
{
    uint8_t *no[4];
    Link *l = (Link *)(void *)jit.d;
    jit.d += (sizeof(*l) + 15) & ~15u;
    memset(l, 0, sizeof(*l));
    l->key = j->key;
    l->to = to & 0xFFFFFF;
    op_m(j, 0, 0, 0x80, 7, RBX, OFF(brk)), e1(j, 0);        /* cmp byte [..],0 */
    no[0] = jcc(j, CC_NE);
    movi64(j, RDX, (int64_t)(uintptr_t)l);
    movi64(j, RSI, (int64_t)(uintptr_t)&code_gen);
    e1(j, 0x8B), e1(j, 0x4A), e1(j, 8);                     /* mov ecx,[rdx+8]: 0 before the first time */
    e1(j, 0x3B), e1(j, 0x0E);                               /* cmp ecx,[rsi] */
    no[1] = jcc(j, CC_NE);
    e1(j, 0x48), e1(j, 0x63), e1(j, 0x4A), e1(j, 12);       /* movsxd rcx,[rdx+12] */
    op_m(j, 0, 1, 0x03, RCX, RBX, OFF(insns));
    op_m(j, 0, 1, 0x3B, RCX, RBX, OFF(run_end));
    no[2] = jcc(j, CC_A);
    op_m(j, 0, 0, 0x81, 7, RBX, OFF(yield)), e4(j, 0);
    no[3] = jcc(j, CC_NE);
    e1(j, 0xFF), e1(j, 0x22);                               /* jmp [rdx] */
    land(j, no[1]);
    st64(j, RDX, OFF(link));
    land(j, no[0]);
    land(j, no[2]);
    land(j, no[3]);
}

/* b runs next: when the block before it left through s->link, it goes there by itself from now on.  An interrupt may have
 * come in between, so the address is compared */
static void set_link(C55x *s, const Block *b)
{
    Link *l = s->link;
    if (l) {
        s->link = NULL;
        if (l->key == b->key && l->to == b->pc) {
            l->entry = b->entry;
            l->n = b->n;
            l->gen = code_gen;
        }
    }
}

/* leaves the block for a known address */
static void leave_to(Jit *j, uint32_t last, uint32_t to, int link)
{
    int pend = j->pend;
    count_now(j);
    j->pend = pend;                 /* the other way goes on uncounted */
    st32i(j, last, OFF(insn_pc));
    set_pc(j, to);
    if (link && to > last) {
        link_jump(j, to);
    }
    if (j->nout < 512) {
        j->out[j->nout++] = jmp(j);
    } else {
        j->failed = 1;
    }
}

static void leave(Jit *j, uint32_t last, uint32_t to) { leave_to(j, last, to, 1); }

/* brk after a unit whose writes may have raised it */
static void check_brk(Jit *j, uint32_t pc, uint32_t next)
{
    op_m(j, 0, 0, 0x80, 7, RBX, OFF(brk)), e1(j, 0);
    uint8_t *no = jcc(j, CC_E);
    leave_to(j, pc, next, 0);
    land(j, no);
}

static void jit_jump(C55x *s, uint32_t target)
{
    jump(s, target);
}

/* a branch with a fixed target: the loops it leaves, then out */
static void branch_to(Jit *j, uint32_t pc, uint32_t to)
{
    op_m(j, 0, 0, 0x80, 7, RBX, OFF(r.loop_level)), e1(j, 0);           /* cmp byte [..],0 */
    uint8_t *none = jcc(j, CC_E);
    rr(j, 1, MOV, RDI, RBX);
    movi(j, RSI, to);
    CALL(jit_jump);
    uint8_t *over = jmp(j);
    land(j, none);
    and16i(j, (uint16_t)~ST1_BRAF, OFF(r.st1));
    land(j, over);
    commit_stores(j);                               /* the other half's, last: one may go to ST1 */
    leave(j, pc, to);
}

static int is_bcc(int id)
{
    return id == OP_BCC_L4 || id == OP_BCC_L8 || id == OP_BCC_L16 || id == OP_BCC_P24 || id == OP_BCC_CMPK8;
}

/* a branch: 1 when it was put out; the code after it is the way not taken */
static int native_branch(Jit *j, const Unit *u)
{
    const C55xInsn *in = &u->i1, *with = NULL;
    uint32_t next = u->pc + u->len, to;
    uint8_t *p = j->p, *no = NULL;
    int nslow = j->nslow, nout = j->nout;
    if (u->q1 || (u->have2 && u->q2)) {
        return 0;
    }
    if (u->have2) {                                 /* the other half runs both ways, after the condition was looked at */
        Deps d;
        int second = !is_bcc(u->i1.id);
        in = second ? &u->i2 : &u->i1;
        with = second ? &u->i1 : &u->i2;
        if (!is_bcc(in->id) || !deps(with, &d) || !plain_half(with->id) ||
            ((d.rd | d.wr | d.ard | d.awr) & D_CTL)) {
            return 0;
        }
        Deps b;
        if (is_addr_phase(with->id) && (!deps(in, &b) || ((d.wr | d.awr) & (b.rd | b.ard)))) {
            return 0;                               /* that one is done before the condition is looked at */
        }
        j->nstore = 0;
        j->ea_slot = -1;
        j->next = next;
    } else if (u->kind != UNIT_ONE) {
        return 0;
    }
    int c = B(1) & 0x7f;
    j->nstore = 0;
    switch (in->id) {
    case OP_B_L7: to = next + (uint32_t)(int32_t)sxn(B(1) & 0x7f, 7); break;
    case OP_B_L16: to = next + (uint32_t)(int32_t)(int16_t)K16AT(1); break;
    case OP_B_P24: to = (uint32_t)B(1) << 16 | K16AT(2); break;
    case OP_BCC_L4: to = next + (uint32_t)((B(0) & 7) << 1 | B(1) >> 7); no = cond_false(j, c); break;
    case OP_BCC_L8: to = next + (uint32_t)(int32_t)(int8_t)B(2); no = cond_false(j, c); break;
    case OP_BCC_L16: to = next + (uint32_t)(int32_t)(int16_t)K16AT(2); no = cond_false(j, c); break;
    case OP_BCC_P24: to = (uint32_t)B(2) << 16 | K16AT(3); no = cond_false(j, c); break;
    case OP_BCC_CMPK8: {
        static const uint8_t inv[4] = { CC_NE, CC_GE, CC_L, CC_E };
        int f = B(1) >> 4, un = B(1) & 1;
        if (f < 4) {
            if (!un) {
                ld_ac_test(j, RAX, f);
            } else {
                j->mode & JM_M40 ? ld64(j, RAX, OFF_AC(f)) : ld32z(j, RAX, OFF_AC(f));
            }
        } else {
            un ? ld16z(j, RAX, off16(f)) : ld16s(j, RAX, off16(f));
        }
        ri(j, 1, CMP, RAX, un ? B(2) : (int8_t)B(2));
        no = jcc(j, inv[(B(1) >> 2) & 3]);
        to = next + (uint32_t)(int32_t)(int8_t)B(3);
        break;
    }
    default: return 0;
    }
    if (in->id != OP_B_L7 && in->id != OP_B_L16 && in->id != OP_B_P24 && !no) {
        j->p = p;
        return 0;
    }
    if (with) {
        if (!native_half(j, with)) {
            j->p = p, j->nslow = nslow, j->nout = nout;
            return 0;
        }
    }
    j->pend++;
    branch_to(j, u->pc, to & 0xFFFFFF);
    j->nstore = 0;
    if (no) {
        land(j, no);
    }
    if (with) {
        j->pend--;
        native_half(j, with);
        commit_stores(j);
        int stores = j->nstore;
        j->nstore = 0;
        j->pend++;
        if (stores) {
            check_brk(j, u->pc, next);
        }
    }
    return 1;
}

/* instructions after which a block has nothing more to do */
static int ends_block(int id)
{
    switch (id) {
    case OP_B_L7: case OP_B_L16: case OP_B_P24: case OP_B_AC: case OP_CALL_L16: case OP_CALL_P24: case OP_CALL_AC:
    case OP_RET: case OP_RETI: case OP_INTR: case OP_TRAP: case OP_IDLE: case OP_RPT_K8: case OP_RPT_K16: case OP_RPT_CSR:
    case OP_RPTADD_TA: case OP_RPTADD_K4: case OP_RPTSUB_K4: case OP_RPTCC:
        return 1;
    default: return 0;
    }
}

/* the loops a unit starts, marked before the units after it are put into the same block */
static void marks_of(C55x *s, const Unit *u)
{
    for (int k = 0; k <= u->have2; k++) {
        const C55xInsn *in = k ? &u->i2 : &u->i1;
        if (in->id == OP_RPTB) {
            mark_loop_end(s, u->pc + u->len + K16AT(1));
        } else if (in->id == OP_RPTBLOCAL) {
            mark_loop_end(s, u->pc + u->len + (B(1) & 0x7f));
        }
    }
}

static void jit_flush(void)
{
    memset(jit.hash, 0, sizeof(jit.hash));
    jit.p = jit.code;
    jit.d = jit.data;
    jit.gen = jit_gen;
    jit.flushed++;
}

static int jit_start(void)
{
    if (!jit.code && !jit.off) {
        const char *e = getenv("C55X_JIT");
        jit.off = e && !strcmp(e, "0");
        if (!jit.off) {
            jit.code = mmap(NULL, JIT_CODE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            jit.data = mmap(NULL, JIT_DATA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        }
        if (jit.off || jit.code == MAP_FAILED || jit.data == MAP_FAILED) {
            jit.off = 1;                /* a hardened host: the interpreter does it all */
            return 0;
        }
        jit_flush();
    }
    return !jit.off;
}

static void prologue(Jit *j)
{
    e1(j, 0x53);                                    /* push rbx, r12, r13, r14, r15 */
    e1(j, 0x41), e1(j, 0x54), e1(j, 0x41), e1(j, 0x55), e1(j, 0x41), e1(j, 0x56), e1(j, 0x41), e1(j, 0x57);
    ri(j, 1, SUB, RSP, 64);
    rr(j, 1, MOV, RBX, RDI);
}

static void epilogue(Jit *j)
{
    for (int i = 0; i < j->nout; i++) {
        land(j, j->out[i]);
    }
    ri(j, 1, ADD, RSP, 64);
    e1(j, 0x41), e1(j, 0x5F), e1(j, 0x41), e1(j, 0x5E), e1(j, 0x41), e1(j, 0x5D), e1(j, 0x41), e1(j, 0x5C);
    e1(j, 0x5B);
    e1(j, 0xC3);
}

/* the accesses that found no page: device, MMR or the first one */
static void slow_paths(Jit *j)
{
    for (int i = 0; i < j->nslow; i++) {
        Slow *w = &j->slow[i];
        land(j, w->jump);
        set_pc(j, w->pc);
        add_insns(j, w->pend);                      /* devices look at the time */
        rr(j, 0, MOV, RSI, RDX);
        if (w->kind == SLOW_WRITE) {
            movzx16(j, RDX, RAX);
            movi(j, RCX, 0);
        }
        rr(j, 1, MOV, RDI, RBX);
        CALL(w->kind == SLOW_WRITE ? (uintptr_t)commit_write_slow : w->kind == SLOW_READ ? (uintptr_t)dread_slow : (uintptr_t)ld32);
        if (w->kind == SLOW_READ) {
            movzx16(j, RAX, RAX);
        }
        add_insns(j, -w->pend);
        land_at(jmp(j), w->back);
    }
}

static void call_unit(Jit *j, const Unit *u, int last)
{
    if (!last && u->kind == UNIT_ONE && u->i1.id == OP_COPR && !u->q1) {
        CoprUnit *w = (CoprUnit *)(void *)jit.d;
        jit.d += (sizeof(*w) + 15) & ~15u;
        w->pc = u->pc;
        w->next = u->pc + u->len;
        w->in = u->i1;
        c55x_hwe_decode(w->in.b, w->in.len, &w->h);
        count_now(j);
        rr(j, 1, MOV, RDI, RBX);
        movi64(j, RSI, (int64_t)(uintptr_t)w);
        CALL(jit_copr);
        rr(j, 0, TEST, RAX, RAX);
        out_if(j, CC_NE);
        return;
    }
    Unit *copy = (Unit *)(void *)jit.d;
    jit.d += (sizeof(Unit) + 15) & ~15u;
    *copy = *u;
    count_now(j);
    rr(j, 1, MOV, RDI, RBX);
    movi64(j, RSI, (int64_t)(uintptr_t)copy);
    CALL(last ? (uintptr_t)jit_unit_last : (uintptr_t)jit_unit);
    if (!last) {
        rr(j, 0, TEST, RAX, RAX);
        out_if(j, CC_NE);
    }
}

static void cmp8i(Jit *j, int32_t off, int v) { op_m(j, 0, 0, 0x80, 7, RBX, off); e1(j, v); }
static void cmp32i(Jit *j, int32_t off, uint32_t v) { op_m(j, 0, 0, 0x81, 7, RBX, off); e4(j, v); }

/* room for n more instructions in this run, and nobody waiting?  Falls through when so, *no: the jumps when not */
static void room_for(Jit *j, int n, uint8_t *no[2])
{
    ld64(j, RCX, OFF(insns));
    ri(j, 1, ADD, RCX, n);
    op_m(j, 0, 1, 0x3B, RCX, RBX, OFF(run_end));            /* cmp rcx,[run_end] */
    no[0] = jcc(j, CC_A);
    cmp32i(j, OFF(yield), 0);
    no[1] = jcc(j, CC_NE);
}

/* the end of a block repeat at pc.  When the block starts where the repeat does, the next round is a jump */
static void loop_tail(Jit *j, uint32_t pc, uint32_t next, uint32_t start, uint8_t *top, int n)
{
    count_now(j);
    int lv = j->s->r.loop_level;
    if (lv) {
        uint8_t *other[5], *full[2];
        int32_t brc = lv == 2 ? OFF(r.brc1) : OFF(r.brc0);
        cmp8i(j, OFF(r.loop_level), lv);
        other[0] = jcc(j, CC_NE);
        cmp32i(j, lv == 2 ? OFF(r.rea1) : OFF(r.rea0), pc);
        other[1] = jcc(j, CC_NE);
        cmp32i(j, lv == 2 ? OFF(r.rsa1) : OFF(r.rsa0), start);
        other[2] = jcc(j, CC_NE);
        cmp8i(j, OFF(brk), 0);
        other[3] = jcc(j, CC_NE);
        ld16z(j, RAX, brc);
        ri(j, 0, SUB, RAX, 1);
        other[4] = jcc(j, CC_B);
        st16(j, RAX, brc);
        st8i(j, 1, OFF(looped));
        room_for(j, n, full);
        land_at(jmp(j), top);
        land(j, full[0]);
        land(j, full[1]);
        leave(j, pc, start);
        for (int i = 0; i < 5; i++) {
            land(j, other[i]);
        }
    }
    rr(j, 1, MOV, RDI, RBX);
    movi(j, RSI, pc);
    movi(j, RDX, next);
    CALL(jit_loop_end);
}

static int is_rpt(int id) { return id == OP_RPT_K8 || id == OP_RPT_K16 || id == OP_RPT_CSR; }

/* RPT #k or RPT CSR and the unit it repeats: a loop here.  0: not this way.  *n: how often at most */
static int native_repeat(Jit *j, const Unit *rpt, const Unit *u, int *n)
{
    const C55xInsn *in = &rpt->i1, *with = NULL;
    uint8_t *p = j->p;
    int nslow = j->nslow, nout = j->nout, pend = j->pend, stores = 0;
    if (rpt->have2) {                               /* in a pair: the other half first looks at nothing that this one sets */
        Deps d;
        int second = in->id != OP_RPT_K8 && in->id != OP_RPT_K16 && in->id != OP_RPT_CSR;
        with = second ? in : &rpt->i2;
        in = second ? &rpt->i2 : in;
        if (rpt->q2 || rpt->kind == UNIT_XCC || !deps(with, &d) || !plain_half(with->id) || ((d.rd | d.wr | d.ard | d.awr) & D_CTL)) {
            return 0;
        }
    } else if (rpt->kind != UNIT_ONE) {
        return 0;
    }
    int csr = in->id == OP_RPT_CSR, k = in->id == OP_RPT_K8 ? B(1) : in->id == OP_RPT_K16 ? K16AT(1) : JIT_REPEAT;
    if (rpt->q1 || is_loop_end(rpt->pc) || (!csr && in->id != OP_RPT_K8 && in->id != OP_RPT_K16) ||
        k > JIT_REPEAT || u->kind == UNIT_BAD) {
        return 0;
    }
    if (csr) {
        ld16z(j, RAX, OFF(r.csr));
        ri(j, 0, CMP, RAX, JIT_REPEAT);
        uint8_t *few = jcc(j, CC_BE);
        call_unit(j, rpt, 0);                       /* always leaves: the interpreter goes on with the repeat */
        j->pend = pend;
        land(j, few);
        st16(j, RAX, OFF(r.rptc));
    } else {
        st16i(j, (uint16_t)k, OFF(r.rptc));
    }
    if (with) {
        j->nstore = 0;
        j->ea_slot = -1;
        j->next = rpt->pc + rpt->len;
        if (!native_half(j, with)) {
            j->p = p, j->nslow = nslow, j->nout = nout, j->pend = pend;
            return 0;
        }
        commit_stores(j);
        stores = j->nstore;
        j->nstore = 0;
        if (stores) {                               /* on with the interpreter then, inside the repeat */
            st8i(j, 1, OFF(r.rpt_on));
            j->pend++;
            check_brk(j, rpt->pc, u->pc);
            j->pend--;
        }
        stores = 0;
    }
    st8i(j, 1, OFF(r.rpt_on));
    j->pend++;
    count_now(j);
    j->pc = u->pc;
    uint8_t *top = j->p;
    if (!unit_native(j, u, &stores)) {
        j->p = p;
        j->nslow = nslow;
        j->nout = nout;
        j->pend = pend;
        return 0;
    }
    add_insns(j, 1);
    ld16z(j, RAX, OFF(r.rptc));
    rr(j, 0, TEST, RAX, RAX);
    uint8_t *done = jcc(j, CC_E);
    ri(j, 0, SUB, RAX, 1);
    st16(j, RAX, OFF(r.rptc));
    if (stores) {
        check_brk(j, u->pc, u->pc);
    }
    land_at(jmp(j), top);
    land(j, done);
    st8i(j, 0, OFF(r.rpt_on));
    if (stores && !is_loop_end(u->pc)) {
        check_brk(j, u->pc, u->pc + u->len);
    }
    *n = k + 2;
    return 1;
}

/* the block at pc, made now */
static Block *translate(C55x *s, uint32_t start, uint32_t mode)
{
    static Jit jj;
    Jit *j = &jj;
    if (jit.code + JIT_CODE - jit.p < JIT_ROOM * 4 || jit.data + JIT_DATA - jit.d < (1 << 20)) {
        jit_flush();
    }
    j->s = s;
    j->p = jit.p;
    j->end = jit.p + JIT_ROOM;
    j->nslow = j->nout = j->pend = j->failed = 0;
    j->mode = mode;
    j->key = jit_key(s);
    j->old = 0;
    j->hilo = 0;
    uint32_t pc = start, lastpc = start;
    int n = 0, closed = 0;
    prologue(j);
    uint8_t *entry = j->p;
    for (int k = 0; k < BLOCK_UNITS && !closed && pc <= 0xFFFFFF; k++) {        /* no block runs around the end of memory */
        const Unit *up = get_unit(s, pc);
        if (up->kind == UNIT_BAD || j->end - j->p < JIT_ROOM / 3) {
            break;
        }
        Unit u = *up;                               /* the table's entry may go when the next one is decoded */
        uint32_t next = pc + u.len;
        int stores = 0, last = 0, more = 1;
        marks_of(s, &u);
        last = is_loop_end(pc);
        j->pc = pc;
        uint8_t *skip = NULL;
        int alone = u.kind == UNIT_ONE && !u.q1 && !last && next <= 0xFFFFFF;
        if (!last && next <= 0xFFFFFF && (is_rpt(u.i1.id) || (u.have2 && is_rpt(u.i2.id)))) {
            Unit w = *get_unit(s, next);
            int times = 0;
            if (w.kind != UNIT_BAD && native_repeat(j, &u, &w, &times)) {
                n += times;
                u = w;
                pc = next;
                next = pc + u.len;
                last = is_loop_end(pc);
                j->pc = pc;
                k++;
                goto tail;
            }
        }
        if (alone && (u.i1.id == OP_XCC || u.i1.id == OP_XCCPART)) {
            /* the condition for the next unit: a jump around it, or to its address phase */
            Unit w = *get_unit(s, next);
            int part = u.i1.id == OP_XCCPART;
            if (w.kind != UNIT_BAD && !(part && (w.have2 || w.ap1 != AP_NONE))) {
                marks_of(s, &w);
                uint8_t *p = j->p;
                skip = cond_false(j, u.i1.b[1] & 0x7f);
                if (skip) {
                    /* both ways counted before they part */
                    j->p = p;
                    j->pend += 1 + part;
                    count_now(j);
                    skip = cond_false(j, u.i1.b[1] & 0x7f);
                    j->pend = -part;                /* counted in advance */
                    n += 1;
                    u = w;
                    pc = next;
                    next = pc + u.len;
                    last = is_loop_end(pc);
                    j->pc = pc;
                    k++;
                }
            }
        }
        n++;
        if (unit_native(j, &u, &stores)) {
            j->pend++;
            if (stores && !last) {
                check_brk(j, pc, next);
            }
        } else if (!last && native_branch(j, &u)) {
            more = u.i1.id != OP_B_L7 && u.i1.id != OP_B_L16 && u.i1.id != OP_B_P24;
        } else {
            int end = last || ends_block(u.i1.id) || (u.have2 && ends_block(u.i2.id));
            call_unit(j, &u, end);
            if (end) {
                j->out[j->nout++] = jmp(j);
                more = 0;
            }
        }
        if (skip) {
            if (more) {
                count_now(j);
            }
            j->pend = 0;
            land(j, skip);
            more = 1;
        }
        if (!more) {
            closed = 1;
            lastpc = pc;
            pc = next;
            break;
        }
    tail:
        if (last) {
            loop_tail(j, pc, next, start, entry, n);
            closed = 1;
        }
        lastpc = pc;
        pc = next;
    }
    if (!closed) {
        j->failed |= j->nout >= 512;
        if (!j->failed) {
            leave(j, lastpc, pc);
        }
    }
    epilogue(j);
    slow_paths(j);
    int bad = pc == start || j->failed;
    Block *b = (Block *)(void *)jit.d;
    jit.d += (sizeof(*b) + 15) & ~15u;
    b->pc = start;
    b->gen = code_gen;
    b->key = jit_key(s);
    b->entry = entry;
    b->n = bad ? INT32_MAX : n;                     /* never fits into a slice: the interpreter runs what is here */
    /* a jump to data shall look like no function of the compiler's: through a copy of the address */
    memcpy(&b->fn, &jit.p, sizeof(b->fn));
    b->bytes = pc + UNIT_SPAN - start;              /* also what was looked at behind the last unit */
    b->raw = jit.d;
    prog_copy(s, start, b->raw, b->bytes);
    jit.d += (b->bytes + 2 + 15) & ~15u;
    Block **h = &jit.hash[start % JIT_BLOCKS];
    b->next = *h;
    *h = b;
    jit.p = bad ? jit.p : (uint8_t *)(((uintptr_t)j->p + 15) & ~(uintptr_t)15);
    jit.made++;
    return b;
}

/* NULL: not worth a block yet, the interpreter runs the unit */
static __attribute__((noinline)) Block *find_block_slow(C55x *s, uint32_t pc, uint64_t key)
{
    uint64_t flushed = jit.flushed;
    if (jit.gen != jit_gen) {
        jit_flush();
    }
    /* a block for other code at this address stays: programs load overlays, the same ones again and again */
    for (Block **h = &jit.hash[pc % JIT_BLOCKS]; *h; h = &(*h)->next) {
        Block *b = *h;
        if (b->pc == pc && b->key == key && (b->gen == code_gen || prog_same(s, pc, b->raw, b->bytes))) {
            b->gen = code_gen;
            *h = b->next;                           /* to the front */
            b->next = jit.hash[pc % JIT_BLOCKS];
            jit.hash[pc % JIT_BLOCKS] = b;
            return b;
        }
    }
    uint8_t *heat = &jit.heat[pc % sizeof(jit.heat)];
    if (*heat < jit_cold) {
        ++*heat;
        return NULL;
    }
    for (int tries = 0; tries < 3; tries++) {
        uint32_t g = jit_gen;
        Block *b = translate(s, pc, jit_mode(s));
        if (g == jit_gen) {
            s->link = jit.flushed == flushed ? s->link : NULL;      /* gone with its block */
            return b;
        }
        jit_flush();                                /* a loop was found on the way: it may end inside this very block */
    }
    return NULL;
}

static inline Block *find_block(C55x *s, uint32_t pc)
{
    uint64_t key = jit_key(s);
    Block *b = jit.hash[pc % JIT_BLOCKS];
    return LIKELY(b && b->pc == pc && b->key == key && b->gen == code_gen && jit.gen == jit_gen) ? b : find_block_slow(s, pc, key);
}

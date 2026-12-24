/*
 * TMS320C55x DSP core: a functional (not cycle-exact) instruction-set interpreter, no QEMU dependency.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * DRAFT. Written from TI's public references only: SPRU374G (mnemonic instruction set, Table 6-1 opcodes,
 * Table 6-2 opcode fields) and SPRU371F (CPU reference: registers, status bits, MMR map, stacks, interrupts).
 * Claims are marked [V spru374 ...] / [V spru371 ...] when read in those documents, [inferred] when guessed,
 * [doubt] when open. See README.md.
 *
 * Address spaces [V spru371 ch.3, 6]:
 *   program: 24-bit BYTE addresses (instructions are a byte stream, 1-6 bytes, +2/+3 extension bytes);
 *   data:    23-bit WORD addresses (16-bit words); data words 0x00-0x5F are the CPU's memory-mapped registers;
 *   I/O:     16-bit word addresses (port()).
 * The board supplies memory through C55xBus (a DSP MMU, shared RAM, peripherals). The program byte address of
 * data word W is 2*W [inferred: one unified memory seen two ways, as on the OMAP's DSP].
 */
#ifndef C55X_H
#define C55X_H

#include <stdint.h>
#include <stddef.h>
#include "c55x_hwe.h"

typedef struct C55xBus {
    void *opaque;
    uint8_t  (*pfetch)(void *opaque, uint32_t byte_addr);               /* program fetch, 24-bit byte address */
    uint16_t (*dread)(void *opaque, uint32_t word_addr);                /* data read, 23-bit word address */
    void     (*dwrite)(void *opaque, uint32_t word_addr, uint16_t v);
    uint16_t (*ioread)(void *opaque, uint16_t addr);                    /* I/O space (port()) */
    void     (*iowrite)(void *opaque, uint16_t addr, uint16_t v);
    /* an instruction the core does not decode or execute: called, then c55x_step returns C55X_TRAP */
    void     (*trap)(void *opaque, uint32_t pc, const uint8_t *bytes, int len, const char *why);
    /* one line per executed instruction when C55x.trace is set (may be NULL: then stderr) */
    void     (*trace)(void *opaque, const char *line);
    /* optional: the host memory of the 4 KB of data space at this byte address, little-endian words, or NULL (a device, no
     * memory): then dread/dwrite are called.  The core keeps the pointer until c55x_pages_changed (one for writing also
     * until c55x_writes_changed); write: the page is about to be written.  Code is read here too, so pfetch has to agree:
     * the program byte at an even address is the high byte of its word */
    uint8_t *(*page)(void *opaque, uint32_t byte_addr, int write);
} C55xBus;

/* Everything the instructions change. Kept as plain fields: a parallel pair is executed as two instructions on
 * copies of this struct and merged bit by bit (see c55x.c "parallel pairs"). */
typedef struct C55xRegs {
    uint64_t ac[4];                 /* 40-bit accumulators, stored masked to 40 bits */
    uint16_t t[4];
    uint16_t ar[8];
    uint8_t  arh[8];                /* XARn = ARnH(7):ARn(16) [V spru371 2.6] */
    uint16_t sp, ssp;
    uint8_t  sph;                   /* XSP = SPH:SP, XSSP = SPH:SSP */
    uint16_t dp;
    uint8_t  dph;
    uint16_t cdp;
    uint8_t  cdph;
    uint16_t pdp;                   /* 9 bits */
    uint16_t bk03, bk47, bkc;
    uint16_t bsa01, bsa23, bsa45, bsa67, bsac;
    uint16_t brc0, brc1, brs1, csr, rptc;
    uint32_t rsa0, rea0, rsa1, rea1;
    uint16_t st0, st1, st2, st3;
    uint16_t ier0, ifr0, ier1, ifr1, dbier0, dbier1;
    uint16_t ivpd, ivph;
    uint16_t trn0, trn1;
    uint32_t reta;
    uint8_t  cfct;
    uint16_t dbstat;
    uint32_t pc;
    uint8_t  loop_level;            /* active block-repeat loops, 0..2 (part of the "loop context") [inferred] */
    uint8_t  rpt_on;                /* single repeat active for the instruction being repeated */
} C55xRegs;

/* ST0_55 [V spru371 fig 2-16] */
#define ST0_ACOV2   (1u << 15)
#define ST0_ACOV3   (1u << 14)
#define ST0_TC1     (1u << 13)
#define ST0_TC2     (1u << 12)
#define ST0_CARRY   (1u << 11)
#define ST0_ACOV0   (1u << 10)
#define ST0_ACOV1   (1u << 9)
/* ST1_55 */
#define ST1_BRAF    (1u << 15)
#define ST1_CPL     (1u << 14)
#define ST1_XF      (1u << 13)
#define ST1_HM      (1u << 12)
#define ST1_INTM    (1u << 11)
#define ST1_M40     (1u << 10)
#define ST1_SATD    (1u << 9)
#define ST1_SXMD    (1u << 8)
#define ST1_C16     (1u << 7)
#define ST1_FRCT    (1u << 6)
#define ST1_C54CM   (1u << 5)
/* ST2_55 */
#define ST2_ARMS    (1u << 15)
#define ST2_DBGM    (1u << 12)
#define ST2_EALLOW  (1u << 11)
#define ST2_RDM     (1u << 10)
#define ST2_CDPLC   (1u << 8)
/* ST3_55 */
#define ST3_CACLR   (1u << 13)                /* cache clear: set by software, cleared when done */
#define ST3_CAEN    (1u << 14)                /* instruction cache enable */
#define ST3_MPNMC   (1u << 6)                /* 0: the on-chip ROM is in the memory map (the board's part) */
#define ST3_SATA    (1u << 5)
#define ST3_SMUL    (1u << 1)

/* the pointers an address is made from, as a parallel pair found them */
typedef struct C55xPtrs {
    uint16_t t[4], ar[8];
    uint8_t arh[8];
} C55xPtrs;

enum { C55X_PAGES = 0x1000, C55X_PAGE_WORDS = 0x800 };

enum { C55X_OK = 0, C55X_IDLE = 1, C55X_TRAP = -1 };

typedef struct C55x {
    C55xRegs r;
    const C55xBus *bus;
    int stack_mode;                 /* 0 dual fast-return, 1 dual slow, 2 32-bit slow (reset vector bits 29:28) */
    int idle;
    int trace;
    int reference;                  /* run every unit the general, slow way: what the fast paths are compared with */
    uint32_t stop_pc[4];            /* debugging: trap when PC reaches one of these (0 = unused) */
    uint32_t stop_skip[4];          /* ... after this many earlier visits */
    uint32_t watch_lo, watch_hi;     /* debugging: a "WATCH" line for each data write in [lo, hi] (hi 0 = off) */
    uint32_t insn_pc;               /* debugging: PC of the unit being executed (for WATCH lines) */
    uint32_t probe_pc[8];           /* debugging: a "PROBE" trace line with registers when PC reaches one of these */
    uint64_t insns;
    uint64_t effects;               /* memory, MMR-storage and I/O writes and I/O reads so far (c55x_run's loop check) */
    uint64_t pair_mmr;              /* pairs that read a CPU register in memory that their partner writes: see UNIT_ONE */
    uint8_t mmr_a[4], nmmr;         /* ... the registers read in this pair, */
    uint16_t mmr_v[4];              /* and what was read */
    uint64_t spins;                 /* slices that c55x_run cut short in such a loop */
    int mem_private;                /* set by a caller that never changes memory itself between two steps, or that says
                                     * so with the two calls below; else every run checks the decoded code again */
    int yield;                      /* set by a device: end c55x_run's slice, the DSP is waiting for the outside */
    uint32_t irq_taken[32];         /* interrupts entered, per vector: lets a board model a level-triggered line */

    /* per-instruction transient state (not merged) */
    uint32_t npc;
    int branched;
    uint8_t q_mmap, q_port_rd, q_port_wr, q_lr, q_cr, q_any;
    int in_pair;
    int npend;
    struct { uint32_t addr; uint16_t val; uint8_t io; } pend[8];
    int trapped;
    int mul_ovf;                    /* a product reported an overflow (SMUL case) */
    int xpart;                      /* XCCPART false: the next unit runs only its address phase */
    const C55xPtrs *ea_base;        /* in a pair with an address-phase instruction: the pointers before it */
    int ea_xy;                      /* the running half of a fused pair has a dual-operand pointer (no ARMS) */
    unsigned ea_mod;                /* pointers changed by address computations: bits 0-7 ARn, 8 CDP */
    C55xRegs old;                   /* the recompiler's: registers as they were before a pair, only the ones it needs */
    C55xHwe hwe;                    /* the video extensions' own registers */
    /* host pointers to data pages, NULL = not looked up or not memory; page 0 has the MMRs in front and is kept apart */
    uint8_t *rd_page[C55X_PAGES], *wr_page[C55X_PAGES], *rd_page0;
    uint16_t pages_used[C55X_PAGES], wr_used[C55X_PAGES];           /* the ones that are set */
    int npages, nwr;
    uint32_t code_lines_seen;
    uint16_t pages_mpnmc;           /* ST3_MPNMC when they were looked up: it moves the ROM in and out */
    uint8_t brk;                    /* the recompiled block ends after this unit: see c55x_x86.h */
    uint8_t looped;                 /* the last unit went back to the start of a block repeat */
    uint64_t run_end;               /* insns when c55x_run returns */
    void *link;                     /* the recompiled block's jump to the next one that has no target yet */
    int no_jit;                     /* interpret everything */
    uint16_t mmr_mem[0x60];         /* MMR words that are no register (37h: DSP/BIOS keeps the vector number) */
} C55x;

/* one decoded instruction (no execution); used by the interpreter, the tracer and the image scanner */
typedef struct C55xInsn {
    int idx;                        /* index into the opcode table, -1 unknown */
    int id;                         /* operation id (c55x_ops.h), OP_UNIMPL for decoded-but-not-executed */
    int len;                        /* total bytes, extension included */
    int base_len;                   /* bytes before the extension */
    int has_e;                      /* the pattern has a parallel enable bit */
    int xy;                         /* half of a fused pair with a dual-operand pointer: its mode ignores ARMS */
    uint8_t b[8];
    const char *mnem;               /* the syntax as Table 6-1 gives it */
    const char *pattern;
} C55xInsn;

void c55x_init(C55x *s, const C55xBus *bus);
void c55x_reset(C55x *s);                       /* reads the reset vector at IVPD=FFFFh, vector 0 */
void c55x_reset_vec(C55x *s, uint32_t va);      /* the same with the reset vector at byte address va (boot config) */
int  c55x_step(C55x *s);                        /* one instruction or one parallel pair */
int  c55x_run(C55x *s, int max_insns);          /* stops early on IDLE or a trap */
void c55x_code_changed(void);                   /* mem_private: anything may have changed (the ARM loaded code) */
void c55x_pages_changed(C55x *s);               /* the pointers of bus->page are no longer good */
int c55x_page_has_code(uint32_t byte_addr);     /* decoded code in these 4 KB: tell c55x_mem_written of each write */
void c55x_writes_changed(C55x *s);      /* asks again for the pages it writes to, e.g. to mark them dirty once more */
void c55x_mem_written(uint32_t word);           /* mem_private: a device, such as the DSP's DMA, wrote this data word */
void c55x_set_irq(C55x *s, int vector, int level);  /* raise IFR bit of vector 2..23 */

/* decoding without a CPU: bytes from b[0..avail-1]; returns the length or 0 if unknown */
int  c55x_decode(const uint8_t *b, int avail, C55xInsn *out);
int  c55x_disas(const C55xInsn *in, uint32_t pc, char *buf, size_t n);
int  c55x_table_size(void);
int  c55x_table_implemented(void);
int  c55x_table_overlaps(void (*report)(const char *a, const char *b));
const char *c55x_table_mnem(int idx);
int  c55x_table_id(int idx);

/* exposed for tests */
uint16_t c55x_dread(C55x *s, uint32_t a);
void     c55x_dwrite(C55x *s, uint32_t a, uint16_t v);

#endif

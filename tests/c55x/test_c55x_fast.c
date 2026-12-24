/*
 * The fast ways of the C55x core (pairs without copies, host pages, recompiled blocks) against its general way: random programs
 * from every row of the opcode table, random registers and status bits; registers, counts and memory have to be the same.
 * Known: about one program in a million differs when it runs into junk with INTR || XCCPART, an interrupt taken back again.
 *   test_c55x_fast [PROGRAMS [SEED [FIRST]]]       a difference prints its number and seed: 1 SEED NUMBER repeats it
 */
#include "../../src/c55x/c55x.c"

/* data: 128 K words, code: a byte address in it.  Behind them nothing is kept: reads give a number made of the address, writes
 * are only summed up.  (The memory was repeated there once: a program that wrote on itself through such an address looked
 * like a fault of the core, which knows code by its address.) */
enum { WORDS = 0x20000, CODE = 0x30000 };
typedef struct { uint8_t m[WORDS * 2]; uint16_t io[256]; int traps; uint32_t far; } Mem;
static Mem ma, mb, m0;
static C55x a, b;
static uint64_t rnd_state = 1;

static uint32_t rnd32(void)
{
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 7;
    rnd_state ^= rnd_state << 17;
    return (uint32_t)(rnd_state >> 16);
}
static uint32_t below(uint32_t n) { return rnd32() % n; }

static uint16_t dr(void *o, uint32_t w)
{
    uint8_t *p = ((Mem *)o)->m + w * 2;
    return w < WORDS ? (uint16_t)(p[0] | p[1] << 8) : (uint16_t)(w * 0x9E3779B1u >> 13);
}
static uint8_t pf(void *o, uint32_t x) { uint16_t v = dr(o, x >> 1); return x & 1 ? (uint8_t)v : v >> 8; }
static void dw(void *o, uint32_t w, uint16_t v)
{
    Mem *m = o;
    if (w < WORDS) {
        m->m[w * 2] = (uint8_t)v;
        m->m[w * 2 + 1] = v >> 8;
    } else {
        m->far = (m->far ^ w ^ (uint32_t)v << 16) * 0x01000193u;
    }
}
static uint16_t ir(void *o, uint16_t x) { return ((Mem *)o)->io[x & 255]++; }      /* a device: reading changes it */
static void iw(void *o, uint16_t x, uint16_t v)
{
    ((Mem *)o)->io[x & 255] = v;
    c55x_set_irq(o == &ma ? &a : &b, 2 + (v & 15), 1);
}
static void tr(void *o, uint32_t pc, const uint8_t *x, int n, const char *why) { (void)pc; (void)x; (void)n; (void)why; ((Mem *)o)->traps++; }
static uint8_t *pg(void *o, uint32_t x, int write)
{
    (void)write;
    return x >= WORDS * 2 || (x >> 12) % 7 == 5 ? NULL : ((Mem *)o)->m + x;     /* some pages are no memory */
}
static const C55xBus ba = { &ma, pf, dr, dw, ir, iw, tr, NULL, pg }, bb = { &mb, pf, dr, dw, ir, iw, tr, NULL, pg };

static int row_ok(int id, int calm)
{
    switch (id) {
    case OP_UNIMPL: case OP_IDLE: case OP_INTR: case OP_TRAP: case OP_RPTCC: case OP_RETI: return 0;
    case OP_B_L7: case OP_B_L16: case OP_B_P24: case OP_B_AC: case OP_CALL_L16: case OP_CALL_P24: case OP_CALL_AC:
    case OP_CALLCC_L16: case OP_CALLCC_P24: case OP_RET: case OP_RETCC: case OP_BCC_P24: case OP_RPT_K16: case OP_BCC_L16:
    case OP_BCC_ARN: return !calm && below(8) == 0;
    default: return 1;
    }
}

/* one instruction with random fields; second: the later half of a pair.  Returns its length */
static int put_insn(uint8_t *p, int row, int second)
{
    int n = 0, bits = 0, v = 0;
    for (const char *c = c55x_optab[row].pattern; *c; c++) {
        if (*c == ' ') {
            continue;
        }
        int bit = *c == '0' ? 0 : *c == '1' ? 1 : *c == 'E' && bits == 7 ? second : (int)(rnd32() & 1);
        v = v << 1 | bit;
        if (++bits % 8 == 0) {
            p[n++] = (uint8_t)v;
            v = 0;
        }
    }
    C55xInsn in;
    for (int i = 0; i < 4; i++) {
        p[n + i] = (uint8_t)rnd32();
    }
    int l = c55x_decode(p, n + 4, &in);         /* the extension, and rows that share their bits */
    return l && in.id != OP_FUSED ? l : 0;
}

static int has_e(int row) { return strchr(c55x_optab[row].pattern, 'E') == c55x_optab[row].pattern + 7; }

static int random_row(int calm)
{
    int r;
    do {
        r = (int)below((uint32_t)c55x_optab_n);
    } while (!row_ok(c55x_optab[r].id, calm));
    return r;
}

/* pairs: also parallel ones; then no pointer goes to words 0-5Fh, see the comment at UNIT_ONE in c55x.c */
static int make_program(uint8_t *p, int units, int calm, int pairs)
{
    int n = 0;
    while (units-- > 0) {
        int kind = pairs ? (int)below(16) : 8 + (int)below(8);
        if (kind == 0) {                        /* a fused pair */
            uint8_t w[8], h1[12], h2[12];
            int l1, l2, l;
            for (int i = 0; i < 8; i++) {
                w[i] = (uint8_t)rnd32();
            }
            w[0] = 0x88 | (w[0] & 7);
            l = c55x_unfuse(w, 8, h1, &l1, h2, &l2);
            if (l) {
                memcpy(p + n, w, l);
                n += l;
            }
            continue;
        }
        int r = random_row(calm), l = put_insn(p + n, r, 0);
        if (!l) {
            continue;
        }
        n += l;
        if (kind < 8) {                         /* in parallel: a condition, or another instruction */
            if (kind < 3) {
                p[n++] = 0x9E;
                p[n++] = (uint8_t)rnd32();
            } else {
                do {
                    r = random_row(calm);
                } while (!has_e(r));
                n += put_insn(p + n, r, 1);
            }
        } else if (kind == 8) {                 /* a loop over the next few bytes */
            p[n++] = 0x4C;
            p[n++] = (uint8_t)below(6);         /* RPT #k8 */
        }
    }
    for (int i = 0; i < 16; i++) {
        p[n++] = 0x20;                          /* NOP */
    }
    return n;
}

static void random_state(C55x *s, int low)              /* low: pointers may lead to the CPU's registers in memory */
{
    C55xRegs *r = &s->r;
    static const uint64_t edge[8] = { 0, 1, 0x7FFFFFFF, 0x80000000, 0xFF80000000, 0x7FFFFFFFFF, 0x8000000000, 0xFFFFFFFFFF };
    for (int i = 0; i < 4; i++) {
        uint64_t v = ((uint64_t)rnd32() << 32 | rnd32()) & M40MASK;
        r->ac[i] = below(4) ? below(2) ? v : m40((int32_t)v) : edge[below(8)];
        r->t[i] = (uint16_t)(below(3) ? below(2) ? below(20) : rnd32() : 0x8000 - below(2));
    }
    for (int i = 0; i < 8; i++) {
        r->ar[i] = (uint16_t)(below(3) || !low ? 0x200 + below(0xF000) : below(64));
        r->arh[i] = (uint8_t)below(3);
    }
    r->cdp = (uint16_t)(rnd32() | 0x100), r->cdph = (uint8_t)below(2);
    r->sp = (uint16_t)(0x1000 + below(0x4000)), r->ssp = (uint16_t)(0x6000 + below(0x1000)), r->sph = (uint8_t)below(2);
    r->dp = (uint16_t)(rnd32() | 0x200), r->dph = (uint8_t)below(2), r->pdp = below(512);
    r->bk03 = (uint16_t)(below(4) ? below(100) : 0), r->bk47 = (uint16_t)below(3000), r->bkc = (uint16_t)below(60);
    r->bsa01 = (uint16_t)rnd32(), r->bsa23 = (uint16_t)rnd32(), r->bsa45 = (uint16_t)rnd32(), r->bsa67 = (uint16_t)rnd32();
    r->bsac = (uint16_t)rnd32();
    r->brc0 = (uint16_t)below(4), r->brc1 = r->brs1 = (uint16_t)below(4), r->csr = (uint16_t)below(8);
    r->st0 = (uint16_t)(rnd32() & 0xFE00);
    r->st1 = (uint16_t)((below(4) ? ST1_SXMD : 0) | (below(3) ? 0 : ST1_M40) | (below(3) ? 0 : ST1_SATD) |
                        (below(3) ? 0 : ST1_FRCT) | (below(4) ? 0 : ST1_C54CM) | (below(2) ? ST1_CPL : 0) | (below(4) ? ST1_INTM : 0));
    r->st2 = (uint16_t)((below(2) ? ST2_ARMS : 0) | (below(4) ? 0 : ST2_RDM) | (below(3) ? 0 : rnd32() & 0x1FF));
    r->st3 = (uint16_t)((below(4) ? 0 : ST3_SATA) | (below(4) ? 0 : ST3_SMUL));
    r->ier0 = (uint16_t)rnd32(), r->ivpd = 0x0100, r->ivph = 0x0100;
    r->pc = CODE;
}

/* effects: one too many only makes a waiting loop run on; one too few would end a loop that does something */
static const char *differs(void)
{
    static char t[80];
    const uint8_t *x = (const uint8_t *)&a.r, *y = (const uint8_t *)&b.r;
    for (size_t i = 0; i < sizeof(a.r); i++) {
        if (x[i] != y[i]) {
            size_t ar = offsetof(C55xRegs, ar);
            snprintf(t, sizeof(t), "register byte %zu (%s)", i, i < 32 ? "ACx" : i < ar ? "Tx" : i < ar + 16 ? "ARx" :
                     i < offsetof(C55xRegs, st0) ? "pointers, loops" : i < offsetof(C55xRegs, ier0) ? "STx" : "others");
            return t;
        }
    }
    return a.insns != b.insns ? "instruction count" : a.effects > b.effects ? "effects" : ma.far != mb.far ? "writes behind the memory" : ma.traps != mb.traps ? "traps" :
           a.stack_mode != b.stack_mode || memcmp(a.mmr_mem, b.mmr_mem, sizeof(a.mmr_mem)) ? "MMR storage" :
           memcmp(ma.io, mb.io, sizeof(ma.io)) ? "I/O" : memcmp(ma.m, mb.m, sizeof(ma.m)) ? "memory" : NULL;
}

static void listing(int n)
{
    for (uint32_t p = CODE; p < CODE + (uint32_t)n;) {
        C55xInsn in;
        char t[200];
        int l = fetch_decode(&a, p, &in);
        c55x_disas(&in, p, t, sizeof(t));
        printf("  %s\n", t);
        p += l ? l : 1;
    }
}

static int in_registers(uint16_t sp, uint8_t h) { return !h && (uint16_t)(sp + 0x80) < 0x180; }

/* the program from the same start both ways; how: 0 recompiled, 1 the fast interpreter */
static int slices = 3;
static const char *both(int how, int insns)
{
    static C55xRegs start;
#ifdef C55X_X86
    memset(jit.heat, 0, sizeof(jit.heat));
#endif
    memcpy(&ma, &m0, sizeof(ma));
    memcpy(&mb, &m0, sizeof(mb));
    start = a.r;
    int mode = a.stack_mode;
    c55x_init(&a, &ba);
    c55x_init(&b, &bb);
    a.r = b.r = start;
    a.stack_mode = b.stack_mode = mode;
    a.reference = 1;
    b.no_jit = how;
    a.mem_private = b.mem_private = 1;
    const char *d = NULL;
    for (int k = 0; k < slices && !d; k++) {    /* some more slices from where it stands */
        int x, y;
        c55x_code_changed();                    /* the decoded units are shared by the two cores, but a program that writes on
                                                 * itself makes their memories differ */
        x = c55x_run(&a, insns);
        c55x_code_changed();
        y = c55x_run(&b, insns);
        if (a.pair_mmr || in_registers(a.r.sp, a.r.sph) || in_registers(b.r.sp, b.r.sph) || in_registers(a.r.ssp, a.r.sph)) {
            return NULL;                        /* the known limits: see UNIT_ONE, and a stack that lies in the CPU's own
                                                 * registers, where a push may hit SP itself */
        }
        d = x != y ? "result" : differs();
    }
    return d;
}

static const char *both_once(int how, int insns)
{
    slices = 1;
    const char *d = both(how, insns);
    slices = 3;
    return d;
}

static int run_programs(int first, int count, uint64_t seed)
{
    int bad = 0;
    for (int k = first; k < first + count && bad < 5; k++) {
        rnd_state = seed * 0x9E3779B97F4A7C15u + (uint64_t)k * 0xD1B54A32D192ED03u + 1;
        uint8_t code[2048];
        int units = k % 4 ? 1 + (int)below(3) : 4 + (int)below(20), calm = k % 8 != 0, pairs = k % 3 != 0;
        int n = make_program(code, units, calm, pairs);
        for (int i = 0; i < n; i++) {
            m0.m[(CODE + i) ^ 1] = code[i];
        }
        random_state(&a, !pairs);
        a.stack_mode = (int)below(3);
#ifdef C55X_X86
        jit_cold = k % 5 == 4 ? 2 : 0;          /* mostly blocks from the start, or loops that change over on the way */
#endif
        for (int how = 0; how < 2; how++) {
            C55xRegs start = a.r;
            const char *d = both(how, units + 8 + (int)(k % 5) * 20);
            a.r = start;
            if (d) {
                printf("program %d of seed %llu, %s: %s differs, pc %06x and %06x, ST %04x %04x %04x\n", k, (unsigned long long)seed,
                       how ? "interpreter" : "recompiled", d, ma.traps ? 0 : a.r.pc, b.r.pc, start.st1, start.st2, start.st3);
                listing(n - 16);
                for (int x = 1; x < 400; x++) {         /* where: the first count after which they are apart */
                    C55xRegs keep = a.r;
                    a.r = start;
                    const char *e = both_once(how, x);
                    if (e) {
                        printf("  apart after %d: %s; pc %06x and %06x\n", x, e, a.r.pc, b.r.pc);
                        for (int i = 0; i < 4; i++) {
                            printf("  AC%d %010llx %010llx (%010llx)  T%d %04x %04x (%04x)\n", i, (unsigned long long)a.r.ac[i],
                                   (unsigned long long)b.r.ac[i], (unsigned long long)start.ac[i], i, a.r.t[i], b.r.t[i], start.t[i]);
                        }
                        for (int i = 0; i < 8; i++) {
                            printf("  AR%d %02x%04x %02x%04x (%02x%04x)", i, a.r.arh[i], a.r.ar[i], b.r.arh[i], b.r.ar[i], start.arh[i], start.ar[i]);
                        }
                        printf("\n  bytes from DP on:");
                        for (size_t i = offsetof(C55xRegs, sp); i < offsetof(C55xRegs, st0); i++) {
                            uint8_t p = ((uint8_t *)&a.r)[i], q = ((uint8_t *)&b.r)[i];
                            if (p != q) {
                                printf(" %zu: %02x %02x (%02x)", i, p, q, ((uint8_t *)&start)[i]);
                            }
                        }
                        printf("\n  ST0 %04x %04x (%04x) ST1 %04x %04x insns %d %d effects %d %d\n", a.r.st0, b.r.st0, start.st0, a.r.st1, b.r.st1,
                               (int)a.insns, (int)b.insns, (int)a.effects, (int)b.effects);
                        break;
                    }
                    a.r = keep;
                }
                bad++;
                break;
            }
        }
    }
    return bad;
}

/* What the random programs have found, one unit each; the last bytes are NOPs */
static int run_regressions(void)
{
    static const struct { const char *name; uint8_t code[8]; uint16_t st1; uint64_t ac0; } t[] = {
        /* ADD AC0 << #0,AC3 with SATD and without SXMD: FFFFFFFFh is saturated to 7FFFFFFFh first, so there is no CARRY */
        { "sat_of_shift_by_0", { 0x10, 0xC3, 0x40, 0x20, 0x20, 0x20, 0x20, 0x20 }, ST1_SATD, 0xFFFFFFFF },
        /* MOV *CDP,CSR || AMOV XAR1,XCDP: the address of the first half comes from the CDP that the interpreter uses */
        { "cdp_moved_by_partner", { 0xDC, 0x71, 0x83, 0x15, 0x91, 0x79, 0x20, 0x20 }, ST1_SXMD, 0 },
        /* BCC 030020h, AR5 != #0 || AMOV T0,AR5: the branch sees the AR5 just loaded */
        { "branch_on_partners_pointer", { 0x68, 0x1D, 0x03, 0x00, 0x20, 0x15, 0x4D, 0xD1 }, ST1_SXMD, 0 },
    };
    int bad = 0;
    for (size_t k = 0; k < sizeof(t) / sizeof(t[0]); k++) {
        for (int how = 0; how < 2; how++) {
            for (int i = 0; i < 128; i++) {
                m0.m[(CODE + i) ^ 1] = i < 8 ? t[k].code[i] : 0x20;
            }
            rnd_state = 5;
            random_state(&a, 0);
            a.stack_mode = 0;
            a.r.ac[0] = t[k].ac0;
            a.r.ac[3] = 0x7FFFFFFF;
            a.r.st0 = 0;
            a.r.st1 = t[k].st1;
            a.r.st2 = 0;
            a.r.st3 = 0;
            a.r.ar[1] = 0x4CF6, a.r.arh[1] = 0;
            a.r.ar[5] = 0x300, a.r.t[0] = 0;
            const char *d = both_once(how, 60);     /* more units than a block has, or it is not recompiled */
            if (d) {
                printf("regression %s, %s: %s differs\n", t[k].name, how ? "interpreter" : "recompiled", d);
                bad++;
            }
        }
    }
    return bad;
}

/* ra2_dsp_cold_code: a block was made of all code at its first run.  That takes far longer than interpreting it, so the
 * starting DSP program of the 9500 fell behind the ARM's messages and gave up ("no MSG frame available"), in 3 boots of
 * 10.  Code that runs once is interpreted, a loop still becomes blocks */
static int run_cold_code(void)
{
    int bad = 0;
#ifdef C55X_X86
    int was = jit_cold;
    jit_cold = 16;
    for (int loop = 0; loop < 2; loop++) {
        memset(m0.m, 0, sizeof(m0.m));
        for (int i = 0; i < 4096; i++) {
            m0.m[(CODE + i) ^ 1] = 0x20;                /* NOPs */
        }
        if (loop) {                                     /* ADD #1,AC0 so that no round is like the last; B back to it */
            static const uint8_t t[] = { 0x40, 0x10, 0x4A, 0x7C };
            for (int i = 0; i < 4; i++) {
                m0.m[(CODE + i) ^ 1] = t[i];
            }
        }
        rnd_state = 5;
        random_state(&a, 0);
        a.stack_mode = 0;
        a.r.st0 = a.r.st1 = a.r.st2 = a.r.st3 = 0;
        uint64_t made = jit.made;
        const char *d = both_once(0, 2000);
        made = jit.made - made;
        if (d || (loop ? !made : made)) {
            printf("regression ra2_dsp_cold_code, %s: %s, %d blocks made\n", loop ? "a loop" : "code that runs once", d ? d : "same", (int)made);
            bad++;
        }
    }
    jit_cold = was;
#endif
    return bad;
}

/* deps(): nothing may be missing from the sets.  An instruction runs twice from states that differ in one register: when
 * another register or memory comes out different, it has to be in rd or ard; what changes at all has to be in wr or awr */
static uint32_t changed(const C55xRegs *x, const C55xRegs *y)
{
    uint32_t m = 0, st = x->st0 ^ y->st0;
    for (int i = 0; i < 4; i++) {
        m |= x->ac[i] != y->ac[i] ? 1u << i : 0;
        m |= x->t[i] != y->t[i] ? 16u << i : 0;
    }
    for (int i = 0; i < 8; i++) {
        m |= x->ar[i] != y->ar[i] || x->arh[i] != y->arh[i] ? 256u << i : 0;
    }
    m |= x->cdp != y->cdp || x->cdph != y->cdph ? D_CDP : 0;
    m |= x->sp != y->sp || x->ssp != y->ssp || x->sph != y->sph ? D_SP : 0;
    m |= x->dp != y->dp || x->dph != y->dph ? D_DP : 0;
    m |= (st & ST0_TC1 ? D_TC1 : 0) | (st & ST0_TC2 ? D_TC2 : 0) | (st & ST0_CARRY ? D_CY : 0);
    for (int i = 0; i < 4; i++) {
        m |= st & acov_bit[i] ? D_OV0 << i : 0;
    }
    m |= x->bk03 != y->bk03 || x->bk47 != y->bk47 || x->bkc != y->bkc || x->brc0 != y->brc0 || x->brc1 != y->brc1 ||
         x->csr != y->csr || x->trn0 != y->trn0 || x->trn1 != y->trn1 || x->pdp != y->pdp || x->brs1 != y->brs1 ? D_MISC : 0;
    m |= x->loop_level != y->loop_level || x->rpt_on != y->rpt_on || x->rptc != y->rptc ? D_CTL : 0;
    return m;
}

static void poke(C55xRegs *r, int bit)
{
    uint16_t v = (uint16_t)rnd32();
    if (bit < 4) {
        r->ac[bit] = ((uint64_t)rnd32() << 32 | rnd32()) & M40MASK;
    } else if (bit < 8) {
        r->t[bit - 4] = below(2) ? v : v & 15;
    } else if (bit < 16) {
        r->ar[bit - 8] = (uint16_t)(0x200 + v % 0xF000);
    } else if (bit == 16) {
        r->cdp = v;
    } else if (bit == 17) {
        r->sp = (uint16_t)(0x1000 + v % 0x4000);
    } else {
        r->st0 ^= bit == 18 ? ST0_TC1 : bit == 19 ? ST0_TC2 : bit == 20 ? ST0_CARRY : acov_bit[(bit - 21) & 3];
    }
}

static int check_deps(int count)
{
    int bad = 0, known = 0;
    for (int k = 0; k < count && bad < 8; k++) {
        rnd_state = 77 + (uint64_t)k * 0xD1B54A32D192ED03u;
        int row = random_row(1);
        uint8_t code[16];
        C55xInsn in;
        Deps d;
        int l = put_insn(code, row, 0);
        if (!l || !c55x_decode(code, l, &in) || !deps(&in, &d)) {
            continue;
        }
        known++;
        random_state(&a, 1);
        a.r.st2 &= (uint16_t)~0x1FF;
        for (int i = 0; i < 8; i++) {
            a.r.ar[i] |= 0x200;                 /* not the CPU's own registers */
        }
        a.r.dp |= 0x200;
        a.r.st1 |= ST1_CPL;                     /* and @dma from SP, as DP + a 7-bit offset could still end below 60h */
        C55xRegs s1 = a.r, s2;
        int bit = (int)below(25);
        s2 = s1;
        poke(&s2, bit);
        C55xRegs *start[2] = { &s1, &s2 }, end[2];
        uint32_t wr = d.wr | d.awr, rd = d.rd | d.ard, ch[2];
        struct { uint32_t addr; uint16_t val; uint8_t io; } w[2][8];
        int nw[2], tn[2];
        memset(w, 0, sizeof(w));
        for (int i = 0; i < 2; i++) {
            memcpy(&ma, &m0, 4096);
            ma.traps = 0;
            memset(ma.io, 0, sizeof(ma.io));
            c55x_init(&a, &ba);
            a.reference = 1;
            a.r = *start[i];
            a.stack_mode = 1;
            a.in_pair = 1;                      /* the writes are only listed */
            use_qualifiers(&a, 0x80);
            a.npc = CODE + 8;
            exec(&a, &in, CODE, CODE + 8);
            end[i] = a.r;
            nw[i] = a.npend;
            tn[i] = ma.traps;
            for (int j = 0; j < a.npend; j++) {
                w[i][j].addr = a.pend[j].addr, w[i][j].val = a.pend[j].val, w[i][j].io = a.pend[j].io;
            }
            ch[i] = changed(start[i], &end[i]);
        }
        if (tn[0] || tn[1] || (d.load && ma.io[0])) {
            continue;
        }
        uint32_t sees = (changed(&end[0], &end[1]) & ~(1u << bit)) | (nw[0] != nw[1] || memcmp(w[0], w[1], sizeof(w[0])));
        /* its own register: a result that is not just the old value kept */
        const char *why = (ch[0] | ch[1]) & ~wr ? "writes" : sees && !(rd >> bit & 1) ? "reads" : (nw[0] && !d.store) ? "stores" : NULL;
        if (why) {
            char t[200];
            c55x_disas(&in, 0, t, sizeof(t));
            printf("deps: %s more than it says: %s; changed %08x, wr %08x, rd %08x, poked %d\n", why, t, ch[0] | ch[1], wr, rd, bit);
            bad++;
        }
    }
    printf("deps: %d instructions compared, %d wrong\n", known, bad);
    return bad;
}

int main(int argc, char **argv)
{
    int count = argc > 1 ? atoi(argv[1]) : 60000;
    uint64_t seed = argc > 2 ? strtoull(argv[2], NULL, 0) : 1;
    rnd_state = 42;
    for (int i = 0; i < WORDS * 2; i++) {
        m0.m[i] = (uint8_t)(rnd32() >> 8);
    }
    c55x_init(&a, &ba);
    int bad = (argc > 3 ? 0 : run_regressions() + run_cold_code() + check_deps(300000)) + run_programs(argc > 3 ? atoi(argv[3]) : 0, count, seed);
#ifdef C55X_X86
    printf("%llu blocks recompiled\n", (unsigned long long)jit.made);
#endif
    printf("%d programs, %d different\n", count, bad);
    return bad != 0;
}

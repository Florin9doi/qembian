/* xb_a64_emit.c: lowers one lifted block (xi) to arm64 code, the PLAIN configuration of hosted-arm64 P3a (plan 10):
 * straight-line blocks with forward skips, NZCV computed for every flag-setting op, every exit through the dispatcher
 * with a stop check, an access check before every guest memory access, a fault table entry for every host access.
 * Design (temporaries, flags, checks, fault contract): a64/README.md. Original work for qembian. */
#include "xb_a64.h"
#include "xb_a64_enc.h"

#define NREG 8u				/* temporaries in x0-x7; x8, x16, x17 are per-op scratch */
#define KERNEL_BIT 31u
#define EXC_DATA_EDGE 0xfdu	/* a stub's kind: XG_EXC_DATA of an access that may cross 0xC0000000; the stub reports
				   max(address, 0xC0000000), the first missing byte (data word bit 29 for the shared stub) */
#define EXC_RECHECK 0xfeu		/* a stub's kind: leave with XB_EXIT_RECHECK (XB_OPT_CHECKS), not a fault */		/* guest addresses >= 0xC0000000 (bits 31 and 30 set) are the kernel's (plan 3.4) */

enum { L_NONE = 0, L_REG, L_PIN, L_SLOT, L_CONST, L_COND };
enum {
	F_INFLAGS = 1,		/* an NZCV value that lives in the host flags until materialized */
	F_ACROSS = 2,		/* live across a call: its home is a spill slot */
	F_ALIAS = 4,		/* a GET of r0-r14 read straight from the pinned register */
	F_COALESCE = 8,		/* computed straight into the pinned register its only use (SET rN) writes */
	F_W64 = 16,
	F_GADDR = 32		/* XB_OPT_RELOC: an L_CONST that is a module-relative guest address (XI_CONST_GADDR): built
				   only by rmov (never an immediate operand, never folded with another value) */
};

typedef struct tinfo {
	uint8_t loc, reg, flags, pin;	/* pin: guest register of L_PIN / F_COALESCE */
	uint16_t uses, last, def, slot;
	uint64_t cval;				/* L_CONST value; L_COND condition */
} tinfo;

typedef struct fixup { uint32_t pos; uint16_t label; uint16_t kind; } fixup;	/* kind 0 imm19, 1 imm26 */
typedef struct stub { uint32_t pos; uint16_t insn; uint8_t exc, areg; uint8_t tb; uint8_t pad[3]; uint32_t at; } stub;
/* P3b: an exit whose out-of-line part is emitted after the body (positions are instruction indexes) */
typedef struct xstub {
	uint32_t site;		/* EXIT: the link `b`; IC: the inline `ldr x17, slot` */
	uint32_t cb;		/* EXIT: the backward stop check's cbnz (or ~0); IC: the stop check's cbnz */
	uint32_t miss, adr;	/* IC: the cbnz to the miss path, the adr of the slot */
	uint32_t key;		/* EXIT: target | Thumb */
	uint16_t insn;
	uint8_t kind, back;
} xstub;

/* XB_OPT_RSTACK: a call's landing (an exit to its return address), emitted after the body; the push's adr points at it */
typedef struct land { uint32_t adr, mode; } land;	/* the push's adr (inline) or bl (mode 1: the region routine) */
#define RS_PUSH_AT 8u	/* XB_OPT_RSTACK: the push routine's offset in the region stubs (after the link trampoline) */

_Static_assert(sizeof(tinfo) <= 32 && sizeof(fixup) + 2 * sizeof(stub) + 2 * sizeof(xstub) + sizeof(land) + 1 <= 128,
               "XB_A64_WORK_BYTES (xb_a64.h) must cover the emitter's arena");

typedef struct em {
	const xi_block *b;
	uint32_t *code;
	uint32_t n, max;
	int full;
	xb_status err;
	xb_out *out;
	tinfo *t;
	fixup *fix;
	uint32_t nfix, maxfix;
	stub *st;
	uint32_t nst, maxst;
	uint8_t owner_used[NREG];
	uint8_t slot_used[XR_SPILL_SLOTS];
	uint32_t busy;				/* registers taken as scratch in the current op */
	int hf_guest;				/* host NZCV = the committed guest NZCV */
	xi_temp hf_temp;			/* the temp whose value the host NZCV holds (0 = none known) */
	int saved;					/* the committed guest NZCV is in xr_thread.nzcv_save */
	uint32_t cur;
	uint32_t opts;				/* XB_OPT_* (P3b) */
	xstub *xs;
	uint32_t nxs, maxxs;
	int skip_next;				/* the op after an svc exit (its constant exit) is not emitted */
	uint8_t cat;				/* xb_size_cat of the instructions being emitted (xb_out.stats) */
	/* XB_OPT_COMPACT: the alignment check already made for this instruction (insn, base temp, offset, size) */
	int al_valid;
	uint16_t al_insn;
	xi_temp al_base;
	int32_t al_off;
	uint32_t al_size;
	uint32_t ic_stop;			/* the block's shared inline-cache stop exit (instruction index; ~0 = none yet) */
	uint8_t *dead;				/* per op: DEAD_OP (XB_OPT_FLAGS: a SET NZCV nothing reads, not emitted),
						   CSEL_SKIP (XB_OPT_CSEL) */
	/* XB_OPT_CHECKS: the active group of accesses whose kernel check was made at its first one */
	int grp_valid;
	xi_temp grp_base;
	uint32_t grp_last;
	uint32_t sz[XB_SZ_COUNT];
	int acc_gview;				/* XB_OPT_GBASE: the address register of the current access holds the 32-bit guest
						   address: the access is [x8, wA, uxtw] (else [xA, #off]: a host address) */
	/* XB_OPT_GBASE + XB_OPT_CHECKS: the active group's host base (x8 + uxtw(base + gh_lo), in x0-x7 for the group's
	 * ops; 0xff = none): its members are [xH, #off - gh_lo] */
	uint8_t gh_reg;
	int32_t gh_lo;
	land *ld;				/* XB_OPT_RSTACK: the calls' landings */
	uint32_t nld, maxld;
	/* XB_OPT_CSEL: inside a conditional skip emitted without its branch (its label, the instruction's condition) */
	int csel_on;
	uint32_t csel_label, csel_cond;
} em;
#define DEAD_OP 1u	/* em.dead[]: the op is not emitted (XB_OPT_FLAGS) */
#define CSEL_SKIP 2u	/* em.dead[] of a BRANCH_IFNOT: its skip may become a csel (XB_OPT_CSEL) */

/* ------------------------------------------------------------------ output */

static void put(em *e, uint32_t w)
{
	if (e->n < e->max) {
		e->code[e->n++] = w;
		e->sz[e->cat]++;
	} else
		e->full = 1;
}

/* the size category of what follows (xb_out.stats); returns the previous one */
static uint8_t cat(em *e, uint32_t c)
{
	uint8_t o = e->cat;
	e->cat = (uint8_t)c;
	return o;
}

static void patch(em *e, uint32_t at, uint32_t w)
{
	if (at < e->n)
		e->code[at] = w;
}

/* the address instruction n of the block will run at (xb_out.code_va: a block emitted again elsewhere) */
static const uint8_t *va(const em *e, uint32_t n)
{
	return (e->out->code_va ? e->out->code_va : e->out->code) + 4u * n;
}

static void fail(em *e, xb_status s)
{
	if (e->err == XB_OK)
		e->err = s;
}

static void movimm(em *e, uint32_t r, uint64_t v, int sf)
{
	if (!sf)
		v &= 0xffffffffu;
	if (v == 0) {
		put(e, xa_mov(sf, r, XA_ZR));
		return;
	}
	uint32_t pieces = sf ? 4 : 2;
	uint64_t full = sf ? ~(uint64_t)0 : 0xffffffffu;
	uint32_t nz = 0, nones = 0;
	for (uint32_t i = 0; i < pieces; i++) {
		uint32_t p = (uint32_t)(v >> (16 * i)) & 0xffffu;
		nz += p != 0;
		nones += p != 0xffffu;
	}
	if (nones <= 1) {		/* MOVN: all pieces 0xffff but at most one */
		uint32_t hw = 0;
		for (uint32_t i = 0; i < pieces; i++)
			if (((v >> (16 * i)) & 0xffffu) != 0xffffu)
				hw = i;
		put(e, xa_movw(sf, 0, r, (uint32_t)(~v >> (16 * hw)) & 0xffffu, hw));
		return;
	}
	if (nz > 1) {
		int32_t f = xa_bitmask(v & full, sf);
		if (f >= 0) {
			put(e, xa_log_i(sf, 1, r, XA_ZR, (uint32_t)f));
			return;
		}
	}
	int first = 1;
	for (uint32_t i = 0; i < pieces; i++) {
		uint32_t p = (uint32_t)(v >> (16 * i)) & 0xffffu;
		if (!p)
			continue;
		put(e, xa_movw(sf, first ? 2 : 3, r, p, i));
		first = 0;
	}
}

/* P4b, XB_OPT_RELOC: a guest address derived from the block's own address, in its fixed relocatable form (movz + movk,
 * whatever the value: the layout never depends on where the module is) and listed in xb_out.relocs. Without the option
 * the shortest form (movimm) */
static void add_reloc(em *e, uint32_t form)
{
	xb_out *out = e->out;
	if (!out->relocs)
		return;		/* emitted again (lazy metadata): the same code, nothing to record */
	if (out->nrelocs >= out->max_relocs) {
		e->full = 1;
		return;
	}
	xb_reloc r = { e->n * 4u, (uint8_t)form, XB_RELOC_CODE, 0 };
	out->relocs[out->nrelocs++] = r;
}

static void rmov(em *e, uint32_t r, uint32_t v)
{
	if (!(e->opts & XB_OPT_RELOC)) {
		movimm(e, r, v, 0);
		return;
	}
	add_reloc(e, XB_RELOC_MOVW);
	put(e, xa_movw(0, 2, r, v & 0xffffu, 0));
	put(e, xa_movw(0, 3, r, v >> 16, 1));
}

/* a data word holding a guest address (a stub's target or instruction) */
static void rword(em *e, uint32_t v)
{
	if (e->opts & XB_OPT_RELOC)
		add_reloc(e, XB_RELOC_WORD);
	put(e, v);
}

/* ------------------------------------------------------------------ registers */

static uint32_t pinreg(uint32_t r) { return (uint32_t)XB_GUEST_REG(r); }

static uint32_t scratch(em *e)
{
	static const uint8_t order[] = { 16, 17, 8, 0, 1, 2, 3, 4, 5, 6, 7 };
	for (uint32_t i = 0; i < sizeof order; i++) {
		uint32_t r = order[i];
		if (e->busy & (1u << r))
			continue;
		if (r == XB_REG_GBASE && (e->opts & XB_OPT_GBASE))
			continue;	/* the guest view's base */
		if (r < NREG && e->owner_used[r])
			continue;
		e->busy |= 1u << r;
		return r;
	}
	fail(e, XB_TOO_MANY_TEMPS);
	return 16;
}

static int alloc_slot(em *e)
{
	for (uint32_t s = 0; s < XR_SPILL_SLOTS; s++)
		if (!e->slot_used[s]) {
			e->slot_used[s] = 1;
			return (int)s;
		}
	fail(e, XB_TOO_MANY_TEMPS);
	return 0;
}

/* give temp x a home (a register or a slot) */
static void home(em *e, xi_temp x)
{
	tinfo *t = &e->t[x];
	if (!(t->flags & F_ACROSS))
		for (uint32_t r = 0; r < NREG; r++)
			if (!e->owner_used[r] && !(e->busy & (1u << r))) {
				e->owner_used[r] = 1;
				t->loc = L_REG;
				t->reg = (uint8_t)r;
				return;
			}
	t->loc = L_SLOT;
	t->slot = (uint16_t)alloc_slot(e);
}

static void release(em *e, xi_temp x)
{
	tinfo *t = &e->t[x];
	if (t->loc == L_REG)
		e->owner_used[t->reg] = 0;
	else if (t->loc == L_SLOT)
		e->slot_used[t->slot] = 0;
	t->loc = L_NONE;
}

static uint32_t slot_off(uint32_t s) { return XR_OFF_SPILL + 8u * s; }

/* the register to compute temp x into: its own, its pinned one, a scratch (slot: stored by dst_end), or zr (unused) */
static uint32_t dst_begin(em *e, xi_temp x, uint32_t avoid)
{
	tinfo *t = &e->t[x];
	uint32_t r;
	if (t->loc == L_REG)
		r = t->reg;
	else if (t->loc == L_PIN)
		r = pinreg(t->pin);
	else if (t->loc == L_NONE)
		return XA_ZR;
	else
		r = scratch(e);
	if (avoid & (1u << r))
		r = scratch(e);
	return r;
}

static void dst_end(em *e, xi_temp x, uint32_t r)
{
	tinfo *t = &e->t[x];
	int sf = (t->flags & F_W64) != 0;
	if (t->loc == L_SLOT) {
		uint8_t oc = cat(e, XB_SZ_SPILL);
		put(e, xa_ldst(sf ? XA_STRX : XA_STRW, r, XB_REG_THREAD, slot_off(t->slot)));
		cat(e, oc);
	}
	else if (t->loc == L_REG && r != t->reg)
		put(e, xa_mov(sf, t->reg, r));
	else if (t->loc == L_PIN && r != pinreg(t->pin))
		put(e, xa_mov(0, pinreg(t->pin), r));
}

static void materialize(em *e, xi_temp x)
{
	tinfo *t = &e->t[x];
	if (!(t->flags & F_INFLAGS))
		return;
	t->flags &= (uint8_t)~F_INFLAGS;
	home(e, x);
	uint8_t oc = cat(e, XB_SZ_FLAGS);
	uint32_t r = dst_begin(e, x, 0);
	put(e, xa_mrs_nzcv(r));
	dst_end(e, x, r);
	cat(e, oc);
}

/* the register holding temp x's value (loads a slot / builds a constant into a scratch); nz: never zr */
static uint32_t fetch_(em *e, xi_temp x, int nz)
{
	tinfo *t = &e->t[x];
	if (t->flags & F_INFLAGS) {
		if (x != e->hf_temp)
			fail(e, XB_BAD);
		materialize(e, x);
	}
	switch (t->loc) {
	case L_REG: return t->reg;
	case L_PIN: return pinreg(t->pin);
	case L_SLOT: {
		uint32_t s = scratch(e);
		uint8_t oc = cat(e, XB_SZ_SPILL);
		put(e, xa_ldst((t->flags & F_W64) ? XA_LDRX : XA_LDRW, s, XB_REG_THREAD, slot_off(t->slot)));
		cat(e, oc);
		return s;
	}
	case L_CONST: {
		if (t->cval == 0 && !nz && !(t->flags & F_GADDR))
			return XA_ZR;
		uint32_t s = scratch(e);
		uint8_t oc = cat(e, XB_SZ_SPILL);
		if (t->flags & F_GADDR)
			rmov(e, s, (uint32_t)t->cval);
		else
			movimm(e, s, t->cval, (t->flags & F_W64) != 0);
		cat(e, oc);
		return s;
	}
	case L_COND: {		/* a fused condition used as a value after all */
		uint32_t s = scratch(e);
		put(e, xa_cset(s, (uint32_t)t->cval));
		return s;
	}
	default:
		fail(e, XB_BAD);
		return XA_ZR;
	}
}
static uint32_t fetch(em *e, xi_temp x) { return fetch_(e, x, 0); }
static uint32_t fetch_nz(em *e, xi_temp x) { return fetch_(e, x, 1); }

/* a constant the emitter may fold into an immediate or another constant: not a relocatable guest address (F_GADDR:
 * it must stay one rmov, so that a unit can move it) */
static int is_const(em *e, xi_temp x, uint64_t *v)
{
	if (x && e->t[x].loc == L_CONST && !(e->t[x].flags & F_GADDR)) {
		*v = e->t[x].cval;
		return 1;
	}
	return 0;
}

/* any constant, relocatable or not (comparisons the emitter makes at translation time: never emitted) */
static int is_const_any(em *e, xi_temp x, uint64_t *v)
{
	if (x && e->t[x].loc == L_CONST) {
		*v = e->t[x].cval;
		return 1;
	}
	return 0;
}

/* ------------------------------------------------------------------ flags (README "Flags") */

static int is_restore_point(uint32_t op)
{
	switch (op) {
	case XI_LOAD: case XI_STORE: case XI_LOADEX: case XI_STOREEX: case XI_SWAP: case XI_HELPER: case XI_SVC:
	case XI_VFP_VECTOR: case XI_EXIT: case XI_EXIT_IND: case XI_FAULT: case XI_BRANCH_IF: case XI_BRANCH_IFNOT:
	case XI_LABEL:
		return 1;
	default:
		return 0;
	}
}

/* is the committed guest NZCV read again (a restore point or GET NZCV) before the next SET NZCV? */
static int guest_needed_later(em *e, uint32_t i)
{
	for (uint32_t j = i + 1; j < e->b->nops; j++) {
		const xi_op *o = &e->b->ops[j];
		if (o->op == XI_SET && o->a.imm == XI_NZCV)
			return 0;
		if (is_restore_point(o->op) || (o->op == XI_GET && o->a.imm == XI_NZCV))
			return 1;
	}
	return 1;
}

/* before an instruction that changes the host flags (the flags are only read here) */
static void prepare_clobber(em *e, uint32_t i)
{
	if (e->hf_temp && (e->t[e->hf_temp].flags & F_INFLAGS) && e->t[e->hf_temp].last > i)
		materialize(e, e->hf_temp);
	if (e->hf_guest && !e->saved && guest_needed_later(e, i)) {
		uint32_t s = scratch(e);
		uint8_t oc = cat(e, XB_SZ_FLAGS);
		put(e, xa_mrs_nzcv(s));
		put(e, xa_ldst(XA_STRW, s, XB_REG_THREAD, XR_OFF_NZCV_SAVE));
		cat(e, oc);
		e->saved = 1;
	}
	e->hf_guest = 0;
}

/* at a restore point: the host flags must hold the committed guest NZCV */
static void restore_flags(em *e, uint32_t i)
{
	if (e->hf_temp && (e->t[e->hf_temp].flags & F_INFLAGS) && e->t[e->hf_temp].last >= i)
		materialize(e, e->hf_temp);
	if (e->hf_guest)
		return;
	if (!e->saved)
		fail(e, XB_BAD);
	uint32_t s = scratch(e);
	uint8_t oc = cat(e, XB_SZ_FLAGS);
	put(e, xa_ldst(XA_LDRW, s, XB_REG_THREAD, XR_OFF_NZCV_SAVE));
	put(e, xa_msr_nzcv(s));
	cat(e, oc);
	e->hf_guest = 1;
	e->hf_temp = 0;
}

/* ------------------------------------------------------------------ prepass */

static int is_call(uint32_t op) { return op == XI_HELPER || op == XI_SVC || op == XI_VFP_VECTOR; }

static int barrier(uint32_t op)	/* nothing may move across these (coalescing) */
{
	return is_restore_point(op) || is_call(op);
}

/* XB_OPT_FLAGS (flag liveness): a SET NZCV is dead when another SET NZCV comes before anything that reads the
 * committed guest NZCV: a GET NZCV, or a restore point (a memory access or call: a fault or the callee sees the guest
 * flags; an exit: the next block may read them; a label or branch: the other path, conservatively). Backward scan */
static void flag_liveness(em *e)
{
	const xi_block *b = e->b;
	int needed = 1;
	for (uint32_t i = b->nops; i-- > 0;) {
		const xi_op *o = &b->ops[i];
		e->dead[i] = 0;
		if (o->op == XI_SET && o->a.imm == XI_NZCV) {
			e->dead[i] = (uint8_t)!needed;
			needed = 0;
		} else if ((o->op == XI_GET && o->a.imm == XI_NZCV) || is_restore_point(o->op) || is_call(o->op)) {
			needed = 1;
		}
	}
}

static int pure(uint32_t op);
static void prepass(em *e)
{
	const xi_block *b = e->b;
	for (uint32_t i = 0; i <= b->ntemps; i++) {
		tinfo z = { 0 };
		e->t[i] = z;
	}
	if (e->opts & XB_OPT_FLAGS)
		flag_liveness(e);
	for (uint32_t i = 0; i < b->nops; i++) {
		const xi_op *o = &b->ops[i];
		if (e->dead[i] & DEAD_OP)
			continue;
		for (uint32_t k = 0; k < 4; k++)
			if (o->src[k]) {
				e->t[o->src[k]].uses++;
				e->t[o->src[k]].last = (uint16_t)i;
			}
		if (o->dst) {
			e->t[o->dst].def = (uint16_t)i;
			e->t[o->dst].last = (uint16_t)i;
			if (o->width == XI_W64)
				e->t[o->dst].flags |= F_W64;
		}
		if (o->dst2) {
			e->t[o->dst2].def = (uint16_t)i;
			e->t[o->dst2].last = (uint16_t)i;
		}
	}
	/* uses come after defs (SSA, xi_verify): recompute last as the maximum */
	for (uint32_t i = 0; i < b->nops; i++) {
		const xi_op *o = &b->ops[i];
		if (e->dead[i] & DEAD_OP)
			continue;
		for (uint32_t k = 0; k < 4; k++)
			if (o->src[k] && e->t[o->src[k]].last < i)
				e->t[o->src[k]].last = (uint16_t)i;
	}
	for (uint32_t k = 0; k < b->nops; k++) {
		uint32_t op = b->ops[k].op;
		if (!is_call(op))
			continue;
		for (uint32_t x = 1; x <= b->ntemps; x++) {
			tinfo *t = &e->t[x];
			if (t->uses && t->def < k && t->last > k)
				t->flags |= F_ACROSS;
		}
	}
	/* GET r0-r14: read from the pinned register unless the register is written (or an svc runs) while it is live */
	for (uint32_t i = 0; i < b->nops; i++) {
		const xi_op *o = &b->ops[i];
		if (o->op != XI_GET || o->a.imm > 14 || !o->dst)
			continue;
		tinfo *t = &e->t[o->dst];
		int ok = 1;
		for (uint32_t j = i + 1; j < t->last && ok; j++) {
			const xi_op *p = &b->ops[j];
			if ((p->op == XI_SET && p->a.imm == o->a.imm) || p->op == XI_SVC)
				ok = 0;
		}
		if (ok) {
			t->flags |= F_ALIAS;
			t->flags &= (uint8_t)~F_ACROSS;
			t->pin = (uint8_t)o->a.imm;
		}
	}
	/* compute a value straight into the pinned register of its only use, SET rN, when nothing in between can fault,
	 * branch, call or read rN */
	for (uint32_t i = 0; i < b->nops; i++) {
		const xi_op *o = &b->ops[i];
		if (!o->dst || o->width != XI_W32 || o->op == XI_GET || o->op == XI_CONST || o->op == XI_HELPER ||
		    o->op == XI_SWAP || o->op == XI_CONDTEST)
			continue;
		tinfo *t = &e->t[o->dst];
		if (t->uses != 1)
			continue;
		const xi_op *s = &b->ops[t->last];
		if (s->op != XI_SET || s->a.imm > 14 || s->src[0] != o->dst)
			continue;
		uint32_t n = s->a.imm;
		int ok = 1;
		for (uint32_t j = i + 1; j < t->last && ok; j++) {
			const xi_op *p = &b->ops[j];
			if (barrier(p->op) || (p->op == XI_GET && p->a.imm == n) || (p->op == XI_SET && p->a.imm == n))
				ok = 0;
			for (uint32_t k = 0; k < 4 && ok; k++)
				if (p->src[k] && (e->t[p->src[k]].flags & F_ALIAS) && e->t[p->src[k]].pin == n)
					ok = 0;
		}
		if (ok) {
			t->flags |= F_COALESCE;
			t->pin = (uint8_t)n;
		}
	}
	/* XB_OPT_CSEL: skips (CONDTEST; BRANCH_IFNOT L: a conditional instruction; or BRANCH_IF L: a trace's short forward
	 * branch over one instruction; then pure ops (dead SET NZCV allowed); SET rN; LABEL L) of at most 6 body ops become
	 * a csel; the value must not be computed into rN itself (the old value is the csel's other operand) */
	for (uint32_t i = 1; (e->opts & XB_OPT_CSEL) && i < b->nops; i++) {
		const xi_op *o = &b->ops[i], *c = &b->ops[i - 1u];
		if ((o->op != XI_BRANCH_IFNOT && o->op != XI_BRANCH_IF) || c->op != XI_CONDTEST || o->src[0] != c->dst ||
		    c->a.imm >= 14 || e->t[c->dst].uses != 1)
			continue;
		uint32_t k = i + 1u, nset = 0, ok = 1;
		for (; k < b->nops && k <= i + 7u; k++) {
			const xi_op *p = &b->ops[k];
			if (e->dead[k] & DEAD_OP)
				continue;
			if (p->op == XI_LABEL)
				break;
			if (p->op == XI_SET && p->a.imm <= 14 && !nset)
				nset = k;
			else if (nset || !(pure(p->op) || p->op == XI_GET))
				ok = 0;
		}
		if (!ok || !nset || k >= b->nops || b->ops[k].op != XI_LABEL || b->ops[k].a.imm != o->a.imm)
			continue;
		const xi_op *st = &b->ops[nset];	/* the last op emitted before the label (later ones made ok 0) */
		e->dead[i] |= CSEL_SKIP;
		e->t[st->src[0]].flags &= (uint8_t)~F_COALESCE;
	}
}

/* give op's destination its location at the start of the op */
static void define(em *e, xi_temp x)
{
	if (!x)
		return;
	tinfo *t = &e->t[x];
	if (!t->uses)
		return;		/* L_NONE: written to zr */
	if (t->flags & F_COALESCE) {
		t->loc = L_PIN;
		return;
	}
	home(e, x);
}

/* ------------------------------------------------------------------ fault exits and stubs */

static void exit_dispatch(em *e)
{
	put(e, xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_DISPATCH));
	put(e, xa_br(16));
}

/* w1 = target | thumb is set; leave with BRANCH or STOP */
static void exit_with_stop_check(em *e)
{
	put(e, xa_ldst(XA_LDRW, 0, XB_REG_THREAD, XR_OFF_STOP));
	put(e, xa_cbz(0, 0, 0, 8));
	put(e, xa_movw(0, 2, 0, XB_EXIT_STOP, 0));
	exit_dispatch(e);
}

static void fault_exit(em *e, uint32_t insn, uint32_t exc, uint32_t areg)
{
	const xi_insninfo *ii = &e->b->insns[insn];
	if (exc == EXC_RECHECK) {		/* XB_OPT_CHECKS: the state is exact before insn; run it again, checked */
		if (e->opts & XB_OPT_COMPACT) {
			put(e, xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_RECHECK_STUB));
			put(e, xa_blr(16));
			rword(e, ii->addr | (ii->thumb ? 1u : 0u));
		} else {
			rmov(e, 1, ii->addr | (ii->thumb ? 1u : 0u));
			put(e, xa_movw(0, 2, 0, XB_EXIT_RECHECK, 0));
			exit_dispatch(e);
		}
		return;
	}
	uint32_t edge = exc == EXC_DATA_EDGE;
	if (edge)
		exc = XG_EXC_DATA;
	if ((e->opts & XB_OPT_COMPACT) && areg != XA_ZR) {
		/* the shared fault stub: the address register and the instruction are data (xb_a64_abi.h) */
		uint32_t via = areg == 16 ? 17 : 16;
		put(e, xa_ldst(XA_LDRX, via, XB_REG_THREAD, XR_OFF_FAULT_STUB));
		put(e, xa_blr(via));
		put(e, exc | insn << 8 | areg << 24 | edge << 29);
		rword(e, ii->addr | (ii->thumb ? 1u : 0u));
		return;
	}
	if (edge) {
		/* r = max(areg, 0xC0000000) flag-free (the host flags hold the guest's NZCV): m = areg >= 0xC0000000 ? ~0 : 0,
		 * r = ((areg ^ C) & m) ^ C; x16/x17 are free here, areg may be one of them */
		uint32_t m = areg == 17 ? 16 : 17, r = areg == 17 ? 17 : 16;
		uint32_t c = (uint32_t)xa_bitmask(0xC0000000u, 0);
		put(e, xa_log_r(0, 0, m, areg, areg, XA_LSL, 1));
		put(e, xa_bfm(0, 0, m, m, 31, 31));		/* sbfx wm, wm, #31, #1 */
		put(e, xa_log_i(0, 2, r, areg, c));
		put(e, xa_log_r(0, 0, r, r, m, XA_LSL, 0));
		put(e, xa_log_i(0, 2, r, r, c));
		areg = r;
	}
	if (areg == XA_ZR) {
		rmov(e, 16, ii->addr);
		areg = 16;
	}
	put(e, xa_ldst(XA_STRW, areg, XB_REG_THREAD, XR_OFF_FAULT_ADDR));	/* first: areg may be x16 */
	movimm(e, 16, exc | (insn << 8), 0);
	put(e, xa_ldst(XA_STRW, 16, XB_REG_THREAD, XR_OFF_FAULT));
	put(e, xa_movw(0, 2, 0, XB_EXIT_FAULT, 0));
	rmov(e, 1, ii->addr | (ii->thumb ? 1u : 0u));
	exit_dispatch(e);
}

static void add_stub(em *e, uint32_t insn, uint32_t exc, uint32_t areg, int tb)
{
	if (e->nst >= e->maxst) {
		fail(e, XB_NO_WORK);
		return;
	}
	stub s = { e->n, (uint16_t)insn, (uint8_t)exc, (uint8_t)areg, (uint8_t)tb, { 0 }, 0 };
	e->st[e->nst++] = s;
}

static void add_fault(em *e, const xi_op *o, uint32_t areg, int32_t off)
{
	xb_out *out = e->out;
	if (out->nfaults >= out->max_faults) {
		e->full = 1;
		return;
	}
	const xi_insninfo *ii = &e->b->insns[o->insn];
	xb_fault_entry f = { e->n * 4u, ii->addr, o->insn, (uint8_t)areg, o->a.mem.kind, ii->thumb, XB_REC_ABORT,
	                     (int16_t)off };
	out->faults[out->nfaults++] = f;
}

/* the out-of-line target of a failed access check: a fault stub, or (XB_OPT_CHECKS) a recheck of the instruction (one
 * per instruction, whatever the check and the address register: the one-shot rerun faults exactly) */
static void check_stub(em *e, uint32_t insn, uint32_t exc, uint32_t areg, int tb)
{
	if (e->opts & XB_OPT_CHECKS)
		add_stub(e, insn, EXC_RECHECK, XA_ZR, tb);
	else
		add_stub(e, insn, exc, areg, tb);
}

static uint32_t mem_size(uint32_t kind)
{
	static const uint8_t s[] = { 1, 1, 2, 2, 4, 8 };
	return kind < 6 ? s[kind] : 4;
}

static int grp_member(const xi_op *p, xi_temp base)
{
	return (p->op == XI_LOAD || p->op == XI_STORE || p->op == XI_SWAP) && p->src[0] == base && p->src[1] == XI_NONE &&
	       p->a.mem.offset > -4096 && p->a.mem.offset < 4096;
}

/* XB_OPT_CHECKS: the accesses through o's base (immediate offsets) from op i on, up to anything that is not straight-line
 * code of the block (a label, branch, call, exit, exclusive access): their count, lowest and highest offset, last op */
static uint32_t grp_scan(em *e, uint32_t i, int32_t *lo, int32_t *hi, uint32_t *last)
{
	const xi_block *b = e->b;
	xi_temp base = b->ops[i].src[0];
	uint32_t n = 0;
	*lo = *hi = b->ops[i].a.mem.offset;
	*last = i;
	for (uint32_t j = i; j < b->nops; j++) {
		const xi_op *p = &b->ops[j];
		if (j > i && (is_restore_point(p->op) || is_call(p->op)) && p->op != XI_LOAD && p->op != XI_STORE &&
		    p->op != XI_SWAP)
			break;
		if (!grp_member(p, base))
			continue;
		n++;
		*last = j;
		if (p->a.mem.offset < *lo)
			*lo = p->a.mem.offset;
		if (p->a.mem.offset > *hi)
			*hi = p->a.mem.offset;
	}
	return n;
}

/* the full guest address of a memory op in a register (never zr), then the checks: alignment (XI_MEMF_ALIGN, as the
 * evaluator: before the access) and the kernel boundary (plan 3.4). Flag-free: the host flags hold guest NZCV. */
/* an immediate offset the host load/store of `size` bytes takes (scaled unsigned, or unscaled -256..255) */
static int off_fits(int32_t off, uint32_t size)
{
	return (off >= 0 && (off & (int32_t)(size - 1u)) == 0 && off / (int32_t)size < 4096) || (off >= -256 && off <= 255);
}

/* the host load/store `kind` (xa_ldst's) of r at [a, #off] */
static uint32_t mem_insn(uint32_t kind, uint32_t size, uint32_t r, uint32_t a, int32_t off)
{
	if (off >= 0 && (off & (int32_t)(size - 1u)) == 0 && off / (int32_t)size < 4096)
		return xa_ldst(kind, r, a, (uint32_t)off);
	return xa_ldur(kind, r, a, off);
}

static uint32_t address_gbase(em *e, const xi_op *o, int32_t *poff);
static uint32_t address_and_check(em *e, const xi_op *o, int32_t *poff)
{
	if (e->opts & XB_OPT_GBASE)
		return address_gbase(e, o, poff);
	e->acc_gview = 0;
	uint32_t a;
	*poff = 0;
	uint64_t cb, co;
	int has_off = o->src[1] != XI_NONE;
	uint8_t oc = cat(e, XB_SZ_ADDR);
	int checked = 0;	/* XB_OPT_CHECKS: the kernel check is known to pass, or was made for a group */
	uint32_t sz = mem_size(o->a.mem.kind);
	int need_align = (o->a.mem.flags & XI_MEMF_ALIGN) && sz > 1;
	if (need_align && (e->opts & XB_OPT_COMPACT) && !has_off && !is_const(e, o->src[0], &cb)) {
		/* one guest instruction's accesses through the same base at offsets that differ by a multiple of the size are
		 * all aligned or the first is not (and faults first, before any access): one check is exact */
		int32_t off = o->a.mem.offset;
		if (e->al_valid && e->al_insn == o->insn && e->al_base == o->src[0] && e->al_size == sz &&
		    ((uint32_t)(off - e->al_off) & (sz - 1u)) == 0)
			need_align = 0;
		else {
			e->al_valid = 1;
			e->al_insn = o->insn;
			e->al_base = o->src[0];
			e->al_off = off;
			e->al_size = sz;
		}
	}
	if (is_const(e, o->src[0], &cb) && (!has_off || is_const(e, o->src[1], &co))) {
		uint32_t v = (uint32_t)cb + (has_off ? (uint32_t)co : (uint32_t)o->a.mem.offset);
		a = scratch(e);
		movimm(e, a, v, 0);
		checked = (e->opts & XB_OPT_CHECKS) && (uint64_t)v + sz <= 0xC0000000u;	/* the check would pass: none */
	} else {
		uint32_t base = fetch_nz(e, o->src[0]);
		if ((e->opts & XB_OPT_CHECKS) && grp_member(o, o->src[0])) {
			if (e->grp_valid && e->grp_base == o->src[0] && e->cur <= e->grp_last) {
				checked = 1;
			} else {
				int32_t lo, hi;
				uint32_t last;
				if (grp_scan(e, e->cur, &lo, &hi, &last) >= 2) {
					/* one check for the group: the first bytes of its lowest and highest accesses both below
					 * 0xC0000000 (no wrap is possible between them: the span is < 8 KB). Flag-free:
					 * bits 31 & 30 of (lo | hi) both set fails (also lo < 0x80000000 <= hi: a needless
					 * recheck, never a wrong result) */
					uint32_t saved = e->busy;
					uint8_t c2 = cat(e, XB_SZ_CHECK);
					uint32_t l = base, h = scratch(e);
					if (lo) {
						l = scratch(e);
						put(e, lo > 0 ? xa_addsub_i(0, 0, l, base, (uint32_t)lo, 0) :
							xa_addsub_i(0, 2, l, base, (uint32_t)-lo, 0));
					}
					put(e, hi >= 0 ? xa_addsub_i(0, 0, h, base, (uint32_t)hi, 0) :
						xa_addsub_i(0, 2, h, base, (uint32_t)-hi, 0));
					/* the highest access's last byte (an unaligned one may cross 0xC0000000; found by the
					 * fuzzer 2026-12-03): + 7 covers every size; a wrap here means l >= 0xC0000000 too
					 * (span < 8 KB), and an aligned access just below the line only costs a recheck */
					put(e, xa_addsub_i(0, 0, h, h, 7, 0));
					put(e, xa_log_r(0, 2, h, h, l, 0, 0));
					put(e, xa_log_r(0, 0, h, h, h, XA_LSL, 1));
					add_stub(e, o->insn, EXC_RECHECK, XA_ZR, 1);
					put(e, xa_tbz(1, h, KERNEL_BIT, 0));
					cat(e, c2);
					e->busy = saved;	/* the group check's scratch registers are free again */
					e->grp_valid = 1;
					e->grp_base = o->src[0];
					e->grp_last = last;
					checked = 1;
				}
			}
		}
		uint32_t msz = mem_size(o->a.mem.kind);
		if (has_off) {
			uint32_t off = fetch(e, o->src[1]);
			if (off == XA_ZR) {
				a = base;
			} else {
				a = scratch(e);
				put(e, xa_addsub_r(0, 0, a, base, off, 0, 0));
			}
		} else if (checked && !need_align && o->a.mem.offset && off_fits(o->a.mem.offset, msz)) {
			/* a group member whose checks are made: the access takes [base, #off] (no 32-bit wrap: the group's
			 * check passed) and the fault entry records the offset (an alignment check needs the address itself:
			 * its fault reports it) */
			a = base;
			*poff = o->a.mem.offset;
		} else {
			int32_t off = o->a.mem.offset;
			if (off == 0) {
				a = base;
			} else if (off > 0 && off < 4096) {
				a = scratch(e);
				put(e, xa_addsub_i(0, 0, a, base, (uint32_t)off, 0));
			} else if (off < 0 && off > -4096) {
				a = scratch(e);
				put(e, xa_addsub_i(0, 2, a, base, (uint32_t)-off, 0));
			} else {
				a = scratch(e);
				movimm(e, a, (uint32_t)off, 0);
				put(e, xa_addsub_r(0, 0, a, base, a, 0, 0));
			}
		}
	}
	uint32_t s = scratch(e);	/* one check scratch for both checks */
	cat(e, XB_SZ_ALIGN);
	if (need_align) {
		if (sz == 2) {
			check_stub(e, o->insn, XG_EXC_ALIGN, a, 1);
			put(e, xa_tbz(1, a, 0, 0));
		} else {
			put(e, xa_log_i(0, 0, s, a, (uint32_t)xa_bitmask(sz - 1, 0)));
			check_stub(e, o->insn, XG_EXC_ALIGN, a, 0);
			put(e, xa_cbz(0, 1, s, 0));
		}
	}
	cat(e, XB_SZ_CHECK);
	if (!checked && sz > 1 && !(o->a.mem.flags & XI_MEMF_ALIGN)) {
		/* an access that may be unaligned can cross 0xC0000000 with its first byte below it (ldr at 0xbffffffe read
		 * two kernel bytes: found by the fuzzer 2026-12-03). t = a + sz - 1 in 64 bits (no wrap: x_a is the host
		 * address, its upper half zero) is >= 0xC0000000 exactly when the access touches a kernel byte; t >> 30 is
		 * 0..4 and (t >> 30) + 1 has bit 2 set exactly for 3 and 4. The stub reports max(a, 0xC0000000), the
		 * first missing byte (EXC_DATA_EDGE) */
		put(e, xa_addsub_i(1, 0, s, a, sz - 1, 0));
		put(e, xa_lsr_i(1, s, s, 30));
		put(e, xa_addsub_i(0, 0, s, s, 1, 0));
		check_stub(e, o->insn, EXC_DATA_EDGE, a, 1);
		put(e, xa_tbz(1, s, 2, 0));
	} else if (!checked) {
		put(e, xa_log_r(0, 0, s, a, a, XA_LSL, 1));	/* bit 31 = address bits 31 & 30 */
		check_stub(e, o->insn, XG_EXC_DATA, a, 1);
		put(e, xa_tbz(1, s, KERNEL_BIT, 0));
	}
	cat(e, oc);
	return a;
}

/* XB_OPT_GBASE (a64/README.md "Speed round 2"): the 32-bit guest address in a w register, the alignment check as
 * address_and_check makes it; no kernel-boundary check: the guest view has nothing at [base + 0xC0000000, base + 4 GB),
 * so the MMU refuses the access and the signal path reports it as the evaluator does (fault table, first missing byte) */
static void gh_release(em *e)
{
	if (e->gh_reg != 0xff)
		e->owner_used[e->gh_reg] = 0;
	e->gh_reg = 0xff;
}

static uint32_t address_gbase(em *e, const xi_op *o, int32_t *poff)
{
	uint32_t a;
	*poff = 0;
	e->acc_gview = 1;
	uint64_t cb, co;
	int has_off = o->src[1] != XI_NONE;
	uint8_t oc = cat(e, XB_SZ_ADDR);
	uint32_t sz = mem_size(o->a.mem.kind);
	int need_align = (o->a.mem.flags & XI_MEMF_ALIGN) && sz > 1;
	if ((e->opts & XB_OPT_CHECKS) && grp_member(o, o->src[0]) && !is_const(e, o->src[0], &cb)) {
		/* a group of accesses through one base (ldm/stm, push/pop, ldrd/strd): one host base for all of them, x8 +
		 * uxtw(base + lo), and each member [xH, #off - lo]. Exact without a guard below the view: the members' offsets
		 * from xH are >= 0, and a guest address that wraps past 4 GB lands in the unmapped bytes above the view (the
		 * nucleus's reservation keeps at least one page there [inferred: nucleus.c reserves 8 GB around the 4 GB-
		 * aligned view]; a group spans < 4 KB): its low 32 bits are the guest address, as for any fault there */
		if (!(e->gh_reg != 0xff && e->grp_valid && e->grp_base == o->src[0] && e->cur <= e->grp_last)) {
			int32_t lo, hi;
			uint32_t last;
			gh_release(e);
			if (grp_scan(e, e->cur, &lo, &hi, &last) >= 2 && hi - lo + 8 <= 4096) {
				uint32_t r = 0xff;
				for (uint32_t k = 0; k < NREG && r == 0xff; k++)
					if (!e->owner_used[k] && !(e->busy & (1u << k)))
						r = k;
				if (r != 0xff) {
					uint32_t base = fetch_nz(e, o->src[0]);
					e->owner_used[r] = 1;
					e->gh_reg = (uint8_t)r;
					e->gh_lo = lo;
					uint32_t w = base;
					if (lo) {
						w = scratch(e);
						put(e, lo > 0 ? xa_addsub_i(0, 0, w, base, (uint32_t)lo, 0) :
							xa_addsub_i(0, 2, w, base, (uint32_t)-lo, 0));
					}
					put(e, xa_add_uxtw(r, XB_REG_GBASE, w));
					e->grp_valid = 1;
					e->grp_base = o->src[0];
					e->grp_last = last;
				}
			}
		}
		int32_t off = o->a.mem.offset - e->gh_lo;
		if (e->gh_reg != 0xff && e->grp_valid && e->grp_base == o->src[0] && e->cur <= e->grp_last &&
		    off_fits(off, sz)) {
			if (need_align && (e->opts & XB_OPT_COMPACT)) {	/* one check per instruction and base */
				int32_t o2 = o->a.mem.offset;
				if (e->al_valid && e->al_insn == o->insn && e->al_base == o->src[0] && e->al_size == sz &&
				    ((uint32_t)(o2 - e->al_off) & (sz - 1u)) == 0)
					need_align = 0;
				else {
					e->al_valid = 1;
					e->al_insn = o->insn;
					e->al_base = o->src[0];
					e->al_off = o2;
					e->al_size = sz;
				}
			}
			cat(e, XB_SZ_ALIGN);
			if (need_align) {
				/* the guest address's low bits: the base's when the offset is a multiple of the size; a failed check
				 * is a recheck (XB_OPT_CHECKS: the instruction runs again with an exact check per access) */
				uint32_t g = fetch_nz(e, o->src[0]);
				if ((uint32_t)o->a.mem.offset & (sz - 1u)) {
					uint32_t t = scratch(e);
					put(e, o->a.mem.offset > 0 ? xa_addsub_i(0, 0, t, g, (uint32_t)o->a.mem.offset, 0) :
						xa_addsub_i(0, 2, t, g, (uint32_t)-o->a.mem.offset, 0));
					g = t;
				}
				for (uint32_t bit = 0; (1u << bit) < sz; bit++) {
					check_stub(e, o->insn, XG_EXC_ALIGN, g, 1);
					put(e, xa_tbz(1, g, bit, 0));
				}
			}
			cat(e, oc);
			e->acc_gview = 0;
			*poff = off;
			return e->gh_reg;
		}
	}
	if (need_align && (e->opts & XB_OPT_COMPACT) && !has_off && !is_const(e, o->src[0], &cb)) {
		int32_t off = o->a.mem.offset;	/* one check per instruction and base, as address_and_check */
		if (e->al_valid && e->al_insn == o->insn && e->al_base == o->src[0] && e->al_size == sz &&
		    ((uint32_t)(off - e->al_off) & (sz - 1u)) == 0)
			need_align = 0;
		else {
			e->al_valid = 1;
			e->al_insn = o->insn;
			e->al_base = o->src[0];
			e->al_off = off;
			e->al_size = sz;
		}
	}
	if (is_const(e, o->src[0], &cb) && (!has_off || is_const(e, o->src[1], &co))) {
		a = scratch(e);
		movimm(e, a, (uint32_t)cb + (has_off ? (uint32_t)co : (uint32_t)o->a.mem.offset), 0);
	} else {
		uint32_t base = fetch_nz(e, o->src[0]);
		if (has_off) {
			uint32_t off = fetch(e, o->src[1]);
			if (off == XA_ZR) {
				a = base;
			} else {
				a = scratch(e);
				put(e, xa_addsub_r(0, 0, a, base, off, 0, 0));
			}
		} else {
			int32_t off = o->a.mem.offset;
			if (off == 0) {
				a = base;
			} else if (off > 0 && off < 4096) {
				a = scratch(e);
				put(e, xa_addsub_i(0, 0, a, base, (uint32_t)off, 0));
			} else if (off < 0 && off > -4096) {
				a = scratch(e);
				put(e, xa_addsub_i(0, 2, a, base, (uint32_t)-off, 0));
			} else {
				a = scratch(e);
				movimm(e, a, (uint32_t)off, 0);
				put(e, xa_addsub_r(0, 0, a, base, a, 0, 0));
			}
		}
	}
	cat(e, XB_SZ_ALIGN);
	if (need_align) {
		/* flag-free and without a scratch register (x8 is the base: one scratch fewer than address_and_check has, and
		 * an ldm whose temporaries fill x0-x7 must still fit): one tbnz per low bit, as many as and + cbnz for words */
		for (uint32_t bit = 0; (1u << bit) < sz; bit++) {
			check_stub(e, o->insn, XG_EXC_ALIGN, a, 1);
			put(e, xa_tbz(1, a, bit, 0));
		}
	}
	cat(e, oc);
	return a;
}

static const uint8_t ld_kind[6] = { XA_LDRB, XA_LDRSB, XA_LDRH, XA_LDRSH, XA_LDRW, XA_LDRX };

/* the host load/store of an access whose address address_and_check made: [x8, wA, uxtw] (guest view) or [xA, #off] */
static uint32_t acc_insn(em *e, uint32_t kind, uint32_t size, uint32_t r, uint32_t a, int32_t off)
{
	if (e->acc_gview)
		return xa_ldst_uxtw(kind, r, XB_REG_GBASE, a);
	return mem_insn(kind, size, r, a, off);
}
static const uint8_t st_kind[6] = { XA_STRB, XA_STRB, XA_STRH, XA_STRH, XA_STRW, XA_STRX };

static uint32_t lg_size(uint32_t sz) { return sz == 1 ? 0u : sz == 2 ? 1u : sz == 4 ? 2u : 3u; }

/* the host address of an exclusive access (swp, strex: ldaxr/stlxr take [xn] only): the guest view's x8 + uxtw(wA), or
 * the address register + off (a group member's host base, the low view) */
static uint32_t excl_host(em *e, uint32_t a, int32_t off)
{
	uint32_t h;
	if (e->acc_gview) {
		h = scratch(e);
		put(e, xa_add_uxtw(h, XB_REG_GBASE, a));
		if (!off)
			return h;
		a = h;
	} else if (!off) {
		return a;
	} else {
		h = scratch(e);
	}
	if (off > 0 && off < 4096) {
		put(e, xa_addsub_i(1, 0, h, a, (uint32_t)off, 0));
	} else if (off < 0 && off > -4096) {
		put(e, xa_addsub_i(1, 2, h, a, (uint32_t)-off, 0));
	} else {
		fail(e, XB_BAD);	/* never: exclusive accesses are not group members, swp's offset is a group's (< 4 KB) */
	}
	return h;
}

/* ------------------------------------------------------------------ ops */

static uint32_t regmask(uint32_t r) { return r < 32 ? 1u << r : 0; }

/* XB_OPT_LITERAL: a load from a constant address inside the read-only window is its value (1 = folded) */
static int fold_literal(em *e, const xi_op *o)
{
	xb_out *out = e->out;
	uint64_t cb, co;
	int has_off = o->src[1] != XI_NONE;
	if (!(e->opts & XB_OPT_LITERAL) || (e->opts & XB_OPT_RELOC) || !out->lit || o->op != XI_LOAD ||
	    !is_const(e, o->src[0], &cb) ||
	    (has_off && !is_const(e, o->src[1], &co)))
		return 0;
	uint32_t a = (uint32_t)cb + (has_off ? (uint32_t)co : (uint32_t)o->a.mem.offset);
	uint32_t k = o->a.mem.kind, sz = mem_size(k);
	if (k > XI_MEM_U64 || a < out->lit_lo || a > out->lit_hi || out->lit_hi - a < sz || a >= 0xC0000000u ||
	    ((o->a.mem.flags & XI_MEMF_ALIGN) && (a & (sz - 1u))))
		return 0;	/* outside the window, or it would fault (kernel, alignment): the access stays */
	uint64_t v = 0;
	for (uint32_t j = 0; j < sz; j++)
		v |= (uint64_t)out->lit[a - out->lit_lo + j] << (8 * j);
	if (k == XI_MEM_S8)
		v = (uint32_t)(int32_t)(int8_t)v;
	else if (k == XI_MEM_S16)
		v = (uint32_t)(int32_t)(int16_t)v;
	if (o->dst) {
		e->t[o->dst].loc = L_CONST;
		e->t[o->dst].cval = v;
		e->t[o->dst].flags &= (uint8_t)~F_COALESCE;
	}
	if (a + sz > out->lit_end)
		out->lit_end = a + sz;
	return 1;
}

static void emit_mem(em *e, uint32_t i, const xi_op *o)
{
	if (fold_literal(e, o))
		return;
	restore_flags(e, i);
	define(e, o->dst);
	cat(e, XB_SZ_ACCESS);
	uint32_t k = o->a.mem.kind > XI_MEM_U64 ? XI_MEM_U32 : o->a.mem.kind;
	uint32_t sz = mem_size(k);
	switch (o->op) {
	case XI_LOAD: {
		int32_t off;
		uint32_t a = address_and_check(e, o, &off);
		uint32_t r = dst_begin(e, o->dst, 0);
		add_fault(e, o, a, off);
		put(e, acc_insn(e, ld_kind[k], sz, r, a, off));
		dst_end(e, o->dst, r);
		break;
	}
	case XI_STORE: {
		uint32_t v = fetch(e, o->src[2]);
		int32_t off;
		uint32_t a = address_and_check(e, o, &off);
		add_fault(e, o, a, off);
		put(e, acc_insn(e, st_kind[k], sz, v, a, off));
		break;
	}
	case XI_SWAP: {
		/* one host atomic exchange (ldaxr/stlxr until the store-exclusive succeeds): the scheduler parks a thread at any
		 * host instruction, and a load + store pair let two threads both read the old value (review 2026-12-02) */
		uint32_t v = fetch(e, o->src[2]);
		int32_t off;
		uint32_t a = address_and_check(e, o, &off);
		uint32_t h = excl_host(e, a, off);
		uint32_t r = dst_begin(e, o->dst, regmask(a) | regmask(v) | regmask(h));
		if (r == XA_ZR)
			r = scratch(e);
		uint32_t st = scratch(e);
		uint32_t top = e->n;
		add_fault(e, o, a, off);
		put(e, xa_ldaxr(lg_size(sz), r, h));
		add_fault(e, o, a, off);
		put(e, xa_stlxr(lg_size(sz), st, v, h));
		put(e, xa_cbz(0, 1, st, (int32_t)(top - e->n) * 4));
		dst_end(e, o->dst, r);
		break;
	}
	case XI_LOADEX: {
		int32_t off;	/* 0: an exclusive access is never a group member */
		uint32_t a = address_and_check(e, o, &off);
		/* a is read again after the load (the reservation address): never load over it (ldrex r0, [r0]) */
		uint32_t r = dst_begin(e, o->dst, regmask(a));
		if (r == XA_ZR)
			r = scratch(e);
		add_fault(e, o, a, 0);
		put(e, acc_insn(e, ld_kind[k], sz, r, a, 0));
		/* the reservation: address, size and the value read (the strex compares memory with it atomically, so a thread
		 * parked anywhere in here or between ldrex and strex cannot make a stale strex succeed) */
		put(e, xa_ldst(sz == 8 ? XA_STRX : XA_STRW, r, XB_REG_CTX, XG_OFF_EXCL_VALUE));
		uint32_t s = scratch(e);
		put(e, xa_movw(0, 2, s, 1, 0));
		put(e, xa_ldst(XA_STRW, s, XB_REG_CTX, XG_OFF_EXCL_VALID));
		put(e, xa_ldst(XA_STRW, a, XB_REG_CTX, XG_OFF_EXCL_VALID + 4));
		put(e, xa_movw(0, 2, s, sz, 0));
		put(e, xa_ldst(XA_STRW, s, XB_REG_CTX, XG_OFF_EXCL_VALID + 8));
		dst_end(e, o->dst, r);
		break;
	}
	case XI_STOREEX: {
		uint32_t v = fetch(e, o->src[2]);
		/* the address first, without the checks: a strex with no matching reservation does no access at all */
		uint32_t a;
		{
			uint64_t cb, co;
			int has_off = o->src[1] != XI_NONE;
			if (is_const(e, o->src[0], &cb) && (!has_off || is_const(e, o->src[1], &co))) {
				a = scratch(e);
				movimm(e, a, (uint32_t)cb + (has_off ? (uint32_t)co : (uint32_t)o->a.mem.offset), 0);
			} else {
				uint32_t base = fetch_nz(e, o->src[0]);
				if (!has_off && o->a.mem.offset == 0) {
					a = base;
				} else {
					a = scratch(e);
					if (has_off)
						put(e, xa_addsub_r(0, 0, a, base, fetch(e, o->src[1]), 0, 0));
					else {
						movimm(e, a, (uint32_t)o->a.mem.offset, 0);
						put(e, xa_addsub_r(0, 0, a, base, a, 0, 0));
					}
				}
			}
		}
		uint32_t s = scratch(e);
		/* r is also the store-exclusive's status (0 = stored: the strex's result as it is) */
		uint32_t r = dst_begin(e, o->dst, regmask(a) | regmask(v) | regmask(s));
		if (r == XA_ZR)
			r = scratch(e);
		uint32_t f1, f2, f3;
		put(e, xa_ldst(XA_LDRW, s, XB_REG_CTX, XG_OFF_EXCL_VALID));
		f1 = e->n;
		put(e, 0);
		put(e, xa_ldst(XA_LDRW, s, XB_REG_CTX, XG_OFF_EXCL_VALID + 4));
		put(e, xa_log_r(0, 4, s, s, a, 0, 0));
		f2 = e->n;
		put(e, 0);
		put(e, xa_ldst(XA_LDRW, s, XB_REG_CTX, XG_OFF_EXCL_VALID + 8));
		put(e, xa_addsub_i(0, 2, s, s, sz, 0));
		f3 = e->n;
		put(e, 0);
		/* the reservation matches: the checks, then a compare-and-store against the value the ldrex read */
		cat(e, XB_SZ_ALIGN);
		if ((o->a.mem.flags & XI_MEMF_ALIGN) && sz > 1) {
			put(e, xa_log_i(0, 0, s, a, (uint32_t)xa_bitmask(sz - 1, 0)));
			check_stub(e, o->insn, XG_EXC_ALIGN, a, 0);
			put(e, xa_cbz(0, 1, s, 0));
		}
		cat(e, XB_SZ_CHECK);
		if (!(e->opts & XB_OPT_GBASE)) {	/* the guest view: the MMU refuses kernel addresses */
			put(e, xa_log_r(0, 0, s, a, a, XA_LSL, 1));
			check_stub(e, o->insn, XG_EXC_DATA, a, 1);
			put(e, xa_tbz(1, s, KERNEL_BIT, 0));
		}
		cat(e, XB_SZ_ACCESS);
		e->acc_gview = (e->opts & XB_OPT_GBASE) != 0;
		uint32_t h = excl_host(e, a, 0);
		uint32_t x = scratch(e);	/* the expected value */
		int sf = sz == 8;
		put(e, xa_ldst(sf ? XA_LDRX : XA_LDRW, x, XB_REG_CTX, XG_OFF_EXCL_VALUE));
		uint32_t top = e->n;
		add_fault(e, o, a, 0);
		put(e, xa_ldaxr(lg_size(sz), s, h));
		put(e, xa_addsub_r(sf, 2, s, s, x, 0, 0));	/* sub: flag-free (the guest's flags may live in NZCV) */
		uint32_t fm = e->n;
		put(e, 0);
		add_fault(e, o, a, 0);
		put(e, xa_stlxr(lg_size(sz), r, v, h));
		put(e, xa_cbz(0, 1, r, (int32_t)(top - e->n) * 4));
		uint32_t fb = e->n;
		put(e, 0);
		uint32_t failpos = e->n;
		patch(e, f1, xa_cbz(0, 0, s, (int32_t)(failpos - f1) * 4));
		patch(e, f2, xa_cbz(0, 1, s, (int32_t)(failpos - f2) * 4));
		patch(e, f3, xa_cbz(0, 1, s, (int32_t)(failpos - f3) * 4));
		patch(e, fm, xa_cbz(sf, 1, s, (int32_t)(failpos - fm) * 4));
		put(e, xa_clrex());
		put(e, xa_movw(0, 2, r, 1, 0));
		patch(e, fb, xa_b((int32_t)(e->n - fb) * 4));
		put(e, xa_ldst(XA_STRW, XA_ZR, XB_REG_CTX, XG_OFF_EXCL_VALID));
		dst_end(e, o->dst, r);
		break;
	}
	default:
		fail(e, XB_BAD);
	}
}

/* x0-x2 <- the three helper values (a parallel move: sources may sit in x0-x7) */
static void helper_args(em *e, uint32_t src[3])
{
	uint32_t dst[3] = { 0, 1, 2 }, pend = 0;
	for (uint32_t i = 0; i < 3; i++)
		if (src[i] != dst[i])
			pend |= 1u << i;
	while (pend) {
		int done = 0;
		for (uint32_t i = 0; i < 3 && !done; i++) {
			if (!(pend & (1u << i)))
				continue;
			int blocked = 0;
			for (uint32_t j = 0; j < 3; j++)
				if (j != i && (pend & (1u << j)) && src[j] == dst[i])
					blocked = 1;
			if (!blocked) {
				put(e, xa_mov(1, dst[i], src[i]));
				pend &= ~(1u << i);
				done = 1;
			}
		}
		if (done)
			continue;
		/* a cycle among x0-x2: move one source aside */
		static const uint8_t spare[3] = { 8, 16, 17 };
		for (uint32_t i = 0; i < 3; i++) {
			if (!(pend & (1u << i)))
				continue;
			uint32_t t = 0;
			for (uint32_t s = 0; s < 3 && !t; s++) {
				int used = 0;
				for (uint32_t j = 0; j < 3; j++)
					if ((pend & (1u << j)) && src[j] == spare[s])
						used = 1;
				if (!used)
					t = spare[s];
			}
			put(e, xa_mov(1, t, src[i]));
			src[i] = t;
			break;
		}
	}
}

static void call_out(em *e)
{
	put(e, xa_ldst(XA_LDRX, 17, XB_REG_THREAD, XR_OFF_CALL));
	put(e, xa_blr(17));
	e->hf_guest = 1;
	e->hf_temp = 0;
	e->saved = 0;
}

static void emit_get(em *e, uint32_t i, const xi_op *o)
{
	uint32_t s = o->a.imm;
	tinfo *t = &e->t[o->dst];
	if (s <= 14 && (t->flags & F_ALIAS)) {
		t->loc = L_PIN;
		return;
	}
	if (s == XI_NZCV) {
		if (e->hf_guest) {
			if (e->hf_temp && e->hf_temp != o->dst && (e->t[e->hf_temp].flags & F_INFLAGS) && e->t[e->hf_temp].last > i)
				materialize(e, e->hf_temp);
			t->flags |= F_INFLAGS;
			e->hf_temp = o->dst;
			return;
		}
		define(e, o->dst);
		uint32_t r = dst_begin(e, o->dst, 0);
		put(e, xa_ldst(XA_LDRW, r, XB_REG_THREAD, XR_OFF_NZCV_SAVE));
		dst_end(e, o->dst, r);
		return;
	}
	define(e, o->dst);
	uint32_t r = dst_begin(e, o->dst, 0);
	if (s <= 14)
		put(e, xa_mov(0, r, pinreg(s)));
	else if (s >= XI_D0 && s < XI_D0 + 16)
		put(e, xa_fmov_xd(r, (uint32_t)XB_GUEST_DREG(s - XI_D0)));
	else if (s >= XI_D0)
		put(e, xa_ldst(XA_LDRX, r, XB_REG_CTX, XG_OFF_D + 8u * (s - XI_D0)));
	else {
		uint32_t off = XG_OFF_CPSR;
		switch (s) {
		case XI_FPSCR: off = XG_OFF_FPSCR; break;
		case XI_TPIDRURW: off = XG_OFF_TPIDRURW; break;
		case XI_TPIDRURO: off = XG_OFF_TPIDRURO; break;
		default: break;
		}
		put(e, xa_ldst(XA_LDRW, r, XB_REG_CTX, off));
		if (s == XI_Q)
			put(e, xa_ubfx(0, r, r, 27, 1));
		else if (s == XI_GE)
			put(e, xa_log_i(0, 0, r, r, (uint32_t)xa_bitmask(0xf0000u, 0)));
		else if (s == XI_E)
			put(e, xa_ubfx(0, r, r, 9, 1));
		else if (off == XG_OFF_CPSR)
			fail(e, XB_BAD);
	}
	dst_end(e, o->dst, r);
}

static void emit_set(em *e, uint32_t i, const xi_op *o)
{
	uint32_t s = o->a.imm;
	xi_temp x = o->src[0];
	tinfo *t = &e->t[x];
	if (s <= 14 && e->csel_on) {
		/* XB_OPT_CSEL: rN = cond ? value : rN; the guest flags back in the host flags first (a body op may have
		 * computed flags), then the value (movz/movk, ldr, cset do not touch the flags) */
		uint32_t p = pinreg(s);
		e->out->ncsel++;
		if (t->loc == L_PIN && t->pin == s)
			return;
		restore_flags(e, i);
		uint32_t v;
		if (t->loc == L_CONST && t->cval == 0 && !(t->flags & F_GADDR)) {
			v = XA_ZR;
		} else if (t->loc == L_CONST) {
			v = scratch(e);
			if (t->flags & F_GADDR)
				rmov(e, v, (uint32_t)t->cval);
			else
				movimm(e, v, t->cval, 0);
		} else {
			v = fetch(e, x);
		}
		put(e, xa_csel(0, 0, p, v, p, e->csel_cond));
		return;
	}
	if (s <= 14) {
		uint32_t p = pinreg(s);
		if (t->loc == L_PIN && t->pin == s)
			return;
		if (t->loc == L_CONST) {
			if (t->flags & F_GADDR)
				rmov(e, p, (uint32_t)t->cval);
			else
				movimm(e, p, t->cval, 0);
			return;
		}
		put(e, xa_mov(0, p, fetch(e, x)));
		return;
	}
	if (s == XI_NZCV) {
		if (x != e->hf_temp) {
			uint32_t r = fetch(e, x);
			if (e->hf_temp && (e->t[e->hf_temp].flags & F_INFLAGS) && e->t[e->hf_temp].last > i)
				materialize(e, e->hf_temp);
			put(e, xa_msr_nzcv(r));
		}
		e->hf_guest = 1;
		e->hf_temp = x;
		e->saved = 0;
		return;
	}
	if (s >= XI_D0 && s < XI_D0 + 16) {
		put(e, xa_fmov_dx((uint32_t)XB_GUEST_DREG(s - XI_D0), fetch(e, x)));
		return;
	}
	if (s >= XI_D0) {
		put(e, xa_ldst(XA_STRX, fetch(e, x), XB_REG_CTX, XG_OFF_D + 8u * (s - XI_D0)));
		return;
	}
	uint32_t v = fetch(e, x);
	switch (s) {
	case XI_FPSCR: put(e, xa_ldst(XA_STRW, v, XB_REG_CTX, XG_OFF_FPSCR)); return;
	case XI_TPIDRURW: put(e, xa_ldst(XA_STRW, v, XB_REG_CTX, XG_OFF_TPIDRURW)); return;
	case XI_TPIDRURO: put(e, xa_ldst(XA_STRW, v, XB_REG_CTX, XG_OFF_TPIDRURO)); return;
	default: break;
	}
	uint32_t c = scratch(e);
	put(e, xa_ldst(XA_LDRW, c, XB_REG_CTX, XG_OFF_CPSR));
	if (s == XI_Q)
		put(e, xa_bfi(0, c, v, 27, 1));
	else if (s == XI_E)
		put(e, xa_bfi(0, c, v, 9, 1));
	else if (s == XI_GE) {
		uint32_t g = scratch(e);
		put(e, xa_ubfx(0, g, v, 16, 4));
		put(e, xa_bfi(0, c, g, 16, 4));
	} else
		fail(e, XB_BAD);
	put(e, xa_ldst(XA_STRW, c, XB_REG_CTX, XG_OFF_CPSR));
}

/* a 32-bit shift by a register (ARM semantics: amount & 0xff, >= 32 gives 0 / the sign) */
static void emit_shift(em *e, const xi_op *o)
{
	uint32_t kind = o->op == XI_LSL ? XA_LSL : o->op == XI_LSR ? XA_LSR : o->op == XI_ASR ? XA_ASR : XA_ROR;
	uint64_t c;
	uint32_t v = fetch(e, o->src[0]);
	if (is_const(e, o->src[1], &c)) {
		uint32_t amt = (uint32_t)c & 0xffu;
		uint32_t r = dst_begin(e, o->dst, 0);
		if (kind == XA_ROR)
			amt &= 31u;
		if (amt == 0)
			put(e, xa_mov(0, r, v));
		else if (amt >= 32 && kind != XA_ASR)
			put(e, xa_mov(0, r, XA_ZR));
		else if (kind == XA_LSL)
			put(e, xa_lsl_i(0, r, v, amt));
		else if (kind == XA_LSR)
			put(e, xa_lsr_i(0, r, v, amt));
		else if (kind == XA_ASR)
			put(e, xa_asr_i(0, r, v, amt >= 32 ? 31 : amt));
		else
			put(e, xa_extr(0, r, v, v, amt));
		dst_end(e, o->dst, r);
		return;
	}
	uint32_t a = fetch(e, o->src[1]);
	uint32_t r = dst_begin(e, o->dst, 0);
	if (kind == XA_ROR) {
		put(e, xa_shiftv(0, XA_ROR, r, v, a));
	} else if (kind == XA_ASR) {
		uint32_t big = scratch(e), m = scratch(e);
		put(e, xa_ubfx(0, big, a, 5, 3));
		put(e, xa_log_i(0, 0, m, a, (uint32_t)xa_bitmask(31, 0)));
		put(e, xa_cbz(0, 0, big, 8));
		put(e, xa_movw(0, 2, m, 31, 0));
		put(e, xa_shiftv(0, XA_ASR, r, v, m));
	} else {
		uint32_t big = scratch(e);
		put(e, xa_ubfx(0, big, a, 5, 3));
		put(e, xa_shiftv(0, kind, r, v, a));
		put(e, xa_cbz(0, 0, big, 8));
		put(e, xa_mov(0, r, XA_ZR));
	}
	dst_end(e, o->dst, r);
}

static void emit_shift_c(em *e, const xi_op *o)
{
	uint32_t kind = o->a.imm;	/* xd_shift_type: XD_SH_LSL.. */
	uint64_t c;
	uint32_t v = fetch(e, o->src[0]);
	uint32_t cin = fetch(e, o->src[2]);
	if (is_const(e, o->src[1], &c)) {
		uint32_t amt = (uint32_t)c & 0xffu;
		uint32_t r = dst_begin(e, o->dst, 0);
		if (amt == 0)
			put(e, xa_mov(0, r, cin));
		else if (kind == XD_SH_LSL)
			put(e, amt > 32 ? xa_mov(0, r, XA_ZR) : xa_ubfx(0, r, v, 32 - amt, 1));
		else if (kind == XD_SH_LSR)
			put(e, amt > 32 ? xa_mov(0, r, XA_ZR) : xa_ubfx(0, r, v, amt - 1, 1));
		else if (kind == XD_SH_ASR)
			put(e, xa_ubfx(0, r, v, amt >= 32 ? 31 : amt - 1, 1));
		else {
			amt &= 31u;
			put(e, xa_ubfx(0, r, v, amt ? amt - 1 : 31, 1));
		}
		dst_end(e, o->dst, r);
		return;
	}
	uint32_t a = fetch(e, o->src[1]);
	uint32_t r = dst_begin(e, o->dst, 0);
	uint32_t m = scratch(e), w = scratch(e);
	put(e, xa_log_i(0, 0, m, a, (uint32_t)xa_bitmask(0xff, 0)));
	uint32_t to_cin = e->n, to_zero = 0, to_done;
	put(e, 0);
	if (kind == XD_SH_LSL || kind == XD_SH_LSR) {
		put(e, xa_lsr_i(0, w, m, 6));
		to_zero = e->n;
		put(e, 0);
		if (kind == XD_SH_LSL) {
			put(e, xa_shiftv(1, XA_LSL, w, v, m));
			put(e, xa_ubfx(1, r, w, 32, 1));
		} else {
			put(e, xa_addsub_i(0, 2, w, m, 1, 0));
			put(e, xa_shiftv(1, XA_LSR, w, v, w));
			put(e, xa_log_i(0, 0, r, w, (uint32_t)xa_bitmask(1, 0)));
		}
	} else if (kind == XD_SH_ASR) {
		uint32_t q = scratch(e);
		put(e, xa_addsub_i(0, 2, w, m, 1, 0));
		put(e, xa_lsr_i(0, q, w, 5));
		put(e, xa_cbz(0, 0, q, 8));
		put(e, xa_movw(0, 2, w, 31, 0));
		put(e, xa_shiftv(0, XA_LSR, w, v, w));
		put(e, xa_log_i(0, 0, r, w, (uint32_t)xa_bitmask(1, 0)));
	} else {
		put(e, xa_addsub_i(0, 2, w, m, 1, 0));
		put(e, xa_log_i(0, 0, w, w, (uint32_t)xa_bitmask(31, 0)));
		put(e, xa_shiftv(0, XA_LSR, w, v, w));
		put(e, xa_log_i(0, 0, r, w, (uint32_t)xa_bitmask(1, 0)));
	}
	to_done = e->n;
	put(e, 0);
	if (to_zero) {
		patch(e, to_zero, xa_cbz(0, 1, w, (int32_t)(e->n - to_zero) * 4));
		put(e, xa_mov(0, r, XA_ZR));
		put(e, xa_b(8));
	}
	patch(e, to_cin, xa_cbz(0, 0, m, (int32_t)(e->n - to_cin) * 4));
	put(e, xa_mov(0, r, cin));
	patch(e, to_done, xa_b((int32_t)(e->n - to_done) * 4));
	dst_end(e, o->dst, r);
}

static void emit_logicf(em *e, const xi_op *o)
{
	int sf = o->a.imm != 0;
	uint32_t val = fetch(e, o->src[0]);
	uint32_t cr = o->src[1] ? fetch(e, o->src[1]) : XA_ZR;
	uint32_t old = fetch(e, o->src[2]);
	uint32_t r = dst_begin(e, o->dst, regmask(val) | regmask(cr) | regmask(old));
	if (r == XA_ZR)
		return;
	uint32_t s = scratch(e);
	if (o->src[1]) {
		put(e, xa_log_i(0, 0, r, old, (uint32_t)xa_bitmask(0x10000000u, 0)));
		put(e, xa_log_r(0, 2, r, r, cr, XA_LSL, 29));
	} else {
		put(e, xa_log_i(0, 0, r, old, (uint32_t)xa_bitmask(0x30000000u, 0)));
	}
	put(e, xa_dp1(sf, XA_DP1_CLZ, s, val));
	put(e, xa_lsr_i(sf, s, s, sf ? 6 : 5));
	put(e, xa_log_r(0, 2, r, r, s, XA_LSL, 30));
	put(e, xa_lsr_i(sf, s, val, sf ? 63 : 31));
	put(e, xa_log_r(0, 2, r, r, s, XA_LSL, 31));
	dst_end(e, o->dst, r);
}

/* XB_OPT_FLAGS: a LOGICF whose only use is the SET NZCV right after it is computed into the host flags: N and Z by a
 * tst of the value (or known at translation time for a constant), C and V (or V and the shifter carry) from the old
 * NZCV, through one mrs and one msr. The SET then costs nothing (the host flags hold its value) */
static void emit_logicf_flags(em *e, uint32_t i, const xi_op *o)
{
	int sf = o->a.imm != 0;
	tinfo *ot = &e->t[o->src[2]];
	uint32_t old;
	if ((ot->flags & F_INFLAGS) && o->src[2] == e->hf_temp && ot->last <= i) {
		old = scratch(e);				/* the old NZCV is the host flags: read them before the tst */
		uint8_t oc = cat(e, XB_SZ_FLAGS);
		put(e, xa_mrs_nzcv(old));
		cat(e, oc);
	} else {
		old = fetch_nz(e, o->src[2]);
	}
	uint32_t cr = o->src[1] ? fetch(e, o->src[1]) : XA_ZR;
	uint64_t cv;
	int konst = is_const(e, o->src[0], &cv);
	uint32_t val = konst ? XA_ZR : fetch(e, o->src[0]);
	prepare_clobber(e, i);
	uint32_t r = scratch(e);
	if (konst) {
		uint64_t v = sf ? cv : (cv & 0xffffffffu);
		uint32_t nz = (v == 0 ? 0x40000000u : 0u) | ((sf ? (v >> 63) : (v >> 31)) & 1u ? 0x80000000u : 0u);
		put(e, xa_log_i(0, 0, r, old, (uint32_t)xa_bitmask(o->src[1] ? 0x10000000u : 0x30000000u, 0)));
		if (nz)
			put(e, xa_log_i(0, 1, r, r, (uint32_t)xa_bitmask(nz, 0)));
	} else {
		uint32_t k = scratch(e);
		put(e, xa_log_r(sf, 6, XA_ZR, val, val, 0, 0));	/* tst: N, Z of the value; C = V = 0 */
		put(e, xa_mrs_nzcv(r));
		put(e, xa_log_i(0, 0, k, old, (uint32_t)xa_bitmask(o->src[1] ? 0x10000000u : 0x30000000u, 0)));
		put(e, xa_log_r(0, 2, r, r, k, 0, 0));
	}
	if (o->src[1])
		put(e, xa_log_r(0, 2, r, r, cr, XA_LSL, 29));
	put(e, xa_msr_nzcv(r));
	e->t[o->dst].flags |= F_INFLAGS;
	e->hf_temp = o->dst;
	e->hf_guest = 0;
}

/* ADD/SUB/ADDS/SUBS with an immediate when the constant fits; op 0 add 2 sub (+1 = S) */
static void emit_addsub(em *e, const xi_op *o, int op, int sf)
{
	uint64_t c;
	uint32_t a, r;
	if (is_const(e, o->src[1], &c)) {
		uint64_t m = sf ? c : (c & 0xffffffffu);
		uint64_t neg = sf ? (uint64_t)0 - c : ((uint64_t)0 - c) & 0xffffffffu;
		int useop = op;
		uint64_t imm = m;
		int ok = 1;
		if (m >= 4096 && !(m < (1u << 24) && !(m & 0xfffu))) {
			if (neg < 4096 || (neg < (1u << 24) && !(neg & 0xfffu))) {
				useop = op ^ 2;
				imm = neg;
			} else
				ok = 0;
		}
		/* subs/adds with a negated immediate set C differently: only swap for the plain forms */
		if (ok && (useop != op) && (op & 1))
			ok = 0;
		if (ok) {
			a = fetch_nz(e, o->src[0]);
			r = dst_begin(e, o->dst, 0);
			if (op & 1)
				prepare_clobber(e, e->cur);
			if (imm < 4096)
				put(e, xa_addsub_i(sf, useop, r, a, (uint32_t)imm, 0));
			else
				put(e, xa_addsub_i(sf, useop, r, a, (uint32_t)(imm >> 12), 1));
			dst_end(e, o->dst, r);
			return;
		}
	}
	a = fetch(e, o->src[0]);
	uint32_t bb = fetch(e, o->src[1]);
	r = dst_begin(e, o->dst, 0);
	if (op & 1)
		prepare_clobber(e, e->cur);
	put(e, xa_addsub_r(sf, op, r, a, bb, 0, 0));
	dst_end(e, o->dst, r);
}

static void emit_logic(em *e, const xi_op *o)
{
	int sf = o->width == XI_W64;
	static const uint8_t rop[] = { 0, 2, 4, 1 };	/* AND ORR EOR BIC -> xa_log_r op */
	uint32_t which = o->op == XI_AND ? 0 : o->op == XI_ORR ? 1 : o->op == XI_EOR ? 2 : 3;
	uint64_t c;
	if (is_const(e, o->src[1], &c)) {
		uint64_t v = which == 3 ? ~c : c;
		if (!sf)
			v &= 0xffffffffu;
		int32_t f = xa_bitmask(v, sf);
		if (f >= 0) {
			uint32_t a = fetch(e, o->src[0]);
			uint32_t r = dst_begin(e, o->dst, 0);
			static const uint8_t iop[] = { 0, 1, 2, 0 };
			put(e, xa_log_i(sf, iop[which], r, a, (uint32_t)f));
			dst_end(e, o->dst, r);
			return;
		}
	}
	uint32_t a = fetch(e, o->src[0]), bb = fetch(e, o->src[1]);
	uint32_t r = dst_begin(e, o->dst, 0);
	put(e, xa_log_r(sf, rop[which], r, a, bb, 0, 0));
	dst_end(e, o->dst, r);
}

/* ------------------------------------------------------------------ P3b exits (a64/README.md "Chaining") */

static xstub *new_xstub(em *e, uint32_t kind, const xi_op *o)
{
	if (e->nxs >= e->maxxs) {
		fail(e, XB_NO_WORK);
		return 0;
	}
	xstub *x = &e->xs[e->nxs++];
	*x = (xstub){ 0 };
	x->kind = (uint8_t)kind;
	x->insn = o->insn;
	x->cb = 0xffffffffu;
	return x;
}

/* XB_OPT_RSTACK (speed round 2, a64/README.md): the return key of a call exit o (guest pc after the call | Thumb), when
 * the guest lr (x15) holds exactly it here: the instruction set r14 to that constant (every call the lifter makes); else
 * 0 (no push) */
static uint32_t call_key(em *e, const xi_op *o)
{
	const xi_insninfo *ii = &e->b->insns[o->insn];
	uint32_t key = (ii->addr + ii->size) | (ii->thumb ? 1u : 0u);
	for (uint32_t j = e->cur; j-- > 0 && e->b->ops[j].insn == o->insn;) {
		const xi_op *p = &e->b->ops[j];
		if (p->op == XI_SET && p->a.imm == 14) {
			uint64_t v;
			return is_const_any(e, p->src[0], &v) && (uint32_t)v == key ? key : 0u;
		}
	}
	return 0;
}

/* a call: push {key = guest lr (x15), the landing's address} on the host stack (the shadow return stack). The landing
 * follows the call's exit at once (rs_landing); a push that overflows (sp with bit 10 set: below rs_base - 1008) calls
 * xb_a64_rs_ovf (sp := rs_base, the entry pushed again). x16, x17, x30 are free at an exit; the host flags are not
 * touched. Returns the landing's index (-1: none) */
static int32_t rs_push(em *e)
{
	if (e->nld >= e->maxld) {
		fail(e, XB_NO_WORK);
		return -1;
	}
	/* with a region trampoline: one `bl` to the region's push routine (x30 + 4 is the landing: the call's exit is the
	 * word after the bl, the landing the next; rs_landing keeps that shape) */
	if ((e->opts & XB_OPT_COMPACT) && (e->opts & XB_OPT_CHAIN) && e->out->rstub) {
		int64_t off = (int64_t)((intptr_t)(e->out->rstub + RS_PUSH_AT) - (intptr_t)va(e, e->n));
		if (off >= -(1ll << 27) && off < (1ll << 27) && !(off & 3)) {
			land l = { e->n, 1 };
			e->ld[e->nld] = l;
			put(e, xa_bl((int32_t)off));
			return (int32_t)e->nld++;
		}
	}
	land l = { e->n, 0 };
	e->ld[e->nld] = l;
	put(e, xa_adr(17, 0));					/* the landing: patched by rs_landing */
	put(e, xa_stp_push16(15, 17));
	put(e, xa_mov_from_sp(16));
	put(e, xa_tbz(0, 16, 10, 12));				/* tbz x16, #10, +12 */
	put(e, xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_RS_OVF));
	put(e, xa_blr(16));
	return (int32_t)e->nld++;
}

/* the landing of call li whose exit started at instruction xs: an exit to the call's return key (what a return that
 * matched the entry continues with: the guest state is the exit's, flags the guest's) */
static void chain_exit(em *e, const xi_op *o);
/* the region routine's shape (mode 1): [bl push][the exit, one word][landing]. An exit of more words is placed after the
 * landing: [bl push][b X][landing][X: the exit]. rs_skip says before the exit is emitted whether it is one word; xs is
 * where the exit (or the branch to it) starts */
static int rs_oneword(em *e, const xi_op *o)
{
	if (o->op != XI_EXIT || !(e->opts & XB_OPT_CHAIN) || !(e->opts & XB_OPT_COMPACT) || !e->out->rstub)
		return 0;
	if (o->a.exit.target <= e->b->insns[o->insn].addr)
		return 0;		/* backward: the stop check comes first */
	int64_t off = (int64_t)((intptr_t)e->out->rstub - (intptr_t)va(e, e->n));
	return off >= -(1ll << 27) && off < (1ll << 27) && !(off & 3);
}
static void rs_landing(em *e, int32_t li, uint32_t xs, const xi_op *o, uint32_t key);
/* before the exit: mode 1 with an exit of more than one word gets [b X][landing] first; returns where the exit starts */
static uint32_t rs_before_exit(em *e, int32_t li, const xi_op *o, uint32_t key)
{
	if (li < 0 || !e->ld[li].mode || rs_oneword(e, o))
		return e->n;
	uint32_t b = e->n;
	put(e, xa_b(0));
	rs_landing(e, li, 0xffffffffu, o, key);
	if (b < e->n)
		e->code[b] = xa_b((int32_t)(e->n - b) * 4);
	e->ld[li].mode = 2;		/* landing placed */
	return e->n;
}
static void rs_landing(em *e, int32_t li, uint32_t xs, const xi_op *o, uint32_t key)
{
	if (li < 0 || e->ld[li].mode == 2)
		return;
	(void)xs;
	const land *l = &e->ld[li];
	if (!l->mode && l->adr < e->n)
		e->code[l->adr] = xa_adr(17, (int32_t)(e->n - l->adr) * 4);
	if (l->mode && e->n != l->adr + 2u)
		fail(e, XB_BAD);	/* the routine stores x30 + 4: the landing must be two words after the bl */
	xi_op x = { 0 };
	x.op = XI_EXIT;
	x.insn = o->insn;
	x.a.exit.target = key & ~1u;
	x.a.exit.thumb = (uint8_t)(key & 1u);
	x.a.exit.kind = XI_EXIT_RETURN;
	uint32_t nx = e->nxs;
	if (e->opts & XB_OPT_CHAIN) {
		chain_exit(e, &x);
	} else {
		rmov(e, 1, key);
		exit_with_stop_check(e);
	}
	/* the landing's site records the push's bl (stub_off = the bl): a unit relocates both to the loading region */
	if (l->mode && e->nxs == nx + 1u && e->xs[nx].kind == XB_SITE_EXIT_BL)
		e->xs[nx].adr = l->adr + 1u;
	else if (l->mode)
		fail(e, XB_BAD);
}

/* a return (w1 = target | Thumb): pop the shadow stack's top; when its key is w1 go to its landing (the caller's exit to
 * that very key: a hit is always right, whatever entry it is). Else the entry stays (out of step: later pushes and
 * pops still pair up above it) and the exit goes on as without it (stop check, inline cache). No stop check on a hit [inferred, a64/README.md]: calls
 * and unchecked exits only go forward in guest addresses and a hit returns just after its call, so execution between
 * checks moves lexicographically forward at a depth below 64 (the stack's size) and ends at a checked exit; a landing is
 * only an exit (a dropped block's is unlinked), so an entry of a dropped block leads to the dispatcher */
static void rs_pop(em *e)
{
	put(e, xa_ldp_pop16(16, 17));
	put(e, xa_log_r(1, 4, 16, 16, 1, 0, 0));		/* eor x16, x16, x1 */
	put(e, xa_cbz(1, 1, 16, 8));				/* cbnz x16, +8 */
	put(e, xa_br(17));
	put(e, xa_addsub_i(1, 2, XA_SP, XA_SP, 16, 0));	/* a miss: the entry stays (sub sp, sp, #16); the sentinel at
								   rs_base is never popped for good */
}

/* a constant exit with the host flags = the guest's: [stop check when backward] `b stub` (the link site) */
static void chain_exit(em *e, const xi_op *o)
{
	xstub *x = new_xstub(e, XB_SITE_EXIT, o);
	if (!x)
		return;
	uint32_t target = o->a.exit.target;
	x->key = target | (o->a.exit.thumb ? 1u : 0u);
	/* plan 5.5: a chained loop must still stop; every cycle of links has an edge to an address not above its own */
	x->back = target <= e->b->insns[o->insn].addr;
	if (x->back) {
		put(e, xa_ldst(XA_LDRW, 16, XB_REG_THREAD, XR_OFF_STOP));
		x->cb = e->n;
		put(e, xa_cbz(0, 1, 16, 0));
	}
	x->site = e->n;
	if ((e->opts & XB_OPT_COMPACT) && e->out->rstub && !x->back) {
		/* inline: `bl` to the region's trampoline (x30 = the word after it), the target word */
		int64_t off = (int64_t)((intptr_t)e->out->rstub - (intptr_t)va(e, e->n));
		if (off >= -(1ll << 27) && off < (1ll << 27) && !(off & 3)) {
			x->kind = XB_SITE_EXIT_BL;
			put(e, xa_bl((int32_t)off));	/* the target is the site's key (XB_EXIT_LINK: the dispatcher reads it) */
			return;
		}
	}
	put(e, xa_b(0));
}

/* an indirect exit, w1 = target | Thumb: stop check, then the one-entry inline cache */
static void ic_exit(em *e, const xi_op *o)
{
	xstub *x = new_xstub(e, XB_SITE_IC, o);
	if (!x)
		return;
	put(e, xa_ldst(XA_LDRW, 0, XB_REG_THREAD, XR_OFF_STOP));
	if (e->opts & XB_OPT_COMPACT) {
		/* the stop word joins the key compare: a stop request is a miss, and the shared miss stub checks it */
		x->site = e->n;
		put(e, xa_ldr_lit(1, 17, 0));
		put(e, xa_log_r(0, 4, 16, 17, 1, 0, 0));
		put(e, xa_log_r(0, 2, 16, 16, 0, 0, 0));		/* orr w16, w16, w0 */
	} else {
	x->cb = e->n;
	put(e, xa_cbz(0, 1, 0, 0));
	x->site = e->n;
	put(e, xa_ldr_lit(1, 17, 0));				/* x17 = key | rel << 32 */
	put(e, xa_log_r(0, 4, 16, 17, 1, 0, 0));		/* eor w16, w17, w1 (flag-free) */
	}
	x->miss = e->n;
	put(e, xa_cbz(0, 1, 16, 0));
	x->adr = e->n;
	put(e, xa_adr(16, 0));
	put(e, xa_addsub_r(1, 0, 16, 16, 17, XA_ASR, 32));	/* the slot + rel */
	put(e, xa_br(16));
}

static void fix19(em *e, uint32_t at, uint32_t to)
{
	int32_t off = (int32_t)(to - at) * 4;
	if (!xa_fits(off, 19)) {
		fail(e, XB_FULL);
		return;
	}
	if (at < e->n)
		e->code[at] = (e->code[at] & ~(0x7ffffu << 5)) | ((uint32_t)(off >> 2) & 0x7ffffu) << 5;
}

static void add_site(em *e, const xstub *x, uint32_t host, uint32_t stub)
{
	xb_out *out = e->out;
	if (out->nsites >= out->max_sites || !out->sites) {
		e->full = 1;
		return;
	}
	xb_exit_site si = { host * 4u, stub * 4u, x->key, x->insn, x->kind, x->back };
	out->sites[out->nsites++] = si;
}

/* the two instructions that put the jump table jt in x2 at host address `here` (adrp + add; jt 0: movz x2, #0; nop,
 * the canonical form of a stored unit, P4). 0 = out of adrp's range */
static int jtab_words(const uint8_t *here, const uint8_t *jt, uint32_t w[2])
{
	if (!jt) {
		w[0] = xa_movw(1, 2, 2, 0, 0);
		w[1] = xa_nop();
		return 1;
	}
	int64_t pages = (int64_t)(((uint64_t)(uintptr_t)jt >> 12) - ((uint64_t)(uintptr_t)here >> 12));
	if (pages < -(1ll << 20) || pages >= (1ll << 20))
		return 0;
	w[0] = xa_adrp(2, (int32_t)pages);
	w[1] = xa_addsub_i(1, 0, 2, 2, (uint32_t)((uintptr_t)jt & 0xfffu), 0);
	return 1;
}

/* where the jtab sequence sits in an inline cache's miss path (emit_xstubs: adr, str, movz, then it) */
#define IC_JTAB_AT 12u

/* x2 = the region's jump table (adrp + add from this instruction's address; xb_out.jtab) */
static void jtab_address(em *e)
{
	uint32_t w[2];
	if (!jtab_words(va(e, e->n), e->out->jtab, w)) {
		fail(e, XB_FULL);
		return;
	}
	put(e, w[0]);
	put(e, w[1]);
}

/* the out-of-line parts of the P3b exits, after the body and the fault stubs */
static void emit_xstubs(em *e)
{
	for (uint32_t k = 0; k < e->nxs && e->err == XB_OK; k++) {
		const xstub *x = &e->xs[k];
		if (x->kind == XB_SITE_EXIT_BL) {	/* inline: no out-of-line part */
			/* XB_OPT_RSTACK: a call's landing names its push's bl (adr - 1) as its stub: relocated with it */
			add_site(e, x, x->site, x->adr ? x->adr - 1u : x->site);
			continue;
		}
		if (e->opts & XB_OPT_COMPACT) {
			if (x->kind == XB_SITE_EXIT) {
				/* the shared link stub: ldr, blr, target | Thumb (xb_a64_abi.h) */
				cat(e, XB_SZ_OOL_EXIT);
				uint32_t stub = e->n;
				if (x->site < e->n)
					e->code[x->site] = xa_b((int32_t)(stub - x->site) * 4);
				if (x->cb != 0xffffffffu)
					fix19(e, x->cb, stub);
				int64_t roff = e->out->rstub ? (int64_t)((intptr_t)e->out->rstub - (intptr_t)va(e, e->n)) : 1;
				if (roff >= -(1ll << 27) && roff < (1ll << 27) && !(roff & 3)) {
					/* through the region's trampoline: bl, target | Thumb (link_site = the stub) */
					xstub y = *x;
					y.kind = XB_SITE_EXIT_BACK;
					put(e, xa_bl((int32_t)roff));
					add_site(e, &y, x->site, stub);
					continue;
				}
				put(e, xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_LINK_STUB));
				put(e, xa_blr(16));
				rword(e, x->key);
				add_site(e, x, x->site, stub);
				continue;
			}
			/* IC: one stop exit per block, the slot (8-aligned), the miss path (ldr, blr: the slot is x30 - 16) */
			cat(e, XB_SZ_OOL_IC);
			cat(e, XB_SZ_PAD);
			if (e->n & 1u)
				put(e, xa_nop());
			cat(e, XB_SZ_OOL_IC);
			uint32_t slot = e->n, miss = slot + 2u;
			put(e, (uint32_t)XR_JTAB_EMPTY_KEY);
			put(e, (miss - slot) * 4u);
			fix19(e, x->site, slot);
			fix19(e, x->miss, miss);
			if (x->adr < e->n)
				e->code[x->adr] = xa_adr(16, (int32_t)(slot - x->adr) * 4);
			put(e, xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_IC_MISS));
			put(e, xa_blr(16));
			add_site(e, x, slot, miss);
			continue;
		}
		if (x->kind == XB_SITE_EXIT) {
			cat(e, XB_SZ_OOL_EXIT);
			uint32_t stub = e->n;
			if (x->site < e->n)
				e->code[x->site] = xa_b((int32_t)(stub - x->site) * 4);
			if (x->cb != 0xffffffffu)
				fix19(e, x->cb, stub);
			put(e, xa_adr(16, (int32_t)(x->site - e->n) * 4));
			put(e, xa_ldst(XA_STRX, 16, XB_REG_THREAD, XR_OFF_LINK_SITE));
			rmov(e, 1, x->key);
			exit_with_stop_check(e);
			add_site(e, x, x->site, stub);
			continue;
		}
		/* IC: the stop exit, the slot (8-aligned), the miss path */
		cat(e, XB_SZ_OOL_IC);
		fix19(e, x->cb, e->n);
		put(e, xa_movw(0, 2, 0, XB_EXIT_STOP, 0));
		exit_dispatch(e);
		cat(e, XB_SZ_PAD);
		if (e->n & 1u)
			put(e, xa_nop());
		cat(e, XB_SZ_OOL_IC);
		uint32_t slot = e->n, miss = slot + 2u;
		put(e, (uint32_t)XR_JTAB_EMPTY_KEY);
		put(e, (miss - slot) * 4u);			/* rel of an empty slot: the miss path */
		fix19(e, x->site, slot);
		fix19(e, x->miss, miss);
		if (x->adr < e->n)
			e->code[x->adr] = xa_adr(16, (int32_t)(slot - x->adr) * 4);
		put(e, xa_adr(16, (int32_t)(slot - e->n) * 4));
		put(e, xa_ldst(XA_STRX, 16, XB_REG_THREAD, XR_OFF_LINK_SITE));
		put(e, xa_movw(0, 2, 0, XB_EXIT_BRANCH, 0));
		jtab_address(e);
		put(e, xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_LOOKUP));
		put(e, xa_br(16));
		add_site(e, x, slot, miss);
	}
}

static int pure(uint32_t op)
{
	switch (op) {
	case XI_LOAD: case XI_STORE: case XI_LOADEX: case XI_STOREEX: case XI_SWAP: case XI_CLREX: case XI_SET:
	case XI_SETS: case XI_LABEL: case XI_BRANCH_IF: case XI_BRANCH_IFNOT: case XI_EXIT: case XI_EXIT_IND: case XI_SVC:
	case XI_FAULT: case XI_VFP_VECTOR: case XI_NOP:
		return 0;
	default:
		return 1;
	}
}

static void emit_op(em *e, uint32_t i)
{
	const xi_op *o = &e->b->ops[i];
	const xi_block *b = e->b;
	tinfo *T = e->t;
	e->cur = i;
	if (pure(o->op) && (!o->dst || !T[o->dst].uses) && (!o->dst2 || !T[o->dst2].uses))
		return;
	switch (o->op) {
	case XI_EXIT: case XI_EXIT_IND: case XI_FAULT:
		cat(e, XB_SZ_EXIT);
		break;
	case XI_HELPER: case XI_SVC: case XI_VFP_VECTOR:
		cat(e, XB_SZ_CALL);
		break;
	default:
		cat(e, XB_SZ_OP);
	}
	switch (o->op) {
	case XI_NOP:
		return;
	case XI_CONST:
		T[o->dst].loc = L_CONST;
		T[o->dst].cval = o->width == XI_W64 ? o->imm64 : o->a.imm;
		if ((e->opts & XB_OPT_RELOC) && o->width == XI_W32 && (o->imm64 & XI_CONST_GADDR))
			T[o->dst].flags |= F_GADDR;
		return;
	case XI_GET:
		emit_get(e, i, o);
		return;
	case XI_SET:
		emit_set(e, i, o);
		return;
	case XI_GETS: {
		define(e, o->dst);
		uint32_t r = dst_begin(e, o->dst, 0);
		if (o->a.imm < 32)
			put(e, xa_umov_s(r, (uint32_t)XB_GUEST_DREG(o->a.imm / 2), o->a.imm & 1));
		else
			put(e, xa_ldst(XA_LDRW, r, XB_REG_CTX, XG_OFF_D + 4u * o->a.imm));
		dst_end(e, o->dst, r);
		return;
	}
	case XI_SETS: {
		uint32_t v = fetch(e, o->src[0]);
		if (o->a.imm < 32)
			put(e, xa_ins_s((uint32_t)XB_GUEST_DREG(o->a.imm / 2), o->a.imm & 1, v));
		else
			put(e, xa_ldst(XA_STRW, v, XB_REG_CTX, XG_OFF_D + 4u * o->a.imm));
		return;
	}
	case XI_ADD: case XI_SUB:
		define(e, o->dst);
		emit_addsub(e, o, o->op == XI_ADD ? 0 : 2, o->width == XI_W64);
		return;
	case XI_ADDF: case XI_SUBF:
		define(e, o->dst);
		if ((e->opts & XB_OPT_FLAGS) && (!o->dst2 || !T[o->dst2].uses)) {
			emit_addsub(e, o, o->op == XI_ADDF ? 0 : 2, 0);	/* the flags are dead: the host's stay the guest's */
			return;
		}
		emit_addsub(e, o, o->op == XI_ADDF ? 1 : 3, 0);
		if (o->dst2 && T[o->dst2].uses)
			T[o->dst2].flags |= F_INFLAGS;
		e->hf_temp = o->dst2;
		e->hf_guest = 0;
		return;
	case XI_ADCF: case XI_SBCF: {
		define(e, o->dst);
		uint32_t a = fetch(e, o->src[0]), bb = fetch(e, o->src[1]);
		if (o->src[2] != e->hf_temp) {
			uint32_t c = fetch(e, o->src[2]);
			prepare_clobber(e, i);
			put(e, xa_msr_nzcv(c));
		} else {
			prepare_clobber(e, i);
		}
		uint32_t r = dst_begin(e, o->dst, 0);
		put(e, xa_adc(0, o->op == XI_ADCF ? 1 : 3, r, a, bb));
		dst_end(e, o->dst, r);
		if (o->dst2 && T[o->dst2].uses)
			T[o->dst2].flags |= F_INFLAGS;
		e->hf_temp = o->dst2;
		e->hf_guest = 0;
		return;
	}
	case XI_ADC: case XI_SBC: {
		define(e, o->dst);
		uint32_t a = fetch(e, o->src[0]), bb = fetch(e, o->src[1]);
		if (o->src[2] == e->hf_temp) {
			uint32_t r = dst_begin(e, o->dst, 0);
			put(e, xa_adc(0, o->op == XI_ADC ? 0 : 2, r, a, bb));
			dst_end(e, o->dst, r);
			return;
		}
		uint32_t c = fetch(e, o->src[2]);
		uint32_t s = scratch(e);
		uint32_t r = dst_begin(e, o->dst, 0);
		put(e, xa_ubfx(0, s, c, 29, 1));
		if (o->op == XI_ADC) {
			put(e, xa_addsub_r(0, 0, s, s, a, 0, 0));
			put(e, xa_addsub_r(0, 0, r, s, bb, 0, 0));
		} else {
			put(e, xa_addsub_i(0, 2, s, s, 1, 0));
			put(e, xa_addsub_r(0, 0, s, s, a, 0, 0));
			put(e, xa_addsub_r(0, 2, r, s, bb, 0, 0));
		}
		dst_end(e, o->dst, r);
		return;
	}
	case XI_AND: case XI_ORR: case XI_EOR: case XI_BIC:
		define(e, o->dst);
		emit_logic(e, o);
		return;
	case XI_NOT: {
		define(e, o->dst);
		int sf = o->width == XI_W64;
		uint32_t a = fetch(e, o->src[0]);
		uint32_t r = dst_begin(e, o->dst, 0);
		put(e, xa_log_r(sf, 3, r, XA_ZR, a, 0, 0));
		dst_end(e, o->dst, r);
		return;
	}
	case XI_LOGICF:
		if ((e->opts & XB_OPT_FLAGS) && T[o->dst].uses == 1 && i + 1u < b->nops && b->ops[i + 1u].op == XI_SET &&
		    b->ops[i + 1u].a.imm == XI_NZCV && b->ops[i + 1u].src[0] == o->dst) {
			emit_logicf_flags(e, i, o);
			return;
		}
		define(e, o->dst);
		emit_logicf(e, o);
		return;
	case XI_MUL: case XI_UMULL: case XI_SMULL: {
		define(e, o->dst);
		uint32_t a = fetch(e, o->src[0]), bb = fetch(e, o->src[1]);
		uint32_t r = dst_begin(e, o->dst, 0);
		if (o->op == XI_MUL)
			put(e, xa_madd(0, 0, r, a, bb, XA_ZR));
		else
			put(e, xa_maddl(o->op == XI_SMULL, r, a, bb, XA_ZR));
		dst_end(e, o->dst, r);
		return;
	}
	case XI_SPLIT_LO: case XI_SPLIT_HI: case XI_JOIN: case XI_CLZ: case XI_REV: case XI_REV16: case XI_REVSH:
	case XI_SXTB: case XI_SXTH: case XI_UXTB: case XI_UXTH: case XI_RRX: case XI_CMPEQ: case XI_CMPULT: {
		define(e, o->dst);
		uint32_t a = fetch(e, o->src[0]);
		uint32_t bb = o->src[1] ? fetch(e, o->src[1]) : XA_ZR;
		uint32_t r = dst_begin(e, o->dst, (o->op == XI_CMPEQ || o->op == XI_CMPULT) ? regmask(a) | regmask(bb) : 0);
		switch (o->op) {
		case XI_SPLIT_LO: put(e, xa_mov(0, r, a)); break;
		case XI_SPLIT_HI: put(e, xa_lsr_i(1, r, a, 32)); break;
		case XI_JOIN: put(e, xa_log_r(1, 2, r, bb, a, XA_LSL, 32)); break;
		case XI_CLZ: put(e, xa_dp1(0, XA_DP1_CLZ, r, a)); break;
		case XI_REV: put(e, xa_dp1(0, XA_DP1_REV32, r, a)); break;
		case XI_REV16: put(e, xa_dp1(0, XA_DP1_REV16, r, a)); break;
		case XI_REVSH:
			put(e, xa_dp1(0, XA_DP1_REV16, r, a));
			put(e, xa_bfm(0, 0, r, r, 0, 15));
			break;
		case XI_SXTB: put(e, xa_bfm(0, 0, r, a, 0, 7)); break;
		case XI_SXTH: put(e, xa_bfm(0, 0, r, a, 0, 15)); break;
		case XI_UXTB: put(e, xa_bfm(0, 2, r, a, 0, 7)); break;
		case XI_UXTH: put(e, xa_bfm(0, 2, r, a, 0, 15)); break;
		case XI_RRX: put(e, xa_extr(0, r, bb, a, 1)); break;
		case XI_CMPEQ:
			put(e, xa_log_r(0, 4, r, a, bb, 0, 0));
			put(e, xa_dp1(0, XA_DP1_CLZ, r, r));
			put(e, xa_lsr_i(0, r, r, 5));
			break;
		default:	/* CMPULT: both values are zero-extended in x registers */
			put(e, xa_addsub_r(1, 2, r, a, bb, 0, 0));
			put(e, xa_lsr_i(1, r, r, 63));
			break;
		}
		dst_end(e, o->dst, r);
		return;
	}
	case XI_LSL: case XI_LSR: case XI_ASR: case XI_ROR:
		define(e, o->dst);
		emit_shift(e, o);
		return;
	case XI_SHIFT_C:
		define(e, o->dst);
		emit_shift_c(e, o);
		return;
	case XI_SELECT: {
		define(e, o->dst);
		int sf = o->width == XI_W64;
		uint32_t c = fetch(e, o->src[0]), x1 = fetch(e, o->src[1]), x2 = fetch(e, o->src[2]);
		uint32_t r = dst_begin(e, o->dst, regmask(c) | regmask(x1));
		put(e, xa_mov(sf, r, x2));
		put(e, xa_cbz(0, 0, c, 8));
		put(e, xa_mov(sf, r, x1));
		dst_end(e, o->dst, r);
		return;
	}
	case XI_CONDTEST: {
		uint32_t cond = o->a.imm;
		if (cond >= 14) {
			T[o->dst].loc = L_CONST;
			T[o->dst].cval = 1;
			return;
		}
		int fused = T[o->dst].uses == 1 && i + 1 < b->nops &&
			(b->ops[i + 1].op == XI_BRANCH_IF || b->ops[i + 1].op == XI_BRANCH_IFNOT) && b->ops[i + 1].src[0] == o->dst;
		if (o->src[0] == e->hf_temp) {
			if (fused && e->hf_guest) {
				T[o->dst].loc = L_COND;
				T[o->dst].cval = cond;
				return;
			}
		} else {
			uint32_t c = fetch(e, o->src[0]);
			prepare_clobber(e, i);
			put(e, xa_msr_nzcv(c));
			e->hf_temp = o->src[0];
		}
		define(e, o->dst);
		uint32_t r = dst_begin(e, o->dst, 0);
		put(e, xa_cset(r, cond));
		dst_end(e, o->dst, r);
		return;
	}
	case XI_LOAD: case XI_STORE: case XI_LOADEX: case XI_STOREEX: case XI_SWAP:
		emit_mem(e, i, o);
		return;
	case XI_CLREX:
		put(e, xa_ldst(XA_STRW, XA_ZR, XB_REG_CTX, XG_OFF_EXCL_VALID));
		return;
	case XI_LABEL: {
		if (e->csel_on && o->a.imm == e->csel_label)
			e->csel_on = 0;
		e->al_valid = 0;
		e->grp_valid = 0;
		gh_release(e);
		restore_flags(e, i);
		for (uint32_t k = 0; k < e->nfix; k++) {
			fixup *f = &e->fix[k];
			if (f->label != o->a.imm || f->pos == 0xffffffffu)
				continue;
			int32_t off = (int32_t)(e->n - f->pos) * 4;
			if (f->pos < e->n) {
				uint32_t w = e->code[f->pos];
				if (f->kind == 1)
					w = xa_b(off);
				else if (!xa_fits(off, 19))
					fail(e, XB_FULL);
				else
					w = (w & ~(0x7ffffu << 5)) | ((uint32_t)(off >> 2) & 0x7ffffu) << 5;
				e->code[f->pos] = w;
			}
			f->pos = 0xffffffffu;
		}
		e->hf_temp = 0;
		e->saved = 0;
		return;
	}
	case XI_BRANCH_IF: case XI_BRANCH_IFNOT: {
		e->al_valid = 0;
		int want = o->op == XI_BRANCH_IF;
		uint64_t c;
		uint32_t w, kind = 0;
		tinfo *t = &T[o->src[0]];
		if (is_const(e, o->src[0], &c)) {
			if ((c != 0) != want)
				return;
			restore_flags(e, i);
			w = xa_b(0);
			kind = 1;
		} else if (t->loc == L_COND) {
			restore_flags(e, i);	/* a no-op: fusion requires the guest flags */
			if (e->dead[i] & CSEL_SKIP) {
				/* XB_OPT_CSEL: no branch; the skip's SET is a csel on the condition the body runs under (IFNOT
				 * branches when the condition fails, IF when it holds) */
				e->csel_on = 1;
				e->csel_label = o->a.imm;
				e->csel_cond = want ? (uint32_t)t->cval ^ 1u : (uint32_t)t->cval;
				return;
			}
			w = xa_bcond(want ? (uint32_t)t->cval : (uint32_t)t->cval ^ 1u, 0);
		} else {
			uint32_t r = fetch(e, o->src[0]);
			restore_flags(e, i);
			w = xa_cbz(0, want, r, 0);
		}
		if (e->hf_temp && (T[e->hf_temp].flags & F_INFLAGS) && T[e->hf_temp].last > i)
			materialize(e, e->hf_temp);
		if (e->nfix >= e->maxfix) {
			fail(e, XB_NO_WORK);
			return;
		}
		fixup f = { e->n, (uint16_t)o->a.imm, (uint16_t)kind };
		e->fix[e->nfix++] = f;
		put(e, w);
		return;
	}
	case XI_EXIT: {
		restore_flags(e, i);
		uint32_t key = ((e->opts & XB_OPT_RSTACK) && o->a.exit.kind == XI_EXIT_CALL) ? call_key(e, o) : 0u;
		int32_t li = key ? rs_push(e) : -1;
		uint32_t xs = rs_before_exit(e, li, o, key);
		if (e->opts & XB_OPT_CHAIN) {
			chain_exit(e, o);
		} else {
			rmov(e, 1, o->a.exit.target | (o->a.exit.thumb ? 1u : 0u));
			exit_with_stop_check(e);
		}
		rs_landing(e, li, xs, o, key);
		return;
	}
	case XI_EXIT_IND: {
		uint32_t v = fetch(e, o->src[0]);
		restore_flags(e, i);
		if (o->a.exit.interwork == XI_IW_BIT0)
			put(e, xa_mov(0, 1, v));
		else if (o->a.exit.thumb)
			put(e, xa_log_i(0, 1, 1, v, (uint32_t)xa_bitmask(1, 0)));
		else
			put(e, xa_log_i(0, 0, 1, v, (uint32_t)xa_bitmask(0xfffffffcu, 0)));
		uint32_t key = 0;
		int32_t li = -1;
		if (e->opts & XB_OPT_RSTACK) {
			if (o->a.exit.kind == XI_EXIT_CALL) {
				key = call_key(e, o);
				li = key ? rs_push(e) : -1;
			} else if (o->a.exit.kind == XI_EXIT_RETURN) {
				rs_pop(e);
			}
		}
		uint32_t xs = rs_before_exit(e, li, o, key);
		if (e->opts & XB_OPT_IC)
			ic_exit(e, o);
		else
			exit_with_stop_check(e);
		rs_landing(e, li, xs, o, key);
		return;
	}
	case XI_FAULT:
		restore_flags(e, i);
		fault_exit(e, o->insn, o->a.imm == XI_FAULT_BKPT ? XG_EXC_BKPT : XG_EXC_UNDEF, XA_ZR);
		return;
	case XI_SVC: {
		const xi_insninfo *ii = &b->insns[o->insn];
		if (e->opts & XB_OPT_SVC_EXIT) {
			/* the lifter ends a block after an svc with a constant exit to the next instruction: the stub leaves
			 * to the dispatcher instead (at ctx->r[15] after exec), so that exit is never emitted */
			if (i + 1u >= b->nops || b->ops[i + 1u].op != XI_EXIT) {
				fail(e, XB_BAD);
				return;
			}
			restore_flags(e, i);
			movimm(e, 1, o->a.imm, 0);
			rmov(e, 2, ii->addr + ii->size + (ii->thumb ? 1u : 0u));
			if (e->opts & XB_OPT_SVC_FAST) {
				/* speed round 3: the stub returns here when exec left the thread where it was; the constant
				 * exit that follows is emitted (a link site: chained to the next block) */
				put(e, xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_SVC_FAST));
				put(e, xa_blr(16));
				e->hf_guest = 1;	/* the stub reloads the guest state, NZCV included (as xb_a64_call) */
				e->hf_temp = 0;
				e->saved = 0;
				return;
			}
			put(e, xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_SVC));
			put(e, xa_br(16));
			e->skip_next = 1;
			return;
		}
		restore_flags(e, i);
		rmov(e, 16, ii->addr + ii->size);
		put(e, xa_ldst(XA_STRW, 16, XB_REG_CTX, XG_OFF_R + 60));
		put(e, xa_mov(1, 0, XB_REG_CTX));
		movimm(e, 1, o->a.imm, 0);
		put(e, xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_EXEC));
		call_out(e);
		return;
	}
	case XI_VFP_VECTOR:
		restore_flags(e, i);
		put(e, xa_mov(1, 0, XB_REG_CTX));
		movimm(e, 1, o->a.imm, 0);
		put(e, xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_HELPERS));
		put(e, xa_ldst(XA_LDRX, 16, 16, 8u * XB_A64_H_VECTOR));
		call_out(e);
		return;
	case XI_HELPER: {
		restore_flags(e, i);
		uint32_t src[3];
		for (uint32_t k = 0; k < 3; k++)
			src[k] = o->src[k] ? fetch(e, o->src[k]) : XA_ZR;
		uint32_t aux = o->src[3] ? fetch(e, o->src[3]) : XA_ZR;
		put(e, xa_ldst(XA_STRW, aux, XB_REG_THREAD, XR_OFF_AUX));
		helper_args(e, src);
		put(e, xa_addsub_i(1, 0, 3, XB_REG_THREAD, XR_OFF_AUX, 0));
		put(e, xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_HELPERS));
		put(e, xa_ldst(XA_LDRX, 16, 16, 8u * (o->a.imm < XB_A64_NHELPERS ? o->a.imm : 0)));
		call_out(e);
		e->busy = 0;	/* every scratch was clobbered by the call */
		define(e, o->dst);
		if (o->dst && T[o->dst].uses) {
			uint32_t r = dst_begin(e, o->dst, 0);
			put(e, xa_mov(o->width == XI_W64, r, 0));
			dst_end(e, o->dst, r);
		}
		define(e, o->dst2);
		if (o->dst2 && T[o->dst2].uses) {
			uint32_t r = dst_begin(e, o->dst2, 0);
			put(e, xa_ldst(XA_LDRW, r, XB_REG_THREAD, XR_OFF_AUX));
			dst_end(e, o->dst2, r);
		}
		return;
	}
	default:
		fail(e, XB_BAD);
	}
}

/* ------------------------------------------------------------------ entry points */

xb_status xb_a64_emit_block(const xi_block *b, xb_out *out, const xb_work *work)
{
	if (!b || !out || !work || xi_verify(b) != XI_OK)
		return XB_BAD;
	out->code_used = 0;
	out->lit_end = 0;
	out->nfaults = 0;
	out->body_insns = 0;
	out->nsites = 0;
	out->nrelocs = 0;
	out->ncsel = 0;
	if (out->opts & ~(uint32_t)XB_OPT_ALL)
		return XB_UNSUPPORTED;
	uint64_t need = (uint64_t)sizeof(tinfo) * (b->ntemps + 1u) + (uint64_t)sizeof(fixup) * b->nops +
		(uint64_t)sizeof(stub) * 2u * b->nops + (uint64_t)sizeof(xstub) * 2u * b->nops + (uint64_t)sizeof(land) * b->nops +
		(uint64_t)b->nops + 64u;
	if (need > work->size || ((uintptr_t)work->mem & 7u))
		return XB_NO_WORK;
	em E;
	em *e = &E;
	uint8_t *p = work->mem;
	*e = (em){ 0 };
	e->b = b;
	e->code = (uint32_t *)(void *)out->code;
	e->max = out->code_size / 4u;
	e->out = out;
	e->t = (tinfo *)(void *)p;
	p += sizeof(tinfo) * (b->ntemps + 1u);
	e->fix = (fixup *)(void *)p;
	e->maxfix = b->nops;
	p += sizeof(fixup) * b->nops;
	e->st = (stub *)(void *)p;
	e->maxst = 2u * b->nops;
	p += sizeof(stub) * 2u * b->nops;
	e->xs = (xstub *)(void *)p;
	e->maxxs = 2u * b->nops;		/* the exits and (XB_OPT_RSTACK) the calls' landings */
	p += sizeof(xstub) * 2u * b->nops;
	e->ld = (land *)(void *)p;
	e->maxld = b->nops;
	p += sizeof(land) * b->nops;
	e->dead = p;
	for (uint32_t i = 0; i < b->nops; i++)
		e->dead[i] = 0;
	e->opts = out->opts;
	e->ic_stop = 0xffffffffu;
	e->gh_reg = 0xff;
	e->hf_guest = 1;
	prepass(e);
	for (uint32_t i = 0; i < b->nops && e->err == XB_OK; i++) {
		const xi_op *o = &b->ops[i];
		e->busy = 0;
		if (e->skip_next) {
			e->skip_next = 0;
			continue;
		}
		if (e->dead[i] & DEAD_OP)
			continue;
		emit_op(e, i);
		if (e->gh_reg != 0xff && i >= e->grp_last)
			gh_release(e);	/* the group's host base is dead after its last member */
		for (uint32_t k = 0; k < 4; k++) {
			xi_temp x = o->src[k];
			if (x && e->t[x].last == i && e->t[x].loc != L_CONST)
				release(e, x);
		}
		if (o->dst && !e->t[o->dst].uses && e->t[o->dst].loc != L_PIN)
			release(e, o->dst);
		if (o->dst2 && !e->t[o->dst2].uses)
			release(e, o->dst2);
	}
	out->body_insns = e->n;
	cat(e, XB_SZ_OOL_FAULT);
	/* out-of-line fault stubs for the access checks (plan 5.5: the state is the one before the instruction) */
	for (uint32_t k = 0; k < e->nst && e->err == XB_OK; k++) {
		const stub *s = &e->st[k];
		int32_t off = (int32_t)(e->n - s->pos) * 4;
		if (!xa_fits(off, s->tb ? 14 : 19)) {
			fail(e, XB_FULL);
			break;
		}
		if (s->pos < e->n) {
			uint32_t w = e->code[s->pos];
			if (s->tb)
				w = (w & ~(0x3fffu << 5)) | ((uint32_t)(off >> 2) & 0x3fffu) << 5;
			else
				w = (w & ~(0x7ffffu << 5)) | ((uint32_t)(off >> 2) & 0x7ffffu) << 5;
			e->code[s->pos] = w;
		}
		e->st[k].at = e->n;
		if (e->opts & XB_OPT_COMPACT) {
			uint32_t same = k;
			for (uint32_t j = 0; j < k && same == k; j++)
				if (e->st[j].insn == s->insn && e->st[j].exc == s->exc && e->st[j].areg == s->areg)
					same = j;
			if (same != k) {	/* the same stub (same instruction, kind, address register): share it */
				int32_t o2 = (int32_t)(e->st[same].at - s->pos) * 4;
				if (s->pos < e->n) {
					uint32_t w = e->code[s->pos];
					if (s->tb)
						w = (w & ~(0x3fffu << 5)) | ((uint32_t)(o2 >> 2) & 0x3fffu) << 5;
					else
						w = (w & ~(0x7ffffu << 5)) | ((uint32_t)(o2 >> 2) & 0x7ffffu) << 5;
					e->code[s->pos] = w;
				}
				e->st[k].at = e->st[same].at;
				continue;
			}
		}
		fault_exit(e, s->insn, s->exc, s->areg);
	}
	emit_xstubs(e);
	/* a full buffer first: once put() stops writing, e->n stops moving and the layout invariants that compare
	 * positions (rs_landing's "the landing two words after the bl", the landing's site kind) fail as XB_BAD. Bug
	 * 2026-12-02 (Pixel, the 808's SettingsUtility.dll, a Thumb block ending in a call, XR_OPT_P3B 0x6eff): a
	 * code window under 228 bytes at the end of a region gave XB_BAD, which rt takes for a broken block and stops the
	 * phone; XB_FULL makes it move on to the next extent. A genuine XB_BAD shows again in a larger window */
	if (e->full)
		return XB_FULL;
	if (e->err != XB_OK)
		return e->err;
	out->code_used = e->n * 4u;
	if (out->stats) {
		for (uint32_t c = 0; c < XB_SZ_COUNT; c++)
			out->stats->insns[c] += e->sz[c];
		out->stats->blocks++;
		out->stats->faults += out->nfaults;
		out->stats->sites += out->nsites;
	}
	return XB_OK;
}

const xb_fault_entry *xb_a64_find_fault(const xb_fault_entry *tab, uint32_t n, uint32_t host_off)
{
	uint32_t lo = 0, hi = n;
	while (lo < hi) {
		uint32_t mid = (lo + hi) / 2;
		if (tab[mid].host_off < host_off)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < n && tab[lo].host_off == host_off ? &tab[lo] : 0;
}

xb_status xb_a64_read_state(const xb_hostctx *hc, const xb_fault_entry *fe, xg_context *out)
{
	const xg_context *ctx = (const xg_context *)(uintptr_t)hc->x[XB_REG_CTX];
	if (!ctx || !fe)
		return XB_BAD;
	*out = *ctx;
	for (uint32_t r = 0; r < 15; r++)
		out->r[r] = (uint32_t)hc->x[XB_GUEST_REG(r)];
	out->r[15] = fe->guest_pc;
	out->cpsr = (ctx->cpsr & 0x0fffffffu & ~(uint32_t)XG_CPSR_T) | ((uint32_t)hc->pstate & 0xf0000000u) |
		(fe->thumb ? (uint32_t)XG_CPSR_T : 0);
	for (uint32_t d = 0; d < 16; d++)
		out->d[d] = hc->vlo[XB_GUEST_DREG(d)];
	return XB_OK;
}

uint32_t xb_a64_fault_address(const xb_hostctx *hc, const xb_fault_entry *fe)
{
	return fe->addr_reg < 31 ? (uint32_t)hc->x[fe->addr_reg] + (uint32_t)(int32_t)fe->addr_off : 0;
}

void xb_a64_fault_resume(xb_hostctx *hc, const xb_fault_entry *fe, xr_thread *t, uint32_t exc, uint32_t addr)
{
	t->fault = exc | ((uint32_t)fe->insn << 8);
	t->fault_addr = addr;
	hc->x[0] = XB_EXIT_FAULT;
	hc->x[1] = fe->guest_pc | (fe->thumb ? 1u : 0u);
	hc->pc = (uint64_t)(uintptr_t)t->dispatch;
}

void xb_a64_retry_resume(xb_hostctx *hc, const xb_fault_entry *fe, xr_thread *t)
{
	hc->x[0] = XB_EXIT_BRANCH;
	hc->x[1] = fe->guest_pc | (fe->thumb ? 1u : 0u);
	hc->pc = (uint64_t)(uintptr_t)t->dispatch;
}

uint32_t xb_a64_emit_region_stubs(uint8_t *at, uint32_t room)
{
	/* the inline exits' link trampoline; at RS_PUSH_AT the shadow return stack's push (XB_OPT_RSTACK): reached by `bl`
	 * from a call (x30 = the call's exit, x30 + 4 its landing, x15 = the guest lr = the return key): push {x15, x30 + 4};
	 * an overflow (sp with bit 10 set) empties the stack and pushes again; ret to the exit. x16, x17 free, NZCV kept */
	const uint32_t st[11] = {
		xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_LINK_INLINE), xa_br(16),
		xa_addsub_i(1, 0, 17, 30, 4, 0), xa_stp_push16(15, 17), xa_mov_from_sp(16), xa_tbz(1, 16, 10, 8),
		xa_ret(),
		xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_RS_BASE), xa_mov_to_sp(16), xa_stp_push16(15, 17), xa_ret()
	};
	_Static_assert(RS_PUSH_AT == 8u, "the push routine follows the two-word link trampoline");
	if (!at || room < sizeof st || ((uintptr_t)at & 3u))
		return 0;
	uint32_t *w = (uint32_t *)(void *)at;
	for (uint32_t i = 0; i < sizeof st / 4u; i++)
		w[i] = st[i];
	xb_a64_flush_icache(at, sizeof st);
	return (uint32_t)sizeof st;
}

uint32_t xb_a64_emit_landing(uint8_t *at, uint32_t room)
{
	const uint32_t landing[3] = {
		xa_movw(0, 2, 0, XB_EXIT_BRANCH, 0), xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_DISPATCH), xa_br(16)
	};
	if (!at || room < sizeof landing || ((uintptr_t)at & 3u))
		return 0;
	uint32_t *w = (uint32_t *)(void *)at;
	for (uint32_t i = 0; i < 3; i++)
		w[i] = landing[i];
	xb_a64_flush_icache(at, sizeof landing);
	return (uint32_t)sizeof landing;
}

/* the inline exit's unlinked form: `bl` to the region trampoline */
static xb_status put_bl(uint8_t *site, const uint8_t *to)
{
	int64_t off = (int64_t)((intptr_t)to - (intptr_t)site);
	if (!to || off < -(1ll << 27) || off >= (1ll << 27) || (off & 3))
		return XB_FULL;
	__atomic_store_n((uint32_t *)(void *)site, xa_bl((int32_t)off), __ATOMIC_RELEASE);
	return XB_OK;
}

xb_status xb_a64_patch_link(uint8_t *code, const xb_exit_site *s, const uint8_t *target, uint32_t key,
                            const uint8_t *rstub)
{
	if (!code || !s)
		return XB_BAD;
	uint8_t *site = code + s->host_off;
	if (s->kind == XB_SITE_EXIT_BL) {
		/* linked: `b target` (B and BL are both in the Arm ARM's concurrently modifiable set); unlinked: `bl` again */
		xb_status st;
		if (target) {
			int64_t off = (int64_t)((intptr_t)target - (intptr_t)site);
			if (off < -(1ll << 27) || off >= (1ll << 27) || (off & 3))
				return XB_FULL;
			__atomic_store_n((uint32_t *)(void *)site, xa_b((int32_t)off), __ATOMIC_RELEASE);
			st = XB_OK;
		} else {
			st = put_bl(site, rstub);
		}
		if (st == XB_OK)
			xb_a64_flush_icache(site, 4);
		return st;
	}
	if (s->kind == XB_SITE_EXIT || s->kind == XB_SITE_EXIT_BACK) {
		const uint8_t *to = target ? target : code + s->stub_off;
		int64_t off = (int64_t)((intptr_t)to - (intptr_t)site);
		if (off < -(1ll << 27) || off >= (1ll << 27) || (off & 3))
			return XB_FULL;
		/* one aligned 4-byte store: another core runs either the old or the new branch (Arm ARM: B is in the list of
		 * instructions that may be modified concurrently), then the I-cache maintenance (dc cvau / ic ivau reach
		 * every core of the inner shareable domain) */
		__atomic_store_n((uint32_t *)(void *)site, xa_b((int32_t)off), __ATOMIC_RELEASE);
		xb_a64_flush_icache(site, 4);
		return XB_OK;
	}
	if (s->kind == XB_SITE_IC) {
		const uint8_t *to = target ? target : code + s->stub_off;
		int64_t rel = (int64_t)((intptr_t)to - (intptr_t)site);
		if (rel < -(1ll << 31) || rel >= (1ll << 31) || ((uintptr_t)site & 7u))
			return XB_FULL;
		uint64_t w = (uint64_t)(target ? key : (uint32_t)XR_JTAB_EMPTY_KEY) | (uint64_t)(uint32_t)(int32_t)rel << 32;
		__atomic_store_n((uint64_t *)(void *)site, w, __ATOMIC_RELEASE);	/* data: read by ldr, no I-cache work */
		return XB_OK;
	}
	return XB_BAD;
}

xb_status xb_a64_relocate(uint8_t *code, uint32_t code_size, const xb_exit_site *s, const uint8_t *jtab,
                          const uint8_t *rstub)
{
	if (!code || !s)
		return XB_BAD;
	if (s->kind == XB_SITE_EXIT)
		return XB_OK;
	if (s->kind == XB_SITE_EXIT_BL || s->kind == XB_SITE_EXIT_BACK) {
		/* the `bl` to this region's trampoline (a stored unit: another region's): the inline site, or the stub */
		uint32_t at = s->kind == XB_SITE_EXIT_BL ? s->host_off : s->stub_off;
		/* XB_OPT_RSTACK: a call's landing (EXIT_BL) names its push's `bl` to the region routine two words before it */
		int push = s->kind == XB_SITE_EXIT_BL && s->stub_off + 8u == s->host_off;
		if ((at & 3u) || at + 4u > code_size || at + 4u < at ||
		    (s->kind == XB_SITE_EXIT_BL && s->stub_off != s->host_off && !push) || (s->host_off & 3u) ||
		    s->host_off + 4u > code_size)
			return XB_BAD;
		if (push) {
			uint32_t *pw = (uint32_t *)(void *)(code + s->stub_off);
			if ((*pw & 0xfc000000u) != 0x94000000u)
				return XB_BAD;
			if (!rstub)
				*pw = xa_bl(0);
			else if (put_bl(code + s->stub_off, rstub + RS_PUSH_AT) != XB_OK)
				return XB_BAD;
		}
		uint32_t w = *(const uint32_t *)(const void *)(code + at);
		if ((w & 0xfc000000u) != 0x94000000u && (s->kind == XB_SITE_EXIT_BACK || (w & 0xfc000000u) != 0x14000000u))
			return XB_BAD;
		if (!rstub) {	/* the canonical form a stored unit holds: `bl .` */
			*(uint32_t *)(void *)(code + at) = xa_bl(0);
			return XB_OK;
		}
		return put_bl(code + at, rstub) == XB_OK ? XB_OK : XB_BAD;
	}
	if (s->kind != XB_SITE_IC)
		return XB_BAD;
	if ((s->stub_off & 3u) || s->stub_off + 8u > code_size || s->stub_off + 8u < s->stub_off)
		return XB_BAD;
	const uint32_t *m = (const uint32_t *)(const void *)(code + s->stub_off);
	if (m[0] == xa_ldst(XA_LDRX, 16, XB_REG_THREAD, XR_OFF_IC_MISS) && m[1] == xa_blr(16))
		return XB_OK;	/* XB_OPT_COMPACT: the miss path takes the table from xr_thread.jtab (no address in the code) */
	uint32_t at = s->stub_off + IC_JTAB_AT;
	if (at < s->stub_off || at + 8u > code_size)
		return XB_BAD;
	uint32_t *w = (uint32_t *)(void *)(code + at);
	/* what the emitter put there: adrp x2 + add x2, x2, #lo12, or the canonical movz x2, #0; nop */
	int ok = ((w[0] & 0x9f00001fu) == 0x90000002u && (w[1] & 0xffc003ffu) == 0x91000042u) ||
	         (w[0] == xa_movw(1, 2, 2, 0, 0) && w[1] == xa_nop());
	if (!ok)
		return XB_BAD;
	uint32_t nw[2];
	if (!jtab_words(code + at, jtab, nw))
		return XB_FULL;
	w[0] = nw[0];
	w[1] = nw[1];
	return XB_OK;	/* the caller flushes the I-cache (it writes the whole block) */
}

/* P4b: a relocation's value (XB_RELOC_MOVW: movz wR, #lo; movk wR, #hi, lsl #16, one register; WORD: the word) */
uint32_t xb_a64_reloc_value(const uint8_t *code, uint32_t code_size, const xb_reloc *r, int *ok)
{
	*ok = 0;
	if (!code || !r || (r->host_off & 3u) || r->kind > XB_RELOC_DATA)
		return 0;
	uint32_t n = r->form == XB_RELOC_MOVW ? 8u : r->form == XB_RELOC_WORD ? 4u : 0u;
	if (!n || r->host_off > code_size || code_size - r->host_off < n)
		return 0;
	const uint32_t *w = (const uint32_t *)(const void *)(code + r->host_off);
	if (r->form == XB_RELOC_WORD) {
		*ok = 1;
		return w[0];
	}
	if ((w[0] & 0xffe00000u) != 0x52800000u || (w[1] & 0xffe00000u) != 0x72a00000u || (w[0] & 31u) != (w[1] & 31u))
		return 0;
	*ok = 1;
	return ((w[0] >> 5) & 0xffffu) | ((w[1] >> 5) & 0xffffu) << 16;
}

xb_status xb_a64_reloc_apply(uint8_t *code, uint32_t code_size, const xb_reloc *r, uint32_t delta)
{
	int ok;
	uint32_t v = xb_a64_reloc_value(code, code_size, r, &ok) + delta;
	if (!ok)
		return XB_BAD;
	uint32_t *w = (uint32_t *)(void *)(code + r->host_off);
	if (r->form == XB_RELOC_WORD) {
		w[0] = v;
		return XB_OK;
	}
	uint32_t rd = w[0] & 31u;
	w[0] = xa_movw(0, 2, rd, v & 0xffffu, 0);
	w[1] = xa_movw(0, 3, rd, v >> 16, 1);
	return XB_OK;	/* the caller flushes the I-cache (it writes the whole block) */
}

const uint8_t *xb_a64_site_target(const uint8_t *code, const xb_exit_site *s)
{
	if (!code || !s)
		return 0;
	const uint8_t *site = code + s->host_off;
	if (s->kind == XB_SITE_IC) {
		uint64_t w = __atomic_load_n((const uint64_t *)(const void *)site, __ATOMIC_RELAXED);
		return (uint32_t)w == (uint32_t)XR_JTAB_EMPTY_KEY ? 0 : site + (int32_t)(uint32_t)(w >> 32);
	}
	uint32_t w = __atomic_load_n((const uint32_t *)(const void *)site, __ATOMIC_RELAXED);
	if ((w & 0xfc000000u) != 0x14000000u)
		return 0;		/* XB_SITE_EXIT_BL unlinked: `bl` to the region's trampoline */
	int32_t off = (int32_t)(w << 6) >> 4;	/* imm26 * 4, sign-extended */
	const uint8_t *t = site + off;
	if (s->kind != XB_SITE_EXIT_BL && t == code + s->stub_off)
		return 0;		/* unlinked: `b` to its own stub */
	return t;
}

static const xb_pinned pinned = {
	{ 9, 10, 11, 12, 19, 20, 21, 22, 23, 24, 25, 26, 13, 14, 15, -1 },
	{ 16, 17, 18, 19, 20, 21, 22, 23, 8, 9, 10, 11, 12, 13, 14, 15,
	  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 },
	XB_REG_CTX, XB_REG_THREAD, 1, 0
};

const xb_backend xb_a64_backend = {
	"a64", xb_a64_emit_block, xb_a64_emit_landing, xb_a64_patch_link, xb_a64_find_fault, xb_a64_read_state,
	xb_a64_fault_resume, &pinned, xb_a64_run, xb_a64_flush_icache, xb_a64_retry_resume, xb_a64_exit, xb_a64_call,
	xb_a64_helpers, 8, xb_a64_fault_address, xb_a64_svc_exit, xb_a64_lookup, XB_OPT_ALL, 1u << 27, xb_a64_relocate,
	xb_a64_fault_stub, xb_a64_link_stub, xb_a64_ic_miss, xb_a64_recheck_stub, XB_A64_CODE_VERSION,
	xb_a64_emit_region_stubs, xb_a64_link_inline, xb_a64_site_target, xb_a64_rs_ovf, xb_a64_reloc_apply,
	xb_a64_svc_fast
};

/* xi_lift.c: the lifter, xd_insn -> IR (module `ir`, hosted-arm64 plan 5.2, 5.3). Semantics as the ARM1176 runs user
 * mode code (ARMv6K, ARM DDI 0100I): conditional execution as a skip, flags as NZCV values, every guest-state write of
 * an instruction after its memory accesses (the recovery contract in xi.h). Rare semantics go to helpers (XI_HELPER).
 * Original work for qembian. */
#include "xi.h"

typedef struct lift {
	xi_block *b;
	const xd_insn *d;
	uint16_t insn;
	uint8_t helper;		/* an XI_HELPER was emitted for this instruction */
	uint8_t ended;		/* the instruction ends the block (exit or fault emitted, unconditionally) */
	xi_status st;		/* XI_OK, XI_FULL (arena), XI_UNSUPPORTED */
} lift;

/* ---------------------------------------------------------------- emitting */

static xi_temp tnew(lift *L)
{
	xi_temp t = xi_new_temp(L->b);
	if (t == XI_NONE && L->st == XI_OK)
		L->st = XI_FULL;
	return t;
}

/* the general emitter: returns dst (a new temp when want_dst) */
static xi_temp E(lift *L, uint32_t opc, uint32_t width, int want_dst, xi_temp s0, xi_temp s1, xi_temp s2, uint32_t imm)
{
	xi_op o = { 0 };
	o.op = (uint8_t)opc;
	o.width = (uint8_t)width;
	o.insn = L->insn;
	o.src[0] = s0;
	o.src[1] = s1;
	o.src[2] = s2;
	o.a.imm = imm;
	if (want_dst)
		o.dst = tnew(L);
	if (L->st == XI_OK && xi_emit(L->b, &o) != XI_OK)
		L->st = XI_FULL;
	return o.dst;
}

#define E1(L, opc, a) E(L, opc, XI_W32, 1, a, XI_NONE, XI_NONE, 0)
#define E2(L, opc, a, b) E(L, opc, XI_W32, 1, a, b, XI_NONE, 0)

static xi_temp cst(lift *L, uint32_t v)
{
	return E(L, XI_CONST, XI_W32, 1, XI_NONE, XI_NONE, XI_NONE, v);
}

/* a guest address derived from the instruction's own address (XI_CONST_GADDR: relocatable units, P4b) */
static xi_temp acst(lift *L, uint32_t v)
{
	xi_op o = { 0 };
	o.op = XI_CONST;
	o.width = XI_W32;
	o.insn = L->insn;
	o.a.imm = v;
	o.imm64 = XI_CONST_GADDR;
	o.dst = tnew(L);
	if (L->st == XI_OK && xi_emit(L->b, &o) != XI_OK)
		L->st = XI_FULL;
	return o.dst;
}

/* a slot no GET/SET may name (xi_verify: pc, the gap after XI_E, past the register file): reached only by UNPREDICTABLE
 * encodings that name pc or run past d31 as a plain register (found by the fuzzer, 2026-12-03: VMOV r10, pc, d14 was an
 * XI_BAD block, a kernel fault on the phone); the instruction is unsupported, the block ends before it. Real pc writes
 * go through wreg / wpc_load */
static int bad_slot(lift *L, uint32_t slot)
{
	if (slot != 15 && !(slot > XI_E && slot < XI_D0) && slot < XI_SLOT_COUNT)
		return 0;
	if (L->st == XI_OK)
		L->st = XI_UNSUPPORTED;
	return 1;
}

static xi_temp get(lift *L, uint32_t slot)
{
	if (bad_slot(L, slot))
		return XI_NONE;
	return E(L, XI_GET, slot >= XI_D0 ? XI_W64 : XI_W32, 1, XI_NONE, XI_NONE, XI_NONE, slot);
}

static void set(lift *L, uint32_t slot, xi_temp v)
{
	if (bad_slot(L, slot))
		return;
	E(L, XI_SET, XI_W32, 0, v, XI_NONE, XI_NONE, slot);
}

static xi_temp gets(lift *L, uint32_t s)
{
	if (s >= 64)
		return bad_slot(L, XI_SLOT_COUNT), XI_NONE;
	return E(L, XI_GETS, XI_W32, 1, XI_NONE, XI_NONE, XI_NONE, s);
}

static void sets(lift *L, uint32_t s, xi_temp v)
{
	if (s >= 64) {
		bad_slot(L, XI_SLOT_COUNT);
		return;
	}
	E(L, XI_SETS, XI_W32, 0, v, XI_NONE, XI_NONE, s);
}

/* two-result ops (the *F forms, helpers): returns dst, *d2 = dst2 */
static xi_temp E_2(lift *L, uint32_t opc, uint32_t width, xi_temp s0, xi_temp s1, xi_temp s2, xi_temp s3, uint32_t imm,
                   xi_temp *d2)
{
	xi_op o = { 0 };
	o.op = (uint8_t)opc;
	o.width = (uint8_t)width;
	o.insn = L->insn;
	o.src[0] = s0;
	o.src[1] = s1;
	o.src[2] = s2;
	o.src[3] = s3;
	o.a.imm = imm;
	o.dst = tnew(L);
	o.dst2 = d2 ? tnew(L) : XI_NONE;
	if (d2)
		*d2 = o.dst2;
	if (opc == XI_HELPER)
		L->helper = 1;
	if (L->st == XI_OK && xi_emit(L->b, &o) != XI_OK)
		L->st = XI_FULL;
	return o.dst;
}

static xi_temp helper(lift *L, uint32_t id, uint32_t width, xi_temp a, xi_temp b, xi_temp c, xi_temp aux, xi_temp *out2)
{
	return E_2(L, XI_HELPER, width, a, b, c, aux, id, out2);
}

static xi_temp mem(lift *L, uint32_t opc, uint32_t kind, uint32_t flags, xi_temp base, xi_temp off, int32_t imm,
                   xi_temp val)
{
	xi_op o = { 0 };
	o.op = (uint8_t)opc;
	o.width = kind == XI_MEM_U64 && opc != XI_STOREEX ? XI_W64 : XI_W32;	/* a strex result is 0/1 (review 2026-12-02: strexd's was W64) */
	o.insn = L->insn;
	o.src[0] = base;
	o.src[1] = off;
	o.src[2] = val;
	o.a.mem.kind = (uint8_t)kind;
	o.a.mem.flags = (uint8_t)flags;
	o.a.mem.offset = imm;
	if (opc != XI_STORE)
		o.dst = tnew(L);
	if (L->st == XI_OK && xi_emit(L->b, &o) != XI_OK)
		L->st = XI_FULL;
	return o.dst;
}

static uint32_t label(lift *L)
{
	return L->b->nlabels++;
}

static void place(lift *L, uint32_t l)
{
	E(L, XI_LABEL, XI_W32, 0, XI_NONE, XI_NONE, XI_NONE, l);
}

static void exit_to(lift *L, uint32_t target, int thumb, uint32_t kind)
{
	xi_op o = { 0 };
	o.op = XI_EXIT;
	o.insn = L->insn;
	o.a.exit.target = target;
	o.a.exit.thumb = (uint8_t)(thumb ? 1 : 0);
	o.a.exit.kind = (uint8_t)kind;
	if (L->st == XI_OK && xi_emit(L->b, &o) != XI_OK)
		L->st = XI_FULL;
}

static void exit_ind(lift *L, xi_temp t, uint32_t interwork, int thumb, uint32_t kind)
{
	xi_op o = { 0 };
	o.op = XI_EXIT_IND;
	o.insn = L->insn;
	o.src[0] = t;
	o.a.exit.thumb = (uint8_t)(thumb ? 1 : 0);
	o.a.exit.kind = (uint8_t)kind;
	o.a.exit.interwork = (uint8_t)interwork;
	if (L->st == XI_OK && xi_emit(L->b, &o) != XI_OK)
		L->st = XI_FULL;
}

/* ---------------------------------------------------------------- operands */

static int thumb(const lift *L)
{
	return L->d->isa == XD_ISA_THUMB;
}

static uint32_t next_addr(const lift *L)
{
	return L->d->addr + L->d->size;
}

/* a core register read: r15 reads as pc_read (a constant) */
static xi_temp reg(lift *L, uint32_t r)
{
	if (r == 15)
		return acst(L, L->d->pc_read);
	return get(L, r);
}

static xi_temp carry01(lift *L, xi_temp nzcv)
{
	return E2(L, XI_AND, E2(L, XI_LSR, nzcv, cst(L, 29)), cst(L, 1));
}

/* ARM shift of v by xd_shift `sh` (immediate amounts normalised by the decoder, or by register). *carry: the shifter
 * carry-out temp (0/1), or XI_NONE when C is unchanged; computed only when carry != 0. */
static xi_temp shifted(lift *L, xi_temp v, const xd_shift *sh, xi_temp *carry)
{
	if (carry)
		*carry = XI_NONE;
	if (sh->type == XD_SH_NONE)
		return v;
	if (sh->type == XD_SH_RRX) {
		xi_temp nz = get(L, XI_NZCV);
		xi_temp r = E2(L, XI_RRX, v, carry01(L, nz));
		if (carry)
			*carry = E2(L, XI_AND, v, cst(L, 1));
		return r;
	}
	static const uint8_t kind[] = { 0, XI_LSL, XI_LSR, XI_ASR, XI_ROR };
	xi_temp amt;
	if (sh->rs != XD_REG_NONE)
		amt = reg(L, sh->rs);
	else if (sh->amount == 0)
		return v;
	else
		amt = cst(L, sh->amount);
	xi_temp r = E2(L, kind[sh->type], v, amt);
	if (carry)
		*carry = E(L, XI_SHIFT_C, XI_W32, 1, v, amt, carry01(L, get(L, XI_NZCV)), sh->type);
	return r;
}

/* the data-processing second operand: imm (rm none) or the shifted rm */
static xi_temp operand2(lift *L, xi_temp *carry)
{
	const xd_insn *d = L->d;
	if (d->rm == XD_REG_NONE) {
		if (carry)
			*carry = (d->flags & XD_F_IMM_CARRY) ? cst(L, d->imm >> 31) : XI_NONE;
		return cst(L, d->imm);
	}
	return shifted(L, reg(L, d->rm), &d->shift, carry);
}

/* write a core register; r15: leave the block (ARMv6 ALU writes to pc do not interwork) */
static void wreg(lift *L, uint32_t r, xi_temp v)
{
	if (r == 15) {
		exit_ind(L, v, XI_IW_KEEP, thumb(L), XI_EXIT_JUMP);
		L->ended = 1;
	} else {
		set(L, r, v);
	}
}

/* r15 written by a load (ldr pc, ldm/pop pc): interworking on ARMv5T+ */
static void wpc_load(lift *L, xi_temp v)
{
	exit_ind(L, v, XI_IW_BIT0, thumb(L), XI_EXIT_RETURN);
	L->ended = 1;
}

/* the lifter relies on the decoder's op order inside these families */
_Static_assert(XD_OP_QSUB == XD_OP_QADD + 1 && XD_OP_QDADD == XD_OP_QADD + 2 && XD_OP_QDSUB == XD_OP_QADD + 3, "Q ops");
_Static_assert(XD_OP_UHSUB8 == XD_OP_SADD16 + 35 && XD_OP_UADD16 == XD_OP_SADD16 + 18, "parallel ops");
_Static_assert(XD_OP_SEL > XD_OP_PKHBT && XD_OP_SEL - XD_OP_PKHBT == 21, "media ops");

/* ---------------------------------------------------------------- instruction groups */

static void lift_dp(lift *L)
{
	const xd_insn *d = L->d;
	uint32_t op = d->op;
	int s = (d->flags & XD_F_S) != 0;
	int logical = op == XD_OP_AND || op == XD_OP_EOR || op == XD_OP_ORR || op == XD_OP_BIC || op == XD_OP_MOV ||
		op == XD_OP_MVN || op == XD_OP_TST || op == XD_OP_TEQ;
	xi_temp carry = XI_NONE;
	xi_temp a = XI_NONE;
	if (op != XD_OP_MOV && op != XD_OP_MVN)
		a = reg(L, d->rn);
	xi_temp b = operand2(L, (s && logical) ? &carry : 0);
	xi_temp r = XI_NONE, f = XI_NONE, nz = XI_NONE;
	if (s || op == XD_OP_ADC || op == XD_OP_SBC || op == XD_OP_RSC)
		nz = get(L, XI_NZCV);
	switch (op) {
	case XD_OP_AND: case XD_OP_TST: r = E2(L, XI_AND, a, b); break;
	case XD_OP_EOR: case XD_OP_TEQ: r = E2(L, XI_EOR, a, b); break;
	case XD_OP_ORR: r = E2(L, XI_ORR, a, b); break;
	case XD_OP_BIC: r = E2(L, XI_BIC, a, b); break;
	case XD_OP_MOV: r = b; break;
	case XD_OP_MVN: r = E1(L, XI_NOT, b); break;
	case XD_OP_ADD: case XD_OP_CMN:
		r = s ? E_2(L, XI_ADDF, XI_W32, a, b, XI_NONE, XI_NONE, 0, &f) : E2(L, XI_ADD, a, b);
		break;
	case XD_OP_SUB: case XD_OP_CMP:
		r = s ? E_2(L, XI_SUBF, XI_W32, a, b, XI_NONE, XI_NONE, 0, &f) : E2(L, XI_SUB, a, b);
		break;
	case XD_OP_RSB:
		r = s ? E_2(L, XI_SUBF, XI_W32, b, a, XI_NONE, XI_NONE, 0, &f) : E2(L, XI_SUB, b, a);
		break;
	case XD_OP_ADC:
		r = s ? E_2(L, XI_ADCF, XI_W32, a, b, nz, XI_NONE, 0, &f) : E(L, XI_ADC, XI_W32, 1, a, b, nz, 0);
		break;
	case XD_OP_SBC:
		r = s ? E_2(L, XI_SBCF, XI_W32, a, b, nz, XI_NONE, 0, &f) : E(L, XI_SBC, XI_W32, 1, a, b, nz, 0);
		break;
	case XD_OP_RSC:
		r = s ? E_2(L, XI_SBCF, XI_W32, b, a, nz, XI_NONE, 0, &f) : E(L, XI_SBC, XI_W32, 1, b, a, nz, 0);
		break;
	}
	if (s && logical)
		f = E(L, XI_LOGICF, XI_W32, 1, r, carry, nz, 0);
	if (s)
		set(L, XI_NZCV, f);
	if (op != XD_OP_TST && op != XD_OP_TEQ && op != XD_OP_CMP && op != XD_OP_CMN)
		wreg(L, d->rd, r);
}

/* N, Z from a 32-bit (wide = 0) or 64-bit result, C and V kept */
static void set_nz(lift *L, xi_temp r, int wide)
{
	set(L, XI_NZCV, E(L, XI_LOGICF, XI_W32, 1, r, XI_NONE, get(L, XI_NZCV), wide ? 1u : 0u));
}

static void q_or(lift *L, xi_temp q)
{
	set(L, XI_Q, E2(L, XI_ORR, get(L, XI_Q), q));
}

static xi_temp join_hilo(lift *L)
{
	return E(L, XI_JOIN, XI_W64, 1, reg(L, L->d->rdhi), reg(L, L->d->rdlo), XI_NONE, 0);
}

static void set_hilo(lift *L, xi_temp v64)
{
	xi_temp lo = E1(L, XI_SPLIT_LO, v64), hi = E1(L, XI_SPLIT_HI, v64);
	set(L, L->d->rdlo, lo);	/* rdlo first: with rdhi == rdlo the high half wins (as QEMU's ARM1176 model) */
	set(L, L->d->rdhi, hi);
}

static void lift_mul(lift *L)
{
	const xd_insn *d = L->d;
	int s = (d->flags & XD_F_S) != 0;
	xi_temp m = reg(L, d->rm), n = reg(L, d->rs);
	switch (d->op) {
	case XD_OP_MUL: case XD_OP_MLA: {
		xi_temp r = E2(L, XI_MUL, m, n);
		if (d->op == XD_OP_MLA)
			r = E2(L, XI_ADD, r, reg(L, d->ra));
		if (s)
			set_nz(L, r, 0);
		set(L, d->rd, r);
		return;
	}
	default: {
		int sgn = d->op == XD_OP_SMULL || d->op == XD_OP_SMLAL;
		xi_temp p = E(L, sgn ? XI_SMULL : XI_UMULL, XI_W64, 1, m, n, XI_NONE, 0);
		if (d->op == XD_OP_UMLAL || d->op == XD_OP_SMLAL)
			p = E(L, XI_ADD, XI_W64, 1, p, join_hilo(L), XI_NONE, 0);
		if (d->op == XD_OP_UMAAL) {
			xi_temp z = cst(L, 0);
			p = E(L, XI_ADD, XI_W64, 1, p, E(L, XI_JOIN, XI_W64, 1, z, reg(L, d->rdlo), XI_NONE, 0), XI_NONE, 0);
			p = E(L, XI_ADD, XI_W64, 1, p, E(L, XI_JOIN, XI_W64, 1, z, reg(L, d->rdhi), XI_NONE, 0), XI_NONE, 0);
		}
		if (s)
			set_nz(L, p, 1);
		set_hilo(L, p);
	}
	}
}

/* SMLA<x><y> .. SMMLSR, the dual multiplies, SMLAW: helpers */
static void lift_dsp_mul(lift *L)
{
	const xd_insn *d = L->d;
	uint32_t id;
	int acc64 = 0;
	switch (d->op) {
	case XD_OP_SMLABB: case XD_OP_SMULBB: id = XI_H_SMLABB; break;
	case XD_OP_SMLATB: case XD_OP_SMULTB: id = XI_H_SMLATB; break;
	case XD_OP_SMLABT: case XD_OP_SMULBT: id = XI_H_SMLABT; break;
	case XD_OP_SMLATT: case XD_OP_SMULTT: id = XI_H_SMLATT; break;
	case XD_OP_SMLAWB: case XD_OP_SMULWB: id = XI_H_SMLAWB; break;
	case XD_OP_SMLAWT: case XD_OP_SMULWT: id = XI_H_SMLAWT; break;
	case XD_OP_SMLALBB: id = XI_H_SMLALBB; acc64 = 1; break;
	case XD_OP_SMLALTB: id = XI_H_SMLALTB; acc64 = 1; break;
	case XD_OP_SMLALBT: id = XI_H_SMLALBT; acc64 = 1; break;
	case XD_OP_SMLALTT: id = XI_H_SMLALTT; acc64 = 1; break;
	case XD_OP_SMLAD: case XD_OP_SMUAD: id = XI_H_SMLAD; break;
	case XD_OP_SMLADX: case XD_OP_SMUADX: id = XI_H_SMLADX; break;
	case XD_OP_SMLSD: case XD_OP_SMUSD: id = XI_H_SMLSD; break;
	case XD_OP_SMLSDX: case XD_OP_SMUSDX: id = XI_H_SMLSDX; break;
	case XD_OP_SMLALD: id = XI_H_SMLALD; acc64 = 1; break;
	case XD_OP_SMLALDX: id = XI_H_SMLALDX; acc64 = 1; break;
	case XD_OP_SMLSLD: id = XI_H_SMLSLD; acc64 = 1; break;
	case XD_OP_SMLSLDX: id = XI_H_SMLSLDX; acc64 = 1; break;
	case XD_OP_SMMUL: case XD_OP_SMMLA: id = XI_H_SMMLA; break;
	case XD_OP_SMMULR: case XD_OP_SMMLAR: id = XI_H_SMMLAR; break;
	case XD_OP_SMMLS: id = XI_H_SMMLS; break;
	default: id = XI_H_SMMLSR; break;
	}
	xi_temp m = reg(L, d->rm), n = reg(L, d->rs), q = XI_NONE;
	if (acc64) {
		xi_temp r = helper(L, id, XI_W64, m, n, join_hilo(L), XI_NONE, 0);
		set_hilo(L, r);
		return;
	}
	xi_temp a = d->ra == XD_REG_NONE ? cst(L, 0) : reg(L, d->ra);
	xi_temp r = helper(L, id, XI_W32, m, n, a, XI_NONE, (d->flags & XD_F_SETS_Q) ? &q : 0);
	if (q != XI_NONE)
		q_or(L, q);
	set(L, d->rd, r);
}

static void lift_media(lift *L)
{
	const xd_insn *d = L->d;
	uint32_t op = d->op;
	if (op >= XD_OP_SADD16 && op <= XD_OP_UHSUB8) {
		uint32_t k = op - XD_OP_SADD16;	/* family*6 + op, the decoder's order */
		uint32_t fam = k / 6;
		xi_temp ge = XI_NONE;
		xi_temp r = helper(L, XI_H_PAR + k, XI_W32, reg(L, d->rn), reg(L, d->rm), XI_NONE, XI_NONE,
		                   (fam == 0 || fam == 3) ? &ge : 0);
		if (ge != XI_NONE)
			set(L, XI_GE, ge);
		set(L, d->rd, r);
		return;
	}
	xi_temp r, q = XI_NONE;
	switch (op) {
	case XD_OP_QADD: case XD_OP_QSUB: case XD_OP_QDADD: case XD_OP_QDSUB:
		r = helper(L, XI_H_QADD + (op - XD_OP_QADD), XI_W32, reg(L, d->rm), reg(L, d->rn), XI_NONE, XI_NONE, &q);
		break;
	case XD_OP_SSAT: case XD_OP_USAT:
		r = helper(L, op == XD_OP_SSAT ? XI_H_SSAT : XI_H_USAT, XI_W32, shifted(L, reg(L, d->rm), &d->shift, 0),
		           cst(L, d->imm), XI_NONE, XI_NONE, &q);
		break;
	case XD_OP_SSAT16: case XD_OP_USAT16:
		r = helper(L, op == XD_OP_SSAT16 ? XI_H_SSAT16 : XI_H_USAT16, XI_W32, reg(L, d->rm), cst(L, d->imm),
		           XI_NONE, XI_NONE, &q);
		break;
	case XD_OP_SEL:
		r = helper(L, XI_H_SEL, XI_W32, reg(L, d->rn), reg(L, d->rm), get(L, XI_GE), XI_NONE, 0);
		break;
	case XD_OP_USAD8: case XD_OP_USADA8:
		r = helper(L, XI_H_USAD8, XI_W32, reg(L, d->rm), reg(L, d->rs), XI_NONE, XI_NONE, 0);
		if (op == XD_OP_USADA8)
			r = E2(L, XI_ADD, r, reg(L, d->ra));
		break;
	case XD_OP_PKHBT: case XD_OP_PKHTB: {
		xi_temp n = reg(L, d->rn), m = shifted(L, reg(L, d->rm), &d->shift, 0);
		xi_temp lo = cst(L, 0xffff), hi = cst(L, 0xffff0000u);
		if (op == XD_OP_PKHBT)
			r = E2(L, XI_ORR, E2(L, XI_AND, n, lo), E2(L, XI_AND, m, hi));
		else
			r = E2(L, XI_ORR, E2(L, XI_AND, n, hi), E2(L, XI_AND, m, lo));
		break;
	}
	case XD_OP_SXTB16: case XD_OP_UXTB16: case XD_OP_SXTAB16: case XD_OP_UXTAB16: {
		xi_temp m = shifted(L, reg(L, d->rm), &d->shift, 0);
		xi_temp n = (op == XD_OP_SXTAB16 || op == XD_OP_UXTAB16) ? reg(L, d->rn) : cst(L, 0);
		r = helper(L, (op == XD_OP_SXTB16 || op == XD_OP_SXTAB16) ? XI_H_SXTAB16 : XI_H_UXTAB16, XI_W32, n, m,
		           XI_NONE, XI_NONE, 0);
		break;
	}
	case XD_OP_SXTB: case XD_OP_SXTH: case XD_OP_UXTB: case XD_OP_UXTH:
	case XD_OP_SXTAB: case XD_OP_SXTAH: case XD_OP_UXTAB: case XD_OP_UXTAH: {
		xi_temp m = shifted(L, reg(L, d->rm), &d->shift, 0);
		uint32_t x = (op == XD_OP_SXTB || op == XD_OP_SXTAB) ? XI_SXTB : (op == XD_OP_SXTH || op == XD_OP_SXTAH) ?
			XI_SXTH : (op == XD_OP_UXTB || op == XD_OP_UXTAB) ? XI_UXTB : XI_UXTH;
		r = E1(L, x, m);
		if (op == XD_OP_SXTAB || op == XD_OP_SXTAH || op == XD_OP_UXTAB || op == XD_OP_UXTAH)
			r = E2(L, XI_ADD, reg(L, d->rn), r);
		break;
	}
	case XD_OP_CLZ: r = E1(L, XI_CLZ, reg(L, d->rm)); break;
	case XD_OP_REV: r = E1(L, XI_REV, reg(L, d->rm)); break;
	case XD_OP_REV16: r = E1(L, XI_REV16, reg(L, d->rm)); break;
	default: r = E1(L, XI_REVSH, reg(L, d->rm)); break;
	}
	if (q != XI_NONE)
		q_or(L, q);
	set(L, d->rd, r);
}

static uint32_t memkind(uint32_t size, uint32_t sign)
{
	switch (size) {
	case 1: return sign ? XI_MEM_S8 : XI_MEM_U8;
	case 2: return sign ? XI_MEM_S16 : XI_MEM_U16;
	case 8: return XI_MEM_U64;
	default: return XI_MEM_U32;
	}
}

/* single loads and stores (word, byte, halfword, doubleword, T forms) */
static void lift_ls(lift *L)
{
	const xd_insn *d = L->d;
	const xd_mem *m = &d->mem;
	int load = (d->flags & XD_F_MEM_READ) != 0;
	int dbl = d->op == XD_OP_LDRD || d->op == XD_OP_STRD;
	uint32_t fl = (m->user ? XI_MEMF_USER : 0) | (dbl ? XI_MEMF_ALIGN : 0);
	uint32_t kind = dbl ? XI_MEM_U32 : memkind(m->size, m->sign);
	xi_temp base, off = XI_NONE, nb = XI_NONE;
	int32_t imm = 0;
	if (d->flags & XD_F_LITERAL) {
		base = acst(L, m->addr);
	} else {
		base = reg(L, m->base);
		xi_temp o;
		if (m->kind == XD_MEM_REG) {
			o = shifted(L, reg(L, m->index), &m->ishift, 0);
			if (!m->add)
				o = E2(L, XI_SUB, cst(L, 0), o);
		} else {
			o = XI_NONE;
		}
		int32_t io = m->add ? (int32_t)m->offset : -(int32_t)m->offset;
		if (m->wback || !m->pre)
			nb = o != XI_NONE ? E2(L, XI_ADD, base, o) : E2(L, XI_ADD, base, cst(L, (uint32_t)io));
		if (m->pre) {
			if (o != XI_NONE)
				off = o;
			else
				imm = io;
		}
	}
	int wb = !(d->flags & XD_F_LITERAL) && (m->wback || !m->pre);
	if (load) {
		xi_temp v = mem(L, XI_LOAD, kind, fl, base, off, imm, XI_NONE), v2 = XI_NONE;
		if (dbl)
			v2 = off != XI_NONE ? mem(L, XI_LOAD, kind, fl, E2(L, XI_ADD, base, off), XI_NONE, 4, XI_NONE)
			                    : mem(L, XI_LOAD, kind, fl, base, XI_NONE, imm + 4, XI_NONE);
		if (wb && m->base != 15)
			set(L, m->base, nb);	/* before rd: a loaded base wins (UNPREDICTABLE; QEMU's ARM1176 order) */
		if (wb && m->base == 15) {
			/* writeback to pc (UNPREDICTABLE; reached once on the 808 in a byte table read as code [inferred]):
			 * rd, then a jump to the written-back value as an ALU write to pc would */
			if (dbl) {
				set(L, d->rd, v);
				set(L, d->rt2, v2);
			} else if (d->rd != 15) {
				set(L, d->rd, v);
			}
			wreg(L, 15, nb);
		} else if (dbl) {
			set(L, d->rd, v);
			set(L, d->rt2, v2);
		} else if (d->rd == 15) {
			wpc_load(L, v);
		} else {
			set(L, d->rd, v);
		}
	} else {
		xi_temp v = reg(L, d->rd);
		mem(L, XI_STORE, kind, fl, base, off, imm, v);
		if (dbl) {
			xi_temp v2 = reg(L, d->rt2);
			if (off != XI_NONE)
				mem(L, XI_STORE, kind, fl, E2(L, XI_ADD, base, off), XI_NONE, 4, v2);
			else
				mem(L, XI_STORE, kind, fl, base, XI_NONE, imm + 4, v2);
		}
		if (wb)
			wreg(L, m->base, nb);
	}
}

/* ldm/stm/push/pop: loads into temps first, then the registers, then writeback (plan 5.5: the base of an aborted
 * multiple is unchanged) */
static void lift_multi(lift *L)
{
	const xd_insn *d = L->d;
	const xd_mem *m = &d->mem;
	uint32_t n = 0, list = d->reglist;
	for (uint32_t r = 0; r < 16; r++)
		n += (list >> r) & 1u;
	xi_temp base = reg(L, m->base);
	/* lowest address relative to base: IA 0, IB 4, DA -4n+4, DB -4n */
	int32_t start = m->add ? (m->pre ? 4 : 0) : (m->pre ? -(int32_t)(4 * n) : -(int32_t)(4 * n) + 4);
	xi_temp nb = XI_NONE;
	/* base pc with writeback (UNPREDICTABLE; never in real code [inferred]): the written-back value is a jump, as an
	 * ALU write to pc, after the transfers; found by the fuzzer (2026-12-03): it was a SET of slot 15, an XI_BAD block */
	if (m->wback)
		nb = E2(L, XI_ADD, base, cst(L, m->add ? 4 * n : (uint32_t)-(int32_t)(4 * n)));
	if (d->flags & XD_F_MEM_READ) {
		xi_temp v[16];
		uint32_t k = 0;
		for (uint32_t r = 0; r < 16; r++)
			if ((list >> r) & 1u)
				v[r] = mem(L, XI_LOAD, XI_MEM_U32, XI_MEMF_ALIGN, base, XI_NONE, start + (int32_t)(4 * k++), XI_NONE);
		if (m->wback && m->base != 15)
			set(L, m->base, nb);	/* base in the list too: the loaded value wins (set below) */
		for (uint32_t r = 0; r < 15; r++)
			if ((list >> r) & 1u)
				set(L, r, v[r]);
		if (m->wback && m->base == 15)
			wreg(L, 15, nb);	/* writeback to pc: as lift_mem's single transfer (below) */
		else if (list & 0x8000u)
			wpc_load(L, v[15]);
	} else {
		uint32_t k = 0;
		for (uint32_t r = 0; r < 16; r++)
			if ((list >> r) & 1u)
				mem(L, XI_STORE, XI_MEM_U32, XI_MEMF_ALIGN, base, XI_NONE, start + (int32_t)(4 * k++), reg(L, r));
		if (m->wback && m->base == 15)
			wreg(L, 15, nb);
		else if (m->wback)
			set(L, m->base, nb);
	}
}

static void lift_excl(lift *L)
{
	const xd_insn *d = L->d;
	uint32_t kind = d->mem.size == 1 ? XI_MEM_U8 : d->mem.size == 2 ? XI_MEM_U16 : d->mem.size == 8 ? XI_MEM_U64 :
		XI_MEM_U32;
	xi_temp base = reg(L, d->mem.base);
	if (d->flags & XD_F_MEM_READ) {
		xi_temp v = mem(L, XI_LOADEX, kind, XI_MEMF_ALIGN, base, XI_NONE, 0, XI_NONE);
		if (kind == XI_MEM_U64) {
			set(L, d->rd, E1(L, XI_SPLIT_LO, v));
			set(L, d->rt2, E1(L, XI_SPLIT_HI, v));
		} else {
			set(L, d->rd, v);
		}
	} else {
		xi_temp v = reg(L, d->rm);
		if (kind == XI_MEM_U64)
			v = E(L, XI_JOIN, XI_W64, 1, reg(L, d->rt2), v, XI_NONE, 0);
		xi_temp st = mem(L, XI_STOREEX, kind, XI_MEMF_ALIGN, base, XI_NONE, 0, v);
		set(L, d->rd, st);
	}
}

/* ------------------------------------------------ VFP */

static int vdbl(const lift *L, uint32_t bit)
{
	return (L->d->vdbl & bit) != 0;
}

static xi_temp vget(lift *L, uint32_t n, int dbl)
{
	return dbl ? get(L, XI_D0 + n) : gets(L, n);
}

static void vset(lift *L, uint32_t n, int dbl, xi_temp v)
{
	if (dbl)
		set(L, XI_D0 + n, v);
	else
		sets(L, n, v);
}

static void lift_vfp_scalar(lift *L)
{
	const xd_insn *d = L->d;
	uint32_t op = d->op;
	int dd = vdbl(L, XD_VD_DBL), dm = vdbl(L, XD_VM_DBL);
	uint32_t w = dd ? XI_W64 : XI_W32;
	xi_temp fp = XI_NONE;
	uint32_t vop;
	switch (op) {
	case XD_OP_VMOV: vset(L, d->vd, dd, vget(L, d->vm, dd)); return;
	case XD_OP_VABS: case XD_OP_VNEG: {
		xi_temp v = vget(L, d->vm, dd), k;
		if (dd) {
			xi_op o = { 0 };
			o.op = XI_CONST;
			o.width = XI_W64;
			o.insn = L->insn;
			o.dst = tnew(L);
			o.imm64 = op == XD_OP_VABS ? 0x7fffffffffffffffull : 0x8000000000000000ull;
			if (L->st == XI_OK && xi_emit(L->b, &o) != XI_OK)
				L->st = XI_FULL;
			k = o.dst;
		} else {
			k = cst(L, op == XD_OP_VABS ? 0x7fffffffu : 0x80000000u);
		}
		vset(L, d->vd, dd, E(L, op == XD_OP_VABS ? XI_AND : XI_EOR, w, 1, v, k, XI_NONE, 0));
		return;
	}
	case XD_OP_VADD: vop = XI_V_ADD; break;
	case XD_OP_VSUB: vop = XI_V_SUB; break;
	case XD_OP_VMUL: vop = XI_V_MUL; break;
	case XD_OP_VNMUL: vop = XI_V_NMUL; break;
	case XD_OP_VDIV: vop = XI_V_DIV; break;
	case XD_OP_VMLA: vop = XI_V_MLA; break;
	case XD_OP_VMLS: vop = XI_V_MLS; break;
	case XD_OP_VNMLA: vop = XI_V_NMLA; break;
	case XD_OP_VNMLS: vop = XI_V_NMLS; break;
	case XD_OP_VSQRT: vop = XI_V_SQRT; break;
	case XD_OP_VCMP: case XD_OP_VCMPZ: vop = XI_V_CMP; break;
	case XD_OP_VCMPE: case XD_OP_VCMPEZ: vop = XI_V_CMPE; break;
	case XD_OP_VCVT_F64_F32: case XD_OP_VCVT_F32_F64: vop = XI_V_CVT_OTHER; break;
	case XD_OP_VCVT_F_U32: vop = XI_V_UITO; break;
	case XD_OP_VCVT_F_S32: vop = XI_V_SITO; break;
	case XD_OP_VCVT_U32: vop = XI_V_TOUI; break;
	case XD_OP_VCVTR_U32: vop = XI_V_TOUIR; break;
	case XD_OP_VCVT_S32: vop = XI_V_TOSI; break;
	case XD_OP_VCVTR_S32: vop = XI_V_TOSIR; break;
	default: L->st = XI_UNSUPPORTED; return;
	}
	xi_temp fpscr = get(L, XI_FPSCR);
	xi_temp a = XI_NONE, b = XI_NONE, c = XI_NONE;
	int dbl = dd;	/* the precision the helper computes in */
	if (vop <= XI_V_NMLS) {
		if (vop >= XI_V_MLA)
			a = vget(L, d->vd, dd);
		b = vget(L, d->vn, dd);
		c = vget(L, d->vm, dd);
	} else if (vop == XI_V_SQRT) {
		c = vget(L, d->vm, dd);
	} else if (vop == XI_V_CMP || vop == XI_V_CMPE) {
		b = vget(L, d->vd, dd);
		if (op == XD_OP_VCMPZ || op == XD_OP_VCMPEZ) {
			c = dd ? E(L, XI_JOIN, XI_W64, 1, cst(L, 0), cst(L, 0), XI_NONE, 0) : cst(L, 0);
		} else {
			c = vget(L, d->vm, dd);
		}
	} else if (vop == XI_V_CVT_OTHER) {
		dbl = dm;
		c = vget(L, d->vm, dm);
	} else if (vop == XI_V_UITO || vop == XI_V_SITO) {
		c = gets(L, d->vm);
	} else {
		dbl = dm;
		c = vget(L, d->vm, dm);
	}
	uint32_t rw = (vop == XI_V_CMP || vop == XI_V_CMPE) ? XI_W32 : (vop >= XI_V_TOUI ? XI_W32 : w);
	xi_temp r = helper(L, XI_HV(vop, dbl), rw, a, b, c, fpscr, &fp);
	set(L, XI_FPSCR, fp);
	if (vop == XI_V_CMP || vop == XI_V_CMPE)
		return;
	if (vop >= XI_V_TOUI)
		sets(L, d->vd, r);
	else
		vset(L, d->vd, dd, r);
}

/* VFP data-processing ops honour FPSCR.LEN/STRIDE (VFPv2 short vectors): a run-time test, the vector form through
 * XI_VFP_VECTOR, the inline scalar path otherwise. Compares and conversions are always scalar (ARM DDI 0100I C5.1). */
static void lift_vfp(lift *L)
{
	const xd_insn *d = L->d;
	uint32_t vop;
	switch (d->op) {
	case XD_OP_VADD: vop = XI_V_ADD; break;
	case XD_OP_VSUB: vop = XI_V_SUB; break;
	case XD_OP_VMUL: vop = XI_V_MUL; break;
	case XD_OP_VNMUL: vop = XI_V_NMUL; break;
	case XD_OP_VDIV: vop = XI_V_DIV; break;
	case XD_OP_VMLA: vop = XI_V_MLA; break;
	case XD_OP_VMLS: vop = XI_V_MLS; break;
	case XD_OP_VNMLA: vop = XI_V_NMLA; break;
	case XD_OP_VNMLS: vop = XI_V_NMLS; break;
	case XD_OP_VSQRT: vop = XI_V_SQRT; break;
	case XD_OP_VMOV: vop = XI_V_CPY; break;
	case XD_OP_VABS: vop = XI_V_ABS; break;
	case XD_OP_VNEG: vop = XI_V_NEG; break;
	default:
		lift_vfp_scalar(L);
		return;
	}
	uint32_t scalar = label(L), end = label(L);
	xi_temp ls = E2(L, XI_AND, get(L, XI_FPSCR), cst(L, 0x00370000u));	/* STRIDE 21:20, LEN 18:16 */
	E(L, XI_BRANCH_IFNOT, XI_W32, 0, ls, XI_NONE, XI_NONE, scalar);
	E(L, XI_VFP_VECTOR, XI_W32, 0, XI_NONE, XI_NONE, XI_NONE,
	  XI_VEC(vop, vdbl(L, XD_VD_DBL), d->vd & 0x1fu, d->vn & 0x1fu, d->vm & 0x1fu));
	L->helper = 1;
	E(L, XI_BRANCH_IF, XI_W32, 0, cst(L, 1), XI_NONE, XI_NONE, end);
	place(L, scalar);
	lift_vfp_scalar(L);
	place(L, end);
}

static void lift_vfp_mem(lift *L)
{
	const xd_insn *d = L->d;
	const xd_mem *m = &d->mem;
	int dbl = vdbl(L, XD_VD_DBL);
	int load = (d->flags & XD_F_MEM_READ) != 0;
	xi_temp base = (d->flags & XD_F_LITERAL) ? acst(L, m->addr) : reg(L, m->base);
	int32_t start;
	uint32_t nwords, bytes;
	if (m->kind == XD_MEM_IMM) {	/* vldr/vstr */
		start = (d->flags & XD_F_LITERAL) ? 0 : (m->add ? (int32_t)m->offset : -(int32_t)m->offset);
		nwords = dbl ? 2 : 1;
		bytes = 0;
	} else {
		nwords = m->count * (dbl ? 2u : 1u);
		bytes = nwords * 4 + ((d->flags & XD_F_FLDMX) ? 4u : 0u);
		start = m->add ? 0 : -(int32_t)bytes;
		/* a list running past d31/s63 (UNPREDICTABLE: d+regs > 32) names registers the IR has no slot for;
		 * found by the fuzzer: such a VLDM lifted into SETS slots >= 64 and failed xi_verify (XI_BAD) */
		if (d->vd + m->count > (dbl ? 32u : 64u)) {
			L->st = XI_UNSUPPORTED;
			return;
		}
	}
	xi_temp nb = XI_NONE;
	if (m->kind == XD_MEM_MULTI && m->wback)
		nb = E2(L, XI_ADD, base, cst(L, m->add ? bytes : (uint32_t)-(int32_t)bytes));
	if (load) {
		xi_temp v[64];
		for (uint32_t k = 0; k < nwords && k < 64; k++)
			v[k] = mem(L, XI_LOAD, XI_MEM_U32, XI_MEMF_ALIGN, base, XI_NONE, start + (int32_t)(4 * k), XI_NONE);
		if (nb != XI_NONE)
			set(L, m->base, nb);
		for (uint32_t k = 0; k < nwords && k < 64; k += dbl ? 2 : 1) {
			uint32_t r = d->vd + (dbl ? k / 2 : k);
			if (dbl)
				set(L, XI_D0 + r, E(L, XI_JOIN, XI_W64, 1, v[k + 1], v[k], XI_NONE, 0));
			else
				sets(L, r, v[k]);
		}
	} else {
		for (uint32_t k = 0; k < nwords; k += dbl ? 2 : 1) {
			uint32_t r = d->vd + (dbl ? k / 2 : k);
			if (dbl) {
				xi_temp v = get(L, XI_D0 + r);
				mem(L, XI_STORE, XI_MEM_U32, XI_MEMF_ALIGN, base, XI_NONE, start + (int32_t)(4 * k), E1(L, XI_SPLIT_LO, v));
				mem(L, XI_STORE, XI_MEM_U32, XI_MEMF_ALIGN, base, XI_NONE, start + (int32_t)(4 * k + 4),
				    E1(L, XI_SPLIT_HI, v));
			} else {
				mem(L, XI_STORE, XI_MEM_U32, XI_MEMF_ALIGN, base, XI_NONE, start + (int32_t)(4 * k), gets(L, r));
			}
		}
		if (nb != XI_NONE)
			set(L, m->base, nb);
	}
}

static void lift_vfp_xfer(lift *L)
{
	const xd_insn *d = L->d;
	switch (d->op) {
	case XD_OP_VMOV_SR: sets(L, d->vn, reg(L, d->rd)); return;
	case XD_OP_VMOV_RS: set(L, d->rd, gets(L, d->vn)); return;
	case XD_OP_VMOV_DLANE_R: sets(L, d->vn * 2 + d->imm, reg(L, d->rd)); return;
	case XD_OP_VMOV_R_DLANE: set(L, d->rd, gets(L, d->vn * 2 + d->imm)); return;
	case XD_OP_VMOV_DRR: set(L, XI_D0 + d->vm, E(L, XI_JOIN, XI_W64, 1, reg(L, d->rn), reg(L, d->rd), XI_NONE, 0)); return;
	case XD_OP_VMOV_RRD: {
		xi_temp v = get(L, XI_D0 + d->vm);
		xi_temp lo = E1(L, XI_SPLIT_LO, v), hi = E1(L, XI_SPLIT_HI, v);
		set(L, d->rd, lo);
		set(L, d->rn, hi);
		return;
	}
	case XD_OP_VMOV_SSRR: {
		xi_temp a = reg(L, d->rd), b = reg(L, d->rn);
		sets(L, d->vm, a);
		sets(L, d->vm + 1, b);
		return;
	}
	case XD_OP_VMOV_RRSS: {
		xi_temp a = gets(L, d->vm), b = gets(L, d->vm + 1);
		set(L, d->rd, a);
		set(L, d->rn, b);
		return;
	}
	case XD_OP_VMSR:
		set(L, XI_FPSCR, reg(L, d->rd));
		return;
	case XD_OP_VMRS:
		if (d->imm != 1) {	/* FPSID: a CPU-specific constant [doubt]; never reached on the 808 */
			L->st = XI_UNSUPPORTED;
			return;
		}
		if (d->rd == 15)
			set(L, XI_NZCV, E2(L, XI_AND, get(L, XI_FPSCR), cst(L, 0xf0000000u)));
		else
			set(L, d->rd, get(L, XI_FPSCR));
		return;
	}
}

static void lift_status(lift *L)
{
	const xd_insn *d = L->d;
	if (d->op == XD_OP_MRS) {
		if (d->imm) {	/* mrs spsr: UNPREDICTABLE in User mode */
			L->st = XI_UNSUPPORTED;
			return;
		}
		xi_temp v = E2(L, XI_ORR, get(L, XI_NZCV), E2(L, XI_LSL, get(L, XI_Q), cst(L, 27)));
		v = E2(L, XI_ORR, v, get(L, XI_GE));
		v = E2(L, XI_ORR, v, E2(L, XI_LSL, get(L, XI_E), cst(L, 9)));
		v = E2(L, XI_ORR, v, cst(L, 0x10));	/* mode bits: User */
		set(L, d->rd, v);
		return;
	}
	/* msr cpsr: User mode writes NZCVQ (f), GE (s), E (x) only */
	if (d->imm2) {
		L->st = XI_UNSUPPORTED;	/* msr spsr: UNPREDICTABLE in User mode; never reached */
		return;
	}
	xi_temp v = (d->flags & XD_F_MSR_IMM) ? cst(L, d->imm3) : reg(L, d->rm);
	if (d->imm & 8) {
		set(L, XI_NZCV, E2(L, XI_AND, v, cst(L, 0xf0000000u)));
		set(L, XI_Q, E2(L, XI_AND, E2(L, XI_LSR, v, cst(L, 27)), cst(L, 1)));
	}
	if (d->imm & 4)
		set(L, XI_GE, E2(L, XI_AND, v, cst(L, 0x000f0000u)));
	if (d->imm & 2)
		set(L, XI_E, E2(L, XI_AND, E2(L, XI_LSR, v, cst(L, 9)), cst(L, 1)));
}

/* ---------------------------------------------------------------- one instruction */

static uint32_t lr_value(const lift *L)
{
	return thumb(L) ? (next_addr(L) | 1u) : next_addr(L);
}

static void lift_one(lift *L)
{
	const xd_insn *d = L->d;
	switch (d->op) {
	case XD_OP_UNDEFINED: case XD_OP_UDF:
		E(L, XI_FAULT, XI_W32, 0, XI_NONE, XI_NONE, XI_NONE, XI_FAULT_UNDEF);
		L->ended = 1;
		return;
	case XD_OP_BKPT:
		E(L, XI_FAULT, XI_W32, 0, XI_NONE, XI_NONE, XI_NONE, XI_FAULT_BKPT);
		L->ended = 1;
		return;
	case XD_OP_PLD: case XD_OP_HINT: case XD_OP_CPS: case XD_OP_DSB: case XD_OP_DMB: case XD_OP_ISB:
		return;
	case XD_OP_SETEND:
		if (d->imm)
			L->st = XI_UNSUPPORTED;	/* big-endian data: not modelled (README doubt) */
		else
			set(L, XI_E, cst(L, 0));
		return;
	case XD_OP_CLREX:
		E(L, XI_CLREX, XI_W32, 0, XI_NONE, XI_NONE, XI_NONE, 0);
		return;
	case XD_OP_SVC:
		E(L, XI_SVC, XI_W32, 0, XI_NONE, XI_NONE, XI_NONE, d->imm);
		exit_to(L, next_addr(L), thumb(L), XI_EXIT_SYSCALL);
		L->ended = 1;
		return;
	case XD_OP_B:
		exit_to(L, d->target, thumb(L), XI_EXIT_JUMP);
		L->ended = 1;
		return;
	case XD_OP_BL: case XD_OP_BLX_IMM:
		set(L, 14, acst(L, lr_value(L)));
		exit_to(L, d->target, d->op == XD_OP_BLX_IMM ? !thumb(L) : thumb(L), XI_EXIT_CALL);
		L->ended = 1;
		return;
	case XD_OP_BX: case XD_OP_BXJ:
		exit_ind(L, reg(L, d->rm), XI_IW_BIT0, thumb(L), d->rm == 14 ? XI_EXIT_RETURN : XI_EXIT_JUMP);
		L->ended = 1;
		return;
	case XD_OP_BLX_REG: {
		xi_temp t = reg(L, d->rm);
		set(L, 14, acst(L, lr_value(L)));
		exit_ind(L, t, XI_IW_BIT0, thumb(L), XI_EXIT_CALL);
		L->ended = 1;
		return;
	}
	case XD_OP_BL_PREFIX:
		set(L, 14, acst(L, d->imm));
		return;
	case XD_OP_BL_SUFFIX: case XD_OP_BLX_SUFFIX: {
		xi_temp t = E2(L, XI_ADD, get(L, 14), cst(L, d->imm));
		set(L, 14, acst(L, next_addr(L) | 1u));
		exit_ind(L, t, d->op == XD_OP_BLX_SUFFIX ? XI_IW_FORCE : XI_IW_KEEP, d->op == XD_OP_BLX_SUFFIX ? 0 : 1,
		         XI_EXIT_CALL);
		L->ended = 1;
		return;
	}
	case XD_OP_ADR:
		set(L, d->rd, acst(L, d->imm));
		return;
	case XD_OP_AND: case XD_OP_EOR: case XD_OP_SUB: case XD_OP_RSB: case XD_OP_ADD: case XD_OP_ADC: case XD_OP_SBC:
	case XD_OP_RSC: case XD_OP_TST: case XD_OP_TEQ: case XD_OP_CMP: case XD_OP_CMN: case XD_OP_ORR: case XD_OP_MOV:
	case XD_OP_BIC: case XD_OP_MVN:
		lift_dp(L);
		return;
	case XD_OP_MUL: case XD_OP_MLA: case XD_OP_UMULL: case XD_OP_UMLAL: case XD_OP_SMULL: case XD_OP_SMLAL:
	case XD_OP_UMAAL:
		lift_mul(L);
		return;
	case XD_OP_SMLABB: case XD_OP_SMLATB: case XD_OP_SMLABT: case XD_OP_SMLATT: case XD_OP_SMLAWB: case XD_OP_SMLAWT:
	case XD_OP_SMULWB: case XD_OP_SMULWT: case XD_OP_SMLALBB: case XD_OP_SMLALTB: case XD_OP_SMLALBT:
	case XD_OP_SMLALTT: case XD_OP_SMULBB: case XD_OP_SMULTB: case XD_OP_SMULBT: case XD_OP_SMULTT:
	case XD_OP_SMUAD: case XD_OP_SMLAD: case XD_OP_SMUADX: case XD_OP_SMLADX: case XD_OP_SMUSD: case XD_OP_SMLSD:
	case XD_OP_SMUSDX: case XD_OP_SMLSDX: case XD_OP_SMLALD: case XD_OP_SMLALDX: case XD_OP_SMLSLD:
	case XD_OP_SMLSLDX: case XD_OP_SMMUL: case XD_OP_SMMLA: case XD_OP_SMMULR: case XD_OP_SMMLAR: case XD_OP_SMMLS:
	case XD_OP_SMMLSR:
		lift_dsp_mul(L);
		return;
	case XD_OP_LDR: case XD_OP_STR: case XD_OP_LDRB: case XD_OP_STRB: case XD_OP_LDRT: case XD_OP_STRT:
	case XD_OP_LDRBT: case XD_OP_STRBT: case XD_OP_LDRH: case XD_OP_STRH: case XD_OP_LDRSB: case XD_OP_LDRSH:
	case XD_OP_LDRD: case XD_OP_STRD:
		lift_ls(L);
		return;
	case XD_OP_LDM: case XD_OP_STM:
		lift_multi(L);
		return;
	case XD_OP_SWP: {
		xi_temp base = reg(L, d->mem.base), v = reg(L, d->rm);
		xi_temp old = mem(L, XI_SWAP, d->mem.size == 1 ? XI_MEM_U8 : XI_MEM_U32,
		                  d->mem.size == 1 ? 0 : XI_MEMF_ALIGN, base, XI_NONE, 0, v);
		set(L, d->rd, old);
		return;
	}
	case XD_OP_LDREX: case XD_OP_LDREXB: case XD_OP_LDREXH: case XD_OP_LDREXD:
	case XD_OP_STREX: case XD_OP_STREXB: case XD_OP_STREXH: case XD_OP_STREXD:
		lift_excl(L);
		return;
	case XD_OP_MRS: case XD_OP_MSR:
		lift_status(L);
		return;
	case XD_OP_MRC_TPIDR:
		set(L, d->rd, get(L, d->imm == 2 ? XI_TPIDRURW : XI_TPIDRURO));
		return;
	case XD_OP_MCR_TPIDRURW:
		set(L, XI_TPIDRURW, reg(L, d->rd));
		return;
	case XD_OP_VSTR: case XD_OP_VLDR: case XD_OP_VSTM: case XD_OP_VLDM:
		lift_vfp_mem(L);
		return;
	case XD_OP_VMOV_SR: case XD_OP_VMOV_RS: case XD_OP_VMOV_DLANE_R: case XD_OP_VMOV_R_DLANE: case XD_OP_VMOV_DRR:
	case XD_OP_VMOV_RRD: case XD_OP_VMOV_SSRR: case XD_OP_VMOV_RRSS: case XD_OP_VMSR: case XD_OP_VMRS:
		lift_vfp_xfer(L);
		return;
	default:
		if (d->flags & XD_F_VFP) {
			lift_vfp(L);
			return;
		}
		if ((d->op >= XD_OP_SADD16 && d->op <= XD_OP_UHSUB8) || d->op == XD_OP_QADD || d->op == XD_OP_QSUB ||
		    d->op == XD_OP_QDADD || d->op == XD_OP_QDSUB || (d->op >= XD_OP_PKHBT && d->op <= XD_OP_SEL) ||
		    d->op == XD_OP_USAD8 || d->op == XD_OP_USADA8 || d->op == XD_OP_CLZ) {
			lift_media(L);
			return;
		}
		L->st = XI_UNSUPPORTED;
		return;
	}
}

/* XI_LIFT_TRACE: forward branch targets of the block not reached yet (address, label) */
typedef struct trace {
	uint32_t on, n;
	uint32_t addr[XI_TRACE_PENDING];
	uint16_t label[XI_TRACE_PENDING];
	uint8_t thumb[XI_TRACE_PENDING];	/* the state of the range the branch was in (XI_LIFT_CALLS: two ranges) */
} trace;

static int pending_at(const trace *tr, uint32_t a, uint32_t th)
{
	for (uint32_t k = 0; k < tr->n; k++)
		if (tr->addr[k] == a && tr->thumb[k] == th)
			return 1;
	return 0;
}

/* lift instruction d as instruction index i of the block: the conditional skip around it */
static xi_status lift_insn(xi_block *b, const xd_insn *d, uint16_t i, int *ended, int *used_helper, trace *tr)
{
	lift L = { b, d, i, 0, 0, XI_OK };
	uint16_t nops0 = b->nops, ntemps0 = b->ntemps, nlabels0 = b->nlabels;
	uint32_t skip = 0;
	int cond = d->cond != XD_COND_AL && d->op != XD_OP_UNDEFINED;
	if (tr->on && d->op == XD_OP_B && d->target > d->addr && d->target - d->addr <= 256u && tr->n < XI_TRACE_PENDING &&
	    (cond || pending_at(tr, next_addr(&L), thumb(&L) ? 1u : 0u))) {
		/* a forward branch inside the trace: to the label of its target (placed when the lifter gets there, or an
		 * exit at the block's end). An unconditional one only when the next instruction is a target too (if/else:
		 * the else part is reached by an earlier branch) */
		uint32_t l = label(&L);
		xi_temp c = cond ? E(&L, XI_CONDTEST, XI_W32, 1, get(&L, XI_NZCV), XI_NONE, XI_NONE, d->cond) : cst(&L, 1);
		E(&L, XI_BRANCH_IF, XI_W32, 0, c, XI_NONE, XI_NONE, l);
		if (L.st != XI_OK) {
			b->nops = nops0;
			b->ntemps = ntemps0;
			b->nlabels = nlabels0;
			return L.st;
		}
		tr->addr[tr->n] = d->target;
		tr->label[tr->n] = (uint16_t)l;
		tr->thumb[tr->n] = thumb(&L) ? 1u : 0u;
		tr->n++;
		*ended = 0;
		*used_helper = 0;
		return XI_OK;
	}
	if (cond) {
		skip = label(&L);
		E(&L, XI_BRANCH_IFNOT, XI_W32, 0, E(&L, XI_CONDTEST, XI_W32, 1, get(&L, XI_NZCV), XI_NONE, XI_NONE, d->cond),
		  XI_NONE, XI_NONE, skip);
	}
	lift_one(&L);
	if (cond && L.st == XI_OK) {
		if (L.ended) {
			place(&L, skip);
			if (tr->on)
				L.ended = 0;	/* a trace goes on along the not-taken path */
			else
				exit_to(&L, next_addr(&L), thumb(&L), XI_EXIT_FALLTHROUGH);
		} else {
			place(&L, skip);
		}
	}
	if (L.st != XI_OK) {	/* roll back the partial instruction */
		b->nops = nops0;
		b->ntemps = ntemps0;
		b->nlabels = nlabels0;
		return L.st;
	}
	*ended = L.ended;
	*used_helper = L.helper;
	return XI_OK;
}

/* XI_LIFT_TRACE: the targets the block did not reach: a label and an exit to each, after the block's last exit */
static xi_status close_pending(xi_block *out, trace *tr)
{
	for (uint32_t k = 0; k < tr->n; k++) {
		xi_op l = { 0 }, x = { 0 };
		l.op = XI_LABEL;
		l.insn = (uint16_t)(out->ninsns - 1);
		l.a.imm = tr->label[k];
		x.op = XI_EXIT;
		x.insn = (uint16_t)(out->ninsns - 1);
		x.a.exit.target = tr->addr[k];
		x.a.exit.thumb = tr->thumb[k];
		x.a.exit.kind = XI_EXIT_JUMP;
		if (xi_emit(out, &l) != XI_OK || xi_emit(out, &x) != XI_OK)
			return XI_FULL;	/* cannot happen: the ops were kept */
	}
	tr->n = 0;
	return XI_OK;
}

/* XI_LIFT_CALLS: the inlined callee's unconditional return `ret` (an XI_EXIT_IND of kind RETURN, just removed from the
 * block) becomes: t = its target as the exit computes it; x = t ^ key; if x == 0 go on after the call (Lcont); else the
 * indirect exit as before. key = the call's return address | T (a guest address: relocatable). XI_FULL: nothing was
 * emitted (the caller puts ret back) */
static xi_status inline_return(xi_block *b, const xi_op *ret, uint32_t key)
{
	uint16_t nops0 = b->nops, ntemps0 = b->ntemps, nlabels0 = b->nlabels;
	xd_insn d0 = { 0 };	/* E() reads only L->insn; thumb() is not used here */
	lift L = { b, &d0, ret->insn, 0, 0, XI_OK };
	xi_temp v = ret->src[0], t = v;
	if (ret->a.exit.interwork == XI_IW_KEEP)
		t = ret->a.exit.thumb ? E2(&L, XI_ORR, v, cst(&L, 1)) : E2(&L, XI_AND, v, cst(&L, ~3u));
	else if (ret->a.exit.interwork != XI_IW_BIT0)
		L.st = XI_BAD;		/* XI_IW_FORCE: a call, never a return */
	xi_temp x = E2(&L, XI_EOR, t, acst(&L, key));
	uint32_t l = label(&L);
	E(&L, XI_BRANCH_IFNOT, XI_W32, 0, x, XI_NONE, XI_NONE, l);
	if (L.st == XI_OK && xi_emit(b, ret) != XI_OK)
		L.st = XI_FULL;
	place(&L, l);
	if (L.st != XI_OK) {
		b->nops = nops0;
		b->ntemps = ntemps0;
		b->nlabels = nlabels0;
		return XI_FULL;
	}
	return XI_OK;
}

xi_status xi_lift_block(const uint8_t *code, uint32_t avail, uint32_t addr, int is_thumb, const xi_lift_limits *limits,
                        xi_block *out)
{
	if (!code || !limits || !out || limits->max_insns == 0 || out->maxinsns == 0)
		return XI_BAD;
	uint32_t off = 0;
	uint32_t opts = (limits->options & XI_LIFT_SPLIT_BL) ? XD_OPT_SPLIT_BL : 0;
	uint32_t cur = addr;
	int th = is_thumb ? 1 : 0;
	trace tr = { (limits->options & XI_LIFT_TRACE) ? 1u : 0u, 0, { 0 }, { 0 }, { 0 } };
	uint16_t keep = (uint16_t)(1u + (tr.on ? 2u * XI_TRACE_PENDING : 0u));
	if (out->maxops < keep + 1u)
		return XI_BAD;
	out->maxops = (uint16_t)(out->maxops - keep);	/* kept for the closing fall-through exit (and the pending targets) */
	/* XI_LIFT_CALLS: the main range [addr, main_end) and one inlined callee; `code`/`avail`/`off` are the current range's */
	const uint8_t *mcode = code;
	uint32_t mavail = avail, moff = 0, ret_key = 0, main_end = addr, callee_insns = 0;
	int calls = (limits->options & XI_LIFT_CALLS) && limits->fetch, in_callee = 0, mth = th;
	/* the block as it was at the call, to roll the callee back to (a callee is inlined whole or not at all) */
	xi_op call_exit = { 0 };
	uint16_t s_nops = 0, s_ninsns = 0, s_ntemps = 0, s_nlabels = 0;
	trace s_tr = tr;
	out->main_end = out->alt_addr = out->alt_end = out->alt_ret = 0;
	out->alt_thumb = 0;
	for (;;) {
		uint16_t i = out->ninsns;
		int stop_before = 0;
		xi_status st = XI_OK;
		xd_insn d;
		if (in_callee && callee_insns >= XI_CALLEE_MAX_INSNS)
			goto rollback;	/* not a short callee: the block ends at the call as without XI_LIFT_CALLS */
		if (tr.on && i > 0) {	/* the labels of the branches to this instruction, owned by the one before */
			for (uint32_t k = 0; k < tr.n;) {
				if (tr.addr[k] != cur || tr.thumb[k] != (uint32_t)th) {
					k++;
					continue;
				}
				xi_op l = { 0 };
				l.op = XI_LABEL;
				l.insn = (uint16_t)(i - 1);
				l.a.imm = tr.label[k];
				if (xi_emit(out, &l) != XI_OK) {
					stop_before = 1;	/* no room: the target stays pending (an exit at the end) */
					break;
				}
				tr.addr[k] = tr.addr[tr.n - 1];
				tr.label[k] = tr.label[tr.n - 1];
				tr.thumb[k] = tr.thumb[tr.n - 1];
				tr.n--;
			}
		}
		if (stop_before || i >= limits->max_insns || i >= out->maxinsns) {
			stop_before = 1;
		} else {
			xd_status ds = xd_decode(cur, th ? XD_ISA_THUMB : XD_ISA_ARM, code + off, avail - off, opts, &d);
			if (ds == XD_NEED_MORE) {
				st = XI_NEED_MORE;
			} else if (ds != XD_OK) {
				if (in_callee)
					goto rollback;
				return XI_BAD;
			} else {
				out->insns[i].addr = cur;
				out->insns[i].op = d.op;
				out->insns[i].size = d.size;
				out->insns[i].thumb = (uint8_t)th;
				out->insns[i].helper = 0;
				out->ninsns++;
				int ended = 0, hl = 0;
				st = lift_insn(out, &d, i, &ended, &hl, &tr);
				if (st == XI_OK) {
					out->insns[i].helper = (uint8_t)hl;
					cur += d.size;
					off += d.size;
					if (in_callee) {
						callee_insns++;
						if (cur > out->alt_end)
							out->alt_end = cur;
					} else if (cur > main_end) {
						main_end = cur;
					}
					const xi_op *lo = &out->ops[out->nops - 1u];
					if (ended && calls && !in_callee && !out->alt_end && (d.op == XD_OP_BL || d.op == XD_OP_BLX_IMM) &&
					    lo->op == XI_EXIT && lo->a.exit.kind == XI_EXIT_CALL && lo->insn == i) {
						/* an unconditional direct call: go on in the callee when the caller gives its bytes */
						const uint8_t *cc = 0;
						uint32_t ca = 0, ct = lo->a.exit.thumb, ctarget = lo->a.exit.target;
						if (limits->fetch(limits->user, ctarget, ct, &cc, &ca) && cc && ca) {
							call_exit = *lo;
							s_nops = out->nops;	/* with the call's exit */
							s_ninsns = out->ninsns;
							s_ntemps = out->ntemps;
							s_nlabels = out->nlabels;
							s_tr = tr;
							callee_insns = 0;
							out->nops--;		/* the call's exit */
							ret_key = cur | (th ? 1u : 0u);
							moff = off;
							mth = th;
							code = cc;
							avail = ca;
							off = 0;
							cur = ctarget;
							th = (int)ct;
							in_callee = 1;
							out->alt_addr = ctarget;
							out->alt_end = ctarget;
							out->alt_ret = ret_key;
							out->alt_thumb = (uint8_t)ct;
							continue;
						}
					}
					if (ended && in_callee && lo->op == XI_EXIT_IND && lo->a.exit.kind == XI_EXIT_RETURN &&
					    lo->insn == i) {
						/* the callee's unconditional return: compare, then on inline in the main range */
						xi_op ret = *lo;
						out->nops--;
						if (inline_return(out, &ret, ret_key) == XI_OK) {
							code = mcode;
							avail = mavail;
							off = moff;
							cur = ret_key & ~1u;
							th = mth;
							in_callee = 0;
							continue;
						}
						if (xi_emit(out, &ret) != XI_OK)
							return XI_FULL;	/* cannot happen: its op was just removed */
					}
					if (ended && in_callee)
						goto rollback;	/* the callee ends some other way: not inlined */
					if (ended)
						break;
					continue;
				}
				out->ninsns--;
			}
		}
		if (in_callee)
			goto rollback;		/* the block would end inside the callee: not inlined */
		if (stop_before || st == XI_FULL || st == XI_UNSUPPORTED || st == XI_NEED_MORE) {
			out->maxops = (uint16_t)(out->maxops + keep);
			if (out->ninsns == 0)
				return st == XI_OK ? XI_BAD : st;
			/* end the block before this instruction: a fall-through exit owned by the last instruction */
			xi_op o = { 0 };
			o.op = XI_EXIT;
			o.insn = (uint16_t)(out->ninsns - 1);
			o.a.exit.target = cur;
			o.a.exit.thumb = (uint8_t)th;
			o.a.exit.kind = XI_EXIT_FALLTHROUGH;
			if (xi_emit(out, &o) != XI_OK)
				return XI_FULL;	/* cannot happen: one op was kept */
			if (close_pending(out, &tr) != XI_OK)
				return XI_FULL;
			out->main_end = main_end;
			return xi_verify(out);
		}
	}
	goto done;
rollback:
	/* XI_LIFT_CALLS: the callee did not return inline within XI_CALLEE_MAX_INSNS instructions: the block as it was at
	 * the call, ending with the call's exit (exactly the block without the option) */
	out->nops = s_nops;
	out->ops[s_nops - 1u] = call_exit;
	out->ninsns = s_ninsns;
	out->ntemps = s_ntemps;
	out->nlabels = s_nlabels;
	tr = s_tr;
	out->alt_addr = out->alt_end = out->alt_ret = 0;
	out->alt_thumb = 0;
done:
	out->maxops = (uint16_t)(out->maxops + keep);
	if (close_pending(out, &tr) != XI_OK)
		return XI_FULL;
	out->main_end = main_end;
	return xi_verify(out);
}

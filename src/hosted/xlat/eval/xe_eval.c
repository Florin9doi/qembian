/* xe_eval.c: executes an xi_block on an xg_context (tests only; plan 5.2, 8). Original work for qembian. */
#include "xe.h"
#include "xh.h"

static uint32_t nzcv_add(uint32_t a, uint32_t b, uint32_t cin, uint32_t *res)
{
	uint64_t u = (uint64_t)a + b + cin;
	int64_t s = (int64_t)(int32_t)a + (int32_t)b + (int64_t)cin;
	uint32_t r = (uint32_t)u;
	*res = r;
	return (r & 0x80000000u) | (r == 0 ? 0x40000000u : 0) | ((u >> 32) ? 0x20000000u : 0) |
		((s != (int32_t)r) ? 0x10000000u : 0);
}

static int cond_holds(uint32_t c, uint32_t f)
{
	int n = (f >> 31) & 1, z = (f >> 30) & 1, cc = (f >> 29) & 1, v = (f >> 28) & 1;
	switch (c) {
	case 0: return z;
	case 1: return !z;
	case 2: return cc;
	case 3: return !cc;
	case 4: return n;
	case 5: return !n;
	case 6: return v;
	case 7: return !v;
	case 8: return cc && !z;
	case 9: return !cc || z;
	case 10: return n == v;
	case 11: return n != v;
	case 12: return !z && n == v;
	case 13: return z || n != v;
	default: return 1;
	}
}

static uint32_t shift(uint32_t kind, uint32_t v, uint32_t amt)
{
	amt &= 0xffu;
	switch (kind) {
	case XI_LSL: return amt >= 32 ? 0 : v << amt;
	case XI_LSR: return amt >= 32 ? 0 : v >> amt;
	case XI_ASR: return amt >= 32 ? (uint32_t)((int32_t)v >> 31) : (uint32_t)((int32_t)v >> amt);
	default: amt &= 31; return amt ? (v >> amt) | (v << (32 - amt)) : v;
	}
}

static uint32_t shift_c(uint32_t kind, uint32_t v, uint32_t amt, uint32_t cin)
{
	amt &= 0xffu;
	if (amt == 0)
		return cin & 1u;
	switch (kind) {
	case XD_SH_LSL: return amt > 32 ? 0 : (v >> (32 - amt)) & 1u;
	case XD_SH_LSR: return amt > 32 ? 0 : (v >> (amt - 1)) & 1u;
	case XD_SH_ASR: return amt >= 32 ? v >> 31 : (v >> (amt - 1)) & 1u;
	default: amt &= 31; return amt ? (v >> (amt - 1)) & 1u : v >> 31;
	}
}

static uint32_t clz(uint32_t v)
{
	uint32_t n = 0;
	if (!v)
		return 32;
	while (!(v & 0x80000000u)) {
		v <<= 1;
		n++;
	}
	return n;
}

static uint32_t bswap(uint32_t v)
{
	return (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24);
}

static uint32_t size_of(uint32_t kind)
{
	static const uint8_t s[] = { 1, 1, 2, 2, 4, 8 };
	return kind < 6 ? s[kind] : 4;
}

/* the address an abort reports for an access of size bytes at addr that failed as a whole: the first byte that is not
 * readable (an unaligned access crossing into an unmapped page reports the page start, as qemu-arm does
 * [inferred for the ARM1176: its FAR gives the address of the access part that aborted]) */
static uint32_t first_bad(const xe_env *env, uint32_t addr, uint32_t size)
{
	uint32_t v;
	for (uint32_t i = 0; i < size; i++)
		if (env->read(env->user, addr + i, 1, &v))
			return addr + i;
	return addr;
}

/* a load of kind at addr; 0 ok, else XG_EXC_* */
static uint32_t do_read(const xe_env *env, uint32_t addr, uint32_t kind, uint32_t flags, uint64_t *out)
{
	uint32_t sz = size_of(kind);
	if ((flags & XI_MEMF_ALIGN) && (addr & (sz - 1)))
		return XG_EXC_ALIGN;
	if (kind == XI_MEM_U64) {
		uint32_t lo, hi;
		if (env->read(env->user, addr, 4, &lo) || env->read(env->user, addr + 4, 4, &hi))
			return XG_EXC_DATA;
		*out = ((uint64_t)hi << 32) | lo;
		return 0;
	}
	uint32_t v;
	if (env->read(env->user, addr, sz, &v))
		return XG_EXC_DATA;
	if (kind == XI_MEM_S8)
		v = (uint32_t)(int32_t)(int8_t)v;
	else if (kind == XI_MEM_S16)
		v = (uint32_t)(int32_t)(int16_t)v;
	*out = v;
	return 0;
}

static uint32_t do_write(const xe_env *env, uint32_t addr, uint32_t kind, uint32_t flags, uint64_t v)
{
	uint32_t sz = size_of(kind);
	if ((flags & XI_MEMF_ALIGN) && (addr & (sz - 1)))
		return XG_EXC_ALIGN;
	if (kind == XI_MEM_U64) {
		/* [inferred] two word stores, low address first (a fault on the second leaves the first written) */
		if (env->write(env->user, addr, 4, (uint32_t)v) || env->write(env->user, addr + 4, 4, (uint32_t)(v >> 32)))
			return XG_EXC_DATA;
		return 0;
	}
	return env->write(env->user, addr, sz, (uint32_t)v) ? XG_EXC_DATA : 0;
}

static uint64_t call_helper(uint32_t id, uint64_t a, uint64_t b, uint64_t c, uint32_t *aux)
{
	uint32_t x = (uint32_t)a, y = (uint32_t)b, z = (uint32_t)c;
	if (id < XI_H_QADD)
		return xh_parallel(id / 6, id % 6, x, y, aux);
	switch (id) {
	case XI_H_QADD: case XI_H_QSUB: case XI_H_QDADD: case XI_H_QDSUB: return xh_qaddsub(id - XI_H_QADD, x, y, aux);
	case XI_H_SSAT: return xh_ssat(x, y, aux);
	case XI_H_USAT: return xh_usat(x, y, aux);
	case XI_H_SSAT16: return xh_ssat16(x, y, aux);
	case XI_H_USAT16: return xh_usat16(x, y, aux);
	case XI_H_SEL: return xh_sel(x, y, z);
	case XI_H_USAD8: return xh_usad8(x, y);
	case XI_H_SXTAB16: return xh_xtab16(1, x, y);
	case XI_H_UXTAB16: return xh_xtab16(0, x, y);
	case XI_H_SMLABB: return xh_smla(0, 0, x, y, z, aux);
	case XI_H_SMLATB: return xh_smla(1, 0, x, y, z, aux);
	case XI_H_SMLABT: return xh_smla(0, 1, x, y, z, aux);
	case XI_H_SMLATT: return xh_smla(1, 1, x, y, z, aux);
	case XI_H_SMLAWB: return xh_smlaw(0, x, y, z, aux);
	case XI_H_SMLAWT: return xh_smlaw(1, x, y, z, aux);
	case XI_H_SMLALBB: return xh_smlal(0, 0, x, y, c);
	case XI_H_SMLALTB: return xh_smlal(1, 0, x, y, c);
	case XI_H_SMLALBT: return xh_smlal(0, 1, x, y, c);
	case XI_H_SMLALTT: return xh_smlal(1, 1, x, y, c);
	case XI_H_SMLAD: return xh_smlad(0, 0, x, y, z, aux);
	case XI_H_SMLADX: return xh_smlad(0, 1, x, y, z, aux);
	case XI_H_SMLSD: return xh_smlad(1, 0, x, y, z, aux);
	case XI_H_SMLSDX: return xh_smlad(1, 1, x, y, z, aux);
	case XI_H_SMLALD: return xh_smlald(0, 0, x, y, c);
	case XI_H_SMLALDX: return xh_smlald(0, 1, x, y, c);
	case XI_H_SMLSLD: return xh_smlald(1, 0, x, y, c);
	case XI_H_SMLSLDX: return xh_smlald(1, 1, x, y, c);
	case XI_H_SMMLA: return xh_smmla(0, 0, x, y, z);
	case XI_H_SMMLAR: return xh_smmla(0, 1, x, y, z);
	case XI_H_SMMLS: return xh_smmla(1, 0, x, y, z);
	case XI_H_SMMLSR: return xh_smmla(1, 1, x, y, z);
	default:
		if (id >= XI_H_VFP && id < XI_H_VFP + 2 * XI_V_COUNT)
			return xh_vfp((id - XI_H_VFP) / 2, (id - XI_H_VFP) & 1, a, b, c, aux);
		return 0;
	}
}

static uint32_t get_slot(const xg_context *ctx, uint32_t s, uint64_t *v64)
{
	if (s < 15)
		return ctx->r[s];
	switch (s) {
	case XI_NZCV: return ctx->cpsr & 0xf0000000u;
	case XI_Q: return (ctx->cpsr >> 27) & 1u;
	case XI_GE: return ctx->cpsr & XG_CPSR_GE;
	case XI_FPSCR: return ctx->fpscr;
	case XI_TPIDRURW: return ctx->tpidrurw;
	case XI_TPIDRURO: return ctx->tpidruro;
	case XI_E: return (ctx->cpsr >> 9) & 1u;
	default:
		*v64 = ctx->d[s - XI_D0];
		return 0;
	}
}

static void set_slot(xg_context *ctx, uint32_t s, uint64_t v)
{
	uint32_t w = (uint32_t)v;
	if (s < 15) {
		ctx->r[s] = w;
		return;
	}
	switch (s) {
	case XI_NZCV: ctx->cpsr = (ctx->cpsr & 0x0fffffffu) | (w & 0xf0000000u); return;
	case XI_Q: ctx->cpsr = (ctx->cpsr & ~(uint32_t)XG_CPSR_Q) | ((w & 1u) << 27); return;
	case XI_GE: ctx->cpsr = (ctx->cpsr & ~(uint32_t)XG_CPSR_GE) | (w & XG_CPSR_GE); return;
	case XI_FPSCR: ctx->fpscr = w; return;
	case XI_TPIDRURW: ctx->tpidrurw = w; return;
	case XI_TPIDRURO: ctx->tpidruro = w; return;
	case XI_E: ctx->cpsr = (ctx->cpsr & ~(uint32_t)XG_CPSR_E) | ((w & 1u) << 9); return;
	default: ctx->d[s - XI_D0] = v; return;
	}
}

static void set_pc(xg_context *ctx, uint32_t pc, int thumb)
{
	ctx->r[15] = pc;
	ctx->cpsr = thumb ? (ctx->cpsr | XG_CPSR_T) : (ctx->cpsr & ~(uint32_t)XG_CPSR_T);
}

static void fault(const xi_block *b, xg_context *ctx, xe_result *out, uint32_t insn, uint32_t exc, uint32_t addr)
{
	set_pc(ctx, b->insns[insn].addr, b->insns[insn].thumb);
	out->end = XE_FAULT;
	out->exc = exc;
	out->addr = addr;
	out->insn = insn;
}

xe_status xe_run(const xi_block *b, xg_context *ctx, const xe_env *env, uint64_t *t, uint32_t ntemps_max,
                 xe_result *out)
{
	if (xi_verify(b) != XI_OK)
		return XE_BAD_BLOCK;
	if ((uint32_t)b->ntemps + 1 > ntemps_max)
		return XE_NO_SPACE;
	t[0] = 0;
	for (uint32_t i = 0; i < b->nops; i++) {
		const xi_op *o = &b->ops[i];
		uint64_t A = t[o->src[0]], B = t[o->src[1]], C = t[o->src[2]];
		uint32_t a = (uint32_t)A, bb = (uint32_t)B, c = (uint32_t)C;
		uint64_t r = 0, r2 = 0;
		int w64 = o->width == XI_W64;
		switch (o->op) {
		case XI_NOP: case XI_LABEL: break;
		case XI_CONST: r = w64 ? o->imm64 : o->a.imm; break;
		case XI_GET: {
			uint64_t v64 = 0;
			uint32_t v = get_slot(ctx, o->a.imm, &v64);
			r = o->a.imm >= XI_D0 ? v64 : v;
			break;
		}
		case XI_SET: set_slot(ctx, o->a.imm, A); break;
		case XI_GETS: {
			uint64_t d = ctx->d[o->a.imm / 2];
			r = (o->a.imm & 1) ? d >> 32 : d & 0xffffffffu;
			break;
		}
		case XI_SETS: {
			uint64_t *d = &ctx->d[o->a.imm / 2];
			*d = (o->a.imm & 1) ? ((*d & 0xffffffffu) | ((uint64_t)a << 32)) : ((*d & ~0xffffffffull) | a);
			break;
		}
		case XI_ADD: r = w64 ? A + B : (uint32_t)(a + bb); break;
		case XI_SUB: r = w64 ? A - B : (uint32_t)(a - bb); break;
		case XI_ADC: r = (uint32_t)(a + bb + ((c >> 29) & 1u)); break;
		case XI_SBC: r = (uint32_t)(a - bb - 1u + ((c >> 29) & 1u)); break;
		case XI_ADDF: { uint32_t x; r2 = nzcv_add(a, bb, 0, &x); r = x; break; }
		case XI_ADCF: { uint32_t x; r2 = nzcv_add(a, bb, (c >> 29) & 1u, &x); r = x; break; }
		case XI_SUBF: { uint32_t x; r2 = nzcv_add(a, ~bb, 1, &x); r = x; break; }
		case XI_SBCF: { uint32_t x; r2 = nzcv_add(a, ~bb, (c >> 29) & 1u, &x); r = x; break; }
		case XI_AND: r = w64 ? (A & B) : (a & bb); break;
		case XI_ORR: r = w64 ? (A | B) : (a | bb); break;
		case XI_EOR: r = w64 ? (A ^ B) : (a ^ bb); break;
		case XI_BIC: r = w64 ? (A & ~B) : (a & ~bb); break;
		case XI_NOT: r = w64 ? ~A : (uint32_t)~a; break;
		case XI_LOGICF: {
			int neg = o->a.imm ? (int)(A >> 63) : (int)(a >> 31);
			int zero = o->a.imm ? A == 0 : a == 0;
			uint32_t f = (c & 0x30000000u);
			if (o->src[1] != XI_NONE)
				f = (f & ~0x20000000u) | ((bb & 1u) << 29);
			r = f | (neg ? 0x80000000u : 0) | (zero ? 0x40000000u : 0);
			break;
		}
		case XI_MUL: r = (uint32_t)(a * bb); break;
		case XI_UMULL: r = (uint64_t)a * bb; break;
		case XI_SMULL: r = (uint64_t)((int64_t)(int32_t)a * (int32_t)bb); break;
		case XI_SPLIT_LO: r = (uint32_t)A; break;
		case XI_SPLIT_HI: r = (uint32_t)(A >> 32); break;
		case XI_JOIN: r = ((uint64_t)a << 32) | bb; break;
		case XI_LSL: case XI_LSR: case XI_ASR: case XI_ROR: r = shift(o->op, a, bb); break;
		case XI_SHIFT_C: r = shift_c(o->a.imm, a, bb, c); break;
		case XI_RRX: r = ((bb & 1u) << 31) | (a >> 1); break;
		case XI_CLZ: r = clz(a); break;
		case XI_REV: r = bswap(a); break;
		case XI_REV16: r = ((a >> 8) & 0x00ff00ffu) | ((a << 8) & 0xff00ff00u); break;
		case XI_REVSH: r = (uint32_t)(int32_t)(int16_t)(((a >> 8) & 0xffu) | ((a & 0xffu) << 8)); break;
		case XI_SXTB: r = (uint32_t)(int32_t)(int8_t)a; break;
		case XI_SXTH: r = (uint32_t)(int32_t)(int16_t)a; break;
		case XI_UXTB: r = a & 0xffu; break;
		case XI_UXTH: r = a & 0xffffu; break;
		case XI_CMPEQ: r = a == bb; break;
		case XI_CMPULT: r = a < bb; break;
		case XI_SELECT: r = a ? B : C; break;
		case XI_CONDTEST: r = (uint32_t)cond_holds(o->a.imm, a); break;
		case XI_LOAD: case XI_STORE: case XI_LOADEX: case XI_STOREEX: case XI_SWAP: {
			uint32_t addr = a + (o->src[1] != XI_NONE ? bb : (uint32_t)o->a.mem.offset);
			uint32_t k = o->a.mem.kind, fl = o->a.mem.flags, e = 0;
			if (o->op == XI_LOAD) {
				e = do_read(env, addr, k, fl, &r);
			} else if (o->op == XI_STORE) {
				e = do_write(env, addr, k, fl, C);
			} else if (o->op == XI_LOADEX) {
				e = do_read(env, addr, k, fl, &r);
				if (!e) {
					ctx->excl_valid = 1;
					ctx->excl_addr = addr;
					ctx->excl_size = size_of(k);
					ctx->excl_value = r;
				}
			} else if (o->op == XI_STOREEX) {
				/* the reservation, then a compare-and-store against the value the ldrex read (the translator's host
				 * atomic, qemu-arm's rule too): memory written since then fails the strex */
				r = 1;
				if (ctx->excl_valid && ctx->excl_addr == addr && ctx->excl_size == size_of(k)) {
					uint64_t now = 0;
					e = do_read(env, addr, k, fl, &now);
					if (!e && now == ctx->excl_value) {
						e = do_write(env, addr, k, fl, C);
						r = 0;
					}
				}
				if (!e)
					ctx->excl_valid = 0;
			} else {
				e = do_read(env, addr, k, fl, &r);
				if (!e)
					e = do_write(env, addr, k, fl, C);
			}
			if (e) {
				if (e == XG_EXC_DATA && size_of(k) <= 4)
					addr = first_bad(env, addr, size_of(k));
				fault(b, ctx, out, o->insn, e, addr);
				return XE_OK;
			}
			break;
		}
		case XI_CLREX: ctx->excl_valid = 0; break;
		case XI_BRANCH_IF: case XI_BRANCH_IFNOT:
			if ((a != 0) == (o->op == XI_BRANCH_IF)) {
				uint32_t j = i + 1;
				while (j < b->nops && !(b->ops[j].op == XI_LABEL && b->ops[j].a.imm == o->a.imm))
					j++;
				i = j;	/* the label itself is a no-op */
				continue;
			}
			break;
		case XI_EXIT:
			set_pc(ctx, o->a.exit.target, o->a.exit.thumb);
			out->end = XE_EXIT;
			out->exit_kind = o->a.exit.kind;
			out->insn = o->insn;
			return XE_OK;
		case XI_EXIT_IND: {
			int th = o->a.exit.thumb;
			uint32_t pc = a;
			if (o->a.exit.interwork == XI_IW_BIT0) {
				th = (int)(pc & 1u);
				pc &= ~1u;
			} else {
				if (o->a.exit.interwork == XI_IW_FORCE)
					th = o->a.exit.thumb;
				pc &= th ? ~1u : ~3u;
			}
			set_pc(ctx, pc, th);
			out->end = XE_EXIT;
			out->exit_kind = o->a.exit.kind;
			out->insn = o->insn;
			return XE_OK;
		}
		case XI_SVC: {
			const xi_insninfo *ii = &b->insns[o->insn];
			set_pc(ctx, ii->addr + ii->size, ii->thumb);
			if (env->svc)
				env->svc(env->user, ctx, o->a.imm);
			break;
		}
		case XI_HELPER: {
			uint32_t aux = o->src[3] != XI_NONE ? (uint32_t)t[o->src[3]] : 0;
			r = call_helper(o->a.imm, A, B, C, &aux);
			if (!w64)
				r = (uint32_t)r;
			r2 = aux;
			break;
		}
		case XI_VFP_VECTOR: {
			uint32_t x = o->a.imm;
			xh_vfp_vector(XI_VEC_OP(x), (int)XI_VEC_DBL(x), XI_VEC_VD(x), XI_VEC_VN(x), XI_VEC_VM(x), ctx->d,
			              &ctx->fpscr);
			break;
		}
		case XI_FAULT:
			fault(b, ctx, out, o->insn, o->a.imm == XI_FAULT_BKPT ? XG_EXC_BKPT : XG_EXC_UNDEF,
			      b->insns[o->insn].addr);
			return XE_OK;
		default:
			return XE_BAD_BLOCK;
		}
		if (o->dst)
			t[o->dst] = r;
		if (o->dst2)
			t[o->dst2] = r2;
	}
	return XE_BAD_BLOCK;	/* xi_verify guarantees a terminator */
}

/* xi.c: IR blocks: building, verification, names (module `ir`, hosted-arm64 plan 5.2). Original work for qembian. */
#include "xi.h"

void xi_init(xi_block *b, uint32_t entry, int thumb, xi_op *ops, uint16_t maxops, xi_insninfo *insns, uint16_t maxinsns)
{
	b->entry = entry;
	b->thumb = thumb ? 1u : 0u;
	b->pad = 0;
	b->nops = 0;
	b->maxops = maxops;
	b->ninsns = 0;
	b->maxinsns = maxinsns;
	b->ntemps = 0;
	b->nlabels = 0;
	b->ops = ops;
	b->insns = insns;
	b->main_end = 0;
	b->alt_addr = 0;
	b->alt_end = 0;
	b->alt_ret = 0;
	b->alt_thumb = 0;
	b->pad2[0] = b->pad2[1] = b->pad2[2] = 0;
}

xi_temp xi_new_temp(xi_block *b)
{
	if (b->ntemps == 0xffffu)
		return XI_NONE;
	return ++b->ntemps;
}

xi_status xi_emit(xi_block *b, const xi_op *op)
{
	if (b->nops >= b->maxops)
		return XI_FULL;
	b->ops[b->nops++] = *op;
	return XI_OK;
}

static int is_mem(uint32_t op)
{
	return op == XI_LOAD || op == XI_STORE || op == XI_LOADEX || op == XI_STOREEX || op == XI_SWAP;
}

static int is_term(uint32_t op)
{
	return op == XI_EXIT || op == XI_EXIT_IND || op == XI_FAULT;
}

/* number of sources an op reads (the rest must be XI_NONE, except the optional ones) */
static uint32_t nsrc(uint32_t op)
{
	switch (op) {
	case XI_NOP: case XI_CONST: case XI_GET: case XI_GETS: case XI_LABEL: case XI_EXIT: case XI_SVC: case XI_FAULT:
	case XI_CLREX: case XI_VFP_VECTOR:
		return 0;
	case XI_SET: case XI_SETS: case XI_NOT: case XI_CLZ: case XI_REV: case XI_REV16: case XI_REVSH: case XI_SXTB:
	case XI_SXTH: case XI_UXTB: case XI_UXTH: case XI_SPLIT_LO: case XI_SPLIT_HI: case XI_CONDTEST:
	case XI_BRANCH_IF: case XI_BRANCH_IFNOT: case XI_EXIT_IND:
		return 1;
	case XI_ADC: case XI_ADCF: case XI_SBC: case XI_SBCF: case XI_SHIFT_C: case XI_SELECT: case XI_LOGICF:
	case XI_STORE: case XI_STOREEX: case XI_SWAP: case XI_HELPER:
		return 3;
	default:
		return 2;
	}
}

/* ---- definite assignment (review 2026-12-02, finding 5) ----
 * A use must be dominated by its temp's definition: defined on every path from the block's entry, not only earlier in
 * the op list (a forward branch could skip the definition and reach the use). Branches go forward only, so the code is
 * a DAG in op order: each op's dominators are found by walking blocks. A block starts at op 0 or at a LABEL; inside a
 * block an earlier op dominates a later one; a label's immediate dominator is the nearest common dominator of its
 * predecessors (the branches to it and, unless the op before it ends the block's path, the op before it). */
enum { VMAXT = 4096, VMAXL = 512, VNONE = 0xffffu };
typedef struct vstate {
	uint16_t npos;			/* labels placed so far */
	uint16_t lpos[VMAXL];		/* their op positions, increasing */
	uint16_t lidom[VMAXL];		/* placed label k: its immediate dominator (an op position; VNONE: unreachable) */
	uint16_t pend[VMAXL];		/* label id: the dominator its branches so far have in common (VNONE: none yet) */
} vstate;

/* the block head of op x: the last placed label at or before x, or 0 (entry); *k = its index or -1 */
static uint32_t vhead(const vstate *v, uint32_t x, int *k)
{
	int lo = 0, hi = v->npos;	/* first index with lpos > x */
	while (lo < hi) {
		int mid = (lo + hi) / 2;
		if (v->lpos[mid] <= x)
			lo = mid + 1;
		else
			hi = mid;
	}
	*k = lo - 1;
	return lo ? v->lpos[lo - 1] : 0u;
}

/* the nearest op dominating both a and b (VNONE: a path reaches one of them without the other: unreachable code) */
static uint32_t vnca(const vstate *v, uint32_t a, uint32_t b)
{
	for (;;) {
		if (a == VNONE || b == VNONE)
			return VNONE;
		if (a == b)
			return a;
		if (a < b) {
			uint32_t t = a;
			a = b;
			b = t;
		}
		int k;
		uint32_t h = vhead(v, a, &k);
		if (h <= b)
			return b;	/* b is in a's block, before it */
		a = v->lidom[k];	/* h is a label after b: up to its dominator */
	}
}

/* op d dominates op u (d < u) */
static int vdom(const vstate *v, uint32_t d, uint32_t u)
{
	return vnca(v, d, u) == d;
}

/* widths: what an op requires of its sources and produces (0 = not checked) */
static int vw_ok(const xi_op *o, const uint8_t *w)
{
	uint32_t k = o->a.mem.kind;
	int w64 = o->width == XI_W64;
#define W(t) (w[(t)])
	switch (o->op) {
	case XI_SPLIT_LO: case XI_SPLIT_HI:
		return W(o->src[0]) && !w64;
	case XI_JOIN:
		return !W(o->src[0]) && !W(o->src[1]) && w64;
	case XI_UMULL: case XI_SMULL:
		return !W(o->src[0]) && !W(o->src[1]) && w64;
	case XI_ADD: case XI_SUB: case XI_AND: case XI_ORR: case XI_EOR: case XI_BIC:
		return W(o->src[0]) == w64 && W(o->src[1]) == w64;
	case XI_NOT:
		return W(o->src[0]) == w64;
	case XI_LOAD: case XI_LOADEX:
		return !W(o->src[0]) && (o->src[1] == XI_NONE || !W(o->src[1])) && w64 == (k == XI_MEM_U64);
	case XI_STORE: case XI_STOREEX: case XI_SWAP:
		return !W(o->src[0]) && (o->src[1] == XI_NONE || !W(o->src[1])) && W(o->src[2]) == (k == XI_MEM_U64) &&
		       (o->op == XI_STORE || !w64);
	case XI_SET:
		return W(o->src[0]) == (o->a.imm >= XI_D0);
	case XI_GET:
		return w64 == (o->a.imm >= XI_D0);
	case XI_SETS: case XI_BRANCH_IF: case XI_BRANCH_IFNOT: case XI_EXIT_IND: case XI_CONDTEST:
		return !W(o->src[0]);
	default:
		return 1;
	}
#undef W
}

xi_status xi_verify(const xi_block *b)
{
	/* defpos[t]: the op that defines temp t (VNONE: none yet); wid[t]: its width; labels: bit 1 = branched to, bit 2 =
	 * placed. Fixed bounds keep it freestanding (about 14 KB of stack) */
	uint16_t defpos[VMAXT];
	uint8_t wid[VMAXT];
	uint8_t lab[VMAXL];
	vstate v;
	if (!b || b->ntemps >= VMAXT || b->nlabels > VMAXL || b->nops == 0 || b->nops >= VNONE)
		return XI_BAD;
	for (uint32_t i = 0; i <= b->ntemps; i++) {
		defpos[i] = VNONE;
		wid[i] = 0;
	}
	for (uint32_t i = 0; i < b->nlabels; i++) {
		lab[i] = 0;
		v.pend[i] = VNONE;
	}
	v.npos = 0;
	uint32_t set_insn = 0xffffffffu;
	int reach = 1;		/* some path from the entry reaches op i */
	for (uint32_t i = 0; i < b->nops; i++) {
		const xi_op *o = &b->ops[i];
		if (o->op >= XI_OPCODE_COUNT || o->insn >= b->ninsns || o->width > XI_W64)
			return XI_BAD;
		if (i > 0 && is_term(b->ops[i - 1].op) && o->op != XI_LABEL)
			return XI_BAD;	/* unreachable code after an exit */
		if (i > 0 && o->insn < b->ops[i - 1].insn)
			return XI_BAD;	/* ops in guest instruction order */
		if (o->op == XI_LABEL && i == 0) {	/* the entry itself: nothing branches back to it */
			if (o->a.imm >= b->nlabels || (lab[o->a.imm] & 4))
				return XI_BAD;
			lab[o->a.imm] |= 4;
		} else if (o->op == XI_LABEL) {
			if (o->a.imm >= b->nlabels || (lab[o->a.imm] & 4))
				return XI_BAD;
			lab[o->a.imm] |= 4;
			/* its dominator: the reachable branches' common one, and the op before when the path falls through */
			uint32_t d = v.pend[o->a.imm];
			if (i > 0 && reach && !is_term(b->ops[i - 1].op))
				d = d == VNONE ? i - 1 : vnca(&v, d, i - 1);
			reach = d != VNONE;	/* VNONE: nothing reaches it */
			v.lpos[v.npos] = (uint16_t)i;
			v.lidom[v.npos] = (uint16_t)d;
			v.npos++;
		}
		uint32_t n = nsrc(o->op);
		for (uint32_t s = 0; s < 4; s++) {
			xi_temp t = o->src[s];
			if (t == XI_NONE) {
				/* required sources: all but LOGICF src1 (C kept), helper sources, a memory op's offset */
				int optional = (o->op == XI_LOGICF && s == 1) || o->op == XI_HELPER ||
					((o->op == XI_LOAD || o->op == XI_STORE || o->op == XI_LOADEX || o->op == XI_STOREEX ||
					  o->op == XI_SWAP) && s == 1);
				if (s < n && !optional)
					return XI_BAD;
				continue;
			}
			if (s >= n && !(o->op == XI_HELPER && s == 3))
				return XI_BAD;
			if (t > b->ntemps || defpos[t] == VNONE)
				return XI_BAD;	/* used before (or without) its definition */
			/* defined on every path to here (code nothing reaches is not checked) */
			if (reach && !vdom(&v, defpos[t], i))
				return XI_BAD;
		}
		if (!vw_ok(o, wid))
			return XI_BAD;
		xi_temp d[2] = { o->dst, o->dst2 };
		for (uint32_t k = 0; k < 2; k++) {
			if (d[k] == XI_NONE)
				continue;
			if (d[k] > b->ntemps || defpos[d[k]] != VNONE)
				return XI_BAD;
			defpos[d[k]] = (uint16_t)i;
			wid[d[k]] = k == 0 ? o->width : 0;	/* dst2 (NZCV, aux) is 32-bit */
		}
		if (o->op == XI_BRANCH_IF || o->op == XI_BRANCH_IFNOT) {
			if (o->a.imm >= b->nlabels || (lab[o->a.imm] & 4))
				return XI_BAD;	/* forward only */
			lab[o->a.imm] |= 2;
			uint32_t pd = v.pend[o->a.imm];
			if (reach)
				v.pend[o->a.imm] = (uint16_t)(pd == VNONE ? i : vnca(&v, pd, i));
		}
		if ((o->op == XI_GET || o->op == XI_SET) && o->a.imm >= XI_SLOT_COUNT)
			return XI_BAD;
		if ((o->op == XI_GET || o->op == XI_SET) && (o->a.imm == 15 || (o->a.imm > XI_E && o->a.imm < XI_D0)))
			return XI_BAD;
		if ((o->op == XI_GETS || o->op == XI_SETS) && o->a.imm >= 64)
			return XI_BAD;
		/* recovery contract: no guest-state write of an instruction before its last memory access */
		if (o->op == XI_SET || o->op == XI_SETS || o->op == XI_VFP_VECTOR)
			set_insn = o->insn;
		if (is_mem(o->op) && set_insn == o->insn)
			return XI_BAD;
	}
	for (uint32_t i = 0; i < b->nlabels; i++)
		if ((lab[i] & 2) && !(lab[i] & 4))
			return XI_BAD;	/* a branch to a label never placed */
	if (!is_term(b->ops[b->nops - 1].op))
		return XI_BAD;
	return XI_OK;
}

static const char *const opnames[] = {
	"NOP", "CONST", "GET", "SET", "GETS", "SETS", "ADD", "ADDF", "ADC", "ADCF", "SUB", "SUBF", "SBC", "SBCF",
	"AND", "ORR", "EOR", "BIC", "NOT", "LOGICF", "MUL", "UMULL", "SMULL", "SPLIT_LO", "SPLIT_HI", "JOIN",
	"LSL", "LSR", "ASR", "ROR", "SHIFT_C", "RRX", "CLZ", "REV", "REV16", "REVSH", "SXTB", "SXTH", "UXTB", "UXTH",
	"CMPEQ", "CMPULT", "SELECT", "CONDTEST", "LOAD", "STORE", "LOADEX", "STOREEX", "CLREX", "SWAP",
	"LABEL", "BRANCH_IF", "BRANCH_IFNOT", "EXIT", "EXIT_IND", "SVC", "HELPER", "FAULT", "VFP_VECTOR",
};

_Static_assert(sizeof opnames / sizeof opnames[0] == XI_OPCODE_COUNT, "opnames out of step with xi_opcode");

const char *xi_opcode_name(uint32_t op)
{
	return op < XI_OPCODE_COUNT ? opnames[op] : "?";
}

const char *xi_status_name(uint32_t st)
{
	static const char *const n[] = { "OK", "FULL", "UNSUPPORTED", "BAD", "NEED_MORE" };
	return st < sizeof n / sizeof n[0] ? n[st] : "?";
}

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

xi_status xi_verify(const xi_block *b)
{
	/* defined[t]: bit 0 = defined; labels: bit 1 = branched to, bit 2 = defined. Fixed bound keeps it freestanding. */
	enum { MAXT = 4096, MAXL = 512 };
	uint8_t def[MAXT];
	uint8_t lab[MAXL];
	if (!b || b->ntemps >= MAXT || b->nlabels > MAXL || b->nops == 0)
		return XI_BAD;
	for (uint32_t i = 0; i <= b->ntemps; i++)
		def[i] = 0;
	for (uint32_t i = 0; i < b->nlabels; i++)
		lab[i] = 0;
	uint32_t last_mem_insn = 0xffffffffu, set_insn = 0xffffffffu;
	for (uint32_t i = 0; i < b->nops; i++) {
		const xi_op *o = &b->ops[i];
		if (o->op >= XI_OPCODE_COUNT || o->insn >= b->ninsns)
			return XI_BAD;
		if (i > 0 && is_term(b->ops[i - 1].op) && o->op != XI_LABEL)
			return XI_BAD;	/* unreachable code after an exit */
		if (i > 0 && o->insn < b->ops[i - 1].insn)
			return XI_BAD;	/* ops in guest instruction order */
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
			if (t > b->ntemps || !(def[t] & 1))
				return XI_BAD;
		}
		xi_temp d[2] = { o->dst, o->dst2 };
		for (uint32_t k = 0; k < 2; k++) {
			if (d[k] == XI_NONE)
				continue;
			if (d[k] > b->ntemps || (def[d[k]] & 1))
				return XI_BAD;
			def[d[k]] |= 1;
		}
		if (o->op == XI_LABEL) {
			if (o->a.imm >= b->nlabels || (lab[o->a.imm] & 4))
				return XI_BAD;
			lab[o->a.imm] |= 4;
		}
		if (o->op == XI_BRANCH_IF || o->op == XI_BRANCH_IFNOT) {
			if (o->a.imm >= b->nlabels || (lab[o->a.imm] & 4))
				return XI_BAD;	/* forward only */
			lab[o->a.imm] |= 2;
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
		if (is_mem(o->op)) {
			if (set_insn == o->insn)
				return XI_BAD;
			last_mem_insn = o->insn;
		}
	}
	(void)last_mem_insn;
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

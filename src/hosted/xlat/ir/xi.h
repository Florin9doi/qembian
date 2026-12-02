/* xi.h: the translator's IR (module `ir`, prefix xi_; hosted-arm64 plan 5.2, 5.8).
 *
 * A small linear IR close to ARM semantics: one xi_block holds the translation of one guest block (an entry address
 * and ARM/Thumb state to its exit). Values are temps (32 or 64 bits, SSA: written once); guest registers, flags and
 * memory are reached only through explicit ops, so a back end can keep guest registers in host registers and NZCV in
 * the host flags, and the evaluator (tests only) can run the block on an xg_context.
 *
 * Every op carries the index of the guest instruction it belongs to (`insn`): fault contracts, stop checks and
 * capture/replay map back through it (plan 5.5). Memory ops keep base, offset and kind apart (never pre-added), so the
 * access policy can elide checks or check stores only (p0-facts.md P0.6; decided in P3).
 *
 * Recovery contract (plan 5.5, checked by xi_verify): within one guest instruction no XI_SET/XI_SETS of guest state
 * comes before the instruction's last memory access, so a fault at any access sees the guest state as it was before
 * the instruction (stores of a multiple transfer may already have written memory, as on the ARM1176).
 *
 * Rules (plan 5.8): C11, freestanding, fixed-width types, no global mutable state, arenas owned by the caller, errors as
 * xi_status. This header is the module's only public one. Changes against the first draft: ir/README.md.
 * Original work for qembian.
 */
#ifndef XI_H
#define XI_H
#include <stdint.h>
#include <stddef.h>

#include "xd.h"	/* the decoder's public header (plan 5.8 include graph: decode -> ir) */

typedef enum xi_status {
	XI_OK = 0,
	XI_FULL,		/* the block's arena is full: end the block before this instruction */
	XI_UNSUPPORTED,	/* the lifter has no lowering for this op yet (the first instruction of a block) */
	XI_BAD,			/* a malformed block (a check in xi_verify) or a bad argument */
	XI_NEED_MORE	/* the first instruction is cut by the end of the readable bytes (the caller reads on) */
} xi_status;

typedef uint16_t xi_temp;		/* 0 = none */
#define XI_NONE ((xi_temp)0)

enum xi_width { XI_W32 = 0, XI_W64 = 1 };

/* guest state slots reached by XI_GET/XI_SET (a.imm) */
enum xi_slot {
	XI_R0 = 0,			/* r0-r14 = 0..14; r15 is never read (pc reads are constants) and written only by exits */
	XI_NZCV = 16,		/* the four flags as bits 31:28 of a 32-bit value (the same layout as cpsr); other bits 0 */
	XI_Q = 17,			/* the sticky Q flag (0/1) */
	XI_GE = 18,			/* GE[3:0] in bits 19:16 */
	XI_FPSCR = 19,
	XI_TPIDRURW = 20, XI_TPIDRURO = 21,
	XI_E = 22,			/* CPSR.E (0/1); memory ops are little-endian only (README doubt) */
	XI_D0 = 32,			/* VFP d0-d31 = 32..63 (64-bit); s(n) = a half of d(n/2): XI_GETS/XI_SETS below */
	XI_SLOT_COUNT = 64
};

typedef enum xi_opcode {
	XI_NOP = 0,
	/* values */
	XI_CONST,		/* dst = imm (W32: a.imm; W64: imm64) */
	XI_GET,			/* dst = slot a.imm (W64 for d registers) */
	XI_SET,			/* slot a.imm = src0 */
	XI_GETS, XI_SETS,	/* VFP single s(a.imm) <-> 32-bit temp (the lane of d(n/2), plan 5.3) */
	/* integer arithmetic (width W32 unless said); the *F forms also produce dst2 = NZCV as ARM defines it */
	XI_ADD, XI_ADDF, XI_ADC, XI_ADCF,	/* ADC: src2 = the NZCV value whose C is the carry-in. ADD: W32 or W64 */
	XI_SUB, XI_SUBF, XI_SBC, XI_SBCF,	/* SUB: W32 or W64 */
	XI_AND, XI_ORR, XI_EOR, XI_BIC, XI_NOT,	/* W32 or W64 */
	XI_LOGICF,		/* dst = NZCV: N, Z from src0 (64-bit when a.imm = 1), C = src1 (0/1; NONE keeps C), V kept;
					   src2 = the old NZCV. Logical S forms, MUL S (ARMv5+: C kept), long multiply S */
	XI_MUL,			/* W32 low product */
	XI_UMULL, XI_SMULL,	/* W64 dst = src0 * src1 (unsigned/signed 32x32) */
	XI_SPLIT_LO, XI_SPLIT_HI, XI_JOIN,	/* W64 <-> two W32 (JOIN: src0 high, src1 low) */
	XI_LSL, XI_LSR, XI_ASR, XI_ROR,		/* shift by src1 & 0xff (ARM register-shift semantics: >= 32 handled) */
	XI_SHIFT_C,		/* dst = shifter carry-out (0/1) of (kind a.imm = xd_shift_type LSL..ROR, value src0, amount
					   src1 & 0xff, carry-in src2 0/1); amount 0 gives the carry-in */
	XI_RRX,			/* dst = (carry-in src1 << 31) | (src0 >> 1) */
	XI_CLZ, XI_REV, XI_REV16, XI_REVSH, XI_SXTB, XI_SXTH, XI_UXTB, XI_UXTH,
	XI_CMPEQ, XI_CMPULT,	/* 0/1 (for lowering; not ARM flags) */
	XI_SELECT,		/* dst = src0 ? src1 : src2 */
	XI_CONDTEST,	/* dst = 1 if ARM condition a.imm (0-14) holds for NZCV src0 */
	/* memory: address = base src0 + (offset src1 (a signed 32-bit value) or a.mem.offset); a.mem: kind, flags */
	XI_LOAD, XI_STORE,			/* STORE: value src2 (W64 for XI_MEM_U64) */
	XI_LOADEX, XI_STOREEX,		/* ldrex/strex against the reservation (plan 5.3); STOREEX dst = 0 success / 1 fail */
	XI_CLREX,
	XI_SWAP,		/* swp/swpb: dst = old value, store src2 */
	/* control */
	XI_LABEL,		/* a.imm = label id (forward only: blocks are straight-line with skips) */
	XI_BRANCH_IF,	/* if src0 != 0 goto label a.imm */
	XI_BRANCH_IFNOT,
	XI_EXIT,		/* leave the block to guest address a.exit.target, ARM/Thumb a.exit.thumb; a.exit.kind: xi_exitkind */
	XI_EXIT_IND,	/* leave to the address in src0; a.exit.interwork: xi_interwork */
	XI_SVC,			/* an exec call: a.imm = the number; the next op continues after it */
	XI_HELPER,		/* dst = helper a.imm (xi_helper) of src0..src2; src3 = aux in (or NONE = 0), dst2 = aux out */
	XI_FAULT,		/* raise a guest exception at this instruction: a.imm = xi_fault */
	XI_VFP_VECTOR,	/* a VFP data-processing op under FPSCR.LEN/STRIDE != 0 (short vectors): reads and writes FPSCR and the
					   VFP registers of the vector; a.imm = XI_VEC(op, dbl, vd, vn, vm) */
	XI_OPCODE_COUNT
} xi_opcode;

enum xi_memkind { XI_MEM_U8 = 0, XI_MEM_S8, XI_MEM_U16, XI_MEM_S16, XI_MEM_U32, XI_MEM_U64 };
#define XI_MEMF_ALIGN 1u	/* the access needs natural alignment (ldm/stm, ldrd, ldrex, swp, VFP): else XG_EXC_ALIGN */
#define XI_MEMF_USER 2u		/* ldrt/strt family (same as a normal access for user code) */
enum xi_exitkind { XI_EXIT_JUMP = 0, XI_EXIT_CALL, XI_EXIT_RETURN, XI_EXIT_FALLTHROUGH, XI_EXIT_SYSCALL };
enum xi_interwork {
	XI_IW_KEEP = 0,		/* the state stays: target & ~1 (Thumb) / & ~3 (ARM) (ALU writes to pc on ARMv6) */
	XI_IW_BIT0 = 1,		/* bit 0 picks Thumb (bx, blx, ldr/ldm/pop pc on ARMv5T+) */
	XI_IW_FORCE = 2		/* enter the state a.exit.thumb (lone Thumb BLX suffix: ARM, target & ~3) */
};
enum xi_fault { XI_FAULT_UNDEF = 0, XI_FAULT_BKPT = 1 };

/* helpers (XI_HELPER a.imm): the C semantics live in helpers/ (xh.h); a back end may emit any of them inline.
 * Integer helpers: src0, src1, src2 32-bit (W64 for the long accumulate forms' src2 and result), aux in 0;
 * aux out = the Q bit to OR in (Q forms) or the new GE (bits 19:16). VFP helpers: aux in/out = FPSCR. */
typedef enum xi_helper {
	XI_H_PAR = 0,		/* + family*6 + op: family S,Q,SH,U,UQ,UH; op ADD16,ASX,SAX,SUB16,ADD8,SUB8 (GE: S, U) */
	XI_H_QADD = 36, XI_H_QSUB, XI_H_QDADD, XI_H_QDSUB,	/* (rm, rn) */
	XI_H_SSAT, XI_H_USAT, XI_H_SSAT16, XI_H_USAT16,	/* (value, bits) */
	XI_H_SEL,			/* (rn, rm, GE) */
	XI_H_USAD8,			/* (rm, rs) */
	XI_H_SXTAB16, XI_H_UXTAB16,	/* (rn or 0, rm rotated) */
	XI_H_SMLABB, XI_H_SMLATB, XI_H_SMLABT, XI_H_SMLATT,	/* (rm, rs, ra) = SMLA<x><y>; SMUL<x><y>: ra 0 */
	XI_H_SMLAWB, XI_H_SMLAWT,	/* (rm, rs, ra); SMULW<y>: ra 0 */
	XI_H_SMLALBB, XI_H_SMLALTB, XI_H_SMLALBT, XI_H_SMLALTT,	/* (rm, rs, acc64) -> W64 */
	XI_H_SMLAD, XI_H_SMLADX, XI_H_SMLSD, XI_H_SMLSDX,	/* (rm, rs, ra); SMUAD etc.: ra 0 */
	XI_H_SMLALD, XI_H_SMLALDX, XI_H_SMLSLD, XI_H_SMLSLDX,	/* (rm, rs, acc64) -> W64 */
	XI_H_SMMLA, XI_H_SMMLAR, XI_H_SMMLS, XI_H_SMMLSR,	/* (rm, rs, ra); SMMUL(R): SMMLA(R) with ra 0 */
	XI_H_VFP = 96,		/* + xi_vfpop*2 + (1 for double) */
	XI_HELPER_COUNT = 96 + 2 * 24
} xi_helper;

/* VFP helper ops: a = the accumulator/destination value (VMLA family) or unused, b = n, c = m */
enum xi_vfpop {
	XI_V_ADD = 0, XI_V_SUB, XI_V_MUL, XI_V_NMUL, XI_V_DIV,
	XI_V_MLA, XI_V_MLS, XI_V_NMLA, XI_V_NMLS,
	XI_V_SQRT,			/* c */
	XI_V_CMP, XI_V_CMPE,	/* b vs c: result in FPSCR.NZCV (aux) */
	XI_V_CVT_OTHER,		/* c converted to the other precision (dbl bit = the source precision) */
	XI_V_UITO, XI_V_SITO,	/* c = an integer -> float/double */
	XI_V_TOUI, XI_V_TOUIR, XI_V_TOSI, XI_V_TOSIR,	/* c float/double -> integer (Z: toward zero, R: FPSCR mode) */
	XI_V_CPY, XI_V_ABS, XI_V_NEG,	/* c: bit operations (only XI_VFP_VECTOR uses them; the scalar path is inline) */
	XI_V_COUNT
};
#define XI_VEC(op, dbl, vd, vn, vm) ((uint32_t)(op) | ((dbl) ? 0x20u : 0u) | ((uint32_t)(vd) << 6) | \
                                    ((uint32_t)(vn) << 11) | ((uint32_t)(vm) << 16))
#define XI_VEC_OP(x) ((x) & 0x1fu)
#define XI_VEC_DBL(x) (((x) >> 5) & 1u)
#define XI_VEC_VD(x) (((x) >> 6) & 0x1fu)
#define XI_VEC_VN(x) (((x) >> 11) & 0x1fu)
#define XI_VEC_VM(x) (((x) >> 16) & 0x1fu)
#define XI_HV(op, dbl) ((uint32_t)XI_H_VFP + (uint32_t)(op) * 2u + ((dbl) ? 1u : 0u))

typedef struct xi_op {
	uint8_t op;			/* xi_opcode */
	uint8_t width;		/* xi_width of dst */
	uint16_t insn;		/* index of the guest instruction in the block (0-based) */
	xi_temp dst, dst2;
	xi_temp src[4];
	union {
		uint32_t imm;
		struct { uint8_t kind, flags; uint16_t pad; int32_t offset; } mem;	/* kind xi_memkind; offset when src1 none */
		struct { uint32_t target; uint8_t thumb, kind, interwork, pad; } exit;
	} a;
	uint64_t imm64;		/* XI_CONST of W64; of W32: XI_CONST_* provenance bits (P4b) */
} xi_op;
/* P4b (relocatable units): an XI_CONST of W32 whose imm64 has this bit is a guest address derived from the instruction's
 * own address (a pc read, a literal's address, a return address, adr, a BL prefix): it moves with the module. A back
 * end that emits relocatable code (XB_OPT_RELOC) records where such values land in host code; everything else ignores
 * the bit (the evaluator, the plain emitter) */
#define XI_CONST_GADDR 1ull

typedef struct xi_insninfo {
	uint32_t addr;		/* guest address of instruction i */
	uint16_t op;		/* xd_op */
	uint8_t size, thumb;
	uint8_t helper;		/* lowered through at least one XI_HELPER */
	uint8_t pad[3];
} xi_insninfo;

typedef struct xi_block {
	uint32_t entry;		/* guest address and state of the first instruction */
	uint8_t thumb;
	uint8_t pad;
	uint16_t nops, maxops;
	uint16_t ninsns, maxinsns;
	uint16_t ntemps;	/* temps are 1..ntemps */
	uint16_t nlabels;
	xi_op *ops;			/* caller's arena */
	xi_insninfo *insns;
	/* speed round 3 (set by xi_lift_block; xi_init clears them): the guest bytes the block was lifted from are
	 * [entry, main_end) and, when alt_end != 0, the inlined callee's [alt_addr, alt_end) (XI_LIFT_CALLS) */
	uint32_t main_end;
	uint32_t alt_addr, alt_end;
	uint32_t alt_ret;	/* the inlined call's return address | T (where the block goes on after the callee) */
	uint8_t alt_thumb;
	uint8_t pad2[3];
} xi_block;

/* building */
void xi_init(xi_block *b, uint32_t entry, int thumb, xi_op *ops, uint16_t maxops, xi_insninfo *insns, uint16_t maxinsns);
xi_temp xi_new_temp(xi_block *b);	/* XI_NONE when the temp space is exhausted */
xi_status xi_emit(xi_block *b, const xi_op *op);
/* checks: temps defined once and before use (in op order), labels defined once and after their branches, an exit or
 * fault is followed by a label or the end, the block ends with an exit or fault, the recovery contract above */
xi_status xi_verify(const xi_block *b);
const char *xi_opcode_name(uint32_t op);
const char *xi_status_name(uint32_t st);

/* ---- the lifter: xd_insn -> IR ---- */
#define XI_LIFT_SPLIT_BL 1u	/* decode with XD_OPT_SPLIT_BL (lone BL halves as the ARM1176 runs them) */
#define XI_LIFT_TRACE 2u	/* speed round 2, traces (superblocks): a conditional exit (branch, call, return, svc) does not end
				   the block, the not-taken path goes on in it; a forward branch to an address the block reaches
				   later (within 256 bytes) is a branch to a label there (an unconditional one only when the
				   instruction after it is such a target: if/else); targets the block does not reach become exits
				   at its end. Still contiguous guest bytes [entry, end) */
#define XI_TRACE_PENDING 16u	/* forward branch targets a trace keeps at once */
#define XI_LIFT_CALLS 4u	/* speed round 3, traces across calls (with XI_LIFT_TRACE or alone): an unconditional direct
				   call (bl, blx imm, the Thumb BL pair) whose callee the caller's fetch gives is lifted inline:
				   r14 set as the call sets it, then the callee's instructions; the callee's unconditional return
				   (an indirect exit of kind RETURN) becomes a compare of its target with the call's return
				   address | T: equal goes on inline after the call, otherwise the indirect exit as before. One
				   callee per block; the callee's bytes are a second contiguous range (xi_block.alt_*). A callee
				   that does not reach such a return within XI_CALLEE_MAX_INSNS instructions (a branch, a call,
				   an svc, a fault, max_insns, the end of the fetched bytes first) is rolled back: the block ends
				   at the call exactly as without the option */

#define XI_CALLEE_MAX_INSNS 12u	/* XI_LIFT_CALLS: a callee is inlined only when it returns inline within this many
				   instructions; otherwise it is rolled back and the block ends at the call (code size: every
				   inlining caller holds a copy of its callee) */

/* XI_LIFT_CALLS: the guest bytes at addr for a callee in state thumb: 0 = do not inline it; else *code / *avail = readable
 * bytes from addr (the lifter reads at most *avail of them; it must give the same bytes when asked again for the same
 * block: a rebuild lifts it again) */
typedef int (*xi_fetch)(void *user, uint32_t addr, uint32_t thumb, const uint8_t **code, uint32_t *avail);

typedef struct xi_lift_limits {
	uint16_t max_insns;	/* the block ends with a fall-through exit after this many instructions (>= 1) */
	uint32_t options;	/* XI_LIFT_* */
	xi_fetch fetch;		/* XI_LIFT_CALLS: the callee's bytes (0: no call is inlined) */
	void *user;		/* fetch's first argument */
} xi_lift_limits;

/* Decode and lift one guest block from `addr` (ARM, or Thumb when thumb != 0) to its exit: a branch or write to pc,
 * an svc (the block ends after it), an undefined/privileged instruction or bkpt (XI_FAULT), an op the lifter has no
 * lowering for (the block ends before it; XI_UNSUPPORTED when it is the first), the end of `avail` readable bytes or
 * of the arena (the block ends before the instruction), or limits->max_insns. `code` is the guest memory at addr.
 * On XI_OK, *out is a verified block (out's arenas must be initialised by xi_init). */
xi_status xi_lift_block(const uint8_t *code, uint32_t avail, uint32_t addr, int thumb, const xi_lift_limits *limits,
                        xi_block *out);

#endif

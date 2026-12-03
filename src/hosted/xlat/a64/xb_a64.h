/* xb_a64.h: the arm64 back end (module a64, prefix xb_; hosted-arm64 plan 5.3, 5.5, 5.8; P3a step 2). The module's
 * public header: the emitter (one lifted xi_block -> arm64 code + its fault table), the back-end structure of
 * functions (plan 5.8 rule 3), and reading guest state from a host signal context. The calling convention it emits
 * against is xb_a64_abi.h (included). Design, numbers and open doubts: a64/README.md.
 * C11, freestanding, LP64; no global mutable state; every buffer has a size and a failure return.
 * Original work for qembian. */
#ifndef XB_A64_H
#define XB_A64_H
#include <stdint.h>

#include "xi.h"
#include "xb_a64_abi.h"	/* includes guest.h */

typedef enum xb_status {
	XB_OK = 0,
	XB_FULL,		/* the code buffer or the fault table is full (nothing usable was produced) */
	XB_NO_WORK,		/* the caller's work arena is too small for this block (XB_A64_WORK_BYTES) */
	XB_BAD,			/* the block does not verify (xi_verify) or an emitter invariant failed */
	XB_TOO_MANY_TEMPS,	/* more simultaneously live temporaries than registers + XR_SPILL_SLOTS */
	XB_UNSUPPORTED	/* not in this configuration */
} xb_status;

/* recovery actions of a fault-table entry (plan 5.5 recovery contracts) */
enum xb_recovery {
	XB_REC_ABORT = 0	/* deliver a guest data abort at `insn` with the state before it (the plain config's only one) */
};

/* one host instruction that can fault (a guest memory access); entries are in increasing host_off order */
typedef struct xb_fault_entry {
	uint32_t host_off;	/* byte offset of the host load/store from the block's code start */
	uint32_t guest_pc;	/* the guest instruction's address */
	uint16_t insn;		/* its index in the block */
	uint8_t addr_reg;	/* the host x register holding the full guest address (a w value, upper half zero) */
	uint8_t kind;		/* xi_memkind of the access */
	uint8_t thumb;
	uint8_t action;		/* xb_recovery */
	int16_t addr_off;	/* the access's address is the address register + this (XB_OPT_CHECKS: a group member's
				   [base, #off] form); 0 before the code-size work, which wrote zero padding here */
} xb_fault_entry;

/* emitter options (P3b, plan 10: each optimisation behind its own switch; a block records the options it was emitted
 * with, so a cache never mixes them). 0 = the plain configuration of P3a */
#define XB_OPT_CHAIN 1u		/* constant exits through a patchable `b` (a link site), out-of-line stub when unlinked */
#define XB_OPT_IC 2u		/* indirect exits through a one-entry inline cache, then the jump table (xb_a64_lookup) */
#define XB_OPT_SVC_EXIT 4u	/* an svc leaves to the dispatcher through xb_a64_svc_exit (exec never returns into the
				   block: the lifetime rule of the epoch configuration) */
#define XB_OPT_COMPACT 8u	/* shared out-of-line parts (a64/README.md "Code size"): fault, link and inline-cache miss
				   stubs are a call of a shared stub with the details as data; one fault stub per (instruction,
				   kind, address register); one alignment check per instruction and base; one inline-cache stop
				   exit per block; the miss path takes the jump table from xr_thread.jtab (no relocation) */
#define XB_OPT_FLAGS 16u	/* flag liveness: a SET NZCV that nothing reads before the next one is not emitted (nor what
				   only it used); flags stay exact at every restore point (access, call, exit, label) */
#define XB_OPT_LITERAL 32u	/* literal loads (a constant address in xb_out's read-only window) become constants: no
				   access, no check, no fault entry */
#define XB_OPT_CHECKS 64u	/* shared access checks: accesses through one base (same value, immediate offsets) in a
				   straight run of the block share one kernel-boundary check at the first of them; if it fails
				   the block leaves with XB_EXIT_RECHECK before that instruction (the caller runs it with a check
				   per access); accesses at constant addresses below 0xC0000000 need none */
#define XB_OPT_GBASE 128u	/* speed round 2, guest-base addressing (a64/README.md "Speed round 2"): a guest access is
				   [x8, wA, uxtw] with x8 = xr_thread.guest_base (the guest view: user memory mapped again at a
				   4 GB-aligned base, the kernel range not), so the MMU makes the kernel-boundary check: none
				   is emitted (no group checks, no rechecks for it). Alignment checks stay */
#define XB_OPT_RSTACK 256u	/* speed round 2, the shadow return stack: a call pushes {return key, its landing} on the host
				   stack, a return whose key matches the top goes straight to that landing (an exit to the
				   return address: a link site); otherwise the stack is emptied and the exit goes on as before.
				   The stack lives between dispatcher passes only (xb_a64_run starts it empty) */
#define XB_OPT_TRACE 512u	/* speed round 2, traces: the block was lifted with XI_LIFT_TRACE (the emitter is unchanged;
				   the bit keys the cache: such blocks cover other guest ranges) */
#define XB_OPT_RELOC 1024u	/* P4b, relocatable code (a64/README.md "P4b"): every guest address derived from the block's own
				   address (exit targets, return keys, pc reads, literal addresses, a fault's or recheck's
				   instruction address) is emitted in a fixed form whatever its value (movz + movk of a w
				   register, or a data word) and listed in xb_out.relocs; so the code's layout does not depend
				   on where the guest module is, and xb_backend.reloc_apply moves it. Literal folding is off
				   under it (a literal pool word is relocated by the guest's loader: its value is not
				   position independent) */
#define XB_OPT_SVC_FAST 2048u	/* speed round 3, the exec fast path (with XB_OPT_SVC_EXIT): an svc calls xb_a64_svc_fast with
				   `blr` and its constant exit to the next instruction is emitted after the call (a link site):
				   the stub returns there when exec left the thread where it was (xb_a64_abi.h), else it leaves
				   to the dispatcher as xb_a64_svc_exit */
#define XB_OPT_CTRACE 4096u	/* speed round 3, traces across calls: the block was lifted with XI_LIFT_CALLS (an unconditional
				   direct call's callee inline, its return a compare; the emitter is unchanged: the bit keys the
				   cache and the lifter option; the caller's fetch decides which callees) */
#define XB_OPT_CSEL 8192u	/* speed round 3, branchless conditionals: a conditional instruction that only computes a value
				   into one core register (a skip CONDTEST + BRANCH_IFNOT .. SET rN; LABEL of pure ops, the
				   condition fused from the guest flags) computes it into a temp and ends with `csel wN, wT,
				   wN, cond` instead of branching over */
#define XB_OPT_ALL (XB_OPT_CHAIN | XB_OPT_IC | XB_OPT_SVC_EXIT | XB_OPT_COMPACT | XB_OPT_FLAGS | XB_OPT_LITERAL | \
		    XB_OPT_CHECKS | XB_OPT_GBASE | XB_OPT_RSTACK | XB_OPT_TRACE | XB_OPT_RELOC | XB_OPT_SVC_FAST | XB_OPT_CTRACE | \
		    XB_OPT_CSEL)
/* the lifter options a block of emitter options o is lifted with (the runtime, the tests and a rebuild agree on it) */
#define XB_LIFT_OPTIONS(o) ((((o) & XB_OPT_TRACE) ? XI_LIFT_TRACE : 0u) | (((o) & XB_OPT_CTRACE) ? XI_LIFT_CALLS : 0u))

/* a site the runtime patches (P3b): a constant exit's link branch or an indirect exit's inline-cache slot */
enum { XB_SITE_EXIT = 0, XB_SITE_IC = 1,
       XB_SITE_EXIT_BL = 2,	/* XB_OPT_COMPACT: an inline exit: `bl` to its region's trampoline while unlinked, the
				   target word after it; host_off = the site, stub_off = the word */
       XB_SITE_EXIT_BACK = 3	/* XB_OPT_COMPACT: a backward exit (stop check first): the site is a `b` to its stub,
				   the stub (stub_off) is `bl` to the region's trampoline and the target word */
};
typedef struct xb_exit_site {
	uint32_t host_off;	/* EXIT: the `b` to patch; IC: the 8-byte slot (key | rel << 32) */
	uint32_t stub_off;	/* EXIT: the unlinked target (its out-of-line stub); IC: the miss path (an empty slot's target) */
	uint32_t key;		/* EXIT: guest target | Thumb; IC: 0 */
	uint16_t insn;		/* the guest instruction owning the exit */
	uint8_t kind;		/* XB_SITE_* */
	uint8_t backward;	/* EXIT: target <= the instruction's address: a stop check runs before the link */
} xb_exit_site;

/* P4b (XB_OPT_RELOC): a guest address in emitted code that moves with its module */
enum { XB_RELOC_MOVW = 0,	/* `movz wR, #lo16; movk wR, #hi16, lsl #16` at host_off */
       XB_RELOC_WORD = 1	/* a 32-bit data word at host_off (a stub's target or instruction address) */
};
enum { XB_RELOC_CODE = 0,	/* the value is in (or relative to) the module's code: moved by code base delta */
       XB_RELOC_DATA = 1	/* the module's .data/.bss: moved by the data base delta [inferred: no emitter path makes one
				   yet; literal folding, the only source, is off under XB_OPT_RELOC] */
};
typedef struct xb_reloc {
	uint32_t host_off;	/* byte offset in the block's code (4-aligned) */
	uint8_t form;		/* XB_RELOC_MOVW / WORD */
	uint8_t kind;		/* XB_RELOC_CODE / DATA */
	uint16_t pad;
} xb_reloc;

typedef struct xb_out {
	uint8_t *code;		/* where the block's code goes (4-aligned); the caller makes it executable and flushes */
	uint32_t code_size;	/* bytes available */
	uint32_t code_used;	/* out: bytes written */
	uint32_t body_insns;	/* out: host instructions of the straight-line path (without the out-of-line fault stubs) */
	xb_fault_entry *faults;
	uint32_t max_faults;
	uint32_t nfaults;	/* out */
	/* P3b (zero = the plain configuration) */
	uint32_t opts;		/* XB_OPT_* */
	xb_exit_site *sites;	/* out: the block's link sites and inline caches (needed when opts has CHAIN or IC) */
	uint32_t max_sites;
	uint32_t nsites;	/* out */
	const uint8_t *jtab;	/* XB_OPT_IC: the jump table of the code region the block goes in (0: none, a miss goes
				   straight to the dispatcher) */
	struct xb_size_stats *stats;	/* optional (tests, tools): host instructions by category, added on XB_OK */
	/* XB_OPT_LITERAL: guest bytes [lit_lo, lit_hi) at `lit` that cannot change while the block lives (read-only code:
	 * the caller drops the block when they do, as for its instructions). A load from a constant address inside it is
	 * folded to its value; lit_end (out) = the end of the highest byte folded (0: none): the caller makes the block
	 * cover it (guest end, page watch, unit bytes, invalidation) */
	const uint8_t *lit;
	uint32_t lit_lo, lit_hi;
	uint32_t lit_end;
	/* XB_OPT_COMPACT with XB_OPT_CHAIN: the region's link trampoline (emit_region_stubs; 0 = none: forward exits keep
	 * their out-of-line stubs) */
	const uint8_t *rstub;
	/* speed round 2 (lazy metadata): the address the code will run at, for every pc-relative decision and form (region
	 * trampoline reach, the jump table's adrp); 0 = `code`. The runtime emits a block again into a scratch buffer with
	 * code_va = the block's own address to rebuild its fault table: the same bytes, options and addresses give the same
	 * code, so the same table */
	const uint8_t *code_va;
	/* P4b, XB_OPT_RELOC: where the code holds module-relative guest addresses (0: not recorded; the code is the same) */
	xb_reloc *relocs;
	uint32_t max_relocs;
	uint32_t nrelocs;	/* out */
	uint32_t ncsel;		/* out: XB_OPT_CSEL, conditional instructions emitted as csel (no branch) */
} xb_out;

/* where emitted host instructions go (a64/README.md "Code size"): the categories of xb_size_stats */
enum xb_size_cat {
	XB_SZ_OP = 0,		/* the operation itself (ALU, moves, multiplies, GET/SET of non-pinned state) */
	XB_SZ_ADDR,		/* a memory op's address computation */
	XB_SZ_CHECK,		/* the kernel-boundary access check (plan 3.4) */
	XB_SZ_ALIGN,		/* the alignment check (XI_MEMF_ALIGN) */
	XB_SZ_ACCESS,		/* the host loads/stores of guest memory, exclusive-monitor bookkeeping */
	XB_SZ_FLAGS,		/* guest NZCV save/restore/materialisation (mrs/msr, nzcv_save) */
	XB_SZ_SPILL,		/* spill-slot loads/stores, constants built for an operand */
	XB_SZ_CALL,		/* helper / exec / vector call sequences */
	XB_SZ_EXIT,		/* inline exit sequences (target, stop check, link branch, inline cache) */
	XB_SZ_OOL_FAULT,	/* out of line: the access checks' fault stubs */
	XB_SZ_OOL_EXIT,		/* out of line: constant exits' link stubs */
	XB_SZ_OOL_IC,		/* out of line: inline caches (slot, stop exit, miss path) */
	XB_SZ_PAD,		/* alignment padding */
	XB_SZ_COUNT
};
typedef struct xb_size_stats {
	uint64_t insns[XB_SZ_COUNT];
	uint64_t blocks, faults, sites;
} xb_size_stats;

/* the emitter's work arena (caller-owned, reused per block); XB_A64_WORK_BYTES(maxtemps, maxops) is enough */
typedef struct xb_work {
	void *mem;
	uint32_t size;
} xb_work;
#define XB_A64_WORK_BYTES(maxtemps, maxops) (32u * ((uint32_t)(maxtemps) + 1u) + 128u * (uint32_t)(maxops) + 64u)

/* a host register context at a signal inside translated code (filled by the caller from LP64 Linux's ucontext:
 * regs, sp, pc, pstate, and the fpsimd record's v0-v31) */
typedef struct xb_hostctx {
	uint64_t x[31];
	uint64_t sp, pc, pstate;
	uint64_t vlo[32], vhi[32];
} xb_hostctx;

/* where the guest state lives while translated code runs (the table of xb_a64_abi.h) */
typedef struct xb_pinned {
	int8_t guest_r[16];		/* host x register of guest r0-r14; -1 = not held (r15) */
	int8_t guest_d[32];		/* host v register of guest d0-d15 (low 64 bits); -1 = in the context */
	uint8_t ctx_reg, thread_reg;
	uint8_t nzcv_in_flags;	/* 1: guest NZCV = host NZCV */
	uint8_t pad;
} xb_pinned;

/* plan 5.8 rule 3: a back end is one structure of functions */
typedef struct xb_backend {
	const char *name;
	xb_status (*emit_block)(const xi_block *b, xb_out *out, const xb_work *work);
	/* P3b: the shared miss landing of a code region (where an empty jump-table entry points): at most `room` bytes at
	 * `at`; returns the bytes written (0 = no room) */
	uint32_t (*emit_landing)(uint8_t *at, uint32_t room);
	/* P3b: link a site of the block at `code` to `target` (host code of the target block; 0 = unlink: back to the stub /
	 * an empty slot). EXIT: one aligned 4-byte store of a `b`, then the I-cache maintenance; IC: one 8-byte store of
	 * key | (target - slot) << 32. XB_FULL when the target is out of branch range */
	xb_status (*patch_link)(uint8_t *code, const xb_exit_site *s, const uint8_t *target, uint32_t key,
	                        const uint8_t *rstub);	/* rstub: the block's region trampoline (XB_SITE_EXIT_BL unlink) */
	const xb_fault_entry *(*find_fault)(const xb_fault_entry *tab, uint32_t n, uint32_t host_off);
	xb_status (*read_state)(const xb_hostctx *hc, const xb_fault_entry *fe, xg_context *out);
	void (*fault_resume)(xb_hostctx *hc, const xb_fault_entry *fe, xr_thread *t, uint32_t exc, uint32_t addr);
	const xb_pinned *pinned;
	/* P3a step 3 (what the runtime needs, rt/README.md) */
	uint32_t (*run)(xr_thread *t, const void *code, uint32_t *target);	/* enter translated code (xb_a64_run) */
	void (*flush_icache)(void *code, uint64_t size);	/* make freshly written code visible to instruction fetch */
	/* resume a host context at the dispatcher as a branch exit to fe's instruction (its state is exact there, as for a
	 * fault exit): the dispatcher runs the instruction again, in a fresh translation (plan 5.7 point 3, "retry") */
	void (*retry_resume)(xb_hostctx *hc, const xb_fault_entry *fe, xr_thread *t);
	void *exit_entry;		/* xr_thread.dispatch: where translated code leaves (xb_a64_exit) */
	void *call_entry;		/* xr_thread.call (xb_a64_call) */
	const void *const *helpers;	/* xr_thread.helpers (xb_a64_helpers) */
	uint32_t code_align;	/* bytes; block code starts at a multiple of it */
	uint32_t (*fault_address)(const xb_hostctx *hc, const xb_fault_entry *fe);	/* the access's guest address */
	/* P3b */
	void *svc_entry;		/* xr_thread.svc (xb_a64_svc_exit) */
	void *lookup_entry;		/* xr_thread.lookup (xb_a64_lookup) */
	uint32_t opts;			/* the XB_OPT_* this back end implements */
	uint32_t max_link_span;		/* bytes: a link branch reaches this far (a code region must not be larger) */
	/* P4 (persistent units): make site s of a block's code (code_size bytes, in its unlinked state) right for the jump
	 * table at jtab (0 = the canonical position-independent form a unit stores). The only place emitted code depends on
	 * where it lives: an inline cache's miss path computes its region's jump table pc-relatively. EXIT sites need
	 * nothing. XB_BAD = the code at the site is not what this back end emits there (a damaged unit) */
	xb_status (*relocate)(uint8_t *code, uint32_t code_size, const xb_exit_site *s, const uint8_t *jtab,
	                      const uint8_t *rstub);	/* XB_SITE_EXIT_BL: the unlinked `bl` to the region's trampoline */
	/* XB_OPT_COMPACT: the shared stubs (xr_thread.fault_stub, link_stub, ic_miss) */
	void *fault_stub_entry, *link_stub_entry, *ic_miss_entry;
	void *recheck_stub_entry;	/* XB_OPT_CHECKS: xr_thread.recheck_stub */
	/* what the emitter produces for given options: bumped on every change of emitted code (layout, sequences, data in
	 * code), so a persistent unit of an older emitter is never opened (unit/README.md; mixed into the unit's tag) */
	uint32_t code_version;
	/* XB_OPT_COMPACT: a region's shared stubs (the inline exits' link trampoline) at `at`, at most `room` bytes; returns
	 * the bytes written (0 = no room) */
	uint32_t (*emit_region_stubs)(uint8_t *at, uint32_t room);
	void *link_inline_entry;	/* xr_thread.link_inline */
	/* speed round 2 (lazy metadata): where site s of the block at `code` points now: the target block's code, or 0 when
	 * it is unlinked (its stub, the trampoline `bl`, an empty inline cache). The runtime finds the links into a dropped
	 * block by reading the sites themselves instead of keeping a list of them */
	const uint8_t *(*site_target)(const uint8_t *code, const xb_exit_site *s);
	void *rs_ovf_entry;		/* XB_OPT_RSTACK: xr_thread.rs_ovf (xb_a64_rs_ovf) */
	/* P4b (XB_OPT_RELOC): add delta to the guest address relocation r of the block at `code` (code_size bytes) holds.
	 * XB_BAD = the code at r is not that form (a damaged unit); nothing written then */
	xb_status (*reloc_apply)(uint8_t *code, uint32_t code_size, const xb_reloc *r, uint32_t delta);
	void *svc_fast_entry;		/* XB_OPT_SVC_FAST: xr_thread.svc_fast (xb_a64_svc_fast) */
} xb_backend;

/* the a64 emitter's code version (xb_backend.code_version): 1 = P3a/P3b/P4 as first committed; 2 = the code-size
 * work (xb_size_stats, XB_OPT_COMPACT, FLAGS, LITERAL, CHECKS); 3 = XB_OPT_CHECKS group members addressed [base, #off]
 * (xb_fault_entry.addr_off) */
#define XB_A64_CODE_VERSION 14u	/* 4: inline exits (XB_SITE_EXIT_BL); 5: XB_OPT_CHECKS failures are rechecks;
					   6: link exits without the target word (XB_EXIT_LINK), inline-cache stop merged;
					   7: speed round 2, XB_OPT_GBASE (guest-base addressing, x8 reserved under it);
					   8: XB_OPT_RSTACK (shadow return stack), XB_OPT_TRACE;
					   9: P4b, XB_OPT_RELOC (relocatable guest addresses);
					   10: speed round 3, XB_OPT_SVC_FAST (the exec fast path);
					   11: XB_OPT_CTRACE (traces across calls); 12: XB_OPT_CSEL;
					   13: swp and strex as host atomics (README "Atomic guest accesses");
					   14: unaligned accesses check their last byte against 0xC0000000 (without XB_OPT_GBASE) */

extern const xb_backend xb_a64_backend;

/* lower block b (verified by xi_verify) to arm64 code at out->code; the code is entered by xb_a64_run (or a dispatcher)
 * with the guest state in the pinned registers and leaves through xr_thread->dispatch (w0 = XB_EXIT_*, w1 = target |
 * Thumb); a fault exit (XB_EXIT_FAULT) leaves the guest state exactly as before the faulting instruction and stores
 * XG_EXC_* | insn << 8 and the address at XR_OFF_FAULT / XR_OFF_FAULT_ADDR */
xb_status xb_a64_emit_block(const xi_block *b, xb_out *out, const xb_work *work);
/* the fault-table entry of a faulting host instruction (byte offset from the block's code), or 0 */
const xb_fault_entry *xb_a64_find_fault(const xb_fault_entry *tab, uint32_t n, uint32_t host_off);
/* the guest state at a fault-table entry's host instruction, from the host registers (r15 = the instruction) */
xb_status xb_a64_read_state(const xb_hostctx *hc, const xb_fault_entry *fe, xg_context *out);
/* the guest address an entry's access used (from its address register) */
uint32_t xb_a64_fault_address(const xb_hostctx *hc, const xb_fault_entry *fe);
/* make the host context resume at the dispatcher as a fault exit of fe's instruction (exc XG_EXC_*, addr) */
void xb_a64_fault_resume(xb_hostctx *hc, const xb_fault_entry *fe, xr_thread *t, uint32_t exc, uint32_t addr);

/* see xb_backend.emit_landing / patch_link (P3b) */
uint32_t xb_a64_emit_landing(uint8_t *at, uint32_t room);
xb_status xb_a64_patch_link(uint8_t *code, const xb_exit_site *s, const uint8_t *target, uint32_t key,
                            const uint8_t *rstub);
uint32_t xb_a64_emit_region_stubs(uint8_t *at, uint32_t room);

/* see xb_backend.relocate (P4) */
xb_status xb_a64_relocate(uint8_t *code, uint32_t code_size, const xb_exit_site *s, const uint8_t *jtab,
                          const uint8_t *rstub);

/* see xb_backend.reloc_apply (P4b) */
xb_status xb_a64_reloc_apply(uint8_t *code, uint32_t code_size, const xb_reloc *r, uint32_t delta);
/* the value relocation r holds now (tests, tools); 0 with *ok = 0 when the code is not that form */
uint32_t xb_a64_reloc_value(const uint8_t *code, uint32_t code_size, const xb_reloc *r, int *ok);

/* see xb_backend.site_target (speed round 2) */
const uint8_t *xb_a64_site_target(const uint8_t *code, const xb_exit_site *s);

/* see xb_backend.retry_resume */
void xb_a64_retry_resume(xb_hostctx *hc, const xb_fault_entry *fe, xr_thread *t);
/* clean the data cache and invalidate the instruction cache over [code, code + size) to the point of unification, then
 * dsb ish; isb (xb_a64_stubs.S) */
void xb_a64_flush_icache(void *code, uint64_t size);

/* Linux arm64 signal frames (xb_a64_ucontext.c; freestanding: the layout of the kernel's struct ucontext / sigcontext /
 * fpsimd_context, no libc). `uc` is the third argument of an SA_SIGINFO handler. from: x0-x30, sp, pc, pstate and, when
 * the frame has an fpsimd record (magic 0x46508001), v0-v31 (else zero); 0 = ok, -1 = no fpsimd record. to: writes
 * the same fields back (v registers only where the frame has the record). */
int32_t xb_a64_hostctx_from_ucontext(const void *uc, xb_hostctx *out);
void xb_a64_hostctx_to_ucontext(const xb_hostctx *hc, void *uc);
/* the frame's fault address (sigcontext.fault_address) and its esr record (magic 0x45535201; 0 when absent) */
uint64_t xb_a64_ucontext_fault_address(const void *uc);
uint64_t xb_a64_ucontext_esr(const void *uc);
#define XB_A64_UC_MCONTEXT 176u	/* offsetof(ucontext_t, uc_mcontext) on Linux arm64 */
#define XB_A64_FPSIMD_MAGIC 0x46508001u
#define XB_A64_ESR_MAGIC 0x45535201u

/* the helper table emitted code calls through xr_thread->helpers: index = xi_helper id (XI_HELPER_COUNT entries), then
 * XB_A64_H_VECTOR (XI_VFP_VECTOR). Entries: uint64_t fn(uint64_t a, uint64_t b, uint64_t c, uint32_t *aux); the vector
 * entry: void fn(xg_context *ctx, uint32_t vec) */
#define XB_A64_H_VECTOR ((uint32_t)XI_HELPER_COUNT)
#define XB_A64_NHELPERS ((uint32_t)XI_HELPER_COUNT + 1u)
extern const void *const xb_a64_helpers[XB_A64_NHELPERS];

#endif

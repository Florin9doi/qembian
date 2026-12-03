/* xb_a64_abi.h: the JIT calling convention of the arm64 back end (hosted-arm64 plan 5.3, P3a step 1). The single source
 * for the stubs (xb_a64_stubs.S), the emitter, the fault handler and the tests; docs/hosted-eka2/arm64/jit-abi.md explains
 * each choice. Assembly includes this file too: only #defines, no C, above the C section.
 *
 * Register map while translated code runs (AAPCS64 calls it "the host"; the guest is the phone's ARM32 user mode):
 *   x19-x26  guest r4-r11       callee-saved in AAPCS64 and in the guest's AAPCS: survive every helper and kernel call
 *   x27      xg_context *       the thread's guest state (guest/guest.h): spills, Q, GE, FPSCR, TPIDRURW, reservation
 *   x28      xr_thread *        the translator's per-thread block: stop request, dispatcher, helper table
 *   x9-x15   guest r0-r3, r12, r13 (sp), r14 (lr)   caller-saved: a call stub stores them to the context and reloads
 *   x0-x8, x16, x17             temporaries; x0-x7 carry call arguments
 *   x8       XB_OPT_GBASE: the guest view's base (xr_thread.guest_base), reloaded after calls
 *   x18      never touched      the kernel's resume stubs branch through it (nkern/linux/a64/ncthrd_cpu.cpp)
 *   x29, x30 host frame pointer and link register (unwinding through translated code works)
 *   sp       the host thread's own (supervisor) stack below 4 GB, 16-aligned; translated code does not push
 *   NZCV     guest N Z C V                          (Q and GE live in the context)
 *   v8-v15   guest d8-d15 in the low 64 bits        AAPCS64 keeps exactly these low halves across calls
 *   v16-v23  guest d0-d7 in the low 64 bits         caller-saved: the call stub stores them
 *   v0-v7, v24-v31  scratch (v0-v7 carry FP call arguments)
 *   FPCR     the guest FPSCR's rounding mode, FZ and DN (set at enter and after vmsr); FPSR cumulative flags: scratch,
 *            the guest's cumulative flags are kept in the context by the helpers (P3a: VFP through softfloat helpers)
 * Guest s(2n) and s(2n+1) are the low and high 32-bit lanes of d(n)'s register: written with `ins v.s[k]`, never as a
 * host s register (that would zero the other lane: plan 5.3).
 * Guest addresses are 32-bit values in w registers; a 32-bit operation zeroes the upper half, so [Xn] is the guest
 * address itself (guest address = host address below 4 GB).
 * Original work for qembian.
 */
#ifndef XB_A64_ABI_H
#define XB_A64_ABI_H

/* ---- registers (numbers) ---- */
#define XB_REG_CTX      27
#define XB_REG_THREAD   28
#define XB_REG_SCRATCH0 16      /* x16, x17: free scratch (also the PLT veneer registers) */
#define XB_REG_SCRATCH1 17
/* XB_OPT_GBASE (guest-base addressing): x8 holds xr_thread.guest_base while translated code runs; a guest access is
 * [x8, wA, uxtw]. x8 is caller-saved: xb_a64_call reloads it after every call, xb_a64_run loads it at entry. Without
 * XB_OPT_GBASE x8 is a scratch register as before (it then holds the same word, unused). x29 stays the host frame
 * pointer (jit-abi.md "Speed round 2": host unwinding through translated code keeps working) */
#define XB_REG_GBASE    8

/* the host register of guest register r (0-14); r15 is never held (pc reads are constants) */
#define XB_GUEST_REG(r) ((r) <= 3 ? 9 + (r) : (r) <= 11 ? 19 + (r) - 4 : (r) == 12 ? 13 : (r) == 13 ? 14 : 15)
#define XB_GUEST_CALLER_SAVED(r) ((r) <= 3 || (r) >= 12)
/* the host vector register of guest d(n), n 0-15 */
#define XB_GUEST_DREG(n) ((n) < 8 ? 16 + (n) : (n))

/* ---- xg_context offsets (guest/guest.h; asserted below) ---- */
#define XG_OFF_R       0       /* uint32 r[16] */
#define XG_OFF_CPSR    64
#define XG_OFF_FPSCR   68
#define XG_OFF_D       72      /* uint64 d[32] */
#define XG_OFF_TPIDRURW 328
#define XG_OFF_TPIDRURO 332
#define XG_OFF_EXCL_VALID 336
#define XG_OFF_FLAGS   348
#define XG_OFF_EXCL_VALUE 352
#define XG_CTX_SIZE    360
#define XG_CTX_DIRTY_BIT 1     /* XG_CTX_DIRTY = 1 << this (guest.h; the svc fast stub tests it) */

/* ---- xr_thread: the translator's per-thread block (x28) ---- */
#define XR_OFF_STOP       0    /* uint32: nonzero = stop at the next check (backward branches, exits: plan 5.5) */
#define XR_OFF_FLAGS      4
#define XR_OFF_CTX        8    /* uint64: the xg_context (also in x27) */
#define XR_OFF_DISPATCH  16    /* uint64: the dispatcher's entry (xb_a64_dispatch_entry) */
#define XR_OFF_HELPERS   24    /* uint64: the helper table (xi_helper ids -> functions) */
#define XR_OFF_EXEC      32    /* uint64: the kernel's exec entry (xg_k_exec, ILP32 code below 4 GB) */
#define XR_OFF_HOST_SP   40    /* uint64: the host sp at enter (the dispatcher returns to it) */
#define XR_OFF_HOST_FP   48
#define XR_OFF_HOST_LR   56
#define XR_OFF_SCRATCH   64    /* uint64[8]: the stubs' own words (scratch[0]: where xb_a64_exit stores the target) */
/* P3a step 2 (the emitter, a64/README.md): fields emitted code reaches through x28 */
#define XR_OFF_CALL     128    /* uint64: xb_a64_call (emitted code calls out with `ldr x17, [x28, #XR_OFF_CALL]; blr x17`) */
#define XR_OFF_FAULT    136    /* uint32: a fault exit's XG_EXC_* | guest instruction index << 8 (XB_EXIT_FAULT) */
#define XR_OFF_FAULT_ADDR 140  /* uint32: the fault's data address (undefined/bkpt: the instruction address) */
#define XR_OFF_AUX      144    /* uint32: a helper's aux value in and out (Q, GE, FPSCR: xh.h) */
#define XR_OFF_NZCV_SAVE 148   /* uint32: the committed guest NZCV while the host flags hold a computed value */
#define XR_OFF_SPILL    152    /* uint64[XR_SPILL_SLOTS]: emitted code's temporaries that do not fit in registers */
#define XR_SPILL_SLOTS   64
/* P3a step 3 (the runtime, rt/README.md): the runtime's own words after the spill slots; emitted code never reads them */
#define XR_OFF_RT       (152 + 8 * XR_SPILL_SLOTS)
/* P3b (the optimised configuration, rt/README.md, a64/README.md): words the stubs and emitted code reach. Only used when
 * the runtime enables the matching option (XR_OPT_* of rt/xr.h); the plain configuration never touches them */
#define XR_OFF_EPOCH     (XR_OFF_RT + 48)  /* uint64: the thread's epoch (lifetime, plan 5.5); the svc-exit stub stores
                                              XR_EPOCH_OFFLINE (store-release) before it calls the kernel's exec */
#define XR_OFF_LINK_SITE (XR_OFF_RT + 56)  /* uint64: an unlinked exit's patch site / an inline cache's slot that sent the
                                              thread to the dispatcher (the dispatcher links or fills it); 0 = none */
#define XR_OFF_LOOKUP    (XR_OFF_RT + 64)  /* uint64: where an inline-cache miss goes (xb_a64_lookup: the jump table) */
#define XR_OFF_SVC       (XR_OFF_RT + 72)  /* uint64: the svc-exit stub (xb_a64_svc_exit) */
/* XB_OPT_COMPACT (a64/README.md "Code size"): the shared out-of-line stubs emitted code calls with `ldr x16|x17, [x28, #off];
 * blr`, the return address pointing at the stub's data words; and the jump table of the code region the thread runs in */
#define XR_OFF_FAULT_STUB (XR_OFF_RT + 88)  /* uint64: xb_a64_fault_stub (an access check failed) */
#define XR_OFF_LINK_STUB  (XR_OFF_RT + 96)  /* uint64: xb_a64_link_stub (an unlinked constant exit) */
#define XR_OFF_IC_MISS    (XR_OFF_RT + 104) /* uint64: xb_a64_ic_miss (an inline cache missed) */
#define XR_OFF_JTAB       (XR_OFF_RT + 112) /* uint64: the jump table of the region of the block the dispatcher entered
                                               last (a thread changes region only through the dispatcher) */
#define XR_OFF_RECHECK_STUB (XR_OFF_RT + 120) /* uint64: xb_a64_recheck_stub (XB_OPT_CHECKS: a shared check failed) */
#define XR_OFF_LINK_INLINE (XR_OFF_RT + 128) /* uint64: xb_a64_link_inline (XB_OPT_COMPACT: an unlinked inline exit) */
/* speed round 2 (a64/README.md "Speed round 2"): guest-base addressing. The base of the guest view (user memory mapped a
 * second time at a 4 GB-aligned address, the kernel range not: the MMU refuses kernel addresses), 0 = no view. The stubs
 * load it into XB_REG_GBASE at every entry into translated code (xb_a64_run) and after every call (xb_a64_call) */
#define XR_OFF_GUEST_BASE (XR_OFF_RT + 136)
/* speed round 2, the shadow return stack (XB_OPT_RSTACK, a64/README.md "Speed round 2" 3): 16-byte entries {return key
 * (guest pc | Thumb, zero-extended), host address of the call's landing} pushed on the host stack below xb_a64_run's
 * frame, in [rs_base - 1008, rs_base] (rs_base = 2 KB-aligned + 1008: an overflowing push leaves sp with bit 10 set); a
 * sentinel entry (key ~0) at rs_base. Every exit restores the host sp (the stack is empty at every dispatcher pass) */
#define XR_OFF_RS_BASE    (XR_OFF_RT + 144)  /* uint64: the empty shadow stack's sp (xb_a64_run sets it) */
#define XR_OFF_RS_OVF     (XR_OFF_RT + 152)  /* uint64: xb_a64_rs_ovf (a push overflowed: sp := rs_base, push again) */
#define XR_RS_BYTES       1008
/* speed round 3, the exec fast path (XB_OPT_SVC_FAST, a64/README.md "Speed round 3"): an svc calls xb_a64_svc_fast, which
 * returns into the block (to its constant exit after the svc) when exec left the context's r15 / T as expected, the
 * context is not XG_CTX_DIRTY, no stop is requested and no code region was retired while the thread was offline (the
 * machine epoch, read through mepoch, still equals the thread's own epoch); otherwise it leaves to the dispatcher as
 * xb_a64_svc_exit does */
#define XR_OFF_SVC_FAST   (XR_OFF_RT + 160)  /* uint64: xb_a64_svc_fast */
#define XR_OFF_MEPOCH     (XR_OFF_RT + 168)  /* uint64: the address of the machine's epoch counter (rt fills it) */
#define XR_OFF_SVC_FASTS  (XR_OFF_RT + 176)  /* uint64: svc calls that went on in translated code (the stub counts; the
                                                dispatcher folds it into xr_stats.svc_fasts) */
#define XR_THREAD_SIZE  (XR_OFF_RT + 184)
#define XR_EPOCH_OFFLINE 0xffffffffffffffff	/* a thread that holds no translated code (outside xr_run, in an exec call) */

/* the jump table (P3b inline caches' second level): 1 << XR_JTAB_BITS 64-bit entries at the start of each code region
 * (an inline-cache miss passes its own region's table in x2: a thread leaves its region only through the dispatcher),
 * entry = key (guest pc | Thumb) in bits 31:0, offset of the block's code from the table in bits 63:32; an empty entry
 * holds key XR_JTAB_EMPTY_KEY and the offset of the region's miss landing (so a "hit" on it still lands safely).
 * Index = (key * 0x9e3779b1) >> (32 - XR_JTAB_BITS) */
#define XR_JTAB_BITS     12
#define XR_JTAB_BYTES    (8 << XR_JTAB_BITS)
#define XR_JTAB_EMPTY_KEY 0xffffffff

/* why translated code left to the dispatcher (x0 at xb_a64_exit) */
#define XB_EXIT_BRANCH   0     /* w1 = guest target, its bit 0 = Thumb (exits carry the ARM/Thumb state that way) */
#define XB_EXIT_STOP     1     /* a stop request was seen: guest state is exact at w1 */
#define XB_EXIT_FAULT    2
#define XB_EXIT_LINK     4     /* XB_OPT_COMPACT: an unlinked inline exit; xr_thread.link_site = its site or stub, the
                                  target is that site's key (the dispatcher reads it from the block's site table) */
#define XB_EXIT_RECHECK  3     /* XB_OPT_CHECKS: a check shared by several accesses failed at the first of them; the guest
                                  state is exact before the instruction at w1 (| Thumb): run that one instruction with a
                                  check per access (a one-shot block without XB_OPT_CHECKS), then go on */

#ifndef __ASSEMBLER__
#include <stdint.h>
#include "../../guest/guest.h"

/* the translator's per-thread block; lives in translator memory (the LP64 side, may be above 4 GB) */
typedef struct xr_thread {
	volatile uint32_t stop;
	uint32_t flags;
	xg_context *ctx;
	void *dispatch;
	const void *const *helpers;
	void *exec;
	uint64_t host_sp, host_fp, host_lr;
	uint64_t scratch[8];
	void *call;			/* xb_a64_call */
	uint32_t fault, fault_addr;	/* the last XB_EXIT_FAULT: XG_EXC_* | insn << 8, the address */
	uint32_t aux, nzcv_save;
	uint64_t spill[XR_SPILL_SLOTS];
	/* the runtime's (rt/xr.h; P3a step 3): only rt/ reads or writes these, under the machine's lock unless said */
	void *machine;			/* the xr_machine the thread is registered with (0 = not registered) */
	void *cur_block;		/* the block the dispatcher last entered (the thread may be inside it, also blocked in an
					   exec call or preempted by a signal): its code is never reused while set (plan 5.5) */
	void *next, *prev;		/* the machine's thread list */
	uint32_t rt_flags;		/* XR_TF_* (rt/xr.h) */
	uint32_t retry_key;		/* a write-fault retry: guest pc | Thumb of the instruction to run once in a one-shot block */
	uint32_t retries;		/* consecutive write-fault retries at retry_key (a livelock guard) */
	uint32_t rt_pad;
	/* P3b (XR_OFF_EPOCH ..): see the offsets above */
	volatile uint64_t epoch;	/* rt: XR_EPOCH_OFFLINE or the machine epoch the thread last announced */
	volatile uint64_t link_site;	/* emitted exit stubs / inline-cache misses write it, the dispatcher reads and clears */
	void *lookup;			/* xb_a64_lookup */
	void *svc;			/* xb_a64_svc_exit */
	uint64_t seen_retires;		/* rt: the machine's region-retire count when the thread last left the dispatcher */
	/* XB_OPT_COMPACT (XR_OFF_FAULT_STUB ..) */
	void *fault_stub;		/* xb_a64_fault_stub */
	void *link_stub;		/* xb_a64_link_stub */
	void *ic_miss;			/* xb_a64_ic_miss */
	const void *jtab;		/* rt: the jump table of the region the thread's code runs in (XR_OPT_IC) */
	void *recheck_stub;		/* xb_a64_recheck_stub (XB_OPT_CHECKS) */
	void *link_inline;		/* xb_a64_link_inline (XB_OPT_COMPACT with a region trampoline) */
	uint64_t guest_base;		/* XB_OPT_GBASE: the guest view (XR_OFF_GUEST_BASE); the stubs keep it in x8 */
	uint64_t rs_base;		/* XB_OPT_RSTACK: the empty shadow return stack's sp (XR_OFF_RS_BASE) */
	void *rs_ovf;			/* XB_OPT_RSTACK: xb_a64_rs_ovf */
	void *svc_fast;			/* XB_OPT_SVC_FAST: xb_a64_svc_fast (XR_OFF_SVC_FAST) */
	const volatile uint64_t *mepoch;	/* XB_OPT_SVC_FAST: the machine's epoch (rt) */
	uint64_t svc_fasts;		/* XB_OPT_SVC_FAST: fast svc returns not yet folded into the machine's counter */
} xr_thread;

_Static_assert(__builtin_offsetof(xg_context, r) == XG_OFF_R && __builtin_offsetof(xg_context, cpsr) == XG_OFF_CPSR &&
               __builtin_offsetof(xg_context, fpscr) == XG_OFF_FPSCR && __builtin_offsetof(xg_context, d) == XG_OFF_D &&
               __builtin_offsetof(xg_context, tpidrurw) == XG_OFF_TPIDRURW &&
               __builtin_offsetof(xg_context, excl_valid) == XG_OFF_EXCL_VALID &&
               __builtin_offsetof(xg_context, flags) == XG_OFF_FLAGS &&
               __builtin_offsetof(xg_context, excl_value) == XG_OFF_EXCL_VALUE && sizeof(xg_context) == XG_CTX_SIZE,
               "xg_context offsets (xb_a64_abi.h)");
_Static_assert(XG_CTX_DIRTY == 1u << XG_CTX_DIRTY_BIT, "XG_CTX_DIRTY (xb_a64_abi.h)");
#if __SIZEOF_POINTER__ == 8
_Static_assert(__builtin_offsetof(xr_thread, ctx) == XR_OFF_CTX && __builtin_offsetof(xr_thread, dispatch) == XR_OFF_DISPATCH &&
               __builtin_offsetof(xr_thread, exec) == XR_OFF_EXEC && __builtin_offsetof(xr_thread, host_sp) == XR_OFF_HOST_SP &&
               __builtin_offsetof(xr_thread, scratch) == XR_OFF_SCRATCH && __builtin_offsetof(xr_thread, call) == XR_OFF_CALL &&
               __builtin_offsetof(xr_thread, fault) == XR_OFF_FAULT && __builtin_offsetof(xr_thread, aux) == XR_OFF_AUX &&
               __builtin_offsetof(xr_thread, nzcv_save) == XR_OFF_NZCV_SAVE &&
               __builtin_offsetof(xr_thread, spill) == XR_OFF_SPILL && __builtin_offsetof(xr_thread, machine) == XR_OFF_RT &&
               __builtin_offsetof(xr_thread, epoch) == XR_OFF_EPOCH &&
               __builtin_offsetof(xr_thread, link_site) == XR_OFF_LINK_SITE &&
               __builtin_offsetof(xr_thread, lookup) == XR_OFF_LOOKUP && __builtin_offsetof(xr_thread, svc) == XR_OFF_SVC &&
               __builtin_offsetof(xr_thread, fault_stub) == XR_OFF_FAULT_STUB &&
               __builtin_offsetof(xr_thread, link_stub) == XR_OFF_LINK_STUB &&
               __builtin_offsetof(xr_thread, ic_miss) == XR_OFF_IC_MISS && __builtin_offsetof(xr_thread, jtab) == XR_OFF_JTAB &&
               __builtin_offsetof(xr_thread, recheck_stub) == XR_OFF_RECHECK_STUB &&
               __builtin_offsetof(xr_thread, link_inline) == XR_OFF_LINK_INLINE &&
               __builtin_offsetof(xr_thread, guest_base) == XR_OFF_GUEST_BASE &&
               __builtin_offsetof(xr_thread, rs_base) == XR_OFF_RS_BASE &&
               __builtin_offsetof(xr_thread, rs_ovf) == XR_OFF_RS_OVF &&
               __builtin_offsetof(xr_thread, svc_fast) == XR_OFF_SVC_FAST &&
               __builtin_offsetof(xr_thread, mepoch) == XR_OFF_MEPOCH &&
               __builtin_offsetof(xr_thread, svc_fasts) == XR_OFF_SVC_FASTS &&
               sizeof(xr_thread) == XR_THREAD_SIZE,
               "xr_thread offsets (xb_a64_abi.h)");
#endif

/* the stubs (xb_a64_stubs.S) */
/* enter translated code at host address `code` with the guest state of t->ctx loaded into the pinned registers; returns
 * when translated code leaves to the dispatcher: the exit reason, *target the guest address (bit 0 = Thumb) */
uint32_t xb_a64_run(xr_thread *t, const void *code, uint32_t *target);
/* stub entry points emitted code reaches through xr_thread (not called from C): the exit (w0 reason, w1 target) and
 * the call stub (x16 function, x0-x5 arguments) */
extern char xb_a64_exit[];
extern char xb_a64_call[];
/* P3b stubs: the svc exit (w1 = exec number, w2 = the next guest pc | Thumb: the guest state goes into the context, the
 * thread goes offline, exec runs, then the thread leaves to the dispatcher at ctx->r[15] | cpsr.T) and the jump-table
 * lookup of an inline-cache miss (w1 = target | Thumb, x2 = the jump table of the region the missing block lives in: jumps
 * to the block or leaves to the dispatcher) */
extern char xb_a64_svc_exit[];
extern char xb_a64_lookup[];
/* XB_OPT_COMPACT stubs, reached by `blr` from a block's out-of-line part with x30 = the address of the stub's data:
 *   fault: two words, XG_EXC_* | insn << 8 | address register << 24 | edge << 29, then guest pc | Thumb (a fault exit,
 *          exactly as the inline fault stub: the address register's value goes to fault_addr; edge: an access that may
 *          cross 0xC0000000, max(value, 0xC0000000) goes there)
 *   link:  one word, target | Thumb; the stub's `ldr` is 8 bytes before it (link_site = that address: the dispatcher
 *          finds the exit by its stub offset); stop check, then a branch exit
 *   miss:  the inline cache's 8-byte slot is 16 bytes before x30 (link_site = the slot); x2 = xr_thread.jtab, then
 *          xr_thread.lookup as the inline miss path did */
extern char xb_a64_fault_stub[];
extern char xb_a64_link_stub[];
extern char xb_a64_ic_miss[];
/* XB_OPT_CHECKS: data [x30] = guest pc | Thumb of the instruction to run again with a check per access */
extern char xb_a64_recheck_stub[];
/* XB_OPT_COMPACT, a forward constant exit inline: `bl <region trampoline>` (unlinked; `b target` when linked); a
 * backward one's stub is that `bl`. The trampoline (`ldr x16, [x28, #link_inline]; br x16`) keeps x30: link_site =
 * x30 - 4 (the site or stub), exit XB_EXIT_LINK (the target is the site's key) */
extern char xb_a64_link_inline[];
/* XB_OPT_RSTACK: a call's push overflowed the shadow stack (sp has bit 10 set): sp := rs_base (every older entry
 * dropped), the entry {x15, x17} pushed again, ret (reached with blr; x16 free, the host NZCV untouched) */
extern char xb_a64_rs_ovf[];
/* XB_OPT_SVC_FAST: an svc (w1 = exec number, w2 = the next guest pc | Thumb, reached with blr: x30 = the block's constant
 * exit to that pc). Spills, goes offline, calls exec; returns to x30 with the guest state reloaded (as xb_a64_call) when
 * the context still continues at w2 and nothing asks for the dispatcher (XR_OFF_SVC_FAST above); else leaves to the
 * dispatcher at ctx->r[15] | cpsr.T, offline, exactly as xb_a64_svc_exit */
extern char xb_a64_svc_fast[];
#endif
#endif

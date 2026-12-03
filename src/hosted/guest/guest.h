/* guest.h: the user-mode execution interface of the hosted kernel (hosted-arm64 P2, docs/hosted-eka2/arm64/plan.md 3.3).
 *
 * "User mode" is an engine that runs the phone's ARM32 code for a nanothread from its guest context. The kernel (C++)
 * and the engines (the native AArch32 engine of the 32-bit build; the translator) meet here and nowhere else: plain C,
 * fixed-width types, no kernel or translator types. The kernel includes this header; an engine includes this header
 * only (plan 5.8 rule 9).
 *
 * Calls (kernel -> engine) go through one xg_engine structure of functions; calls engine -> kernel are the xg_k*
 * functions below (implemented by the kernel, guest/guest.cpp). Original work for qembian.
 */
#ifndef XG_GUEST_H
#define XG_GUEST_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the guest CPU state of one nanothread (an ARM1176 in user mode, as Belle's user side sees it) ---- */
enum {
	XG_CPSR_N = 1u << 31, XG_CPSR_Z = 1u << 30, XG_CPSR_C = 1u << 29, XG_CPSR_V = 1u << 28, XG_CPSR_Q = 1u << 27,
	XG_CPSR_GE = 0xfu << 16, XG_CPSR_E = 1u << 9, XG_CPSR_T = 1u << 5,
	XG_CPSR_USER = 0x10u,			/* mode bits as user mode reads them (mrs) */
	XG_CPSR_WRITABLE = 0xf80f0200u	/* what user mode may change (msr): NZCVQ, GE, E */
};

typedef struct xg_context {
	uint32_t r[16];		/* r0-r15; r[15] = the address of the next instruction (no Thumb bit: state is cpsr T) */
	uint32_t cpsr;		/* NZCVQ, GE, E, T; mode bits read as user */
	uint32_t fpscr;
	uint64_t d[32];		/* VFP d0-d31 (VFPv2 uses d0-d15; s(2n), s(2n+1) are the low/high halves of d(n)) */
	uint32_t tpidrurw;	/* CP15 c13 c0 2: user read/write thread ID (Belle's EUSER keeps its thread data here) */
	uint32_t tpidruro;	/* CP15 c13 c0 3: user read-only thread ID (set by the kernel) */
	uint32_t excl_valid;	/* the ldrex reservation (plan 5.3): valid flag, address, size in bytes */
	uint32_t excl_addr;
	uint32_t excl_size;
	uint32_t flags;		/* XG_CTX_* */
	uint64_t excl_value;	/* the value the ldrex read (zero-extended): a strex stores only if memory still holds it,
				   checked and stored as one host atomic (a64/README.md "Atomic guest accesses") */
} xg_context;

enum {
	XG_CTX_LIVE = 1u,	/* the engine holds the state in the CPU right now: fields are stale (native engine) */
	XG_CTX_DIRTY = 2u,	/* the kernel changed the context: the engine must resume from it, not from its own copy */
	XG_CTX_SAVED = 4u	/* the user registers at the thread's last kernel entry (exec) are in the context */
};

/* exception kinds (as the ARM kernel's TArmExcInfo iExcCode: 0 prefetch abort, 1 data abort, 2 undefined) */
enum { XG_EXC_PREFETCH = 0, XG_EXC_DATA = 1, XG_EXC_UNDEF = 2, XG_EXC_BKPT = 3, XG_EXC_ALIGN = 4 };

/* page rights for the guest (plan 3.4: execute = read on these phones, no XN for user data) */
enum { XG_PAGE_READ = 1u, XG_PAGE_WRITE = 2u, XG_PAGE_EXEC = 4u, XG_PAGE_CODE = 8u /* a code segment or the ROM */,
       XG_PAGE_ROM = 16u /* the XIP ROM: its bytes never change (the translator may rebuild its metadata from them) */ };

/* ---- engine interface (kernel -> engine) ---- */
typedef struct xg_engine {
	const char *name;
	/* run user code for the current thread from ctx; never returns (the thread leaves only through exec calls,
	 * exceptions, diversions and exit, all of which come back into the kernel on this host thread) */
	void (*enter)(xg_context *ctx) __attribute__((noreturn));
	/* the state of a thread that is not running (suspended or blocked); 0 or -1 (not available) */
	int32_t (*get_context)(void *nthread, xg_context *out);
	int32_t (*set_context)(void *nthread, const xg_context *in);
	/* code in [base, base+size) changed or went away (User::IMB_Range, code segment unload, a debugger) */
	void (*invalidate)(uint32_t base, uint32_t size);
	/* a code segment is ready at [base, base+size) after relocation */
	void (*code_loaded)(uint32_t base, uint32_t size);
	void (*code_unloaded)(uint32_t base, uint32_t size);
	/* the current thread is ending (its last context switch, on its own host thread); 0: nothing to do */
	void (*thread_exit)(void *nthread);
	/* call guest function fn (bit 0: Thumb) with r0 = arg from kernel code, synchronously, and return its r0
	 * (A::CallSupervisorFunction: F32's UserSvr::ExecuteInSupervisorMode); 0: the kernel calls fn natively */
	int32_t (*call)(uint32_t fn, uint32_t arg);
} xg_engine;

/* the machine's engine: set once before the first user thread starts */
extern const xg_engine *xg_the_engine;
extern const xg_engine xg_native_engine;	/* guest/native (32-bit ARM build only) */

/* ---- kernel functions an engine calls (engine -> kernel; guest/guest.cpp) ---- */
/* an exec call (svc #n; n with bit 23 = fast exec) with r0-r3 from ctx; the result into ctx->r[0] */
void xg_k_exec(xg_context *ctx, uint32_t n);
/* a fault in user code at ctx (exact state); type XG_EXC_*, addr the data or instruction address. Returns when the
 * thread continues at ctx (possibly changed: an exception handler entered); does not return if the thread dies */
void xg_k_exception(xg_context *ctx, uint32_t type, uint32_t addr);
/* the guest's rights on the page holding addr (XG_PAGE_*), from the memory model */
uint32_t xg_k_query_page(uint32_t addr);
/* the context of the current nanothread */
xg_context *xg_k_current(void);
/* the code module holding guest address addr, for the translator's persistent cache (plan 6): its range and a 128-bit
 * identity: kind 1 = the ROM (one identity for the whole ROM image, fixed addresses [inferred: per-module ROM units
 * later]), 2 = a RAM-loaded code segment: the identity of its FILE (full name, UIDs, module version, section sizes),
 * independent of where it was loaded (P4b, relocatable units); base/data_base say where it is now.
 * 0 = found, -1 = no identity (not code of a module: never persisted). Never blocks. */
typedef struct xg_code_id { uint32_t base, size, kind, flags; uint64_t id[2]; uint32_t data_base, data_size; } xg_code_id;
/* xg_code_id.flags: the module's translations may be stored relative to base/data_base (RAM-loaded: its identity is
 * its file's, independent of where it was loaded) */
enum { XG_CODE_RELOCATABLE = 1u };
int32_t xg_k_code_identity(uint32_t addr, xg_code_id *out);

#ifdef __cplusplus
}
#endif
#endif

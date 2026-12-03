/* xr.h: the translator's run time (module rt, prefix xr_; hosted-arm64 plan 5.2, 5.4, 5.5, 5.7, 5.8; P3a step 3).
 * The module's only public header: the machine (block map, code cache, page states of the guest's 4 GB), threads, the
 * dispatcher (xr_run), code that changes (write faults, invalidation, volatile pages), host signals inside translated
 * code, block lifetime and stop requests. Design, numbers and open doubts: rt/README.md.
 *
 * Plain configuration (P3a, opts 0): every block exits to the dispatcher (no chaining), a block is entered only from
 * xr_run. Optimised configuration (P3b, xr_config.opts): epoch lifetime, lock-free hits, chaining, inline caches.
 * Locking: one machine lock (xl_host.lock) around translation, invalidation, write faults, linking, thread registration
 * and (without XR_OPT_LOCKFREE) every lookup; never held while translated code or an exec call runs. Lock-free:
 * xr_pc_in_cache, xr_request_stop, xr_clear_stop, xr_stats_of (racy reads), XR_OPT_LOCKFREE lookup hits.
 * C11, freestanding, LP64 (the phone's nucleus); no global mutable state; no libc. Original work for qembian. */
#ifndef XR_H
#define XR_H
#include <stdint.h>

#include "xl_host.h"
#include "xb_a64.h"	/* the back end (xb_backend), xr_thread, xb_hostctx; includes xi.h, xd.h, guest.h */

typedef enum xr_status {
	XR_OK = 0,
	XR_BAD_CONFIG,		/* a config field out of range (xr_machine_init) */
	XR_NO_MEMORY,		/* the caller's memory is smaller than xr_machine_size, or xl_host.map_code failed */
	XR_BAD_THREAD		/* xr_thread_init: the thread is registered already */
} xr_status;

typedef struct xr_config {
	const xl_host *host;
	const xb_backend *backend;	/* &xb_a64_backend */
	void *exec;			/* the kernel's exec: void exec(xg_context *ctx, uint32_t n), called from translated code */
	uint64_t code_cache_size;	/* bytes of host code memory (xl_host.map_code); at least 64 KB */
	uint32_t page_shift;		/* the host's protection granule: 12 (4 KB) .. 16 (64 KB) */
	uint32_t hash_bits;		/* block map buckets = 1 << hash_bits (8 .. 24); 0 = 16 */
	uint32_t max_insns;		/* guest instructions per block (1 .. 64); 0 = 64 */
	uint32_t volatile_after;	/* write-fault drops of one page before it turns volatile (plan 5.7 point 5); 0 = never */
	/* P3b (zero = the plain configuration of P3a, exactly) */
	uint32_t opts;			/* XR_OPT_* below */
	uint32_t code_regions;		/* XR_OPT_EPOCH: code regions of code_cache_size each, mapped on demand (1 ..
					   XR_MAX_REGIONS; 0 = 4). Without XR_OPT_EPOCH: 0 or 1 */
	/* P4, the persistent translation cache (plan 6, unit/README.md; zero = off, exactly the behaviour before P4) */
	uint32_t persist;		/* nonzero: blocks of code modules with an identity are loaded from and appended to
					   their units, when the host gives code_identity and store_open/size/read/append/close */
	uint32_t unit_index_bits;	/* the in-memory index of stored blocks: 1 << bits entries of 16 bytes (12 .. 24;
					   0 = 19: 8 MB, ~460k blocks) */
	uint32_t unit_max_files;	/* units known in a run (the unit table; 0 = 1024) */
	uint32_t unit_buffer_bytes;	/* the write buffer (0 = 256 KB) */
	uint64_t unit_build_id;		/* the translator build (a hash of its sources, set by the build): units of another
					   build are ignored. 0 = only the format version (XU_FORMAT_VERSION) tells them apart */
	/* speed round 2 (rt/README.md "Speed round 2"; zero = off, exactly the behaviour before) */
	uint64_t guest_base;		/* guest-base addressing: the guest view (user memory [.., 0xC0000000) mapped a second
					   time at guest_base + address, the kernel range not; 4 GB aligned; the nucleus's
					   nu_table.guest_base). Nonzero: emitted accesses go through it (XB_OPT_GBASE) and
					   carry no kernel-boundary check; host faults there are reported by their low 32 bits */
	/* P4b (zero = the default) */
	uint32_t unit_open_max;		/* unit files open at once (an LRU of store handles; 0 = 64). unit_max_files bounds
					   the units known in a run (their index entries), not the files open */
	uint32_t spare_p4b;		/* 0 */
} xr_config;

/* P3b switches (plan 10: each optimisation behind its own switch, recorded in every block it shaped). LOCKFREE, CHAIN
 * and IC need EPOCH and turn it on */
#define XR_OPT_EPOCH 1u		/* block lifetime by epochs (plan 5.5): code regions are reused only after every thread
				   has passed a quiescent point (dispatcher, exec entry, leaving xr_run); an svc leaves
				   through the dispatcher (exec never returns into a block) */
#define XR_OPT_LOCKFREE 2u	/* dispatcher lookups that hit take no lock */
#define XR_OPT_CHAIN 4u		/* direct-branch chaining: a constant exit jumps straight to its target's code */
#define XR_OPT_IC 8u		/* inline caches for indirect exits + a lock-free jump table, then the dispatcher */
#define XR_OPT_POISON 0x100u	/* tests: a reused code region is filled with udf before new code goes in */
#define XR_OPT_COMPACT 0x10u	/* code size (a64/README.md "Code size"): the emitter's XB_OPT_COMPACT (shared out-of-line
				   stubs); works with or without the others */
#define XR_OPT_CHECKS 0x80u	/* code size: shared access checks (XB_OPT_CHECKS); a failed one runs that instruction
				   again in a one-shot block with a check per access (rechecks) */
#define XR_OPT_LITERAL 0x40u	/* code size: literal loads from code-ro pages become constants (XB_OPT_LITERAL) */
#define XR_OPT_FLAGS 0x20u	/* code size: the emitter's XB_OPT_FLAGS (flag liveness, logical flags into the host flags) */
#define XR_OPT_RSTACK 0x400u	/* speed round 2, the shadow return stack (XB_OPT_RSTACK; turns EPOCH on): calls push, returns
				   whose key matches go straight to the call's landing (an exit). The stack is emptied at every
				   dispatcher pass, so its host addresses never outlive the thread's epoch */
#define XR_OPT_TRACE 0x800u	/* speed round 2, traces (superblocks): blocks go on across conditional exits and take forward
				   branches inside them as internal jumps (XI_LIFT_TRACE, XB_OPT_TRACE) */
#define XR_OPT_LAZY 0x200u	/* speed round 2, lazy metadata: no fault table in the code region; a host fault in
				   translated code emits its block again (same bytes, options, addresses) into a scratch
				   buffer to find the entry; unit records carry no fault table. Link refs are kept (a drop
				   costs the links of the dropped block) unless XR_OPT_LAZYLINKS */
#define XR_OPT_LAZYLINKS 0x1000u	/* with XR_OPT_LAZY (turns it on): no link refs either; links into a dropped block are
				   found by reading every site of its region (a batch of drops per scan). 16 bytes less per
				   site, but a drop costs O(region): off by default, not in XR_OPT_P3B (bug 2026-12-02,
				   Pixel: 26% of the CPU in the scans while apps opened and closed) */
#define XR_OPT_SVCFAST 0x2000u	/* speed round 3, the exec fast path (XB_OPT_SVC_FAST; turns EPOCH on): after exec the thread
				   goes on in translated code (the svc's constant exit, chained) when exec left its context at
				   the next instruction, the context is not XG_CTX_DIRTY, no stop is requested and no code
				   region was retired while it was offline; else through the dispatcher as before */
#define XR_OPT_CTRACE 0x4000u	/* speed round 3, traces across calls (XB_OPT_CTRACE, XI_LIFT_CALLS): an unconditional direct
				   call's callee is lifted into the calling block (one callee per block, a second guest range:
				   page tracking, invalidation, copies, lazy rebuilds and units cover it); its return compares
				   the target with the return address and goes on inline */
#define XR_OPT_CSEL 0x8000u	/* speed round 3, branchless conditionals (XB_OPT_CSEL): a conditional instruction that only
				   computes one core register becomes a csel. Not in XR_OPT_P3B: the same host instruction
				   count on the PC; the gain is branch prediction on the phone's cores (to be measured there) */
/* every optimisation (the name is P3b's; the code-size switches joined it so the nucleus's XR_OPT_P3B gets them) */
#define XR_OPT_P3B (XR_OPT_EPOCH | XR_OPT_LOCKFREE | XR_OPT_CHAIN | XR_OPT_IC | XR_OPT_COMPACT | XR_OPT_FLAGS | XR_OPT_LITERAL | XR_OPT_CHECKS | \
                    XR_OPT_LAZY | XR_OPT_RSTACK | XR_OPT_TRACE | XR_OPT_SVCFAST | XR_OPT_CTRACE)
#define XR_MAX_REGIONS 8u

/* level-0 counters (plan 7.2), plain integers updated under the machine lock */
typedef struct xr_stats {
	uint64_t passes;		/* dispatcher passes (block entries) */
	uint64_t lookups, lookup_misses;
	uint64_t translations, oneshots;	/* oneshots: single-instruction blocks run once after a write-fault retry */
	uint64_t guest_bytes, host_bytes;
	uint64_t drops;			/* blocks dropped (invalidation, write faults, self-check failures; not flushes) */
	uint64_t invalidates;		/* xr_invalidate calls */
	uint64_t write_faults;		/* writes to a watched page in translated code (xr_signal) */
	uint64_t kernel_write_faults;	/* the same from the kernel (xr_write_fault) */
	uint64_t stale_write_faults;	/* a write fault on a page another thread had already released */
	uint64_t volatile_pages;	/* pages turned volatile */
	uint64_t selfcheck_fails;	/* a volatile block's guest bytes changed: dropped and translated again */
	uint64_t guest_faults;		/* XR_FAULT exits (emitted checks and signals) */
	uint64_t signal_faults;		/* of those, through xr_signal */
	uint64_t stops;			/* XR_STOP exits */
	uint64_t cache_full, flushes;	/* the code cache filled up / full flushes (cache full or xr_flush) */
	uint64_t pinned_skips;		/* allocations that stepped over a block a thread may still execute */
	uint64_t cache_used, cache_high;	/* bytes */
	uint64_t live_blocks;
	uint64_t translate_ticks;	/* host counter ticks spent translating (xl_host.counter; decode, lift, emit, flush) */
	uint64_t translate_max_ticks;	/* the longest single translation */
	/* P3b (appended: nucleus/nu.h copies by name) */
	uint64_t lockfree_hits;		/* dispatcher lookups answered without the lock (XR_OPT_LOCKFREE) */
	uint64_t links;			/* constant exits linked to their target's code (XR_OPT_CHAIN) */
	uint64_t unlinks;		/* links and inline-cache entries undone because a block was dropped */
	uint64_t ic_fills;		/* inline caches (re)filled by the dispatcher (XR_OPT_IC) */
	uint64_t jtab_fills;		/* jump-table entries written (XR_OPT_IC) */
	uint64_t link_exits;		/* dispatcher passes that came from an unlinked exit or an inline-cache + jump-table miss */
	uint64_t svc_exits;		/* svc calls that left through the dispatcher (XR_OPT_EPOCH) */
	uint64_t retires;		/* code regions retired: every block dropped (cache full, xr_flush; XR_OPT_EPOCH) */
	uint64_t region_maps;		/* code regions mapped (the first one included) */
	uint64_t region_reuses;		/* retired regions reused after every thread passed a quiescent point */
	uint64_t cache_held;		/* a full cache found no region free of threads: XR_E_CACHE_HELD */
	/* P4 (appended: nucleus/nu.h copies by name). A lookup miss in code with an identity is a load or a unit miss */
	uint64_t unit_loads;		/* blocks loaded from a unit instead of translated */
	uint64_t unit_load_bytes;	/* host code bytes of those */
	uint64_t unit_load_ticks;	/* host counter ticks spent looking in units and loading (hits and misses) */
	uint64_t unit_misses;		/* misses in code with a unit that found no usable record: translated (and appended) */
	uint64_t unit_no_id;		/* misses in code without an identity (heap, generated code): never stored */
	uint64_t unit_rejects;		/* stored records not used: guest bytes changed, a volatile page, no room */
	uint64_t unit_appends;		/* blocks stored (buffered, then appended to their unit's file) */
	uint64_t unit_append_bytes;	/* record bytes stored */
	uint64_t unit_files;		/* units opened this run (existing files and new ones) */
	uint64_t unit_bad_files;	/* unit files with a damaged or foreign header: emptied and written again */
	uint64_t unit_bad_records;	/* records that failed the format's checks (checksum, layout): never used */
	uint64_t unit_write_errors;	/* store failures: the unit is not written any more this run */
	uint64_t unit_full;		/* the unit table, the index or a file's limit was full: a block not stored/indexed */
	uint64_t literal_blocks;	/* XR_OPT_LITERAL: translations that folded a literal beyond their instructions */
	uint64_t rechecks;		/* XR_OPT_CHECKS: shared checks that failed (an instruction run again, checked per access) */
	/* speed round 2 (appended: nucleus/nu.h copies by name) */
	uint64_t meta_rebuilds;		/* XR_OPT_LAZY: blocks emitted again to find a fault entry (host faults in code) */
	uint64_t meta_misses;		/* XR_OPT_LAZY: no exact entry (the block's guest bytes changed or went: an invalidated block
					   still running); the fault is reported at the block's first instruction [doubt] */
	uint64_t unlink_scans;		/* XR_OPT_LAZYLINKS: region scans for the links into dropped blocks */
	uint64_t unlink_sites_visited;	/* sites and refs read to undo the links into and out of dropped blocks (refs: the
					   dropped blocks' own; XR_OPT_LAZYLINKS: every site of the scanned regions) */
	/* P4b (appended: nucleus/nu.h copies by name) */
	uint64_t reloc_blocks;		/* translations made for a relocatable unit (XB_OPT_RELOC: no literal folding) */
	uint64_t unit_reloc_loads;	/* blocks loaded from a record made at another base (their addresses moved) */
	uint64_t unit_relocs;		/* relocations applied to those */
	uint64_t unit_reopens;		/* unit file handles opened again after the LRU closed them (unit_open_max) */
	uint64_t unit_handle_closes;	/* unit file handles the LRU closed */
	/* speed round 3 (appended: nucleus/nu.h copies by name) */
	uint64_t svc_fasts;		/* XR_OPT_SVCFAST: svc calls that went on in translated code after exec (svc_exits
					   counts those that left through the dispatcher) */
	uint64_t ctrace_blocks;		/* XR_OPT_CTRACE: translations that inlined a callee */
	uint64_t csel_insns;		/* XR_OPT_CSEL: conditional instructions translated as csel (no branch) */
	/* appended 2026-12-02 (nucleus/nu.h copies by name) */
	uint64_t emit_shrinks;		/* blocks the back end refused, lifted again smaller (no traces, then half the
					   instructions; translate_block's shrink_lift); only a one-instruction refusal stops */
	/* appended 2026-12-02: where a long stall comes from (the Pixel showed a 406 ms translation once) */
	uint64_t flush_max_ticks;	/* the longest cache flush (make_room: a region retired and another picked; the
					   plain configuration's flush_all is not timed) */
	uint64_t unit_open_max_ticks;	/* the longest first use of a unit (xu_unit: open, map, index the whole file) */
	uint64_t unit_load_max_ticks;	/* the longest lookup miss served from or looked up in the store (fill) */
	uint64_t unit_cut_tails;	/* units whose file ended in a cut record (a crash during an append): the file is
					   shortened to its last good record at the first write (xl_host store_cut) */
	uint64_t region_leaves;		/* threads asked to leave a retired region (XR_STOP_LEAVE) instead of its links undone */
	uint64_t protect_failures;	/* review 2026-12-02: host protection changes that failed (a page to watch became
					   volatile instead; a release that could not give write access back faults the guest) */
	/* appended 2026-12-02: the longest flush's parts (the Pixel's first flush held the lock 168 ms) */
	uint64_t flush_max_blocks_ticks;	/* blocks marked dead (the region's list, every hash chain) */
	uint64_t flush_max_pages_ticks;		/* touched pages back to plain, watched runs given their protection back */
	uint64_t flush_max_pick_ticks;		/* the next region picked (reset, or a new one mapped) */
	uint64_t flush_max_protect_calls, flush_max_protect_pages;	/* restore runs and their pages */
} xr_stats;

typedef struct xr_machine xr_machine;	/* opaque; lives in the caller's memory */

/* bytes of caller memory a machine with config c needs (0: a bad config). The code cache is extra (xl_host.map_code). */
uint64_t xr_machine_size(const xr_config *c);
/* build a machine in mem[0, size) (8-aligned); *out = the machine */
xr_status xr_machine_init(void *mem, uint64_t size, const xr_config *c, xr_machine **out);
/* give the code cache back; no thread may be inside xr_run */
void xr_machine_fini(xr_machine *m);
const xr_stats *xr_stats_of(const xr_machine *m);

/* ---- threads ---- */
/* t: caller storage (the nucleus's per-nanothread block, any address); ctx: the thread's guest state. Fills the
 * fields translated code reads (ctx, dispatch, call, helpers, exec) and registers t (block lifetime: plan 5.5) */
xr_status xr_thread_init(xr_machine *m, xr_thread *t, xg_context *ctx);
/* unregister t; from any host thread (a thread that died inside an exec call included); t must not be in xr_run on a
 * live host thread. Afterwards t pins no code */
void xr_thread_fini(xr_machine *m, xr_thread *t);

/* XR_TF_* (xr_thread.rt_flags) */
#define XR_TF_RETRY 1u		/* the next dispatcher pass at retry_key runs that instruction alone, page unprotected */
#define XR_TF_IN_RUN 2u		/* inside xr_run (between its entry and its return) */
#define XR_TF_IN_RT 4u		/* inside the runtime's own code holding the lock: the kernel must not divert the thread
				   into code that calls the runtime now (a self-deadlock) */

/* ---- running ---- */
typedef enum xr_exit_kind {
	XR_STOP = 0,		/* the stop word was seen: ctx is exact (r15/cpsr.T = the next instruction) */
	XR_FAULT,		/* a guest exception: exc XG_EXC_*, addr (data address; prefetch/undef/bkpt: the instruction's);
				   ctx exact as the CPU defines it (r15 = the faulting instruction) */
	XR_UNSUPPORTED,		/* the first instruction at r15 has no translation yet (reason: xi_status) */
	XR_ERROR		/* a translator failure (reason: XR_E_*) */
} xr_exit_kind;

enum {
	XR_E_EMIT = 1,		/* the back end refused a verified block (reason | xb_status << 8) */
	XR_E_LIFT = 2,		/* the lifter failed (reason | xi_status << 8) */
	XR_E_BLOCK_TOO_BIG = 3,	/* one block does not fit the emit window (64 KB) */
	XR_E_CACHE_TOO_SMALL = 4,	/* a block does not fit the code cache even after a flush */
	XR_E_BAD_EXIT = 5,	/* the back end returned an unknown exit reason */
	XR_E_RETRY_LOOP = 6,	/* a write fault retried XR_RETRY_LIMIT times at one instruction (a page the memory model
				   calls writable stays read-only) */
	XR_E_CACHE_HELD = 7	/* XR_OPT_EPOCH: the cache is full and every code region may still be run by a thread that
				   has not passed a quiescent point since (code_regions too small for the threads parked) */
};
#define XR_RETRY_LIMIT 8u

typedef struct xr_exit {
	uint32_t kind;		/* xr_exit_kind */
	uint32_t exc;		/* XR_FAULT: XG_EXC_* */
	uint32_t addr;		/* XR_FAULT: the fault address */
	uint32_t reason;	/* XR_UNSUPPORTED / XR_ERROR */
} xr_exit;

/* run the thread's guest code from ctx->r[15] / cpsr.T until the kernel has something to do. Exec calls (svc) never
 * leave: translated code calls the config's exec directly. While t's stop word is set, returns XR_STOP at once. */
xr_exit xr_run(xr_machine *m, xr_thread *t);

/* async-signal-safe: ask t to stop at its next check (an exit of every block in the plain configuration; with chaining
 * the backward links and indirect exits: plan 5.5) */
void xr_request_stop(xr_thread *t);
void xr_clear_stop(xr_thread *t);
/* the stop word's bits (xr_thread.stop; translated code tests the whole word): the kernel's stop request, and the
 * runtime's own "leave the retired region" (retire_active; the dispatcher clears it and goes on, no XR_STOP) */
#define XR_STOP_REQUEST 1u
#define XR_STOP_LEAVE 2u
/* the guest state of a thread that left xr_run (XR_STOP, XR_FAULT, ...): exact, in t's context */
const xg_context *xr_context(const xr_thread *t);

/* ---- code that changes (plan 5.7) ---- */
/* the guest wrote, or the kernel writes for it, at addr and the host refused. Decided from the page-state table alone:
 * the page is watched (we took its write access because blocks were translated from it) and the guest may write it
 * => drop the page's blocks, give the page back its protection, return XR_WF_RETRY (the writer runs the write again).
 * Anything else: XR_WF_NOT_MINE (a real fault). Never called from inside the runtime's lock. */
enum { XR_WF_NOT_MINE = 0, XR_WF_RETRY = 1 };
uint32_t xr_write_fault(xr_machine *m, uint32_t addr);
/* code in [addr, addr + len) changed or goes away (User::IMB_Range, code segment unload, a debugger, a protection change
 * or unmapping of user memory): drop its blocks now; watched pages get the guest's protection back */
void xr_invalidate(xr_machine *m, uint32_t addr, uint32_t len);
/* drop every block (a full flush; the code cache is reused except where a thread may still be) */
void xr_flush(xr_machine *m);

/* ---- host signals ---- */
/* is host pc inside the code cache (translated code)? Lock-free, async-signal-safe */
int xr_pc_in_cache(const xr_machine *m, uint64_t pc);

enum { XR_HSIG_SEGV = 0, XR_HSIG_BUS, XR_HSIG_ILL, XR_HSIG_TRAP };	/* the caller maps the OS's signal numbers */
typedef struct xr_siginfo {
	uint32_t kind;		/* XR_HSIG_* */
	uint32_t has_addr;	/* fault_addr is the host's data fault address (Linux: siginfo si_addr / FAR) */
	uint64_t fault_addr;
} xr_siginfo;
typedef enum xr_sigaction {
	XR_SIG_NOT_MINE = 0,	/* pc is not in the code cache: the caller's own fault */
	XR_SIG_RETRY,		/* a write to a watched page: blocks dropped, page writable; hc resumes at the dispatcher,
				   which runs the instruction again in a fresh translation */
	XR_SIG_FAULT,		/* a guest fault: hc resumes at the dispatcher, xr_run returns XR_FAULT with the exact state */
	XR_SIG_BUG		/* in the code cache but not at a recorded access of a block (plain configuration: of t's
				   current block): a translator bug */
} xr_sigaction;
/* a host signal on t's host thread (t: the thread running translated code there). hc: the signal frame's registers
 * (xb_a64_hostctx_from_ucontext); on RETRY/FAULT the caller writes hc back (xb_a64_hostctx_to_ucontext) and returns
 * from the handler. Takes the machine lock (the thread holds no lock while translated code runs). */
xr_sigaction xr_signal(xr_machine *m, xr_thread *t, const xr_siginfo *si, xb_hostctx *hc);

/* ---- the persistent translation cache (P4) ---- */
/* write every buffered unit record to its file (the nucleus: at idle and before it exits; xr_machine_fini does it too).
 * Takes the machine lock */
void xr_unit_flush(xr_machine *m);

/* ---- inspection (tests, debugger, dumps) ---- */
typedef struct xr_blockinfo {
	const uint8_t *code;	/* host code */
	uint32_t code_size;
	uint32_t guest_pc, guest_end;	/* [guest_pc, guest_end) */
	uint32_t thumb, dead, selfcheck, oneshot;
	uint32_t eopts;		/* the emitter options it was made with (XB_OPT_*: part of its cache key) */
	uint32_t nsites, nlinked;	/* link sites + inline caches, how many point at a block now */
	uint32_t region;	/* the code region it lives in */
	uint32_t loaded;	/* P4: loaded from a unit (not translated in this run) */
} xr_blockinfo;
/* the block t entered last from the dispatcher (0 = none; with chaining t may have run on through linked blocks) */
int xr_thread_block(xr_machine *m, const xr_thread *t, xr_blockinfo *out);
/* the live block for (pc, thumb) (0 = none) */
int xr_lookup_block(xr_machine *m, uint32_t pc, uint32_t thumb, xr_blockinfo *out);
/* the page state of guest address addr: XR_PG_* */
enum { XR_PG_PLAIN = 0, XR_PG_CODE_RO = 1, XR_PG_WATCHED = 2, XR_PG_VOLATILE = 3 };
uint32_t xr_page_state(xr_machine *m, uint32_t addr);

#endif

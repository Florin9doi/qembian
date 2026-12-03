/* nu.h: the nucleus <-> kernel interface (hosted-arm64, docs/hosted-eka2/arm64/plan.md section 3.2).
 *
 * The nucleus is an ordinary LP64 Linux program (static PIE, loaded high by Linux). It reserves the usable low
 * 4 GB, loads the ILP32 kernel image there and enters it with the address of one nu_table. This header is
 * included by both sides (LP64 nucleus, ILP32 kernel), so it holds fixed-width integers only: no pointers, no
 * long, no size_t. Host calls are 64-bit entry addresses; the kernel calls them through an assembly stub with
 * fixed-width arguments (rt/a64: nu_call*), first argument always nu_table.ctx.
 * Original work for qembian.
 */
#ifndef NU_H
#define NU_H
#include <stdint.h>

#define NU_TABLE_MAGIC   0x4c43554eu	/* "NUCL" */
#define NU_TABLE_VERSION 1u
#define NU_LOW_TOP       0x100000000ull	/* the Symbian machine: [reserve_lo, 4 GB) */

/* errors returned by host calls (negative, Linux errno values where one fits) */
enum { NU_EINVAL = -22, NU_ENOMEM = -12, NU_EEXIST = -17, NU_EFAULT = -14, NU_EIO = -5, NU_ENOSYS = -38 };

struct nu_table {
	uint32_t magic, version, size, page_size;
	uint32_t reserve_lo;		/* vm.mmap_min_addr rounded up to a page: the lowest address in the reservation */
	uint32_t alloc_lo, alloc_hi;	/* where "anywhere" requests are placed (top-down), below 4 GB */
	uint32_t image_lo, image_hi;	/* the kernel image as loaded */
	uint32_t stack_lo, stack_hi;	/* the initial thread's stack (below 4 GB) */
	uint32_t argc, argv, envp;	/* copies below 4 GB: the kernel cannot address Linux's own (high) stack */
	uint32_t flags;			/* NU_F_* */
	uint32_t pad0;
	uint64_t ctx;			/* first argument of every host call */
	/* host calls (64-bit code addresses) */
	uint64_t map;		/* int64 (ctx, addr, len, prot, flags, fd, off): addr 0 = anywhere in [alloc_lo, alloc_hi);
				 * MAP_FIXED / MAP_FIXED_NOREPLACE must lie inside the reservation; -> address or -errno */
	uint64_t unmap;		/* int64 (ctx, addr, len): the range goes back to the reservation (PROT_NONE) */
	uint64_t query;		/* int64 (ctx, addr): 1 if the page is in use (mapped by map), 0 if reserved, -EINVAL outside */
	uint64_t probe;		/* int64 (ctx, a, b, callback, cb_arg): P0 crossing test (nucleus.c nu_probe) */
	/* the translator (src/hosted/xlat, LP64 code in the nucleus; hosted-arm64 P3a). Handles are opaque 64-bit values. */
	uint64_t xlat_init;	/* int64 (ctx, kfuncs, nkfuncs, flags): kfuncs = address of nkfuncs (>= 4) uint32 code addresses of
				 * the kernel's xg_k_exec, xg_k_query_page, xg_k_rt_lock, xg_k_rt_unlock (ILP32); flags bits 15:0 =
				 * the code cache in MB (0 = 64); 0 or -errno */
	uint64_t xlat_thread;	/* int64 (ctx, xg_context address): a translator thread -> handle (> 0) or -errno */
	uint64_t xlat_run;	/* int64 (ctx, handle): run user code until the kernel must act -> NU_XLAT_* (below) */
	uint64_t xlat_signal;	/* int64 (ctx, signo, fault address, ucontext address, the current thread's handle or 0):
				 * 1 = handled (the frame was edited, or a write to a page the translator protected may now
				 * retry), 0 = not the translator's, -1 = in translated code but no recorded access (a bug) */
	uint64_t xlat_invalidate;	/* int64 (ctx, base, size): code in [base, base+size) changed or went away */
	uint64_t xlat_stop;	/* int64 (ctx, handle): ask the thread to stop at its next check (async-signal-safe) */
	uint64_t xlat_thread_free;	/* int64 (ctx, handle): the thread is gone (may be called from another host thread) */
	uint64_t xlat_stats;	/* int64 (ctx, address of a struct nu_xlat_stats): the translator's counters; 0 or -errno */
	uint64_t xlat_flush;	/* int64 (ctx): write the persistent cache's buffered records (periodically, before power-off) */
	/* the guest view (guest-base addressing): user memory [reserve_lo, 0xC0000000) mapped again at guest_base + address
	 * (4 GB aligned), the kernel range not; protect/discard act on both views (map/unmap already do) */
	uint64_t protect;	/* int64 (ctx, addr, len, prot): mprotect of the low view and, for user memory, the guest view */
	uint64_t discard;	/* int64 (ctx, addr, len): the pages read as zeros again, memory returned (a decommit) */
	uint64_t guest_base;	/* the guest view's base, 0 = none (NUCLEUS_NOMIRROR=1) */
};

enum { NU_F_TRACE = 1u };

/* xlat_run's result: kind in bits 7:0; NU_XLAT_FAULT: the XG_EXC_* type in bits 15:8, the address in bits 63:32, the
 * context exact (r15 = the faulting instruction); negative: -errno (the translator could not go on) */
enum { NU_XLAT_STOP = 1, NU_XLAT_FAULT = 2 };
enum { NU_XLAT_F_PLAIN = 1u << 16,	/* xlat_init flags: the plain configuration (P3a: no chaining, every exit to the dispatcher) */
       NU_XLAT_F_PERFMAP = 1u << 17,	/* write /tmp/perf-PID.map (host code -> guest pc) for Linux perf */
       NU_XLAT_F_OPTS = 1u << 18 };	/* bits 63:32 are the translator's options (XR_OPT_*: XLAT_OPTS, bisecting a bug) */

/* xlat_stats: the translator's level-0 counters (rt/xr.h xr_stats, by name) and the host counter's frequency */
struct nu_xlat_stats {
	uint64_t counter_hz;		/* ticks per second of translate_ticks (cntfrq_el0) */
	uint64_t passes, lookups, lookup_misses, translations, oneshots, guest_bytes, host_bytes;
	uint64_t translate_ticks, translate_max_ticks;
	uint64_t drops, invalidates, write_faults, kernel_write_faults, volatile_pages, selfcheck_fails;
	uint64_t guest_faults, stops, cache_full, flushes, cache_used, cache_high, live_blocks;
	uint64_t lockfree_hits, links, unlinks, ic_fills, jtab_fills, link_exits, svc_exits, retires, region_maps,
	         region_reuses, cache_held;
	uint64_t unit_loads, unit_load_bytes, unit_load_ticks, unit_misses, unit_no_id, unit_rejects, unit_appends,
	         unit_append_bytes, unit_files, unit_bad_files, unit_bad_records, unit_write_errors, unit_full;
	uint64_t meta_rebuilds, meta_misses, unlink_scans;
	uint64_t reloc_blocks, unit_reloc_loads, unit_relocs, unit_reopens, unit_handle_closes;
	uint64_t svc_fasts, ctrace_blocks, csel_insns, emit_shrinks;
	/* the store's disk budget (nucleus/nu_store.h) */
	uint64_t store_budget, store_bytes, store_evicted_files, store_evicted_bytes, store_refused, store_refused_bytes,
	         store_scans, store_boot_units, store_protected;
	/* the longest stalls (rt/xr.h, same names) */
	uint64_t flush_max_ticks, unit_open_max_ticks, unit_load_max_ticks;
	uint64_t unit_cut_tails;	/* units cut back to their last good record (rt/xr.h) */
	uint64_t region_leaves;		/* threads asked to leave a retired region (rt/xr.h) */
	uint64_t protect_failures;	/* host protection changes that failed (rt/xr.h) */
	uint64_t flush_max_blocks_ticks, flush_max_pages_ticks, flush_max_pick_ticks;	/* the longest flush's parts (rt/xr.h) */
	uint64_t flush_max_protect_calls, flush_max_protect_pages;
};	/* NUCLEUS_TRACE in the environment: the nucleus prints what it does */

#ifdef __cplusplus
static_assert(sizeof(struct nu_table) == 200, "nu_table layout");
#else
_Static_assert(sizeof(struct nu_table) == 200, "nu_table layout: same on LP64 and ILP32");
_Static_assert(__builtin_offsetof(struct nu_table, ctx) == 64, "nu_table layout");
#endif

#endif

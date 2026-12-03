/* nu_xlat.c: the translator behind the nucleus's xlat_* host calls (hosted-arm64 P3a step 4; nu.h, rt/xr.h).
 *
 * The translator (src/hosted/xlat: decode, ir, helpers, a64, rt) is LP64 code linked into the nucleus. Its machine,
 * code cache and thread blocks live in ordinary Linux memory above 4 GB (the low 4 GB are the Symbian machine's). Its
 * operating-system interface (rt/xl_host.h) is implemented here: memory and protection with the nucleus's own system
 * calls; the guest's page rights and the lock through kernel functions (ILP32 code below 4 GB, called with fixed-width
 * arguments as P0.1 verified). Original work for qembian. */
#include "nu.h"
#include "nu_xlat.h"
#include "nu_sys.h"
#include "nu_store.h"
#include "xr.h"

#ifndef NU_XLAT_BUILD_ID
#define NU_XLAT_BUILD_ID 0ull	/* htest passes a hash of the translator's sources: units of another build are ignored */
#endif

enum { NU_EBUSY = -16, NU_ENOMEM_ = -12, NU_EINVAL_ = -22 };	/* NU_ENOSYS: nu.h */

/* the kernel's functions (nu.h xlat_init: an array of 32-bit code addresses) */
typedef void (*nu_kexec)(xg_context *ctx, uint32_t n);
typedef uint32_t (*nu_kquery)(uint32_t addr);
typedef void (*nu_kvoid)(void);
typedef int32_t (*nu_kcodeid)(uint32_t addr, xl_code_id *out);	/* guest.h xg_code_id: the same layout */

#define NU_XLAT_THREADS 4096u		/* translator thread blocks (one per live user thread) */
#define NU_XLAT_CODE_MB 64u	/* the code cache by default (xlat_init flags bits 15:0 = MB: XLAT_CACHE_MB) [inferred: enough for the
				 * 808's boot; a full cache flushes, counted] */

struct nu_xlat {
	int perf_fd;			/* Linux perf's /tmp/perf-PID.map (XLAT_PERFMAP=1), -1 = off */
	uint64_t mem_ctx;		/* the nucleus's low-memory map (nu_table.ctx): nu_protect changes both views */
	nu_kquery query;
	nu_kcodeid code_id;		/* the kernel's xg_k_code_identity, 0 = none (persistence off) */
	nu_kvoid lock, unlock;
	xl_host host;
	xr_config config;
	xr_machine *m;
	xr_thread *threads;		/* NU_XLAT_THREADS blocks */
	volatile uint8_t used[NU_XLAT_THREADS];
};

static struct nu_xlat *TheXlat;		/* set once by nu_xlat_init (one translator per process) */

static void *nu_xlat_mmap(uint64_t size, int prot)
{
	int64_t r = nu_sys(NU_SYS_mmap, 0, size, prot, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS, -1, 0);
	return r < 0 && r > -4096 ? 0 : (void *)r;
}

/* ---- xl_host ---- */
static uint32_t h_guest_page(void *u, uint32_t addr) { return ((struct nu_xlat *)u)->query(addr); }

/* writable 0: read-only (translated code is read by the translator only: no host execute right needed); 1: the guest
 * mapping's own protection, page by page (the memory model's user data is RWX: memmodel.h KUserDataProt) */
/* the guest's own protection of page a (what a restore gives back) */
static int guest_prot(struct nu_xlat *x, uint64_t a)
{
	uint32_t g = x->query((uint32_t)a);
	return !g ? NU_PROT_NONE : NU_PROT_READ | NU_PROT_EXEC | ((g & XG_PAGE_WRITE) ? NU_PROT_WRITE : 0);
}

/* review 2026-12-02: a failure is all or nothing. nu_protect changes the low view, then the mirror; a failure of either
 * (or of a later page) left pages changed in one view and not the other. Every page done so far, the failing one
 * included, goes back to what it had (a protect's pages had the guest's protection, a restore's had read-only) */
static int32_t h_protect(void *u, uint32_t addr, uint32_t len, uint32_t writable)
{
	struct nu_xlat *x = u;
	uint64_t first = addr & ~0xfffull, end = ((uint64_t)addr + len + 0xfff) & ~0xfffull;
	for (uint64_t a = first; a < end; a += 0x1000) {
		int64_t r = nu_protect(x->mem_ctx, a, 0x1000, (uint64_t)(writable ? guest_prot(x, a) : NU_PROT_READ));
		if (r == 0)
			continue;
		for (uint64_t b = first; b <= a; b += 0x1000)
			nu_protect(x->mem_ctx, b, 0x1000, (uint64_t)(writable ? NU_PROT_READ : guest_prot(x, b)));
		return (int32_t)r;
	}
	return 0;
}

static void *h_map_code(void *u, uint64_t size)
{
	(void)u;
	return nu_xlat_mmap(size, NU_PROT_READ | NU_PROT_WRITE | NU_PROT_EXEC);
}

static void h_unmap_code(void *u, void *p, uint64_t size)
{
	(void)u;
	nu_sys(NU_SYS_munmap, p, size, 0, 0, 0, 0);
}

/* the kernel's lock count (guest/xlat/xlat_engine.cpp xg_k_rt_lock): while it is held the scheduler neither preempts
 * nor diverts the thread, and only one nanothread runs at a time, so it is also the machine's mutual exclusion */
static void h_lock(void *u) { ((struct nu_xlat *)u)->lock(); }
static void h_unlock(void *u) { ((struct nu_xlat *)u)->unlock(); }

static uint64_t h_counter(void *u)
{
	(void)u;
	uint64_t v;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
	return v;
}

/* one line of perf's map: "<host start hex> <size hex> g<guest pc hex><t|a>-<guest end hex>" (perf shows guest pcs) */
static char *nu_hex(char *p, uint64_t v)
{
	char t[16];
	int n = 0;
	do t[n++] = "0123456789abcdef"[v & 15]; while ((v >>= 4) && n < 16);
	while (n) *p++ = t[--n];
	return p;
}

static void h_block(void *u, const void *code, uint32_t size, uint32_t pc, uint32_t end, uint32_t thumb)
{
	struct nu_xlat *x = u;
	if (x->perf_fd < 0)
		return;
	char line[80], *p = line;
	p = nu_hex(p, (uint64_t)code); *p++ = ' ';
	p = nu_hex(p, size); *p++ = ' '; *p++ = 'g';
	p = nu_hex(p, pc); *p++ = thumb ? 't' : 'a'; *p++ = '-';
	p = nu_hex(p, end); *p++ = '\n';
	nu_sys(NU_SYS_write, x->perf_fd, line, p - line, 0, 0, 0);
}

/* ---- the persistent store (plan 6): named files in one directory (XLAT_STORE), opened by the runtime's unit code ---- */
static char StoreDir[200];		/* set once at start, before any thread (nucleus.c nu_main) */
void nu_xlat_store_dir(const char *path, uint64_t budget_mb, uint32_t boot_s)
{
	uint32_t n = 0;
	while (path[n] && n < sizeof StoreDir - 1) { StoreDir[n] = path[n]; n++; }
	StoreDir[n] = 0;
	nu_store_config(StoreDir, budget_mb, boot_s);	/* the disk budget (nu_store.h) */
}

enum { NU_O_RDONLY = 0, NU_O_WRONLY = 1, NU_O_CREAT = 0100, NU_O_APPEND = 02000, NU_O_CLOEXEC = 02000000 };
static int64_t h_store_open(void *u, const char *name, uint32_t flags)
{
	(void)u;
	if (!StoreDir[0] || !name || !name[0])
		return -2;
	char path[300];
	uint32_t n = 0;
	for (const char *p = StoreDir; *p && n < 200; ) path[n++] = *p++;
	path[n++] = '/';
	for (uint32_t i = 0; name[i] && n < sizeof path - 1; i++) {
		if (name[i] == '/') return -22;		/* names never leave the directory */
		path[n++] = name[i];
	}
	path[n] = 0;
	int mode = (flags & 2) ? NU_O_WRONLY | NU_O_CREAT | NU_O_APPEND | NU_O_CLOEXEC | ((flags & 4) ? 01000 /* O_TRUNC */ : 0) :
	                         NU_O_RDONLY | NU_O_CLOEXEC;
	int64_t fd = nu_sys(NU_SYS_openat, NU_AT_FDCWD, path, mode, 0644, 0, 0);
	if (fd >= 0)
		nu_store_opened(name, fd);	/* in use this run (never evicted), last use = now, the boot set */
	return fd;
}
static int64_t h_store_size(void *u, int64_t h) { (void)u; return nu_sys(NU_SYS_lseek, h, 0, 2 /* SEEK_END */, 0, 0, 0); }
static int64_t h_store_read(void *u, int64_t h, uint64_t off, void *buf, uint32_t len)
{
	(void)u;
	return nu_sys(NU_SYS_pread64, h, buf, len, off, 0, 0);
}
static int64_t h_store_append(void *u, int64_t h, const void *buf, uint32_t len)
{
	(void)u;
	int64_t r = nu_store_reserve(len);	/* the disk budget: may evict unused units, or refuse (-ENOSPC) */
	return r < 0 ? r : nu_sys(NU_SYS_write, h, buf, len, 0, 0, 0);
}
static int64_t h_store_cut(void *u, int64_t h, uint64_t len)
{
	(void)u;
	return nu_sys(NU_SYS_ftruncate, h, len, 0, 0, 0, 0);	/* the budget's byte count catches up at its next scan */
}
static void h_store_close(void *u, int64_t h) { (void)u; nu_sys(NU_SYS_close, h, 0, 0, 0, 0, 0); }
static const void *h_store_map(void *u, int64_t h, uint64_t *size)
{
	(void)u;
	int64_t n = nu_sys(NU_SYS_lseek, h, 0, 2, 0, 0, 0);
	if (n <= 0)
		return 0;
	int64_t r = nu_sys(NU_SYS_mmap, 0, n, NU_PROT_READ, NU_MAP_PRIVATE, h, 0);
	if (r < 0 && r > -4096)
		return 0;
	*size = (uint64_t)n;
	return (const void *)r;
}
int nu_xlat_store_on(void) { return StoreDir[0] != 0; }

/* the unit cache's handle budget (2026-12-02, Pixel): with the default 64 handles the 808's ~1200 unit files were opened
 * again 1748 times and closed 2912 times in the first minute, every time under the kernel's lock. The soft descriptor
 * limit goes up to the hard one (at most NU_FD_WANT), and the cache gets what is left above NU_FD_HEADROOM for the
 * kernel's own files (the phone held 344). *soft: the new soft limit; 0 = keep the unit default (64) */
enum { NU_FD_WANT = 65536, NU_FD_HEADROOM = 2048, NU_FD_UNITS_MAX = 16384, NU_FD_UNITS_MIN = 64 };
static uint32_t nu_unit_open_budget(uint64_t soft, uint64_t hard, uint64_t *new_soft)
{
	uint64_t s = hard < NU_FD_WANT ? hard : NU_FD_WANT;
	if (s < soft)
		s = soft;		/* never lowered */
	*new_soft = s;
	if (s <= NU_FD_HEADROOM + NU_FD_UNITS_MIN)
		return 0;
	uint64_t n = s - NU_FD_HEADROOM;
	return (uint32_t)(n > NU_FD_UNITS_MAX ? NU_FD_UNITS_MAX : n);
}

/* raise RLIMIT_NOFILE as far as allowed; the unit handle budget (0 = the default) */
static uint32_t nu_unit_open_max(void)
{
	struct { uint64_t cur, max; } old = { 0, 0 }, want;
	if (nu_sys(NU_SYS_prlimit64, 0, 7 /* RLIMIT_NOFILE */, 0, &old, 0, 0) != 0)
		return 0;
	uint32_t n = nu_unit_open_budget(old.cur, old.max, &want.cur);
	want.max = old.max;
	if (want.cur != old.cur && nu_sys(NU_SYS_prlimit64, 0, 7, &want, 0, 0, 0) != 0)
		n = nu_unit_open_budget(old.cur, old.cur, &want.cur);	/* refused: what the old soft limit allows */
	return n;
}

/* the kernel answers through a 32-bit pointer: the result goes through a local (the thread's stack is below 4 GB) */
static int32_t h_code_identity(void *u, uint32_t addr, xl_code_id *out)
{
	struct nu_xlat *x = u;
	/* room for the kernel's xg_code_id whatever the runtime's xl_code_id is (they match from P4b on: 40 bytes) */
	union { xl_code_id id; uint64_t raw[8]; } k;
	int32_t r = x->code_id((uint32_t)addr, &k.id);
	if (r == 0)
		*out = k.id;
	return r;
}

/* ---- host calls ---- */
int64_t nu_xlat_init(uint64_t ctx, uint64_t kfuncs, uint64_t nkfuncs, uint64_t flags)
{
	uint64_t cache_mb = (flags & 0xffff) ? (flags & 0xffff) : NU_XLAT_CODE_MB;
	if (TheXlat)
		return NU_EBUSY;
	if (nkfuncs < 4 || !kfuncs || kfuncs >= NU_LOW_TOP)
		return NU_EINVAL_;
	const uint32_t *k = (const uint32_t *)kfuncs;	/* exec, query_page, lock, unlock */
	struct nu_xlat *x = nu_xlat_mmap(sizeof *x, NU_PROT_READ | NU_PROT_WRITE);
	if (!x)
		return NU_ENOMEM_;
	x->mem_ctx = ctx;
	x->query = (nu_kquery)(uint64_t)k[1];
	x->lock = (nu_kvoid)(uint64_t)k[2];
	x->unlock = (nu_kvoid)(uint64_t)k[3];
	x->code_id = nkfuncs >= 5 && StoreDir[0] ? (nu_kcodeid)(uint64_t)k[4] : 0;
	x->host = (xl_host){ .user = x, .guest_page = h_guest_page, .protect = h_protect, .map_code = h_map_code,
	                     .unmap_code = h_unmap_code, .lock = h_lock, .unlock = h_unlock, .counter = h_counter,
	                     .block = h_block,
	                     /* P4: the persistent cache, when XLAT_STORE names a directory and the kernel gives identities */
	                     .code_identity = x->code_id ? h_code_identity : 0, .store_open = h_store_open,
	                     .store_size = h_store_size, .store_read = h_store_read, .store_append = h_store_append,
	                     .store_close = h_store_close, .store_map = h_store_map,
	                     .store_cut = h_store_cut };
	x->perf_fd = -1;
	if (flags & NU_XLAT_F_PERFMAP) {
		/* /tmp/perf-<pid>.map, as perf expects for JIT code */
		char path[40] = "/tmp/perf-", *p = path + 10;
		int64_t pid = nu_sys(172 /* getpid */, 0, 0, 0, 0, 0, 0);
		char t[12];
		int n = 0;
		do t[n++] = (char)('0' + pid % 10); while ((pid /= 10) && n < 12);
		while (n) *p++ = t[--n];
		const char *e = ".map";
		while (*e) *p++ = *e++;
		*p = 0;
		x->perf_fd = (int)nu_sys(NU_SYS_openat, NU_AT_FDCWD, path, 01 | 0100 | 01000 | 02000000 /* WRONLY CREAT TRUNC CLOEXEC */, 0644, 0, 0);
	}
	x->config = (xr_config){ .host = &x->host, .backend = &xb_a64_backend, .exec = (void *)(uint64_t)k[0],
	                         .code_cache_size = cache_mb << 20, .page_shift = 12, .hash_bits = 0, .max_insns = 0,
	                         .volatile_after = 8,
	                         .persist = x->code_id != 0 && StoreDir[0] && nu_store_writer_lock(StoreDir) == 0,
	                         .unit_build_id = NU_XLAT_BUILD_ID,
	                         /* 2M index entries (32 MB), 8192 units: the Pixel filled 2^20 and 1024 units in 19 minutes
	                          * (2026-12-02: 49528 records not indexed, every module after the 1024th not stored) */
	                         .unit_index_bits = 21, .unit_max_files = 8192,
	                         .unit_open_max = StoreDir[0] ? nu_unit_open_max() : 0,
	                         /* guest-base addressing: the nucleus's guest view (0 = software checks) */
	                         .guest_base = nu_guest_base(),
	                         /* P3b: epochs, lock-free hits, chaining, inline caches; flags bit 16 = the plain P3a mode */
	                         .opts = (flags & NU_XLAT_F_PLAIN) ? 0 : (flags & NU_XLAT_F_OPTS) ? (uint32_t)(flags >> 32) : XR_OPT_P3B, .code_regions = 0 };
	uint64_t ms = xr_machine_size(&x->config);
	void *mem = ms ? nu_xlat_mmap(ms, NU_PROT_READ | NU_PROT_WRITE) : 0;
	x->threads = nu_xlat_mmap((uint64_t)NU_XLAT_THREADS * sizeof(xr_thread), NU_PROT_READ | NU_PROT_WRITE);
	if (!mem || !x->threads || xr_machine_init(mem, ms, &x->config, &x->m) != XR_OK)
		return NU_ENOMEM_;
	TheXlat = x;
	if (x->config.persist)
		nu_store_start();	/* read the boot set, trim the store to its budget (nu_store.h) */
	return 0;
}

static xr_thread *nu_xlat_handle(uint64_t h)
{
	struct nu_xlat *x = TheXlat;
	if (!x || h < 1 || h > NU_XLAT_THREADS || !x->used[h - 1])
		return 0;
	return &x->threads[h - 1];
}

int64_t nu_xlat_thread(uint64_t ctx, uint64_t guest_ctx)
{
	(void)ctx;
	struct nu_xlat *x = TheXlat;
	if (!x)
		return NU_ENOSYS;
	if (!guest_ctx || guest_ctx >= NU_LOW_TOP)
		return NU_EINVAL_;
	for (uint32_t i = 0; i < NU_XLAT_THREADS; i++) {
		uint8_t z = 0;
		if (!__atomic_compare_exchange_n(&x->used[i], &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
			continue;
		if (xr_thread_init(x->m, &x->threads[i], (xg_context *)guest_ctx) != XR_OK) {
			__atomic_store_n(&x->used[i], 0, __ATOMIC_RELEASE);
			return NU_EINVAL_;
		}
		return (int64_t)i + 1;
	}
	return NU_ENOMEM_;
}

/* NU_XLAT_STOP / NU_XLAT_FAULT | exc << 8 | addr << 32; a translator failure: -(0x1000 | kind << 8 | reason & 0xff) with the
 * full reason printed first */
int64_t nu_xlat_run(uint64_t ctx, uint64_t handle)
{
	(void)ctx;
	xr_thread *t = nu_xlat_handle(handle);
	if (!t)
		return NU_EINVAL_;
	xr_exit e = xr_run(TheXlat->m, t);
	switch (e.kind) {
	case XR_STOP:
		xr_clear_stop(t);
		return NU_XLAT_STOP;
	case XR_FAULT:
		return NU_XLAT_FAULT | (int64_t)(e.exc & 0xff) << 8 | (int64_t)((uint64_t)e.addr << 32);
	default:
		return -(int64_t)(0x1000u | (e.kind & 0xf) << 8 | (e.reason & 0xff));
	}
}

/* a fault signal: in translated code (thread `handle` is the current one) or a kernel write to a page we protected */
int64_t nu_xlat_signal(uint64_t ctx, uint64_t signo, uint64_t addr, uint64_t ucontext, uint64_t handle)
{
	(void)ctx;
	struct nu_xlat *x = TheXlat;
	if (!x || !ucontext || ucontext >= NU_LOW_TOP)
		return 0;
	xb_hostctx hc;
	if (xb_a64_hostctx_from_ucontext((const void *)ucontext, &hc) != 0)
		return 0;
	if (!xr_pc_in_cache(x->m, hc.pc))
		return xr_write_fault(x->m, (uint32_t)addr) == XR_WF_RETRY;
	xr_thread *t = nu_xlat_handle(handle);
	if (!t)
		return -1;
	xr_siginfo si = { .kind = signo == 11 ? XR_HSIG_SEGV : signo == 7 ? XR_HSIG_BUS : signo == 4 ? XR_HSIG_ILL : XR_HSIG_TRAP,
	                  .has_addr = signo == 11 || signo == 7, .fault_addr = addr };
	xr_sigaction a = xr_signal(x->m, t, &si, &hc);
	if (a == XR_SIG_RETRY || a == XR_SIG_FAULT) {
		xb_a64_hostctx_to_ucontext(&hc, (void *)ucontext);
		return 1;
	}
	return a == XR_SIG_NOT_MINE ? 0 : -1;		/* XR_SIG_BUG: the kernel dumps */
}

int64_t nu_xlat_invalidate(uint64_t ctx, uint64_t base, uint64_t size)
{
	(void)ctx;
	if (TheXlat && size)
		xr_invalidate(TheXlat->m, (uint32_t)base, (uint32_t)size);
	return 0;
}

int64_t nu_xlat_stop(uint64_t ctx, uint64_t handle)
{
	(void)ctx;
	xr_thread *t = nu_xlat_handle(handle);
	if (t)
		xr_request_stop(t);
	return 0;
}

int64_t nu_xlat_thread_free(uint64_t ctx, uint64_t handle)
{
	(void)ctx;
	xr_thread *t = nu_xlat_handle(handle);
	if (!t)
		return NU_EINVAL_;
	xr_thread_fini(TheXlat->m, t);
	__atomic_store_n(&TheXlat->used[handle - 1], 0, __ATOMIC_RELEASE);
	return 0;
}

int64_t nu_xlat_stats(uint64_t ctx, uint64_t out)
{
	(void)ctx;
	if (!TheXlat)
		return NU_ENOSYS;
	if (!out || out >= NU_LOW_TOP)
		return NU_EINVAL_;
	const xr_stats *s = xr_stats_of(TheXlat->m);
	struct nu_xlat_stats *o = (struct nu_xlat_stats *)out;
	uint64_t hz;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
	*o = (struct nu_xlat_stats){ .counter_hz = hz, .passes = s->passes, .lookups = s->lookups,
		.lookup_misses = s->lookup_misses, .translations = s->translations, .oneshots = s->oneshots,
		.guest_bytes = s->guest_bytes, .host_bytes = s->host_bytes, .translate_ticks = s->translate_ticks,
		.translate_max_ticks = s->translate_max_ticks, .drops = s->drops, .invalidates = s->invalidates,
		.write_faults = s->write_faults, .kernel_write_faults = s->kernel_write_faults,
		.volatile_pages = s->volatile_pages, .selfcheck_fails = s->selfcheck_fails, .guest_faults = s->guest_faults,
		.stops = s->stops, .cache_full = s->cache_full, .flushes = s->flushes, .cache_used = s->cache_used,
		.cache_high = s->cache_high, .live_blocks = s->live_blocks, .lockfree_hits = s->lockfree_hits, .links = s->links,
		.unlinks = s->unlinks, .ic_fills = s->ic_fills, .jtab_fills = s->jtab_fills, .link_exits = s->link_exits,
		.svc_exits = s->svc_exits, .retires = s->retires, .region_maps = s->region_maps,
		.region_reuses = s->region_reuses, .cache_held = s->cache_held, .unit_loads = s->unit_loads,
		.unit_load_bytes = s->unit_load_bytes, .unit_load_ticks = s->unit_load_ticks, .unit_misses = s->unit_misses,
		.unit_no_id = s->unit_no_id, .unit_rejects = s->unit_rejects, .unit_appends = s->unit_appends,
		.unit_append_bytes = s->unit_append_bytes, .unit_files = s->unit_files, .unit_bad_files = s->unit_bad_files,
		.unit_bad_records = s->unit_bad_records, .unit_write_errors = s->unit_write_errors, .unit_full = s->unit_full,
		.meta_rebuilds = s->meta_rebuilds, .meta_misses = s->meta_misses, .unlink_scans = s->unlink_scans,
		.reloc_blocks = s->reloc_blocks, .unit_reloc_loads = s->unit_reloc_loads, .unit_relocs = s->unit_relocs,
		.unit_reopens = s->unit_reopens, .unit_handle_closes = s->unit_handle_closes, .svc_fasts = s->svc_fasts,
		.ctrace_blocks = s->ctrace_blocks, .csel_insns = s->csel_insns, .emit_shrinks = s->emit_shrinks };
	const struct nu_store_counters *sc = nu_store_counters_of();
	o->store_budget = sc->budget; o->store_bytes = sc->bytes; o->store_evicted_files = sc->evicted_files;
	o->store_evicted_bytes = sc->evicted_bytes; o->store_refused = sc->refused; o->store_refused_bytes = sc->refused_bytes;
	o->flush_max_ticks = s->flush_max_ticks; o->unit_open_max_ticks = s->unit_open_max_ticks;
	o->unit_load_max_ticks = s->unit_load_max_ticks; o->unit_cut_tails = s->unit_cut_tails;
	o->region_leaves = s->region_leaves;
	o->protect_failures = s->protect_failures;
	o->flush_max_blocks_ticks = s->flush_max_blocks_ticks; o->flush_max_pages_ticks = s->flush_max_pages_ticks;
	o->flush_max_pick_ticks = s->flush_max_pick_ticks; o->flush_max_protect_calls = s->flush_max_protect_calls;
	o->flush_max_protect_pages = s->flush_max_protect_pages;
	o->store_scans = sc->scans; o->store_boot_units = sc->boot_units; o->store_protected = sc->protected_units;
	return 0;
}

/* write the persistent cache's buffered records (the kernel calls it periodically and before power-off) */
int64_t nu_xlat_flush(uint64_t ctx)
{
	(void)ctx;
	if (TheXlat) {
		xr_unit_flush(TheXlat->m);
		nu_store_tick();	/* the boot set, once the boot window is over */
	}
	return 0;
}

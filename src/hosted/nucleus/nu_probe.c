/* nu_probe.c: the M1 probe's steps 2-6 (nu_probe.h). Each step uses the same system calls and flags as the code it
 * stands for: the kernel's raw clone (rt/hrt.c hthread_on), its sigaction layout with its own restorer
 * (rt/a64/hrt_cpu.c), its interrupt signal (nkern/linux/lxhost.cpp: SIGUSR2 by tgkill), the translator's code memory
 * (nu_xlat.c h_map_code: anonymous RWX), its chaining store and I-cache flush (xlat/a64 xb_a64_flush_icache).
 * [inferred] The generated code here is a few hand-made instructions, not the translator's output: the translator itself
 * is checked by the boot that follows (its XLAT: lines). Original work for qembian. */
#include <stdint.h>
#include <stddef.h>
#include "nu_sys.h"
#include "nu_check.h"
#include "nu_probe.h"

#pragma GCC visibility push(hidden)

extern int64_t nu_clone_raw(uint64_t flags, void *stack, volatile int *ptid, uint64_t tls, volatile int *ctid,
                            int64_t (*fn)(void *), void *arg);	/* start-a64.S */
extern void nu_sig_restorer(void);					/* start-a64.S */
void xb_a64_flush_icache(void *code, uint64_t size);			/* xlat/a64: the translator's own */

/* ---- lines ---- */
static int ProbeFd = -1, ProbeEcho;

void nu_probe_set_fd(int fd, int echo) { ProbeFd = fd; ProbeEcho = echo; }
int nu_probe_on(void) { return ProbeFd >= 0 || ProbeEcho; }

static void pl_raw(struct nu_pline *l, const char *s)
{
	while (*s && l->n < sizeof l->b - 2) l->b[l->n++] = *s++;
}
static void pl_val(struct nu_pline *l, const char *s)
{
	if (!*s) { pl_raw(l, "-"); return; }
	for (; *s && l->n < sizeof l->b - 2; s++)
		l->b[l->n++] = (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') ? '_' : *s;
}
static void pl_num(struct nu_pline *l, uint64_t v, int hex)
{
	char t[24];
	int i = 0;
	if (hex) pl_raw(l, "0x");
	do { t[i++] = "0123456789abcdef"[hex ? (v & 15) : (v % 10)]; v = hex ? v >> 4 : v / 10; } while (v);
	while (i && l->n < sizeof l->b - 2) l->b[l->n++] = t[--i];
}
void nu_pl_begin(struct nu_pline *l, int step, const char *check, const char *status)
{
	l->n = 0;
	pl_raw(l, "PROBE ");
	pl_num(l, (uint64_t)step, 0);
	pl_raw(l, " ");
	pl_val(l, check);
	pl_raw(l, " ");
	pl_val(l, status);
}
void nu_pl_str(struct nu_pline *l, const char *key, const char *v) { pl_raw(l, " "); pl_raw(l, key); pl_raw(l, "="); pl_val(l, v); }
void nu_pl_dec(struct nu_pline *l, const char *key, uint64_t v) { pl_raw(l, " "); pl_raw(l, key); pl_raw(l, "="); pl_num(l, v, 0); }
void nu_pl_hex(struct nu_pline *l, const char *key, uint64_t v) { pl_raw(l, " "); pl_raw(l, key); pl_raw(l, "="); pl_num(l, v, 1); }
void nu_pl_end(struct nu_pline *l)
{
	l->b[l->n++] = '\n';
	if (ProbeFd >= 0) nu_sys(NU_SYS_write, ProbeFd, l->b, l->n, 0, 0, 0);
	if (ProbeEcho) nu_sys(NU_SYS_write, 2, l->b, l->n, 0, 0, 0);
}

static void line(int step, const char *check, const char *status)
{
	struct nu_pline l;
	nu_pl_begin(&l, step, check, status);
	nu_pl_end(&l);
}
static int fail(int step, const char *check, int code, const char *key, int64_t v)
{
	struct nu_pline l;
	nu_pl_begin(&l, step, check, "fail");
	nu_pl_str(&l, "code", nu_check_name(code));
	if (key) nu_pl_hex(&l, key, (uint64_t)v);
	nu_pl_end(&l);
	return code;
}

/* ---- step 2: /proc/self/maps below 4 GB ---- */
int nu_probe_maps(void)
{
	int fd = (int)nu_sys(NU_SYS_openat, NU_AT_FDCWD, "/proc/self/maps", 0, 0, 0, 0);
	if (fd < 0) {
		struct nu_pline l;
		nu_pl_begin(&l, 2, "maps", "info");
		nu_pl_dec(&l, "unreadable", (uint64_t)-fd);
		nu_pl_end(&l);
		return 0;
	}
	static char buf[4096], ln[400];
	uint32_t n = 0, low = 0, total = 0;
	for (;;) {
		int64_t got = nu_sys(NU_SYS_read, fd, buf, sizeof buf, 0, 0, 0);
		if (got <= 0) break;
		for (int64_t i = 0; i < got; i++) {
			char c = buf[i];
			if (c != '\n') { if (n < sizeof ln - 1) ln[n++] = c; continue; }
			ln[n] = 0;
			total++;
			/* the start address: hex up to '-'; below 4 GB means at most 8 digits */
			uint32_t d = 0;
			while (d < n && ln[d] != '-') d++;
			if (d && d <= 8) {
				struct nu_pline l;
				nu_pl_begin(&l, 2, "lowmap", "info");
				nu_pl_str(&l, "line", ln);
				nu_pl_end(&l);
				low++;
			}
			n = 0;
		}
	}
	nu_sys(NU_SYS_close, fd, 0, 0, 0, 0, 0);
	struct nu_pline l;
	nu_pl_begin(&l, 2, "maps", "info");
	nu_pl_dec(&l, "lines", total);
	nu_pl_dec(&l, "below_4g", low);
	nu_pl_end(&l);
	return (int)low;
}

/* ---- step 3: the user memfd in both views ---- */
int nu_probe_memfd(uint64_t ctx, nu_map_fn map, nu_unmap_fn unmap, uint64_t mirror, uint32_t a)
{
	if (!mirror) {
		struct nu_pline l;
		nu_pl_begin(&l, 3, "memfd", "info");
		nu_pl_str(&l, "skipped", "NUCLEUS_NOMIRROR");
		nu_pl_end(&l);
		return NU_CHECK_OK;
	}
	const uint64_t len = 0x2000;
	int64_t r = map(ctx, a, len, NU_PROT_READ | NU_PROT_WRITE | NU_PROT_EXEC,
	                NU_MAP_PRIVATE | NU_MAP_ANONYMOUS | NU_MAP_FIXED_NOREPLACE, -1, 0);
	if (r != (int64_t)a) {
		/* refused with exec, allowed without: the policy forbids executable shared memory */
		int64_t rw = map(ctx, a, len, NU_PROT_READ | NU_PROT_WRITE, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS | NU_MAP_FIXED_NOREPLACE,
		                 -1, 0);
		if (rw == (int64_t)a) unmap(ctx, a, len);
		return fail(3, "memfd", rw == (int64_t)a ? NU_CHECK_EXECMEM : NU_CHECK_MEMFD, "err", r);
	}
	volatile uint32_t *lo = (volatile uint32_t *)(uintptr_t)a, *hi = (volatile uint32_t *)(uintptr_t)(mirror + a);
	lo[0] = 0x5a17e0u;
	hi[0x1004 / 4] = 0x0c0ffeeu;
	int ok = hi[0] == 0x5a17e0u && lo[0x1004 / 4] == 0x0c0ffeeu;
	unmap(ctx, a, len);
	if (!ok)
		return fail(3, "memfd", NU_CHECK_MEMFD, "views", 0);
	struct nu_pline l;
	nu_pl_begin(&l, 3, "memfd", "ok");
	nu_pl_hex(&l, "addr", a);
	nu_pl_hex(&l, "view", mirror + a);
	nu_pl_end(&l);
	return NU_CHECK_OK;
}

/* ---- steps 4-6 ---- */
enum { F_VM = 0x100, F_FS = 0x200, F_FILES = 0x400, F_SIGHAND = 0x800, F_THREAD = 0x10000, F_SYSVSEM = 0x40000,
       F_SETTLS = 0x80000, F_PARENT_SETTID = 0x100000, F_CHILD_CLEARTID = 0x200000 };
enum { SIGSEGV_ = 11, SIGUSR2_ = 12, SA_SIGINFO_ = 4, SA_ONSTACK_ = 0x08000000, SA_RESTART_ = 0x10000000,
       SA_RESTORER_ = 0x04000000, FUTEX_WAIT_ = 0, FUTEX_WAKE_ = 1 };

struct k_sigaction { uint64_t handler, flags, restorer, mask; };
struct k_stack { uint64_t sp; int32_t flags, pad; uint64_t size; };
struct k_timespec { int64_t s, ns; };

static volatile int WCmd, WDone, WCtid, WTid, WAffinity, WCpu;
static volatile uint64_t WArg, WRes, WUsr2, SegvAddr, SegvCount, SegvPage;

static void futex_wait(volatile int *a, int v, int64_t ms)
{
	struct k_timespec t = { ms / 1000, (ms % 1000) * 1000000 };
	nu_sys(NU_SYS_futex, a, FUTEX_WAIT_, v, &t, 0, 0);
}
static void futex_wake(volatile int *a) { nu_sys(NU_SYS_futex, a, FUTEX_WAKE_, 0x7fffffff, 0, 0, 0); }

static int sigact(int sig, void (*h)(int, void *, void *), uint64_t extra)
{
	struct k_sigaction sa = { (uint64_t)h, SA_SIGINFO_ | SA_RESTORER_ | extra, (uint64_t)&nu_sig_restorer, 0 };
	if (!h) sa.flags = 0, sa.restorer = 0;		/* SIG_DFL */
	return (int)nu_sys(NU_SYS_rt_sigaction, sig, &sa, 0, 8, 0, 0);
}

static void on_segv(int sig, void *si, void *uc)
{
	(void)sig; (void)uc;
	SegvAddr = *(uint64_t *)((uint8_t *)si + 16);	/* siginfo_t.si_addr */
	SegvCount++;
	nu_sys(NU_SYS_mprotect, SegvPage, 4096, NU_PROT_READ | NU_PROT_WRITE, 0, 0, 0);	/* the retry succeeds */
}
static void on_usr2(int sig, void *si, void *uc)
{
	(void)sig; (void)si; (void)uc;
	WUsr2 = (uint64_t)nu_sys(NU_SYS_gettid, 0, 0, 0, 0, 0, 0);
}

static void *map_anon(uint64_t len, int prot)
{
	int64_t r = nu_sys(NU_SYS_mmap, 0, len, prot, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS, -1, 0);
	return r < 0 && r > -4096 ? 0 : (void *)r;
}

static int64_t worker(void *arg)
{
	(void)arg;
	WTid = (int)nu_sys(NU_SYS_gettid, 0, 0, 0, 0, 0, 0);
	uint64_t mask = 0;
	int64_t r = nu_sys(NU_SYS_sched_getaffinity, 0, sizeof mask, &mask, 0, 0, 0);
	if (r > 0 && mask) {
		int cpu = 0;
		while (!((mask >> cpu) & 1)) cpu++;
		uint64_t one = 1ull << cpu;
		WCpu = cpu;
		WAffinity = (int)nu_sys(NU_SYS_sched_setaffinity, 0, sizeof one, &one, 0, 0, 0);
	} else
		WAffinity = r < 0 ? (int)r : -1;
	void *alt = map_anon(0x10000, NU_PROT_READ | NU_PROT_WRITE);
	struct k_stack ss = { (uint64_t)alt, 0, 0, 0x10000 };
	if (alt) nu_sys(NU_SYS_sigaltstack, &ss, 0, 0, 0, 0, 0);
	__atomic_add_fetch(&WDone, 1, __ATOMIC_SEQ_CST);	/* started */
	futex_wake(&WDone);
	for (;;) {
		int c;
		while (!(c = __atomic_load_n(&WCmd, __ATOMIC_ACQUIRE)))
			futex_wait(&WCmd, 0, 1000);
		if (c == 1)
			WRes = ((uint64_t (*)(void))(uintptr_t)WArg)();
		else if (c == 2)
			WRes = WUsr2;
		__atomic_store_n(&WCmd, 0, __ATOMIC_RELEASE);
		__atomic_add_fetch(&WDone, 1, __ATOMIC_SEQ_CST);
		futex_wake(&WDone);
		if (c == 3) break;
	}
	struct k_stack off = { 0, 2 /* SS_DISABLE */, 0, 0 };
	nu_sys(NU_SYS_sigaltstack, &off, 0, 0, 0, 0, 0);
	if (alt) nu_sys(NU_SYS_munmap, alt, 0x10000, 0, 0, 0, 0);
	return 0;
}

/* wait until WDone passes d (2 s at most); 0 = done */
static int wait_done(int d)
{
	for (int i = 0; i < 20 && __atomic_load_n(&WDone, __ATOMIC_ACQUIRE) == d; i++)
		futex_wait(&WDone, d, 100);
	return __atomic_load_n(&WDone, __ATOMIC_ACQUIRE) == d ? -1 : 0;
}
static int ask(int c, uint64_t arg)
{
	int d = __atomic_load_n(&WDone, __ATOMIC_ACQUIRE);
	WArg = arg;
	__atomic_store_n(&WCmd, c, __ATOMIC_RELEASE);
	futex_wake(&WCmd);
	return wait_done(d);
}

static uint32_t a64_movz_w0(uint32_t imm) { return 0x52800000u | (imm & 0xffffu) << 5; }
static uint32_t a64_b(int64_t off) { return 0x14000000u | ((uint32_t)(off >> 2) & 0x03ffffffu); }
#define A64_RET 0xd65f03c0u

static int store_roundtrip(const char *store, const uint32_t *out, uint32_t n, uint32_t *in, const char **where)
{
	char path[300];
	uint32_t k = 0;
	int fd;
	if (store && *store) {
		for (const char *s = store; *s && k < 250; ) path[k++] = *s++;
		const char *f = "/probe-unit.tmp";
		while (*f) path[k++] = *f++;
		path[k] = 0;
		fd = (int)nu_sys(NU_SYS_openat, NU_AT_FDCWD, path, 01 | 0100 | 01000 | 02000000 /* WRONLY CREAT TRUNC CLOEXEC */,
		                 0600, 0, 0);
		*where = "store";
	} else {
		fd = (int)nu_sys(NU_SYS_memfd_create, "qembian-probe", 1, 0, 0, 0, 0);
		*where = "memfd";
	}
	if (fd < 0) return fd;
	int64_t w = nu_sys(NU_SYS_pwrite64, fd, out, n * 4, 0, 0, 0);
	if (store && *store) {
		nu_sys(NU_SYS_close, fd, 0, 0, 0, 0, 0);
		fd = (int)nu_sys(NU_SYS_openat, NU_AT_FDCWD, path, 02000000, 0, 0, 0);
		if (fd < 0) return fd;
	}
	int64_t r = nu_sys(NU_SYS_pread64, fd, in, n * 4, 0, 0, 0);
	nu_sys(NU_SYS_close, fd, 0, 0, 0, 0, 0);
	if (store && *store) nu_sys(NU_SYS_unlinkat, NU_AT_FDCWD, path, 0, 0, 0, 0);
	return w == (int64_t)(n * 4) && r == (int64_t)(n * 4) ? 0 : -5;
}

int nu_probe_runtime(const char *store, uint32_t fault_addr)
{
	struct nu_pline l;
	int code = NU_CHECK_OK;
	/* ---- step 4: the worker thread ---- */
	const uint64_t kstack = 0x40000;
	uint8_t *stack = map_anon(kstack, NU_PROT_READ | NU_PROT_WRITE);
	if (!stack) return fail(4, "thread", NU_CHECK_THREAD, "stack", 0);
	WCmd = 0; WDone = 0; WCtid = 0; WTid = 0;
	int64_t tid = nu_clone_raw(F_VM | F_FS | F_FILES | F_SIGHAND | F_THREAD | F_SYSVSEM | F_PARENT_SETTID |
	                           F_CHILD_CLEARTID | F_SETTLS, stack + kstack, &WCtid, 0, &WCtid, worker, 0);
	if (tid <= 0) return fail(4, "thread", NU_CHECK_THREAD, "clone", tid);
	if (wait_done(0)) return fail(4, "thread", NU_CHECK_THREAD, "start", tid);
	nu_pl_begin(&l, 4, "thread", "ok");
	nu_pl_dec(&l, "tid", (uint64_t)tid);
	nu_pl_end(&l);
	nu_pl_begin(&l, 4, "affinity", WAffinity == 0 ? "ok" : "info");
	if (WAffinity == 0) nu_pl_dec(&l, "cpu", (uint64_t)WCpu);
	else nu_pl_hex(&l, "err", (uint64_t)(int64_t)WAffinity);
	nu_pl_end(&l);
	if (ask(0x10, 0) == 0) {		/* an unknown command: answered without doing anything (a futex round trip) */
		line(4, "futex", "ok");
	} else {
		code = fail(4, "futex", NU_CHECK_THREAD, 0, 0);
		goto out;
	}

	/* ---- step 5: signals ---- */
	{
		void *alt = map_anon(0x10000, NU_PROT_READ | NU_PROT_WRITE);
		struct k_stack ss = { (uint64_t)alt, 0, 0, 0x10000 }, off = { 0, 2, 0, 0 };
		int64_t ar = alt ? nu_sys(NU_SYS_sigaltstack, &ss, 0, 0, 0, 0, 0) : -12;
		SegvPage = fault_addr & ~0xfffull;
		SegvAddr = 0; SegvCount = 0;
		int sr = sigact(SIGSEGV_, on_segv, SA_ONSTACK_);
		uint32_t v = 1;
		if (!ar && !sr) {
			register uint64_t p __asm__("x1") = fault_addr;
			register uint32_t x __asm__("w0");
			__asm__ volatile("ldr %w0, [%1]" : "=r"(x) : "r"(p) : "memory");
			v = x;
		}
		sigact(SIGSEGV_, 0, 0);
		nu_sys(NU_SYS_mprotect, SegvPage, 4096, NU_PROT_NONE, 0, 0, 0);
		nu_sys(NU_SYS_madvise, SegvPage, 4096, 4 /* DONTNEED */, 0, 0, 0);
		nu_sys(NU_SYS_sigaltstack, &off, 0, 0, 0, 0, 0);
		if (alt) nu_sys(NU_SYS_munmap, alt, 0x10000, 0, 0, 0, 0);
		if (ar || sr) { code = fail(5, "fault-signal", NU_CHECK_SIGNAL, ar ? "sigaltstack" : "sigaction", ar ? ar : sr); goto out; }
		if (SegvCount != 1 || SegvAddr != fault_addr || v != 0) {
			code = fail(5, "fault-signal", NU_CHECK_SIGNAL, "count", (int64_t)SegvCount);
			goto out;
		}
		nu_pl_begin(&l, 5, "fault-signal", "ok");
		nu_pl_hex(&l, "addr", SegvAddr);
		nu_pl_end(&l);

		WUsr2 = 0;
		int ur = sigact(SIGUSR2_, on_usr2, SA_RESTART_ | SA_ONSTACK_);
		int64_t pid = nu_sys(NU_SYS_getpid, 0, 0, 0, 0, 0, 0);
		int64_t kr = ur ? ur : nu_sys(NU_SYS_tgkill, pid, tid, SIGUSR2_, 0, 0, 0);
		int got = 0;
		for (int i = 0; !kr && i < 10 && !got; i++)
			got = ask(2, 0) == 0 && WRes == (uint64_t)tid;
		sigact(SIGUSR2_, 0, 0);
		if (!got) { code = fail(5, "thread-signal", NU_CHECK_SIGNAL, "err", kr); goto out; }
		line(5, "thread-signal", "ok");
	}

	/* ---- step 6: generated code ---- */
	{
		const uint64_t len = 0x10000;
		uint8_t *code_mem = map_anon(len, NU_PROT_READ | NU_PROT_WRITE | NU_PROT_EXEC);
		if (!code_mem) {
			void *rw = map_anon(len, NU_PROT_READ | NU_PROT_WRITE);
			if (rw) nu_sys(NU_SYS_munmap, rw, len, 0, 0, 0, 0);
			code = fail(6, "jit-map", rw ? NU_CHECK_EXECMEM : NU_CHECK_JIT, 0, 0);
			goto out;
		}
		uint32_t *A = (uint32_t *)code_mem, *B = (uint32_t *)(code_mem + 0x1000), *S = (uint32_t *)(code_mem + 0x8000);
		A[0] = a64_movz_w0(0x1234);
		A[1] = A64_RET;
		xb_a64_flush_icache(A, 8);
		uint64_t r1 = ((uint64_t (*)(void))(uintptr_t)A)();
		if ((uint32_t)r1 != 0x1234) { code = fail(6, "jit-run", NU_CHECK_JIT, "got", (int64_t)r1); goto unmap; }
		line(6, "jit-run", "ok");
		/* a "unit": one record of one branch to a shared stub, stored, loaded at another place and relocated */
		S[0] = a64_movz_w0(0x5678);
		S[1] = A64_RET;
		xb_a64_flush_icache(S, 8);
		uint32_t rec[2] = { a64_b(0), 0x8000 }, back[2] = { 0, 0 };	/* the branch, its target's offset in the cache */
		const char *where = "";
		int sr = store_roundtrip(store, rec, 2, back, &where);
		if (sr || back[0] != rec[0] || back[1] != rec[1]) {
			code = fail(6, "unit-store", store && *store ? NU_CHECK_STORE : NU_CHECK_JIT, "err", sr);
			goto unmap;
		}
		nu_pl_begin(&l, 6, "unit-store", "ok");
		nu_pl_str(&l, "via", where);
		nu_pl_end(&l);
		B[0] = a64_b((int64_t)(code_mem + back[1]) - (int64_t)(uintptr_t)B);	/* relocated */
		xb_a64_flush_icache(B, 4);
		/* chain A to B with one aligned store, as the translator links an exit */
		__atomic_store_n(&A[1], a64_b((int64_t)(uintptr_t)B - (int64_t)(uintptr_t)&A[1]), __ATOMIC_RELEASE);
		xb_a64_flush_icache(&A[1], 4);
		int ar = ask(1, (uint64_t)(uintptr_t)A);
		if (ar || (uint32_t)WRes != 0x5678) { code = fail(6, "jit-chain", NU_CHECK_JIT, "got", ar ? -1 : (int64_t)WRes); goto unmap; }
		line(6, "jit-chain", "ok");
unmap:
		nu_sys(NU_SYS_munmap, code_mem, len, 0, 0, 0, 0);
	}
out:
	ask(3, 0);
	for (int i = 0; i < 20 && __atomic_load_n(&WCtid, __ATOMIC_ACQUIRE); i++)
		futex_wait(&WCtid, (int)tid, 100);
	if (!__atomic_load_n(&WCtid, __ATOMIC_ACQUIRE))
		nu_sys(NU_SYS_munmap, stack, kstack, 0, 0, 0, 0);	/* a thread that did not end keeps its stack */
	return code;
}

/* xr_harness.c: the runtime's test program (hosted-arm64 P3a step 3; tests/xlat_rt_test.py). A static LP64 arm64 Linux
 * program (run under qemu-aarch64 on the PC), linked above 4 GB so that guest addresses (below 4 GB) are free. It gives
 * the runtime a libc xl_host (mmap/mprotect, a pthread mutex), plays the kernel (exec calls, a kernel copy into user
 * memory with the xr_write_fault path, a SIGSEGV handler that converts the signal frame with the a64 converter and calls
 * xr_signal), loads small ARM/Thumb programs assembled by the test and runs them with xr_run.
 *
 * Guest memory (guest rights / host protection):
 *   0x10000000 64 KB  RAM code   R W X        the program (.text)
 *   0x20000000 16 KB  ROM        R X CODE     (.rom), host read-only
 *   0x30000000 64 KB  data       R W          stack top 0x30010000; 0x30010000 up: unmapped
 *   0x31000000  4 KB  rodata     R            host read-only
 *   0x50000000  1 MB  wide data  R W          (hash-chain tests)
 * Exec calls (svc #n): 0 exit, 1 print r0, 2 r0 += 1000, 3 IMB [r2, r2 + r3), 4 kernel write of r3 to [r2],
 * 5 lifetime (see ex_lifetime), 6 xr_write_fault(r2) twice, 7 vanish (longjmp out of xr_run: a host thread that dies inside an exec call),
 * 8 xr_flush, 9 a loader write of r3 to [r2] in read-only code + xr_invalidate; speed round 3 (the exec fast path):
 * 10 divert to r2 | Thumb, 11 r0 += 1 + r4 = 0x44 + XG_CTX_DIRTY, 12 toggle cpsr.T (r15 kept), 13 print "dirty 0|1". Mode park (P3b): another thread runs while Main is parked (on_park_alarm, qadd_parked).
 * P4 (persistent units): XR_STORE=<dir> in the environment turns persistence on with a libc store over that directory.
 * Code identity: the RAM program [RAM, idlimit) is one RAM-loaded module (id = a hash of its bytes and address, after
 * the pokes; idfix=1: a constant id), the ROM one ROM module (romid); everything else has none. Keys: pokea/pokev (a
 * word written into the program before the identity is taken), warm=ADDR (another thread runs from ADDR to its exit
 * first: this run's blocks land elsewhere in the cache), nomap=1 (no store_map), build, ibits, ufiles, ubuf, rocode=1 (rocode=2: and ROM, XG_PAGE_ROM) (the
 * RAM program is a read-only code segment, as a loaded image on the phone: only such code is stored), uopen (the open
 * unit-file budget). P4b: rambase=ADDR maps the program at ADDR (the test links it there: the literal pools hold the
 * addresses the guest's loader would have written), reloc=1 makes it a relocatable module (fileid, dbase).
 * Usage: xr_harness MODE ram.bin rom.bin [key=hex ...]; prints "key value" lines. Original work for qembian. */
#define _GNU_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "xr.h"

static uint32_t Ram = 0x10000000u;	/* P4b key rambase=ADDR: the program is mapped (and linked) there instead */
#define RAM Ram
#define RAM_SIZE 0x10000u
#define ROM 0x20000000u
#define ROM_SIZE 0x4000u
#define DATA 0x30000000u
#define DATA_SIZE 0x10000u
#define RODATA 0x31000000u
#define RODATA_SIZE 0x1000u
#define WIDE 0x50000000u		/* 1 MB of data: pages whose numbers share a hash bucket (chain tests) */
#define WIDE_SIZE 0x100000u

static xr_machine *M;
/* speed round 2, key gbase=1: guest-base addressing. Every guest region is a memfd mapped at its address and again at
 * VIEW + address (4 GB aligned; the kernel range not, 64 KB reserved below and above), as the phone's nucleus does;
 * protection changes act on both views */
#define VIEW 0x2000000000ull
#define VIEW_GUARD 0x10000ull
static uint64_t GBase;
static int Mfd = -1;
static int vprotect(uint32_t a, uint32_t len, int prot)
{
	int r = mprotect((void *)(uintptr_t)a, len, prot);
	if (!r && GBase)
		r = mprotect((void *)(uintptr_t)(GBase + a), len, prot);
	return r;
}
static uint32_t RoCode;		/* P4 key rocode=1: the RAM program is a read-only code segment (guest R X CODE) */
static pthread_mutex_t Lock = PTHREAD_MUTEX_INITIALIZER;
static int LockHeld;
static unsigned long Protects, Restores;

/* ---- the libc xl_host ---- */
static uint32_t h_guest_page(void *u, uint32_t a)
{
	(void)u;
	if (a >= RAM && a < RAM + RAM_SIZE)
		return RoCode ? XG_PAGE_READ | XG_PAGE_EXEC | XG_PAGE_CODE | (RoCode > 1 ? XG_PAGE_ROM : 0u) :
		                XG_PAGE_READ | XG_PAGE_WRITE | XG_PAGE_EXEC;
	if (a >= ROM && a < ROM + ROM_SIZE)
		return XG_PAGE_READ | XG_PAGE_EXEC | XG_PAGE_CODE | XG_PAGE_ROM;
	if (a >= DATA && a < DATA + DATA_SIZE)
		return XG_PAGE_READ | XG_PAGE_WRITE | XG_PAGE_EXEC;
	if (a >= RODATA && a < RODATA + RODATA_SIZE)
		return XG_PAGE_READ | XG_PAGE_EXEC;
	if (a >= WIDE && a < WIDE + WIDE_SIZE)
		return XG_PAGE_READ | XG_PAGE_WRITE | XG_PAGE_EXEC;
	return 0;
}

/* review 2026-12-02, keys pfail=N / rfail=N: the Nth and later protect (write access away) / restore calls fail; mfail=1:
 * the failure comes after the low view changed (the mirror's mprotect fails: the nucleus's half-done case) */
static unsigned long PFail, RFail, MFail, PCalls, RCalls;
static int32_t h_protect(void *u, uint32_t a, uint32_t len, uint32_t writable)
{
	unsigned long n = writable ? ++RCalls : ++PCalls, lim = writable ? RFail : PFail;
	if (lim && n >= lim) {
		if (MFail && !writable)
			mprotect((void *)(uintptr_t)a, len, PROT_READ);	/* the low view only */
		return -1;
	}
	for (uint32_t off = 0; off < len; off += 4096) {
		uint32_t r = h_guest_page(u, a + off);
		int prot = (r & XG_PAGE_READ) ? PROT_READ : PROT_NONE;
		if (writable && (r & XG_PAGE_WRITE))
			prot |= PROT_WRITE;
		if (r && vprotect(a + off, 4096, prot) != 0)
			return -1;
	}
	if (writable)
		Restores++;
	else
		Protects++;
	return 0;
}

static void *h_map_code(void *u, uint64_t size)
{
	(void)u;
	void *p = mmap((void *)0x6000000000ull, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED || (uint64_t)(uintptr_t)p < (1ull << 32))
		return 0;
	return p;
}

static void h_unmap_code(void *u, void *p, uint64_t size)
{
	(void)u;
	munmap(p, size);
}

static void h_lock(void *u)
{
	(void)u;
	pthread_mutex_lock(&Lock);
	if (LockHeld++) {
		static const char msg[] = "xr_harness: the machine lock taken recursively\n";
		ssize_t n = write(2, msg, sizeof msg - 1);
		(void)n;
		_exit(6);
	}
}

static void h_unlock(void *u)
{
	(void)u;
	LockHeld--;
	pthread_mutex_unlock(&Lock);
}

static uint64_t h_counter(void *u)
{
	(void)u;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* ---- P4: code identity and the store ---- */
static uint32_t IdLimit, IdFix, NoMap;
/* P4b keys: reloc=1: the RAM program is a relocatable module (kind RAM, XL_CODE_RELOCATABLE) whose identity is its "file"
 * (fileid=, default 0x46494c45: unchanged whatever its base); its data at dbase= (default DATA), DATA_SIZE bytes */
static uint32_t Reloc, FileId = 0x46494c45u, DBase = DATA;
static uint32_t IdPage;		/* idpage=1: every 4 KB page of the program is a module of its own (many units) */
static long OpenNow, OpenMax;	/* store handles open now / at most (the unit_open_max budget) */
static uint64_t RamId[2], RomId = 0x524f4d0001ull;
static char StoreDir[512];
static unsigned long StoreOpens, StoreReads, StoreAppends, StoreMaps, IdCalls;

static int32_t h_code_identity(void *u, uint32_t a, xl_code_id *o)
{
	(void)u;
	IdCalls++;
	if (a >= RAM && a < IdLimit) {
		o->base = RAM;
		o->size = IdLimit - RAM;
		if (IdPage) {
			o->base = a & ~0xfffu;
			o->size = 0x1000u;
		}
		o->kind = XL_CODE_RAM;
		o->flags = Reloc ? XL_CODE_RELOCATABLE : 0;
		o->id[0] = Reloc ? 0x46494c454e414d45ull : RamId[0];	/* "FILENAME" */
		o->id[1] = (Reloc ? FileId : RamId[1]) ^ (IdPage ? (uint64_t)(o->base - RAM) << 32 : 0);
		o->data_base = Reloc ? DBase : 0;
		o->data_size = Reloc ? DATA_SIZE : 0;
		return 0;
	}
	if (a >= ROM && a < ROM + ROM_SIZE) {
		o->base = ROM;
		o->size = ROM_SIZE;
		o->kind = XL_CODE_ROM;
		o->flags = 0;
		o->id[0] = 0x524f4d494d414745ull;	/* "the ROM image" */
		o->id[1] = RomId;
		o->data_base = o->data_size = 0;
		return 0;
	}
	return -1;
}

static uint64_t fnv64(const uint8_t *p, uint32_t n, uint64_t h)
{
	for (uint32_t i = 0; i < n; i++)
		h = (h ^ p[i]) * 0x100000001b3ull;
	return h;
}

static int64_t h_store_open(void *u, const char *name, uint32_t flags)
{
	(void)u;
	if (strchr(name, '/'))
		return -EINVAL;
	char path[700];
	snprintf(path, sizeof path, "%s/%s", StoreDir, name);
	int fl = (flags & XL_STORE_WRITE) ? O_WRONLY | O_CREAT | O_APPEND | ((flags & XL_STORE_TRUNC) ? O_TRUNC : 0)
	                                  : O_RDONLY;
	int fd = open(path, fl | O_CLOEXEC, 0644);
	StoreOpens++;
	if (fd >= 0 && ++OpenNow > OpenMax)
		OpenMax = OpenNow;
	return fd < 0 ? -errno : fd;
}

static int64_t h_store_size(void *u, int64_t h)
{
	(void)u;
	struct stat st;
	return fstat((int)h, &st) ? -errno : (int64_t)st.st_size;
}

static int64_t h_store_read(void *u, int64_t h, uint64_t off, void *buf, uint32_t len)
{
	(void)u;
	StoreReads++;
	ssize_t n = pread((int)h, buf, len, (off_t)off);
	return n < 0 ? -errno : n;
}

static int64_t h_store_append(void *u, int64_t h, const void *buf, uint32_t len)
{
	(void)u;
	StoreAppends++;
	ssize_t n = write((int)h, buf, len);
	return n < 0 ? -errno : n;
}

static void h_store_close(void *u, int64_t h)
{
	(void)u;
	OpenNow--;
	close((int)h);
}

static int64_t h_store_cut(void *u, int64_t h, uint64_t len)
{
	(void)u;
	return ftruncate((int)h, (off_t)len) ? -errno : 0;
}

static const void *h_store_map(void *u, int64_t h, uint64_t *size)
{
	(void)u;
	if (NoMap)
		return 0;
	struct stat st;
	if (fstat((int)h, &st) || st.st_size <= 0)
		return 0;
	void *p = mmap((void *)0x6800000000ull, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, (int)h, 0);
	if (p == MAP_FAILED)
		return 0;
	StoreMaps++;
	*size = (uint64_t)st.st_size;
	return p;
}

static xl_host Host = { 0, h_guest_page, h_protect, h_map_code, h_unmap_code, h_lock, h_unlock, h_counter, 0,
                        h_code_identity, h_store_open, h_store_size, h_store_read, h_store_append, h_store_close,
                        h_store_map, h_store_cut };

/* ---- threads of the test ---- */
typedef struct run {
	xr_thread t __attribute__((aligned(64)));
	xg_context ctx;
	int exited;
	jmp_buf vanish;
} run;

static run Main, Second;
static run *Cur;		/* the run whose guest code is executing (exec and signals) */
static uint32_t Filler;

static void say(const char *s)
{
	ssize_t n = write(2, s, strlen(s));
	(void)n;
}

/* ---- the kernel copy (exec 4): a write into user memory as the kernel's IPC copy does it ---- */
static volatile int KernelCopy;
static sigjmp_buf KJmp;
static unsigned long KernelRetries;

/* ---- signals ---- */
static unsigned long SigRetry, SigFault, ConvChecks, ConvBad, EsrSeen;

static void check_converter(const ucontext_t *uc, const xb_hostctx *hc)
{
	const mcontext_t *mc = &uc->uc_mcontext;
	int bad = 0;
	for (int i = 0; i < 31; i++)
		bad |= hc->x[i] != mc->regs[i];
	bad |= hc->sp != mc->sp || hc->pc != mc->pc || hc->pstate != mc->pstate;
	for (uint32_t off = 0; off + sizeof(struct _aarch64_ctx) <= sizeof mc->__reserved;) {
		const struct _aarch64_ctx *h = (const struct _aarch64_ctx *)(const void *)&mc->__reserved[off];
		if (h->magic == 0 || h->size == 0)
			break;
		if (h->magic == FPSIMD_MAGIC) {
			const struct fpsimd_context *f = (const struct fpsimd_context *)h;
			for (int i = 0; i < 32; i++)
				bad |= hc->vlo[i] != (uint64_t)f->vregs[i] || hc->vhi[i] != (uint64_t)(f->vregs[i] >> 64);
		}
		off += h->size;
	}
	/* round trip: writing the same context back changes no byte of the frame */
	static ucontext_t copy;
	memcpy(&copy, uc, sizeof copy);
	xb_a64_hostctx_to_ucontext(hc, &copy);
	bad |= memcmp(&copy, uc, sizeof copy) != 0;
	/* and a changed context lands where glibc reads it */
	xb_hostctx h2 = *hc;
	h2.x[5] ^= 0x5555;
	h2.pc += 4;
	h2.vhi[9] ^= 1;
	xb_a64_hostctx_to_ucontext(&h2, &copy);
	bad |= copy.uc_mcontext.regs[5] != (hc->x[5] ^ 0x5555) || copy.uc_mcontext.pc != hc->pc + 4;
	xb_hostctx h3;
	bad |= xb_a64_hostctx_from_ucontext(&copy, &h3) != 0 || h3.vhi[9] != (hc->vhi[9] ^ 1);
	if (xb_a64_ucontext_esr(uc))
		EsrSeen++;
	ConvChecks++;
	if (bad)
		ConvBad++;
}

static void on_fault(int sig, siginfo_t *si, void *uv)
{
	ucontext_t *uc = uv;
	if (M && xr_pc_in_cache(M, uc->uc_mcontext.pc)) {
		xb_hostctx hc;
		if (xb_a64_hostctx_from_ucontext(uv, &hc) != 0) {
			say("xr_harness: no fpsimd record in the signal frame\n");
			_exit(5);
		}
		check_converter(uc, &hc);
		xr_siginfo s = { sig == SIGBUS ? XR_HSIG_BUS : XR_HSIG_SEGV, 1, (uint64_t)(uintptr_t)si->si_addr };
		if (xb_a64_ucontext_fault_address(uv) != s.fault_addr)
			ConvBad++;
		xr_sigaction a = xr_signal(M, &Cur->t, &s, &hc);
		if (a == XR_SIG_RETRY)
			SigRetry++;
		else if (a == XR_SIG_FAULT)
			SigFault++;
		else {
			say(a == XR_SIG_BUG ? "xr_harness: xr_signal says BUG\n" : "xr_harness: xr_signal says NOT_MINE\n");
			_exit(5);
		}
		xb_a64_hostctx_to_ucontext(&hc, uv);
		return;
	}
	if (KernelCopy) {
		if (xr_write_fault(M, (uint32_t)(uintptr_t)si->si_addr) == XR_WF_RETRY) {
			KernelRetries++;
			return;		/* the kernel's write runs again */
		}
		siglongjmp(KJmp, 1);
	}
	say("xr_harness: a fault outside translated code\n");
	_exit(3);
}

static void on_alarm(int sig)
{
	(void)sig;
	if (Cur)
		xr_request_stop(&Cur->t);
}

/* ---- P3b "park": another thread runs while Main is parked (a diversion: the kernel's preemption runs kernel code on
 * the parked thread's host stack, and other nanothreads run meanwhile) ----
 * Act (key act): 1 invalidate Main's code page; 2 xr_flush; 8 rewrite the word at pw with pv and invalidate it (the
 * loader); 4 run the filler on Second (cache full: regions retired,
 * reused or mapped while Main holds its epoch). Intrusions happen while Main is inside xr_run but not holding the lock,
 * at most ParkMax of them, and (key wait=1) only after Main announced a newer epoch than at the last one. */
static uint32_t ParkAct, ParkMax, ParkCount, ParkWait, ParkInCode, ParkInHelper, ParkPokeA, ParkPokeV;
static uint64_t ParkLastEpoch;
static uint32_t MainPage;
static int Intruding;

static void print_exit(const char *who, const xr_exit *x, const xg_context *c);

static void intrude(int in_helper)
{
	if (Intruding || ParkCount >= ParkMax)
		return;
	Intruding = 1;
	ParkCount++;
	ParkLastEpoch = Main.t.epoch;
	if (ParkAct & 1)
		xr_invalidate(M, MainPage, 0x1000);
	if (ParkAct & 2)
		xr_flush(M);
	if (ParkAct & 8) {	/* the loader rewrites a word (key pw) with pv and invalidates it (speed round 2: a dropped
				   block whose bytes changed while Main is still inside it) */
		uintptr_t pg = (uintptr_t)ParkPokeA & ~(uintptr_t)4095;
		vprotect((uint32_t)pg, 4096, PROT_READ | PROT_WRITE);
		*(volatile uint32_t *)(uintptr_t)ParkPokeA = ParkPokeV;
		vprotect((uint32_t)pg, 4096, RoCode ? PROT_READ : PROT_READ | PROT_WRITE);
		xr_invalidate(M, ParkPokeA, 4);
	}
	if ((ParkAct & 4) && Filler) {
		memset(&Second.ctx, 0, sizeof Second.ctx);
		Second.ctx.r[15] = Filler;
		Second.ctx.r[13] = DATA + 0x8000;
		Second.ctx.cpsr = XG_CPSR_USER;
		Second.exited = 0;
		xr_thread_init(M, &Second.t, &Second.ctx);
		run *saved = Cur;
		Cur = &Second;
		xr_exit x = xr_run(M, &Second.t);
		Cur = saved;
		if (!(x.kind == XR_STOP && Second.exited))
			print_exit("park_second", &x, &Second.ctx);
		xr_thread_fini(M, &Second.t);
	}
	if (in_helper)
		ParkInHelper++;
	Intruding = 0;
}

static void on_park_alarm(int sig, siginfo_t *si, void *uv)
{
	(void)sig;
	(void)si;
	ucontext_t *uc = uv;
	if (!(Main.t.rt_flags & XR_TF_IN_RUN) || (Main.t.rt_flags & XR_TF_IN_RT) || Cur != &Main)
		return;
	if (ParkWait && Main.t.epoch == ParkLastEpoch)
		return;
	/* XR_TF_IN_RT is set just after the lock is taken: a diversion in between must not take it again (the README's
	 * doubt about the flag's window; the nucleus's lock has to refuse diversions itself) */
	if (pthread_mutex_trylock(&Lock) != 0)
		return;
	pthread_mutex_unlock(&Lock);
	if (xr_pc_in_cache(M, uc->uc_mcontext.pc))
		ParkInCode++;
	intrude(0);
}

/* a helper that lets another thread run while Main is inside it (exact: deterministic, unlike the timer) */
typedef uint64_t (*helper_fn)(uint64_t, uint64_t, uint64_t, uint32_t *);
static const void *Helpers[XB_A64_NHELPERS];
static uint64_t qadd_parked(uint64_t a, uint64_t b, uint64_t c, uint32_t *aux)
{
	intrude(1);
	return ((helper_fn)xb_a64_helpers[XI_H_QADD])(a, b, c, aux);
}

/* ---- exec ---- */
static run *run_of(xg_context *ctx)
{
	return ctx == &Second.ctx ? &Second : &Main;
}

static uint32_t checksum(const uint8_t *p, uint32_t n)
{
	uint32_t h = 2166136261u;
	for (uint32_t i = 0; i < n; i++)
		h = (h ^ p[i]) * 16777619u;
	return h;
}

static void print_exit(const char *who, const xr_exit *x, const xg_context *c);

/* exec 5: the calling thread is inside a block whose page we invalidate, then the cache is flushed and filled by a
 * second thread running the filler program; the block we return into must still be intact */
static void ex_lifetime(xg_context *ctx)
{
	run *self = run_of(ctx);
	xr_blockinfo bi;
	if (!xr_thread_block(M, &self->t, &bi)) {
		printf("life_noblock 1\n");
		return;
	}
	uint32_t sum = checksum(bi.code, bi.code_size);
	uint64_t flushes = xr_stats_of(M)->flushes;
	xr_invalidate(M, bi.guest_pc & ~0xfffu, 0x1000);
	xr_blockinfo bi2;
	xr_thread_block(M, &self->t, &bi2);
	printf("life_dead %u\n", bi2.dead);
	xr_flush(M);
	/* the second thread fills the cache */
	memset(&Second.ctx, 0, sizeof Second.ctx);
	Second.ctx.r[15] = Filler;
	Second.ctx.r[13] = DATA + 0x8000;
	Second.ctx.cpsr = XG_CPSR_USER;
	Second.exited = 0;
	xr_thread_init(M, &Second.t, &Second.ctx);
	run *saved = Cur;
	Cur = &Second;
	xr_exit x = xr_run(M, &Second.t);
	Cur = saved;
	print_exit("second", &x, &Second.ctx);
	xr_thread_fini(M, &Second.t);
	printf("life_flushes %lu\n", (unsigned long)(xr_stats_of(M)->flushes - flushes));
	printf("life_intact %d\n", checksum(bi.code, bi.code_size) == sum);
	printf("life_skips %lu\n", (unsigned long)xr_stats_of(M)->pinned_skips);
}

static void exec_fn(xg_context *ctx, uint32_t n)
{
	run *r = run_of(ctx);
	switch (n) {
	case 0:
		r->exited = 1;
		xr_request_stop(&r->t);
		break;
	case 1:
		printf("out %08x\n", ctx->r[0]);
		break;
	case 2:
		ctx->r[0] += 1000;
		break;
	case 3:
		xr_invalidate(M, ctx->r[2], ctx->r[3]);
		break;
	case 4:
		if (sigsetjmp(KJmp, 1) == 0) {
			KernelCopy = 1;
			*(volatile uint32_t *)(uintptr_t)ctx->r[2] = ctx->r[3];
			KernelCopy = 0;
		} else {
			KernelCopy = 0;
			printf("kernel_fault %08x\n", ctx->r[2]);
		}
		break;
	case 5:
		ex_lifetime(ctx);
		break;
	case 6: {	/* two writers' fault handlers ask about r2 one after the other (the second one's is stale) */
		uint32_t a = xr_write_fault(M, ctx->r[2]);
		uint32_t b = xr_write_fault(M, ctx->r[2]);
		printf("wf %08x %u %u\n", ctx->r[2], a, b);
		break;
	}
	case 7:
		longjmp(r->vanish, 1);
	case 8:
		xr_flush(M);
		break;
	case 9: {	/* the loader rewrites a word of read-only code (r3 to [r2]) and invalidates it, as a module reload */
		uintptr_t pg = (uintptr_t)ctx->r[2] & ~(uintptr_t)4095;
		vprotect((uint32_t)pg, 4096, PROT_READ | PROT_WRITE);
		*(volatile uint32_t *)(uintptr_t)ctx->r[2] = ctx->r[3];
		vprotect((uint32_t)pg, 4096, PROT_READ);
		xr_invalidate(M, ctx->r[2], 4);
		break;
	}
	case 10:	/* speed round 3: a diversion (an exception handler entered, a SetContext): continue at r2 | Thumb */
		ctx->r[15] = ctx->r[2] & ~1u;
		ctx->cpsr = (ctx->cpsr & ~(uint32_t)XG_CPSR_T) | ((ctx->r[2] & 1u) ? (uint32_t)XG_CPSR_T : 0u);
		break;
	case 11:	/* speed round 3: the kernel changed the context and marks it (XG_CTX_DIRTY): r0 += 1, r4 = 0x44 */
		ctx->r[0] += 1;
		ctx->r[4] = 0x44;
		ctx->flags |= XG_CTX_DIRTY;
		break;
	case 12:	/* speed round 3: the state flips, the address stays (r15 unchanged, T toggled) */
		ctx->cpsr ^= XG_CPSR_T;
		break;
	case 13:	/* speed round 3: print whether the context is still marked dirty (the dispatcher clears it) */
		printf("dirty %u\n", (ctx->flags & XG_CTX_DIRTY) ? 1u : 0u);
		break;
	default:
		printf("exec_unknown %u\n", n);
	}
	fflush(stdout);
}

/* ---- set-up ---- */
static void map_guest(uint32_t a, uint32_t size, int prot)
{
	(void)prot;
	if (GBase) {
		if (mmap((void *)(uintptr_t)a, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, Mfd, a) !=
		    (void *)(uintptr_t)a ||
		    mmap((void *)(uintptr_t)(GBase + a), size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, Mfd, a) !=
		    (void *)(uintptr_t)(GBase + a)) {
			perror("mmap guest (view)");
			exit(2);
		}
		return;
	}
	if (mmap((void *)(uintptr_t)a, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) !=
	    (void *)(uintptr_t)a) {
		perror("mmap guest");
		exit(2);
	}
}

static void load(const char *path, uint32_t a, uint32_t max)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		perror(path);
		exit(2);
	}
	size_t n = fread((void *)(uintptr_t)a, 1, max, f);
	(void)n;
	fclose(f);
}

static const char *const StatNames[] = {
	"passes", "lookups", "lookup_misses", "translations", "oneshots", "guest_bytes", "host_bytes", "drops",
	"invalidates", "write_faults", "kernel_write_faults", "stale_write_faults", "volatile_pages", "selfcheck_fails",
	"guest_faults", "signal_faults", "stops", "cache_full", "flushes", "pinned_skips", "cache_used", "cache_high",
	"live_blocks", "translate_ticks", "translate_max_ticks", "lockfree_hits", "links", "unlinks", "ic_fills",
	"jtab_fills", "link_exits", "svc_exits", "retires", "region_maps", "region_reuses", "cache_held",
	"unit_loads", "unit_load_bytes", "unit_load_ticks", "unit_misses", "unit_no_id", "unit_rejects", "unit_appends",
	"unit_append_bytes", "unit_files", "unit_bad_files", "unit_bad_records", "unit_write_errors", "unit_full",
	"literal_blocks", "rechecks", "meta_rebuilds", "meta_misses", "unlink_scans",
	"unlink_sites_visited", "reloc_blocks", "unit_reloc_loads", "unit_relocs", "unit_reopens", "unit_handle_closes",
	"svc_fasts", "ctrace_blocks", "csel_insns", "emit_shrinks",
	"flush_max_ticks", "unit_open_max_ticks", "unit_load_max_ticks", "unit_cut_tails", "region_leaves", "protect_failures",
	"flush_max_blocks_ticks", "flush_max_pages_ticks", "flush_max_pick_ticks", "flush_max_protect_calls",
	"flush_max_protect_pages"
};
_Static_assert(sizeof StatNames / sizeof StatNames[0] == sizeof(xr_stats) / 8, "stat names");

static void print_exit(const char *who, const xr_exit *x, const xg_context *c)
{
	static const char *const K[] = { "stop", "fault", "unsupported", "error" };
	printf("%s_exit %s %u %08x %u\n", who, x->kind < 4 ? K[x->kind] : "?", x->exc, x->addr, x->reason);
	printf("%s_regs", who);
	for (int i = 0; i < 16; i++)
		printf(" %08x", c->r[i]);
	printf(" %08x\n", c->cpsr);
	fflush(stdout);
}

/* keys efail/efst: a back end that refuses blocks over EFail instructions (counted in EFailN) */
static uint32_t EFail, EFailSt;
static unsigned long EFailN;
static xb_status emit_refusing(const xi_block *b, xb_out *out, const xb_work *w)
{
	if (b->ninsns > EFail) {
		EFailN++;
		return (xb_status)EFailSt;
	}
	return xb_a64_emit_block(b, out, w);
}

static uint32_t Keys[8];
static uint32_t key(const char *name, int argc, char **argv, uint32_t dflt)
{
	size_t l = strlen(name);
	for (int i = 4; i < argc; i++)
		if (!strncmp(argv[i], name, l) && argv[i][l] == '=')
			return (uint32_t)strtoul(argv[i] + l + 1, 0, 16);
	return dflt;
}

static void *fini_thread(void *p)
{
	xr_thread_fini(M, p);
	return 0;
}

int main(int argc, char **argv)
{
	(void)Keys;
	if (argc >= 2 && !strcmp(argv[1], "layout")) {
		/* the converter's constants against glibc's ucontext_t */
		printf("uc_mcontext %zu %u\n", offsetof(ucontext_t, uc_mcontext), XB_A64_UC_MCONTEXT);
		printf("regs %zu sp %zu pc %zu pstate %zu reserved %zu\n", offsetof(mcontext_t, regs), offsetof(mcontext_t, sp),
		       offsetof(mcontext_t, pc), offsetof(mcontext_t, pstate), offsetof(mcontext_t, __reserved));
		printf("fpsimd vregs %zu magic %x\n", offsetof(struct fpsimd_context, vregs), FPSIMD_MAGIC);
		return 0;
	}
	if (argc < 4) {
		fprintf(stderr, "usage: xr_harness MODE ram.bin rom.bin [key=hex ...]\n");
		return 2;
	}
	const char *mode = argv[1];
	if (key("gbase", argc, argv, 0)) {
		GBase = VIEW;
		Mfd = memfd_create("xr-guest", MFD_CLOEXEC);
		if (Mfd < 0 || ftruncate(Mfd, 0x100000000ll) != 0 ||
		    mmap((void *)(uintptr_t)(VIEW - VIEW_GUARD), 0x100000000ull + 2 * VIEW_GUARD, PROT_NONE,
		         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != (void *)(uintptr_t)(VIEW - VIEW_GUARD)) {
			perror("guest view");
			return 2;
		}
	}
	Ram = key("rambase", argc, argv, Ram);
	map_guest(RAM, RAM_SIZE, 0);
	map_guest(ROM, ROM_SIZE, 0);
	map_guest(DATA, DATA_SIZE, 0);
	map_guest(RODATA, RODATA_SIZE, 0);
	map_guest(WIDE, WIDE_SIZE, 0);
	load(argv[2], RAM, RAM_SIZE);
	load(argv[3], ROM, ROM_SIZE);
	/* P4: pokes change the program before its identity is taken (a new build of the module) */
	if (key("pokea", argc, argv, 0))
		*(volatile uint32_t *)(uintptr_t)key("pokea", argc, argv, 0) = key("pokev", argc, argv, 0);
	IdLimit = key("idlimit", argc, argv, RAM + RAM_SIZE);
	IdFix = key("idfix", argc, argv, 0);
	NoMap = key("nomap", argc, argv, 0);
	Reloc = key("reloc", argc, argv, 0);
	FileId = key("fileid", argc, argv, FileId);
	DBase = key("dbase", argc, argv, DBase);
	IdPage = key("idpage", argc, argv, 0);
	RomId = key("romid", argc, argv, (uint32_t)RomId);
	RamId[0] = IdFix ? 0x1111 : fnv64((const uint8_t *)(uintptr_t)RAM, IdLimit - RAM, 0xcbf29ce484222325ull);
	RamId[1] = IdFix ? RAM : fnv64((const uint8_t *)(uintptr_t)RAM, IdLimit - RAM, 0x84222325cbf29ce4ull) ^ RAM;
	vprotect(ROM, ROM_SIZE, PROT_READ);
	RoCode = key("rocode", argc, argv, 0);
	PFail = key("pfail", argc, argv, 0);
	RFail = key("rfail", argc, argv, 0);
	MFail = key("mfail", argc, argv, 0);
	if (RoCode)
		vprotect(RAM, RAM_SIZE, PROT_READ);
	vprotect(RODATA, RODATA_SIZE, PROT_READ);

	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_fault;
	sa.sa_flags = SA_SIGINFO | SA_NODEFER;
	sigaction(SIGSEGV, &sa, 0);
	sigaction(SIGBUS, &sa, 0);
	signal(SIGALRM, on_alarm);

	/* cver=N: the back end as an emitter of another code version would announce itself (units of other versions) */
	static xb_backend be;
	be = xb_a64_backend;
	/* keys efail=N efst=S (bug 2026-12-02): the back end refuses every block of more than N guest instructions (N = 0:
	 * every block; efail absent: none) with xb_status S (default XB_TOO_MANY_TEMPS): rt must lift it again smaller */
	if (key("efail", argc, argv, 0xffffffffu) != 0xffffffffu) {
		EFail = key("efail", argc, argv, 0);
		EFailSt = key("efst", argc, argv, XB_TOO_MANY_TEMPS);
		be.emit_block = emit_refusing;
	}
	be.code_version = key("cver", argc, argv, be.code_version);
	xr_config cfg = { &Host, &be, (void *)exec_fn, key("cache", argc, argv, 1u << 20), key("shift", argc, argv, 12),
	                  key("hash", argc, argv, 0), key("insns", argc, argv, 0), key("vol", argc, argv, 0),
	                  key("opts", argc, argv, 0), key("regions", argc, argv, 0), 0, 0, 0, 0, 0, 0, 0, 0 };
	const char *store = getenv("XR_STORE");
	if (store && *store) {
		snprintf(StoreDir, sizeof StoreDir, "%s", store);
		cfg.persist = 1;
		cfg.unit_build_id = key("build", argc, argv, 0);
		cfg.unit_index_bits = key("ibits", argc, argv, 0);
		cfg.unit_max_files = key("ufiles", argc, argv, 0);
		cfg.unit_buffer_bytes = key("ubuf", argc, argv, 0);
		cfg.unit_open_max = key("uopen", argc, argv, 0);
	}
	cfg.guest_base = GBase;
	uint64_t need = xr_machine_size(&cfg);
	void *mem = aligned_alloc(64, (need + 63) & ~63ull);
	xr_status st = xr_machine_init(mem, need, &cfg, &M);
	if (st != XR_OK) {
		printf("init_failed %d\n", st);
		return 1;
	}
	printf("machine_bytes %lu\n", (unsigned long)need);
	Filler = key("filler", argc, argv, 0);

	memset(&Main.ctx, 0, sizeof Main.ctx);
	Main.ctx.r[15] = key("entry", argc, argv, RAM);
	Main.ctx.r[13] = DATA + DATA_SIZE;
	Main.ctx.r[3] = 0x33;
	Main.ctx.cpsr = XG_CPSR_USER | (key("thumb", argc, argv, 0) ? XG_CPSR_T : 0);
	xr_thread_init(M, &Main.t, &Main.ctx);
	Cur = &Main;
	int rc = 0;
	if (key("warm", argc, argv, 0)) {	/* P4: another thread's code first: Main's blocks land elsewhere in the cache */
		memset(&Second.ctx, 0, sizeof Second.ctx);
		Second.ctx.r[15] = key("warm", argc, argv, 0);
		Second.ctx.r[13] = DATA + 0x8000;
		Second.ctx.cpsr = XG_CPSR_USER;
		xr_thread_init(M, &Second.t, &Second.ctx);
		Cur = &Second;
		xr_exit x = xr_run(M, &Second.t);
		if (!(x.kind == XR_STOP && Second.exited))
			print_exit("warm", &x, &Second.ctx);
		xr_thread_fini(M, &Second.t);
		Cur = &Main;
	}

	if (!strcmp(mode, "run") || !strcmp(mode, "faults")) {
		/* run to the exit; "faults": a guest fault is reported and skipped (the kernel's handler) */
		for (int i = 0; i < 64; i++) {
			xr_exit x = xr_run(M, &Main.t);
			if (x.kind == XR_STOP && Main.exited)
				break;
			print_exit("main", &x, &Main.ctx);
			if (x.kind != XR_FAULT || strcmp(mode, "faults"))
				break;
			Main.ctx.r[15] += (Main.ctx.cpsr & XG_CPSR_T) ? 2 : 4;
		}
		printf("exited %d\n", Main.exited);
	} else if (!strcmp(mode, "stop")) {
		/* a stop requested before running: no block runs */
		xr_request_stop(&Main.t);
		uint64_t passes = xr_stats_of(M)->passes;
		xr_exit x = xr_run(M, &Main.t);
		printf("early_stop %d %lu %08x\n", x.kind == XR_STOP, (unsigned long)(xr_stats_of(M)->passes - passes),
		       Main.ctx.r[15]);
		xr_clear_stop(&Main.t);
		uint32_t last = 0;
		for (int round = 0; round < 3; round++) {
			struct itimerval it = { { 0, 0 }, { 0, 20000 } };
			setitimer(ITIMER_REAL, &it, 0);
			x = xr_run(M, &Main.t);
			print_exit("stop", &x, &Main.ctx);
			printf("stop_more %d\n", Main.ctx.r[0] > last);
			last = Main.ctx.r[0];
			xr_clear_stop(&Main.t);
		}
		Main.ctx.r[15] = key("exit", argc, argv, 0);
		x = xr_run(M, &Main.t);
		printf("exited %d\n", Main.exited);
	} else if (!strcmp(mode, "park")) {
		ParkAct = key("act", argc, argv, 1);
		ParkMax = key("n", argc, argv, 20);
		ParkWait = key("wait", argc, argv, 0);
		ParkPokeA = key("pw", argc, argv, 0);
		ParkPokeV = key("pv", argc, argv, 0);
		MainPage = key("page", argc, argv, RAM);
		if (key("helper", argc, argv, 0)) {
			for (uint32_t i = 0; i < XB_A64_NHELPERS; i++)
				Helpers[i] = xb_a64_helpers[i];
			Helpers[XI_H_QADD] = (const void *)qadd_parked;
			Main.t.helpers = Helpers;
		} else {
			struct sigaction pa;
			memset(&pa, 0, sizeof pa);
			pa.sa_sigaction = on_park_alarm;
			pa.sa_flags = SA_SIGINFO | SA_RESTART;
			sigaction(SIGALRM, &pa, 0);
			struct itimerval it = { { 0, 300 }, { 0, 300 } };
			setitimer(ITIMER_REAL, &it, 0);
		}
		for (int i = 0; i < 64; i++) {
			xr_exit x = xr_run(M, &Main.t);
			if (x.kind == XR_STOP && Main.exited)
				break;
			print_exit("main", &x, &Main.ctx);
			break;
		}
		struct itimerval off = { { 0, 0 }, { 0, 0 } };
		setitimer(ITIMER_REAL, &off, 0);
		printf("park_count %u\npark_in_code %u\npark_in_helper %u\n", ParkCount, ParkInCode, ParkInHelper);
		printf("exited %d\n", Main.exited);
	} else if (!strcmp(mode, "vanish")) {
		/* a second thread dies inside an exec call; another host thread unregisters it */
		memset(&Second.ctx, 0, sizeof Second.ctx);
		Second.ctx.r[15] = key("second", argc, argv, 0);
		Second.ctx.r[13] = DATA + 0x8000;
		Second.ctx.cpsr = XG_CPSR_USER;
		xr_thread_init(M, &Second.t, &Second.ctx);
		Cur = &Second;
		if (!setjmp(Second.vanish))
			xr_run(M, &Second.t);
		Cur = &Main;
		xr_blockinfo bi;
		printf("vanish_pinned_before %d\n", xr_thread_block(M, &Second.t, &bi));
		pthread_t th;
		pthread_create(&th, 0, fini_thread, &Second.t);
		pthread_join(th, 0);
		printf("vanish_pinned_after %d\n", xr_thread_block(M, &Second.t, &bi));
		xr_exit x = xr_run(M, &Main.t);
		if (!(x.kind == XR_STOP && Main.exited))
			print_exit("main", &x, &Main.ctx);
		printf("exited %d\n", Main.exited);
	} else {
		fprintf(stderr, "unknown mode %s\n", mode);
		rc = 2;
	}
	const xr_stats *s = xr_stats_of(M);
	const uint64_t *sv = (const uint64_t *)(const void *)s;
	for (size_t i = 0; i < sizeof StatNames / sizeof StatNames[0]; i++)
		printf("st_%s %lu\n", StatNames[i], (unsigned long)sv[i]);
	printf("h_sig_retry %lu\nh_sig_fault %lu\nh_conv_checks %lu\nh_conv_bad %lu\nh_esr %lu\nh_kernel_retries %lu\n",
	       SigRetry, SigFault, ConvChecks, ConvBad, EsrSeen, KernelRetries);
	printf("h_protects %lu\nh_restores %lu\nh_emit_refusals %lu\n", Protects, Restores, EFailN);
	printf("final_regs");
	for (int i = 0; i < 16; i++)
		printf(" %08x", Main.ctx.r[i]);
	printf(" %08x\n", Main.ctx.cpsr);
	{	/* P4: a probe address's block, and the counters after the units are written out (xr_machine_fini) */
		uint32_t pa = key("probe", argc, argv, 0);
		xr_blockinfo bi;
		if (pa && xr_lookup_block(M, pa & ~1u, pa & 1u, &bi))
			printf("probe %d %lx\n", bi.loaded, (unsigned long)((uintptr_t)bi.code & 0xffffffu));
	}
	xr_thread_fini(M, &Main.t);
	xr_machine_fini(M);
	printf("fini_unit_appends %lu\nfini_unit_write_errors %lu\n", (unsigned long)s->unit_appends,
	       (unsigned long)s->unit_write_errors);
	printf("h_store_open_max %ld\nh_store_open_left %ld\n", OpenMax, OpenNow);
	printf("h_store_opens %lu\nh_store_reads %lu\nh_store_appends %lu\nh_store_maps %lu\nh_id_calls %lu\n", StoreOpens,
	       StoreReads, StoreAppends, StoreMaps, IdCalls);
	return rc;
}

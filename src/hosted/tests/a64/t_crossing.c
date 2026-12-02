// t_crossing (arm64 ILP32 only; hosted-arm64 P0.1): the nucleus and the ILP32 image together.
// - the nucleus's table and reservation: [mmap_min_addr, 4 GB), the image inside, arguments copied low
// - memory through the nucleus: anywhere-allocations below 4 GB and top-down, NOREPLACE refuses a used page,
//   unmap re-reserves (the page faults again), a fixed mapping at 0x00400000 (the EXE data address)
// - raw clone threads with a futex baton (the hand-over model of the hosted nanokernel)
// - signals with the arm64 frame read by ILP32 code (siginfo, ucontext: pc, sp, fault address)
// - the crossing: ILP32 -> 64-bit nucleus code (callee-saved x19-x28, d8-d15 kept) -> back into ILP32 in the middle
//   -> return, with SIGUSR2 sent at it from another thread the whole time; the handler sees 64-bit pcs of the
//   nucleus, and a handler that itself calls into the nucleus
#include "hrt.h"
#include "../../nucleus/nu.h"

static const struct nu_table *T;

// ---- memory ----
static volatile uint32_t FaultAddr, FaultPc;
static volatile int Faults;
static uint32_t ResumeAt;
static void SegvHandler(int sig, hsiginfo *si, hucontext *uc) {
	(void)sig;
	++Faults;
	FaultAddr = (uint32_t)si->fault.addr;
	FaultPc = (uint32_t)uc->mc.pc;
	uc->mc.pc = ResumeAt;			// skip to the label after the probing load
}
static int Probe(volatile uint32_t *p) {	// 1 if *p faulted
	int before = Faults;
	uint32_t v, at;
	__asm__ volatile("adr %x1, 1f\n str %w1, [%2]\n ldr %w0, [%3]\n1:\n" : "=&r"(v), "=&r"(at) : "r"(&ResumeAt), "r"(p) : "memory");
	return Faults != before;
}

static void TestMemory(void) {
	HCHECK(T->reserve_lo >= 0x1000 && T->reserve_lo <= 0x10000 && !(T->reserve_lo & 0xfff),
	       "reservation starts at mmap_min_addr (%x)", T->reserve_lo);
	HCHECK(T->image_lo == 0xd0000000u && T->image_hi > T->image_lo, "image loaded at 0xd0000000 (%x-%x)", T->image_lo, T->image_hi);
	HCHECK(T->alloc_lo == T->image_hi && T->alloc_hi == 0xffff0000u, "anywhere range above the image (%x-%x)", T->alloc_lo, T->alloc_hi);
	uint32_t sp;
	__asm__ volatile("mov %w0, wsp" : "=r"(sp));
	HCHECK(sp >= T->stack_lo && sp < T->stack_hi, "running on the nucleus's low stack (sp %x)", sp);
	uint8_t *a = hmmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	uint8_t *b = hmmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	HCHECK(!HMAP_FAILED(a) && (uint32_t)a >= T->alloc_lo && (uint32_t)a + 0x10000 <= T->alloc_hi, "anywhere mapping below 4 GB (%p)", a);
	HCHECK(!HMAP_FAILED(b) && b < a, "anywhere mappings go top-down (%p then %p)", a, b);
	a[0] = 1; a[0xffff] = 2;
	HCHECK(a[0] == 1 && a[0xffff] == 2, "anywhere mapping is writable");
	void *c = hmmap(a, 0x1000, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	HCHECK((int)(uint32_t)c == -17, "MAP_FIXED_NOREPLACE on a used page: EEXIST (%x)", (uint32_t)c);
	HCHECK(hmunmap(a, 0x10000) == 0, "unmap");
	HCHECK(nu_call7(T->query, T->ctx, (uint32_t)a, 0, 0, 0, 0, 0) == 0, "unmapped range is reserved again");
	hsigaction(SIGSEGV, SegvHandler, SA_NODEFER);
	HCHECK(Probe((volatile uint32_t *)a) && FaultAddr == (uint32_t)a, "unmapped page faults (addr %x pc %x)", FaultAddr, FaultPc);
	HCHECK(Probe((volatile uint32_t *)(T->reserve_lo + 0x1000)), "reserved, never mapped page faults");
	uint8_t *d = hmmap((void *)0x00400000, 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	HCHECK(d == (void *)0x00400000, "MAP_FIXED at the EXE data address 0x00400000 (%p)", d);
	d[0x1fff] = 7;
	void *e = hmmap((void *)0x00001000, 0x1000, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	HCHECK(T->reserve_lo > 0x1000 ? (int)(uint32_t)e == -22 : e == (void *)0x1000, "the reservation's first page mappable, anything below refused (%x)", (uint32_t)e);
	void *f = hmmap((void *)0xfffff000u, 0x2000, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	HCHECK((int)(uint32_t)f == -22, "past 4 GB refused (%x)", (uint32_t)f);
	char **argv = (char **)T->argv;
	// regression (2026-12-01, Pixel run as ./t_crossing): the check assumed htest's absolute /t/ path
	HCHECK(T->argc >= 1 && (uint32_t)argv[0] < 0xffff0000u && strlen(argv[0]) > 0 && argv[T->argc] == 0,
	       "argv copied below 4 GB (%s)", argv[0]);
}

// ---- threads: a futex baton, one runner at a time ----
static volatile int Baton, Running, Overlaps, Passes;
static int Worker(void *arg) {
	int me = (int)(uint32_t)arg;
	for (int i = 0; i < 500; i++) {
		int b;
		while ((b = __atomic_load_n(&Baton, __ATOMIC_ACQUIRE)) != me)
			hfutex_wait(&Baton, b);
		if (__atomic_add_fetch(&Running, 1, __ATOMIC_SEQ_CST) != 1) ++Overlaps;
		++Passes;
		__atomic_sub_fetch(&Running, 1, __ATOMIC_SEQ_CST);
		__atomic_store_n(&Baton, (me + 1) % 4, __ATOMIC_RELEASE);
		hfutex_wake(&Baton, 4);
	}
	return 0;
}

static void TestThreads(void) {
	static volatile int ctid[4];
	uint64_t t0 = hnow_ns();
	for (int i = 0; i < 4; i++) {
		void *st = hmmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		ctid[i] = 1;
		HCHECK(hthread(Worker, (void *)(uint32_t)i, st, 0x10000, &ctid[i]) > 0, "thread %d created", i);
	}
	for (int i = 0; i < 4; i++) hthread_join(&ctid[i]);
	uint64_t ns = hnow_ns() - t0;
	HCHECK(Passes == 2000 && Overlaps == 0, "2000 futex hand-overs over 4 threads, never two running (%d, %d)", Passes, Overlaps);
	htest_note("hand-over %u ns", (uint32_t)(ns / 2000));
}

// ---- signals and the crossing ----
static volatile int Usr2, Usr2InNucleus, Usr2LowSp, Usr2NestedOk;
static void Usr2Handler(int sig, hsiginfo *si, hucontext *uc) {
	(void)sig; (void)si;
	++Usr2;
	if (uc->mc.pc >= NU_LOW_TOP) ++Usr2InNucleus;		// interrupted inside 64-bit nucleus code
	uint32_t sp;
	__asm__ volatile("mov %w0, wsp" : "=r"(sp));
	if (uc->mc.sp < NU_LOW_TOP && sp < 0xffff0000u) ++Usr2LowSp;
	if (nu_call7(T->query, T->ctx, T->image_lo, 0, 0, 0, 0, 0) == 1) ++Usr2NestedOk;	// a crossing inside the handler
}

static volatile int CbCalls;
static uint32_t Callback(uint32_t x) {			// called by 64-bit code (LP64 -> ILP32)
	++CbCalls;
	return x * 3;
}

static volatile int StopKicker;
static volatile int TargetTid;
static int Kicker(void *arg) {
	(void)arg;
	while (!__atomic_load_n(&StopKicker, __ATOMIC_ACQUIRE)) {
		hsys(SYS_tgkill, hgetpid(), TargetTid, SIGUSR2);
		hsleep_us(200);
	}
	return 0;
}

static void TestCrossing(void) {
	HCHECK(nu_call7(T->probe, T->ctx, 5, 0, 0, 0, 0, 0) == -2, "crossing: argument check (b = 0 refused)");
	HCHECK(nu_call7(T->probe, T->ctx, 0x123456789ull, 1000, 0, 0, 0, 0) == 0x123456789ll + 1000,
	       "crossing: 64-bit argument and result, callee-saved registers kept");
	HCHECK(nu_call7(T->probe, T->ctx, 1, 1000, (uint32_t)&Callback, 0x7fffffff, 0, 0) == 1 + 1000 + (int64_t)(uint32_t)(0x7fffffffu * 3) &&
	       CbCalls == 1, "crossing: 64-bit code calls back into ILP32 (32-bit argument and result)");
	hsigaction(SIGUSR2, Usr2Handler, SA_RESTART);
	hsigunblock(SIGUSR2);
	TargetTid = hgettid();
	static volatile int kctid = 1;
	void *st = hmmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	hthread(Kicker, 0, st, 0x10000, &kctid);
	int bad = 0, rounds = 0;
	uint64_t t0 = hnow_ns();
	while (hnow_ns() - t0 < 1500000000ull && (Usr2InNucleus < 50 || rounds < 20)) {
		int64_t r = nu_call7(T->probe, T->ctx, 0xabcdef0123ull + rounds, 2000000, (uint32_t)&Callback, rounds, 0, 0);
		if (r != (int64_t)(0xabcdef0123ull + rounds + 2000000 + 3 * rounds)) ++bad;
		++rounds;
	}
	__atomic_store_n(&StopKicker, 1, __ATOMIC_RELEASE);
	hthread_join(&kctid);
	HCHECK(Usr2InNucleus > 0, "signals arrived inside 64-bit code (%d of %d, %d rounds)", Usr2InNucleus, Usr2, rounds);
	HCHECK(bad == 0, "no register of the 64-bit code changed by an ILP32 handler (%d bad rounds)", bad);
	HCHECK(Usr2LowSp == Usr2, "every signal frame below 4 GB (%d of %d)", Usr2LowSp, Usr2);
	HCHECK(Usr2NestedOk == Usr2, "a crossing inside the signal handler (%d of %d)", Usr2NestedOk, Usr2);
	HCHECK(CbCalls == rounds + 1, "callbacks during the signalled crossings (%d)", CbCalls);
	// the cost of one crossing
	uint64_t c0 = hnow_ns();
	for (int i = 0; i < 100000; i++)
		nu_call7(T->query, T->ctx, T->image_lo, 0, 0, 0, 0, 0);
	htest_note("crossing (query) %u ns", (uint32_t)((hnow_ns() - c0) / 100000));
}

int main(int argc, char **argv) {
	(void)argc; (void)argv;
	T = hrt_nucleus;
	HCHECK(sizeof(void *) == 4 && sizeof(long) == 4 && sizeof(uint64_t) == 8 && sizeof(size_t) == 4,
	       "ILP32 data model (void* %d, long %d, u64 %d)", (int)sizeof(void *), (int)sizeof(long), (int)sizeof(uint64_t));
	TestMemory();
	TestThreads();
	TestCrossing();
	return htest_done();
}

/* xj_harness.c: the arm64 back end's differential test (hosted-arm64 P3a step 2; tests/xlat_a64_emit_test.py). An LP64
 * arm64 Linux program (static, run under qemu-aarch64 on the PC; any arm64 Linux later). It maps the case memory of
 * xt_case.h at the guest's own addresses (below 4 GB; the program itself is linked above 4 GB, so nothing else is
 * there), and for every xt_case record from stdin runs the case twice, block after block until a trap:
 *   (a) decode -> lift -> the IR evaluator (the reference semantics), and
 *   (b) decode -> lift -> xb_a64_emit_block -> xb_a64_run (the JIT), catching SIGSEGV in the emitted code and mapping
 *       the host pc through the block's fault table (xb_a64_find_fault / read_state / fault_resume),
 * and writes two xt_result records plus two xj_extra records (reservation state, how the run went).
 * Modes: (none) the differential; --expansion: "A|T HEX" lines -> host instructions per guest instruction;
 * --selftest: buffer-full and table checks. Original work for qembian. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include "xt_case.h"
#include "xe.h"
#include "xb_a64.h"

typedef struct xj_extra {
	uint32_t excl_valid, excl_addr, excl_size;
	uint32_t status;		/* 0 ok; 1 emit failed; 2 read_state disagreed with the exit's state; 3 lift failed */
	uint32_t blocks, faults_by_signal, host_insns, guest_insns;
	uint32_t rechecks;		/* XB_EXIT_RECHECK exits (XB_OPT_CHECKS) */
} xj_extra;

#define CODE_BASE ((void *)0x6000000000ull)
#define DECOY 0xC0000000u
#define BELOW 0xBFFFF000u	/* guest memory just below the kernel boundary (evaluator and JIT): accesses that cross */
#define CODE_SIZE (1u << 20)
/* XB_OPT_GBASE: the guest view (as the phone's nucleus makes it): every guest region is a memfd mapped twice, at its
 * address and at VIEW + address (4 GB aligned); the kernel range and the decoy are not in the view, 64 KB below and
 * above the view stay reserved (PROT_NONE) */
#define VIEW 0x2000000000ull
#define VIEW_GUARD 0x10000ull
static int Mfd = -1;

static uint8_t *const Arm = (uint8_t *)(uintptr_t)XT_ARM_REGION;
static uint8_t *const Thumb = (uint8_t *)(uintptr_t)XT_THUMB_REGION;
static uint8_t *const Scratch = (uint8_t *)(uintptr_t)XT_SCRATCH_PAGE;
static uint8_t *Code;
static uint8_t *RStub;

static uint8_t *where(uint32_t addr, uint32_t size)
{
	if (addr >= XT_ARM_REGION && addr + size <= XT_ARM_REGION + XT_REGION_SIZE && addr + size > addr)
		return Arm + (addr - XT_ARM_REGION);
	if (addr >= XT_THUMB_REGION && addr + size <= XT_THUMB_REGION + XT_REGION_SIZE && addr + size > addr)
		return Thumb + (addr - XT_THUMB_REGION);
	if (addr >= XT_SCRATCH_PAGE && addr + size <= XT_SCRATCH_PAGE + XT_SCRATCH_SIZE && addr + size > addr)
		return Scratch + (addr - XT_SCRATCH_PAGE);
	if (addr >= BELOW && addr + size <= BELOW + 4096u && addr + size > addr)
		return (uint8_t *)(uintptr_t)addr;
	return 0;
}

static int rd(void *u, uint32_t addr, uint32_t size, uint32_t *val)
{
	(void)u;
	uint8_t *p = where(addr, size);
	if (!p)
		return 1;
	uint32_t v = 0;
	for (uint32_t i = 0; i < size; i++)
		v |= (uint32_t)p[i] << (8 * i);
	*val = v;
	return 0;
}

static int wr(void *u, uint32_t addr, uint32_t size, uint32_t val)
{
	(void)u;
	uint8_t *p = where(addr, size);
	if (!p)
		return 1;
	for (uint32_t i = 0; i < size; i++)
		p[i] = (uint8_t)(val >> (8 * i));
	return 0;
}

static void svc_eval(void *u, xg_context *ctx, uint32_t n)
{
	(void)u;
	ctx->r[0] ^= n;		/* the test exec call of xt_eval.c */
}

static volatile uint64_t FakeEpoch;	/* XB_OPT_SVC_FAST: the "machine" epoch (xr_thread.mepoch) */
static int EpochBump;
static uint32_t Inlined;		/* JIT blocks lifted with a callee inline (XB_OPT_CTRACE) */
static uint32_t Csels;		/* conditional instructions emitted as csel (XB_OPT_CSEL) */
static uint32_t ExecCalls;
static void exec_jit(xg_context *ctx, uint32_t n)
{
	ctx->r[0] ^= n;
	if ((++ExecCalls & 1u) && EpochBump)
		FakeEpoch++;
}

static void load_case(const xt_case *c, xg_context *ctx)
{
	for (uint32_t i = 0; i < XT_REGION_SIZE; i += 4) {
		uint32_t w = XT_ARM_UDF;
		memcpy(Arm + i, &w, 4);
	}
	for (uint32_t i = 0; i < XT_REGION_SIZE; i += 2) {
		uint16_t h = XT_THUMB_UDF;
		memcpy(Thumb + i, &h, 2);
	}
	uint8_t *code = where(c->code_addr, c->ncode);
	if (code)
		memcpy(code, c->code, c->ncode);
	memset(Scratch, 0, XT_SCRATCH_SIZE);
	memset((void *)(uintptr_t)BELOW, 0, 4096);
	memcpy(Scratch + (XT_SCRATCH - XT_SCRATCH_PAGE), c->mem, XT_MEM);
	memset(ctx, 0, sizeof *ctx);
	memcpy(ctx->r, c->r, sizeof c->r);
	ctx->r[15] = c->code_addr;
	ctx->cpsr = (c->cpsr & 0xf80f0000u) | ((c->flags & 1u) ? XG_CPSR_T : 0) | XG_CPSR_USER;
	ctx->fpscr = c->fpscr;
	ctx->tpidrurw = c->tpidrurw;
	ctx->tpidruro = c->tpidruro;
	memcpy(ctx->d, c->d, sizeof c->d);
}

static void store_result(const xg_context *ctx, xt_result *r, xj_extra *x)
{
	memcpy(r->r, ctx->r, sizeof r->r);
	r->cpsr = ctx->cpsr & 0xf80f0220u;
	r->fpscr = ctx->fpscr;
	r->tpidrurw = ctx->tpidrurw;
	r->tpidruro = ctx->tpidruro;
	memcpy(r->d, ctx->d, sizeof r->d);
	memcpy(r->mem, Scratch + (XT_SCRATCH - XT_SCRATCH_PAGE), XT_MEM);
	x->excl_valid = ctx->excl_valid;
	x->excl_addr = ctx->excl_valid ? ctx->excl_addr : 0;
	x->excl_size = ctx->excl_valid ? ctx->excl_size : 0;
}

static uint32_t Opts;		/* XJ_OPTS: the emitter options of the JIT side */
static xi_op Ops[4096];
static xi_insninfo Insns[256];
static uint64_t Temps[8192];
static uint64_t Work[(XB_A64_WORK_BYTES(4096, 4096) + 7) / 8];
static xb_fault_entry Faults[4096];

/* XI_LIFT_CALLS (XB_OPT_CTRACE): a callee's bytes from the case regions, up to 64 contiguous (as lift's avail) */
static int fetch_case(void *u, uint32_t addr, uint32_t thumb, const uint8_t **code, uint32_t *avail)
{
	(void)u;
	uint8_t *p = where(addr, 1);
	if (!p || (addr & (thumb ? 1u : 3u)))
		return 0;
	uint32_t n = 1;
	while (where(addr + n, 1) == p + n && n < 64)
		n++;
	*code = p;
	*avail = n;
	return 1;
}

/* the block at ctx's pc: 0 lifted, else an xt kind for the result. lopts: XI_LIFT_* (the evaluator, the reference, lifts
 * plain blocks; the JIT side as its options say: XB_OPT_TRACE gives traces, checked against plain blocks) */
static int lift(xg_context *ctx, xi_block *b, xt_result *r, xj_extra *x, uint16_t maxi, uint32_t lopts)
{
	uint32_t pc = ctx->r[15];
	int th = (ctx->cpsr & XG_CPSR_T) != 0;
	uint32_t avail = 0;
	uint8_t *p = where(pc, 1);
	if (p) {
		avail = 1;
		while (where(pc + avail, 1) == p + avail && avail < 64)
			avail++;
	}
	if (!p || (pc & (th ? 1u : 3u))) {
		r->kind = p ? XT_SIGBUS : XT_SIGSEGV;
		r->pc = pc;
		r->fault_addr = pc;
		return 1;
	}
	xi_init(b, pc, th, Ops, 4096, Insns, 256);
	xi_lift_limits lim = { maxi, lopts, fetch_case, 0 };
	xi_status st = xi_lift_block(p, avail, pc, th, &lim, b);
	if (st != XI_OK) {
		r->kind = XT_OTHER;
		r->pc = pc;
		r->fault_addr = st;
		x->status = 3;
		return 1;
	}
	return 0;
}

static const uint8_t KindOf[] = { XT_SIGSEGV, XT_SIGSEGV, XT_SIGILL, XT_SIGTRAP, XT_SIGBUS };

static void run_eval(const xt_case *c, xt_result *r, xj_extra *x)
{
	xg_context ctx;
	load_case(c, &ctx);
	xe_env env = { 0, rd, wr, svc_eval };
	memset(r, 0, sizeof *r);
	memset(x, 0, sizeof *x);
	r->magic = XT_MAGIC_RES;
	r->kind = XT_RUNAWAY;
	for (int blocks = 0; blocks < 256; blocks++) {
		xi_block b;
		if (lift(&ctx, &b, r, x, 64, 0))
			break;
		xe_result res;
		x->blocks++;
		if (xe_run(&b, &ctx, &env, Temps, 8192, &res) != XE_OK) {
			r->kind = XT_OTHER;
			r->pc = ctx.r[15];
			break;
		}
		if (res.end == XE_FAULT) {
			r->kind = res.exc < 5 ? KindOf[res.exc] : XT_OTHER;
			r->pc = ctx.r[15];
			r->fault_addr = res.addr;
			break;
		}
	}
	store_result(&ctx, r, x);
}

/* ---- the JIT side ---- */
static xr_thread Thr __attribute__((aligned(64)));
static xb_out Out;
static xb_exit_site Sites[1024];
static volatile int SigFired;
static xg_context SigState;
static volatile int SigBad;

static void sig_write(const char *s)
{
	ssize_t n = write(2, s, strlen(s));
	(void)n;
}

static void on_segv(int sig, siginfo_t *si, void *uv)
{
	(void)si;
	ucontext_t *uc = uv;
	mcontext_t *mc = &uc->uc_mcontext;
	uint64_t pc = mc->pc;
	if (pc < (uint64_t)(uintptr_t)Code || pc >= (uint64_t)(uintptr_t)Code + Out.code_used) {
		sig_write(sig == SIGBUS ? "xj_harness: SIGBUS outside translated code\n" : "xj_harness: SIGSEGV outside translated code\n");
		_exit(3);
	}
	const xb_fault_entry *fe = xb_a64_backend.find_fault(Faults, Out.nfaults, (uint32_t)(pc - (uint64_t)(uintptr_t)Code));
	if (!fe) {
		sig_write("xj_harness: a fault at a host pc with no fault-table entry\n");
		_exit(4);
	}
	static xb_hostctx hc;
	memset(&hc, 0, sizeof hc);
	memcpy(hc.x, mc->regs, sizeof hc.x);
	hc.sp = mc->sp;
	hc.pc = mc->pc;
	hc.pstate = mc->pstate;
	/* the fpsimd record in the signal frame */
	for (uint32_t off = 0; off + sizeof(struct _aarch64_ctx) <= sizeof mc->__reserved;) {
		struct _aarch64_ctx *h = (struct _aarch64_ctx *)(void *)&mc->__reserved[off];
		if (h->magic == 0 || h->size == 0)
			break;
		if (h->magic == FPSIMD_MAGIC) {
			struct fpsimd_context *f = (struct fpsimd_context *)h;
			for (int i = 0; i < 32; i++) {
				hc.vlo[i] = (uint64_t)f->vregs[i];
				hc.vhi[i] = (uint64_t)(f->vregs[i] >> 64);
			}
		}
		off += h->size;
	}
	if (xb_a64_backend.read_state(&hc, fe, &SigState) != XB_OK)
		SigBad = 1;
	uint32_t addr = xb_a64_fault_address(&hc, fe);
	static const uint8_t sz[] = { 1, 1, 2, 2, 4, 8 };
	uint32_t n = fe->kind < 6 ? sz[fe->kind] : 4;
	if (n <= 4)		/* the first byte that is not there (the evaluator's first_bad) */
		for (uint32_t i = 0; i < n; i++)
			if (!where(addr + i, 1)) {
				addr += i;
				break;
			}
	xb_a64_backend.fault_resume(&hc, fe, &Thr, XG_EXC_DATA, addr);
	mc->regs[0] = hc.x[0];
	mc->regs[1] = hc.x[1];
	mc->pc = hc.pc;
	SigFired = 1;
}

static void flush(void *p, uint32_t n)
{
	__builtin___clear_cache((char *)p, (char *)p + n);
}

static int same_state(const xg_context *a, const xg_context *b)
{
	return !memcmp(a->r, b->r, sizeof a->r) && a->cpsr == b->cpsr && a->fpscr == b->fpscr &&
		!memcmp(a->d, b->d, 16 * 8) && a->tpidrurw == b->tpidrurw && a->excl_valid == b->excl_valid;
}

static void run_jit(const xt_case *c, xt_result *r, xj_extra *x)
{
	static xg_context ctx;
	load_case(c, &ctx);
	memset(r, 0, sizeof *r);
	memset(x, 0, sizeof *x);
	r->magic = XT_MAGIC_RES;
	r->kind = XT_RUNAWAY;
	Thr.ctx = &ctx;
	int recheck = 0;	/* XB_EXIT_RECHECK: the next block is that one instruction, a check per access (as rt) */
	for (int blocks = 0; blocks < 256; blocks++) {
		xi_block b;
		if (lift(&ctx, &b, r, x, recheck ? 1 : 64, XB_LIFT_OPTIONS(Opts)))
			break;
		x->blocks++;
		/* XB_OPT_LITERAL: the case's code region is the read-only window (cases never store into it [inferred]: a
		 * mismatch here would show one) */
		uint32_t pc = ctx.r[15], rb = pc >= XT_THUMB_REGION ? XT_THUMB_REGION : XT_ARM_REGION;
		Out.lit = where(rb, 1);
		Out.lit_lo = rb;
		Out.lit_hi = rb + XT_REGION_SIZE;
		Out.code = Code;
		Out.code_size = CODE_SIZE - 64;	/* the region trampoline at the end */
		Out.faults = Faults;
		Out.max_faults = 4096;
		Out.opts = recheck ? Opts & ~XB_OPT_CHECKS : Opts;
		recheck = 0;
		Out.sites = Sites;
		Out.max_sites = 1024;
		Out.rstub = RStub;
		xb_work w = { Work, sizeof Work };
		xb_status st = xb_a64_backend.emit_block(&b, &Out, &w);
		if (st != XB_OK) {
			fprintf(stderr, "xj_harness: emit at %08x: status %d\n", ctx.r[15], st);
			r->kind = XT_OTHER;
			r->pc = ctx.r[15];
			r->fault_addr = 100 + st;
			x->status = 1;
			break;
		}
		x->host_insns += Out.body_insns;
		x->guest_insns += b.ninsns;
		if (b.alt_end)
			Inlined++;		/* XB_OPT_CTRACE: a block with a callee inline */
		Csels += Out.ncsel;		/* XB_OPT_CSEL: skips emitted as csel */
		flush(Code, Out.code_used);
		SigFired = 0;
		uint32_t target = 0;
		Thr.epoch = FakeEpoch;		/* as the dispatcher announces before it enters (XB_OPT_SVC_FAST compares) */
		uint32_t why = xb_a64_run(&Thr, Code, &target);
		if (why == XB_EXIT_BRANCH)
			continue;
		if (why == XB_EXIT_LINK) {	/* an unlinked inline exit: the target is its site's key (as rt's site_key) */
			uint32_t off = (uint32_t)(Thr.link_site - (uint64_t)(uintptr_t)Code), k;
			for (k = 0; k < Out.nsites; k++)
				if (Sites[k].kind != XB_SITE_IC && (Sites[k].host_off == off || Sites[k].stub_off == off))
					break;
			if (k == Out.nsites) {
				r->kind = XT_OTHER;
				r->pc = ctx.r[15];
				r->fault_addr = 300;
				break;
			}
			ctx.r[15] = Sites[k].key & ~1u;
			ctx.cpsr = (ctx.cpsr & ~(uint32_t)XG_CPSR_T) | ((Sites[k].key & 1u) ? (uint32_t)XG_CPSR_T : 0u);
			continue;
		}
		if (why == XB_EXIT_RECHECK) {
			recheck = 1;
			x->rechecks++;
			continue;
		}
		if (why == XB_EXIT_FAULT) {
			uint32_t exc = Thr.fault & 0xffu;
			r->kind = exc < 5 ? KindOf[exc] : XT_OTHER;
			r->pc = ctx.r[15];
			r->fault_addr = Thr.fault_addr;
			if (SigFired) {
				x->faults_by_signal++;
				if (SigBad || !same_state(&SigState, &ctx))
					x->status = 2;
			}
			break;
		}
		r->kind = XT_OTHER;
		r->pc = ctx.r[15];
		r->fault_addr = 200 + why;
		break;
	}
	/* the decoy must stay untouched: a write there is a store the kernel check should have refused */
	for (uint32_t i = 0; i < 4096; i++)
		if (((volatile uint8_t *)(uintptr_t)DECOY)[i]) {
			x->status = 4;
			memset((void *)(uintptr_t)DECOY, 0, 4096);
			break;
		}
	store_result(&ctx, r, x);
}

/* a guest region: the memfd at offset = address, at the address and (the guest view) at VIEW + address */
static void map_guest2(uint32_t addr, uint32_t size)
{
	void *lo = (void *)(uintptr_t)addr, *hi = (void *)(uintptr_t)(VIEW + addr);
	if (mmap(lo, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, Mfd, addr) != lo ||
	    mmap(hi, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, Mfd, addr) != hi) {
		perror("mmap guest");
		exit(2);
	}
}

static void setup(void)
{
	Mfd = memfd_create("xj-guest", MFD_CLOEXEC);
	if (Mfd < 0 || ftruncate(Mfd, 0x100000000ll) != 0 ||
	    mmap((void *)(uintptr_t)(VIEW - VIEW_GUARD), 0x100000000ull + 2 * VIEW_GUARD, PROT_NONE,
	         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != (void *)(uintptr_t)(VIEW - VIEW_GUARD)) {
		perror("guest view");
		exit(2);
	}
	map_guest2(XT_ARM_REGION, XT_REGION_SIZE);
	map_guest2(XT_THUMB_REGION, XT_REGION_SIZE);
	map_guest2(XT_SCRATCH_PAGE, XT_SCRATCH_SIZE);
	/* a decoy at the kernel boundary: as on the phone (the kernel's memory is mapped there), only the emitted check keeps
	 * a guest access at 0xC0000000 from succeeding; a missing or wrong check is a mismatch, not a lucky SIGSEGV. Not in
	 * the guest view (XB_OPT_GBASE: the MMU refuses it there) */
	map_guest2(BELOW, 4096);
	if (mmap((void *)(uintptr_t)DECOY, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) !=
	    (void *)(uintptr_t)DECOY) {
		perror("mmap decoy");
		exit(2);
	}
	Code = mmap(CODE_BASE, CODE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (Code == MAP_FAILED) {
		perror("mmap code");
		exit(2);
	}
	Thr.dispatch = xb_a64_exit;
	Thr.call = xb_a64_call;
	Thr.helpers = (const void *const *)xb_a64_helpers;
	Thr.exec = (void *)exec_jit;
	/* P3b options (XJ_OPTS = XB_OPT_* in hex): an inline-cache miss leaves to the "dispatcher" directly (no jump table
	 * here), an svc leaves through the svc-exit stub */
	Thr.lookup = xb_a64_exit;
	Thr.svc = xb_a64_svc_exit;
	Thr.fault_stub = xb_a64_fault_stub;
	Thr.link_stub = xb_a64_link_stub;
	Thr.ic_miss = xb_a64_ic_miss;
	Thr.recheck_stub = xb_a64_recheck_stub;
	Thr.link_inline = xb_a64_link_inline;
	Thr.rs_ovf = xb_a64_rs_ovf;
	/* XB_OPT_SVC_FAST: the epoch never moves here (one thread, no regions), unless XJ_EPOCH_BUMP: exec_jit moves it on
	 * every other call, so half the svc calls take the stub's slow path (both must give the evaluator's result) */
	Thr.svc_fast = xb_a64_svc_fast;
	Thr.mepoch = &FakeEpoch;
	EpochBump = getenv("XJ_EPOCH_BUMP") != 0;
	/* the region trampoline of the inline exits (XB_OPT_COMPACT + CHAIN) at the end of the code buffer */
	RStub = Code + CODE_SIZE - 64;
	xb_a64_emit_region_stubs(RStub, 64);
	const char *o = getenv("XJ_OPTS");
	Opts = o ? (uint32_t)strtoul(o, 0, 16) : 0;
	Thr.guest_base = (Opts & XB_OPT_GBASE) ? VIEW : 0;
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_segv;
	sa.sa_flags = SA_SIGINFO | SA_NODEFER;
	sigaction(SIGSEGV, &sa, 0);
	sigaction(SIGBUS, &sa, 0);
}

/* nothing but the case regions may be mapped below 4 GB (else a wild guest access would hit harness memory) */
static int low_mappings(void)
{
	FILE *f = fopen("/proc/self/maps", "r");
	char line[512];
	int bad = 0;
	while (f && fgets(line, sizeof line, f)) {
		unsigned long long lo = strtoull(line, 0, 16);
		if (lo < 0x100000000ull && lo != XT_ARM_REGION && lo != XT_THUMB_REGION && lo != XT_SCRATCH_PAGE && lo != DECOY &&
		    lo != BELOW) {
			fprintf(stderr, "low mapping: %s", line);
			bad++;
		}
	}
	if (f)
		fclose(f);
	return bad;
}

static int expansion(void)
{
	char isa[4], hex[32];
	while (scanf("%3s %31s", isa, hex) == 2) {
		uint8_t buf[8];
		uint32_t n = (uint32_t)strlen(hex) / 2;
		for (uint32_t i = 0; i < n && i < 8; i++)
			sscanf(hex + 2 * i, "%2hhx", &buf[i]);
		xi_block b;
		xi_init(&b, 0x30001000, isa[0] == 'T', Ops, 4096, Insns, 256);
		xi_lift_limits lim = { 1, 0, 0, 0 };
		xi_status st = xi_lift_block(buf, n, 0x30001000, isa[0] == 'T', &lim, &b);
		uint32_t host = 0, stubs = 0;
		int ok = 0;
		if (st == XI_OK) {
			Out.code = Code;
			Out.code_size = CODE_SIZE - 64;	/* the region trampoline at the end */
			Out.faults = Faults;
			Out.max_faults = 4096;
			Out.opts = Opts;
			Out.sites = Sites;
			Out.max_sites = 1024;
		Out.rstub = RStub;
			xb_work w = { Work, sizeof Work };
			ok = xb_a64_emit_block(&b, &Out, &w) == XB_OK;
			host = Out.body_insns;
			stubs = Out.code_used / 4 - Out.body_insns;
		}
		xd_insn d;
		const char *opn = xd_decode(0x30001000, isa[0] == 'T' ? XD_ISA_THUMB : XD_ISA_ARM, buf, n, 0, &d) == XD_OK ?
			xd_op_name(d.op) : "?";
		/* the block's own exit is counted apart: is the last instruction an exit of this instruction itself? */
		printf("%s %d %u %u %u\n", opn, ok, host, stubs, st == XI_OK ? (unsigned)b.ninsns : 0u);
	}
	return 0;
}

/* --blocks (tests/xlat_a64_size_test.py): real code, block by block. stdin lines "M base size path offset" (a module's
 * code: `size` bytes of file `path` from `offset`, at guest address `base`) and "L addr thumb" (a block leader in the
 * current module). Each leader is lifted as the runtime would (up to `XJ_MAXI` instructions, default 64) and emitted
 * with XJ_OPTS; the totals go to stdout as "key value" lines: guest bytes and instructions, host instructions by
 * xb_size_cat, fault entries, sites, and the bytes a block takes in a code region besides its code (rt's xr_block header
 * 40 + 8 per fault entry + 8 + 16 per site, 8-aligned (before the code-size work: 136, 16, 16 + 32): XJ_META_HDR/XJ_META_FAULT/XJ_META_SITE override).
 * Checks (bug 2026-12-02): XJ_SWEEP=n emits every block again into each smaller window in steps of n words (each must be
 * XB_FULL: "window_bad" counts the others); XJ_CODE_SIZE=bytes one fixed window; XJ_RTAVAIL lifts from the bytes rt
 * gives (XJ_MAXI x 4 within the page and the next) instead of the rest of the module; XJ_VERBOSE=1 prints each refused
 * block to stderr, 2 also each block's instructions and fault entries */
static uint8_t ModBuf[64u << 20];
/* XB_OPT_CTRACE in blocks mode: a callee inside the module, at most 256 bytes up to the end of its 4 KB page (as rt's
 * fetch_callee) */
static uint32_t ModBase, ModSize;
static uint64_t CalleeBlocks, CalleeBytes;
/* XB_OPT_CTRACE: the leaders that are an inlined call's continuation (reached inline at run time: no block of their own
 * unless something else enters there), and the code and region bytes of every leader, to report them apart */
#define MAX_LEADERS (1u << 20)
static uint32_t LeadKey[MAX_LEADERS], LeadCode[MAX_LEADERS], LeadRegion[MAX_LEADERS], ContKey[MAX_LEADERS];
static uint32_t NLead, NCont;
static uint64_t CselN;		/* XB_OPT_CSEL: conditional instructions emitted as csel */
static uint32_t Sweep;		/* XJ_SWEEP: the window step of the full-window sweep (0 = none) */
static uint64_t SweepBad;	/* blocks a smaller window refused with something else than XB_FULL */
static int cmp_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return x < y ? -1 : x > y;
}
static int fetch_mod(void *u, uint32_t addr, uint32_t thumb, const uint8_t **code, uint32_t *avail)
{
	(void)u;
	if (addr - ModBase >= ModSize || (addr & (thumb ? 1u : 3u)))
		return 0;
	uint32_t n = 4096u - (addr & 4095u);
	if (n > 256u)
		n = 256u;
	if (n > ModBase + ModSize - addr)
		n = ModBase + ModSize - addr;
	*code = ModBuf + (addr - ModBase);
	*avail = n;
	return 1;
}
static int blocks_mode(void)
{
	char line[1200];
	uint32_t base = 0, size = 0;
	uint64_t gbytes = 0, ginsns = 0, code_bytes = 0, region_bytes = 0, lifted = 0, failed = 0, emitfail = 0;
	xb_size_stats st;
	memset(&st, 0, sizeof st);
	const char *mi = getenv("XJ_MAXI");
	uint32_t maxi = mi ? (uint32_t)strtoul(mi, 0, 0) : 64u;
	Sweep = getenv("XJ_SWEEP") ? (uint32_t)strtoul(getenv("XJ_SWEEP"), 0, 0) * 4u : 0u;
	const char *mh = getenv("XJ_META_HDR"), *mf = getenv("XJ_META_FAULT"), *ms = getenv("XJ_META_SITE");
	uint64_t meta_hdr = mh ? strtoull(mh, 0, 0) : 40u, meta_f = mf ? strtoull(mf, 0, 0) : 8u,
		meta_s = ms ? strtoull(ms, 0, 0) : 24u;
	while (fgets(line, sizeof line, stdin)) {
		if (line[0] == 'M') {
			char path[1024];
			unsigned long long off;
			if (sscanf(line + 1, "%x %u %1023s %llu", &base, &size, path, &off) != 4 || size > sizeof ModBuf)
				return 2;
			FILE *f = fopen(path, "rb");
			if (!f || fseek(f, (long)off, SEEK_SET) || fread(ModBuf, 1, size, f) != size) {
				fprintf(stderr, "xj_harness: cannot read %s\n", path);
				return 2;
			}
			fclose(f);
			continue;
		}
		uint32_t addr, th;
		if (line[0] != 'L' || sscanf(line + 1, "%x %u", &addr, &th) != 2)
			continue;
		if (addr < base || addr >= base + size)
			continue;
		xi_block b;
		xi_init(&b, addr, (int)th, Ops, 4096, Insns, 256);
		ModBase = base;
		ModSize = size;
		xi_lift_limits lim = { (uint16_t)maxi, XB_LIFT_OPTIONS(Opts), fetch_mod, 0 };
		/* XJ_RTAVAIL: the bytes rt's translate_block gives the lifter (XJ_MAXI x 4, cut at the end of the next 4 KB
		 * page), not the rest of the module */
		uint32_t avail = base + size - addr;
		if (getenv("XJ_RTAVAIL")) {
			uint32_t pg = 4096u - (addr & 4095u);
			if (pg < maxi * 4u)
				pg += 4096u;
			if (pg > maxi * 4u)
				pg = maxi * 4u;
			if (avail > pg)
				avail = pg;
		}
		if (xi_lift_block(ModBuf + (addr - base), avail, addr, (int)th, &lim, &b) != XI_OK) {
			failed++;
			continue;
		}
		Out.code = Code;
		Out.code_size = CODE_SIZE - 64;	/* the region trampoline at the end */
		if (getenv("XJ_CODE_SIZE"))	/* a smaller window (rt: the room left before a region's end) */
			Out.code_size = (uint32_t)strtoul(getenv("XJ_CODE_SIZE"), 0, 0);
		Out.faults = Faults;
		Out.max_faults = 4096;
		Out.opts = Opts;
		Out.sites = Sites;
		Out.max_sites = 1024;
		Out.rstub = RStub;
		Out.jtab = 0;
		Out.stats = &st;
		Out.lit = ModBuf;		/* ROM code: read-only */
		Out.lit_lo = base;
		Out.lit_hi = base + size;
		xb_work w = { Work, sizeof Work };
		xb_status es = xb_a64_emit_block(&b, &Out, &w);
		if (es != XB_OK) {
			emitfail++;
			if (getenv("XJ_VERBOSE"))	/* one line per refused block (tests/xlat_a64_emit_test.py's scan) */
				fprintf(stderr, "emit_failed %08x %u status %d insns %u ops %u callee %08x\n", addr, th, es,
				        b.ninsns, b.nops, b.alt_end ? b.alt_addr : 0u);
			continue;
		}
		lifted++;
		/* XJ_SWEEP: emit the block again into every smaller window (4-byte steps): each must be XB_FULL, never another
		 * refusal (rt moves on to the next extent only on XB_FULL; bug 2026-12-02, a64/README.md "Full windows") */
		if (Sweep) {
			uint32_t used = Out.code_used;
			xb_status ss = XB_OK;
			for (uint32_t sz = 0; sz < used; sz += Sweep) {
				Out.code_size = sz;
				Out.stats = 0;
				ss = xb_a64_emit_block(&b, &Out, &w);
				if (ss != XB_FULL) {
					SweepBad++;
					if (getenv("XJ_VERBOSE"))
						fprintf(stderr, "window_bad %08x %u window %u status %d\n", addr, th, sz, ss);
					break;
				}
			}
			Out.code_size = CODE_SIZE - 64;
			ss = xb_a64_emit_block(&b, &Out, &w);	/* the block's own outputs again (its stats were added once) */
			Out.stats = &st;
			if (ss != XB_OK || Out.code_used != used) {
				SweepBad++;
				continue;
			}
		}
		if (getenv("XJ_VERBOSE") && atoi(getenv("XJ_VERBOSE")) > 1) {
			fprintf(stderr, "block %08x %u insns %u ops %u main_end %08x callee %08x-%08x ret %08x code %u faults %u "
			        "sites %u lit_end %08x\n", addr, th, b.ninsns, b.nops, b.main_end, b.alt_addr, b.alt_end, b.alt_ret,
			        Out.code_used, Out.nfaults, Out.nsites, Out.lit_end);
			for (uint32_t k = 0; k < b.ninsns; k++)
				fprintf(stderr, "  insn %u %08x size %u\n", k, b.insns[k].addr, b.insns[k].size);
			for (uint32_t k = 0; k < Out.nfaults; k++)
				fprintf(stderr, "  fault %u host %x pc %08x insn %u thumb %u\n", k, Faults[k].host_off,
				        Faults[k].guest_pc, Faults[k].insn, Faults[k].thumb);
		}
		gbytes += b.main_end - addr + (b.alt_end - b.alt_addr);	/* XB_OPT_CTRACE: the callee's bytes too */
		CselN += Out.ncsel;
		if (b.alt_end) {
			CalleeBlocks++;
			CalleeBytes += b.alt_end - b.alt_addr;
			if (NCont < MAX_LEADERS)
				ContKey[NCont++] = b.alt_ret;
		}
		ginsns += b.ninsns;
		code_bytes += Out.code_used;
		/* as rt's block_total: code, header at 8 (+ 12: a callee's record), faults, sites at 8, refs, the whole at 8 */
		uint64_t o = ((Out.code_used + 7u) & ~7ull) + meta_hdr + (b.alt_end ? 12u : 0u) + meta_f * Out.nfaults;
		o = ((o + 7u) & ~7ull) + meta_s * Out.nsites;
		region_bytes += (o + 7u) & ~7ull;
		if (NLead < MAX_LEADERS) {
			LeadKey[NLead] = addr | th;
			LeadCode[NLead] = Out.code_used;
			LeadRegion[NLead++] = (uint32_t)((o + 7u) & ~7ull);
		}
	}
	Out.stats = 0;
	/* XB_OPT_CTRACE: leaders that are inlined calls' continuations [inferred: reached inline at run time] */
	qsort(ContKey, NCont, 4, cmp_u32);
	uint64_t cont_n = 0, cont_code = 0, cont_region = 0;
	for (uint32_t k = 0; k < NLead; k++)
		if (bsearch(&LeadKey[k], ContKey, NCont, 4, cmp_u32)) {
			cont_n++;
			cont_code += LeadCode[k];
			cont_region += LeadRegion[k];
		}
	printf("cont_leaders %llu\ncont_code_bytes %llu\ncont_region_bytes %llu\n", (unsigned long long)cont_n,
	       (unsigned long long)cont_code, (unsigned long long)cont_region);
	static const char *const names[XB_SZ_COUNT] = { "op", "addr", "check", "align", "access", "flags", "spill",
		"call", "exit", "ool_fault", "ool_exit", "ool_ic", "pad" };
	printf("blocks %llu\nlift_failed %llu\nemit_failed %llu\nguest_bytes %llu\nguest_insns %llu\n",
	       (unsigned long long)lifted, (unsigned long long)failed, (unsigned long long)emitfail,
	       (unsigned long long)gbytes, (unsigned long long)ginsns);
	printf("window_bad %llu\n", (unsigned long long)SweepBad);
	printf("callee_blocks %llu\ncallee_bytes %llu\ncsel %llu\n", (unsigned long long)CalleeBlocks,
	       (unsigned long long)CalleeBytes, (unsigned long long)CselN);
	printf("code_bytes %llu\nregion_bytes %llu\nfaults %llu\nsites %llu\n", (unsigned long long)code_bytes,
	       (unsigned long long)region_bytes, (unsigned long long)st.faults, (unsigned long long)st.sites);
	for (uint32_t c = 0; c < XB_SZ_COUNT; c++)
		printf("sz_%s %llu\n", names[c], (unsigned long long)st.insns[c]);
	return 0;
}

/* --dump (a debugging aid): stdin "A|T ADDR HEX" = guest bytes at ADDR (the block's first instruction); the block is
 * lifted (XJ_MAXI instructions at most) and emitted with XJ_OPTS, and its code printed as ".inst 0x..." lines with the
 * fault entries and sites as comments (feed to llvm-mc --disassemble or llvm-objdump) */
/* dump mode, XB_OPT_CTRACE: a callee inside the dumped bytes */
static const uint8_t *DumpBuf;
static uint32_t DumpBase, DumpN;
static int fetch_dump(void *u, uint32_t addr, uint32_t thumb, const uint8_t **code, uint32_t *avail)
{
	(void)u;
	if (addr - DumpBase >= DumpN || (addr & (thumb ? 1u : 3u)))
		return 0;
	*code = DumpBuf + (addr - DumpBase);
	*avail = DumpN - (addr - DumpBase);
	return 1;
}

static int dump_mode(void)
{
	char isa[4], hex[4096];
	unsigned addr;
	const char *mi = getenv("XJ_MAXI");
	uint32_t maxi = mi ? (uint32_t)strtoul(mi, 0, 0) : 64u;
	static uint8_t buf[2048];
	while (scanf("%3s %x %4095s", isa, &addr, hex) == 3) {
		uint32_t n = (uint32_t)strlen(hex) / 2;
		for (uint32_t i = 0; i < n && i < sizeof buf; i++)
			sscanf(hex + 2 * i, "%2hhx", &buf[i]);
		xi_block b;
		xi_init(&b, addr, isa[0] == 'T', Ops, 4096, Insns, 256);
		DumpBuf = buf;
		DumpBase = addr;
		DumpN = n;
		xi_lift_limits lim = { (uint16_t)maxi, XB_LIFT_OPTIONS(Opts), fetch_dump, 0 };
		xi_status st = xi_lift_block(buf, n, addr, isa[0] == 'T', &lim, &b);
		if (st != XI_OK) {
			printf("# lift failed %d\n", st);
			continue;
		}
		Out.code = Code;
		Out.code_size = CODE_SIZE - 64;
		Out.faults = Faults;
		Out.max_faults = 4096;
		Out.opts = Opts;
		Out.sites = Sites;
		Out.max_sites = 1024;
		Out.rstub = RStub;
		Out.lit = buf;
		Out.lit_lo = addr;
		Out.lit_hi = addr + n;
		xb_work w = { Work, sizeof Work };
		xb_status es = xb_a64_emit_block(&b, &Out, &w);
		printf("# block %08x %s: %u guest insns, status %d, %u bytes, body %u, %u faults, %u sites\n", addr, isa,
		       b.ninsns, es, Out.code_used, Out.body_insns, Out.nfaults, Out.nsites);
		for (uint32_t i = 0; i < b.nops; i++)
			printf("#   op %3u insn %2u %s\n", i, b.ops[i].insn, xi_opcode_name(b.ops[i].op));
		for (uint32_t k = 0; es == XB_OK && k < Out.code_used / 4; k++) {
			uint32_t wd;
			memcpy(&wd, Code + 4 * k, 4);
			printf(".inst 0x%08x  // %4x", wd, 4 * k);
			for (uint32_t f = 0; f < Out.nfaults; f++)
				if (Faults[f].host_off == 4 * k)
					printf(" fault insn %u reg x%u off %d", Faults[f].insn, Faults[f].addr_reg, Faults[f].addr_off);
			for (uint32_t f = 0; f < Out.nsites; f++)
				if (Sites[f].host_off == 4 * k)
					printf(" site kind %u key %08x", Sites[f].kind, Sites[f].key);
			printf("\n");
		}
	}
	return 0;
}

static int selftest(void)
{
	int bad = 0;
	for (uint32_t i = 0; i < XB_A64_NHELPERS; i++)
		if (!xb_a64_helpers[i]) {
			printf("FAIL helper %u is null\n", i);
			bad++;
		}
	/* a block that does not fit: an error return, never a write past the buffer */
	static const uint8_t code[] = { 0x02, 0x00, 0x91, 0xe0, 0x04, 0x10, 0x92, 0xe5, 0x00, 0x00, 0xa0, 0xe1 };
	xi_block b;
	xi_init(&b, 0x30001000, 0, Ops, 4096, Insns, 256);
	xi_lift_limits lim = { 8, 0, 0, 0 };
	if (xi_lift_block(code, sizeof code, 0x30001000, 0, &lim, &b) != XI_OK) {
		printf("FAIL lift\n");
		return 1;
	}
	static uint32_t small[64];
	for (uint32_t size = 0; size <= 64 * 4; size += 4) {
		for (uint32_t i = 0; i < 64; i++)
			small[i] = 0xdeadbeefu;
		xb_out o = { .code = (uint8_t *)small, .code_size = size, .faults = Faults, .max_faults = 4096, .opts = Opts,
		              .sites = Sites, .max_sites = 1024 };
		xb_work w = { Work, sizeof Work };
		xb_status st = xb_a64_emit_block(&b, &o, &w);
		for (uint32_t i = size / 4; i < 64; i++)
			if (small[i] != 0xdeadbeefu) {
				printf("FAIL write past a %u-byte buffer\n", size);
				bad++;
				break;
			}
		if (st != XB_OK && st != XB_FULL) {
			printf("FAIL status %d for a %u-byte buffer\n", st, size);
			bad++;
		}
	}
	xb_out o = { .code = Code, .code_size = CODE_SIZE, .faults = Faults, .max_faults = 0, .opts = Opts, .sites = Sites,
	              .max_sites = 1024 };	/* no room for a fault entry */
	xb_work w = { Work, sizeof Work };
	if (xb_a64_emit_block(&b, &o, &w) != XB_FULL) {
		printf("FAIL a full fault table must be XB_FULL\n");
		bad++;
	}
	xb_work tiny = { Work, 16 };
	o.max_faults = 4096;
	if (xb_a64_emit_block(&b, &o, &tiny) != XB_NO_WORK) {
		printf("FAIL a small work arena must be XB_NO_WORK\n");
		bad++;
	}
	if (low_mappings()) {
		printf("FAIL mappings below 4 GB besides the case memory\n");
		bad++;
	}
	printf("selftest failures %d\n", bad);
	return bad != 0;
}

int main(int argc, char **argv)
{
	setup();
	if (argc > 1 && !strcmp(argv[1], "--selftest"))
		return selftest();
	if (argc > 1 && !strcmp(argv[1], "--expansion"))
		return expansion();
	if (argc > 1 && !strcmp(argv[1], "--blocks"))
		return blocks_mode();
	if (argc > 1 && !strcmp(argv[1], "--dump"))
		return dump_mode();
	static xt_case c;
	static xt_result r[2];
	static xj_extra x[2];
	while (fread(&c, sizeof c, 1, stdin) == 1) {
		if (c.magic != XT_MAGIC_CASE)
			return 2;
		run_eval(&c, &r[0], &x[0]);
		run_jit(&c, &r[1], &x[1]);
		fwrite(r, sizeof r, 1, stdout);
		fwrite(x, sizeof x, 1, stdout);
	}
	/* XB_OPT_SVC_FAST: how many svc calls went on in the block, how many exec calls ran (stderr: the test reads it) */
	fprintf(stderr, "svc_fasts %lu exec_calls %u inlined %u csels %u\n", (unsigned long)Thr.svc_fasts, ExecCalls, Inlined,
	        Csels);
	return 0;
}

/* replay_jit: the JIT third of a block replay (hosted-arm64 P3a step 2, plan 8.2). An LP64 arm64 Linux program (static,
 * linked above 4 GB; run under qemu-aarch64 on the PC, tools/xlat/capture.py `jit`): maps the captured pages at their
 * own guest addresses with their rights, decodes and lifts the block (xi_lift_block), emits it with the a64 back end
 * (xb_a64_emit_block), runs it through xb_a64_run on the captured registers and prints the same JSON as replay_ir and
 * the native replay, so `capture.py replay` compares native, IR and JIT. An access outside the captured pages ends as
 * "uncaptured" (the capture was too small), as replay_ir does. An svc: the state at the svc is the result (the native
 * replay stops before it; exec results are never re-issued). Original work for qembian. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#include "xi.h"
#include "xb_a64.h"

typedef struct {
	char magic[8];
	uint32_t version, addr, thumb, nth;
	uint32_t r[16], cpsr, fpscr, has_vfp, npages;
	uint32_t code_addr, code_size, pad[2];
	uint64_t d[32];
} capture_header;

typedef struct { uint32_t addr, rights; uint8_t orig[4096]; } page;

static page *Pages;
static uint32_t NPages;
static uint32_t Uncaptured;
static uint8_t *Code;
static xb_out Out;
static xb_fault_entry Faults[1024];
static xr_thread Thr __attribute__((aligned(64)));

static page *find(uint32_t a)
{
	for (uint32_t i = 0; i < NPages; i++)
		if (a - Pages[i].addr < 4096)
			return &Pages[i];
	return NULL;
}

static int SvcSeen;
static xg_context SvcState;
static void on_exec(xg_context *ctx, uint32_t n)
{
	(void)n;
	if (!SvcSeen) {
		SvcSeen = 1;
		SvcState = *ctx;
		SvcState.r[15] -= (ctx->cpsr & XG_CPSR_T) ? 2 : 4;
	}
}

static void on_segv(int sig, siginfo_t *si, void *uv)
{
	(void)sig; (void)si;
	mcontext_t *mc = &((ucontext_t *)uv)->uc_mcontext;
	uint64_t pc = mc->pc;
	const xb_fault_entry *fe = 0;
	if (pc >= (uint64_t)(uintptr_t)Code && pc < (uint64_t)(uintptr_t)Code + Out.code_used)
		fe = xb_a64_find_fault(Faults, Out.nfaults, (uint32_t)(pc - (uint64_t)(uintptr_t)Code));
	if (!fe) {
		static const char m[] = "replay_jit: a fault outside the fault table\n";
		ssize_t w = write(2, m, sizeof m - 1);
		(void)w;
		_exit(4);
	}
	static xb_hostctx hc;
	memcpy(hc.x, mc->regs, sizeof hc.x);
	hc.pc = mc->pc;
	hc.pstate = mc->pstate;
	uint32_t a = xb_a64_fault_address(&hc, fe);
	static const uint8_t sz[] = { 1, 1, 2, 2, 4, 8 };
	uint32_t n = fe->kind < 6 ? sz[fe->kind] : 4;
	for (uint32_t i = 0; i < n; i++)
		if (!find(a + i)) {
			if (!Uncaptured)
				Uncaptured = a + i;
			if (n <= 4)
				a += i;
			break;
		}
	xb_a64_fault_resume(&hc, fe, &Thr, XG_EXC_DATA, a);
	mc->regs[0] = hc.x[0];
	mc->regs[1] = hc.x[1];
	mc->pc = hc.pc;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: replay_jit CAPTURE.xgc\n");
		return 2;
	}
	FILE *f = fopen(argv[1], "rb");
	capture_header h;
	if (!f || fread(&h, sizeof h, 1, f) != 1 || memcmp(h.magic, "XGCAP1", 6) || h.version != 1) {
		fprintf(stderr, "replay_jit: not a capture: %s\n", argv[1]);
		return 2;
	}
	NPages = h.npages;
	Pages = calloc(NPages, sizeof *Pages);
	for (uint32_t i = 0; i < NPages; i++) {
		uint32_t ph[2];
		if (fread(ph, 8, 1, f) != 1 || fread(Pages[i].orig, 4096, 1, f) != 1)
			return 3;
		Pages[i].addr = ph[0];
		Pages[i].rights = ph[1];
		uint8_t *p = mmap((void *)(uintptr_t)ph[0], 4096, PROT_READ | PROT_WRITE,
		                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
		if (p != (uint8_t *)(uintptr_t)ph[0]) {
			printf("{\"error\": \"cannot map the captured page %08x\"}\n", ph[0]);
			return 1;
		}
		memcpy(p, Pages[i].orig, 4096);
		if (!(ph[1] & XG_PAGE_WRITE))
			mprotect(p, 4096, PROT_READ);
	}
	fclose(f);
	static uint8_t code[8192];
	uint32_t avail = 0;
	while (avail < sizeof code) {
		page *p = find(h.addr + avail);
		if (!p) break;
		code[avail] = p->orig[(h.addr + avail) & 0xfff];
		avail++;
	}
	static xi_op ops[4096];
	static xi_insninfo insns[128];
	xi_block b;
	xi_init(&b, h.addr, (int)h.thumb, ops, 4096, insns, 128);
	xi_lift_limits lim = { 64, 0, 0, 0 };
	xi_status st = xi_lift_block(code, avail, h.addr, (int)h.thumb, &lim, &b);
	if (st != XI_OK) {
		printf("{\"error\": \"lift %s\"}\n", xi_status_name(st));
		return 1;
	}
	Code = mmap((void *)0x6000000000ull, 1 << 20, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	static uint64_t work[(XB_A64_WORK_BYTES(4096, 4096) + 7) / 8];
	xb_work w = { work, sizeof work };
	Out.code = Code;
	Out.code_size = 1 << 20;
	Out.faults = Faults;
	Out.max_faults = 1024;
	/* P3b: XJ_OPTS = the emitter's XB_OPT_* in hex (an unlinked exit / empty inline cache leaves as before) */
	static xb_exit_site sites[256];
	const char *eo = getenv("XJ_OPTS");
	Out.opts = eo ? (uint32_t)strtoul(eo, 0, 16) : 0;
	Out.sites = sites;
	Out.max_sites = 256;
	Thr.lookup = xb_a64_exit;
	Thr.svc = xb_a64_svc_exit;
	Thr.fault_stub = xb_a64_fault_stub;
	Thr.link_stub = xb_a64_link_stub;
	Thr.ic_miss = xb_a64_ic_miss;
	Thr.recheck_stub = xb_a64_recheck_stub;
	Thr.link_inline = xb_a64_link_inline;
	xb_status es = xb_a64_emit_block(&b, &Out, &w);
	if (es != XB_OK) {
		printf("{\"error\": \"emit %d\"}\n", es);
		return 1;
	}
	__builtin___clear_cache((char *)Code, (char *)Code + Out.code_used);
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_segv;
	sa.sa_flags = SA_SIGINFO | SA_NODEFER;
	sigaction(SIGSEGV, &sa, 0);
	sigaction(SIGBUS, &sa, 0);
	static xg_context c;
	memcpy(c.r, h.r, sizeof c.r);
	c.r[15] = h.addr;
	c.cpsr = (h.cpsr & (XG_CPSR_WRITABLE | XG_CPSR_T)) | XG_CPSR_USER;
	c.fpscr = h.fpscr;
	memcpy(c.d, h.d, sizeof c.d);
	Thr.ctx = &c;
	Thr.dispatch = xb_a64_exit;
	Thr.call = xb_a64_call;
	Thr.helpers = (const void *const *)xb_a64_helpers;
	Thr.exec = (void *)on_exec;
	uint32_t target;
	uint32_t why = xb_a64_run(&Thr, Code, &target);
	const char *reason = "branch";
	uint32_t ninsns = b.ninsns;
	if (SvcSeen) {
		c = SvcState;
		reason = "svc";
		ninsns = 0;
		for (uint32_t i = 0; i < b.ninsns; i++)
			if (b.insns[i].addr == c.r[15])
				ninsns = i;
	} else if (why == XB_EXIT_FAULT) {
		uint32_t exc = Thr.fault & 0xffu;
		reason = Uncaptured ? "uncaptured" : (exc == XG_EXC_UNDEF ? "undefined" : "fault");
		ninsns = Thr.fault >> 8;
	} else if (b.ninsns == lim.max_insns)
		reason = "limit";
	printf("{\"exit\": %u, \"thumb\": %u, \"reason\": \"%s\", \"insns\": %u, \"r\": [", c.r[15] & ~1u,
	       (c.cpsr & XG_CPSR_T) ? 1 : 0, reason, ninsns);
	for (int i = 0; i < 16; i++)
		printf("%s%u", i ? ", " : "", i == 15 ? (c.r[15] & ~1u) : c.r[i]);
	printf("], \"cpsr\": %u, \"d\": [", c.cpsr & 0xf80f0220u);
	for (int i = 0; i < 16; i++)
		printf("%s%llu", i ? ", " : "", (unsigned long long)c.d[i]);
	printf("], \"fpscr\": %u, \"writes\": [", c.fpscr);
	int first = 1;
	for (uint32_t k = 0; k < NPages; k++) {
		const uint8_t *now = (const uint8_t *)(uintptr_t)Pages[k].addr;
		for (uint32_t i = 0; i < 4096; ) {
			if (now[i] == Pages[k].orig[i]) { i++; continue; }
			uint32_t j = i;
			printf("%s[%u, \"", first ? "" : ", ", Pages[k].addr + i);
			while (j < 4096 && now[j] != Pages[k].orig[j])
				printf("%02x", now[j++]);
			printf("\"]");
			first = 0;
			i = j;
		}
	}
	printf("], \"uncaptured\": %u, \"host_insns\": %u, \"engine\": \"jit-a64\"}\n", Uncaptured, Out.body_insns);
	return 0;
}

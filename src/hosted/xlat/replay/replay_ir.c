/* replay_ir: the IR half of a block replay (hosted-arm64 P2, plan 8.2). A host program (tests and tools only, like the
 * evaluator): reads a capture (tools/xlat/capture.py format), decodes and lifts the block from the captured code
 * (xi_lift_block), runs it in the IR evaluator (xe_run) on the captured registers with the captured pages as memory, and
 * prints the result as the same JSON as capture.py's native replay, so `capture.py compare` can judge them.
 * An access outside the captured pages is reported (the capture was too small), never invented. The block stops before
 * an svc, as the native replay does (exec results are never re-issued). Original work for qembian. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xi.h"
#include "xe.h"
#include "guest.h"

typedef struct {
	char magic[8];
	uint32_t version, addr, thumb, nth;
	uint32_t r[16], cpsr, fpscr, has_vfp, npages;
	uint32_t code_addr, code_size, pad[2];
	uint64_t d[32];
} capture_header;

typedef struct { uint32_t addr, rights; uint8_t orig[4096], now[4096]; } page;

static page *Pages;
static uint32_t NPages;
static uint32_t Uncaptured;		/* the first address outside the capture the block touched, 0 none */

static page *find(uint32_t a)
{
	for (uint32_t i = 0; i < NPages; i++)
		if (a - Pages[i].addr < 4096)
			return &Pages[i];
	return NULL;
}

static int mem_read(void *u, uint32_t a, uint32_t size, uint32_t *v)
{
	(void)u;
	uint32_t x = 0;
	for (uint32_t i = 0; i < size; i++) {
		page *p = find(a + i);
		if (!p) {
			if (!Uncaptured) Uncaptured = a + i;
			return 1;
		}
		x |= (uint32_t)p->now[(a + i) & 0xfff] << (8 * i);
	}
	*v = x;
	return 0;
}

static int mem_write(void *u, uint32_t a, uint32_t size, uint32_t v)
{
	(void)u;
	for (uint32_t i = 0; i < size; i++) {
		page *p = find(a + i);
		if (!p || !(p->rights & XG_PAGE_WRITE)) {
			if (!p && !Uncaptured) Uncaptured = a + i;
			return 1;
		}
		p->now[(a + i) & 0xfff] = (uint8_t)(v >> (8 * i));
	}
	return 0;
}

static int SvcSeen;
static xg_context SvcState;
static void on_svc(void *u, xg_context *ctx, uint32_t n)
{
	(void)u; (void)n;
	if (!SvcSeen) {
		SvcSeen = 1;
		SvcState = *ctx;
		SvcState.r[15] -= (ctx->cpsr & XG_CPSR_T) ? 2 : 4;		/* the svc itself: the native replay stops there */
	}
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: replay_ir CAPTURE.xgc\n");
		return 2;
	}
	FILE *f = fopen(argv[1], "rb");
	capture_header h;
	if (!f || fread(&h, sizeof h, 1, f) != 1 || memcmp(h.magic, "XGCAP1", 6) || h.version != 1) {
		fprintf(stderr, "replay_ir: not a capture: %s\n", argv[1]);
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
		memcpy(Pages[i].now, Pages[i].orig, 4096);
	}
	fclose(f);
	/* the code from the captured pages, up to the end of its page or the next captured one */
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
	xg_context c;
	memset(&c, 0, sizeof c);
	memcpy(c.r, h.r, sizeof c.r);
	c.r[15] = h.addr;
	c.cpsr = (h.cpsr & (XG_CPSR_WRITABLE | XG_CPSR_T)) | XG_CPSR_USER;
	c.fpscr = h.fpscr;
	memcpy(c.d, h.d, sizeof c.d);
	xe_env env = { NULL, mem_read, mem_write, on_svc };
	static uint64_t temps[8192];
	xe_result r;
	if (xe_run(&b, &c, &env, temps, 8192, &r) != XE_OK) {
		printf("{\"error\": \"eval\"}\n");
		return 1;
	}
	const char *reason = "branch";
	uint32_t ninsns = r.insn + 1;
	if (SvcSeen) {
		c = SvcState;
		reason = "svc";
		ninsns = 0;
		for (uint32_t i = 0; i < b.ninsns; i++)
			if (b.insns[i].addr == c.r[15])
				ninsns = i;
	} else if (r.end == XE_FAULT) {
		reason = Uncaptured ? "uncaptured" : (r.exc == XG_EXC_UNDEF ? "undefined" : "fault");
		ninsns = r.insn;
	} else if (b.ninsns == lim.max_insns && r.insn + 1 == lim.max_insns)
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
	for (uint32_t k = 0; k < NPages; k++)
		for (uint32_t i = 0; i < 4096; ) {
			if (Pages[k].now[i] == Pages[k].orig[i]) { i++; continue; }
			uint32_t j = i;
			printf("%s[%u, \"", first ? "" : ", ", Pages[k].addr + i);
			while (j < 4096 && Pages[k].now[j] != Pages[k].orig[j])
				printf("%02x", Pages[k].now[j++]);
			printf("\"]");
			first = 0;
			i = j;
		}
	printf("], \"uncaptured\": %u, \"engine\": \"ir-eval\"}\n", Uncaptured);
	return 0;
}

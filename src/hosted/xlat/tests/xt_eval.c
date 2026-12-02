/* xt_eval.c: the IR side of the instruction-level differential test (plan 8.1 level 1), a hosted PC program: reads the
 * same xt_case records as xt_oracle, runs them through decode -> lift -> eval with the same memory map (the two filled
 * code regions, the scratch page, nothing else), block after block until a trap, and writes xt_result records.
 * Also: `xt_eval --lift` reads "A|T HEX" lines and prints per encoding how it lifts (coverage report).
 * Original work for qembian. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xt_case.h"
#include "xe.h"

static uint8_t arm_region[XT_REGION_SIZE], thumb_region[XT_REGION_SIZE], scratch[XT_SCRATCH_SIZE];

static uint8_t *where(uint32_t addr, uint32_t size)
{
	if (addr >= XT_ARM_REGION && addr + size <= XT_ARM_REGION + XT_REGION_SIZE && addr + size > addr)
		return arm_region + (addr - XT_ARM_REGION);
	if (addr >= XT_THUMB_REGION && addr + size <= XT_THUMB_REGION + XT_REGION_SIZE && addr + size > addr)
		return thumb_region + (addr - XT_THUMB_REGION);
	if (addr >= XT_SCRATCH_PAGE && addr + size <= XT_SCRATCH_PAGE + XT_SCRATCH_SIZE && addr + size > addr)
		return scratch + (addr - XT_SCRATCH_PAGE);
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

static uint32_t g_svc_count;
static void svc(void *u, xg_context *ctx, uint32_t n)
{
	(void)u;
	/* test exec call: r0 = n ^ r0, counted */
	ctx->r[0] ^= n;
	g_svc_count++;
}

static void fill(void)
{
	for (uint32_t i = 0; i < XT_REGION_SIZE; i += 4) {
		uint32_t w = XT_ARM_UDF;
		memcpy(arm_region + i, &w, 4);
	}
	for (uint32_t i = 0; i < XT_REGION_SIZE; i += 2) {
		uint16_t h = XT_THUMB_UDF;
		memcpy(thumb_region + i, &h, 2);
	}
}

static xi_op g_ops[4096];
static xi_insninfo g_insns[256];
static uint64_t g_temps[8192];

/* run one case: blocks until a trap */
static void run(const xt_case *c, xt_result *r)
{
	fill();
	uint8_t *code = where(c->code_addr, c->ncode);
	if (code)
		memcpy(code, c->code, c->ncode);
	memset(scratch, 0, sizeof scratch);
	memcpy(scratch + (XT_SCRATCH - XT_SCRATCH_PAGE), c->mem, XT_MEM);
	xg_context ctx;
	memset(&ctx, 0, sizeof ctx);
	memcpy(ctx.r, c->r, sizeof c->r);
	ctx.r[15] = c->code_addr;
	ctx.cpsr = (c->cpsr & 0xf80f0000u) | ((c->flags & 1u) ? XG_CPSR_T : 0) | XG_CPSR_USER;
	ctx.fpscr = c->fpscr;
	ctx.tpidrurw = c->tpidrurw;
	ctx.tpidruro = c->tpidruro;
	memcpy(ctx.d, c->d, sizeof c->d);
	xe_env env = { 0, rd, wr, svc };
	memset(r, 0, sizeof *r);
	r->magic = XT_MAGIC_RES;
	r->kind = XT_RUNAWAY;
	for (int blocks = 0; blocks < 256; blocks++) {
		uint32_t pc = ctx.r[15];
		int th = (ctx.cpsr & XG_CPSR_T) != 0;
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
			break;
		}
		xi_block b;
		xi_init(&b, pc, th, g_ops, 4096, g_insns, 256);
		xi_lift_limits lim = { 64, 0, 0, 0 };
		xi_status st = xi_lift_block(p, avail, pc, th, &lim, &b);
		if (st != XI_OK) {
			fprintf(stderr, "xt_eval: lift at %08x: %s\n", pc, xi_status_name(st));
			r->kind = XT_OTHER;
			r->pc = pc;
			r->fault_addr = st;
			break;
		}
		xe_result res;
		if (xe_run(&b, &ctx, &env, g_temps, 8192, &res) != XE_OK) {
			fprintf(stderr, "xt_eval: bad block at %08x\n", pc);
			r->kind = XT_OTHER;
			r->pc = pc;
			break;
		}
		if (res.end == XE_FAULT) {
			static const uint8_t k[] = { XT_SIGSEGV, XT_SIGSEGV, XT_SIGILL, XT_SIGTRAP, XT_SIGBUS };
			r->kind = res.exc < 5 ? k[res.exc] : XT_OTHER;
			r->pc = ctx.r[15];
			r->fault_addr = res.addr;
			break;
		}
	}
	memcpy(r->r, ctx.r, sizeof r->r);
	r->cpsr = ctx.cpsr & 0xf80f0220u;
	r->fpscr = ctx.fpscr;
	r->tpidrurw = ctx.tpidrurw;
	r->tpidruro = ctx.tpidruro;
	memcpy(r->d, ctx.d, sizeof r->d);
	memcpy(r->mem, scratch + (XT_SCRATCH - XT_SCRATCH_PAGE), XT_MEM);
}

/* --lift: one line per input "A|T HEX": status, helper flag, nops */
static int lift_report(void)
{
	char isa[4], hex[32];
	while (scanf("%3s %31s", isa, hex) == 2) {
		uint8_t buf[8];
		uint32_t n = (uint32_t)strlen(hex) / 2;
		for (uint32_t i = 0; i < n && i < 8; i++)
			sscanf(hex + 2 * i, "%2hhx", &buf[i]);
		xi_block b;
		xi_init(&b, 0x10000, isa[0] == 'T', g_ops, 4096, g_insns, 256);
		xi_lift_limits lim = { 1, 0, 0, 0 };
		xi_status st = xi_lift_block(buf, n, 0x10000, isa[0] == 'T', &lim, &b);
		xd_insn d;
		const char *opn = xd_decode(0x10000, isa[0] == 'T' ? XD_ISA_THUMB : XD_ISA_ARM, buf, n, 0, &d) == XD_OK ?
			xd_op_name(d.op) : "?";
		if (getenv("XT_DUMP"))
			for (uint32_t i = 0; i < b.nops; i++) {
				const xi_op *o = &g_ops[i];
				fprintf(stderr, "  %2u i%u %-12s w%u d%u,%u s%u,%u,%u,%u imm=%#x off=%d\n", i, o->insn,
				        xi_opcode_name(o->op), o->width, o->dst, o->dst2, o->src[0], o->src[1], o->src[2], o->src[3],
				        o->a.imm, o->a.mem.offset);
			}
		printf("%s %s %d %u\n", opn, xi_status_name(st), st == XI_OK ? g_insns[0].helper : 0, (unsigned)b.nops);
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--lift"))
		return lift_report();
	xt_case c;
	xt_result r;
	while (fread(&c, sizeof c, 1, stdin) == 1) {
		if (c.magic != XT_MAGIC_CASE)
			return 2;
		run(&c, &r);
		fwrite(&r, sizeof r, 1, stdout);
	}
	return 0;
}

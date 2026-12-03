/* xfz.c: the native core of the translator fuzzer (tools/xlat/fuzz/xfuzz.py, modes insn and block). One process per
 * worker, driven by text commands on stdin; it generates the cases (the 808 census and the decoder's enumerated
 * encodings, the same rules as xfuzz.py's gen_insn / gen_block and tests/xlat_insn_test.py's build_cases / fill_state),
 * runs the IR evaluator in this process (xt_eval.c, included), keeps the arm64 harness (qemu-aarch64 xj_harness
 * --stream) and the ARM1176 oracle (qemu-arm xt_oracle) running as long-lived children, and compares the results.
 * Only the candidates go back to Python (which recomputes the differences, applies the instruction-level excuses,
 * shrinks and records). Hosted PC program; original work for qembian.
 *
 * Commands (one line each):
 *   batch MODE SEED N OPTS BUMP ORACLE   MODE insn|block, SEED decimal, OPTS hex (XB_OPT_*), BUMP/ORACLE 0|1
 *     -> "done key=value ... cands=C crashes=-|WHO:CODE:INDEX,... err=-|WHO:CODE\n", then C candidate records
 *        (xfz_cand + case + 2 results + 2 extras, binary). crashes: a runner died (CODE = exit status, -signal) or hung
 *        ("timeout") on that case (the results read so far name it); it was started again and the batch went on.
 *        err: more than 16 crashes in a batch: no candidates; Python regenerates the batch with "gen" and bisects.
 *   gen MODE SEED N   -> "gen K\n", then K records (xt_case + oracle flag byte)
 *   quit
 * Every random choice comes from the batch seed (xoshiro256**): a (mode, seed, n) always gives the same cases.
 * argv: POOLS QEMU_ARM ORACLE QEMU_AARCH64 XJ_HARNESS */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define main xt_eval_main
#include "xt_eval.c"
#undef main

#include "xd.h"

/* ------------------------------------------------------------------ random numbers */

static uint64_t S[4];

static uint64_t splitmix(uint64_t *x)
{
	uint64_t z = (*x += 0x9e3779b97f4a7c15ull);
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

static void rseed(uint64_t seed)
{
	for (int i = 0; i < 4; i++)
		S[i] = splitmix(&seed);
}

static uint64_t rnext(void)
{
	uint64_t r = ((S[1] * 5) << 7 | (S[1] * 5) >> 57) * 9, t = S[1] << 17;
	S[2] ^= S[0];
	S[3] ^= S[1];
	S[1] ^= S[2];
	S[0] ^= S[3];
	S[2] ^= t;
	S[3] = S[3] << 45 | S[3] >> 19;
	return r;
}

static double rf(void) { return (double)(rnext() >> 11) * 0x1.0p-53; }
static uint32_t rbits(int n) { return n ? (uint32_t)(rnext() >> (64 - n)) : 0; }

static uint32_t rbelow(uint32_t n)	/* uniform in [0, n), n > 0 (Lemire, no modulo bias) */
{
	uint64_t m = (uint64_t)(uint32_t)rnext() * n;
	if ((uint32_t)m < n) {
		uint32_t t = -n % n;
		while ((uint32_t)m < t)
			m = (uint64_t)(uint32_t)rnext() * n;
	}
	return (uint32_t)(m >> 32);
}

#define CHOICE(a) ((a)[rbelow(sizeof(a) / sizeof((a)[0]))])

/* ------------------------------------------------------------------ encoding pools (written by xfuzz.py) */

typedef struct enc {
	uint8_t len, b[4];
} enc;

typedef struct pool {
	uint32_t ncls;
	uint32_t *cls_n;	/* encodings per class */
	enc **cls;
	uint32_t nenum;
	enc *en;
} pool;

static pool P[2];		/* 0 ARM, 1 Thumb */

static void die(const char *m)
{
	dprintf(3, "xfz: %s\n", m);
	exit(3);
}

static uint32_t rd32(FILE *f)
{
	uint32_t v;
	if (fread(&v, 4, 1, f) != 1)
		die("pools: short file");
	return v;
}

static void rdenc(FILE *f, enc *e)
{
	int n = fgetc(f);
	if (n != 2 && n != 4)
		die("pools: bad encoding length");
	e->len = (uint8_t)n;
	memset(e->b, 0, 4);
	if (fread(e->b, (size_t)n, 1, f) != 1)
		die("pools: short file");
}

static void load_pools(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		die("pools: cannot open");
	if (rd32(f) != 0x31504658u)	/* "XFP1" */
		die("pools: bad magic");
	for (int isa = 0; isa < 2; isa++) {
		pool *p = &P[isa];
		p->ncls = rd32(f);
		p->cls_n = calloc(p->ncls + 1, sizeof *p->cls_n);
		p->cls = calloc(p->ncls + 1, sizeof *p->cls);
		for (uint32_t c = 0; c < p->ncls; c++) {
			p->cls_n[c] = rd32(f);
			if (!p->cls_n[c])
				die("pools: empty class");
			p->cls[c] = calloc(p->cls_n[c], sizeof(enc));
			for (uint32_t i = 0; i < p->cls_n[c]; i++)
				rdenc(f, &p->cls[c][i]);
		}
		p->nenum = rd32(f);
		p->en = calloc(p->nenum + 1, sizeof(enc));
		for (uint32_t i = 0; i < p->nenum; i++)
			rdenc(f, &p->en[i]);
	}
	fclose(f);
}

/* ------------------------------------------------------------------ the generator (xfuzz.py Pools.pick, thumb_fix) */

static void thumb_fix(enc *e)
{
	uint32_t first = e->b[0] | (uint32_t)e->b[1] << 8;
	if (first >> 11 == 0x1d || first >> 11 == 0x1e || first >> 11 == 0x1f) {
		if (e->len < 4) {
			uint32_t h = rbits(16);
			e->b[2] = (uint8_t)h;
			e->b[3] = (uint8_t)(h >> 8);
			e->len = 4;
		}
		return;
	}
	e->len = 2;
}

static enc pick(int isa)
{
	pool *p = &P[isa];
	double c = rf();
	enc e;
	if (c < 0.45 && p->ncls) {
		uint32_t k = rbelow(p->ncls);	/* a class uniformly: rare classes as often as common ones */
		return p->cls[k][rbelow(p->cls_n[k])];
	}
	if (c < 0.75 && p->nenum)
		return p->en[rbelow(p->nenum)];
	if (c < 0.88 && p->ncls) {		/* a census encoding with 1-3 bits flipped */
		uint32_t k = rbelow(p->ncls);
		e = p->cls[k][rbelow(p->cls_n[k])];
		uint32_t flips = 1 + rbelow(3);
		for (uint32_t i = 0; i < flips; i++) {
			uint32_t bit = rbelow(8u * e.len);
			e.b[bit / 8] ^= (uint8_t)(1u << (bit % 8));
		}
		if (isa)
			thumb_fix(&e);
		return e;
	}
	if (!isa) {				/* a random word, mostly always-executed */
		uint32_t w = rbits(32);
		if (rf() < 0.7)
			w = (w & 0x0fffffffu) | 0xe0000000u;
		e.len = 4;
		memcpy(e.b, &w, 4);
		return e;
	}
	uint32_t h = rbits(16);
	e.len = 2;
	e.b[0] = (uint8_t)h;
	e.b[1] = (uint8_t)(h >> 8);
	e.b[2] = e.b[3] = 0;
	thumb_fix(&e);
	return e;
}

/* ------------------------------------------------------------------ random states (tests/xlat_insn_test.py) */

#define SCRATCH_WIN XT_SCRATCH

static const uint32_t REG_SPECIAL[] = { 0, 1, 2, 31, 32, 33, 0xffffffffu, 0x80000000u, 0x7fffffffu, 0xffff, 0x8000,
	0x7fff, 0xff, 0x80, 0xfffffffeu, 0x20000000u, 0xffff8000u };
static const double NICE_F64[] = { 0.0, -0.0, 1.0, -1.0, 0.5, 2.0, 3.0, 1e10, -1e-10, 1.5, 65536.0, 0.1, 4294967296.0,
	2147483648.0, -2147483649.0, 1e38, 3.4e38,	/* NICE_F32 ends here */
	1e300, -1e-300, 4503599627370496.5, 4294967295.5, -0.5, 0.49999999999999994 };
#define N_NICE_F32 17u
static const uint32_t SPECIAL32[] = { 0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7f800001u, 0xffc12345u, 0x00000001u,
	0x80400000u, 0x00800000u, 0x007fffffu };
static const uint64_t SPECIAL64[] = { 0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000000ull,
	0x7ff0000000000001ull, 0xfff8000012345678ull, 0x0000000000000001ull, 0x8008000000000000ull,
	0x0010000000000000ull, 0x000fffffffffffffull };
static const double MUL32[] = { 1, 1, 3, 0.25, 7.5, -1 };
static const double MUL64[] = { 1, 1, 3, 0.25, 7.5, -1, 1e-5 };

static uint32_t rnd_reg(void)
{
	double c = rf();
	if (c < 0.45)
		return rbits(32);
	if (c < 0.75)
		return rbelow(256);
	return CHOICE(REG_SPECIAL);
}

static uint32_t f32bits(double x)
{
	if (fabs(x) > 3.4028234663852886e38)
		return 0x7f800000u | (x < 0 ? 0x80000000u : 0);
	float f = (float)x;
	uint32_t v;
	memcpy(&v, &f, 4);
	return v;
}

static uint32_t rnd_single(void)
{
	double c = rf();
	if (c < 0.5)
		return f32bits(NICE_F64[rbelow(N_NICE_F32)] * CHOICE(MUL32));
	if (c < 0.65)
		return CHOICE(SPECIAL32);
	if (c < 0.8)
		return rbits(32);
	return rnd_reg();
}

static uint64_t rnd_double(void)
{
	double c = rf();
	if (c < 0.4) {
		double x = CHOICE(NICE_F64) * CHOICE(MUL64);
		uint64_t v;
		memcpy(&v, &x, 8);
		return v;
	}
	if (c < 0.55)
		return CHOICE(SPECIAL64);
	if (c < 0.7)
		return rnext();
	uint64_t lo = rnd_single();
	return lo | (uint64_t)rnd_single() << 32;
}

static uint32_t rnd_fpscr(void)	/* NZCV, DN, FZ, every rounding mode, random sticky flags; no traps, LEN/STRIDE 0 */
{
	uint32_t v = rbits(4) << 28 | rbits(2) << 24 | rbits(2) << 22;
	if (rf() < 0.5)
		v |= rbits(8) & 0x9fu;
	return v;
}

static uint32_t rnd_vector(int dbl)
{
	uint32_t stride = 1 + rbelow(2);
	uint32_t length = 1 + rbelow((dbl ? 4u : 8u) / stride);
	return (length - 1) << 16 | (stride == 2 ? 3u : 0u) << 20;
}

static uint32_t landing(int thumb)
{
	if (thumb)
		return (XT_THUMB_REGION + 0x400 + 2 * rbelow(0x300)) | 1;
	return XT_ARM_REGION + 0x400 + 4 * rbelow(0x180);
}

/* op classes */
static int is_dp(uint32_t op)
{
	switch (op) {
	case XD_OP_AND: case XD_OP_EOR: case XD_OP_SUB: case XD_OP_RSB: case XD_OP_ADD: case XD_OP_ADC:
	case XD_OP_SBC: case XD_OP_RSC: case XD_OP_ORR: case XD_OP_MOV: case XD_OP_BIC: case XD_OP_MVN:
		return 1;
	}
	return 0;
}

static int is_vec(uint32_t op)
{
	switch (op) {
	case XD_OP_VADD: case XD_OP_VSUB: case XD_OP_VMUL: case XD_OP_VNMUL: case XD_OP_VDIV: case XD_OP_VMLA:
	case XD_OP_VMLS: case XD_OP_VNMLA: case XD_OP_VNMLS: case XD_OP_VSQRT: case XD_OP_VMOV: case XD_OP_VABS:
	case XD_OP_VNEG:
		return 1;
	}
	return 0;
}

static int is_plain_mem(uint32_t op)
{
	switch (op) {
	case XD_OP_LDR: case XD_OP_STR: case XD_OP_LDRH: case XD_OP_STRH: case XD_OP_LDRSH: case XD_OP_LDRB:
	case XD_OP_STRB: case XD_OP_LDRSB: case XD_OP_LDRT: case XD_OP_STRT:
		return 1;
	}
	return 0;
}

static double VecP = 0.35;	/* XT_VEC_P */
static int TraceExcused;	/* XFZ_TRACE: every oracle difference on fd 3 (debugging) */
/* XFZ_TEST_CRASH=jit:N or oracle:N (tests/xlat_fuzz_test.py): case N of every batch reaches that runner with a broken
 * magic, so the runner exits on exactly that case (the crash path: located, the batch goes on) */
static char TestCrashWho[16];
static long TestCrashAt = -1;

/* fill_state: d = 0 for a block (no instruction-specific operands) */
static void fill_state(xt_case *c, int isa, const xd_insn *d, uint32_t code_addr, const uint8_t *code, uint32_t n)
{
	memset(c, 0, sizeof *c);
	c->magic = XT_MAGIC_CASE;
	c->flags = isa ? 1u : 0u;
	c->code_addr = code_addr;
	memcpy(c->code, code, n);
	if (isa) {
		uint32_t t = XT_THUMB_UDF | XT_THUMB_UDF << 16;
		memcpy(c->code + n, &t, 4);
	} else {
		uint32_t t = XT_ARM_UDF;
		memcpy(c->code + n, &t, 4);
	}
	c->ncode = n + 4;
	uint32_t *regs = c->r;
	for (int i = 0; i < 15; i++)
		regs[i] = rnd_reg();
	/* memory: random words, a third of them landing addresses (ldr pc / pop pc land in a filled region) */
	for (int i = 0; i < (int)XT_MEM; i += 8) {
		uint64_t w = rnext();
		memcpy(c->mem + i, &w, 8);
	}
	for (int i = 0; i < (int)XT_MEM; i += 4)
		if (rf() < 0.3) {
			uint32_t l = landing(rf() < 0.5);
			memcpy(c->mem + i, &l, 4);
		}
	uint32_t fl = d ? d->flags : 0, op = d ? d->op : XD_OP_COUNT;
	if (d && (fl & (XD_F_MEM_READ | XD_F_MEM_WRITE)) && !(fl & XD_F_LITERAL) && d->mem.base != 15) {
		uint32_t align = (op == XD_OP_LDRD || op == XD_OP_STRD || op == XD_OP_LDREXD || op == XD_OP_STREXD ||
		                  d->mem.size == 8) ? 8 : 4;
		uint32_t base = XT_SCRATCH + 0x200 + ((int32_t)rbelow(32) - 16) * (int32_t)align;
		if (is_plain_mem(op) && rf() < 0.15)
			base += 1 + rbelow(3);
		regs[d->mem.base] = base;
		if (d->mem.index != 255 && d->mem.index != 15 && d->mem.index != d->mem.base) {
			uint32_t k = rbelow(32);
			regs[d->mem.index] = k * (rf() < 0.8 ? 1 : 4);
		}
	}
	if (d && (op == XD_OP_BL_SUFFIX || op == XD_OP_BLX_SUFFIX))	/* the branch lands on a landing address */
		regs[14] = (landing(op == XD_OP_BL_SUFFIX) - d->imm) & ~1u;
	if (d && (op == XD_OP_BX || op == XD_OP_BLX_REG || op == XD_OP_BXJ) && d->rm != 15)
		regs[d->rm] = landing(rf() < 0.5);
	if (d && (fl & XD_F_WRITES_PC) && is_dp(op)) {
		if (d->rn != 255 && d->rn != 15)
			regs[d->rn] = landing(isa) & ~1u;
		if (d->rm != 255 && d->rm != 15 && d->rm != d->rn)
			regs[d->rm] = 4 * rbelow(8);
		if (d->shift.rs != 255 && d->shift.rs != 15)
			regs[d->shift.rs] = rbelow(4);
	}
	if (d && op == XD_OP_MSR && d->rm < 15)
		regs[d->rm] &= ~0x200u;		/* CPSR.E: big-endian data is not modelled */
	if (d && op == XD_OP_VMSR && d->rd < 15)
		regs[d->rd] = rnd_fpscr();
	c->cpsr = rbits(5) << 27 | rbits(4) << 16;
	c->fpscr = rnd_fpscr();
	if (d && is_vec(op) && rf() < VecP)
		c->fpscr |= rnd_vector(d->vdbl & 1);
	for (int i = 0; i < 16; i++)
		c->d[i] = rnd_double();
	c->tpidrurw = rbits(32);
	c->tpidruro = rbits(32);
}

/* forms named by the filters */
static int FormBlxSuffixOdd = -1, FormBlxSuffix = -1, FormT32Blx = -1;
static uint8_t FormHasCp[XD_FORM_COUNT], FormArmVm[XD_FORM_COUNT];

static void init_forms(void)
{
	for (int f = 0; f < XD_FORM_COUNT; f++) {
		const char *n = xd_form_name((uint32_t)f);
		if (!strcmp(n, "thumb.blx_suffix_odd"))
			FormBlxSuffixOdd = f;
		if (!strcmp(n, "thumb.blx_suffix"))
			FormBlxSuffix = f;
		if (!strcmp(n, "thumb32.blx"))
			FormT32Blx = f;
		FormHasCp[f] = strstr(n, "cp") != 0;
		FormArmVm[f] = !strncmp(n, "arm.vm", 6);
	}
	if (FormBlxSuffixOdd < 0 || FormBlxSuffix < 0 || FormT32Blx < 0)
		die("a form the filters name is missing from the decoder");
}

static int decode(int isa, uint32_t addr, const uint8_t *b, uint32_t n, xd_insn *d)
{
	return xd_decode(addr, isa ? XD_ISA_THUMB : XD_ISA_ARM, b, n, 0, d) == XD_OK;
}

static int unpred_pc(const xd_insn *d)	/* rt2: ldrd r14, [r1], -pc aborts qemu-arm (translate.c:266, 2026-12-03) */
{
	return (d->flags & XD_F_UNPREDICTABLE) && !(d->flags & XD_F_WRITES_PC) &&
	       (d->rd == 15 || d->rdhi == 15 || d->rdlo == 15 || d->rt2 == 15);
}

/* qemu-arm takes HLT #0x3c (Thumb 0xbabc) and HLT #0xf000 (ARM) as semihosting calls and aborts ("Unsupported
 * SemiHosting SWI"); the ARM1176 has no HLT (Undefined Instruction). xfuzz.py semihosting */
static int semihosting(const xd_insn *d)
{
	if (d->isa == XD_ISA_THUMB)
		return d->size == 2 && (d->raw & 0xffff) == 0xbabc;
	return (d->raw & 0x0fffffffu) == 0x010f0070u;	/* cond 0001 0000 imm12=0xf00 0111 imm4=0 */
}

static int privileged(const xd_insn *d)
{
	return d->undef == XD_UNDEF_PRIVILEGED && !FormHasCp[d->form] && !FormArmVm[d->form];
}

/* qemu-arm's linux-user emulates the FPA (as Linux's NWFPE) for a trapping ARM word in coprocessor space with
 * coprocessor 1 or 2 (qemu-11.1.3 linux-user/arm/cpu_loop.c emulate_arm_fpa11, nwfpe/fpa11.c EmulateAll), with state
 * kept per process: the ARM1176 has no FPA (Undefined Instruction), so the oracle is no reference there, and a case's
 * FPA load changed whether a later case's FPA instruction trapped (found 2026-12-03). xfuzz.py fpa_space */
static int fpa_space(const xd_insn *d)
{
	uint32_t cp = (d->raw >> 8) & 0xf;
	/* not SVC (bits 27:24 1111 with cond != 1111): it never takes the undefined-instruction path */
	return d->isa == XD_ISA_ARM && ((d->raw >> 26) & 3) == 3 && (cp == 1 || cp == 2) && d->op != XD_OP_SVC;
}

/* xfuzz.py oracle_safe: may this instruction run natively in the oracle's process? */
static int oracle_safe(const xd_insn *d, uint32_t size)
{
	if (fpa_space(d) || semihosting(d))
		return 0;
	if (d->op == XD_OP_SVC)
		return 0;
	if (d->op == XD_OP_SETEND && d->imm)
		return 0;
	if (d->op == XD_OP_MSR && ((d->imm & 2) || d->rm == 15))
		return 0;
	if (d->form == FormBlxSuffixOdd)
		return 0;
	if (privileged(d))
		return 0;
	if (unpred_pc(d))
		return 0;
	if ((d->flags & XD_F_BRANCH) && !(d->flags & XD_F_INDIRECT) && d->target >= 0x8000 && d->target < 0x200000)
		return 0;
	if (d->size != size)
		return 0;
	return 1;
}

/* xfuzz.py block_unsafe: an instruction a block leaves out (a NOP) */
static int block_unsafe(const xd_insn *d)
{
	uint32_t fl = d->flags;
	if ((fl & XD_F_MEM_WRITE) && d->mem.base == 15)
		return 1;
	if ((fl & XD_F_READS_PC) && !(fl & XD_F_BRANCH) && !(fl & XD_F_MEM_READ))
		return 1;
	if (d->op == XD_OP_BLX_IMM || d->op == XD_OP_BLX_SUFFIX || d->form == FormBlxSuffix || d->form == FormT32Blx)
		return 1;
	if ((d->op == XD_OP_BX || d->op == XD_OP_BLX_REG || d->op == XD_OP_BXJ) && d->rm == 15)
		return 1;
	return 0;
}

#define MAXN 4096
static xt_case Cases[MAXN];
static uint8_t Oracle[MAXN];

/* xfuzz.py gen_insn + tests/xlat_insn_test.py build_cases (one state per encoding) */
static uint32_t gen_insn(uint32_t n)
{
	uint32_t k = 0;
	for (uint32_t i = 0; i < n; i++) {
		int isa = rf() < 0.55 ? 0 : 1;
		enc e = pick(isa);
		xd_insn d0, d;
		if (!decode(isa, isa ? 0x30101000u : 0x30001000u, e.b, e.len, &d0) || d0.op == XD_OP_SVC)
			continue;
		int sw = (d0.flags & XD_F_ISA_SWITCH) != 0;
		int target_thumb = isa != sw;
		uint32_t region = target_thumb ? XT_THUMB_REGION : XT_ARM_REGION;
		uint32_t a = region + 0x1000 + rbelow(0x400) * 4;
		if (isa)
			a += 2 * rbelow(2);
		if (!decode(isa, a, e.b, e.len, &d))	/* again at the real address (branch targets, literals) */
			continue;
		if ((d.op == XD_OP_SETEND && d.imm) ||
		    (d.op == XD_OP_MSR && (d.flags & XD_F_MSR_IMM) && (d.imm & 2) && (d.imm3 & 0x200)) ||
		    (d.op == XD_OP_MSR && d.rm == 15))
			continue;	/* CPSR.E = 1: big-endian data (not modelled) */
		if (d.form == FormBlxSuffixOdd)
			continue;
		if (privileged(&d))
			continue;	/* exception returns: qemu-arm aborts */
		if (unpred_pc(&d))
			continue;
		if ((d.flags & XD_F_BRANCH) && !(d.flags & XD_F_INDIRECT) && a <= d.target && d.target < a + e.len + 4)
			continue;	/* a branch to itself or its own trap word */
		if ((d.flags & XD_F_BRANCH) && !(d.flags & XD_F_INDIRECT) && d.target >= 0x8000 && d.target < 0x200000)
			continue;	/* into the oracle's own image */
		fill_state(&Cases[k], isa, &d, a, e.b, e.len);
		Oracle[k] = !fpa_space(&d) && !semihosting(&d);	/* else jit vs eval only */
		k++;
	}
	return k;
}

static const uint8_t ARM_NOP[4] = { 0x00, 0x00, 0xa0, 0xe1 }, THUMB_NOP[2] = { 0xc0, 0x46 };

/* xfuzz.py bias_state */
static void bias_state(xt_case *c)
{
	static const uint32_t ends[] = { 4, 8, 12, 16, 2, 1 };
	for (int r = 0; r < 13; r++) {
		double x = rf();
		if (x < 0.35)
			c->r[r] = SCRATCH_WIN + 4 * rbelow(256);
		else if (x < 0.42)
			c->r[r] = SCRATCH_WIN + rbelow(1024);
		else if (x < 0.45)
			c->r[r] = 0x31001000u - CHOICE(ends);
	}
	if (rf() < 0.8)
		c->r[13] = SCRATCH_WIN + 0x300 + 8 * rbelow(16);
}

/* xfuzz.py seed_operands */
static void seed_operands(xt_case *c, const xd_insn *kept, uint32_t n)
{
	uint32_t done = 0;
	for (uint32_t i = 0; i < n; i++) {
		const xd_insn *d = &kept[i];
		int r = -1;
		uint32_t v = 0;
		if ((d->op == XD_OP_BX || d->op == XD_OP_BLX_REG || d->op == XD_OP_BXJ) && d->rm != 13 && d->rm != 15) {
			r = d->rm;
			v = landing(rf() < 0.5);
		} else if (d->op == XD_OP_VMSR && d->rd != 13 && d->rd != 15) {
			r = d->rd;
			v = rnd_fpscr();
		}
		if (r >= 0 && r < 15 && !(done & (1u << r))) {
			c->r[r] = v;
			done |= 1u << r;
		}
	}
}

/* xfuzz.py gen_block: sequences of instructions at their real addresses */
static uint32_t gen_block(uint32_t n)
{
	uint32_t k = 0;
	for (uint32_t i = 0; i < n; i++) {
		int isa = rf() < 0.5 ? 0 : 1;
		uint32_t want = 2 + rbelow(isa ? 23 : 14), cnt = 0, size = 0;
		enc code[32];
		while (cnt < want) {
			enc e = pick(isa);
			if (size + e.len > 60)
				break;
			code[cnt++] = e;
			size += e.len;
		}
		uint32_t base = (isa ? XT_THUMB_REGION : XT_ARM_REGION) + 0x1000 + 4 * rbelow(0x300);
		if (isa)
			base += 2 * rbelow(2);
		uint8_t final[64];
		xd_insn kept[32];
		uint32_t nk = 0, off = 0;
		int has_svc = 0;
		for (uint32_t j = 0; j < cnt; j++) {
			xd_insn d;
			int ok = decode(isa, base + off, code[j].b, code[j].len, &d);
			int svc = ok && d.op == XD_OP_SVC;
			has_svc |= svc;
			if ((!(ok && oracle_safe(&d, code[j].len)) && !svc) || (ok && block_unsafe(&d))) {
				/* not runnable natively: NOPs of the same size, addresses unchanged */
				for (uint32_t q = 0; q < code[j].len; q += isa ? 2 : 4)
					memcpy(final + off + q, isa ? THUMB_NOP : ARM_NOP, isa ? 2 : 4);
			} else {
				memcpy(final + off, code[j].b, code[j].len);
				kept[nk++] = d;
			}
			off += code[j].len;
		}
		if (!nk)
			continue;
		fill_state(&Cases[k], isa, 0, base, final, off);
		bias_state(&Cases[k]);
		seed_operands(&Cases[k], kept, nk);
		Oracle[k] = !has_svc;
		k++;
	}
	return k;
}

static uint32_t generate(const char *mode, uint64_t seed, uint32_t n)
{
	rseed(seed);
	if (n > MAXN)
		n = MAXN;
	if (!strcmp(mode, "insn"))
		return gen_insn(n);
	if (!strcmp(mode, "block"))
		return gen_block(n);
	die("unknown mode");
	return 0;
}

/* ------------------------------------------------------------------ runners (long-lived children) */

typedef struct runner {
	const char *name;
	char *argv[6];
	pid_t pid;
	int in, out;
	int timeout_ms;
	uint32_t seq;		/* the oracle's results carry their sequence number since the process started (pad) */
} runner;

static runner Jit = { "jit", { 0 }, 0, -1, -1, 120000, 0 }, Orc = { "oracle", { 0 }, 0, -1, -1, 60000, 0 };

static void stop_runner(runner *r)
{
	if (r->pid > 0) {
		kill(-r->pid, SIGKILL);		/* its process group: forks a case made (the oracle leads one) */
		kill(r->pid, SIGKILL);
		waitpid(r->pid, 0, 0);
	}
	if (r->in >= 0)
		close(r->in);
	if (r->out >= 0)
		close(r->out);
	r->pid = 0;
	r->in = r->out = -1;
}

static void start_runner(runner *r)
{
	int a[2], b[2];
	if (pipe2(a, O_CLOEXEC) || pipe2(b, O_CLOEXEC))
		die("pipe");
	pid_t pid = fork();
	if (pid < 0)
		die("fork");
	if (!pid) {
		prctl(PR_SET_PDEATHSIG, SIGKILL);	/* dies with this process */
		dup2(a[0], 0);
		dup2(b[1], 1);
		int nul = open("/dev/null", O_WRONLY);
		dup2(nul, 2);
		unsetenv("XJ_EPOCH_BUMP");
		unsetenv("XJ_OPTS");
		signal(SIGPIPE, SIG_DFL);
		execv(r->argv[0], r->argv);
		_exit(127);
	}
	close(a[0]);
	close(b[1]);
	r->pid = pid;
	r->seq = 0;
	r->in = a[1];
	r->out = b[0];
	fcntl(r->in, F_SETFL, O_NONBLOCK);
}

static int64_t now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* write inlen bytes, read outlen bytes; 0 = done, else err filled ("timeout" or the exit status) */
static int exchange(runner *r, const void *in, size_t inlen, void *out, size_t outlen, char *err, size_t errlen,
                    size_t *got)
{
	if (r->pid <= 0)
		start_runner(r);
	const uint8_t *ip = in;
	uint8_t *op = out;
	size_t wi = 0, ro = 0;
	int64_t deadline = now_ms() + r->timeout_ms;
	*got = 0;
	while (ro < outlen) {
		*got = ro;
		struct pollfd p[2];
		int np = 0;
		p[np].fd = r->out;
		p[np].events = POLLIN;
		np++;
		if (wi < inlen) {
			p[np].fd = r->in;
			p[np].events = POLLOUT;
			np++;
		}
		int64_t left = deadline - now_ms();
		if (left <= 0) {
			snprintf(err, errlen, "timeout");
			stop_runner(r);
			return 1;
		}
		int k = poll(p, (nfds_t)np, (int)left);
		if (k < 0 && errno == EINTR)
			continue;
		if (k <= 0)
			continue;
		if (np > 1 && (p[1].revents & (POLLOUT | POLLERR | POLLHUP))) {
			ssize_t w = write(r->in, ip + wi, inlen - wi);
			if (w > 0)
				wi += (size_t)w;
			else if (w < 0 && errno != EAGAIN && errno != EINTR)
				goto dead;
		}
		if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			ssize_t g = read(r->out, op + ro, outlen - ro);
			if (g > 0) {
				ro += (size_t)g;
				*got = ro;
			}
			else if (g == 0 || (errno != EAGAIN && errno != EINTR))
				goto dead;
		}
	}
	*got = ro;
	return 0;
dead:;
	int st = 0;
	kill(-r->pid, SIGKILL);	/* forks of a case (xt_oracle leads its process group) */
	kill(r->pid, SIGKILL);	/* a closed pipe on a live process: it is broken either way */
	waitpid(r->pid, &st, 0);
	r->pid = 0;
	if (WIFSIGNALED(st) && WTERMSIG(st) != SIGKILL)
		snprintf(err, errlen, "%d", -WTERMSIG(st));
	else if (WIFEXITED(st))
		snprintf(err, errlen, "%d", WEXITSTATUS(st));
	else
		snprintf(err, errlen, "-9");
	stop_runner(r);
	return 1;
}

/* ------------------------------------------------------------------ comparisons (xfuzz.py check_items) */

typedef struct xj_extra {
	uint32_t excl_valid, excl_addr, excl_size, status, blocks, faults_by_signal, host_insns, guest_insns, rechecks,
	    data_blocks;
} xj_extra;

typedef struct jit_rec {
	xt_result ev, jt;
	xj_extra xe, xj;
} jit_rec;

typedef struct xfz_cand {
	uint32_t magic;		/* "XFC1" */
	uint32_t pair;		/* 0 jit (a = arm64 eval, b = jit), 1 evalhost (a = PC eval, b = arm64 eval),
				 * 2 oracle (a = oracle, b = PC eval) */
	uint32_t index;		/* in the batch */
	uint32_t oracle;	/* the case's oracle flag */
} xfz_cand;

static jit_rec JitRes[MAXN];
static uint8_t JitOk[MAXN], NatOk[MAXN];	/* a result was read (the runner did not die on that case) */
static xt_result Ep[MAXN], Nat[MAXN];
static xt_case OrcIn[MAXN];
static uint32_t OrcIdx[MAXN];

static int in_scratch(uint32_t a) { return a >= XT_SCRATCH_PAGE && a < XT_SCRATCH_PAGE + XT_SCRATCH_SIZE; }

static int in_regions(uint32_t a)
{
	return (a >= XT_ARM_REGION && a < XT_ARM_REGION + XT_REGION_SIZE) ||
	       (a >= XT_THUMB_REGION && a < XT_THUMB_REGION + XT_REGION_SIZE) || in_scratch(a);
}

static int faulted(const xt_result *r) { return r->kind == XT_SIGSEGV || r->kind == XT_SIGBUS; }
static int left_regions(const xt_result *r) { return faulted(r) && !in_regions(r->fault_addr); }

static int same_state(const xt_result *a, const xt_result *b)	/* r, d, mem, tpidr, fpscr, cpsr, kind, pc */
{
	return a->kind == b->kind && a->pc == b->pc && a->cpsr == b->cpsr && a->tpidrurw == b->tpidrurw &&
	       a->tpidruro == b->tpidruro && a->fpscr == b->fpscr && !memcmp(a->r, b->r, sizeof a->r) &&
	       !memcmp(a->d, b->d, sizeof a->d) && !memcmp(a->mem, b->mem, sizeof a->mem);
}

/* xlat_a64_emit_test.py strict_differences: any difference */
/* data run as code that the case's own stores changed (an STM over the scratch page's next words): without an IMB the
 * old or the new code may run; a trace (XB_OPT_TRACE) lifted the old words before the store, the evaluator's next block
 * reads the new ones. A side ran a block from the scratch page and the case wrote its memory (xfuzz.py jit_diffs) */
static int data_code_changed(const xt_case *c, const jit_rec *j)
{
	return (j->xe.data_blocks || j->xj.data_blocks) &&
	       (memcmp(c->mem, j->ev.mem, sizeof c->mem) != 0 || memcmp(c->mem, j->jt.mem, sizeof c->mem) != 0);
}

static int jit_differs(const jit_rec *j)
{
	if (j->xe.status != j->xj.status)
		return 1;
	if (!same_state(&j->ev, &j->jt) || j->ev.fault_addr != j->jt.fault_addr)
		return 1;
	return j->xe.excl_valid != j->xj.excl_valid || j->xe.excl_addr != j->xj.excl_addr ||
	       j->xe.excl_size != j->xj.excl_size;
}

/* xlat_insn_test.py differences (FPSCR_CUMUL = 0: every fpscr bit compared) */
static int oracle_differs(const xt_result *nat, const xt_result *ev)
{
	if (nat->kind == XT_RUNAWAY && ev->kind == XT_RUNAWAY)
		return 0;
	if (faulted(nat) && nat->fault_addr != ev->fault_addr)
		return 1;
	return !same_state(nat, ev);
}

typedef struct counts {
	uint64_t cases, jit_compared, jit_runaway, evalhost_excused, oracle_compared, excused, ex_runaway, ex_block,
		ex_regions, cands_jit, cands_evalhost, cands_oracle;
} counts;

static uint8_t *Out;
static size_t OutLen, OutCap;

static void put(const void *p, size_t n)
{
	if (OutLen + n > OutCap) {
		OutCap = (OutLen + n) * 2;
		Out = realloc(Out, OutCap);
		if (!Out)
			die("out of memory");
	}
	memcpy(Out + OutLen, p, n);
	OutLen += n;
}

static void cand(uint32_t pair, uint32_t i, const xt_result *a, const xt_result *b, const xj_extra *xa,
                 const xj_extra *xb)
{
	static const xj_extra zero;
	xfz_cand h = { 0x31434658u, pair, i, Oracle[i] };
	put(&h, sizeof h);
	put(&Cases[i], sizeof Cases[i]);
	put(a, sizeof *a);
	put(b, sizeof *b);
	put(xa ? xa : &zero, sizeof zero);
	put(xb ? xb : &zero, sizeof zero);
}

static void write_all(int fd, const void *p, size_t n)
{
	const uint8_t *b = p;
	while (n) {
		ssize_t w = write(fd, b, n);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			exit(4);	/* the worker is gone */
		b += w;
		n -= (size_t)w;
	}
}

/* the runner crashes of a batch: "who:code:index,..." (index in the batch); 0 = too many, the batch is given up */
static char Crashes[1024];
static int NCrashes;

static int crash(const char *who, const char *code, uint32_t index)
{
	if (++NCrashes > 16)
		return 0;
	size_t l = strlen(Crashes);
	snprintf(Crashes + l, sizeof Crashes - l, "%s%s:%s:%u", l ? "," : "", who, code, index);
	return 1;
}

static void batch(const char *mode, uint64_t seed, uint32_t n, uint32_t opts, uint32_t bump, int want_oracle)
{
	uint32_t k = generate(mode, seed, n);
	Crashes[0] = 0;
	NCrashes = 0;
	int block = !strcmp(mode, "block");
	counts c = { 0 };
	char err[64] = "-", e2[48];
	OutLen = 0;
	c.cases = k;
	if (k) {
		/* the runners answer case by case: when one dies (or hangs), the results read so far name the case; it is
		 * reported, the runner started again and the batch goes on after it */
		struct { uint32_t magic, opts, bump, n; } h = { 0x31424a58u, opts, bump, 0 };
		static uint8_t inbuf[16 + MAXN * sizeof(xt_case)];
		memset(JitOk, 0, k);
		for (uint32_t q = 0; q < k;) {
			h.n = k - q;
			memcpy(inbuf, &h, sizeof h);
			memcpy(inbuf + sizeof h, Cases + q, (k - q) * sizeof(xt_case));
			if (!strcmp(TestCrashWho, "jit") && TestCrashAt >= (long)q && TestCrashAt < (long)k)
				((xt_case *)(inbuf + sizeof h))[TestCrashAt - q].magic = 0;
			size_t got;
			int bad = exchange(&Jit, inbuf, sizeof h + (k - q) * sizeof(xt_case), JitRes + q,
			                   (k - q) * sizeof(jit_rec), e2, sizeof e2, &got);
			uint32_t done = bad ? (uint32_t)(got / sizeof(jit_rec)) : k - q;
			memset(JitOk + q, 1, done);
			if (!bad)
				break;
			if (!crash("jit", e2, q + done)) {
				snprintf(err, sizeof err, "jit:%s", e2);
				goto reply;
			}
			q += done + 1;
		}
		for (uint32_t i = 0; i < k; i++)
			run(&Cases[i], &Ep[i]);
		uint32_t no = 0;
		if (want_oracle) {
			for (uint32_t i = 0; i < k; i++)
				if (Oracle[i]) {
					OrcIdx[no] = i;
					OrcIn[no] = Cases[i];
					if (!strcmp(TestCrashWho, "oracle") && TestCrashAt == (long)i)
						OrcIn[no].magic = 0;
					no++;
				}
			memset(NatOk, 0, no);
			for (uint32_t q = 0; q < no;) {
				size_t got;
				int bad = exchange(&Orc, OrcIn + q, (no - q) * sizeof(xt_case), Nat + q,
				                   (no - q) * sizeof(xt_result), e2, sizeof e2, &got);
				uint32_t done = bad ? (uint32_t)(got / sizeof(xt_result)) : no - q;
				/* each result is the next one the oracle made: a case's system call (a fork reading the same stdin,
				 * a read or write on the pipes) is a desync, the oracle's environment (xt_oracle.c g_seq) */
				for (uint32_t j = 0; j < done; j++)
					if (Nat[q + j].magic != XT_MAGIC_RES || Nat[q + j].pad != Orc.seq++) {
						stop_runner(&Orc);
						snprintf(e2, sizeof e2, "desync");
						done = j;
						bad = 1;
						break;
					}
				memset(NatOk + q, 1, done);
				if (!bad)
					break;
				if (!crash("oracle", e2, OrcIdx[q + done])) {
					snprintf(err, sizeof err, "oracle:%s", e2);
					goto reply;
				}
				q += done + 1;
			}
		}
		for (uint32_t i = 0; i < k; i++) {
			const jit_rec *j = &JitRes[i];
			if (!JitOk[i])
				continue;
			c.jit_compared++;
			if (j->ev.kind == XT_RUNAWAY || j->jt.kind == XT_RUNAWAY ||
			    (in_scratch(j->ev.pc) && in_scratch(j->jt.pc)) || data_code_changed(&Cases[i], j))
				c.jit_runaway++;
			else if (jit_differs(j)) {
				c.cands_jit++;
				cand(0, i, &j->ev, &j->jt, &j->xe, &j->xj);
			}
			if (!same_state(&Ep[i], &j->ev) || Ep[i].fault_addr != j->ev.fault_addr) {
				if (left_regions(&Ep[i]) || left_regions(&j->ev))
					c.evalhost_excused++;
				else {
					c.cands_evalhost++;
					cand(1, i, &Ep[i], &j->ev, 0, 0);
				}
			}
		}
		for (uint32_t q = 0; q < no; q++) {
			uint32_t i = OrcIdx[q];
			if (!NatOk[q])
				continue;
			c.oracle_compared++;
			const xt_result *nat = &Nat[q], *ev = &Ep[i];
			if (!oracle_differs(nat, ev))
				continue;
			if (TraceExcused)
				dprintf(3, "xfz: oracle diff %u kind %u/%u pc %08x/%08x\n", i, nat->kind, ev->kind, nat->pc, ev->pc);
			/* xfuzz.py block_excuse's first rules (the rest need the decoded instructions: Python) */
			const xt_case *cs = &Cases[i];
			if (nat->kind == XT_RUNAWAY || ev->kind == XT_RUNAWAY) {
				c.excused++;
				c.ex_runaway++;
			} else if (block && !(nat->pc >= cs->code_addr && nat->pc < cs->code_addr + cs->ncode &&
			                      ev->pc >= cs->code_addr && ev->pc < cs->code_addr + cs->ncode)) {
				c.excused++;
				c.ex_block++;
			} else if (left_regions(ev) || left_regions(nat)) {
				c.excused++;
				c.ex_regions++;
			} else {
				c.cands_oracle++;
				cand(2, i, nat, ev, 0, 0);
			}
		}
	}
reply:;
	int failed = strcmp(err, "-") != 0;
	char line[512];
	int len = snprintf(line, sizeof line,
	                   "done cases=%llu jit_compared=%llu jit_runaway=%llu evalhost_excused=%llu "
	                   "oracle_compared=%llu excused=%llu excused_runaway=%llu excused_block=%llu "
	                   "excused_regions=%llu cands=%llu crashes=%s err=%s\n",
	                   (unsigned long long)c.cases, (unsigned long long)(failed ? 0 : c.jit_compared),
	                   (unsigned long long)c.jit_runaway, (unsigned long long)c.evalhost_excused,
	                   (unsigned long long)(failed ? 0 : c.oracle_compared), (unsigned long long)c.excused,
	                   (unsigned long long)c.ex_runaway, (unsigned long long)c.ex_block,
	                   (unsigned long long)c.ex_regions,
	                   (unsigned long long)(failed ? 0 : c.cands_jit + c.cands_evalhost + c.cands_oracle),
	                   Crashes[0] ? Crashes : "-", err);
	write_all(1, line, (size_t)len);
	if (!failed)
		write_all(1, Out, OutLen);
}

static void gen_cmd(const char *mode, uint64_t seed, uint32_t n)
{
	uint32_t k = generate(mode, seed, n);
	char line[64];
	int len = snprintf(line, sizeof line, "gen %u\n", k);
	OutLen = 0;
	for (uint32_t i = 0; i < k; i++) {
		put(&Cases[i], sizeof Cases[i]);
		put(&Oracle[i], 1);
	}
	write_all(1, line, (size_t)len);
	write_all(1, Out, OutLen);
}

int main(int argc, char **argv)
{
	/* fd 3: diagnostics (the evaluator writes its lift notes to stderr: those go nowhere) */
	if (dup2(2, 3) < 0)
		return 3;
	int nul = open("/dev/null", O_WRONLY);
	dup2(nul, 2);
	if (argc != 6) {
		dprintf(3, "usage: xfz POOLS QEMU_ARM ORACLE QEMU_AARCH64 XJ_HARNESS\n");
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	const char *vp = getenv("XT_VEC_P");
	if (vp)
		VecP = atof(vp);
	TraceExcused = getenv("XFZ_TRACE") != 0;
	const char *tc = getenv("XFZ_TEST_CRASH");
	if (tc && sscanf(tc, "%15[a-z]:%ld", TestCrashWho, &TestCrashAt) != 2)
		die("XFZ_TEST_CRASH: who:index");
	load_pools(argv[1]);
	init_forms();
	fill();
	Orc.argv[0] = argv[2];
	Orc.argv[1] = "-cpu";
	Orc.argv[2] = "arm1176";
	Orc.argv[3] = argv[3];
	Orc.argv[4] = 0;
	Jit.argv[0] = argv[4];
	Jit.argv[1] = argv[5];
	Jit.argv[2] = "--stream";
	Jit.argv[3] = 0;
	char cmd[256], mode[16];
	while (fgets(cmd, sizeof cmd, stdin)) {
		unsigned long long seed;
		unsigned n, opts, bump, want;
		if (sscanf(cmd, "batch %15s %llu %u %x %u %u", mode, &seed, &n, &opts, &bump, &want) == 6)
			batch(mode, seed, n, opts, bump, (int)want);
		else if (sscanf(cmd, "gen %15s %llu %u", mode, &seed, &n) == 3)
			gen_cmd(mode, seed, n);
		else if (!strncmp(cmd, "quit", 4))
			break;
		else
			die("bad command");
	}
	stop_runner(&Jit);
	stop_runner(&Orc);
	return 0;
}

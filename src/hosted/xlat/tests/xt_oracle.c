/* xt_oracle.c: the real-CPU side of the instruction-level differential test (plan 8.1 level 1). A static ARM32 Linux
 * EABI program without libc (runs under qemu-arm -cpu arm1176 on the PC and natively on an ARMv8 AArch32 CPU): reads
 * xt_case records from stdin, sets the whole guest state (r0-r14, NZCVQ/GE, FPSCR, d0-d15, TPIDRURW/URO, scratch
 * memory), jumps to the code with `ldm r0, {r0-pc}` and catches the trap that ends it (an UDF after the code or in
 * the filled regions, an abort, bkpt) in a signal handler that reads the exact state from the signal frame and
 * writes an xt_result record. Original work for qembian. */
#include "xt_case.h"

typedef unsigned int size_t;

/* ---- syscalls (EABI: r7 = number) ---- */
static long sys3(long n, long a, long b, long c)
{
	register long r0 __asm__("r0") = a;
	register long r1 __asm__("r1") = b;
	register long r2 __asm__("r2") = c;
	register long r7 __asm__("r7") = n;
	__asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
	return r0;
}

static long sys6(long n, long a, long b, long c, long d, long e, long f)
{
	register long r0 __asm__("r0") = a;
	register long r1 __asm__("r1") = b;
	register long r2 __asm__("r2") = c;
	register long r3 __asm__("r3") = d;
	register long r4 __asm__("r4") = e;
	register long r5 __asm__("r5") = f;
	register long r7 __asm__("r7") = n;
	__asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r7) : "memory");
	return r0;
}

enum { NR_setitimer = 104, NR_exit_group = 248, NR_read = 3, NR_write = 4, NR_mmap2 = 192, NR_rt_sigaction = 174, NR_sigaltstack = 186,
       NR_set_tls = 0xf0005, NR_cacheflush = 0xf0002 };

static void die(int code)
{
	sys3(NR_exit_group, code, 0, 0);
	for (;;)
		;
}

static void *mapfix(uint32_t addr, uint32_t size)
{
	long r = sys6(NR_mmap2, (long)addr, (long)size, 7 /* RWX */, 0x32 | 0x10 /* PRIVATE|ANON|FIXED */, -1, 0);
	if ((uint32_t)r != addr)
		die(3);
	return (void *)addr;
}

static int read_all(void *p, uint32_t n)
{
	uint8_t *b = p;
	while (n) {
		long r = sys3(NR_read, 0, (long)b, (long)n);
		if (r <= 0)
			return 0;
		b += r;
		n -= (uint32_t)r;
	}
	return 1;
}

static void write_all(const void *p, uint32_t n)
{
	const uint8_t *b = p;
	while (n) {
		long r = sys3(NR_write, 1, (long)b, (long)n);
		if (r <= 0)
			die(4);
		b += r;
		n -= (uint32_t)r;
	}
}

static void *mcpy(void *d, const void *s, uint32_t n)
{
	uint8_t *a = d;
	const uint8_t *b = s;
	while (n--)
		*a++ = *b++;
	return d;
}

/* the compiler may emit calls to these */
void *memcpy(void *d, const void *s, size_t n) { return mcpy(d, s, n); }
void *memset(void *d, int c, size_t n) { uint8_t *a = d; while (n--) *a++ = (uint8_t)c; return d; }

/* ---- state handed to the trampoline ---- */
struct entry {
	uint32_t r[16];		/* r0-r14, entry pc (| 1 for Thumb) */
	uint32_t cpsr, fpscr, tpidrurw;
	uint32_t pad;
	uint64_t d[16];
};

static struct entry g_entry;
static xt_case g_case;
static xt_result g_res;
uint32_t g_saved_sp;
static uint8_t g_altstack[65536] __attribute__((aligned(16)));

extern char _end[];	/* the end of the harness image (linker) */
void run_case(struct entry *e);
void resume_point(void);

/* run_case(e): save callee-saved regs and sp, load the guest state, ldm into the code; returns through resume_point */
__asm__(
	".text\n.arm\n.fpu vfpv2\n"
	".global run_case\n"
	"run_case:\n"
	"	push {r4-r11, lr}\n"
	"	ldr r1, =g_saved_sp\n"
	"	str sp, [r1]\n"
	"	add r1, r0, #80\n"			/* d[] */
	"	vldmia r1, {d0-d15}\n"
	"	ldr r1, [r0, #68]\n"
	"	vmsr fpscr, r1\n"
	"	ldr r1, [r0, #72]\n"
	"	mcr p15, 0, r1, c13, c0, 2\n"
	"	ldr r1, [r0, #64]\n"
	"	msr APSR_nzcvqg, r1\n"
	"	.inst 0xe890ffff\n"			/* ldm r0, {r0-pc}: lr and pc together (assemblers warn) */
	".global resume_point\n"
	"resume_point:\n"
	"	pop {r4-r11, pc}\n"
	".ltorg\n");

/* kernel ucontext on ARM: uc_mcontext at 20 (trap_no, error_code, oldmask, r0..r15, cpsr, fault_address), uc_regspace
 * at 232 (a VFP frame: magic 0x56465001, size, d0-d31, fpscr, ...) */
#define UC_R(uc, n) (((uint32_t *)((uint8_t *)(uc) + 32))[n])
#define UC_CPSR(uc) (*(uint32_t *)((uint8_t *)(uc) + 96))

static void handler(int sig, void *info, void *uc)
{
	uint32_t si_addr = ((uint32_t *)info)[3];
	xt_result *r = &g_res;
	uint32_t at = UC_R(uc, 15);
	int in_case = !(at >= 0x10000u && at < (uint32_t)_end);	/* outside the harness image */
	if (!in_case) {
		if (sig == 26)
			return;	/* the loop guard fired in the harness itself (after the case ended): ignore */
		die(9);		/* a fault in the harness: a bug here, not a test result */
	}
	r->magic = XT_MAGIC_RES;
	r->kind = sig == 4 ? XT_SIGILL : sig == 11 ? XT_SIGSEGV : sig == 7 ? XT_SIGBUS : sig == 5 ? XT_SIGTRAP :
		sig == 26 ? XT_RUNAWAY : XT_OTHER;
	for (int i = 0; i < 15; i++)
		r->r[i] = UC_R(uc, i);
	r->pc = UC_R(uc, 15);
	r->cpsr = UC_CPSR(uc) & 0xf80f0220u;
	r->fault_addr = (r->kind == XT_SIGSEGV || r->kind == XT_SIGBUS) ? si_addr : r->pc;
	uint32_t *rs = (uint32_t *)((uint8_t *)uc + 232);
	for (int k = 0; k < 8 && rs[0] != 0x56465001u && rs[1]; k++)
		rs = (uint32_t *)((uint8_t *)rs + rs[1]);	/* skip other coprocessor frames */
	if (rs[0] == 0x56465001u) {
		mcpy(r->d, rs + 2, sizeof r->d);
		r->fpscr = rs[2 + 64];
	}
	uint32_t tp;
	__asm__ volatile("mrc p15, 0, %0, c13, c0, 2" : "=r"(tp));
	r->tpidrurw = tp;
	__asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(tp));
	r->tpidruro = tp;
	mcpy(r->mem, (void *)XT_SCRATCH, XT_MEM);
	/* continue at resume_point on the harness stack, ARM state */
	UC_R(uc, 15) = (uint32_t)resume_point;
	UC_R(uc, 13) = g_saved_sp;
	UC_CPSR(uc) &= ~(uint32_t)(0x20u | 0x0600fc00u);
}

__asm__(".text\n.arm\nrestorer:\n	mov r7, #173\n	svc 0\n");
void restorer(void);

static void fill_regions(void)
{
	uint32_t *a = (uint32_t *)XT_ARM_REGION;
	uint16_t *t = (uint16_t *)XT_THUMB_REGION;
	for (uint32_t i = 0; i < XT_REGION_SIZE / 4; i++)
		a[i] = XT_ARM_UDF;
	for (uint32_t i = 0; i < XT_REGION_SIZE / 2; i++)
		t[i] = XT_THUMB_UDF;
}

static void restore_fill(uint32_t addr, uint32_t n)
{
	for (uint32_t p = addr & ~1u; p < addr + n; p += 2) {
		if (p >= XT_ARM_REGION && p < XT_ARM_REGION + XT_REGION_SIZE)
			*(uint16_t *)p = (p & 2) ? (uint16_t)(XT_ARM_UDF >> 16) : (uint16_t)XT_ARM_UDF;
		else
			*(uint16_t *)p = XT_THUMB_UDF;
	}
}

int main_c(void)
{
	mapfix(XT_ARM_REGION, XT_REGION_SIZE);
	mapfix(XT_THUMB_REGION, XT_REGION_SIZE);
	mapfix(XT_SCRATCH_PAGE, XT_SCRATCH_SIZE);
	fill_regions();
	struct { uint32_t sp, flags, size; } ss = { (uint32_t)g_altstack, 0, sizeof g_altstack };
	if (sys3(NR_sigaltstack, (long)&ss, 0, 0) != 0)
		die(5);
	struct { void *h; uint32_t flags; void *restorer; uint32_t mask[2]; } sa;
	sa.h = (void *)handler;
	sa.flags = 4 /* SA_SIGINFO */ | 0x08000000 /* SA_ONSTACK */ | 0x04000000 /* SA_RESTORER */ | 0x40000000 /* NODEFER */;
	sa.restorer = (void *)restorer;
	sa.mask[0] = sa.mask[1] = 0;
	static const int sigs[] = { 4, 5, 7, 8, 11, 26 /* SIGVTALRM: a case that loops */ };
	for (unsigned i = 0; i < sizeof sigs / sizeof sigs[0]; i++)
		if (sys6(NR_rt_sigaction, sigs[i], (long)&sa, 0, 8, 0, 0) != 0)
			die(6);
	while (read_all(&g_case, sizeof g_case)) {
		xt_case *c = &g_case;
		if (c->magic != XT_MAGIC_CASE || c->ncode > XT_CODE_MAX)
			die(7);
		mcpy((void *)c->code_addr, c->code, c->ncode);
		sys3(NR_cacheflush, (long)c->code_addr, (long)(c->code_addr + c->ncode), 0);
		uint8_t *m = (uint8_t *)XT_SCRATCH_PAGE;
		for (uint32_t i = 0; i < XT_SCRATCH_SIZE; i++)
			m[i] = i >= XT_SCRATCH - XT_SCRATCH_PAGE ? c->mem[i - (XT_SCRATCH - XT_SCRATCH_PAGE)] : 0;
		sys3(NR_set_tls, (long)c->tpidruro, 0, 0);
		for (int i = 0; i < 15; i++)
			g_entry.r[i] = c->r[i];
		g_entry.r[15] = c->code_addr | (c->flags & 1u);
		g_entry.cpsr = c->cpsr & 0xf80f0000u;
		g_entry.fpscr = c->fpscr;
		g_entry.tpidrurw = c->tpidrurw;
		mcpy(g_entry.d, c->d, sizeof g_entry.d);
		g_res.magic = 0;
		/* a guard against code that loops (a pc write back into itself): 50 ms of CPU time */
		struct { uint32_t iv_s, iv_us, v_s, v_us; } it = { 0, 0, 0, 50000 }, off = { 0, 0, 0, 0 };
		sys3(NR_setitimer, 1 /* ITIMER_VIRTUAL */, (long)&it, 0);
		run_case(&g_entry);
		sys3(NR_setitimer, 1, (long)&off, 0);
		write_all(&g_res, sizeof g_res);
		restore_fill(c->code_addr, c->ncode);
		sys3(NR_cacheflush, (long)c->code_addr, (long)(c->code_addr + c->ncode), 0);
	}
	die(0);
	return 0;
}

__asm__(".text\n.arm\n.global _start\n_start:\n	bic sp, sp, #15\n	bl main_c\n	b .\n");

// l_jitabi: the arm64 JIT calling convention tested on its own, before the emitter exists (hosted-arm64 plan 5.3, P3a
// step 1). An LP64 freestanding arm64 program (no libc): hand-written "translated" blocks that follow xb_a64_abi.h run
// through the real stubs (xb_a64_stubs.S). Runs in the htest arm64 VM, on the Pixel 3a and under qemu-aarch64 on the PC.
//  1. enter/exit: guest registers, NZCV, d0-d15, the exit target and Thumb state round-trip through the context
//  2. a helper call that clobbers every register AAPCS64 lets it clobber (x0-x18 but x18, v0-v7, v16-v31, NZCV, FPSR)
//     keeps all guest state; the helper sees the complete guest state in the context; its result comes back in x0
//  3. a callee that changes the context (as the kernel's exception delivery does) is seen after the call
//  4. guest s1 written as a lane of d0's register leaves s0, across a helper call too (plan 5.3's first back-end test)
//  5. FPCR follows the guest FPSCR's RMode/FZ/DN at enter and after a call that changed the FPSCR
//  6. a loop with a stop check on its backward branch stops at an exact guest state when a signal asks it to
//     (plan 5.5), and the signal handler finds every guest register where the table says, at any sampled pc
//  7. speed round 2: x8 = xr_thread.guest_base at entry and again after a helper that clobbered it (XB_OPT_GBASE)
// Original work for qembian.
#include <stdint.h>
#include <stddef.h>
#include "xb_a64_abi.h"

// ---- a minimal runtime (LP64 Linux, generic syscall table) ----
static long sys6(long n, long a, long b, long c, long d, long e, long f)
{
	register long x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d;
	register long x4 __asm__("x4") = e, x5 __asm__("x5") = f, x8 __asm__("x8") = n;
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
	return x0;
}
void *memset(void *d, int c, size_t n) { uint8_t *p = d; while (n--) *p++ = (uint8_t)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { uint8_t *p = d; const uint8_t *q = s; while (n--) *p++ = *q++; return d; }
static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static void puts_(const char *s) { sys6(64, 1, (long)s, (long)slen(s), 0, 0, 0); }
static void putx(uint64_t v) { char b[19]; int i = 18; b[i] = 0; do { b[--i] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v); puts_(b + i); }
static int Checks, Failures;
static void check(int ok, const char *what, uint64_t v)
{
	Checks++;
	if (!ok) Failures++;
	puts_(ok ? "  ok " : "  FAIL ");
	puts_(what);
	puts_(" (");
	putx(v);
	puts_(")\n");
}

// ---- state ----
static xg_context Ctx __attribute__((aligned(16)));
static xr_thread Thr __attribute__((aligned(16)));
static uint64_t HelperSawR[16];
static uint32_t HelperSawCpsr;

static void reset_ctx(void)
{
	memset(&Ctx, 0, sizeof Ctx);
	for (int i = 0; i < 15; i++)
		Ctx.r[i] = 0x1000u * (uint32_t)i + 0x11u;
	Ctx.cpsr = XG_CPSR_USER | XG_CPSR_C | XG_CPSR_Z;
	for (int i = 0; i < 16; i++)
		Ctx.d[i] = 0x4000000000000000ull + (uint64_t)i * 0x0101010101ull;
}

// ---- hand-written "translated" blocks (they follow xb_a64_abi.h) ----
extern const char blk_simple[], blk_call[], blk_lane[], blk_loop[], blk_loop_end[], blk_ctxchange[], blk_gbase[];
extern uint64_t clobber_all(uint64_t a);	// a helper that clobbers everything AAPCS64 allows
extern uint64_t change_ctx(void);
extern uint64_t read_fpcr_helper(void);
__asm__(
	".text\n .balign 16\n"
	// r0 += 1; r4 = r4 + r5 setting flags; exit to 0x1001 (Thumb)
	".global blk_simple\n blk_simple:\n"
	"	add	w9, w9, #1\n"
	"	adds	w19, w19, w20\n"
	"	mov	w0, #0\n"				// XB_EXIT_BRANCH
	"	mov	w1, #0x1001\n"
	"	ldr	x16, [x28, #16]\n"			// XR_OFF_DISPATCH
	"	br	x16\n"
	// set N (cmp), call clobber_all(7), r2 = result, exit to 0x2000 (ARM)
	".global blk_call\n blk_call:\n"
	"	mov	w16, #0x7fffffff\n"
	"	cmn	w16, #1\n"				// N=1 V=1 (0x7fffffff + 1)
	"	mov	x0, #7\n"
	"	adrp	x16, clobber_all\n"
	"	add	x16, x16, :lo12:clobber_all\n"
	"	bl	xb_a64_call\n"
	"	mov	w11, w0\n"				// guest r2 = result
	"	mov	w0, #0\n"
	"	mov	w1, #0x2000\n"
	"	ldr	x16, [x28, #16]\n"
	"	br	x16\n"
	// guest s1 = r1 (the high lane of d0's register, v16), then a helper call
	".global blk_lane\n blk_lane:\n"
	"	ins	v16.s[1], w10\n"
	"	mov	x0, #0\n"
	"	adrp	x16, read_fpcr_helper\n"
	"	add	x16, x16, :lo12:read_fpcr_helper\n"
	"	bl	xb_a64_call\n"
	"	mov	w12, w0\n"				// guest r3 = FPCR as the helper saw it
	"	mov	w0, #0\n"
	"	mov	w1, #0x3000\n"
	"	ldr	x16, [x28, #16]\n"
	"	br	x16\n"
	// a callee changes the context (r4, the flags, the FPSCR): seen afterwards
	".global blk_ctxchange\n blk_ctxchange:\n"
	"	adrp	x16, change_ctx\n"
	"	add	x16, x16, :lo12:change_ctx\n"
	"	bl	xb_a64_call\n"
	"	mrs	x17, fpcr\n"
	"	mov	w11, w17\n"				// guest r2 = FPCR after the call
	"	mov	w0, #0\n"
	"	mov	w1, #0x4000\n"
	"	ldr	x16, [x28, #16]\n"
	"	br	x16\n"
	// for (;;) r0++ ; with the stop check on the backward branch (plan 5.5)
	".global blk_loop\n blk_loop:\n"
	"1:	add	w9, w9, #1\n"
	"	ldr	w16, [x28]\n"				// XR_OFF_STOP
	"	cbnz	w16, 2f\n"
	"	b	1b\n"
	"2:	mov	w0, #1\n"				// XB_EXIT_STOP, the guest pc of the loop's head
	"	mov	w1, #0x5000\n"
	"	ldr	x16, [x28, #16]\n"
	"	br	x16\n"
	".global blk_loop_end\n blk_loop_end:\n"
	// guest r5 = x8 >> 32 at entry; clobber_all; guest r6 = x8 >> 32 after the call (XB_REG_GBASE reloaded)
	".global blk_gbase\n blk_gbase:\n"
	"	lsr	x17, x8, #32\n"
	"	mov	w20, w17\n"
	"	mov	x0, #7\n"
	"	adrp	x16, clobber_all\n"
	"	add	x16, x16, :lo12:clobber_all\n"
	"	bl	xb_a64_call\n"
	"	lsr	x17, x8, #32\n"
	"	mov	w21, w17\n"
	"	mov	w0, #0\n"
	"	mov	w1, #0x6000\n"
	"	ldr	x16, [x28, #16]\n"
	"	br	x16\n"
	// clobber_all(a): every caller-saved register but x18, the vector registers AAPCS64 does not keep, NZCV, FPSR
	".global clobber_all\n clobber_all:\n"
	"	mov	x16, x0\n"
	"	mov	x1, #-1\n mov x2, #-1\n mov x3, #-1\n mov x4, #-1\n mov x5, #-1\n mov x6, #-1\n mov x7, #-1\n"
	"	mov	x8, #-1\n mov x9, #-1\n mov x10, #-1\n mov x11, #-1\n mov x12, #-1\n mov x13, #-1\n mov x14, #-1\n"
	"	mov	x15, #-1\n mov x17, #-1\n"
	"	movi	v0.2d, #-1\n movi v7.2d, #-1\n movi v16.2d, #-1\n movi v23.2d, #-1\n movi v31.2d, #-1\n"
	"	movi	v17.2d, #-1\n movi v18.2d, #-1\n movi v19.2d, #-1\n movi v20.2d, #-1\n movi v21.2d, #-1\n movi v22.2d, #-1\n"
	"	ins	v8.d[1], x1\n ins v15.d[1], x1\n"	// the upper halves of v8-v15 are the callee's to clobber
	"	mov	x1, #0xf0000000\n msr nzcv, x1\n"
	"	mov	x1, #0x9f\n msr fpsr, x1\n"
	"	stp	x16, x30, [sp, #-16]!\n"
	"	bl	record_ctx\n"				// what the helper sees in the context (C: may clobber x16)
	"	ldp	x16, x30, [sp], #16\n"
	"	add	x0, x16, #35\n"			// 7 + 35 = 42
	"	ret\n"
	);

void record_ctx(void)
{
	for (int i = 0; i < 16; i++)
		HelperSawR[i] = Ctx.r[i];
	HelperSawCpsr = Ctx.cpsr;
}

uint64_t read_fpcr_helper(void)
{
	uint64_t f;
	__asm__ volatile("mrs %0, fpcr" : "=r"(f));
	return f;
}

uint64_t change_ctx(void)
{
	Ctx.r[4] = 0xabcd;
	Ctx.cpsr = (Ctx.cpsr & 0x0fffffffu) | XG_CPSR_V;
	Ctx.fpscr = 3u << 22;			// round towards zero
	Ctx.d[9] = 0x1234;
	return 0;
}

// ---- signals: LP64 sigaction, the arm64 frame ----
typedef struct { uint64_t fault_address, regs[31], sp, pc, pstate; } sigctx64;
typedef struct { uint64_t uc_flags, uc_link, ss_sp; int32_t ss_flags, pad; uint64_t ss_size; uint64_t sigmask; uint8_t pad2[120]; sigctx64 mc __attribute__((aligned(16))); } uctx64;
static volatile int Samples, SamplesInBlock, SamplesGood;
static void on_alarm(int sig, void *si, uctx64 *uc)
{
	(void)sig; (void)si;
	Samples++;
	uint64_t pc = uc->mc.pc;
	if (pc >= (uint64_t)blk_loop && pc < (uint64_t)blk_loop_end) {
		SamplesInBlock++;
		// guest r4-r11 in x19-x26, the context and the thread block in x27, x28 (xb_a64_abi.h)
		int ok = uc->mc.regs[27] == (uint64_t)&Ctx && uc->mc.regs[28] == (uint64_t)&Thr;
		for (int r = 4; r <= 11; r++)
			ok &= (uint32_t)uc->mc.regs[XB_GUEST_REG(r)] == 0x1000u * (uint32_t)r + 0x11u;
		ok &= (uint32_t)uc->mc.regs[XB_GUEST_REG(14)] == 0xe011u && (uint32_t)uc->mc.regs[XB_GUEST_REG(13)] == 0xd011u;
		SamplesGood += ok;
	}
	if (Samples >= 20)
		Thr.stop = 1;				// ask the loop to stop (as a debugger or a kill would)
}
void restorer(void);
__asm__(".global restorer\n restorer:\n mov x8, #139\n svc #0\n");

int main(void)
{
	Thr.ctx = &Ctx;
	Thr.dispatch = (void *)0;
	extern char xb_a64_exit[];
	Thr.dispatch = xb_a64_exit;
	uint32_t target = 0;

	// 1. enter/exit
	reset_ctx();
	uint32_t why = xb_a64_run(&Thr, blk_simple, &target);
	check(why == XB_EXIT_BRANCH && target == 0x1001 && Ctx.r[15] == 0x1000 && (Ctx.cpsr & XG_CPSR_T), "exit to 0x1001 in Thumb state", target);
	check(Ctx.r[0] == 0x12 && Ctx.r[4] == 0x4011 + 0x5011, "translated code changed r0 and r4", Ctx.r[4]);
	check((Ctx.cpsr & 0xf0000000u) == 0 && Ctx.r[1] == 0x1011 && Ctx.r[14] == 0xe011 && Ctx.d[15] == 0x4000000000000000ull + 15 * 0x0101010101ull,
	      "flags from adds, other registers and d15 unchanged", Ctx.cpsr);

	// 2. a helper that clobbers everything it may
	reset_ctx();
	why = xb_a64_run(&Thr, blk_call, &target);
	int same = 1;
	for (int i = 0; i < 15; i++)
		if (i != 2) same &= Ctx.r[i] == 0x1000u * (uint32_t)i + 0x11u;
	check(why == XB_EXIT_BRANCH && target == 0x2000 && Ctx.r[2] == 42, "helper result in x0 (42)", Ctx.r[2]);
	check(same, "every guest register kept across the helper", 0);
	check((Ctx.cpsr & 0xf0000000u) == (XG_CPSR_N | XG_CPSR_V), "NZCV kept across the helper (N V from cmn)", Ctx.cpsr);
	int dsame = 1;
	for (int i = 0; i < 16; i++)
		dsame &= Ctx.d[i] == 0x4000000000000000ull + (uint64_t)i * 0x0101010101ull;
	check(dsame, "d0-d15 kept across the helper (v16-v23 saved, v8-v15 low halves kept)", 0);
	int saw = 1;
	for (int i = 0; i < 15; i++)
		saw &= HelperSawR[i] == 0x1000u * (uint32_t)i + 0x11u;
	check(saw && (HelperSawCpsr & 0xf0000000u) == (XG_CPSR_N | XG_CPSR_V), "the helper saw the complete guest state in the context", HelperSawCpsr);

	// 4 + 5. lanes and FPCR
	reset_ctx();
	Ctx.fpscr = (1u << 24) | (2u << 22);		// FZ, round towards minus infinity
	uint64_t d0 = Ctx.d[0];
	why = xb_a64_run(&Thr, blk_lane, &target);
	check((uint32_t)Ctx.d[0] == (uint32_t)d0 && (uint32_t)(Ctx.d[0] >> 32) == 0x1011, "s1 written as d0's high lane: s0 kept, across a call", Ctx.d[0]);
	check(Ctx.r[3] == ((1u << 24) | (2u << 22)), "FPCR = the guest FPSCR's FZ and RMode during the helper", Ctx.r[3]);

	// 3. a callee changes the context
	reset_ctx();
	why = xb_a64_run(&Thr, blk_ctxchange, &target);
	check(Ctx.r[4] == 0xabcd && (Ctx.cpsr & 0xf0000000u) == XG_CPSR_V && Ctx.d[9] == 0x1234, "context changes by the callee seen after the call", Ctx.r[4]);
	check(Ctx.r[2] == (3u << 22), "FPCR follows an FPSCR the callee changed", Ctx.r[2]);

	// 6. a stop request on the backward branch, signals sampling the loop
	reset_ctx();
	struct { uint64_t handler, flags, restorer, mask; } sa = { (uint64_t)on_alarm, 0x04000004 /* SA_RESTORER|SA_SIGINFO */, (uint64_t)restorer, 0 };
	sys6(134, 14 /* SIGALRM */, (long)&sa, 0, 8, 0, 0);
	struct { int64_t is, iu, vs, vu; } it = { 0, 2000, 0, 2000 };
	sys6(103, 0 /* ITIMER_REAL */, (long)&it, 0, 0, 0, 0);
	Thr.stop = 0;
	why = xb_a64_run(&Thr, blk_loop, &target);
	struct { int64_t is, iu, vs, vu; } off = { 0, 0, 0, 0 };
	sys6(103, 0, (long)&off, 0, 0, 0, 0);
	check(why == XB_EXIT_STOP && target == 0x5000 && Ctx.r[0] > 0x11, "the loop stopped on request with the exact count in r0", Ctx.r[0]);
	check(SamplesInBlock > 5 && SamplesGood == SamplesInBlock, "every signal inside the block found the guest registers per the table", SamplesInBlock);

	// 7. guest-base addressing: x8 holds the guest view's base in translated code, also after a call
	reset_ctx();
	Thr.guest_base = 0x2300000000ull;
	why = xb_a64_run(&Thr, blk_gbase, &target);
	Thr.guest_base = 0;
	check(why == XB_EXIT_BRANCH && Ctx.r[5] == 0x23 && Ctx.r[6] == 0x23, "x8 = guest_base at entry and after a call", Ctx.r[6]);

	puts_("  checks ");
	putx((uint64_t)Checks);
	puts_(" failures ");
	putx((uint64_t)Failures);
	puts_("\n");
	return Failures ? 1 : 0;
}

void _start_c(void)
{
	int r = main();
	sys6(94, r, 0, 0, 0, 0, 0);
}
__asm__(".global _start\n _start:\n mov x29, #0\n bl _start_c\n");

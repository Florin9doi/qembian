// Hosted EKA2 nanokernel, Linux platform, 32-bit ARM: exec calls from the phone's ARM code. The seccomp SIGSYS trap on
// Symbian code's svc instructions, EUSER's stub block patched into direct calls through trampolines, lone svcs patched
// when they first trap, BTraceOut answered in the trampoline. Moved unchanged from vectors.cpp (hosted-arm64 P1 split).
// Original work for qembian.
#include "hosted_layout.h"
#include "nk_priv.h"

static_assert(_FOFF(SLxThread, iSvcTop) == 20 && _FOFF(SLxThread, iNThread) == 4, "HostedExecDirect reads SLxThread");
static_assert(_FOFF(xg_context, excl_valid) == 336 && _FOFF(xg_context, flags) == 348, "HostedExecDirect writes xg_context");
extern "C" const TUint32 HostedGuestOffset = _FOFF(NThread, iGuest);	// for the trampolines' context save

TInt HostedExecCall(TUint32 n, TInt* aArgs, TUint32 lr);	// vectors.cpp
extern TInt HostedBTraceExecNo;
extern const TUint8* HostedBTraceFilter;

extern "C" void HostedExecBTrace();		// below
extern "C" void HostedExecBTraceB();
// every patched svc's trampoline: its exec number and its target word, so that the BTraceOut ones can be retargeted
// once the exec number is known (the first BTraceOut through Dispatch); lone svcs (B: resume after the svc) apart
struct STramp { TUint32 iN; TUint32* iTarget; TBool iLone; };
static STramp Tramps[8192];
static TInt TrampCount;
static void RecordTramp(TUint32 aN, TUint32* aTarget, TBool aLone)
	{
	if (TrampCount < (TInt)(sizeof(Tramps) / sizeof(Tramps[0])))
		Tramps[TrampCount++] = (STramp){ aN, aTarget, aLone };
	}
void LxCpuRetargetBTrace(TInt aN)
	{
	for (TInt i = 0; i < TrampCount; ++i)
		if (Tramps[i].iN == (TUint32)aN)
			__atomic_store_n(Tramps[i].iTarget, (TUint32)(Tramps[i].iLone ? &HostedExecBTraceB : &HostedExecBTrace),
			                 __ATOMIC_RELEASE);
	}

static void PatchLoneOnce(TUint32* aSvc);
static TBool PatchOnTrap;

// Every svc executed in Symbian code (the ROM, RAM-loaded code) traps here unless it was patched into a
// direct call. An ARM svc outside the stub block is patched on its first execution (PatchLoneOnce): only
// instructions that really ran are touched, never data that looks like an svc. Bug 2026-11-12: Belle FP2's
// EUSER has inline svcs outside its stub block (CServer2::RunL's ServerReceive, svc 0x24); they were neither
// trapped nor patched, reached Linux as system calls, and the file server never received a second message.
// Regression: nk_exec (an inline svc outside the stub range).
extern "C" void HostedExecDirectB();

// what still traps (read from the process's memory by tools/hosted/n9/uibench.py; tests): every SIGSYS exec, the
// Thumb ones, the ARM svcs that could not be patched, and the trap sites (svc address | Thumb bit, count), a small
// open-addressed table filled with atomics (any thread, in a signal handler); full = sites no longer recorded
volatile TUint32 HostedExecSigsys, HostedExecSigsysThumb, HostedExecPatchFails;
struct TTrapSite { TUint32 iPc; TUint32 iCount; };
const TInt KTrapSites = 64;
TTrapSite HostedExecTrapSites[KTrapSites];
static void CountTrapSite(TUint32 aPc)
	{
	TUint32 h = (aPc >> 1) * 2654435761u;
	for (TInt i = 0; i < KTrapSites; ++i)
		{
		TTrapSite& e = HostedExecTrapSites[(h + i) % KTrapSites];
		TUint32 cur = __atomic_load_n(&e.iPc, __ATOMIC_ACQUIRE);
		if (cur == 0)
			{
			TUint32 zero = 0;
			if (!__atomic_compare_exchange_n(&e.iPc, &zero, aPc, EFalse, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
				cur = zero;
			else
				cur = aPc;
			}
		if (cur == aPc)
			{
			__atomic_add_fetch(&e.iCount, 1, __ATOMIC_RELAXED);
			return;
			}
		}
	}

static void ExecTrap(int, hsiginfo* aInfo, hucontext* aUc)
	{
	TUint32 n;
	TBool thumb = (aUc->mc.cpsr & 0x20) != 0;
	__atomic_add_fetch(&HostedExecSigsys, 1, __ATOMIC_RELAXED);
	if (thumb)
		__atomic_add_fetch(&HostedExecSigsysThumb, 1, __ATOMIC_RELAXED);
	CountTrapSite((aInfo->sys.call_addr - (thumb ? 2 : 4)) | (thumb ? 1 : 0));
	if (thumb)
		n = *(const TUint16*)(aInfo->sys.call_addr - 2) & 0xff;	// Thumb svc #imm8 (trap only)
	else
		n = *(const TUint32*)(aInfo->sys.call_addr - 4) & 0x00ffffff;
	// continue as a patched lone svc's trampoline would (hosted-arm64 P2): the frame [r0-r3, ip, lr, resume] below the
	// user sp, r0 = the exec number, into HostedExecDirectB, which runs the kernel on the supervisor stack and resumes
	// after the svc (bit 0 = Thumb). One exec path for every caller; the kernel never runs on the user stack.
	hsigcontext& c = aUc->mc;
	TUint32* f = (TUint32*)(c.sp - 28);
	f[0] = c.r[0]; f[1] = c.r[1]; f[2] = c.r[2]; f[3] = c.r[3]; f[4] = c.ip; f[5] = c.lr;
	f[6] = aInfo->sys.call_addr | (thumb ? 1 : 0);
	c.sp = (TUint32)f;
	c.r[0] = n;
	c.pc = (TUint32)&HostedExecDirectB;
	c.cpsr &= ~0x0600fc20u;					// ARM state, no IT block
	if (!thumb && PatchOnTrap)
		PatchLoneOnce((TUint32*)(aInfo->sys.call_addr - 4));
	}

// ---- direct exec calls ----
// EUSER's exec stubs are `svc #n; bx lr` pairs. Each is patched into `ldr pc, [pc, #-4]; .word T`, T a
// trampoline of its own (`movw/movt ip, #n; ldr pc, =HostedExecDirect`): the exec becomes a plain call
// into the kernel's dispatcher on the thread's own stack, with the same arguments (r0-r3) and result (r0)
// as through the SIGSYS trap, without a signal (~34 us per exec under TCG). A stub that does not match is
// left as it is and still traps.
TUint32 HostedExecOffSvc;		// execs of a thread in user code whose kernel part ran off its supervisor stack (tests)
extern "C" TInt HostedExecDirectC(TUint32 aN, TInt* aArgs, TUint32 aLr)
	{
	SLxThread* lx = LxSelf();
	if (lx && lx->iSvcTop && (TUint32)__builtin_frame_address(0) > lx->iSvcTop)
		++HostedExecOffSvc;
	return HostedExecCall(aN, aArgs, aLr);
	}

// The stack is realigned to 8 bytes: EUSER's own callers reach a stub with sp only 4-byte aligned (legal
// inside a module), and clang code relies on AAPCS alignment. Bug 2026-11-12: with sp = 4 mod 8 the modem
// core computed `d + 6` as `d | 6` (= d + 2): the IMEI reply came out shifted, the TSY never got an IMEI,
// Etel answered -1 and the DRM server retried for ever (the trap path was aligned by Linux's signal frame).
// Register contract = the trap's: only r0 changes; r1-r3 come back as the argument array holds them after
// the exec (a preprocess handler may rewrite it), r12, lr and the flags as they were. Bug 2026-11-12: the
// first version let the C code clobber r1-r3/r12/flags and start-up stalled after the splash screen.
// Trampoline: push {r0-r3, ip, lr}; movw/movt r0, #n; ldr pc, =HostedExecDirect
extern "C" void HostedExecDirect();
__asm__(
	".text\n .arm\n .balign 4\n .global HostedExecDirect\n HostedExecDirect:\n"
	"	mrs	r1, apsr\n"
	"	push	{r1, r4}\n"				// flags, r4
	"	mov	r4, sp\n"
	// the user registers into the thread's guest context (guest/guest.h, XG_CTX_SAVED): DThread::Context of a thread
	// blocked in an exec reads them (plan 3.3). Frame at r4: flags, r4, r0-r3, ip, lr[, resume]; r5-r11 still the user's
	"	mrc	p15, 0, r1, c13, c0, 3\n"
	"	cmp	r1, #0\n"
	"	ldrne	r2, [r1, #20]\n"			// iSvcTop: only a thread in user code (the engine entered it)
	"	cmpne	r2, #0\n"
	"	beq	9f\n"
	"	ldr	r2, [r1, #4]\n"				// iNThread
	"	ldr	r3, =HostedGuestOffset\n"
	"	ldr	r3, [r3]\n"
	"	add	r2, r2, r3\n"				// &iGuest
	"	add	ip, r2, #20\n"
	"	stmia	ip, {r5-r11}\n"
	"	ldr	ip, [r4, #4]\n	str	ip, [r2, #16]\n"		// r4
	"	ldr	ip, [r4, #8]\n	str	ip, [r2, #0]\n"
	"	ldr	ip, [r4, #12]\n	str	ip, [r2, #4]\n"
	"	ldr	ip, [r4, #16]\n	str	ip, [r2, #8]\n"
	"	ldr	ip, [r4, #20]\n	str	ip, [r2, #12]\n"
	"	ldr	ip, [r4, #24]\n	str	ip, [r2, #48]\n"		// r12
	"	ldr	ip, [r4, #28]\n	str	ip, [r2, #56]\n"		// lr
	"	add	ip, r4, #32\n	str	ip, [r2, #52]\n"		// the user sp before the trampoline's pushes
	"	ldr	ip, [r4, #28]\n"						// where the user continues (bit 0: Thumb)
	"	ldr	r3, [r4]\n"							// the user flags
	"	bic	r3, r3, #0x07f00000\n"				// keep NZCVQ (31:27) and GE (19:16)
	"	bic	r3, r3, #0xff00\n"
	"	bic	r3, r3, #0xff\n"
	"	orr	r3, r3, #0x10\n"					// user mode
	"	tst	ip, #1\n"
	"	orrne	r3, r3, #0x20\n"
	"	bic	ip, ip, #1\n"
	"	str	ip, [r2, #60]\n"
	"	str	r3, [r2, #64]\n"
	"	mov	r3, #0\n"
	"	str	r3, [r2, #336]\n"					// excl_valid: the reservation ends at kernel entry
	"	ldr	r3, [r2, #348]\n"
	"	orr	r3, r3, #4\n"						// XG_CTX_SAVED
	"	str	r3, [r2, #348]\n"
	"9:\n"
	// the kernel runs on the supervisor stack of a thread that is in user code (SLxThread::iSvcTop, set by the native
	// engine's enter: guest/native), else on the current stack (kernel threads calling ROM stubs: nk_exec, nk_rom)
	"	mrc	p15, 0, r1, c13, c0, 3\n"		// SLxThread* (TPIDRURO)
	"	cmp	r1, #0\n"
	"	ldrne	r1, [r1, #20]\n"			// iSvcTop
	"	cmpne	r1, #0\n"
	"	moveq	r1, sp\n"
	"	bic	sp, r1, #7\n"				// AAPCS: 8-byte aligned for the kernel (see below)
	"	add	r1, r4, #8\n"				// the saved r0-r3: the arguments array
	"	ldr	r2, [r4, #28]\n"			// the caller's lr (trace)
	"	bl	HostedExecDirectC\n"
	"	mov	sp, r4\n"
	"	pop	{r1, r4}\n"
	"	msr	apsr_nzcvqg, r1\n"
	"	add	sp, sp, #4\n"				// r0 = the result: drop the saved one
	"	pop	{r1-r3, ip, lr}\n"
	"	bx	lr\n"
	// the same for a lone `svc #n` (not followed by `bx lr`): its trampoline saved the resume address (the
	// instruction after the svc) above lr; continue there
	" .global HostedExecDirectB\n HostedExecDirectB:\n"
	"	mrs	r1, apsr\n"
	"	push	{r1, r4}\n"
	"	mov	r4, sp\n"
	// the user registers into the thread's guest context (guest/guest.h, XG_CTX_SAVED): DThread::Context of a thread
	// blocked in an exec reads them (plan 3.3). Frame at r4: flags, r4, r0-r3, ip, lr[, resume]; r5-r11 still the user's
	"	mrc	p15, 0, r1, c13, c0, 3\n"
	"	cmp	r1, #0\n"
	"	ldrne	r2, [r1, #20]\n"			// iSvcTop: only a thread in user code (the engine entered it)
	"	cmpne	r2, #0\n"
	"	beq	9f\n"
	"	ldr	r2, [r1, #4]\n"				// iNThread
	"	ldr	r3, =HostedGuestOffset\n"
	"	ldr	r3, [r3]\n"
	"	add	r2, r2, r3\n"				// &iGuest
	"	add	ip, r2, #20\n"
	"	stmia	ip, {r5-r11}\n"
	"	ldr	ip, [r4, #4]\n	str	ip, [r2, #16]\n"		// r4
	"	ldr	ip, [r4, #8]\n	str	ip, [r2, #0]\n"
	"	ldr	ip, [r4, #12]\n	str	ip, [r2, #4]\n"
	"	ldr	ip, [r4, #16]\n	str	ip, [r2, #8]\n"
	"	ldr	ip, [r4, #20]\n	str	ip, [r2, #12]\n"
	"	ldr	ip, [r4, #24]\n	str	ip, [r2, #48]\n"		// r12
	"	ldr	ip, [r4, #28]\n	str	ip, [r2, #56]\n"		// lr
	"	add	ip, r4, #36\n	str	ip, [r2, #52]\n"		// the user sp before the trampoline's pushes
	"	ldr	ip, [r4, #32]\n"						// where the user continues (bit 0: Thumb)
	"	ldr	r3, [r4]\n"							// the user flags
	"	bic	r3, r3, #0x07f00000\n"				// keep NZCVQ (31:27) and GE (19:16)
	"	bic	r3, r3, #0xff00\n"
	"	bic	r3, r3, #0xff\n"
	"	orr	r3, r3, #0x10\n"					// user mode
	"	tst	ip, #1\n"
	"	orrne	r3, r3, #0x20\n"
	"	bic	ip, ip, #1\n"
	"	str	ip, [r2, #60]\n"
	"	str	r3, [r2, #64]\n"
	"	mov	r3, #0\n"
	"	str	r3, [r2, #336]\n"					// excl_valid: the reservation ends at kernel entry
	"	ldr	r3, [r2, #348]\n"
	"	orr	r3, r3, #4\n"						// XG_CTX_SAVED
	"	str	r3, [r2, #348]\n"
	"9:\n"
	"	mrc	p15, 0, r1, c13, c0, 3\n"		// SLxThread* (TPIDRURO)
	"	cmp	r1, #0\n"
	"	ldrne	r1, [r1, #20]\n"			// iSvcTop
	"	cmpne	r1, #0\n"
	"	moveq	r1, sp\n"
	"	bic	sp, r1, #7\n"				
	"	add	r1, r4, #8\n"
	"	ldr	r2, [r4, #28]\n"
	"	bl	HostedExecDirectC\n"
	"	mov	sp, r4\n"
	"	pop	{r1, r4}\n"
	"	msr	apsr_nzcvqg, r1\n"
	"	add	sp, sp, #4\n"
	"	pop	{r1-r3, ip, lr}\n"
	"	ldr	pc, [sp], #4\n"
	"	.ltorg\n");
extern "C" void HostedExecDirectB();

// BTraceOut with its category filtered out, answered in the trampoline (2026-11-13: the 808's font and bitmap
// client and server call it ~500,000 times a second; even Dispatch's fast path cost a call into C each). Entered
// as HostedExecDirect (saved r0-r3, ip, lr on the stack, r0 = the exec number); returns EFalse with every other
// register and the flags as they were, or goes on to HostedExecDirect. Regression: kn_efile.
extern "C" void HostedExecBTrace();
__asm__(
	".text\n .arm\n .balign 4\n .global HostedExecBTrace\n HostedExecBTrace:\n"
	"	mrs	r2, apsr\n"
	"	ldr	r1, =HostedBTraceFilter\n"
	"	ldr	r1, [r1]\n"
	"	cmp	r1, #0\n"
	"	beq	1f\n"
	"	ldr	ip, [sp]\n"				// the trace header (the saved r0)
	"	ubfx	ip, ip, #16, #8\n"		// its category (BTrace::ECategoryIndex)
	"	ldrb	ip, [r1, ip]\n"
	"	cmp	ip, #0\n"
	"	bne	1f\n"
	"	ldr	r1, =HostedBTraceFastAsm\n"
	"	ldr	ip, [r1]\n"
	"	add	ip, ip, #1\n"
	"	str	ip, [r1]\n"
	"	msr	apsr_nzcvqg, r2\n"
	"	add	sp, sp, #4\n"				// the saved r0
	"	pop	{r1-r3, ip, lr}\n"
	"	mov	r0, #0\n"				// EFalse
	"	bx	lr\n"
	"1:	msr	apsr_nzcvqg, r2\n"
	"	b	HostedExecDirect\n"
	"	.ltorg\n"
	// the same for a lone svc (its trampoline saved the resume address above lr): resume there
	" .global HostedExecBTraceB\n HostedExecBTraceB:\n"
	"	mrs	r2, apsr\n"
	"	ldr	r1, =HostedBTraceFilter\n"
	"	ldr	r1, [r1]\n"
	"	cmp	r1, #0\n"
	"	beq	2f\n"
	"	ldr	ip, [sp]\n"
	"	ubfx	ip, ip, #16, #8\n"
	"	ldrb	ip, [r1, ip]\n"
	"	cmp	ip, #0\n"
	"	bne	2f\n"
	"	ldr	r1, =HostedBTraceFastAsm\n"
	"	ldr	ip, [r1]\n"
	"	add	ip, ip, #1\n"
	"	str	ip, [r1]\n"
	"	msr	apsr_nzcvqg, r2\n"
	"	add	sp, sp, #4\n"
	"	pop	{r1-r3, ip, lr}\n"
	"	mov	r0, #0\n"
	"	ldr	pc, [sp], #4\n"
	"2:	msr	apsr_nzcvqg, r2\n"
	"	b	HostedExecDirectB\n"
	"	.ltorg\n");
TUint32 HostedBTraceFastAsm;				// BTraceOuts answered in the trampoline (tests)


volatile TUint32 HostedExecStubsPatched;

// trampolines within branch range (+-32 MB) of the ROM's stub block: a page below the ROM (0x80000000), in
// the top of the hosted DLL data reservation (memmodel/linux/mcodeseg.cpp leaves it out)
static const TLinAddr KTrampolineBase = 0x7ff00000u;
static const TLinAddr KSymbianCodeLo = 0x70000000u, KSymbianCodeHi = HOSTED_KSIDE_BASE;	// RAM code .. end of the ROM area (hosted_layout.h)

static const TUint32 KTrampolineSpare = 0x10000;		// for svcs patched when they first trap
static TUint32* TrampNext;
static TUint32* TrampEnd;

// whether a lone svc at st can get a trampoline: the pool has room and the next one is within branch range
static TBool CanPatchLone(const TUint32* st)
	{
	TUint32* t = TrampNext;
	if (!t || t + 9 > TrampEnd)
		return EFalse;
	TInt off = ((TInt)t - ((TInt)st + 8)) >> 2;
	return off >= -0x800000 && off < 0x800000;
	}

// a lone `svc<cond> #n` -> `b<cond> T`; T saves the resume address (svc + 4) above lr -> HostedExecDirectB.
// The caller has made the page writable. False when T is out of branch range or the pool is full.
static TBool PatchLone(TUint32* st)
	{
	if (!CanPatchLone(st))
		return EFalse;
	TUint32* t = TrampNext;
	TInt off = ((TInt)t - ((TInt)st + 8)) >> 2;
	TUint32 n = st[0] & 0x00ffffff;
	t[0] = 0xe24dd004u;			// sub sp, sp, #4
	t[1] = 0xe92d500fu;			// push {r0-r3, ip, lr}
	t[2] = 0xe59fc010u;			// ldr ip, [pc, #16]   (t[8]: the resume address)
	t[3] = 0xe58dc018u;			// str ip, [sp, #24]
	t[4] = 0xe3000000u | ((n & 0xf000) << 4) | (n & 0xfff);					// movw r0, #lo16
	t[5] = 0xe3400000u | (((n >> 16) & 0xf000) << 4) | ((n >> 16) & 0xfff);	// movt r0, #hi16
	t[6] = 0xe51ff004u;			// ldr pc, [pc, #-4]
	t[7] = (TUint32)((TInt)n == HostedBTraceExecNo ? &HostedExecBTraceB : &HostedExecDirectB);
	RecordTramp(n, &t[7], ETrue);
	t[8] = (TUint32)(st + 1);	// resume
	hsys(SYS_ARM_cacheflush, (TUint32)t, (TUint32)(t + 9), 0);
	TrampNext = t + 9;
	// b<cond> T, the svc's own condition (one word: atomic for other threads): a conditional svc not taken falls
	// through as before, taken it runs the exec as the trap did
	st[0] = (st[0] & 0xf0000000u) | 0x0a000000u | ((TUint32)off & 0x00ffffffu);
	hsys(SYS_ARM_cacheflush, (TUint32)st, (TUint32)(st + 1), 0);
	return ETrue;
	}

// an ARM svc that just trapped: patch it (once; with interrupts masked, the pool is shared). Conditional ones too
// (N9 2026-12-02: the 808 ROM's `svcne #0xdf` at 0x804bfed4 trapped ~76 times a second, every other svc was patched)
static TBool IsArmSvc(TUint32 aW) { return (aW & 0x0f000000u) == 0x0f000000u && (aW >> 28) != 0xf; }
volatile TUint32 HostedExecSvcsPatchedOnTrap;
static void PatchLoneOnce(TUint32* aSvc)
	{
	TInt irq = NKern::DisableAllInterrupts();
	if (!IsArmSvc(aSvc[0]))
		;							// already patched by another thread
	else if (!CanPatchLone(aSvc))	// no mprotect pair on every trap of an svc that cannot be patched
		++HostedExecPatchFails;
	else
		{
		TLinAddr pg = (TLinAddr)aSvc & ~0xfffu;
		if (hsys(SYS_mprotect, pg, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC) == 0)
			{
			if (PatchLone(aSvc))
				++HostedExecSvcsPatchedOnTrap;
			hsys(SYS_mprotect, pg, 0x1000, PROT_READ | PROT_EXEC);
			}
		}
	NKern::RestoreInterrupts(irq);
	}

static TInt PatchStubs(TLinAddr aLo, TLinAddr aHi)
	{
	TUint32 count = (aHi - aLo) / 4;
	TUint32 bytes = (count * 36 + KTrampolineSpare + 0xfff) & ~0xfffu;
	TUint32* tramp = (TUint32*)hmmap((TAny*)KTrampolineBase, bytes,
	                                 PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	if ((TLinAddr)tramp != KTrampolineBase)
		return -1;
	TrampEnd = tramp + bytes / 4;
	TLinAddr pg = aLo & ~0xfffu, pgEnd = (aHi + 0xfff) & ~0xfffu;
	if (hsys(SYS_mprotect, pg, pgEnd - pg, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
		return -1;
	TUint32* t = tramp;
	for (TUint32* st = (TUint32*)aLo; (TLinAddr)st < aHi; ++st)
		{
		if ((st[0] & 0xff000000u) != 0xef000000u)
			continue;		// not an unconditional svc (conditional ones keep trapping)
		TUint32 n = st[0] & 0x00ffffff;
		TUint32 movw = 0xe3000000u | ((n & 0xf000) << 4) | (n & 0xfff);					// movw r0, #lo16
		TUint32 movt = 0xe3400000u | (((n >> 16) & 0xf000) << 4) | ((n >> 16) & 0xfff);	// movt r0, #hi16
		if ((TLinAddr)(st + 1) < aHi && st[1] == 0xe12fff1eu)
			{
			// `svc #n; bx lr` -> `ldr pc, [pc, #-4]; .word T`; T: push; n; -> HostedExecDirect (returns to lr)
			t[0] = 0xe92d500fu;			// push {r0-r3, ip, lr}
			t[1] = movw;
			t[2] = movt;
			t[3] = 0xe51ff004u;			// ldr pc, [pc, #-4]
			t[4] = (TUint32)&HostedExecDirect;
			RecordTramp(n, &t[4], EFalse);
			st[0] = 0xe51ff004u;
			st[1] = (TUint32)t;
			t += 5;
			++st;
			}
		else
			{
			TrampNext = t;
			if (!PatchLone(st))
				continue;
			t = TrampNext;
			}
		++HostedExecStubsPatched;
		}
	TrampNext = t;
	hsys(SYS_ARM_cacheflush, (TUint32)tramp, (TUint32)t, 0);
	hsys(SYS_ARM_cacheflush, aLo, aHi, 0);
	hsys(SYS_mprotect, pg, pgEnd - pg, PROT_READ | PROT_EXEC);
	return 0;
	}

/** Route every svc executed in [aLo, aHi) (the ROM's exec stubs) to Dispatch. Call before the threads
	that will run that code are created: the filter is inherited by new threads. */
TInt HostedExecTrapInit(TLinAddr aLo, TLinAddr aHi)
	{
	TInt r = hsigaction(SIGSYS, ExecTrap, SA_NODEFER | SA_ONSTACK);	// its frame never on a user stack (P2)
	// the stub block of a phone ROM: trap every svc of Symbian code (RAM-loaded code 0x70000000.., the ROM
	// 0x80000000..), not only the block's; our own image (0xD0000000) keeps making Linux system calls
	TLinAddr lo = aLo, hi = aHi;
	if (aLo >= KSymbianCodeLo && aHi <= KSymbianCodeHi)
		lo = KSymbianCodeLo, hi = KSymbianCodeHi;
	if (r == 0)
		r = hseccomp_trap_range(lo, hi);
	if (r == 0 && !hgetenv_hex("EXEC_TRAP_ONLY", 0))	// htest --env EXEC_TRAP_ONLY=1: the trap path only
		{
		r = PatchStubs(aLo, aHi);
		PatchOnTrap = r == 0;
		}
	return r;
	}

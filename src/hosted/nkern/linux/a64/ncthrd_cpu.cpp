// Hosted EKA2 nanokernel, Linux platform, arm64 (ILP32): the diversion hook and context edit, the exception record and
// trampoline (the a64 twins of nkern/linux/arm/ncthrd_cpu.cpp; hosted-arm64 P1). Original work for qembian.
//
// Both stubs resume at an arbitrary instruction with every register restored. ARM32 does that with `ldr pc, [..]`;
// arm64 has no load into pc, so the last branch goes through x18, which nothing in this process uses (the kernel,
// runtime and nucleus are built -ffixed-x18; no libc). The kernel is built -mgeneral-regs-only, so the C code these
// stubs call never touches the FP/SIMD registers of the interrupted code.
#define __INCLUDE_NTHREADBASE_DEFINES__
#include "nk_priv.h"

static_assert(_FOFF(TWin32ExcInfo, iX) == 32 && _FOFF(TWin32ExcInfo, iSp) == 280 && _FOFF(TWin32ExcInfo, iPc) == 288 &&
              _FOFF(TWin32ExcInfo, iPstate) == 296 && sizeof(TWin32ExcInfo) == 304, "a64 exception record layout (asm below)");

extern "C" void NThread__Diverted();
extern "C" TUint64 NThread__DivertPc()
	{
	return static_cast<NThread*>(TheScheduler.iCurrentThread)->iDivertPc;
	}

// DivertHook: entered instead of the interrupted instruction (sp is 16-aligned at every instruction boundary). Saves
// x0-x30 and NZCV, runs the diversion, restores, continues at the saved pc (64-bit: may be in nucleus code).
// Frame: x0-x30 at 0..247, nzcv at 248, the resume pc at 256; 272 bytes.
extern "C" void DivertHook();
__asm__(
	".text\n .balign 4\n .global DivertHook\n .type DivertHook, %function\n DivertHook:\n"
	"	sub	sp, sp, #272\n"
	"	stp	x0, x1, [sp, #0]\n	stp	x2, x3, [sp, #16]\n	stp	x4, x5, [sp, #32]\n	stp	x6, x7, [sp, #48]\n"
	"	stp	x8, x9, [sp, #64]\n	stp	x10, x11, [sp, #80]\n	stp	x12, x13, [sp, #96]\n	stp	x14, x15, [sp, #112]\n"
	"	stp	x16, x17, [sp, #128]\n	stp	x18, x19, [sp, #144]\n	stp	x20, x21, [sp, #160]\n	stp	x22, x23, [sp, #176]\n"
	"	stp	x24, x25, [sp, #192]\n	stp	x26, x27, [sp, #208]\n	stp	x28, x29, [sp, #224]\n	str	x30, [sp, #240]\n"
	"	mrs	x0, nzcv\n"
	"	str	x0, [sp, #248]\n"
	"	mov	x29, #0\n"
	"	bl	NThread__DivertPc\n"
	"	str	x0, [sp, #256]\n"
	"	bl	NThread__Diverted\n"
	"	ldr	x0, [sp, #248]\n"
	"	msr	nzcv, x0\n"
	"	ldr	x18, [sp, #256]\n"
	"	ldp	x0, x1, [sp, #0]\n	ldp	x2, x3, [sp, #16]\n	ldp	x4, x5, [sp, #32]\n	ldp	x6, x7, [sp, #48]\n"
	"	ldp	x8, x9, [sp, #64]\n	ldp	x10, x11, [sp, #80]\n	ldp	x12, x13, [sp, #96]\n	ldp	x14, x15, [sp, #112]\n"
	"	ldp	x16, x17, [sp, #128]\n	ldr	x19, [sp, #152]\n	ldp	x20, x21, [sp, #160]\n	ldp	x22, x23, [sp, #176]\n"
	"	ldp	x24, x25, [sp, #192]\n	ldp	x26, x27, [sp, #208]\n	ldp	x28, x29, [sp, #224]\n	ldr	x30, [sp, #240]\n"
	"	add	sp, sp, #272\n"
	"	br	x18\n");

volatile TUint32 HostedDiversions;		// count of context diversions (tests check the path ran)

void NThread::ApplyDiversion()
	{
	// Called with interrupts disabled and kernel locked, the thread host-suspended (parked in the suspend handler with
	// its context saved). [inferred] never inside a nucleus call holding the nucleus's lock: diversions are applied to
	// threads outside the kernel (iInKernel 0) or at kernel exit, and the kernel calls the nucleus only from inside.
	__NK_ASSERT_ALWAYS(TheScheduler.iKernCSLocked == 1);
	if (iDiverted)
		return;
	hucontext* c = iLx->iCtx;
	__NK_ASSERT_ALWAYS(c != NULL);
	__NK_ASSERT_ALWAYS(iDivertReturn == NULL);
	iDivertPc = c->mc.pc;
	iDivertReturn = (TAny*)1;			// "a diversion is pending" (the generic code tests for non-null)
	c->mc.pc = (TUint32)&DivertHook;
	iDiverted = ETrue;
	++HostedDiversions;
	}

// ---- hardware exceptions on a nanothread (SIGSEGV, SIGBUS, SIGILL in kernel code) ----
// As arm/ncthrd_cpu.cpp: the record below the faulting sp (16 bytes of gap left above it), the thread sent to the
// trampoline, which runs the handler outside the signal handler and resumes from the record.
// Resume: the pc goes into the gap at [iSp - 8], x18 carries iSp while every other register is restored from the
// record, then sp = x18, x18 = the pc from the gap, br x18.
extern "C" void HostedExcTrampoline();
__asm__(
	".text\n .balign 4\n .global HostedExcTrampoline\n .type HostedExcTrampoline, %function\n HostedExcTrampoline:\n"
	"	mov	x19, x0\n"						// x0 = sp = the record
	"	mov	x29, #0\n"
	"	bl	NThread__HostedHandleException\n"
	"	mov	sp, x19\n"
	"	ldr	x0, [sp, #296]\n"				// iPstate: NZCV in bits 31:28 as msr nzcv wants them
	"	msr	nzcv, x0\n"
	"	ldr	x0, [sp, #288]\n"				// iPc
	"	ldr	x18, [sp, #280]\n"				// iSp
	"	str	x0, [x18, #-8]\n"				// into the gap below it
	"	ldp	x0, x1, [sp, #32]\n	ldp	x2, x3, [sp, #48]\n	ldp	x4, x5, [sp, #64]\n	ldp	x6, x7, [sp, #80]\n"
	"	ldp	x8, x9, [sp, #96]\n	ldp	x10, x11, [sp, #112]\n	ldp	x12, x13, [sp, #128]\n	ldp	x14, x15, [sp, #144]\n"
	"	ldp	x16, x17, [sp, #160]\n	ldr	x19, [sp, #184]\n	ldp	x20, x21, [sp, #192]\n	ldp	x22, x23, [sp, #208]\n"
	"	ldp	x24, x25, [sp, #224]\n	ldp	x26, x27, [sp, #240]\n	ldp	x28, x29, [sp, #256]\n	ldr	x30, [sp, #272]\n"
	"	mov	sp, x18\n"
	"	ldr	x18, [sp, #-8]\n"
	"	br	x18\n");

void LxCpuExcResumeFixup(TWin32ExcInfo*)
	{
	}

volatile TUint32 HostedExceptions;		// hardware exceptions handed to the kernel (tests)

// called by the fault signal handler on the faulting host thread; EFalse: not a nanothread exception the kernel can
// take (the handler dumps and exits)
TBool HostedNThreadException(TInt aSig, TUint32 aAddr, hucontext* aUc)
	{
	SLxThread* lx = LxSelf();
	if (!lx || !lx->iNThread || lx->iNThread != TheScheduler.iCurrentThread)
		return EFalse;
	NThread& me = *lx->iNThread;
	if (!me.iHandlers || !me.iHandlers->iExceptionHandler)
		return EFalse;
	hsigcontext& c = aUc->mc;
	if (c.sp >= 0x100000000ull)
		return EFalse;					// not on a stack the kernel can address: report it as a fault
	if (me.iDiverted && me.iDivert)
		{
		// being forced to exit: run the diversion (as Win32)
		__NK_ASSERT_ALWAYS(TheScheduler.iKernCSLocked == 1);
		c.pc = (TUint32)&DivertHook;
		return ETrue;
		}
	if (me.iDiverted)
		{
		// prodded to pick up callbacks: LeaveKernel in the handler does that
		__NK_ASSERT_ALWAYS(TheScheduler.iKernCSLocked == 1);
		if (c.pc == (TUint32)&DivertHook)
			c.pc = me.iDivertPc;
		me.iDiverted = EFalse;
		me.iDivertReturn = NULL;
		EnterKernel(FALSE);
		}
	else
		{
		EnterKernel(FALSE);
		TheScheduler.iKernCSLocked = 1;	// no preemption until the trampoline runs
		}
	// the record below the faulting sp, leaving a gap for the resume address
	TUint32 rec = ((TUint32)c.sp - 16 - sizeof(TWin32ExcInfo)) & ~15u;
	TWin32ExcInfo& x = *(TWin32ExcInfo*)rec;
	memclr(&x, sizeof(x));
	x.iExcCode = aSig;
	x.iExcDataAddress = aAddr;
	for (TInt i = 0; i < 31; ++i)
		x.iX[i] = c.regs[i];
	x.iSp = c.sp;
	x.iPc = c.pc;
	x.iPstate = c.pstate;
	++HostedExceptions;
	c.regs[0] = rec;
	c.sp = rec;
	c.pc = (TUint32)&HostedExcTrampoline;
	return ETrue;
	}

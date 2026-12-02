// Hosted EKA2 nanokernel, Linux platform, 32-bit ARM: the diversion hook and context edit, the exception record
// and trampoline. Moved unchanged from ncthrd.cpp (hosted-arm64 P1 CPU split); that file's notice applies (ported
// from e32/nkern/win32/ncthrd.cpp, Copyright (c) 1998-2009 Nokia Corporation and/or its subsidiary(-ies), Eclipse
// Public License v1.0; the code here is original).
#define __INCLUDE_NTHREADBASE_DEFINES__
#include "nk_priv.h"

// DivertHook: entered instead of the interrupted instruction; saves every register and the flags,
// runs the diversion, restores, continues at iDivertReturn (bit 0 set = Thumb).
// Frame: [flags, pad][r0-r12, lr][return address, pad] = 72 bytes.
extern "C" TUint32 NThread__DivertStack()
	{
	return static_cast<NThread*>(TheScheduler.iCurrentThread)->iDivertSp;
	}

extern "C" void DivertHook();
__asm__(
	".text\n .arm\n .balign 4\n .global DivertHook\n DivertHook:\n"
	"	sub	sp, sp, #8\n"
	"	push	{r0-r12, lr}\n"
	"	mrs	r0, apsr\n"
	"	push	{r0, r1}\n"
	"	mov	r4, sp\n"
	"	bic	sp, sp, #7\n"
	"	bl	NThread__DivertStack\n"		// a thread diverted in user code: run on its supervisor stack (P2)
	"	cmp	r0, #0\n"
	"	bicne	sp, r0, #7\n"
	"	bl	NThread__DivertReturn\n"
	"	mov	r5, r0\n"
	"	bl	NThread__Diverted\n"
	"	mov	sp, r4\n"
	"	pop	{r0, r1}\n"
	"	msr	apsr_nzcvqg, r0\n"
	"	str	r5, [sp, #56]\n"
	"	pop	{r0-r12, lr}\n"
	"	ldr	pc, [sp], #8\n");

volatile TUint32 HostedDiversions;		// count of context diversions (tests check the path ran)

void NThread::ApplyDiversion()
	{
	// Called with interrupts disabled and kernel locked, the thread host-suspended (parked in the
	// suspend handler with its context saved)
	__NK_ASSERT_ALWAYS(TheScheduler.iKernCSLocked == 1);
	if (iDiverted)
		return;
	hucontext* c = iLx->iCtx;
	__NK_ASSERT_ALWAYS(c != NULL);
	__NK_ASSERT_ALWAYS(iDivertReturn == NULL);
	TUint32 pc = c->mc.pc;
	if (c->mc.cpsr & 0x20)
		{
		pc |= 1;				// Thumb: return in Thumb state
		c->mc.cpsr &= ~0x0600fc20u;	// T and the IT state bits off: the hook is ARM code
		}
	iDivertReturn = (TAny*)pc;
	// interrupted in user code (guest/native): the kernel code of the diversion runs on the supervisor stack
	iDivertSp = (iLx->iSvcTop && !LxOnHostStack(iLx, c->mc.sp)) ? iLx->iSvcTop : 0;
	c->mc.pc = (TUint32)&DivertHook;
	iDiverted = ETrue;
	++HostedDiversions;
	}

extern "C" void HostedExcTrampoline();
__asm__(
	".text\n .arm\n .balign 4\n .global HostedExcTrampoline\n HostedExcTrampoline:\n"
	"	mov	r4, r0\n"					// r0 = sp = the exception record
	"	bl	NThread__HostedHandleException\n"
	"	mov	sp, r4\n"
	"	ldr	r1, [sp, #80]\n"			// iSp: the interrupted stack
	"	ldr	r2, [sp, #88]\n"			// iPc (bit 0 = Thumb)
	"	str	r2, [r1, #-4]\n"			// into the gap left below it
	"	ldr	r1, [sp, #92]\n"			// iCpsr
	"	msr	apsr_nzcvqg, r1\n"			// no flag-setting instruction after this
	"	add	r0, sp, #28\n"
	"	ldm	r0, {r0-r12}\n"
	"	ldr	lr, [sp, #84]\n"
	"	ldr	sp, [sp, #80]\n"
	"	ldr	pc, [sp, #-4]\n");

void LxCpuExcResumeFixup(TWin32ExcInfo* aExc)
	{
	if (aExc->iCpsr & 0x20)
		aExc->iPc |= 1;
	}

volatile TUint32 HostedExceptions;		// hardware exceptions handed to the kernel (tests)

// called by the fault signal handler on the faulting host thread; EFalse: not a nanothread exception
// the kernel can take (the handler dumps and exits)
TBool HostedNThreadException(TInt aSig, TUint32 aAddr, hucontext* aUc)
	{
	SLxThread* lx = LxSelf();
	if (!lx || !lx->iNThread || lx->iNThread != TheScheduler.iCurrentThread)
		return EFalse;
	NThread& me = *lx->iNThread;
	if (!me.iHandlers || !me.iHandlers->iExceptionHandler)
		return EFalse;
	hsigcontext& c = aUc->mc;
	TBool userMode = lx->iSvcTop && !LxOnHostStack(lx, c.sp);	// in user code: not on its own host stack
	if (me.iDiverted && me.iDivert)
		{
		// being forced to exit: run the diversion (as Win32)
		__NK_ASSERT_ALWAYS(TheScheduler.iKernCSLocked == 1);
		c.pc = (TUint32)&DivertHook;
		c.cpsr &= ~0x0600fc20u;
		return ETrue;
		}
	if (me.iDiverted)
		{
		// prodded to pick up callbacks: LeaveKernel in the handler does that
		__NK_ASSERT_ALWAYS(TheScheduler.iKernCSLocked == 1);
		if (c.pc == (TUint32)&DivertHook)
			c.pc = (TUint32)me.iDivertReturn & ~1u;
		me.iDiverted = EFalse;
		me.iDivertReturn = NULL;
		EnterKernel(FALSE);
		}
	else
		{
		EnterKernel(FALSE);
		TheScheduler.iKernCSLocked = 1;	// no preemption until the trampoline runs
		}
	// the record below the faulting sp, leaving a gap for the resume address; a fault in user code (guest/native: the
	// thread left the kernel, its supervisor stack is known) puts it on the supervisor stack, so the kernel never runs
	// on a user stack (it may be the stack that overflowed). The trampoline resumes with the record's sp either way.
	TUint32 below = (userMode && lx->iSvcTop) ? lx->iSvcTop : c.sp;
	TUint32 rec = ((below - 16 - sizeof(TWin32ExcInfo)) & ~7u);
	TWin32ExcInfo& x = *(TWin32ExcInfo*)rec;
	memclr(&x, sizeof(x));
	x.iExcCode = aSig;
	x.iExcDataAddress = aAddr;
	for (TInt i = 0; i < 11; ++i)
		x.iR[i] = c.r[i];
	x.iR[11] = c.fp;
	x.iR[12] = c.ip;
	x.iSp = c.sp;
	x.iLr = c.lr;
	x.iPc = c.pc;
	x.iCpsr = c.cpsr;
	++HostedExceptions;
	c.r[0] = rec;
	c.sp = rec;
	c.pc = (TUint32)&HostedExcTrampoline;
	c.cpsr &= ~0x0600fc20u;					// ARM state, no IT block
	return ETrue;
	}

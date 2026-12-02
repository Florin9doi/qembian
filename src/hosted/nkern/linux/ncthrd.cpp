// Hosted EKA2 nanokernel, Linux platform: nanothread creation, diversion, exit.
// Ported from e32/nkern/win32/ncthrd.cpp (Copyright (c) 1998-2009 Nokia Corporation and/or its
// subsidiary(-ies), Eclipse Public License v1.0). Changes: Win32 threads -> LxCreateThread, the
// diversion edits the parked thread's signal context instead of GetThreadContext/SetThreadContext,
// no SEH (exceptions arrive as signals). The CPU's parts (DivertHook, the context edit of a diversion, the exception
// record and trampoline) are in nkern/linux/<cpu>/ncthrd_cpu.cpp (hosted-arm64 P1 split).

#define __INCLUDE_NTHREADBASE_DEFINES__
#include "nk_priv.h"

const TInt KMaxParameterBlock = 512;

struct SCreateThread
	{
	const SNThreadCreateInfo* iInfo;
	NFastMutex iHandoff;
	};

TInt NThread::StartThread(TAny* aParam)
//
// The host thread entry point for nanothreads: runs once scheduled for the first time (resumed
// from its creation suspend with the kernel locked, holding the hand-off fast mutex).
//
	{
	SCreateThread* init = static_cast<SCreateThread*>(aParam);
	NThread& me=*static_cast<NThread*>(init->iHandoff.iHoldingThread);
	SchedulerRegister(me);
	NKern::Unlock();
	const SNThreadCreateInfo& info = *init->iInfo;
	TUint8 parameterBlock[KMaxParameterBlock];
	TAny* parameter=(TAny*)info.iParameterBlock;
	if (info.iParameterBlockSize)
		{
		__NK_ASSERT_DEBUG(TUint(info.iParameterBlockSize)<=TUint(KMaxParameterBlock));
		parameter=parameterBlock;
		memcpy(parameterBlock,info.iParameterBlock,info.iParameterBlockSize);
		}
	NThreadFunction threadFunction=info.iFunction;
	me.iUserStackBase = (((TLinAddr)&parameterBlock)+0xfff)&~0xfff; // base address of stack
	NKern::FMSignal(&init->iHandoff);
	threadFunction(parameter);
	NKern::Exit();
	return 0;
	}

TInt NThread::Create(SNThreadCreateInfo& aInfo, TBool aInitial)
	{
	iLx = NULL;
	iInKernel = 1;
	iDivert = NULL;
	iDiverted = EFalse;
	iDivertReturn = NULL;
	iWakeup = aInitial ? ERelease : EResumeLocked;	// mark new threads as created (=> host suspend)
	new (&iScheduleLock) TLxEvent;
	TInt r=NThreadBase::Create(aInfo,aInitial);
	if (r!=KErrNone)
		return r;
	if (aInitial)
		{
		LxInit();
		iLx = LxSelf();
		FastCounterInit();
		iUserStackBase = (((TLinAddr)&r)+0xfff)&~0xfff; // base address of stack
		SchedulerInit(*this);
		return KErrNone;
		}
	SCreateThread start;
	start.iInfo = &aInfo;
	iLx = LxCreateThread(&StartThread, &start, FALSE, this);
	if (iLx == NULL)
		return KErrNoMemory;
	NKern::Lock();
	ForceResume();	// mark the thread as ready
	// hold the hand-off mutex for the new thread, it releases it once it has copied what it needs
	start.iHandoff.iHoldingThread = this;
	iHeldFastMutex = &start.iHandoff;
	Suspend(1);		// will defer as holding a fast mutex (implicit critical section)
	start.iHandoff.Wait();
	start.iHandoff.Signal();
	NKern::Unlock();
	return KErrNone;
	}

void NThread::Diverted()
//
// Called (through DivertHook) in the context of a diverted thread, kernel locked
//
	{
	NThread& me = *static_cast<NThread*>(TheScheduler.iCurrentThread);
	__NK_ASSERT_ALWAYS(TheScheduler.iKernCSLocked == 1);
	__NK_ASSERT_ALWAYS(me.iDiverted);
	NThread::TDivert divert = me.iDivert;
	me.iDiverted = EFalse;
	me.iDivert = NULL;
	me.iDivertReturn = NULL;
	EnterKernel(FALSE);
	if (divert)
		divert();	// does not return
	NKern::Unlock();
	LeaveKernel();
	}

extern "C" void NThread__Diverted()
	{
	NThread::Diverted();
	}

extern "C" TAny* NThread__DivertReturn()
	{
	return static_cast<NThread*>(TheScheduler.iCurrentThread)->iDivertReturn;
	}


void NThread::Divert(TDivert aDivert)
	{
	iDivert = aDivert;
	if (iWakeup == EResume)
		iWakeup = EResumeDiverted;
	else
		__NK_ASSERT_ALWAYS(iWakeup == ERelease);
	}

void NThread::ExitSync()
//
// Diversion used to terminate 'stillborn' threads.
// On entry, kernel is locked, interrupts are restored
//
	{
	NThreadBase& me=*TheScheduler.iCurrentThread;
	me.iHeldFastMutex->Signal();	// release the interlock
	me.iNState=EDead;				// mark ourselves as dead which will take thread out of scheduler
	TheScheduler.Remove(&me);
	RescheduleNeeded();
	TScheduler::Reschedule();	// this won't return
	FAULT();
	}

void NThread::Stillborn()
//
// Called if the new thread creation was aborted - so it will not be killed in the usual manner
//
	{
	if (!iLx)
		return;
	NKern::Lock();
	Divert(&ExitSync);
	ForceResume();
	// create and assign mutex to stillborn thread
	NFastMutex interlock;
	interlock.iHoldingThread=this;
	iHeldFastMutex=&interlock;
	interlock.Wait();			// interlock on thread exit handler
	interlock.Signal();
	NKern::Unlock();
	}

void NThread::ExitAsync()
//
// Diversion used to terminate 'killed' threads.
// On entry, kernel is locked, interrupts are restored
//
	{
	NThreadBase& me = *TheScheduler.iCurrentThread;
	me.iCsCount = 0;
	__NK_ASSERT_ALWAYS(static_cast<NThread&>(me).iInKernel>0);
	me.Exit();
	}

void NThreadBase::OnKill()
	{
	}

void NThreadBase::OnExit()
	{
	}

inline void NThread::DoForceExit()
	{
	__NK_ASSERT_DEBUG(TheScheduler.iKernCSLocked);
	Divert(&ExitAsync);
	}

void NThreadBase::ForceExit()
//
// Called to force the thread to exit when it resumes
//
	{
	static_cast<NThread*>(this)->DoForceExit();
	}

// ---- hardware exceptions (SIGSEGV, SIGBUS, SIGILL, SIGFPE on a nanothread) ----
// As NThread::ExceptionHandler / NThread::Exception / NThread__HandleException of the Win32 emulator:
// the signal handler enters the kernel and locks it, writes the exception record (TWin32ExcInfo: the
// faulting registers) on the thread's own stack below the faulting sp and sends the thread to
// HostedExcTrampoline. Outside the signal handler that unlocks the kernel and runs the thread's exception
// handler (the kernel's Exc::Dispatch: an exception trap - IPC, SafeRead - takes over, or the thread is
// panicked, or the kernel faults). If the handler returns, every register is restored and execution
// continues at the record's pc.


extern "C" void NThread__HostedHandleException(TWin32ExcInfo* aExc)
	{
	NKern::Unlock();
	if (TheScheduler.iKernCSLocked)
		{
		KPrintf("HOSTED: exception with the kernel locked: signal %d addr %08x pc %08x", aExc->iExcCode,
		        aExc->iExcDataAddress, aExc->iPc);
		FAULT();
		}
	NThread* me = static_cast<NThread*>(TheScheduler.iCurrentThread);
	__NK_ASSERT_DEBUG(me->iInKernel);
	aExc->iFlags = me->iInKernel == 1 ? 0 : TWin32ExcInfo::EExcInKernel;
	aExc->iHandler = NULL;
	me->iHandlers->iExceptionHandler(aExc, me);	// may not return (exception trap, panic)
	LeaveKernel();
	if (aExc->iHandler)						// a user handler set by the kernel handler
		aExc->iHandler(aExc->iParam[0], aExc->iParam[1]);
	LxCpuExcResumeFixup(aExc);			// per CPU (the ARM Thumb bit of the resume address)
	}


// Hosted EKA2: the nanokernel's Linux platform (replaces include/nkern/win32/nk_plat.h).
// Derived from the Symbian Win32 emulator nanokernel (EPL v1.0, Nokia), same model: every nanothread
// is a host thread that runs only while the EKA2 scheduler has picked it; a thread parks on its own
// schedule lock (an auto-reset futex event in place of a Win32 event); "interrupts" are host threads
// that suspend the current nanothread (a signal in place of SuspendThread) while they run.
// docs/hosted-eka2/architecture.md, docs/hosted-eka2/nanokernel.md.

#ifndef __NK_LINUX_H__
#define __NK_LINUX_H__

#include <hrt.h>
#include "../../guest/guest.h"

// ---- host primitives ----
// auto-reset event (Win32 CreateEvent(bManualReset=FALSE)): Set wakes one waiter or stays signalled
struct TLxEvent
	{
	volatile TInt iState;
	inline TLxEvent() : iState(0) {}
	void Set();
	void Wait();
	};

// counting semaphore (Win32 CreateSemaphore)
struct TLxSemaphore
	{
	volatile TInt iCount;
	inline TLxSemaphore() : iCount(0) {}
	void Signal();
	void Wait();
	};

class NThread;
// per host thread record; TPIDRURO of every host thread we create points at its own (LxSelf)
struct SLxThread
	{
	TInt iTid;
	NThread* iNThread;		// null for an 'interrupt' (event) thread
	volatile TInt iSuspend;	// host suspend count (Win32 SuspendThread/ResumeThread)
	volatile TInt iAck;		// 1 while parked in the suspend handler
	hucontext* iCtx;		// the parked thread's saved context (valid while iAck)
	TUint32 iSvcTop;		// the supervisor stack top while the thread runs user code (guest/native), 0: none
	};

// the CPU's part of the platform (nkern/linux/<cpu>/lxcpu.h: TLS register, signal context, exception registers)
#include <lxcpu.h>

SLxThread* LxSelf();
TBool LxOnHostStack(SLxThread* aT, TUint32 aSp);	// aSp on the thread's own (supervisor) stack: not user code
TInt LxSuspend(SLxThread* aT);	// previous count; returns once the thread is parked
TInt LxResume(SLxThread* aT);	// previous count
void LxInit();

// The exception context handed to the kernel's exception handlers (Exc::Dispatch, IPC/kernel exception
// traps). Same name and the same leading fields as the Win32 emulator's (TWin32ExcInfo, EPL, Nokia) so
// that the ported kernel code reads it unchanged; the CPU's registers (lxcpu.h) instead of x86 ones.
typedef void (*TExcHandler)(TAny*,TAny*);
struct TWin32ExcInfo
	{
	enum {EExcInKernel = 0x1};
public:
	TExcHandler iHandler;		// set by the exception handler: called on the faulting thread after return
	TAny* iParam[2];
	TUint iFlags;
	TUint32 iExcType;			// TExcType, filled in by EPOC
	TUint32 iExcCode;			// the Linux signal number
	TUint32 iExcDataAddress;	// the faulting data address (si_addr)
	LX_EXC_REGS					// the faulting registers: per CPU (lxcpu.h)
	};

typedef TInt (*TLxThreadFunction)(TAny*);
SLxThread* LxCreateThread(TLxThreadFunction aFunc, TAny* aArg, TBool aRun, NThread* aNThread);

enum TEmulThreadType
	{
	EThreadEvent,	// an 'interrupt' thread
	EThreadNKern	// a nanothread
	};

class NThread : public NThreadBase
	{
public:
	typedef void (*TDivert)();
	enum TWakeup {ERelease,EResume,EResumeLocked,EIdle,EEscaped,EResumeDiverted};
public:
	TInt Create(SNThreadCreateInfo& aInfo, TBool aInitial);
	void Stillborn();
	void DoForceExit();
	IMPORT_C static void Idle();
	TBool WakeUp();
	TBool IsSafeToPreempt();
	void Divert(TDivert aDivert);
	void ApplyDiversion();
private:
	static TInt StartThread(TAny* aParam);
	static void ExitSync();
	static void ExitAsync();
public:
	static void Diverted();
public:
	SLxThread* iLx;			// the host thread
	TLxEvent iScheduleLock;	// scheduling interlock
	TBool iDiverted;		// the thread is being diverted
	TDivert iDivert;		// function to invoke after reschedule, may be null
	TAny* iDivertReturn;	// return address from diversion
	TUint64 iDivertPc;		// arm64 (a64/ncthrd_cpu.cpp): the full interrupted pc (it may be in 64-bit nucleus code)
	TUint32 iDivertSp;		// the stack the diversion runs on: the supervisor stack for a thread in user code, else 0
	xg_context iGuest;		// the thread's user-mode CPU state (guest/guest.h)
	TUint64 iEngine;		// the engine's own handle for the thread (the translator's thread), 0 = none
	TInt iInKernel;			// the thread is running 'in' the kernel
	TWakeup iWakeup;		// how to wake up the thread
	TLinAddr iUserStackBase;
	};

IMPORT_C SLxThread* CreateLinuxThread(TEmulThreadType aType, TLxThreadFunction aThreadFunc, TAny* aPtr, TBool aRun);
IMPORT_C void StartOfInterrupt();
IMPORT_C void EndOfInterrupt();

void SchedulerInit(NThread& aInit);
void SchedulerRegister(NThread& aSelf);
NThread* SchedulerThread();
NThread& CheckedCurrentThread();
void SchedulerLock();
void SchedulerUnlock();
void SchedulerEscape();
void SchedulerReenter();

inline void EnterKernel(TBool aCheck=TRUE)
	{
	if (++CheckedCurrentThread().iInKernel==1 && aCheck)
		{
		NThread& t = CheckedCurrentThread();
		__NK_ASSERT_ALWAYS(t.iCsCount==0);
		__NK_ASSERT_ALWAYS(t.iHeldFastMutex==0);
		__NK_ASSERT_ALWAYS(TheScheduler.iKernCSLocked==0);
		}
	}

void LeaveKernel();

class LinuxInterrupt
	{
public:
	void Init();
	TInt Mask();
	void Restore(TInt aLevel);
	void Begin();
	void End();
	inline TBool InInterrupt() const
		{return iInterrupted!=0;}
	void ForceReschedule();
	inline TBool InterruptsStatus(TBool aRequest) const
		{return aRequest?(iLevel==0):(iLevel!=0);}
	void Dump();
private:
	static void Reschedule(TAny*);
private:
	volatile TInt iLock;
	TLxSemaphore iQ;
	TBool iQReady;
	volatile TInt iOwner;
	TInt iLevel;
	TBool iRescheduleOnExit;
	NThread* iInterrupted;
	NThread iScheduler;
	};

extern LinuxInterrupt TheInterrupt;
void FastCounterInit();

#endif

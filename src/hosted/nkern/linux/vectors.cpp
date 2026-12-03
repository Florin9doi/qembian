// Hosted EKA2 nanokernel, Linux platform: exec call dispatch.
// Dispatch() is ported from e32/nkern/win32/vectors.cpp (Copyright (c) 1998-2009 Nokia Corporation
// and/or its subsidiary(-ies), Eclipse Public License v1.0). Change: an invalid exec number also leaves
// the kernel (the Win32 version returned with iInKernel still raised).
// Entry (per CPU, nkern/linux/<cpu>/vectors_cpu.cpp): on ARM the phone's EUSER stubs are `svc #n; bx lr`, trapped
// by seccomp or patched into direct calls; HostedExecCall below is the common path.

#include "nk_priv.h"

typedef TInt (*TExecHandler)(TInt, TInt, TInt, TInt);
typedef void (*TPreprocessHandler)(TInt*, TUint32);

inline TInt Invoke(TLinAddr aHandler, const TInt* aArgs)
	{
	return (TExecHandler(aHandler))(aArgs[0], aArgs[1], aArgs[2], aArgs[3]);
	}

volatile TUint32 HostedExecCalls;	// every exec call (trapped or through a patched stub; HostedExecSigsys: the trapped ones)
TInt HostedTraceExecs;				// > 0: print that many trapped execs (number, arguments, result)
void (*HostedExecTraceWho)(char* aBuf, TInt aMax);	// the kernel layer: the current thread's full name
const char* HostedTraceExecsMatch;	// trace only threads whose name contains this (htest XTRACE_THREAD)

static TBool Contains(const char* aH, const char* aN)
	{
	TInt l = strlen(aN);
	for (; *aH; ++aH)
		if (!memcmp(aH, aN, l))
			return ETrue;
	return EFalse;
	}

TInt HostedBTraceExecNo = -1;			// the BTraceOut exec number, once Dispatch has seen it
TLinAddr HostedBTraceOutHandler;			// the kernel layer's BTraceOut exec handler (kplat.cpp)
const TUint8* HostedBTraceFilter;		// its primary filter, a byte per category
TUint32 HostedBTraceFast;				// BTraceOuts answered without entering the kernel (tests)

/** Executive dispatch: aArgs is an array of up to 4 arguments; returns the exec's result */
EXPORT_C TInt Dispatch(TInt aFunction, TInt* aArgs)
	{
	NThread& me = *static_cast<NThread*>(TheScheduler.iCurrentThread);
	__NK_ASSERT_ALWAYS(!me.iDiverted);
	// fast path: a trace whose category is filtered out (kplat.cpp SBTraceFastInit)
	if (!(aFunction & 0x800000) && HostedBTraceFilter && me.iSlowExecTable)
		{
		const SSlowExecTable* t = (const SSlowExecTable*)((const TUint8*)me.iSlowExecTable - _FOFF(SSlowExecTable,iEntries));
		if (TUint(aFunction) < TUint(t->iSlowExecCount) && (TLinAddr)t->iEntries[aFunction].iFunction == HostedBTraceOutHandler &&
		    !HostedBTraceFilter[((TUint32)aArgs[0] >> 16) & 0xff])
			{
			++HostedBTraceFast;

			// from now on the CPU's exec entry answers it itself (ARM: the trampolines, one word each)
			if (HostedBTraceExecNo != aFunction)
				{
				HostedBTraceExecNo = aFunction;
				LxCpuRetargetBTrace(aFunction);
				}
			return EFalse;
			}
		}
	EnterKernel();
	if (aFunction & 0x800000)
		{
		aFunction &= 0x7fffff;
		// fast exec
		const SFastExecTable* table = me.iFastExecTable;
		if (aFunction == 0)
			{
			// special case fast exec call
			NKern::WaitForAnyRequest();
			LeaveKernel();
			return 0;
			}
		if (table && TUint(aFunction) < TUint(table->iFastExecCount))
			{
			NKern::Lock();
			TInt r = Invoke(table->iFunction[aFunction-1], aArgs);
			NKern::Unlock();
			LeaveKernel();
			return r;
			}
		// invalid exec number passed, so ensure we invoke the invalid exec handler
		aFunction = -1;
		}

	// slow exec
	const SSlowExecTable* table = (const SSlowExecTable*)((const TUint8*)me.iSlowExecTable - _FOFF(SSlowExecTable,iEntries));
	if (TUint(aFunction) >= TUint(table->iSlowExecCount))
		{
		TInt r = Invoke(table->iInvalidExecHandler, aArgs);
		LeaveKernel();
		return r;
		}
	const SSlowExecEntry& e = table->iEntries[aFunction];
	if (e.iFlags & KExecFlagClaim)
		NKern::LockSystem();
	if (e.iFlags & KExecFlagPreprocess)
		{
		// replace the first argument with the result of preprocessing
		TPreprocessHandler preprocesser = (TPreprocessHandler)table->iPreprocessHandler;
		preprocesser(aArgs, e.iFlags);
		}
	TInt r = Invoke(e.iFunction, aArgs);
	if (e.iFlags & KExecFlagRelease)
		NKern::UnlockSystem();
	LeaveKernel();
	return r;
	}

// one exec call from user code: trace (htest --xtrace) and dispatch; aArgs = r0..r3 as the stub got them.
// Entered by the CPU's exec entry (arm/vectors_cpu.cpp: the SIGSYS trap and the patched stubs).
// htest --env GLSTAT=1: calls per exec number, for the per-second top list (hgl.cpp HostedGlStat)
TUint32 HostedExecCount[2][256];			// [fast][number & 0xff]
TUint32 HostedExecLastLr[2][256];
// htest --phone --env IPCSTAT=1: synchronous sends (exec IPCEXEC, the 808's 0x4f) per sending thread and function
// (Ctrl+P: IPCFN lines). Open addressing, 1024 entries; full: not counted.
struct SIpcFn { TUint32 iThread, iFunction, iCount, iServer; };
SIpcFn HostedIpcFn[1024];
TUint32 HostedIpcExec = 0xffffffffu;		// set by the phone test when IPCSTAT is on
TUint32 (*HostedSendTarget)(TInt aHandle);	// the session handle's server (kn_efile), 0: unknown
static void CountSend(TInt aHandle, TUint32 aFunction)
	{
	TUint32 t = (TUint32)TheScheduler.iCurrentThread;
	TUint32 sv = HostedSendTarget ? HostedSendTarget(aHandle) : 0;
	TUint32 h = (t >> 4) * 31 + aFunction * 7 + (sv >> 4);
	for (TInt i = 0; i < 1024; ++i)
		{
		SIpcFn& e = HostedIpcFn[(h + i) & 1023];
		if (e.iCount && (e.iThread != t || e.iFunction != aFunction || e.iServer != sv))
			continue;
		e.iThread = t;
		e.iFunction = aFunction;
		e.iServer = sv;
		++e.iCount;
		return;
		}
	}

TInt HostedExecCall(TUint32 n, TInt* aArgs, TUint32 lr)
	{
	++HostedExecCalls;
	if (n == HostedIpcExec)
		CountSend(aArgs[0], (TUint32)aArgs[1]);
	++HostedExecCount[(n & 0x800000) ? 1 : 0][n & 0xff];
	HostedExecLastLr[(n & 0x800000) ? 1 : 0][n & 0xff] = lr;
	TUint32 a0 = aArgs[0], a1 = aArgs[1], a2 = aArgs[2], a3 = aArgs[3];
	// an exec number no table has (the thread is panicked KERN-EXEC 27 by the invalid-exec handler): say which and from
	// where, once per number (2026-12-01, hosted-arm64 P2: Wserv died of it after the exec-path change)
	{
	static TUint32 Reported[8];
	TUint32 fn = n & 0x7fffff;
	if (fn > 0x400 && Reported[fn & 7] != n)
		{
		Reported[fn & 7] = n;
		hprintf("HOSTED: exec %x out of range (lr %08x, r0-r3 %08x %08x %08x %08x)\n", n, lr, a0, a1, a2, a3);
		}
	}
	TBool trace = HostedTraceExecs > 0;
	char who[80];
	who[0] = 0;
	if (trace && HostedExecTraceWho)
		{
		HostedExecTraceWho(who, sizeof who);
		if (HostedTraceExecsMatch && !Contains(who, HostedTraceExecsMatch))
			trace = EFalse;
		}
	if (trace)
		{
		--HostedTraceExecs;
		hprintf("EXEC %s %x (%08x %08x %08x %08x) [lr %08x] %s\n", (n & 0x800000) ? "fast" : "slow",
		        n & 0x7fffff, a0, a1, a2, a3, lr, who);
		}
	TInt r = Dispatch((TInt)n, aArgs);
	if (trace)
		hprintf("     -> %08x\n", r);
	return r;
	}


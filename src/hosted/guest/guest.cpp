// The kernel's side of the user-mode execution interface (guest/guest.h; hosted-arm64 P2, plan 3.3).
// Thread entry as the phone's kernel lays it out, exec calls, exceptions delivered to user handlers as the ARM kernel
// does, the engine's code-change hooks. Engines: guest/native (32-bit ARM build), later the translator.
// Original work for qembian.
#include "memmodel.h"
#include <kernel/cache.h>
#include "../guest/guest.h"

// xg_the_engine: defined by the engine of the build (guest/native/native.cpp; arm64: kernel/linux/a64/kplat_cpu.cpp)

TInt HostedExecCall(TUint32 n, TInt* aArgs, TUint32 lr);	// nkern/linux/vectors.cpp

extern "C" xg_context* xg_k_current(void)
	{
	return &static_cast<NThread*>(TheScheduler.iCurrentThread)->iGuest;
	}

// ---- exec calls: r0-r3 in, r0 out; the reservation is cleared on kernel entry (plan 5.3) ----
extern "C" void xg_k_exec(xg_context* aCtx, uint32_t aN)
	{
	aCtx->excl_valid = 0;
	TInt args[4] = { (TInt)aCtx->r[0], (TInt)aCtx->r[1], (TInt)aCtx->r[2], (TInt)aCtx->r[3] };
	aCtx->r[0] = (uint32_t)HostedExecCall(aN, args, aCtx->r[14]);
	// r1-r3 as the argument block holds them after the exec (a preprocess handler may rewrite it): the trap's contract
	aCtx->r[1] = args[1];
	aCtx->r[2] = args[2];
	aCtx->r[3] = args[3];
	}

// ---- thread entry (kernel/arm/ckernel.cia DThread::EpocThreadFunction's user stack) ----
// At the top of the user stack a zeroed TLocalThreadData area (TPIDRURW points at it; its size and the offset of the
// thread ID are the personality's); below it a word only when there is no such area; below that the creation info
// block; sp -> the block, r4 = entry reason, r0-r3 = 0, pc = the entry point (bit 0: Thumb). The stack below sp is
// filled as the memory model leaves a new user stack (0x29292929: flexible mkernel.cpp "wipe user thread stack").
// a thread's last context switch (nkern/linux/ncsched.cpp ThreadExit): the engine frees its per-thread state
extern void (*HostedThreadExitHook)(NThread&);
static void GuestThreadExit(NThread& aThread)
	{
	if (xg_the_engine && xg_the_engine->thread_exit)
		xg_the_engine->thread_exit(&aThread);
	}

TUint32 HostedUserSpMisaligned;		// user threads entered with sp mod 8 unlike the phone's kernel (kn_efile)
TUint32 HostedGuestEntries;			// user threads entered through the interface (tests)

void HostedGuestEnterThread(DThread& aThread, TLinAddr aEntry, TInt aReason, const TAny* aBlock, TInt aBlockSize,
                            TInt aLtdSize, TUint32 aThreadId, TInt aIdOffset)
	{
	__NK_ASSERT_ALWAYS(xg_the_engine && aThread.iUserStackRunAddress && aThread.iUserStackSize);
	TLinAddr top = (aThread.iUserStackRunAddress + aThread.iUserStackSize) & ~7u;
	TLinAddr ltd = top - aLtdSize;
	memclr((TAny*)ltd, aLtdSize);
	if (aIdOffset >= 0)
		*(TUint32*)(ltd + aIdOffset) = aThreadId;
	TLinAddr sp = ltd;
	// a word below the thread data only without a user-side thread data block (ckernel.cia; bug 2026-11-12: always
	// skipping it put every 808 user stack at 4 mod 8 and SQLite's 64-bit varargs read the wrong slot)
	if (aLtdSize == 0)
		sp -= 4;
	sp -= aBlockSize;
	memcpy((TAny*)sp, aBlock, aBlockSize);
	TLinAddr expect = aLtdSize ? top - aLtdSize - aBlockSize : top + 4 - aBlockSize;	// ckernel.cia's sp mod 8
	if ((expect ^ sp) & 7)
		++HostedUserSpMisaligned;
	for (TUint32* w = (TUint32*)aThread.iUserStackRunAddress; (TLinAddr)w < sp - 8; ++w)
		*w = 0x29292929;
	xg_context& c = aThread.iNThread.iGuest;
	memclr(&c, sizeof(c));
	c.r[4] = (uint32_t)aReason;
	c.r[13] = sp;
	c.r[15] = aEntry & ~1u;
	c.cpsr = XG_CPSR_USER | ((aEntry & 1) ? XG_CPSR_T : 0);
	c.tpidrurw = ltd;
	++HostedGuestEntries;
	HostedThreadExitHook = GuestThreadExit;
	xg_the_engine->enter(&c);
	}

// ---- exceptions in user mode ----
// As the ARM kernel (kernel/arm/ckernel.cpp Exc::Dispatch, ckernel.cia PushExcInfoOnUserStack): a thread with an
// exception handler for the type gets, on its user stack (low to high), the exception type, iExcCode, iFaultAddress,
// iFaultStatus, cpsr, r0-r15; sp points at it, r4 = KModuleEntryReasonException, pc = the process's re-entry point in
// ARM state; the EXE's entry stub calls the handler and returns through the block (its `msr cpsr_fsxc` at +0x54).
// Until 2026-12-01 the hosted kernel called the re-entry point as a C function (r0 = reason): wrong registers for the
// stub, and impossible for translated code. Returns EFalse when the user stack cannot take the block.
TBool HostedGuestDeliverException(xg_context& aCtx, TInt aType, TUint32 aExcCode, TUint32 aFaultAddr, TUint32 aFaultStatus,
                                  TLinAddr aReentry)
	{
	TUint32 block[21];
	block[0] = (TUint32)aType;
	block[1] = aExcCode;
	block[2] = aFaultAddr;
	block[3] = aFaultStatus;
	block[4] = aCtx.cpsr;
	for (TInt i = 0; i < 16; ++i)
		block[5 + i] = aCtx.r[i];
	TLinAddr sp = aCtx.r[13] - sizeof(block);
	if (Kern::SafeWrite((TAny*)sp, block, sizeof(block)))
		return EFalse;					// a fault address came back: the stack is not writable
	aCtx.r[13] = sp;
	aCtx.r[4] = KModuleEntryReasonException;
	aCtx.r[15] = aReentry & ~1u;
	aCtx.cpsr &= ~XG_CPSR_T;
	aCtx.excl_valid = 0;
	return ETrue;
	}

// ---- code changes ----
EXPORT_C void Cache::IMB_Range(TLinAddr aBase, TUint aSize)
	{
	if (xg_the_engine)
		xg_the_engine->invalidate(aBase, aSize);
	}

void HostedGuestCodeLoaded(TLinAddr aBase, TUint aSize)
	{
	if (xg_the_engine)
		xg_the_engine->code_loaded(aBase, aSize);
	}

// a guest function called from kernel code (A::CallSupervisorFunction); the native engine's is plain ARM code
TUint32 HostedGuestCalls;
TInt HostedGuestCall(TUint32 aFunction, TUint32 aArg)
	{
	++HostedGuestCalls;
	if (xg_the_engine && xg_the_engine->call)
		return xg_the_engine->call(aFunction, aArg);
	return ((TInt (*)(TAny*))aFunction)((TAny*)aArg);
	}

// user memory at [aBase, aBase + aSize) is about to be decommitted, released, remapped or given other protections (the
// memory model: lxwin32.cpp, mlocal.cpp, mchunk.cpp): an engine drops what it translated from there (plan 5.7; the
// native engine has nothing to drop). Callable with the memory model's spin locks held: it never blocks or reschedules.
void HostedGuestMemChanged(TLinAddr aBase, TUint aSize)
	{
	if (xg_the_engine && xg_the_engine->code_unloaded && aSize)
		xg_the_engine->code_unloaded(aBase, aSize);
	}

void HostedGuestCodeUnloaded(TLinAddr aBase, TUint aSize)
	{
	if (xg_the_engine)
		xg_the_engine->code_unloaded(aBase, aSize);
	}

// ---- the context of a thread (debuggers, crash reports: plan 3.3) ----
TInt HostedGuestContext(DThread& aThread, xg_context& aOut)
	{
	if (!xg_the_engine || !xg_the_engine->get_context)
		return KErrNotSupported;
	return xg_the_engine->get_context(&aThread.iNThread, &aOut) == 0 ? KErrNone : KErrNotSupported;
	}

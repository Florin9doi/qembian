// Hosted EKA2 kernel platform, arm64 (ILP32): the exception trap's register save/restore and the entry into user code.
// The a64 twins of kernel/linux/arm/kplat_cpu.cpp (hosted-arm64 P1). Original work for qembian.
#include <kernel/kern_priv.h>
#include "plat_priv.h"

extern "C" {
void DefaultExcTrapHandler(TExcTrap* xt, DThread*, TAny*);
TInt HostedTrapFinish(TExcTrap* aTrap, TExcTrapHandler aHandler);
TInt HostedIpcTrapFinish(TIpcExcTrap* aTrap, DThread* aClient);
}

// A TExcTrap is a setjmp: Trap() saves x19-x28, x29, x30 and sp into iState (offset 0, 26 words: EXC_TRAP_CTX_SZ) and
// returns 0; HostedTrapRestore(trap, r) restores them and "returns from Trap()" with r. GCC ignores `naked` on aarch64,
// so the three Trap functions are assembler under their C++ names (Itanium mangling, the same as the ARM build's).
// iState may be only 4-aligned (an ILP32 class of TInts and pointers): stp/ldp to normal memory allow that.
static_assert(EXC_TRAP_CTX_SZ * 4 >= 13 * 8, "TExcTrap iState holds x19-x30 and sp");
__asm__(
	".text\n .balign 4\n"
	".global HostedTrapRestore\n .type HostedTrapRestore, %function\n HostedTrapRestore:\n"
	"	mov	w0, w0\n"
	"	ldp	x19, x20, [x0, #0]\n	ldp	x21, x22, [x0, #16]\n	ldp	x23, x24, [x0, #32]\n"
	"	ldp	x25, x26, [x0, #48]\n	ldp	x27, x28, [x0, #64]\n	ldp	x29, x30, [x0, #80]\n"
	"	ldr	x9, [x0, #96]\n"
	"	mov	sp, x9\n"
	"	mov	w0, w1\n"
	"	ret\n"
	"HostedTrapSave:\n"						// x0 = the trap (zero-extended): save, keep x0, x30
	"	stp	x19, x20, [x0, #0]\n	stp	x21, x22, [x0, #16]\n	stp	x23, x24, [x0, #32]\n"
	"	stp	x25, x26, [x0, #48]\n	stp	x27, x28, [x0, #64]\n	stp	x29, x30, [x0, #80]\n"
	"	mov	x9, sp\n"
	"	str	x9, [x0, #96]\n"
	"	ret	x10\n"
	// TExcTrap::Trap()
	".global _ZN8TExcTrap4TrapEv\n .type _ZN8TExcTrap4TrapEv, %function\n _ZN8TExcTrap4TrapEv:\n"
	"	mov	w0, w0\n"
	"	adr	x10, 1f\n"
	"	b	HostedTrapSave\n"
	"1:	adrp	x1, DefaultExcTrapHandler\n"
	"	add	x1, x1, :lo12:DefaultExcTrapHandler\n"
	"	b	HostedTrapFinish\n"
	// TExcTrap::Trap(TExcTrapHandler)
	".global _ZN8TExcTrap4TrapEPFvPS_P7DThreadPvE\n .type _ZN8TExcTrap4TrapEPFvPS_P7DThreadPvE, %function\n"
	"_ZN8TExcTrap4TrapEPFvPS_P7DThreadPvE:\n"
	"	mov	w0, w0\n"
	"	adr	x10, 2f\n"
	"	b	HostedTrapSave\n"
	"2:	b	HostedTrapFinish\n"
	// TIpcExcTrap::Trap(DThread*)
	".global _ZN11TIpcExcTrap4TrapEP7DThread\n .type _ZN11TIpcExcTrap4TrapEP7DThread, %function\n"
	"_ZN11TIpcExcTrap4TrapEP7DThread:\n"
	"	mov	w0, w0\n"
	"	adr	x10, 3f\n"
	"	b	HostedTrapSave\n"
	"3:	b	HostedIpcTrapFinish\n");

// The user-mode engine is the translator (guest/xlat/xlat_engine.cpp; hosted-arm64 P3a).
extern "C" const xg_engine xg_xlat_engine;
extern "C" const xg_engine* xg_the_engine = &xg_xlat_engine;

// A user exception's record carries the guest registers (iX[0-14] = r0-r14, iSp = r13, iPc = r15, iPstate = cpsr), not
// host ones: user code is translated, so no host register means anything to the kernel's handlers or the report. The
// exact guest state is the current thread's context (the translator left it there), which is what delivery changes.
TBool HostedExcToGuest(const TWin32ExcInfo&, xg_context& aC)
	{
	aC = *xg_k_current();
	return ETrue;
	}

void HostedGuestToExc(const xg_context& aC, TWin32ExcInfo& aR)
	{
	*xg_k_current() = aC;
	for (TInt i = 0; i < 15; ++i)
		aR.iX[i] = aC.r[i];
	aR.iX[30] = aC.r[14];
	aR.iSp = aC.r[13];
	aR.iPc = aC.r[15];
	aR.iPstate = aC.cpsr;
	}

extern "C" void NThread__HostedHandleException(TWin32ExcInfo* aExc);	// nkern/linux/ncthrd.cpp

// a guest exception from the engine's loop (not from a signal: the translator turned the host fault into an exact guest
// state first). As HostedNThreadException + its trampoline do for a fault in kernel code: kernel entered and locked, the
// record built, the thread's exception handler (Exc::Dispatch) run; returns when the thread goes on from aCtx.
static TUint32 SignalOf(TUint32 aType)
	{
	return aType == XG_EXC_UNDEF ? SIGILL : aType == XG_EXC_BKPT ? SIGTRAP : aType == XG_EXC_ALIGN ? SIGBUS : SIGSEGV;
	}

extern "C" void xg_k_exception(xg_context* aCtx, uint32_t aType, uint32_t aAddr)
	{
	__NK_ASSERT_ALWAYS(aCtx == xg_k_current());
	EnterKernel(FALSE);
	TheScheduler.iKernCSLocked = 1;		// as HostedNThreadException: no preemption until the handler runs
	TWin32ExcInfo x;
	memclr(&x, sizeof(x));
	x.iExcCode = SignalOf(aType);
	x.iExcDataAddress = aAddr;
	HostedGuestToExc(*aCtx, x);
	NThread__HostedHandleException(&x);
	}

// the exception report of Exc::Dispatch (serial log): the host registers of the fault and the kernel's frame chain
// (GCC aarch64 frames: [x29] = the previous x29, [x29 + 8] = the return address; the stack is below 4 GB)
void HostedExcReport(const TWin32ExcInfo& aR, DThread* aT)
	{
	Kern::Printf("Exc signal %d addr %08x pc %08x lr %08x sp %08x pstate %08x %s", aR.iExcCode, aR.iExcDataAddress,
	             (TUint32)aR.iPc, (TUint32)aR.iX[30], (TUint32)aR.iSp, (TUint32)aR.iPstate,
	             (aR.iFlags & TWin32ExcInfo::EExcInKernel) ? "(kernel)" : "(user)");
	for (TInt i = 0; i < 28; i += 4)
		Kern::Printf(" X%d=%08x X%d=%08x X%d=%08x X%d=%08x", i, (TUint32)aR.iX[i], i + 1, (TUint32)aR.iX[i + 1],
		             i + 2, (TUint32)aR.iX[i + 2], i + 3, (TUint32)aR.iX[i + 3]);
	Kern::Printf(" X28=%08x FP=%08x thread %O", (TUint32)aR.iX[28], (TUint32)aR.iX[29], aT);
	if (aR.iFlags & TWin32ExcInfo::EExcInKernel)
		{
		TUint32 f[8] = {};
		TUint64 fp = aR.iX[29];
		for (TInt n = 0; n < 8 && fp > 0x1000 && fp < 0x100000000ull && (fp & 7) == 0; ++n)
			{
			const TUint64* frame = (const TUint64*)(TLinAddr)fp;
			f[n] = (TUint32)frame[1];
			if (frame[0] <= fp)
				break;
			fp = frame[0];
			}
		Kern::Printf(" frames: %08x %08x %08x %08x %08x %08x %08x %08x", f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
		}
	}

void HostedExcFaultLine(const TWin32ExcInfo& aR)
	{
	hprintf("KERNEL EXCEPTION: signal %u addr %08x pc %08x lr %08x\n", aR.iExcCode, aR.iExcDataAddress, (TUint32)aR.iPc,
	        (TUint32)aR.iX[30]);
	}

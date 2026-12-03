// Hosted EKA2, Linux platform, arm64: fault fix-ups (none: code probes and ARM11 emulation act on guest ARM code, which
// the translator handles from P3) and the fault report's registers. Original work for qembian.
#define __INCLUDE_NTHREADBASE_DEFINES__
#include <nk_priv.h>

// the translator first (guest/xlat/xlat_engine.cpp): a fault in translated code becomes an exact guest state (or a retry
// of a write to a page it protected); a kernel write to such a page (an IPC copy into user memory) retries
// (a hook: the nanokernel-only tests link no engine)
TBool (*HostedSignalHook)(TInt aSig, TUint32 aAddr, TAny* aUc);
TBool LxCpuFaultFixup(TInt aSig, hucontext* aUc)
	{
	return HostedSignalHook && HostedSignalHook(aSig, (TUint32)aUc->mc.fault_address, aUc);
	}

// a copy that survives a bad address (arm/lxprobe.cpp: a fault-recovered routine there): here still process_vm_readv
// on ourselves [doubt: the arm64 build could take the arm one's exception-table routine; its signal path goes through
// the translator's hook first]
TUint32 HostedSafeCopyFaults;
extern "C" TInt LxCpuSafeCopy(TAny* aDst, const TAny* aSrc, TUint32 aLen)
	{
	hiovec local = hiov(aDst, aLen), remote = hiov((TAny*)aSrc, aLen);
	TInt r = hsys(SYS_process_vm_readv, hgetpid(), &local, 1, &remote, 1, 0);
	if (r == (TInt)aLen)
		return KErrNone;
	++HostedSafeCopyFaults;
	return KErrBadDescriptor;
	}

TInt HostedProbeHits;
TInt HostedAddProbe(TUint32)
	{
	return KErrNotSupported;		// probes on guest code: a translator feature (plan 5.5, P3)
	}
TInt HostedAddProbeIf(TUint32, TInt, TUint32)
	{
	return KErrNotSupported;
	}
volatile TUint32 HostedArm11Emulated;

// lxhost.cpp FaultHandler: the per-page execute grant for user data (arm/lxprobe.cpp, HOSTED_DATA_NOEXEC) is a 32-bit
// ARM host's: here guest code is never run natively (the translator reads it), so no fetch fault is ever a grant
volatile TUint32 HostedExecGrants;
TBool HostedExecGrant(TLinAddr, hucontext*)
	{
	return EFalse;
	}
TInt HostedAddCapture(TUint32, TUint32)
	{
	return KErrNotSupported;		// block capture on guest code: the translator's (P3)
	}

// registers, the frame chain and the stack words; aStackLo: the thread's mapping (guard page first), 0 if unknown
void LxCpuDumpFault(hucontext* aUc, TLinAddr aFaultAddr, TLinAddr aStackLo)
	{
	hsigcontext& c = aUc->mc;
	hprintf("  pc %08x%08x lr %08x%08x sp %08x%08x pstate %08x%s\n", (TUint32)(c.pc >> 32), (TUint32)c.pc,
	        (TUint32)(c.regs[30] >> 32), (TUint32)c.regs[30], (TUint32)(c.sp >> 32), (TUint32)c.sp, (TUint32)c.pstate,
	        aStackLo && aFaultAddr >= aStackLo && aFaultAddr < aStackLo + 0x1000 ? "  STACK OVERFLOW (guard page)" : "");
	for (TInt i = 0; i < 30; i += 6)
		hprintf("  x%d %08x %08x %08x %08x %08x %08x\n", i, (TUint32)c.regs[i], (TUint32)c.regs[i + 1], (TUint32)c.regs[i + 2],
		        (TUint32)c.regs[i + 3], (TUint32)c.regs[i + 4], (TUint32)c.regs[i + 5]);
	hprintf("  frames:");
	TLinAddr fp = (TLinAddr)c.regs[29], ret;
	for (TInt i = 0; i < 40 && fp > 0x1000 && (fp & 7) == 0 && c.regs[29] < 0x100000000ull; ++i)
		{
		TBool more = LxCpuFrameNext(fp, ret);
		hprintf(" %08x", ret);
		if (!more)
			break;
		}
	hprintf("\n");
	if (c.sp >= 0x100000000ull)
		return;
	TUint32 sp = (TUint32)c.sp;
	if (aStackLo && sp - aStackLo < 0x1000 + 32)
		sp = aStackLo + 0x1000;		// overflowed: show the stack's lowest words
	const TUint32* w = (const TUint32*)sp;
	hprintf("  stack %08x %08x %08x %08x %08x %08x %08x %08x\n", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
	}

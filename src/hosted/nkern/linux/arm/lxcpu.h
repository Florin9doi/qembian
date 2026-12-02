// Hosted EKA2, Linux platform, per-CPU part: 32-bit ARM (the kernel and the phone's ROM code in one AArch32 EL0
// process). Included by nk_plat.h (htest: -I nkern/linux/arm). The generic platform files reach the CPU only
// through what is declared here (hosted-arm64 P1, docs/hosted-eka2/arm64/plan.md 3.3). Original work for qembian.
#ifndef __LXCPU_H__
#define __LXCPU_H__

#define __HOSTED_CPU_ARM__ 1

// the host thread's record: TPIDRURO (c13,c0,3), set with the ARM set_tls call (TPIDRURW is the Symbian user side's)
inline TUint32 LxCpuGetTls()
	{
	TUint32 v;
	__asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(v));
	return v;
	}
inline void LxCpuSetTls(TAny* aT)
	{
	hsys(SYS_ARM_set_tls, aT);
	}

// the interrupted state in a signal context
inline TUint32 LxCtxPc(const hucontext* aUc) { return aUc->mc.pc; }
inline TUint32 LxCtxLr(const hucontext* aUc) { return aUc->mc.lr; }
inline TUint32 LxCtxSp(const hucontext* aUc) { return aUc->mc.sp; }
inline TUint32 LxCtxFp(const hucontext* aUc) { return aUc->mc.fp; }
inline TBool LxCtxThumb(const hucontext* aUc) { return (aUc->mc.cpsr & 0x20) != 0; }

// one step up the frame-pointer chain (clang ARM frames: fp -> {saved fp, lr}); EFalse at the end
inline TBool LxCpuFrameNext(TLinAddr& aFp, TLinAddr& aRet)
	{
	const TUint32* f = (const TUint32*)aFp;
	aRet = f[1];
	TLinAddr next = f[0];
	if (next <= aFp)
		return EFalse;
	aFp = next;
	return ETrue;
	}

// the registers of the exception record (TWin32ExcInfo, nk_plat.h): ARM layout; the trampoline in
// arm/ncthrd_cpu.cpp reads them at fixed offsets (iSp 80, iLr 84, iPc 88, iCpsr 92)
#define LX_EXC_REGS \
	TUint32 iR[13];				/* r0-r12 */ \
	TUint32 iSp, iLr, iPc, iCpsr;

struct TWin32ExcInfo;
// before the exception record is used to resume (the Thumb bit of the resume address): arm/ncthrd_cpu.cpp
void LxCpuExcResumeFixup(TWin32ExcInfo* aExc);

// Dispatch has learnt the BTraceOut exec number: let the CPU's exec entry answer filtered traces itself
void LxCpuRetargetBTrace(TInt aN);

// SIGILL fix-ups before a fault is reported (code probes, ARM11 encodings ARMv8 rejects): arm/lxprobe.cpp
TBool LxCpuFaultFixup(TInt aSig, hucontext* aUc);
// the registers, frame chain and stack words of a fault report (lxhost.cpp FaultHandler)
void LxCpuDumpFault(hucontext* aUc, TLinAddr aFaultAddr, TLinAddr aStackLo);

#endif

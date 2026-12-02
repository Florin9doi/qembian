// Hosted EKA2, Linux platform, per-CPU part: arm64 with the ILP32 data model (the kernel as native arm64 code under the
// nucleus; hosted-arm64, docs/hosted-eka2/arm64/plan.md 3.2-3.3). Included by nk_plat.h (htest --arch a64:
// -I nkern/linux/a64). There is no guest (ARM) code in this process before the translator (P3): everything a
// signal interrupts here is kernel, runtime or nucleus code. Original work for qembian.
#ifndef __LXCPU_H__
#define __LXCPU_H__

#define __HOSTED_CPU_A64__ 1

// the host thread's record: TPIDR_EL0 (user-writable, per thread, kept by Linux; nothing else in this process uses it:
// no libc, no TLS variables in the kernel, the nucleus or the runtime)
inline TUint32 LxCpuGetTls()
	{
	TUint64 v;
	__asm__ volatile("mrs %0, tpidr_el0" : "=r"(v));
	return (TUint32)v;
	}
inline void LxCpuSetTls(TAny* aT)
	{
	TUint64 v = (TUint32)aT;
	__asm__ volatile("msr tpidr_el0, %0" :: "r"(v));
	}

// the interrupted state in a signal context (64-bit frame; kernel addresses are below 4 GB, a pc in the nucleus
// above it is shown truncated: only for reports)
inline TUint32 LxCtxPc(const hucontext* aUc) { return (TUint32)aUc->mc.pc; }
inline TUint32 LxCtxLr(const hucontext* aUc) { return (TUint32)aUc->mc.regs[30]; }
inline TUint32 LxCtxSp(const hucontext* aUc) { return (TUint32)aUc->mc.sp; }
inline TUint32 LxCtxFp(const hucontext* aUc) { return (TUint32)aUc->mc.regs[29]; }
inline TBool LxCtxThumb(const hucontext*) { return EFalse; }

// one step up the frame-pointer chain: AAPCS64 frame records are {x29, x30} as two 64-bit words, in ILP32 too
inline TBool LxCpuFrameNext(TLinAddr& aFp, TLinAddr& aRet)
	{
	const TUint64* f = (const TUint64*)aFp;
	aRet = (TLinAddr)f[1];
	TLinAddr next = (TLinAddr)f[0];
	if (next <= aFp || f[0] >> 32)
		return EFalse;
	aFp = next;
	return ETrue;
	}

// the registers of the exception record (TWin32ExcInfo, nk_plat.h): the native arm64 state of a kernel-side fault.
// a64/ncthrd_cpu.cpp's trampoline reads them at fixed offsets (asserted there). Guest (ARM) exceptions get their own
// ARM-shaped record from the guest context in P2.
#define LX_EXC_REGS \
	TUint32 iPad0; \
	TUint64 iX[31];				/* x0-x30 */ \
	TUint64 iSp, iPc, iPstate;

struct TWin32ExcInfo;
void LxCpuExcResumeFixup(TWin32ExcInfo* aExc);
void LxCpuRetargetBTrace(TInt aN);
TBool LxCpuFaultFixup(TInt aSig, hucontext* aUc);
void LxCpuDumpFault(hucontext* aUc, TLinAddr aFaultAddr, TLinAddr aStackLo);

#endif

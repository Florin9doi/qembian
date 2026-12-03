// htest-arch: arm (exec calls from ARM svc stubs)
// nk_svcwin: exec calls from svc instructions OUTSIDE the ROM's stub block. Regression for bug 2026-11-12:
// Belle FP2's EUSER (the 808) has inline svcs elsewhere in its code (CServer2::RunL's ServerReceive, svc
// 0x24); the seccomp trap covered only the stub block, so they reached Linux as system calls and the file
// server never received its second message. Now every svc in the Symbian code window (0x70000000-0xC0000000)
// traps, and an ARM svc that traps is patched into a direct call on its first execution.
// Layout (all inside the window): a stub block page (one `svc; bx lr` stub) and a function page with an
// inline svc: `str lr, [sp, #-4]!; svc #0x800001; ldr pc, [sp], #4`. Checks: the inline svc dispatches,
// it is patched after its first trap (the word becomes a branch), the patched path returns the same result,
// the stub in the block is patched at start as before.
// 2026-12-02 (N9 exec-path work, "what still traps"): an inline svc beyond branch range of the trampolines
// (0x7ff00000 +- 32 MB) cannot be patched: it keeps trapping and still works, it is counted as a patch failure (once
// per trap, without an mprotect pair each time), and its trap site is recorded with its count; a Thumb svc traps
// (counted apart) and dispatches. HostedExecSigsys counts every trap. A conditional svc (the 808 ROM's `svcne #0xdf`
// trapped ~76 times a second on the N9) is patched into a branch on the same condition: taken it runs the exec, not
// taken it falls through, as the svc did.
#include <nk_priv.h>

extern void HostedStartSystemTimer(TInt aPeriodUs);
extern TInt HostedExecTrapInit(TLinAddr aLo, TLinAddr aHi);
extern volatile TUint32 HostedExecSvcsPatchedOnTrap;
extern volatile TUint32 HostedExecSigsys, HostedExecSigsysThumb, HostedExecPatchFails;
struct TTrapSite { TUint32 iPc; TUint32 iCount; };
extern TTrapSite HostedExecTrapSites[64];
static TUint32 SiteCount(TUint32 aPc)
	{
	for (TInt i = 0; i < 64; ++i)
		if (HostedExecTrapSites[i].iPc == aPc)
			return HostedExecTrapSites[i].iCount;
	return 0;
	}

static TInt Fast1(TInt a) { return a + 1; }
static TInt Invalid(TInt) { return -5; }
static const struct { TInt iCount; TLinAddr iFn[1]; } FastTable = { 2, { (TLinAddr)&Fast1 } };
static const struct { TInt iCount; TLinAddr iInvalid; TLinAddr iPre; SSlowExecEntry iE[1]; } SlowTable = {
	1, (TLinAddr)&Invalid, 0, { { 0, (TLinAddr)&Invalid } } };

static const TLinAddr KBlock = 0x7f400000u, KFunc = 0x7f401000u;
static const TLinAddr KFar = 0x7c000000u;		// 64 MB below the trampolines: out of branch range
typedef TInt (*TFn)(TInt);
static NThread Initial, Main;

static void MainFn(TAny*)
	{
	static_cast<NThread*>(NKern::CurrentThread())->iInKernel = 0;		// "user mode"
	volatile TUint32* f = (volatile TUint32*)KFunc;
	TInt r1 = ((TFn)KFunc)(41);
	TUint32 patched = HostedExecSvcsPatchedOnTrap, w = f[1];
	TInt r2 = ((TFn)KFunc)(99);
	TUint32 patched2 = HostedExecSvcsPatchedOnTrap;
	TInt r3 = ((TFn)KBlock)(7);
	TFn cond = (TFn)(KFunc + 0x100);		// cmp r0, #0; svcne #0x800001; moveq r0, #77
	TInt c1 = cond(5), c0a = cond(0);
	TUint32 cw = ((TUint32*)(KFunc + 0x100))[2], csig = HostedExecSigsys;
	TInt c2 = cond(6), c0b = cond(0);
	TUint32 csig2 = HostedExecSigsys - csig;
	TUint32 sig0 = HostedExecSigsys;
	TInt f1 = ((TFn)KFar)(10), f2 = ((TFn)KFar)(20), f3 = ((TFn)KFar)(30);
	TUint32 sigFar = HostedExecSigsys - sig0;
	TInt t1 = ((TFn)(KFar + 0x100 + 1))(0);	// Thumb: push {lr}; svc #0; pop {pc}
	static_cast<NThread*>(NKern::CurrentThread())->iInKernel = 1;
	HCHECK(r1 == 42, "an inline svc outside the stub block dispatches (41 -> %d)", r1);
	HCHECK(patched == 1 && (w & 0xff000000u) == 0xea000000u, "it was patched into a branch on its first trap (%u, %08x)", patched, w);
	HCHECK(r2 == 100, "the patched path returns the same result (99 -> %d)", r2);
	HCHECK(patched2 == 1, "no further patching on the second call (%u)", patched2);
	HCHECK(r3 == 8 && ((TUint32*)KBlock)[0] == 0xe51ff004u, "the stub in the block is patched at start and works (%d)", r3);
	HCHECK(f1 == 11 && f2 == 21 && f3 == 31, "an svc out of trampoline range keeps working (%d %d %d)", f1, f2, f3);
	HCHECK(((TUint32*)KFar)[1] == 0xef800001u, "it is left an svc (%08x)", ((TUint32*)KFar)[1]);
	HCHECK(sigFar == 3 && HostedExecPatchFails == 3, "each of its 3 calls trapped (%u) and counted as a patch failure (%u)",
	       sigFar, HostedExecPatchFails);
	HCHECK(SiteCount(KFar + 4) == 3 && SiteCount(KFunc + 4) == 1, "trap sites: the far svc 3 times, the patched one once (%u %u)",
	       SiteCount(KFar + 4), SiteCount(KFunc + 4));
	HCHECK(t1 == -5 && HostedExecSigsysThumb == 1 && SiteCount(KFar + 0x102 + 1) == 1,
	       "a Thumb svc traps and dispatches (%d, %u thumb traps, site %u)", t1, HostedExecSigsysThumb, SiteCount(KFar + 0x103));
	HCHECK(c1 == 6 && c0a == 77, "a conditional svc: taken it dispatches (5 -> %d), not taken it falls through (%d)", c1, c0a);
	HCHECK((cw & 0xff000000u) == 0x1a000000u, "it was patched into a bne after its first trap (%08x)", cw);
	HCHECK(c2 == 7 && c0b == 77 && csig2 == 0, "patched: taken %d, not taken %d, no more traps (%u)", c2, c0b, csig2);
	HCHECK(HostedExecSigsys == 6, "6 traps in all: the inline svc once, the conditional one once, the far one 3 times, the Thumb one (%u)",
	       HostedExecSigsys);
	hexit(htest_done());
	}

int main(int, char**)
	{
	LxInit();
	TUint32* blk = (TUint32*)hmmap((TAny*)KBlock, 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC,
	                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	HCHECK((TLinAddr)blk == KBlock, "code pages in the Symbian window at %08x", KBlock);
	blk[0] = 0xef800001u;			// svc #0x800001 (fast exec 1)
	blk[1] = 0xe12fff1eu;			// bx lr
	TUint32* fn = (TUint32*)KFunc;
	fn[0] = 0xe52de004u;			// str lr, [sp, #-4]!
	fn[1] = 0xef800001u;			// svc #0x800001
	fn[2] = 0xe49df004u;			// ldr pc, [sp], #4
	TUint32* cf = fn + 0x40;		// KFunc + 0x100
	cf[0] = 0xe52de004u;			// str lr, [sp, #-4]!
	cf[1] = 0xe3500000u;			// cmp r0, #0
	cf[2] = 0x1f800001u;			// svcne #0x800001
	cf[3] = 0x03a0004du;			// moveq r0, #77
	cf[4] = 0xe49df004u;			// ldr pc, [sp], #4
	hsys(SYS_ARM_cacheflush, KBlock, KBlock + 0x2000, 0);
	hsys(SYS_mprotect, KBlock, 0x2000, PROT_READ | PROT_EXEC);
	TUint32* far = (TUint32*)hmmap((TAny*)KFar, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC,
	                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	HCHECK((TLinAddr)far == KFar, "a code page out of trampoline range at %08x", KFar);
	far[0] = 0xe52de004u;			// str lr, [sp, #-4]!
	far[1] = 0xef800001u;			// svc #0x800001
	far[2] = 0xe49df004u;			// ldr pc, [sp], #4
	TUint16* th = (TUint16*)(KFar + 0x100);
	th[0] = 0xb500;					// push {lr}
	th[1] = 0xdf00;					// svc #0 (slow exec 0: the invalid handler, -5)
	th[2] = 0xbd00;					// pop {pc}
	hsys(SYS_ARM_cacheflush, KFar, KFar + 0x1000, 0);
	hsys(SYS_mprotect, KFar, 0x1000, PROT_READ | PROT_EXEC);
	HCHECK(HostedExecTrapInit(KBlock, KBlock + 8) == 0, "exec trap: block %08x..%08x, window traps", KBlock, KBlock + 8);
	SNThreadCreateInfo info;
	memclr(&info, sizeof(info));
	info.iTimeslice = -1;
	NTimerQ::Init1(1000);
	NKern::Init(&Initial, info);
	HostedStartSystemTimer(1000);
	memclr(&info, sizeof(info));
	info.iFunction = &MainFn;
	info.iPriority = 25;
	info.iTimeslice = -1;
	info.iFastExecTable = (const SFastExecTable*)&FastTable;
	info.iSlowExecTable = (const SSlowExecTable*)&SlowTable;
	HCHECK(NKern::ThreadCreate(&Main, info) == KErrNone, "thread created");
	NKern::ThreadResume(&Main);
	for (;;)
		NKern::Idle();
	}

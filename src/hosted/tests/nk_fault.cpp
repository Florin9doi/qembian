// nk_fault: the fault paths report instead of recursing.
// Regression for the bug of 2026-11-12: NKFault called NKern::CurrentContext(), which asserts in an
// inconsistent state and faults again: endless recursion, the process died of a stack overflow with
// no report. Here a non-scheduled host thread (an 'interrupt' thread outside StartOfInterrupt, where
// CurrentContext's own assertion fails) calls a nanokernel API that faults; the child must print one
// "NKERN FAULT" line and exit 101. Also: a stack overflow in a host thread is reported (alternate
// signal stack) instead of a silent SIGSEGV.
#include <nk_priv.h>

static NThread Initial;

static TInt Faulter(TAny*)
	{
	FAULT();			// as a nanokernel assertion would
	return 0;
	}

static TInt Deep(TInt n) { volatile TUint8 pad[512]; pad[0] = (TUint8)n; return n ? Deep(n - 1) + pad[0] : 0; }
static TInt Overflow(TAny*) { return Deep(1000000); }

// LxCpuSafeCopy (nkern/linux/<cpu>/lxprobe.cpp): the GL channel's copies of the requester's memory. Bug 2026-12-03
// (N9, "process_vm_readv on ourselves for every GL copy": ~5% of the CPU on a menu scroll): now a copy whose faults the
// signal handler recovers. Copies right at every alignment and length; a bad source or destination, also one that
// turns bad part-way, is KErrBadDescriptor and the process goes on.
extern "C" TInt LxCpuSafeCopy(TAny* aDst, const TAny* aSrc, TUint32 aLen);
extern TUint32 HostedSafeCopyFaults;
static void SafeCopyTest()
	{
	static TUint8 src[300], dst[300];
	TInt bad = 0;
	for (TInt i = 0; i < 300; ++i)
		src[i] = (TUint8)(i * 7 + 1);
	for (TInt so = 0; so < 4; ++so)
		for (TInt d0 = 0; d0 < 4; ++d0)
			for (TInt n = 0; n < 40; ++n)
				{
				memset(dst, 0xee, sizeof(dst));
				TInt r = LxCpuSafeCopy(dst + d0, src + so, n);
				TBool ok = r == KErrNone && !memcmp(dst + d0, src + so, n) && (d0 == 0 || dst[d0 - 1] == 0xee) &&
				           dst[d0 + n] == 0xee;
				bad += !ok;
				}
	HCHECK(!bad, "safe copy: every alignment and length up to 40 bytes copied exactly (%d wrong)", bad);
	TInt r = LxCpuSafeCopy(dst, src, sizeof(src));
	HCHECK(r == KErrNone && !memcmp(dst, src, sizeof(src)), "safe copy: 300 bytes (%d)", r);
	// two pages: readable/writable, then none
	TUint8* m = (TUint8*)hmmap(0, 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	HCHECK(!HMAP_FAILED(m) && hprotect((TUint32)m + 0x1000, 0x1000, PROT_NONE) == 0, "two pages, the second inaccessible");
	TUint32 f0 = HostedSafeCopyFaults;
	TInt r1 = LxCpuSafeCopy(dst, m + 0x1000, 16);			// bad source
	TInt r2 = LxCpuSafeCopy(m + 0x1000, src, 16);			// bad destination
	TInt r3 = LxCpuSafeCopy(dst, m + 0xff8, 64);			// turns bad after 8 bytes
	TInt r4 = LxCpuSafeCopy(m + 0xffd, src + 1, 9);			// unaligned, turns bad after 3 bytes
	TInt r5 = LxCpuSafeCopy(m, src, 16);					// the good page still works
	HCHECK(r1 == KErrBadDescriptor && r2 == KErrBadDescriptor && r3 == KErrBadDescriptor && r4 == KErrBadDescriptor &&
	       r5 == KErrNone && !memcmp(m, src, 16), "safe copy: bad source, destination and part-way faults are "
	       "KErrBadDescriptor (%d %d %d %d), a good copy after them %d", r1, r2, r3, r4, r5);
	HCHECK(HostedSafeCopyFaults - f0 == 4, "safe copy: four faults recovered (%u)", HostedSafeCopyFaults - f0);
	}

static TInt RunChild(TLxThreadFunction aFn)
	{
	TInt pid = hfork();
	if (pid == 0)
		{
		CreateLinuxThread(EThreadEvent, aFn, 0, ETrue);
		for (;;) hsleep_us(100000);
		}
	return hwait(pid);
	}

int main(int, char**)
	{
	SNThreadCreateInfo info;
	memclr(&info, sizeof(info));
	info.iTimeslice = -1;
	NTimerQ::Init1(1000);
	NKern::Init(&Initial, info);
	TInt r = RunChild(&Faulter);
	HCHECK(r == 101, "a fault in a host thread exits 101 after one report (got %d)", r);
	r = RunChild(&Overflow);
	HCHECK(r == 128 + SIGSEGV, "a stack overflow is caught on the alternate stack and reported (exit %d)", r);
	SafeCopyTest();
	return htest_done();
	}

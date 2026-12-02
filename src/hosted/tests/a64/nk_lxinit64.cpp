// nk_lxinit64 (arm64 ILP32; the a64 twin of tests/nk_lxinit.cpp, hosted-arm64 P1): the host thread record at process
// start. On arm64 the record is in TPIDR_EL0 (nkern/linux/a64/lxcpu.h). As on ARM (bug 2026-11-12): whatever the
// register holds before LxInit, LxSelf() is NULL until LxInit and the main thread's record after it; threads get their
// own records; pinning (HPIN) works with the 8-byte affinity mask a 64-bit Linux requires (the ARM build passed 4 bytes:
// EINVAL from a 64-bit kernel, p0-facts.md P0.3).
#include <nk_priv.h>

static volatile TInt Ok;
static SLxThread* Seen;
static TInt Thread(TAny*)
	{
	Seen = LxSelf();
	Ok = 1;
	return 0;
	}

static volatile TInt Release;
static TInt Waiting(TAny*)
	{
	Ok = 1;
	while (!Release) hsys(SYS_sched_yield);
	return 0;
	}

int main(int, char**)
	{
	htest_note("TPIDR_EL0 at process start: %08x", LxCpuGetTls());
	LxCpuSetTls((TAny*)0x1e3a2740);			// a stale value
	HCHECK(LxSelf() == NULL, "LxSelf() is NULL before LxInit, whatever TPIDR_EL0 holds");
	LxInit();
	SLxThread* me = LxSelf();
	HCHECK(me && (TUint32)me != 0x1e3a2740 && me->iTid == hgettid(), "LxInit set up the main record over a stale TPIDR_EL0 (%p)", me);
	LxInit();
	HCHECK(LxSelf() == me, "a second LxInit keeps it");
	SLxThread* t = LxCreateThread(&Thread, 0, ETrue, 0);
	while (!Ok) hsys(SYS_sched_yield);
	HCHECK(Seen == t && Seen != me, "a new thread sees its own record");
	extern TBool LxPinTo(TUint32 aCpu);
	uint32_t all = 0;
	HCHECK(hrt_getaffinity(0, &all) == 0 && all, "the CPU set, read with a 64-bit mask (%08x)", all);
	if (all & (all - 1))
		{
		TUint32 cpu = __builtin_ctz(all);
		HCHECK(LxPinTo(cpu), "pinning to CPU %u of %08x", cpu, all);
		static TUint32 fake[64];
		Ok = 0;
		SLxThread* n = LxCreateThread(&Waiting, 0, ETrue, (NThread*)fake);
		while (!Ok) hsys(SYS_sched_yield);
		uint32_t m = 0;
		hrt_getaffinity(n->iTid, &m);
		Release = 1;
		HCHECK(m == (1u << cpu), "a nanothread runs on CPU %u only (%08x)", cpu, m);
		}
	else
		htest_note("one CPU: pinning not tested");
	return htest_done();
	}

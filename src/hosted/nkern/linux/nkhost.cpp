// Hosted EKA2 nanokernel: what the nanokernel needs from the layers above it when it runs alone
// (no EKERN, no variant): debug output (KPrintf / Kern::Printf style, %T %M %C), the crash handler,
// a heap for operator new, and the 'system timer' interrupt thread (1 ms tick into NTimerQ).
// Original work for qembian.

#include "nk_priv.h"

// ---- debug output: the Symbian kernel printf conventions ----
// %d %i %u %x %X %c %s %p with flags 0/-/width; 'l' or 'll' = 64-bit; %T a nanothread (its name from
// iSpare8 when set), %M a fast mutex, %C %G other kernel objects (printed as addresses)
static void Emit(const char* aFmt, va_list aList)
	{
	char buf[512];
	TInt n = 0;
	const TInt max = sizeof(buf) - 2;
	for (const char* p = aFmt; *p && n < max; ++p)
		{
		if (*p != '%') { buf[n++] = *p; continue; }
		++p;
		TBool zero = EFalse, left = EFalse;
		TInt width = 0, lng = 0;
		for (;; ++p)
			{
			if (*p == '0') zero = ETrue;
			else if (*p == '-') left = ETrue;
			else break;
			}
		while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0');
		while (*p == 'l' || *p == 'h') { if (*p == 'l') ++lng; ++p; }
		char tmp[48]; TInt t = 0;
		switch (*p)
			{
		case 0: --p; continue;
		case '%': tmp[t++] = '%'; break;
		case 'c': tmp[t++] = (char)va_arg(aList, TInt); break;
		case 's': { const char* s = va_arg(aList, const char*); if (!s) s = "(null)";
			TInt l = strlen(s); while (!left && width-- > l && n < max) buf[n++] = ' ';
			while (*s && n < max) buf[n++] = *s++; while (left && width-- > l && n < max) buf[n++] = ' '; continue; }
		case 'T': { NThread* th = va_arg(aList, NThread*);
			const char* nm = th ? (const char*)th->iSpare8 : 0;
			t = nm ? hsnprintf(tmp, sizeof(tmp), "%s", nm) : hsnprintf(tmp, sizeof(tmp), "T%p", th); break; }
		case 'M': case 'C': case 'G': case 'O': case 'p':
			t = hsnprintf(tmp, sizeof(tmp), "%08x", (TUint32)va_arg(aList, TAny*)); break;
		case 'd': case 'i':
			t = lng ? hsnprintf(tmp, sizeof(tmp), "%lld", va_arg(aList, TInt64))
			        : hsnprintf(tmp, sizeof(tmp), "%d", va_arg(aList, TInt)); break;
		case 'u':
			t = lng ? hsnprintf(tmp, sizeof(tmp), "%llu", va_arg(aList, TUint64))
			        : hsnprintf(tmp, sizeof(tmp), "%u", va_arg(aList, TUint)); break;
		case 'x': case 'X':
			t = lng ? hsnprintf(tmp, sizeof(tmp), "%llx", va_arg(aList, TUint64))
			        : hsnprintf(tmp, sizeof(tmp), "%x", va_arg(aList, TUint)); break;
		default: tmp[t++] = '?'; break;
			}
		if (t > (TInt)sizeof(tmp) - 1) t = sizeof(tmp) - 1;
		while (!left && width-- > t && n < max) buf[n++] = zero ? '0' : ' ';
		for (TInt i = 0; i < t && n < max; ++i) buf[n++] = tmp[i];
		while (left && width-- > t && n < max) buf[n++] = ' ';
		}
	buf[n++] = '\n';
	hwrite(1, buf, n);
	}

__attribute__((weak)) void KPrintf(const char* aFmt, ...)
	{
	va_list l; va_start(l, aFmt);
	Emit(aFmt, l);
	va_end(l);
	}

// ---- crash ----
__attribute__((weak)) void NKCrashHandler(TInt aPhase, const TAny* a0, TInt a1)
	{
	if (aPhase == 0)
		return;
	const char* cat = (const char*)a0;
	hprintf("NKERN FAULT: %s %d (0x%x) thread %p\n", cat ? cat : "?", a1, a1, TheScheduler.iCurrentThread);
	}

// ---- heap (weak: the kernel layer has its own, on the kernel heap: common/gcchelp.cpp): one region, first-fit free list (enough for tests; the hosted kernel gets a real one) ----
struct SHdr { TUint32 iSize; SHdr* iNext; };
static SHdr* FreeList;
static TUint8* HeapTop;
static TUint8* HeapEnd;
static volatile TInt HeapLock;

static void Lock() { while (__atomic_exchange_n(&HeapLock, 1, __ATOMIC_ACQUIRE)) hsys(SYS_sched_yield); }
static void Unlock() { __atomic_store_n(&HeapLock, 0, __ATOMIC_RELEASE); }

extern "C" TAny* malloc(TUint aSize)
	{
	TUint need = (aSize + sizeof(SHdr) + 15) & ~15u;
	Lock();
	if (!HeapTop)
		{
		HeapTop = (TUint8*)hmmap(0, 0x4000000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		HeapEnd = HeapTop + 0x4000000;
		}
	SHdr** pp = &FreeList;
	for (SHdr* h = FreeList; h; pp = &h->iNext, h = h->iNext)
		if (h->iSize >= need)
			{
			*pp = h->iNext;
			Unlock();
			return h + 1;
			}
	TAny* r = 0;
	if (HeapTop + need <= HeapEnd)
		{
		SHdr* h = (SHdr*)HeapTop;
		h->iSize = need;
		HeapTop += need;
		r = h + 1;
		}
	Unlock();
	if (r)
		memclr(r, need - sizeof(SHdr));
	return r;
	}

extern "C" void free(TAny* aPtr)
	{
	if (!aPtr)
		return;
	SHdr* h = (SHdr*)aPtr - 1;
	Lock();
	h->iNext = FreeList;
	FreeList = h;
	Unlock();
	}

__attribute__((weak)) TAny* operator new(TUint aSize) __NO_THROW { TAny* p = malloc(aSize); if (p) memclr(p, aSize); return p; }
__attribute__((weak)) TAny* operator new[](TUint aSize) __NO_THROW { TAny* p = malloc(aSize); if (p) memclr(p, aSize); return p; }
__attribute__((weak)) void operator delete(TAny* aPtr) __NO_THROW { free(aPtr); }
__attribute__((weak)) void operator delete[](TAny* aPtr) __NO_THROW { free(aPtr); }
__attribute__((weak)) void operator delete(TAny* aPtr, TUint) __NO_THROW { free(aPtr); }
__attribute__((weak)) void operator delete[](TAny* aPtr, TUint) __NO_THROW { free(aPtr); }

// C++ runtime bits the compiler may reference
extern "C" void __cxa_pure_virtual() { FAULT(); }
extern "C" int __aeabi_atexit(void*, void (*)(void*), void*) { return 0; }
extern "C" void* __dso_handle = 0;

extern NTimerQ TheTimerQ;

// user data's protection (kernel/linux/memmodel.h KUserDataProt; read here by the fault handler's execute grant)
#ifdef HOSTED_DATA_NOEXEC
TInt HostedUserDataProt = PROT_READ | PROT_WRITE;				// execute granted per page
#else
TInt HostedUserDataProt = PROT_READ | PROT_WRITE | PROT_EXEC;
#endif

// ---- the system timer: an 'interrupt' thread running NTimerQ's ticks: a dynamic tick ----
// The tick count NTimerQ should be at is the clock's: HwTick(now) = ticks of aPeriodUs since the timer started. The
// h-tick thread sleeps until the next tick that has work (NTimerQ::IdleTime: a final queue's expiry, a holding-queue
// sort, an ordered-queue transfer) or the running thread's timeslice end, and is woken early when a timer is added
// for an earlier tick (HostedTimerAdded). Ticks with no work are not run, only counted (NTimerQ::Advance, as a port's
// idle tick suppression), and that happens wherever the count is read: a timer started (NTimer::OneShot/Again) or the
// tick count read (NKern::TickCount, the kernel's TTickQ) first brings the count up to the clock (HostedTimerSync;
// htest.py SOURCE_FIXES puts the calls into the EPL sources). So a timer never starts from a stale count (the bug a
// plain long sleep has: an OneShot(n) issued k ticks into a sleep fired k ticks early).
// Before (2026-11, "tick suppression"): the thread woke every 1 ms and skipped empty ticks under the interrupt lock,
// with a real tick at least every 8. Nokia N9 2026-12-02 (one Cortex-A8): 1031 wakes a second, each a nanosleep, a
// reprogram of the 32 kHz clockevent and two Linux switches (~15 us each): h-tick took 8-10% of the CPU while the
// menu scrolled, 12% on an idle phone. HostedTickSkip=0 (htest --env TICK_SKIP=0): a real tick every period.
static TInt TimerPeriodUs;
static TUint64 TimerPeriodNs, TickBaseNs;	// the clock at tick count TickBase
static TUint32 TickBase;
static volatile TInt TimerStop;
volatile TUint32 HostedTicks;			// ticks elapsed (suppressed ones included)
volatile TUint32 HostedTicksSkipped;	// of them counted without running (Advance)
volatile TUint32 HostedTickWakes;		// the h-tick thread's wake-ups (tests: an idle phone's wakes)
volatile TUint32 HostedTickWoken, HostedTickShortPlans;	// of them: woken by a new earlier timer; plans <= 2 ticks
TInt HostedTickSkip = 1;
static TBool Dynamic;					// the dynamic tick is running
static volatile TInt TickWake;			// futex: bumped to wake the h-tick thread before its plan
static TUint32 TickPlan;				// the clock tick (HwTick) the h-tick thread sleeps until (interrupts off)
static TUint32 SliceSkipped;			// ticks counted since the last real tick (owed to TimesliceTick) ...
static NThreadBase* SliceThread;		// ... of this thread (the one running when they were counted)
static const TInt KMaxSleepTicks = 1000;	// a wake at least each second (a clock jump is caught up then)
static const TInt KBusySleepTicks = 16;	// while a timesliced thread runs alone at its priority: a peer made ready
										// later gets its turn within this many ticks (no hook in Ready)
static TBool InTick;					// NTimerQ::Tick runs (its expiry handlers): the queue is mid-tick, no sync

static inline TUint32 HwTick(TUint64 aNow)
	{
	return TickBase + (TUint32)((aNow - TickBaseNs) / TimerPeriodNs);
	}

// bring NTimerQ's count towards aHw over ticks with no work (interrupts off); the ticks with work are left to the
// h-tick thread's real tick. Returns the ticks still owed (> 0: a tick with work is due)
static TInt SyncTo(TUint32 aHw)
	{
	NTimerQ& q = TheTimerQ;
	TInt behind = (TInt)(aHw - q.iMsCount);
	if (behind <= 0)
		return 0;
	TInt free = q.IdleTime();			// the next `free` ticks have no work
	TInt k = free < behind ? free : behind;
	if (k > 0)
		{
		q.Advance(k);
		HostedTicks += k;
		HostedTicksSkipped += k;
		NThreadBase* cur = TheScheduler.iCurrentThread;
		if (cur != SliceThread)
			{
			SliceThread = cur;		// a thread's slice is charged with the ticks counted while it ran, not before
			SliceSkipped = 0;
			}
		SliceSkipped += k;
		}
	return behind - k;
	}

/** NTimerQ's count up to the clock before it is read: called with interrupts disabled by NTimer::OneShot/Again and
	the tick-count readers (htest.py SOURCE_FIXES). No-op before the timer runs or with the periodic tick. */
void HostedTimerSync()
	{
	if (Dynamic && !InTick)
		SyncTo(HwTick(hnow_ns()));
	}

/** NKern::TickCount and the kernel's NTickCount() readers (kernel/stimer.cpp): the count brought up to the clock. */
TUint32 HostedTickCount()
	{
	TInt irq = NKern::DisableAllInterrupts();
	HostedTimerSync();
	TUint32 c = TheTimerQ.iMsCount;
	NKern::RestoreInterrupts(irq);
	return c;
	}

/** A timer was just queued (interrupts disabled; NTimer::OneShot/Again): wake the h-tick thread if the queue now has
	work before the tick it sleeps until. */
void HostedTimerAdded()
	{
	if (!Dynamic)
		return;
	TUint32 due = TheTimerQ.iMsCount + (TUint32)TheTimerQ.IdleTime() + 1;	// the clock tick that runs it
	if ((TInt)(due - TickPlan) < 0)
		{
		TickPlan = due;
		__atomic_add_fetch(&TickWake, 1, __ATOMIC_SEQ_CST);
		++HostedTickWoken;
		hpfutex_wake(&TickWake, 1);
		}
	}

/** A thread is switched in (kernel locked): if it is timesliced with a peer of its priority ready, the tick thread
	must wake when its slice ends; wake it now to plan for that when its plan is later. The count may lag the clock
	(then the estimate is early: the tick thread only plans again). */
void HostedTickOnSwitch(NThreadBase* aNext)
	{
	if (!Dynamic || aNext->iTimeslice <= 0 || aNext->iTime <= 0 || aNext->iNext == aNext)
		return;
	TUint32 end = TheTimerQ.iMsCount + (TUint32)aNext->iTime;
	if ((TInt)(end - __atomic_load_n(&TickPlan, __ATOMIC_RELAXED)) < 0)
		{
		__atomic_add_fetch(&TickWake, 1, __ATOMIC_SEQ_CST);
		++HostedTickWoken;
		hpfutex_wake(&TickWake, 1);
		}
	}

static TInt TimerThread(TAny*)
	{
	hsys(SYS_prctl, 15 /* PR_SET_NAME */, "h-tick");	// its name in the Linux view (lxtop)
	if (!HostedTickSkip)
		{
		TUint64 next = hnow_ns();
		while (!TimerStop)
			{
			next += TimerPeriodNs;
			TUint64 now = hnow_ns();
			if (next > now)
				hsleep_us((TUint32)((next - now) / 1000));
			else if (now - next > 100000000ull)
				next = now;		// more than 100 ms behind (a stopped VM): do not replay every tick
			++HostedTickWakes;
			StartOfInterrupt();
			++HostedTicks;
			TheTimerQ.Tick();
			TheScheduler.TimesliceTick();
			EndOfInterrupt();
			}
		return 0;
		}
	while (!TimerStop)
		{
		++HostedTickWakes;
		TInt irq = NKern::DisableAllInterrupts();
		TUint32 hw = HwTick(hnow_ns());
		TBool due = SyncTo(hw) > 0;
		// the running thread's timeslice: exact when a peer of its priority is ready (round robin), else a bound
		NThreadBase* cur = TheScheduler.iCurrentThread;
		TInt slice = KMaxTInt;
		if (cur && cur->iTimeslice > 0 && cur->iTime > 0)
			{
			slice = cur->iTime - (cur == SliceThread ? (TInt)SliceSkipped : 0);
			if (slice <= 0)
				due = ETrue;
			else if (cur->iNext == cur && slice > KBusySleepTicks)
				slice = KBusySleepTicks;
			}
		if (!due)
			{
			// tick iMsCount + r has work: it runs at clock tick iMsCount + r + 1. r < 0: an ordered-queue transfer is
			// waiting for the timer DFC (NTimerQ::Dfc; its AddFinal wakes this thread): look again next tick
			TInt r = TheTimerQ.IdleTime();
			TInt ahead = r < 0 ? 1 : r < KMaxSleepTicks ? r + 1 : KMaxSleepTicks;
			if (slice < ahead)
				ahead = slice;
			TickPlan = TheTimerQ.iMsCount + (TUint32)ahead;
			if (ahead <= 2)
				++HostedTickShortPlans;
			TInt w = __atomic_load_n(&TickWake, __ATOMIC_SEQ_CST);
			TUint64 at = TickBaseNs + (TUint64)(TUint32)(TickPlan - TickBase) * TimerPeriodNs;
			NKern::RestoreInterrupts(irq);
			TUint64 now = hnow_ns();
			if (at > now)		// +100 us: a wake just before the tick would only go round again
				hpfutex_wait_us(&TickWake, w, (TUint32)((at - now) / 1000) + 100);
			continue;
			}
		NKern::RestoreInterrupts(irq);
		// a real tick: the interrupt, the owed timeslice ticks, then the due ticks (each one with work, the free ones
		// between them counted)
		StartOfInterrupt();
		if (SliceThread == TheScheduler.iCurrentThread)
			for (; SliceSkipped > 0; --SliceSkipped)
				TheScheduler.TimesliceTick();
		SliceSkipped = 0;
		for (TInt n = 0; n < 64; ++n)
			{
			if (SyncTo(hw) <= 0)
				break;
			++HostedTicks;
			InTick = ETrue;
			TheTimerQ.Tick();			// its TimesliceTick included
			InTick = EFalse;
			}
		EndOfInterrupt();
		}
	return 0;
	}

void HostedStartSystemTimer(TInt aPeriodUs)
	{
	TimerPeriodUs = aPeriodUs;
	TimerPeriodNs = (TUint64)aPeriodUs * 1000;
	TickBase = TheTimerQ.iMsCount;
	TickBaseNs = hnow_ns();
	TickPlan = TickBase;
	Dynamic = HostedTickSkip != 0;
	CreateLinuxThread(EThreadEvent, &TimerThread, 0, ETrue);
	}

void HostedStopSystemTimer()
	{
	TimerStop = 1;
	}

// ---- the hooks the nanokernel calls into EKERN / the variant for (weak: a test suite may bring its own) ----
TInt HostedDebugMask = 0;			// __KTRACE_OPT bits (nk_trace.h KSCHED etc.)

__attribute__((weak)) EXPORT_C TInt KDebugMask()
	{
	return HostedDebugMask;
	}

__attribute__((weak)) EXPORT_C TBool KDebugNum(TInt aBitNum)
	{
	return aBitNum >= 0 && aBitNum < 32 && (HostedDebugMask & (1 << aBitNum));
	}

__attribute__((weak)) TInt KCrazySchedulerEnabled()
	{
	return 0;
	}

extern "C" {
// the call chain from the frame pointers (everything is built with -fno-omit-frame-pointer; the frame record's
// layout is the CPU's: LxCpuFrameNext); symbolise with llvm-addr2line
void HostedBacktrace()
	{
	TLinAddr fp = (TLinAddr)__builtin_frame_address(0);
	hprintf("  backtrace:");
	for (TInt i = 0; i < 24 && fp && (fp & 3) == 0; ++i)
		{
		TLinAddr ret, prev = fp;
		TBool more = LxCpuFrameNext(fp, ret);
		hprintf(" %08x", ret);
		if (!more || fp - prev > 0x100000)
			break;
		}
	hprintf("\n");
	}

// Bug 2026-11-12: NKFault printed NKern::CurrentContext(), which asserts (-> NKFault) when the faulting
// state is inconsistent: endless recursion, a stack overflow instead of the first fault's report.
// Now it prints only raw state, and a nested fault just exits. Regression: nk_fault.
static volatile TInt InFault;
__attribute__((weak)) EXPORT_C void NKFault(const char* aFile, TInt aLine)
	{
	if (__atomic_exchange_n(&InFault, 1, __ATOMIC_SEQ_CST))
		{
		hprintf("NKERN FAULT (nested) %s:%d\n", aFile ? aFile : "?", aLine);
		hexit(101);
		}
	SLxThread* me = LxSelf();
	hprintf("NKERN FAULT %s:%d current %p host tid %d nthread %p kernlock %d\n", aFile ? aFile : "?", aLine,
	        TheScheduler.iCurrentThread, me ? me->iTid : -1, me ? me->iNThread : 0, TheScheduler.iKernCSLocked);
	HostedBacktrace();
	hexit(101);
	}

__attribute__((weak)) void NKIdle(TUint32)
	{
	}

__attribute__((weak)) void ExcFault(TAny* aContext)
	{
	hprintf("NKERN exception fault, context %p\n", aContext);
	hexit(102);
	}
}

__attribute__((weak)) TBool BTrace::IsSupported(TUint aCategory)
	{
	return aCategory <= 255;
	}

__attribute__((weak)) TBool SBTraceData::CheckFilter2(TUint32)
	{
	return EFalse;
	}

// ---- watchdog: if the process makes no progress mark for aSeconds, dump every thread and exit ----
extern void LxDumpAllThreads();
volatile TUint32 HostedProgress;
static TInt WatchdogSeconds;

static TInt Watchdog(TAny*)
	{
	TUint32 last = HostedProgress - 1;
	TInt still = 0;
	for (;;)
		{
		hsleep_us(1000000);
		TUint32 p = HostedProgress;
		still = (p == last) ? still + 1 : 0;
		last = p;
		if (still >= WatchdogSeconds)
			{
			hprintf("HOSTED WATCHDOG: no progress for %d s (mark %u, ticks %u)\n", still, p, HostedTicks);
			LxDumpAllThreads();
			hexit(124);
			}
		}
	}

void HostedStartWatchdog(TInt aSeconds)
	{
	WatchdogSeconds = aSeconds;
	CreateLinuxThread(EThreadEvent, &Watchdog, 0, ETrue);
	}

// Static objects with destructors in kernel code (the EPL surface manager driver) register them with
// __cxa_atexit. Kernel modules are never unloaded and the hosted kernel never exits normally: the
// registration is accepted and nothing is ever run (docs/hacks.md, built-in modules: no static destructors).
extern "C" int __cxa_atexit(void (*)(void*), void*, void*) { return 0; }
// (__dso_handle: defined above)

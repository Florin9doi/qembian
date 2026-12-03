// nk_ticktimer: the dynamic tick (src/hosted/nkern/linux/nkhost.cpp). The h-tick thread sleeps until the next tick
// with work instead of waking every millisecond; NTimerQ's count is brought up to the clock before a timer starts
// from it or anything reads it. Nokia N9 2026-12-02: the old 1 ms wake-ups (1031 a second, each a nanosleep and two
// Linux switches) took 8-10% of the one CPU while the 808 scrolled, 12% at idle.
// Checks:
//  - an idle system (one thread asleep for 300 ticks) wakes the tick thread a few times, not 300;
//  - NKern::Sleep(n) started at any point of a long tick sleep (the h-tick asleep, the count stale until synced)
//    lasts at least n ticks of real time and at most n + 1 plus scheduling slack: never early (the bug a plain long
//    sleep has), with a 1000-tick timer queued meanwhile (the tick thread planned far ahead must be woken early);
//  - NKern::TickCount follows the clock with no tick run in between;
//  - two busy threads of one priority with a 4-tick timeslice still take turns (round robin needs the timeslice
//    expiry to wake the tick thread);
//  - the counters: ticks counted without being run, few real ticks.
#include <nk_priv.h>

extern void HostedStartSystemTimer(TInt aPeriodUs);
extern volatile TUint32 HostedTicks, HostedTicksSkipped, HostedTickWakes, HostedTickWoken, HostedTickShortPlans;

extern TInt HostedTickSkip;
static TBool Dynamic() { return HostedTickSkip != 0; }	// htest --env TICK_SKIP=0: the periodic tick (the reference)
static NThread Initial;
static NFastSemaphore Done;

static NThread* NewThread(NThreadFunction aFunc, TInt aPri, TAny* aArg, TInt aTimeslice = -1)
	{
	NThread* t = new NThread;
	SNThreadCreateInfo info;
	memclr(&info, sizeof(info));
	info.iFunction = aFunc;
	info.iPriority = aPri;
	info.iTimeslice = aTimeslice;
	info.iParameterBlock = (const TUint32*)aArg;
	HCHECK(NKern::ThreadCreate(t, info) == KErrNone, "thread created");
	NKern::ThreadResume(t);
	return t;
	}

static void Spin(TUint32 aUs)		// busy without any nanokernel timer (the tick thread stays asleep)
	{
	TUint64 end = hnow_ns() + (TUint64)aUs * 1000;
	while (hnow_ns() < end)
		;
	}

static void LongSleeper(TAny*)
	{
	NKern::Sleep(1000);
	NKern::FSSignal(&Done);
	}

static volatile TUint32 Turns[2], Alternations;
static volatile TInt Last = -1, StopBusy;
static void Busy(TAny* a)
	{
	TInt me = (TInt)a;
	while (!StopBusy)
		{
		if (Last != me)
			{
			Last = me;
			++Alternations;
			}
		++Turns[me];
		}
	NKern::FSSignal(&Done);
	}

static void MainFn(TAny*)
	{
	Done.iOwningThread = NKern::CurrentThread();
	// 1. idle: the only thread asleep for 300 ticks
	TUint32 w0 = HostedTickWakes, t0 = HostedTicks, s0 = HostedTicksSkipped, k0 = HostedTickWoken, p0 = HostedTickShortPlans;
	NKern::Sleep(300);
	TUint32 idleWakes = HostedTickWakes - w0;
	htest_note("idle: %u wakes (%u by a new timer, %u short plans), %u ticks, %u of them counted only", idleWakes,
	           HostedTickWoken - k0, HostedTickShortPlans - p0, HostedTicks - t0, HostedTicksSkipped - s0);
	HCHECK(idleWakes < 20 || !Dynamic(), "idle for 300 ticks: %u tick-thread wake-ups (was 300)", idleWakes);

	// 2. sleeps started anywhere in a long tick sleep, with a far timer queued
	NewThread(&LongSleeper, 20, 0);
	TInt early = 0, late = 0, n = 0;
	TUint32 worstLow = 0xffffffffu, worstHigh = 0;
	static const TInt KTicks[] = { 1, 2, 3, 5, 9, 17, 33 };
	for (TInt round = 0; round < 3; ++round)
		for (TUint i = 0; i < sizeof KTicks / sizeof KTicks[0]; ++i)
			{
			Spin(1000 + 3700 * i + 1300 * round);	// 1-28 ms with no tick: the count is stale until synced
			TUint64 t0 = hnow_ns();
			NKern::Sleep(KTicks[i]);
			TUint32 us = (TUint32)((hnow_ns() - t0) / 1000);
			// EKA2: at least n - 1 periods (the call may come just before a tick), at most n + 1 (+ slack)
			TUint32 lo = (KTicks[i] - 1) * 1000, hi = (KTicks[i] + 1) * 1000 + 4000;
			if (us + 150 < lo)		// 150 us: the clock's granularity (a 32 kHz counter on the N9)
				{
				++early;
				htest_note("Sleep(%d) after a %u us spin took %u us (early)", KTicks[i], 1000 + 3700 * i + 1300 * round, us);
				}
			if (us > hi)
				++late;
			if (us * 1000 / (KTicks[i] * 1000) < worstLow) worstLow = us * 1000 / (KTicks[i] * 1000);
			if (us > (TUint32)KTicks[i] * 1000 && us - KTicks[i] * 1000 > worstHigh) worstHigh = us - KTicks[i] * 1000;
			++n;
			}
	HCHECK(early == 0, "%d sleeps started mid-way through tick sleeps: none early (%d; shortest %u.%u of its ticks)", n,
	       early, worstLow / 1000, worstLow % 1000);
	HCHECK(late == 0, "and none late beyond one tick + 4 ms (%d; at most %u us over)", late, worstHigh);
	NKern::FSWait(&Done);		// the 1000-tick sleeper

	// 3. the tick count follows the clock with no tick run
	TUint32 c0 = NKern::TickCount();
	Spin(50000);
	TUint32 c1 = NKern::TickCount();
	HCHECK(c1 - c0 >= 49 && c1 - c0 <= 51, "NKern::TickCount over a 50 ms spin with no timer: +%u", c1 - c0);

	// 4. round robin between two busy threads of one priority, 4-tick timeslices, while this thread sleeps above them
	NewThread(&Busy, 20, (TAny*)0, 4);
	NewThread(&Busy, 20, (TAny*)1, 4);
	NKern::Sleep(100);
	StopBusy = 1;
	TUint32 alt = Alternations;
	NKern::FSWait(&Done);
	NKern::FSWait(&Done);
	HCHECK(Turns[0] > 0 && Turns[1] > 0 && alt >= 10,
	       "two busy threads, one priority, 4-tick slices, 100 ms: both ran (%u, %u), %u turns (>= 10)", Turns[0], Turns[1], alt);

	// 5. counters
	HCHECK(HostedTicksSkipped > HostedTicks / 2 || !Dynamic(), "most ticks were counted without running (%u of %u)", HostedTicksSkipped,
	       HostedTicks);
	hexit(htest_done());
	}

int main(int, char**)
	{
	LxInit();
	SNThreadCreateInfo info;
	memclr(&info, sizeof(info));
	info.iTimeslice = -1;
	NTimerQ::Init1(1000);
	NKern::Init(&Initial, info);
	TDfcQue* q = new TDfcQue;
	NThread* qt = new NThread;
	SNThreadCreateInfo qi;
	memclr(&qi, sizeof(qi));
	qi.iFunction = &TDfcQue::ThreadFunction;
	qi.iPriority = 48;
	qi.iTimeslice = -1;
	qi.iParameterBlock = (const TUint32*)q;
	NKern::ThreadCreate(qt, qi);
	q->iThread = qt;
	NKern::ThreadResume(qt);
	NTimerQ::Init3(q);
	HostedTickSkip = hgetenv_hex("TICK_SKIP", 1);
	HostedStartSystemTimer(1000);
	NewThread(&MainFn, 30, 0);
	for (;;)
		NKern::Idle();
	}

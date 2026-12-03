// The translator as the user-mode engine of the arm64 kernel (hosted-arm64 P3a step 4; plan 3.3, 5.5). The kernel's side
// of it: the translator itself is LP64 code in the nucleus (src/hosted/xlat/rt), reached through the nucleus's host
// calls (nucleus/nu.h xlat_*). This file only forwards: thread entry runs the translator's dispatcher in a loop on the
// thread's own host stack and hands what it cannot do (guest exceptions) to the kernel. Exec calls never come here:
// translated code calls xg_k_exec directly (xb_a64_call). Original work for qembian.
#include "memmodel.h"
#include "../guest.h"
#include "../../nucleus/nu.h"

extern "C" const struct nu_table* hrt_nucleus;		// rt/a64

static TInt XlatReady;								// xlat_init done (0 no, 1 yes, < 0 its error)
TUint32 HostedXlatThreads, HostedXlatStops, HostedXlatFaults;	// tests

static TInt64 Call(TUint64 aFn, TUint64 a = 0, TUint64 b = 0, TUint64 c = 0, TUint64 d = 0)
	{
	return nu_call7(aFn, hrt_nucleus->ctx, a, b, c, d, 0, 0);
	}

// once, before the first user thread: tell the translator how to call the kernel (64-bit addresses of ILP32 code)
TBool HostedXlatSignal(TInt aSig, TUint32 aAddr, TAny* aUc);
extern TBool (*HostedSignalHook)(TInt aSig, TUint32 aAddr, TAny* aUc);	// nkern/linux/a64/lxprobe.cpp

// The translator's lock (nucleus/nu_xlat.c h_lock): the kernel's lock count. While it is held the scheduler neither
// preempts nor diverts this thread (ncsched.cpp LinuxInterrupt::End tests iKernCSLocked) and only one nanothread runs
// at a time, so it also serialises the translator. Taken in thread context (the dispatcher, kernel calls) or inside the
// fault signal handler (a fault in translated code, a kernel write to a protected page): there, unlocking must not
// reschedule (a thread switched out inside a signal handler cannot take the suspend signal: LxSuspend would wait for
// ever), so a reschedule that became due meanwhile waits for the next interrupt [inferred: at most one timer tick].
static TInt XlatNoResched;		// > 0: inside HostedXlatSignal or an invalidation (the memory model's spin locks may be held)
// The lock is the count alone: no EnterKernel/LeaveKernel (their user-mode-callback check masks and restores the hosted
// interrupts: ~30% of the Pixel's run time when every dispatcher pass took this lock, perf 2026-12-01). Callbacks run at
// the thread's next kernel exit (an exec call), as for any thread that was not in the kernel.
extern "C" void xg_k_rt_lock()
	{
	++TheScheduler.iKernCSLocked;
	}
extern "C" void xg_k_rt_unlock()
	{
	if (TheScheduler.iKernCSLocked > 1 || XlatNoResched)
		{
		--TheScheduler.iKernCSLocked;
		return;
		}
	if (!TheScheduler.iRescheduleNeededFlag && !TheScheduler.iDfcPendingFlag)
		{
		TheScheduler.iKernCSLocked = 0;
		return;
		}
	NKern::Unlock();		// count 1 -> 0 with a reschedule or DFCs due: the normal path
	}

static void XlatInit()
	{
	if (XlatReady)
		return;
	HostedSignalHook = HostedXlatSignal;
	static TUint32 KFuncs[5];
	KFuncs[0] = (TUint32)&xg_k_exec;
	KFuncs[1] = (TUint32)&xg_k_query_page;
	KFuncs[2] = (TUint32)&xg_k_rt_lock;
	KFuncs[3] = (TUint32)&xg_k_rt_unlock;
	KFuncs[4] = (TUint32)&xg_k_code_identity;		// P4: persistence when the nucleus has a store (XLAT_STORE)
	// the code cache size: XLAT_CACHE_MB in the environment, decimal megabytes (XLAT_CACHE_MB=128), default 64
	TUint32 cacheMb = 0;
	if (const char* v = hgetenv("XLAT_CACHE_MB"))
		for (; *v >= '0' && *v <= '9' && cacheMb < 0x10000; ++v)
			cacheMb = cacheMb * 10 + (*v - '0');
	cacheMb &= 0xffff;
	if (hgetenv("XLAT_PLAIN") && hgetenv("XLAT_PLAIN")[0] == '1')
		cacheMb |= NU_XLAT_F_PLAIN;		// the plain configuration (P3a), a diagnostic mode
	if (hgetenv("XLAT_PERFMAP") && hgetenv("XLAT_PERFMAP")[0] == '1')
		cacheMb |= NU_XLAT_F_PERFMAP;		// /tmp/perf-PID.map: perf names translated code by guest pc
	// XLAT_OPTS=<hex>: the translator's switches (rt/xr.h XR_OPT_*) instead of the default set, to bisect a bug
	TUint64 flags = cacheMb;
	if (hgetenv("XLAT_OPTS"))
		flags |= NU_XLAT_F_OPTS | ((TUint64)hgetenv_hex("XLAT_OPTS", 0) << 32);
	TInt64 r = Call(hrt_nucleus->xlat_init, (TUint32)KFuncs, 5, flags);
	XlatReady = r == 0 ? 1 : (TInt)r;
	if (r)
		Kern::Fault("XlatInit", (TInt)r);
	}

static void XlatEnter(xg_context* aCtx)
	{
	XlatInit();
	NThread* me = static_cast<NThread*>(TheScheduler.iCurrentThread);
	__NK_ASSERT_ALWAYS(aCtx == &me->iGuest);
	TInt64 h = Call(hrt_nucleus->xlat_thread, (TUint32)aCtx);
	if (h <= 0)
		Kern::Fault("XlatThread", (TInt)h);
	me->iEngine = (TUint64)h;
	++HostedXlatThreads;
	for (;;)
		{
		TInt64 r = Call(hrt_nucleus->xlat_run, me->iEngine);
		switch ((TInt)(r & 0xff))
			{
		case NU_XLAT_STOP:
			// a stop request (a context read of a running thread): the state is exact in iGuest; go on
			++HostedXlatStops;
			continue;
		case NU_XLAT_FAULT:
			++HostedXlatFaults;
			xg_k_exception(aCtx, (TUint32)(r >> 8) & 0xff, (TUint32)((TUint64)r >> 32));
			continue;
		default:
			Kern::Printf("HOSTED: translator stopped: %d at %08x (%s state)", (TInt)r, aCtx->r[15],
			             (aCtx->cpsr & XG_CPSR_T) ? "Thumb" : "ARM");
			Kern::Fault("XlatRun", (TInt)r);
			}
		}
	}

static int32_t XlatGetContext(void* aNThread, xg_context* aOut)
	{
	// [doubt] P3a: a thread blocked in an exec call has its whole state in iGuest (the call stub spilled it); one parked
	// by a signal inside translated code does not (only after a stop). Callers today: DThread::Context of a thread
	// that is not running, i.e. blocked in the kernel.
	NThread* t = static_cast<NThread*>(aNThread);
	// a thread that has not entered user code yet (created, resumed, not yet scheduled) has no user state: iGuest is
	// still zero, user mode not even set. Bug 2026-12-02: it was returned as registers 0 (kn_efile's DThread::Context
	// check failed on fbserv's FbsBgCompressThread, ready but not yet run 15 s into the boot); now -1 as the native
	// engine (DThread::Context then gives KErrNotSupported)
	if ((t->iGuest.cpsr & 0x1fu) != 0x10u)
		return -1;
	*aOut = t->iGuest;
	return 0;
	}

static int32_t XlatSetContext(void*, const xg_context*)
	{
	return -1;			// [doubt] P3a: debuggers only
	}

// also from the memory model with its spin locks held (HostedGuestMemChanged): the unlock must not reschedule there
static void XlatInvalidate(uint32_t aBase, uint32_t aSize)
	{
	if (XlatReady <= 0)
		return;
	++XlatNoResched;
	Call(hrt_nucleus->xlat_invalidate, aBase, aSize);
	--XlatNoResched;
	}

static void XlatCodeLoaded(uint32_t aBase, uint32_t aSize)
	{
	XlatInvalidate(aBase, aSize);		// a new code segment where an old one may have been translated
	}

static void XlatThreadExit(void* aNThread)
	{
	NThread* t = static_cast<NThread*>(aNThread);
	if (t->iEngine)
		Call(hrt_nucleus->xlat_thread_free, t->iEngine);
	t->iEngine = 0;
	}

// A guest function called from kernel code (A::CallSupervisorFunction: F32's ExecuteInSupervisorMode), on this host
// thread, inside the exec call that asked for it: a second translator thread with its own context. It returns to a
// magic address the translator cannot fetch from (at or above 0xC0000000: a prefetch abort there means "returned").
// [inferred] it runs on the caller's user stack below its sp (the phone runs it on the supervisor stack; the caller
// is blocked in this exec, so nothing of it lives below its sp). [doubt] on the phone the function runs privileged and
// may read kernel memory; the translator's access check refuses that (a kernel fault here, with its address).
static const TUint32 KXlatCallReturn = 0xfffff000u;
TUint32 HostedXlatCalls;
static int32_t XlatCall(uint32_t aFunction, uint32_t aArg)
	{
	XlatInit();
	xg_context* caller = xg_k_current();
	xg_context c = *caller;
	c.r[0] = aArg;
	c.r[13] = (caller->r[13] - 256) & ~7u;
	c.r[14] = KXlatCallReturn;
	c.r[15] = aFunction & ~1u;
	c.cpsr = (c.cpsr & ~XG_CPSR_T) | ((aFunction & 1) ? XG_CPSR_T : 0);
	c.excl_valid = 0;
	c.flags = 0;
	TInt64 h = Call(hrt_nucleus->xlat_thread, (TUint32)&c);
	if (h <= 0)
		Kern::Fault("XlatCall", (TInt)h);
	++HostedXlatCalls;
	for (;;)
		{
		TInt64 r = Call(hrt_nucleus->xlat_run, (TUint64)h);
		if ((r & 0xff) == NU_XLAT_STOP)
			continue;
		TUint32 addr = (TUint32)((TUint64)r >> 32);
		if ((r & 0xff) == NU_XLAT_FAULT && ((r >> 8) & 0xff) == XG_EXC_PREFETCH && addr == KXlatCallReturn)
			break;
		Kern::Printf("HOSTED: guest function %08x(%08x) called by the kernel: exit %08x%08x at pc %08x", aFunction, aArg,
		             (TUint32)((TUint64)r >> 32), (TUint32)r, c.r[15]);
		Kern::Fault("XlatCall", (TInt)r);
		}
	Call(hrt_nucleus->xlat_thread_free, (TUint64)h);
	return (int32_t)c.r[0];
	}

extern "C" const xg_engine xg_xlat_engine = { "xlat", XlatEnter, XlatGetContext, XlatSetContext, XlatInvalidate,
                                              XlatCodeLoaded, XlatInvalidate, XlatThreadExit, XlatCall };

// ---- signals (nkern/linux/a64/lxprobe.cpp LxCpuFaultFixup): a fault in translated code, or a kernel write to a page the
// translator write-protected because it translated code from it (plan 5.7) ----
TBool HostedXlatSignal(TInt aSig, TUint32 aAddr, TAny* aUc)
	{
	if (XlatReady <= 0)
		return EFalse;
	NThread* me = static_cast<NThread*>(TheScheduler.iCurrentThread);
	SLxThread* lx = LxSelf();
	TUint64 h = lx && lx->iNThread == me ? me->iEngine : 0;	// interrupt (event) threads run no translated code
	++XlatNoResched;
	TInt64 r = nu_call7(hrt_nucleus->xlat_signal, hrt_nucleus->ctx, (TUint32)aSig, aAddr, (TUint32)aUc, h, 0, 0);
	--XlatNoResched;
	if (r < 0)
		hprintf("HOSTED: a fault in translated code at no recorded access (translator bug): signal %d addr %08x\n", aSig, aAddr);
	return r == 1;
	}

// a diversion or stop request for a thread that may be running translated code
void HostedXlatStop(NThread& aThread)
	{
	if (XlatReady > 0 && aThread.iEngine)
		Call(hrt_nucleus->xlat_stop, aThread.iEngine);
	}

// the translator's counters as serial-log lines (kn_efile's probe; a phone's Ctrl+P later): rates over aMs of run time
static TUint32 Kb(TUint64 a) { return (TUint32)(a >> 10); }
void HostedXlatReport(TUint32 aMs)
	{
	if (XlatReady <= 0)
		{
		Kern::Printf("XLAT: no translator");
		return;
		}
	nu_xlat_stats s;
	memclr(&s, sizeof(s));
	if (Call(hrt_nucleus->xlat_stats, (TUint32)&s) != 0 || !s.counter_hz)
		return;
	TUint64 tus = s.translate_ticks * 1000000 / s.counter_hz;	// microseconds translating
	TUint32 ms = aMs ? aMs : 1;
	Kern::Printf("XLAT: %u ms run: %u translations (%u KB guest -> %u KB host, x%u.%02u), %u ms translating (%u%%), max %u us",
	             aMs, (TUint32)s.translations, Kb(s.guest_bytes), Kb(s.host_bytes),
	             (TUint32)(s.guest_bytes ? s.host_bytes / s.guest_bytes : 0),
	             (TUint32)(s.guest_bytes ? s.host_bytes * 100 / s.guest_bytes % 100 : 0), (TUint32)(tus / 1000),
	             (TUint32)(tus / 10 / ms), (TUint32)(s.translate_max_ticks * 1000000 / s.counter_hz));
	// guest_bytes counts each block's bytes (code executed at least once; blocks may overlap): not distinct pages. The
	// pages and modules touched: XLAT_PERFMAP=1 and the map (owner asked 2026-12-01: "only 500 KB?")
	Kern::Printf("XLAT: translation speed %u KB/s guest code (%u blocks/s while translating)",
	             (TUint32)(tus ? s.guest_bytes * 1000000 / tus / 1024 : 0), (TUint32)(tus ? s.translations * 1000000 / tus : 0));
	Kern::Printf("XLAT: dispatcher %u passes (%u/s), %u lookups, %u misses; %u one-shots",
	             (TUint32)s.passes, (TUint32)(s.passes * 1000 / ms), (TUint32)s.lookups, (TUint32)s.lookup_misses,
	             (TUint32)s.oneshots);
	Kern::Printf("XLAT: code changes: %u drops, %u invalidates, %u write faults (+%u kernel), %u volatile pages, %u self-check fails, %u protection failures",
	             (TUint32)s.drops, (TUint32)s.invalidates, (TUint32)s.write_faults, (TUint32)s.kernel_write_faults,
	             (TUint32)s.volatile_pages, (TUint32)s.selfcheck_fails, (TUint32)s.protect_failures);
	Kern::Printf("XLAT: P3b: %u lock-free hits, %u links (%u undone), %u inline-cache fills, %u jump-table fills, %u svc exits; regions %u mapped, %u retired, %u reused, %u held, %u leaves",
	             (TUint32)s.lockfree_hits, (TUint32)s.links, (TUint32)s.unlinks, (TUint32)s.ic_fills, (TUint32)s.jtab_fills,
	             (TUint32)s.svc_exits, (TUint32)s.region_maps, (TUint32)s.retires, (TUint32)s.region_reuses,
	             (TUint32)s.cache_held, (TUint32)s.region_leaves);
	if (s.unit_files || s.unit_no_id || s.unit_loads)
		Kern::Printf("XLAT: units: %u loads (%u KB, %u ms), %u misses, %u no identity, %u rejected; %u appended (%u KB), %u files (%u bad), %u bad records, %u write errors, %u index full",
		             (TUint32)s.unit_loads, Kb(s.unit_load_bytes), (TUint32)(s.unit_load_ticks * 1000 / s.counter_hz),
		             (TUint32)s.unit_misses, (TUint32)s.unit_no_id, (TUint32)s.unit_rejects, (TUint32)s.unit_appends,
		             Kb(s.unit_append_bytes), (TUint32)s.unit_files, (TUint32)s.unit_bad_files, (TUint32)s.unit_bad_records,
		             (TUint32)s.unit_write_errors, (TUint32)s.unit_full);
	Call(hrt_nucleus->xlat_flush);		// the report is the periodic point: buffered unit records to disk
	Kern::Printf("XLAT: longest stalls: translation %u us, cache flush %u us, unit first use %u us, store lookup %u us",
	             (TUint32)(s.translate_max_ticks * 1000000 / s.counter_hz), (TUint32)(s.flush_max_ticks * 1000000 / s.counter_hz),
	             (TUint32)(s.unit_open_max_ticks * 1000000 / s.counter_hz),
	             (TUint32)(s.unit_load_max_ticks * 1000000 / s.counter_hz));
	if (s.flush_max_ticks)
		Kern::Printf("XLAT: longest flush: blocks %u us, pages %u us (%u protect calls, %u pages), region pick %u us",
		             (TUint32)(s.flush_max_blocks_ticks * 1000000 / s.counter_hz),
		             (TUint32)(s.flush_max_pages_ticks * 1000000 / s.counter_hz), (TUint32)s.flush_max_protect_calls,
		             (TUint32)s.flush_max_protect_pages, (TUint32)(s.flush_max_pick_ticks * 1000000 / s.counter_hz));
	if (s.store_scans)
		Kern::Printf("XLAT: store: %u MB of %u MB budget; %u units evicted (%u MB), %u appends refused (%u KB); %u boot units, %u protected, %u scans",
		             (TUint32)(s.store_bytes >> 20), (TUint32)(s.store_budget >> 20), (TUint32)s.store_evicted_files,
		             (TUint32)(s.store_evicted_bytes >> 20), (TUint32)s.store_refused, Kb(s.store_refused_bytes),
		             (TUint32)s.store_boot_units, (TUint32)s.store_protected, (TUint32)s.store_scans);
	Kern::Printf("XLAT: lazy metadata: %u rebuilds, %u misses; %u unlink scans", (TUint32)s.meta_rebuilds,
	             (TUint32)s.meta_misses, (TUint32)s.unlink_scans);
	Kern::Printf("XLAT: speed round 3: %u exec calls continued in translated code, %u call-trace blocks, %u csel; %u refused blocks lifted smaller",
	             (TUint32)s.svc_fasts, (TUint32)s.ctrace_blocks, (TUint32)s.csel_insns, (TUint32)s.emit_shrinks);
	Kern::Printf("XLAT: relocatable units: %u blocks made, %u loaded at another base (%u relocations); files %u reopened, %u closed; %u cut tails",
	             (TUint32)s.reloc_blocks, (TUint32)s.unit_reloc_loads, (TUint32)s.unit_relocs, (TUint32)s.unit_reopens,
	             (TUint32)s.unit_handle_closes, (TUint32)s.unit_cut_tails);
	extern TUint32 HostedCodeIdMisses, HostedCodeIdMissAt[8], HostedCodeIdsLive, HostedCodeIdsFull;
	if (HostedCodeIdMisses)
		Kern::Printf("XLAT: code identity: %u live, %u table full, %u misses in the RAM code region, first at %08x %08x %08x %08x",
		             HostedCodeIdsLive, HostedCodeIdsFull, HostedCodeIdMisses, HostedCodeIdMissAt[0], HostedCodeIdMissAt[1],
		             HostedCodeIdMissAt[2], HostedCodeIdMissAt[3]);
	Kern::Printf("XLAT: %u guest faults, %u stops; cache %u KB used (high %u KB), %u live blocks, %u full, %u flushes",
	             (TUint32)s.guest_faults, (TUint32)s.stops, Kb(s.cache_used), Kb(s.cache_high), (TUint32)s.live_blocks,
	             (TUint32)s.cache_full, (TUint32)s.flushes);
	}

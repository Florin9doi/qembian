// kn_efile: the phone's user side starts on the hosted kernel.
// State 2026-11-12 (the frontier this test pins): the EXSTART extension creates the ROM header's secondary
// process, Nokia's efile.exe (unmodified ROM code), which mounts the drives (ROFS Z: from the board's
// flash window, NVMemory C:/E: from the seed images, mapped private) and starts EStart.exe; EStart loads
// the ISC stack (our stand-ins as built-in kernel modules), starts domainSrv, SecEnvInit, EInfoServer, the
// central repository and LanguageSelection, which waits for modem replies (the board has no fake modem
// yet: requests stay unanswered). Every exec call from EUSER's stubs is trapped into the kernel's own exec
// tables. A probe (a timer DFC on a kernel DFC queue, 15 s, htest --env PROBE_MS=hex) lists the processes
// and threads and checks the milestones; a kernel fault before it ends the test through the fault hook.
// SKIP without a ROM.
#define __INCLUDE_NTHREADBASE_DEFINES__
#include <kernel/kern_priv.h>
#include "romload.h"
#include "memmodel.h"
#include <e32rom.h>

extern void HostedUseTestVariant();
extern TInt HostedAddExtension(TInt (*aEntry)(TInt));
typedef void (*THostedCtor)();
extern TInt HostedAddExtension(TInt (*aEntry)(TInt), THostedCtor* aCtors, THostedCtor* aCtorsEnd);
extern "C" THostedCtor __start_kmodinit_Exstart[] __attribute__((weak)), __stop_kmodinit_Exstart[] __attribute__((weak));
extern void HostedSetDebugMask(TInt aIndex, TUint32 aMask);
extern void HostedBootEpoc(TLinAddr aRomHeader);
extern void HostedSetKernelConfig(TUint32 aSet);
extern TInt HostedExecTrapInit(TLinAddr aLo, TLinAddr aHi);
extern volatile TUint32 HostedExecCalls;
extern volatile TUint32 HostedExeDataSwitches;
extern volatile TUint32 HostedExeDataMaps;
extern TInt HostedTraceExecs;
TInt Exstart_KernelModuleEntry(TInt aReason);

static void Name(DObject* aObj, char* aOut, TInt aMax)
	{
	TBuf8<128> n;
	aObj->FullName(n);
	TInt l = Min(n.Length(), aMax - 1);
	memcpy(aOut, n.Ptr(), l);
	aOut[l] = 0;
	}

static const char* strstr_(const char* h, const char* n);
#define strstr strstr_
static TBool WasSeen(const char* aPart);
static void LocalWindowTest();
static void WsdMapTest();
static void PhysicalCommitTest();
extern TLinAddr HostedPhysicalToLinear(TPhysAddr aPhys, TUint32 aSize);
static TBool HasPart(const char* aName, const char* aPart);
static char Seen[96][32];
static TUint32 SeenMs[96];			// when it started (ms of host time since the test started)
static TInt SeenCount;
static TUint64 T0;
extern const TUint32* HostedFbPixels(TInt& aWidth, TInt& aHeight, TInt& aPitch);
// servers with outstanding messages (who waits on whom): delivered-not-received count and, per session, messages
// not completed yet, with the session's owner (the probe, and on request in phone mode: PhoneDiag)
static void ServersReport()
	{
	DObjectCon& servers = *K::Containers[EServer];
	servers.Wait();
	for (TInt i = 0; i < servers.Count(); ++i)
		{
		DServer* sv = (DServer*)servers[i];
		TInt delivered = 0;
		for (SDblQueLink* l = sv->iDeliveredQ.First(); l != &sv->iDeliveredQ.iA; l = l->iNext)
			++delivered;
		for (SDblQueLink* l = sv->iSessionQ.First(); l != &sv->iSessionQ.iA; l = l->iNext)
			{
			DSession* ss = _LOFF(l, DSession, iServerLink);
			if (ss->iMsgCount <= 0)
				continue;
			char sn[64], on[96];
			Name(sv, sn, sizeof sn);
			if (ss->Owner())
				Name(ss->Owner(), on, sizeof on);
			else
				on[0] = 0;
			htest_note("server %s: session of %s has %d outstanding (server queue %d)", sn, on, ss->iMsgCount, delivered);
			}
		}
	servers.Signal();
	}

static void ProbeFn(TAny*)
	{
	DObjectCon& procs = *K::Containers[EProcess];
	DObjectCon& threads = *K::Containers[EThread];
	procs.Wait();
	TBool efile = EFalse;
	char n[128];
	for (TInt i = 0; i < procs.Count(); ++i)
		{
		DProcess* p = (DProcess*)procs[i];
		Name(p, n, sizeof n);
		htest_note("process %s exit type %d reason %d", n, p->iExitType, p->iExitReason);
		if (HasPart(n, "efile"))
			efile = p->iExitType == EExitPending;
		}
	TInt alive = 0;
	// EStart ends once start-up is handed over (as on the ARM board: exit type Kill, reason 0)
	TBool fbserv = EFalse;
	TBool estart = WasSeen("EStart"), sysagent = WasSeen("sysagt2svr"), wserv = WasSeen("EwSrv");
	for (TInt i = 0; i < procs.Count(); ++i)
		{
		DProcess* p = (DProcess*)procs[i];
		Name(p, n, sizeof n);
		if (p->iExitType == EExitPending)
			++alive;
		if (HasPart(n, "FbServ") && p->iExitType == EExitPending)
			fbserv = ETrue;


		}
	procs.Signal();
	// the ISC stand-ins: both built from iscpeer.inl, each with its own port
	DObjectCon& ldds = *K::Containers[ELogicalDevice];
	ldds.Wait();
	TBool isc = EFalse, iscext = EFalse, iad = EFalse;
	for (TInt i = 0; i < ldds.Count(); ++i)
		{
		Name(ldds[i], n, sizeof n);
		if (!strcmp(n, "NokiaISCDriver")) isc = ETrue;
		if (!strcmp(n, "NokiaISCDriverExtension")) iscext = ETrue;
		if (!strcmp(n, "IADDriver")) iad = ETrue;		// the ISA Access stand-in (Belle: the 808)
		}
	ldds.Signal();
	threads.Wait();
	TInt stuck = 0;
	for (TInt i = 0; i < threads.Count(); ++i)
		{
		DThread* t = (DThread*)threads[i];
		// a user thread waiting inside an exec is at kernel level 1; deeper, its completion callbacks never run
		// (a callback may legitimately wait unsignalled: completions without a status)
		if (t->iThreadType == EThreadUser && t->iNThread.iRequestSemaphore.iCount < 0 && ((NThread&)t->iNThread).iInKernel > 1)
			++stuck;
		Name(t, n, sizeof n);
		htest_note("thread %s state %d exit %d/%d sem %d callbacks %p timer %d inkernel %d", n, t->iNThread.iNState, t->iExitType,
		           t->iExitReason, t->iNThread.iRequestSemaphore.iCount, t->iNThread.iUserModeCallbacks, t->iTimer.iState,
		           ((NThread&)t->iNThread).iInKernel);
		}
	threads.Signal();
	htest_note("%u exec calls from EUSER", HostedExecCalls);
	extern volatile TUint32 HostedSwitches;
	htest_note("thread switches %u", HostedSwitches);
	extern volatile TUint64 HostedIdleNs;
	htest_note("idle %u ms of %u ms", (TUint32)(HostedIdleNs / 1000000), (TUint32)((hnow_ns() - T0) / 1000000));
	extern volatile TUint32 HostedTicks, HostedTicksSkipped;
	htest_note("kernel ticks %u at %u ms (%u tick interrupts, %u suppressed)", NKern::TickCount(),
	           (TUint32)((hnow_ns() - T0) / 1000000), HostedTicks - HostedTicksSkipped, HostedTicksSkipped);
	htest_note("tick queue ms timer: state %d trigger %u (now %u) dfc queued %d", K::TickQ->iMsTimer.i_NTimer_iState,
	           K::TickQ->iMsTimer.iTriggerTime, NKern::TickCount(), K::TickQ->iTickDfc.Queued());
	NThreadBase* tt = K::TimerDfcQ->iThread;
	htest_note("scheduler dfc pending %d reschedule %d kernlock %d; timer thread state %d dfcq ready %d",
	           TheScheduler.iDfcPendingFlag, TheScheduler.iRescheduleNeededFlag, TheScheduler.iKernCSLocked,
	           tt->iNState, K::TimerDfcQ->iPresent[0] | K::TimerDfcQ->iPresent[1]);
	extern TUint32 DiagMs, DiagMsAdded, DiagTickDfc, DiagSetTime;
	htest_note("DIAG ms callbacks %u (dfc added %u), tick dfc runs %u, set-time cancels %u", DiagMs, DiagMsAdded, DiagTickDfc, DiagSetTime);
	// the tick queue's links: delta (ticks after the previous one), the owner of thread timers
	{
	TTickQ::Wait();
	TInt n = 0;
	TInt acc = 0;
	for (SDblQueLink* l = K::TickQ->iA.iNext; l != &K::TickQ->iA && n < 16; l = l->iNext, ++n)
		{
		TTickLink* tl = (TTickLink*)l;
		acc += tl->iDelta;
		char on[64] = "";
		for (TInt i = 0; i < threads.Count(); ++i)
			if ((TAny*)&((DThread*)threads[i])->iTimer == tl->iPtr)
				Name(threads[i], on, sizeof on);
		htest_note("tick link %d: delta %d (at +%d ticks) cb %p ptr %p %s", n, tl->iDelta, acc, tl->iCallBack, tl->iPtr, on);
		}
	TTickQ::Signal();
	}
	htest_note("tick queue: lastms %u lastdelta %d tickperiod %d msperiod %d rounding %d/%d now %u", K::TickQ->iLastMs,
	           K::TickQ->iLastDelta, K::TickQ->iTickPeriod, K::TickQ->iMsTickPeriod, K::TickQ->iRounding,
	           K::TickQ->iPrevRounding, NKern::TickCount());
	for (TInt i = 0; i < SeenCount; ++i)
		htest_note("started: %s at %u ms", Seen[i], SeenMs[i]);
	ServersReport();
	// efile.exe's .data at its run address was initialised from the ROM (regression: it was left zero)
	const TRomEntry* se = (const TRomEntry*)Epoc::RomHeader().iSecondaryFile;
	const TRomImageHeader& sh = *(const TRomImageHeader*)se->iAddressLin;
	HCHECK(sh.iDataSize == 0 || !memcmp((const TAny*)sh.iDataBssLinearBase, (const TAny*)sh.iDataAddress, 16) ||
	       efile, "efile.exe .data at %08x came from the ROM", sh.iDataBssLinearBase);
	HCHECK(efile, "efile.exe was created and is alive");
	HCHECK(HostedExecCalls > 0, "it made exec calls through EUSER (%u)", HostedExecCalls);
	// regressions 2026-11-12: a second EXE's .data at the same run address (KErrInUse, Fserv fault 11);
	// a loader-created EXE copied its .data from address 0; modules from one source shared inline code
	HCHECK(estart, "EStart.exe (the second EXE, data at the same address) ran");
	// past the modem (start-up waits for its replies): the System Agent and the window server
	HCHECK(sysagent, "the System Agent server was started (modem replies arrive)");
	HCHECK(wserv, "the window server was started");
	// regressions 2026-11-12: the variant HAL (EVariantHalVariantInfo) and kernel-side faults on a bad
	// client descriptor (IPC exception trap) each killed FbServ
	extern volatile TUint32 HostedExceptions;
	HCHECK(fbserv, "the font and bitmap server is alive (%u hardware exceptions handled)", HostedExceptions);
	// regression 2026-11-12: an empty command line (address 0, length 0) made the loader fail (-38)
	// regression 2026-11-12: a trapped kernel-side fault left iInKernel one too high (FbServ deadlock)
	HCHECK(stuck == 0, "no user thread waits at a kernel level above 1 (callbacks would never run) (%d)", stuck);
	// regression 2026-11-12: a module's own include path gave it the real syborg.h (plain memory reads)
	extern TUint32 HostedIoAccesses(TUint32 aBase);
	extern const TUint32* HostedFbPixels(TInt& aWidth, TInt& aHeight, TInt& aPitch);
	HCHECK(HostedIoAccesses(0xC6005000u) > 4, "the display drivers reached the framebuffer model through the bus (%u accesses)",
	       HostedIoAccesses(0xC6005000u));
	HCHECK(WasSeen("C_info"), "mobilecrashstarter started mc_info.exe (a RAM-loaded EXE from ROFS)");
	HCHECK(HostedExeDataSwitches > 0, "EXE data areas were switched on process switch (%u)", HostedExeDataSwitches);
	// 2026-11-28: large EXE data is mapped at a switch, not copied (re3: megabytes per switch). EXEMAPMIN=0 maps
	// every EXE's (htest --append 'htest.env.EXEMAPMIN=0'): the whole boot runs on that path
	if (hgetenv_hex("EXEMAPMIN", 0x4000) == 0)
		HCHECK(HostedExeDataMaps > 0 && HostedExeDataMaps == HostedExeDataSwitches,
		       "with EXEMAPMIN=0 every EXE data switch mapped (%u of %u)", HostedExeDataMaps, HostedExeDataSwitches);
	HCHECK((isc && iscext) || iad, "the modem stand-ins installed: NokiaISCDriver and NokiaISCDriverExtension (%d %d), or IADDriver (%d)",
	       isc, iscext, iad);
	HCHECK(alive >= 6, "%d processes alive (EStart starts the system servers)", alive);
	// regression 2026-11-12: a second process of a loaded EXE was refused (KErrNotSupported); the 808's start-up
	// list starts a second cntsrv.exe and failed (state 117, reset)
	// regression 2026-11-12: Lookup(0) of an image without named exports returned the word before its export
	// directory; libdl took it for a named symbol table (the 808's weatherpublisher crashed)
	{
	TInt plain = 0, named = 0, wrong = 0;
	DCodeSeg::Wait();
	for (SDblQueLink* l = DCodeSeg::GlobalList.First(); l != &DCodeSeg::GlobalList.iA; l = l->iNext)
		{
		DCodeSeg* cs = _LOFF(l, DCodeSeg, iLink);
		extern TBool HostedCodeSegBuiltIn(DCodeSeg* aSeg);
		if (HostedCodeSegBuiltIn(cs))
			continue;					// built-in hosted modules: their own export table
		TBool nmd = cs->iAttr & ECodeSegAttNmdExpData;
		TLibraryFunction f = cs->Lookup(0);
		nmd ? ++named : ++plain;
		if (!nmd && f)
			++wrong;
		}
	DCodeSeg::Signal();
	HCHECK(wrong == 0 && plain > 0, "ordinal 0 is NULL for images without named exports (%d of %d wrong; %d have them)",
	       wrong, plain, named);
	}
	// regression 2026-11-28: ROM code segments lacked the ROM builder's DataInit flag, so no ROM DLL's entry point
	// (static constructors) ran; the 808's dscstore.dll formatted its SQL into a zero-length buffer and the state
	// manager panicked USER 11 (state 117, reset)
	{
	TInt init = 0, missing = 0;
	DCodeSeg::Wait();
	for (SDblQueLink* l = DCodeSeg::GlobalList.First(); l != &DCodeSeg::GlobalList.iA; l = l->iNext)
		{
		DWin32CodeSeg* cs = (DWin32CodeSeg*)_LOFF(l, DCodeSeg, iLink);
		if (!cs->iRomImage || cs->iModule >= 0)
			continue;					// RAM-loaded or a built-in kernel module
		if (!(((const TRomImageHeader*)cs->iRomImage)->iFlags & KRomImageFlagDataInit))
			continue;
		++init;
		if (!(cs->iMark & DCodeSeg::EMarkDataInit))
			++missing;
		}
	DCodeSeg::Signal();
	HCHECK(missing == 0, "ROM images flagged DataInit get their entry points run (%d of %d not marked)", missing, init);
	}
#ifdef __arm__
	// the native engine's exec trampoline (nkern/linux/arm/vectors_cpu.cpp). [doubt] hosted-arm64 P3a: the translator
	// answers filtered BTraceOut calls through xg_k_exec for now; a fast path of its own is P3b work
	extern TUint32 HostedBTraceFast, HostedBTraceFastAsm;
	HCHECK(HostedBTraceFast > 0 && HostedBTraceFastAsm > 0, "filtered BTraceOut calls answered without entering the kernel "
	       "(%u by Dispatch, then %u by the trampoline)", HostedBTraceFast, HostedBTraceFastAsm);
#endif
	extern TUint32 HostedCodeSegMemoryInfos;
	htest_note("code segment memory infos answered: %u", HostedCodeSegMemoryInfos);
	extern TUint32 HostedExeAttaches, HostedExeAttachFailures;
	HCHECK(HostedExeAttachFailures == 0, "second processes of loaded EXEs created (%u, %u refused)", HostedExeAttaches,
	       HostedExeAttachFailures);
	if (hgetenv("NVDELTA"))
		{
		// htest --env NVDELTA=1: C:'s writes of this run as /out/nvmem0.delta (tools/hosted/nvdelta.py)
		extern TInt HostedNvmemSaveDelta(TInt aIndex, const char* aPath);
		htest_note("C: delta: %d blocks to /out/nvmem0.delta", HostedNvmemSaveDelta(0, "/out/nvmem0.delta"));
		}
	extern TUint32 HostedUserSpMisaligned;
	// bug 2026-11-12: ARMv6K phones' user stacks started 4 mod 8 (varargs read the wrong slot: the 808's SQLite
	// formatted 3 as "12884901891" and took every database for corrupt)
	HCHECK(HostedUserSpMisaligned == 0, "user threads entered with sp mod 8 as the phone's kernel (ckernel.cia) leaves it (%u differ)", HostedUserSpMisaligned);
	// hosted-arm64 P2 (2026-12-01): user mode through the guest/ interface. User threads enter through the engine on a
	// user stack of their own (the user window, below the 0xC0000000 access boundary of the translator), and every exec
	// of a thread in user code runs the kernel on the supervisor stack (the host thread's), never on the user stack.
	extern TUint32 HostedGuestEntries, HostedUserStacks;
	HCHECK(HostedGuestEntries > 10 && HostedUserStacks > 10, "user threads entered through the guest interface (%u), with user stacks (%u live)",
	       HostedGuestEntries, HostedUserStacks);
#ifdef __arm__
	// native engine: user code runs on the host thread, so its trampoline must switch stacks (on arm64 the translator
	// always runs on the supervisor stack: jit-abi.md)
	extern TUint32 HostedExecOffSvc;
	HCHECK(HostedExecOffSvc == 0, "no exec ran the kernel off the supervisor stack (%u)", HostedExecOffSvc);
#endif
	// the guest's page rights from the memory model (xg_k_query_page, plan 3.4; P0.6: execute = read for user pages,
	// nothing from 0xC0000000 up)
	{
	HCHECK(xg_k_query_page(0x80000000) == (XG_PAGE_READ | XG_PAGE_EXEC | XG_PAGE_CODE | XG_PAGE_ROM), "query page: the ROM is code, and ROM (%x)",
	       xg_k_query_page(0x80000000));
	HCHECK(xg_k_query_page(0xc8000000) == 0 && xg_k_query_page(0xd0000000) == 0 && xg_k_query_page(0xbffff000) == 0 &&
	       xg_k_query_page(0x00001000) == 0, "query page: kernel data, kernel image, unmapped pages: no rights");
	TLinAddr code = 0;
	Kern::AccessCode();
	SDblQueLink* anchor = &DCodeSeg::GlobalList.iA;
	for (SDblQueLink* l = anchor->iNext; l != anchor && !code; l = l->iNext)
		{
		DWin32CodeSeg* cs = (DWin32CodeSeg*)_LOFF(l, DCodeSeg, iLink);
		if (cs->iRam && cs->iRamMapSize)
			code = cs->iRamCodeRun;
		}
	Kern::EndAccessCode();
	HCHECK(code && xg_k_query_page(code) == (XG_PAGE_READ | XG_PAGE_EXEC | XG_PAGE_CODE), "query page: a RAM code segment (%08x) is code", code);
	// code identities for the translator's persistent cache (hosted-arm64 P4): each ROM module its own (store budget,
	// 2026-12-02: the ROM was one 56 MB unit that could only stay or go as a whole), ROM bytes outside every module the
	// whole ROM's, a RAM code segment its own (base = its code), kernel and unmapped addresses none; asking twice gives
	// the same answer
	{
	xg_code_id r1, r2, rh, c1, c2, k;
	const TRomEntry* fe = (const TRomEntry*)Epoc::RomHeader().iSecondaryFile;	// efile.exe
	const TRomImageHeader& fh = *(const TRomImageHeader*)fe->iAddressLin;
	TInt rr = xg_k_code_identity(fh.iCodeAddress + 4, &r1), rr2 = xg_k_code_identity(fh.iCodeAddress + fh.iCodeSize - 4, &r2);
	HCHECK(rr == 0 && rr2 == 0 && r1.kind == 1 && r1.base == fh.iCodeAddress && r1.size == fh.iCodeSize &&
	       r1.id[0] == r2.id[0] && r1.id[1] == r2.id[1] && (r1.id[0] | r1.id[1]),
	       "code identity: a ROM module (efile.exe, code %08x) is one identity (%d, kind %u, base %08x size %x)",
	       fh.iCodeAddress, rr, r1.kind, r1.base, r1.size);
	TInt rhr = xg_k_code_identity(fe->iAddressLin, &rh);
	extern TInt HostedRomModuleCount();
	HCHECK(rhr == 0 && rh.base == Epoc::RomHeader().iRomBase && (rh.id[0] != r1.id[0] || rh.id[1] != r1.id[1]) &&
	       HostedRomModuleCount() > 100,
	       "code identity: a ROM image header is outside every module (the whole ROM's: base %08x), %d ROM modules",
	       rh.base, HostedRomModuleCount());
	TInt cr = code ? xg_k_code_identity(code + 4, &c1) : -2, cr2 = code ? xg_k_code_identity(code, &c2) : -2;
	HCHECK(cr == 0 && cr2 == 0 && c1.kind == 2 && c1.base == code && c1.size && c1.id[0] == c2.id[0] &&
	       (c1.id[0] != r1.id[0] || c1.id[1] != r1.id[1]), "code identity: a RAM code segment (%08x) has its own (%d, kind %u)",
	       code, cr, c1.kind);
	HCHECK(cr == 0 && (c1.flags & XG_CODE_RELOCATABLE) && !(r1.flags & XG_CODE_RELOCATABLE),
	       "code identity: a RAM segment's is its file's (relocatable), the ROM's is not (%x %x)", c1.flags, r1.flags);
	HCHECK(xg_k_code_identity(0xd0000000, &k) == -1 && xg_k_code_identity(0x00001000, &k) == -1,
	       "code identity: kernel and unmapped addresses have none");
	}
	TLinAddr stack = 0;
	DObjectCon& threads = *K::Containers[EThread];
	threads.Wait();
	for (TInt i = 0; i < threads.Count() && !stack; ++i)
		stack = ((DThread*)threads[i])->iUserStackRunAddress;
	threads.Signal();
	HCHECK(stack && stack < 0xc0000000u && xg_k_query_page(stack) == (XG_PAGE_READ | XG_PAGE_WRITE | XG_PAGE_EXEC),
	       "query page: a user stack (%08x) is user read/write/execute memory below the boundary", stack);
	}
	// user data is executable as on the phone (no XN: P0.6 accprobe), kernel data is not. Bug 2026-12-01: code run from a
	// heap or static data faulted on the native engine only. Read from Linux's own view of the mappings.
	{
	TLinAddr userChunk = 0;
	DObjectCon& chunks = *K::Containers[EChunk];
	chunks.Wait();
	for (TInt i = 0; i < chunks.Count() && !userChunk; ++i)
		{
		DChunk* c = (DChunk*)chunks[i];
		if (c->iOwningProcess && c->Base() && (TLinAddr)c->Base() < 0x80000000u && c->Size() > 0)
			userChunk = (TLinAddr)c->Base();
		}
	chunks.Signal();
	static char maps[65536];
	TInt fd = hsys(SYS_openat, -100, "/proc/self/maps", 0, 0), got = 0, n;
	while (fd >= 0 && got < (TInt)sizeof maps - 1 && (n = hsys(SYS_read, fd, maps + got, sizeof maps - 1 - got)) > 0)
		got += n;
	if (fd >= 0) hsys(SYS_close, fd);
	maps[got] = 0;
	// the permission field of the mapping that holds aAddr ("rwxp"), or "" when none does
	auto perms = [](const char* aMaps, TLinAddr aAddr, char* aOut) {
		aOut[0] = 0;
		for (const char* l = aMaps; *l; )
			{
			TUint32 lo = 0, hi = 0;
			const char* q = l;
			while (*q != '-') { lo = lo * 16 + (*q <= '9' ? *q - '0' : (*q | 32) - 'a' + 10); ++q; }
			for (++q; *q != ' '; ++q) hi = hi * 16 + (*q <= '9' ? *q - '0' : (*q | 32) - 'a' + 10);
			if (aAddr >= lo && aAddr < hi) { memcpy(aOut, q + 1, 4); aOut[4] = 0; return; }
			while (*l && *l != '\n') ++l;
			if (*l) ++l;
			}
	};
	char pu[8], pk[8];
	TAny* kheap = Kern::Alloc(16);		// the kernel heap (hosted: placed anywhere above the user window)
	perms(maps, userChunk, pu);
	perms(maps, (TLinAddr)kheap, pk);
	Kern::Free(kheap);
#ifdef HOSTED_DATA_NOEXEC
	// 32-bit ARM host (memmodel.h, Nokia N9 2026-12-02): user data read/write only, execute granted on the first fetch.
	// The phone's behaviour stays: code written into user data runs (a 'bx lr' / 'mov r0, #0x5a; bx lr' stub)
	HCHECK(userChunk && pu[0] == 'r' && pu[1] == 'w' && pu[2] == '-', "a user chunk (%08x) is mapped read/write, not executable (%s)", userChunk, pu);
	{
	extern volatile TUint32 HostedExecGrants;
	TUint32 before = HostedExecGrants;
	TUint32* stub = (TUint32*)(userChunk + 0x800);		// committed: the chunk's first page is
	TUint32 save[2] = { stub[0], stub[1] };
	stub[0] = 0xe3a0005a;			// mov r0, #0x5a
	stub[1] = 0xe12fff1e;			// bx lr
	hsys(0xf0002 /* __ARM_NR_cacheflush */, (TLinAddr)stub, (TLinAddr)(stub + 2), 0);
	TInt r = ((TInt (*)())stub)();
	stub[0] = save[0];
	stub[1] = save[1];
	HCHECK(r == 0x5a && HostedExecGrants == before + 1, "code in user data runs after one execute grant (r %x, grants %u)",
	       r, HostedExecGrants - before);
	}
#else
	HCHECK(userChunk && pu[0] == 'r' && pu[1] == 'w' && pu[2] == 'x', "a user chunk (%08x) is mapped executable (%s)", userChunk, pu);
#endif
	HCHECK(pk[0] == 'r' && pk[2] == '-', "the kernel heap (%08x) is not executable (%s)", (TLinAddr)kheap, pk);
	}
	// DThread::Context (plan 3.3: real ARM registers for debuggers and crash reports; KErrNotSupported until P2): the
	// user registers of threads blocked in an exec (saved by the trampoline) or interrupted in user code
	{
	TInt asked = 0, good = 0;
	TUint32 badSp = 0, badPc = 0, badState = 0;
	TFullName badName;
	TBuf8<160> badName8;
	DObjectCon& threads = *K::Containers[EThread];
	threads.Wait();
	for (TInt i = 0; i < threads.Count() && asked < 40; ++i)
		{
		DThread* t = (DThread*)threads[i];
		if (t->iThreadType != EThreadUser || !t->iUserStackRunAddress || t->iExitType != EExitPending)
			continue;
		TUint32 regs[18];
		TPtr8 des((TUint8*)regs, sizeof regs);
		if (t->Context(des) != KErrNone)
			continue;
		++asked;
		TUint32 sp = regs[13], pc = regs[15] & ~1u;
		TBool spOk = sp > t->iUserStackRunAddress && sp <= t->iUserStackRunAddress + t->iUserStackSize;
		TBool pcOk = (pc >= 0x70000000u && pc < 0x78000000u) || (pc >= 0x80000000u && pc < 0x90000000u);
		if (spOk && pcOk && (regs[16] & 0x1f) == 0x10)
			++good;
		else if (!badName.Length())
			{
			badSp = sp, badPc = pc, badState = t->iNThread.iSpare1;
			t->FullName(badName);
			badName8.Copy(badName.Left(badName8.MaxLength()));
			badName8.Append('\0');
			}
		}
	threads.Signal();
	HCHECK(asked >= 10 && good == asked, "DThread::Context: %d of %d user threads give ARM registers inside their own stack "
	       "and code, user mode (first bad sp %08x pc %08x, %s, state %u)", good, asked, badSp, badPc,
	       badName8.Length() ? (const char*)badName8.Ptr() : "-", badState);
	}
	// the phone's exception delivery (kernel/arm/ckernel.cpp + ckernel.cia PushExcInfoOnUserStack): 21 words below sp
	// (type, code, fault address, status, cpsr, r0-r15), sp -> them, r4 = KModuleEntryReasonException, pc = the
	// re-entry point in ARM state. Bug fixed 2026-12-01: the hosted kernel called the re-entry point as a C function.
	{
	extern TBool HostedGuestDeliverException(xg_context&, TInt, TUint32, TUint32, TUint32, TLinAddr);
	static TUint32 stack[64];
	xg_context c;
	memclr(&c, sizeof c);
	for (TInt i = 0; i < 16; ++i)
		c.r[i] = 0x1000 + i;
	c.r[13] = (TUint32)&stack[64];
	c.cpsr = XG_CPSR_USER | XG_CPSR_T | XG_CPSR_Z;
	c.excl_valid = 1;
	TBool ok = HostedGuestDeliverException(c, EExcAccessViolation, 1, 0xdead0, 0, 0x70001235);
	const TUint32* b = &stack[64 - 21];
	HCHECK(ok && c.r[13] == (TUint32)b && c.r[4] == KModuleEntryReasonException && c.r[15] == 0x70001234 &&
	       !(c.cpsr & XG_CPSR_T) && (c.cpsr & XG_CPSR_Z) && !c.excl_valid,
	       "exception delivery: sp -> the block, r4 = reason, pc = re-entry (ARM), flags kept, reservation cleared");
	HCHECK(b[0] == EExcAccessViolation && b[1] == 1 && b[2] == 0xdead0 && b[3] == 0 &&
	       b[4] == (XG_CPSR_USER | XG_CPSR_T | XG_CPSR_Z) && b[5] == 0x1000 && b[5 + 13] == (TUint32)&stack[64] &&
	       b[5 + 15] == 0x100f, "exception delivery: the block is type, code, address, status, cpsr, r0-r15 (low to high)");
	}
	// 2026-11-13: GL requests from threads wait blocked (hgl.cpp), as for a GPU: other threads run meanwhile (the 808's
	// home-screen spinners spun with interrupts off and starved the widgets' loaders). The phone booted with it.
	if (hgetenv("GLCHAN") && !hgetenv_hex("GLSPIN", 0))
		{
		extern TUint32 HostedGlBlocked;
		HCHECK(HostedGlBlocked > 0, "GL requests waited blocked (%u)", HostedGlBlocked);
		}
	LocalWindowTest();
	WsdMapTest();
	PhysicalCommitTest();
	extern void HostedProfileReport();
	HostedProfileReport();
	// the screen as the phone shows it (HostedFbScreen: the panel's view of the framebuffer, or the host-composed
	// frame with --gl), written for the host (/out, htest's vmout/)
	extern TBool HostedFbScreen(TUint32* aOut, TInt aMaxPixels, TInt& aWidth, TInt& aHeight);
	TInt fw = 0, fh = 0, pitch = 0;
	TAny* scr = hmmap(0, 1024 * 1024 * 4, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	const TUint32* px = !HMAP_FAILED(scr) && HostedFbScreen((TUint32*)scr, 1024 * 1024, fw, fh) ? (const TUint32*)scr : NULL;
	pitch = fw * 4;
	if (px)
		{
		TInt lit = 0;
		for (TInt y = 0; y < fh; ++y)
			for (TInt x = 0; x < fw; ++x)
				lit += (((const TUint32*)((const TUint8*)px + y * pitch))[x] & 0xffffff) != 0;
		htest_note("screen %dx%d: %d non-black pixels", fw, fh, lit);
		// the guest's video RAM as well (the picture under a host-composed frame), /out/kn_efile-vram.ppm
		{
		TInt vw = 0, vh = 0, vp = 0;
		const TUint32* v = HostedFbPixels(vw, vh, vp);
		TInt vfd = v ? hsys(SYS_openat, -100, "/out/kn_efile-vram.ppm", 0x241, 0644) : -1;
		if (vfd >= 0)
			{
			char hdr[32];
			hsys(SYS_write, vfd, hdr, hsnprintf(hdr, sizeof hdr, "P6\n%d %d\n255\n", vw, vh));
			TUint8 line[3 * 1024];
			TInt lit = 0;
			for (TInt y = 0; y < vh; ++y)
				{
				const TUint32* row = (const TUint32*)((const TUint8*)v + y * vp);
				for (TInt x = 0; x < vw && x < 1024; ++x)
					{
					line[3 * x] = (TUint8)(row[x] >> 16);
					line[3 * x + 1] = (TUint8)(row[x] >> 8);
					line[3 * x + 2] = (TUint8)row[x];
					lit += (row[x] & 0xffffff) != 0;
					}
				hsys(SYS_write, vfd, line, 3 * (vw < 1024 ? vw : 1024));
				}
			hsys(SYS_close, vfd);
			htest_note("video RAM %dx%d: %d non-black pixels", vw, vh, lit);
			}
		}
		extern TUint32 HostedGlFrameSeq();
		htest_note("host-composed frames published: %u", HostedGlFrameSeq() / 2);
		TInt fd = hsys(SYS_openat, -100, "/out/kn_efile-fb.ppm", 0x241, 0644);
		if (fd >= 0)
			{
			char hdr[32];
			TInt hl = hsnprintf(hdr, sizeof hdr, "P6\n%d %d\n255\n", fw, fh);
			hsys(SYS_write, fd, hdr, hl);
			TUint8 line[3 * 1024];
			for (TInt y = 0; y < fh; ++y)
				{
				const TUint32* row = (const TUint32*)((const TUint8*)px + y * pitch);
				for (TInt x = 0; x < fw && x < 1024; ++x)
					{
					line[3 * x] = (TUint8)(row[x] >> 16);
					line[3 * x + 1] = (TUint8)(row[x] >> 8);
					line[3 * x + 2] = (TUint8)row[x];
					}
				hsys(SYS_write, fd, line, 3 * fw);
				}
			hsys(SYS_close, fd);
			}
		}
	else
		htest_note("framebuffer not enabled");
	hexit(htest_done());
	}

static void Name(DObject* aObj, char* aOut, TInt aMax);
extern void (*HostedFaultHook)(const TDesC8& aCategory, TInt aReason);
extern "C" void HostedBacktrace();		// nkern/linux/nkhost.cpp
static void FaultHook(const TDesC8& aCategory, TInt aReason)
	{
	TBuf8<32> cat(aCategory.Left(32));
	HostedBacktrace();		// the fault's caller chain (symbolise against the test binary's image)
	// start-up now runs well past the media drivers: a kernel fault before the probe is a regression
	HCHECK(EFalse, "no kernel fault before the probe (fault %d after %u exec calls)", aReason, HostedExecCalls);
	HCHECK(HostedExecCalls > 3000, "efile.exe made more than 3000 exec calls through EUSER (%u)", HostedExecCalls);
	DObjectCon& procs = *K::Containers[EProcess];
	TBool efile = EFalse;
	char n[128];
	for (TInt i = 0; i < procs.Count(); ++i)
		{
		Name(procs[i], n, sizeof n);
		if (strstr(n, "efile"))
			efile = ETrue;
		}
	HCHECK(efile, "efile.exe was created");
	const TRomEntry* se = (const TRomEntry*)Epoc::RomHeader().iSecondaryFile;
	const TRomImageHeader& sh = *(const TRomImageHeader*)se->iAddressLin;
	HCHECK(!memcmp((const TAny*)(sh.iDataBssLinearBase + 0x100), (const TAny*)(sh.iDataAddress + 0x100), 8) ||
	       HostedExecCalls > 3000, "efile.exe .data came from the ROM");
	hexit(htest_done());
	}

// PROBE_FD (project android-app, src/hosted/nucleus/nu_probe.h): the kernel's milestones as probe lines on the fd the
// nucleus wrote steps 1-7 to: "PROBE 7 boot ok ms=N", "PROBE 7 process info name=X ms=N", "PROBE 7 wserv ok ms=N"
static TInt ProbeFd = -2;		// -2 = not read yet, -1 = off
static void ProbeLine(const char* aCheck, const char* aStatus, const char* aName, TUint32 aMs)
	{
	if (ProbeFd == -2)
		{
		const char* v = hgetenv("PROBE_FD");
		ProbeFd = -1;
		if (v && *v)
			{
			ProbeFd = 0;
			for (const char* q = v; *q >= '0' && *q <= '9'; ++q)
				ProbeFd = ProbeFd * 10 + (*q - '0');		// decimal, as the nucleus reads it
			}
		}
	if (ProbeFd < 0)
		return;
	char l[160];
	TInt n = aName ? hsnprintf(l, sizeof l, "PROBE 7 %s %s name=%s ms=%u\n", aCheck, aStatus, aName, aMs)
	               : hsnprintf(l, sizeof l, "PROBE 7 %s %s ms=%u\n", aCheck, aStatus, aMs);
	hsys(SYS_write, ProbeFd, l, n > (TInt)sizeof l - 1 ? (TInt)sizeof l - 1 : n);
	}

// every process that started a thread (ended ones leave the container before the probe)
static TUint StartHook(TKernelEvent aEvent, TAny* a1, TAny*, TAny*)
	{
	if (aEvent == EEventStartThread && SeenCount < 96)
		{
		char n[128];
		Name(((DThread*)a1)->iOwningProcess, n, sizeof n);
		TInt l = Min((TInt)strlen(n), 31);
		n[l] = 0;
		for (TInt i = 0; i < SeenCount; ++i)
			if (!strcmp(Seen[i], n))
				return DKernelEventHandler::ERunNext;
		memcpy(Seen[SeenCount], n, l);
		Seen[SeenCount][l] = 0;
		SeenMs[SeenCount] = (TUint32)((hnow_ns() - T0) / 1000000);
		for (TInt i = 0; i < l; ++i)
			if (n[i] == ' ')
				n[i] = '_';				// probe values carry no spaces
		ProbeLine("process", "info", n, SeenMs[SeenCount]);
		if (HasPart(n, "EwSrv"))
			ProbeLine("wserv", "ok", NULL, SeenMs[SeenCount]);
		++SeenCount;
		}
	return DKernelEventHandler::ERunNext;
	}
// aPart in aName, ignoring ASCII case (the N95 names "EStart.exe", "FbServ.exe"; the 808 "estart.exe", "fbserv.exe")
static TBool HasPart(const char* aName, const char* aPart)
	{
	for (; *aName; ++aName)
		{
		TInt k = 0;
		while (aPart[k] && aName[k] && (aName[k] | 0x20) == (aPart[k] | 0x20))
			++k;
		if (!aPart[k])
			return ETrue;
		}
	return EFalse;
	}

static TBool WasSeen(const char* aPart)
	{
	for (TInt i = 0; i < SeenCount; ++i)
		if (HasPart(Seen[i], aPart))
			return ETrue;
	return EFalse;
	}


// ---- the local window (mlocal.cpp, docs/hosted-eka2/chunk-address-space.md). Bug 2026-11-12: every process's
// local chunks shared one window and were clamped to 16 MB; the 808 ran out at ~130 processes (STDLIBS-INIT -4).
extern TInt HostedLocalForceUnit;
extern TInt HostedLocalFreeUnit(TInt aUnits);
extern void LocalSwitch(DWin32Process* aProcess);
extern TUint32 HostedLocalDisplaced, HostedLocalCopies, HostedLocalSharedAddr, HostedLocalScanned;
extern TUint32 HostedLocalCostAt(TInt aStart, TInt aUnits), HostedLocalHotAt(TInt aStart, TInt aUnits);
extern TInt HostedLocalUnitsFor(DProcess* aA, DProcess* aB, TInt aUnits);

static DChunk* MakeLocal(DProcess* aProcess, TInt aMax, TInt aCommit)
	{
	SChunkCreateInfo c;
	c.iGlobal = EFalse;
	c.iAtt = 0;
	c.iForceFixed = EFalse;
	c.iOperations = SChunkCreateInfo::EAdjust;
	c.iRunAddress = 0;
	c.iType = EUserData;
	c.iMaxSize = aMax;
	c.iInitialBottom = 0;
	c.iInitialTop = aCommit;
	c.iPreallocated = 0;
	c.iOwner = aProcess;
	c.iMapAttr = 0;
	c.iClearByte = 0;
	DChunk* ch = NULL;
	TLinAddr run;
	return aProcess->NewChunk(ch, c, run) == KErrNone ? ch : NULL;
	}

static void LocalWindowTest()
	{
	// the boot's own local-window traffic up to the probe (before this test's chunks): displacements cost a remap at
	// process switches (2026-12-01: the placement rule change was measured with this)
	extern TUint32 HostedLocalMaps;
	htest_note("local window at the probe: %u displacements, %u maps, %u pages scanned, %u shared-address placements",
	           HostedLocalDisplaced, HostedLocalMaps, HostedLocalScanned, HostedLocalSharedAddr);
	DObjectCon& procs = *K::Containers[EProcess];
	DProcess* user[48];
	TInt n = 0;
	procs.Wait();
	for (TInt i = 0; i < procs.Count() && n < 48; ++i)
		{
		DProcess* p = (DProcess*)procs[i];
		if (p != K::TheKernelProcess && p->iExitType == EExitPending && !p->iThreadQ.IsEmpty() && p->Open() == KErrNone)
			user[n++] = p;
		}
	procs.Signal();
	HCHECK(n >= 2, "local window: %d user processes to test with", n);
	if (n < 2)
		return;
	NKern::ThreadEnterCS();
	DProcess* a = user[0];
	DProcess* b = user[1];
	DThread* ta = _LOFF(a->iThreadQ.First(), DThread, iProcessLink);
	DThread* tb = _LOFF(b->iThreadQ.First(), DThread, iProcessLink);
	// two processes' chunks at the same address, each with its own contents (4 MB maxima, 2 pages committed)
	TInt xu = HostedLocalUnitsFor(a, b, 64);		// the window is full by now: units other processes may share
	TUint32 hot0 = xu >= 0 ? HostedLocalHotAt(xu, 64) : 0, margin0 = xu >= 0 ? HostedLocalHotAt(xu + 1, 16) : 0,
	        beyond0 = xu >= 0 ? HostedLocalHotAt(xu + 17, 47) : 0;
	HostedLocalForceUnit = xu;
	DChunk* x = MakeLocal(a, 0x400000, 0x2000);
	DChunk* y = MakeLocal(b, 0x400000, 0x2000);
	HostedLocalForceUnit = -1;
	HCHECK(x && y && x->Base() == y->Base() && (TLinAddr)x->Base() >= 0x01000000 && (TLinAddr)x->Base() < 0x3f000000,
	       "local chunks of two processes at one address (%08x, %08x)", x ? x->Base() : 0, y ? y->Base() : 0);
	if (x && y)
		{
		TUint32 va = 0xa1a1a1a1, vb = 0xb2b2b2b2, ra = 0, rb = 0;
		TUint8* at = x->Base() + 0x1000;
		TInt w1 = Kern::ThreadRawWrite(ta, at, &va, 4, NULL), w2 = Kern::ThreadRawWrite(tb, at, &vb, 4, NULL);
		TInt r1 = Kern::ThreadRawRead(ta, at, &ra, 4), r2 = Kern::ThreadRawRead(tb, at, &rb, 4);
		HCHECK(!w1 && !w2 && !r1 && !r2 && ra == va && rb == vb, "each process reads back its own word (%x %x; %d %d %d %d)",
		       ra, rb, w1, w2, r1, r2);
		TUint32 d0 = HostedLocalDisplaced, s0 = HostedLocalScanned;
		NKern::Lock();
		LocalSwitch((DWin32Process*)b);
		NKern::Unlock();
		HCHECK(*(volatile TUint32*)at == vb && HostedLocalDisplaced > d0, "switching to the second maps its page there");
		// bug 2026-11-13: a switch-in tested every page of the chunk's maximum (1024 here; 13,000 for the 808 home
		// screen's heap, ~16% of the CPU on home page 2): only the displaced pages now
		HCHECK(HostedLocalScanned - s0 <= 2, "the switch-in walked %u pages (2 displaced, 1024 reserved)",
		       HostedLocalScanned - s0);
		ra = 0;
		HCHECK(Kern::ThreadRawRead(ta, at, &ra, 4) == KErrNone && ra == va, "the first one's word through its file meanwhile");
		NKern::Lock();
		LocalSwitch((DWin32Process*)a);
		NKern::Unlock();
		HCHECK(*(volatile TUint32*)at == va, "switching back maps the first one's page again");
		x->Adjust(0x1000);
		HCHECK(Kern::ThreadRawRead(ta, at, &ra, 4) == KErrBadDescriptor, "a decommitted page refuses a copy");
		HCHECK(Kern::ThreadRawRead(tb, at, &rb, 4) == KErrNone && rb == vb, "the other process's page is untouched");
		}
	// bug 2026-11-13 (placement): the units a chunk committed, plus a margin, count as hot for chunks placed later
	// on shared addresses (the 808 home screen's heap went over AknIconSrv's growing one: fewest pages mapped *then*)
	if (x && xu >= 0)
		{
		// each committed one unit: hot are that unit and 16 more (the margin's minimum), for both chunks
		TUint32 m = HostedLocalHotAt(xu + 1, 16), beyond = HostedLocalHotAt(xu + 17, 47);
		HCHECK(m == margin0 + 32 && beyond == beyond0 && HostedLocalCostAt(xu + 1, 16) >= 32 * 16,
		       "the 16 units above two chunks' committed pages are hot, none beyond: %u -> %u, %u -> %u", margin0, m,
		       beyond0, beyond);
		}
	if (x)
		x->Close(NULL);
	if (y)
		y->Close(NULL);
	if (xu >= 0)
		HCHECK(HostedLocalHotAt(xu, 64) == hot0, "closed chunks leave no heat behind (%u, before them %u)",
		       HostedLocalHotAt(xu, 64), hot0);
	// full maxima: two 34 MB heaps per process, more than the window holds without sharing addresses
	DChunk* big[96];
	TInt made = 0, failed = 0;
	for (TInt i = 0; i < n; ++i)
		for (TInt k = 0; k < 2; ++k)
			{
			DChunk* c = MakeLocal(user[i], 0x2200000, 0x1000);
			c ? (void)(big[made++] = c) : (void)++failed;
			}
	HCHECK(failed == 0 && (TUint64)made * 0x2200000 > (0x3f000000 - 0x01000000),
	       "%d local chunks of 34 MB (%u MB in all) created, %d failed", made, (TUint32)(((TUint64)made * 0x2200000) >> 20), failed);
	// regression 2026-11-28: placement on shared addresses split a process's free space (any position allowed); the
	// N8 Delight's widgetui (544 MB heap + 34 MB chunk) had no room left for 256 MB of its 992 MB window (state 117).
	// Now a placement that would leave less than half the window in one run goes to an edge: with the window full of
	// others' chunks, after 400 + 34 MB the largest free run still holds 256 MB and the chunk fits
	{
	extern void HostedLocalFree(DProcess* aProcess, TInt& aFree, TInt& aLargest);
	DProcess* p = user[n - 1];
	DChunk* h = MakeLocal(p, 0x19000000, 0x1000);
	DChunk* m = MakeLocal(p, 0x2200000, 0x1000);
	TInt fr = 0, lg = 0;
	HostedLocalFree(p, fr, lg);
	DChunk* q = MakeLocal(p, 0x10000000, 0x1000);
	HCHECK(h && m && lg >= 0x1000 && q, "a process's largest free run keeps 256 MB (%d of %d free units in it): "
	       "400 MB + 34 MB, then 256 MB fits (%d %d %d)", lg, fr, h != NULL, m != NULL, q != NULL);
	// [doubt] 2026-12-01: this check fails in about half the 808 boots (largest run 2465-3742 of 6954 free): the
	// half-window placement rule does not compose. A strict rule (never shorten the largest free run by more than the
	// chunk) fixed it but clustered every process's chunks at the same addresses: 7-3500x the switch remapping, half the
	// composed frames (uibench); reverted. A real trade-off until one address space per process (future.md): owner's call.
	if (q) q->Close(NULL);
	if (m) m->Close(NULL);
	if (h) h->Close(NULL);
	}
	for (TInt i = 0; i < made; ++i)
		big[i]->Close(NULL);
	NKern::ThreadLeaveCS();
	for (TInt i = 0; i < n; ++i)
		user[i]->Close(NULL);
	htest_note("local window: %u displacements, %u file copies, %u chunks on shared addresses", HostedLocalDisplaced,
	           HostedLocalCopies, HostedLocalSharedAddr);
	}


// ---- large DLL data swapped by mapping (bug 2026-11-13: libc's 64 KB .data/.bss copied out and in on every process
// switch, 13% of the CPU on the 808's home page 2). Checked in the unused bytes after .bss in the last page.
extern TUint32 HostedWsdMaps;
extern TBool HostedWsdLive(DWin32CodeSeg* aSeg, DWin32Process* aProcess);
static void WsdWindowTest(DWin32Process* aLive, DWin32Process* aOther);
static void WsdMapTest()
	{
	DObjectCon& procs = *K::Containers[EProcess];
	procs.Wait();
	DWin32Process* live = NULL;
	DWin32Process* other = NULL;
	SProcessDllDataBlock bl = {0, 0, 0, -1}, bo = {0, 0, 0, -1};
	for (TInt i = 0; i < procs.Count() && !other; ++i)
		{
		DWin32Process* p = (DWin32Process*)procs[i];
		for (TInt k = 0; k < p->iDllData.Count(); ++k)
			{
			SProcessDllDataBlock& d = p->iDllData[k];
			DWin32CodeSeg* s = d.iCodeSeg;
			if (d.iFd < 0 || ((s->iRealDataSize + s->iRealBssSize) & 0xfff) == 0 || !HostedWsdLive(s, p))
				continue;
			// a second process with the same DLL
			for (TInt j = 0; j < procs.Count() && !other; ++j)
				{
				DWin32Process* q = (DWin32Process*)procs[j];
				if (q == p)
					continue;
				TInt ix = q->iDllData.FindInUnsignedKeyOrder(d);
				if (ix >= 0)
					{
					live = p;
					other = q;
					bl = d;
					bo = q->iDllData[ix];
					}
				}
			if (other)
				break;
			}
		}
	if (!other)
		{
		procs.Signal();
		htest_note("WSD map test: no DLL with mapped data in two processes (skipped)");
		return;
		}
	DWin32CodeSeg* seg = bl.iCodeSeg;
	TInt slack = seg->iRealDataSize + seg->iRealBssSize;		// offset of the unused bytes in the file
	volatile TUint32* at = (volatile TUint32*)((seg->iDataDest + slack + 3) & ~3u);
	TInt off = (TLinAddr)at - (seg->iDataDest & ~0xfffu);
	volatile TUint32* vl = (volatile TUint32*)(((TLinAddr)bl.iDataCopy & ~0xfffu) + off);
	volatile TUint32* vo = (volatile TUint32*)(((TLinAddr)bo.iDataCopy & ~0xfffu) + off);
	HCHECK(HostedWsdMaps > 0, "large DLL data switched by mapping (%u maps)", HostedWsdMaps);
	TBool fits = ((TLinAddr)at & 0xfff) <= 0xffc;
	if (fits)
		{
		NKern::Lock();
		*vl = 0x11aa11aa;
		*vo = 0x22bb22bb;
		TUint32 r1 = *at;
		MM::DoProcessSwitch(other);
		TUint32 r2 = *at;
		*at = 0x33cc33cc;							// a write at the DLL's address while the other one is live
		TUint32 r3 = *vo;
		MM::DoProcessSwitch(live);
		TUint32 r4 = *at;
		*vl = *vo = 0;
		NKern::Unlock();
		HCHECK(r1 == 0x11aa11aa && r2 == 0x22bb22bb && r3 == 0x33cc33cc && r4 == 0x11aa11aa,
		       "DLL data (%d bytes): each process's file at the DLL's address after a switch (%x %x %x %x)", slack,
		       r1, r2, r3, r4);
		}
	WsdWindowTest(live, other);
	procs.Signal();
	}

// ---- the WSD window (N9 2026-12-03, "one mmap per DLL on every process switch": 1260 maps/s on a menu scroll, ~9% of
// the CPU in mmap2): all of a process's large DLL data is switched by one mapping, and IPC to a DLL of a process whose
// file the window no longer shows goes to its copy, even when the DLL's own last-live process is still that one
// (the other process does not have the DLL)
static void WsdWindowTest(DWin32Process* aLive, DWin32Process* aOther)
	{
	TInt nl = 0;
	for (TInt k = 0; k < aLive->iDllData.Count(); ++k)
		if (aLive->iDllData[k].iFd >= 0)
			++nl;
	// a DLL of aLive's in the window that another process with a window file does not have (the stale iLiveProcess
	// case): that process stands in for aOther when there is one (caller holds the process container)
	DWin32CodeSeg* only = NULL;
	DObjectCon& procs = *K::Containers[EProcess];
	for (TInt i = 0; i < procs.Count() && !only; ++i)
		{
		DWin32Process* q = (DWin32Process*)procs[i];
		TBool has = EFalse;				// a window DLL now (a file stays until the process ends)
		for (TInt k = 0; k < q->iDllData.Count() && !has; ++k)
			has = q->iDllData[k].iFd >= 0;
		if (q == aLive || !has)
			continue;
		for (TInt k = 0; k < aLive->iDllData.Count() && !only; ++k)
			if (aLive->iDllData[k].iFd >= 0 && q->iDllData.FindInUnsignedKeyOrder(aLive->iDllData[k]) < 0)
				{
				only = aLive->iDllData[k].iCodeSeg;
				aOther = q;
				}
		}
	NKern::Lock();
	TUint32 m0 = HostedWsdMaps;
	MM::DoProcessSwitch(aOther);
	TUint32 m1 = HostedWsdMaps;
	MM::DoProcessSwitch(aOther);					// already in place: nothing to map
	TUint32 m2 = HostedWsdMaps;
	TBool otherLive = only ? HostedWsdLive(only, aOther) : EFalse;
	TBool liveStale = only ? HostedWsdLive(only, aLive) : EFalse;
	TBool liveSaid = only ? only->iLiveProcess == aLive : EFalse;
	TInt wrong = 0, right = 0;					// every process's window DLLs: live only for the window's owner
	for (TInt i = 0; i < procs.Count(); ++i)
		{
		DWin32Process* r = (DWin32Process*)procs[i];
		for (TInt k = 0; k < r->iDllData.Count(); ++k)
			if (r->iDllData[k].iFd >= 0)
				{
				TBool l = HostedWsdLive(r->iDllData[k].iCodeSeg, r);
				wrong += l != (r == aOther);
				right += l;
				}
		}
	MM::DoProcessSwitch(aLive);
	TUint32 m3 = HostedWsdMaps;
	TBool liveBack = only ? HostedWsdLive(only, aLive) : ETrue;
	NKern::Unlock();
	HCHECK(!wrong && right > 0, "WSD window: only the window owner's DLL data is live (%d live, %d wrong)", right, wrong);
	HCHECK(m1 - m0 == 1 && m2 == m1 && m3 - m2 == 1, "WSD window: one map per switch for %d DLLs in the window "
	       "(maps %u, %u, %u)", nl, m1 - m0, m2 - m1, m3 - m2);
	if (only)
		HCHECK(!otherLive && !liveStale && liveSaid && liveBack, "WSD window: a DLL of one process only is not live "
		       "while another's file is in the window (%d, its iLiveProcess still the owner: %d), live again after "
		       "the switch back (%d)", liveStale, liveSaid, liveBack);
	else
		htest_note("WSD window: no process lacks a window DLL of the live one (staleness check skipped)");
	}

// ---- physical commits (bug 2026-11-12: Kern::ChunkCommitPhysical failed, KErrNotSupported; the 808's audio
// stand-in got no DSP window, the audio engine panicked, start-up waited on its tone with the animation shown)
static void PhysicalCommitTest()
	{
	NKern::ThreadEnterCS();
	TPhysAddr phys = 0;
	TInt r = Epoc::AllocPhysicalRam(0x4000, phys, 16);
	TChunkCreateInfo info;
	info.iType = TChunkCreateInfo::ESharedKernelMultiple;
	info.iMaxSize = 0x10000;
	info.iMapAttr = EMapAttrCachedMax;
	info.iOwnsMemory = EFalse;
	info.iDestroyedDfc = NULL;
	DChunk* ch = NULL;
	TLinAddr kaddr = 0;
	TUint32 attr;
	TInt rc = r == KErrNone ? Kern::ChunkCreate(info, ch, kaddr, attr) : r;
	TInt rp = rc == KErrNone ? Kern::ChunkCommitPhysical(ch, 0x4000, 0x4000, phys) : rc;
	HCHECK(rc == KErrNone && rp == KErrNone, "a chunk that does not own its memory: created %d, physical commit %d", rc, rp);
	if (rp == KErrNone)
		{
		volatile TUint32* viaPhys = (volatile TUint32*)HostedPhysicalToLinear(phys, 0x4000);
		volatile TUint32* viaChunk = (volatile TUint32*)(kaddr + 0x4000);
		viaPhys[5] = 0x5a5a1234;
		viaChunk[0x3ff] = 0x77665544;
		TLinAddr ka;
		TUint32 pa = 0;
		TInt ra = Kern::ChunkPhysicalAddress(ch, 0x4000, 0x1000, ka, attr, pa, NULL);
		HCHECK(viaChunk[5] == 0x5a5a1234 && viaPhys[0x3ff] == 0x77665544, "the chunk and the physical RAM are the same pages");
		HCHECK(ra == KErrNone && pa == phys, "the chunk reports the real physical address (%08x, %08x)", pa, phys);
		HCHECK(ch->Decommit(0x4000, 0x4000) == KErrNone && viaPhys[5] == 0x5a5a1234,
		       "decommit leaves the driver's memory alone");
		}
	if (ch)
		Kern::ChunkClose(ch);
	NKern::ThreadLeaveCS();
	}

#ifdef __aarch64__
// hosted-arm64: the translator's counters as XLAT lines (guest/xlat/xlat_engine.cpp HostedXlatReport)
void HostedXlatReport(TUint32 aMs);
static TUint32 XlatStatMs;
static TDfc* XlatStatDfc;
static NTimer* XlatStatTimer;
static void XlatStatFn(TAny*)
	{
	HostedXlatReport(NKern::TickCount() * NKern::TickPeriod() / 1000);
	XlatStatTimer->OneShot(XlatStatMs, ETrue);
	}
static void XlatStatTimerFn(TAny*)
	{
	XlatStatDfc->Enque();
	}
#endif
static TDfc* ProbeDfc;
static NTimer* ProbeTimer;
static void ProbeTimerFn(TAny*) { ProbeDfc->Enque(); }

struct SLocalStat { DProcess* iProcess; TUint32 iSwitchMaps, iScanned, iDisplaced; };	// mlocal.cpp
extern SLocalStat HostedLocalStats[16];

// ---- IPC latency sampler (htest --phone --env IPCSTAT=1): every 5 ms, the kernel's message pool (K::MsgInfo: 128-byte
// RMessageK slots) is read under the system lock; each message is followed from delivered (queued at the server) to
// accepted (the server works on it) to free (completed). Per server and function: messages seen, ms queued and ms
// served (sum, max). Messages shorter than one period are mostly missed: this finds the slow ones. Ctrl+P prints
// the worst, slowest total first (IPCSTAT lines), and starts a new window.
struct SIpcFn { TUint32 iThread, iFunction, iCount, iServer; };	// vectors.cpp
extern SIpcFn HostedIpcFn[1024];
extern TUint32 (*HostedSendTarget)(TInt aHandle);
// the server behind a session handle of the current thread (IPCFN lines)
static TUint32 SendTarget(TInt aHandle)
	{
	NKern::LockSystem();
	DSession* s = (DSession*)TheCurrentThread->ObjectFromHandle(aHandle, ESession);
	TUint32 r = s ? (TUint32)s->iServer : 0;
	NKern::UnlockSystem();
	return r;
	}
struct SIpcSlot { DSession* iSession; TInt iFunction; TUint32 iDeliv, iAcc, iLast; TUint8 iState; };
struct SIpcStat { DServer* iServer; TInt iFunction; TUint32 iCount, iQueuedMs, iServedMs, iMaxMs, iOpen; };
static const TInt KIpcSlots = 4096, KIpcStats = 512, KIpcPeriodMs = 5;
static SIpcSlot* IpcSlots;
static SIpcStat IpcStats[KIpcStats];
static TDfc* IpcDfc;
static NTimer* IpcTimer;

static SIpcStat* IpcStat(DServer* aServer, TInt aFunction)
	{
	for (TInt i = 0; i < KIpcStats; ++i)
		if (!IpcStats[i].iServer || (IpcStats[i].iServer == aServer && IpcStats[i].iFunction == aFunction))
			{
			IpcStats[i].iServer = aServer;
			IpcStats[i].iFunction = aFunction;
			return &IpcStats[i];
			}
	return NULL;
	}

static void IpcFinish(SIpcSlot& aSlot)
	{
	if (!aSlot.iState || !aSlot.iSession)
		return;
	SIpcStat* st = IpcStat(aSlot.iSession->iServer, aSlot.iFunction);
	if (st)
		{
		TUint32 q = aSlot.iAcc ? aSlot.iAcc - aSlot.iDeliv : aSlot.iLast - aSlot.iDeliv;
		TUint32 sv = aSlot.iAcc ? aSlot.iLast - aSlot.iAcc : 0;
		++st->iCount;
		st->iQueuedMs += q;
		st->iServedMs += sv;
		if (q + sv > st->iMaxMs)
			st->iMaxMs = q + sv;
		}
	aSlot.iState = 0;
	}

static void IpcSample(TAny*)
	{
	TUint32 now = (TUint32)(hnow_ns() / 1000000);
	NKern::LockSystem();
	TInt n = Min((TInt)(K::MsgInfo.iCurrSize / RMessageK::KMessageSize), KIpcSlots);
	for (TInt i = 0; i < n; ++i)
		{
		RMessageK* m = (RMessageK*)(K::MsgInfo.iBase + i * RMessageK::KMessageSize);
		SIpcSlot& sl = IpcSlots[i];
		TLinAddr nx = (TLinAddr)m->iServerLink.iNext;
		TUint8 state = !nx || nx == 2 ? 0 : (nx & 3) == 3 ? 2 : (nx & 3) == 0 ? 1 : 0;	// 1 delivered, 2 accepted
		if (state && sl.iState && (sl.iSession != m->iSession || sl.iFunction != m->iFunction || state < sl.iState))
			IpcFinish(sl);								// the slot holds another message now
		if (!state)
			{
			IpcFinish(sl);
			continue;
			}
		if (!sl.iState)
			{
			sl.iSession = m->iSession;
			sl.iFunction = m->iFunction;
			sl.iDeliv = now;
			sl.iAcc = 0;
			}
		if (state == 2 && !sl.iAcc)
			sl.iAcc = now;
		sl.iState = state;
		sl.iLast = now;
		}
	NKern::UnlockSystem();
	IpcTimer->Again(KIpcPeriodMs);
	}

static void IpcTimerFn(TAny*) { IpcDfc->Enque(); }

static void IpcReport()
	{
	if (!IpcSlots)
		return;
	TUint32 now = (TUint32)(hnow_ns() / 1000000);
	// messages still open count with their age so far (a request that never completes is the worst of all)
	NKern::LockSystem();
	for (TInt i = 0; i < KIpcSlots; ++i)
		if (IpcSlots[i].iState && IpcSlots[i].iSession)
			{
			SIpcStat* st = IpcStat(IpcSlots[i].iSession->iServer, IpcSlots[i].iFunction);
			if (st)
				{
				++st->iOpen;
				if (now - IpcSlots[i].iDeliv > st->iMaxMs)
					st->iMaxMs = now - IpcSlots[i].iDeliv;
				}
			}
	NKern::UnlockSystem();
	DObjectCon& servers = *K::Containers[EServer];
	servers.Wait();
	for (TInt k = 0; k < 40; ++k)
		{
		SIpcStat* best = NULL;
		for (TInt i = 0; i < KIpcStats && IpcStats[i].iServer; ++i)
			{
			SIpcStat& st = IpcStats[i];
			if (st.iCount + st.iOpen && (!best || st.iQueuedMs + st.iServedMs + st.iMaxMs * st.iOpen >
			                                      best->iQueuedMs + best->iServedMs + best->iMaxMs * best->iOpen))
				best = &st;
			}
		if (!best)
			break;
		char n[64] = "(gone)";
		for (TInt j = 0; j < servers.Count(); ++j)
			if (servers[j] == best->iServer)
				Name(best->iServer, n, sizeof n);
		htest_note("IPCSTAT %s fn %d: %u done (%u ms queued, %u ms served, avg %u ms), max %u ms, %u still open", n,
		           best->iFunction, best->iCount, best->iQueuedMs, best->iServedMs,
		           best->iCount ? (best->iQueuedMs + best->iServedMs) / best->iCount : 0, best->iMaxMs, best->iOpen);
		best->iCount = best->iOpen = 0;			// printed: out of the next picks
		best->iQueuedMs = best->iServedMs = best->iMaxMs = 0;
		}
	servers.Signal();
	memset(IpcStats, 0, sizeof IpcStats);
	// synchronous sends per thread and function since the last Ctrl+P, the most frequent first
	for (TInt k = 0; k < 30; ++k)
		{
		TInt b = -1;
		for (TInt i = 0; i < 1024; ++i)
			if (HostedIpcFn[i].iCount && (b < 0 || HostedIpcFn[i].iCount > HostedIpcFn[b].iCount))
				b = i;
		if (b < 0)
			break;
		char sn[48] = "?";
		DObjectCon& svs = *K::Containers[EServer];
		svs.Wait();
		for (TInt j = 0; j < svs.Count(); ++j)
			if ((TUint32)svs[j] == HostedIpcFn[b].iServer)
				Name(svs[j], sn, sizeof sn);
		svs.Signal();
		hprintf("IPCFN %08x fn %08x %u to %s\n", HostedIpcFn[b].iThread, HostedIpcFn[b].iFunction, HostedIpcFn[b].iCount, sn);
		HostedIpcFn[b].iCount = 0;
		}
	memset(HostedIpcFn, 0, sizeof HostedIpcFn);
	}

static TDfc* PhoneDiagDfc;
static NTimer* PhoneTimer;
extern volatile TUint32* HostedDisplayShm();
static void PhoneDiag(TAny*)
	{
	hprintf("PHONEDIAG begin\n");
	// htest --env PROFILE=1: the CPU samples since the previous Ctrl+P (the first one opens the window), reported
	// before anything is printed here (bug 2026-11-13: the trace dumps' own printing counted as the phone's CPU)
	extern TBool HostedProfileOn();
	extern void HostedProfileReport();
	extern void HostedProfileReset();
	if (HostedProfileOn())
		HostedProfileReport();
	// the null thread's time since the previous Ctrl+P: is the phone short of CPU?
	extern volatile TUint64 HostedIdleNs;
	static TUint64 Idle0, Wall0;
	TUint64 idle = HostedIdleNs, wall = hnow_ns();
	if (Wall0)
		htest_note("IDLE %u ms of %u ms", (TUint32)((idle - Idle0) / 1000000), (TUint32)((wall - Wall0) / 1000000));
	Idle0 = idle;
	Wall0 = wall;
	ServersReport();
	DObjectCon& threads = *K::Containers[EThread];
	threads.Wait();
	for (TInt i = 0; i < threads.Count(); ++i)
		{
		DThread* t = (DThread*)threads[i];
		if (t->iOwningProcess == K::TheKernelProcess || t->iExitType != EExitPending)
			continue;
		char n[96], w[64];
		Name(t, n, sizeof n);
		w[0] = 0;
		if (t->iWaitObj)
			Name((DObject*)t->iWaitObj, w, sizeof w);
		if (t->iNThread.iNState != NThreadBase::EReady)
			htest_note("thread %s: nstate %d wait %s", n, t->iNThread.iNState, w);
		else
			htest_note("READY %s: priority %d", n, t->iNThread.iPriority);
		}
	// every thread's nanothread (profsym names the profile's per-thread samples with these)
	for (TInt i = 0; i < threads.Count(); ++i)
		{
		DThread* t = (DThread*)threads[i];
		if (t->iExitType != EExitPending)
			continue;
		char n[96];
		Name(t, n, sizeof n);
		hprintf("THREADMAP %08x %s\n", (TUint32)&t->iNThread, n);
		}
	threads.Signal();
	// the local window since the previous Ctrl+P: per process, the mmaps and pages scanned when it switched in, and how
	// often its pages were displaced by another process
	DObjectCon& procs = *K::Containers[EProcess];
	procs.Wait();
	for (TInt i = 0; i < 16 && HostedLocalStats[i].iProcess; ++i)
		{
		SLocalStat& st = HostedLocalStats[i];
		char n[96] = "(gone)";
		for (TInt j = 0; j < procs.Count(); ++j)
			if (procs[j] == st.iProcess)
				Name(st.iProcess, n, sizeof n);
		htest_note("LOCALSTAT %s: %u switch-in maps, %u pages scanned, %u pages displaced", n, st.iSwitchMaps,
		           st.iScanned, st.iDisplaced);
		}
	procs.Signal();
	memset(HostedLocalStats, 0, sizeof HostedLocalStats);
	// DLL static data swapped on process switches since the previous Ctrl+P, the busiest first
	DCodeSeg::Wait();
	for (TInt k = 0; k < 12; ++k)
		{
		DWin32CodeSeg* best = NULL;
		for (SDblQueLink* l = DCodeSeg::GlobalList.First(); l != &DCodeSeg::GlobalList.iA; l = l->iNext)
			{
			DWin32CodeSeg* cs = (DWin32CodeSeg*)_LOFF(l, DCodeSeg, iLink);
			if (cs->iWsdSwaps && (!best || cs->iWsdSwaps > best->iWsdSwaps))
				best = cs;
			}
		if (!best)
			break;
		char n[64];
		TInt l = Min(best->iRootName.Length(), 63);
		for (TInt i = 0; i < l; ++i)
			n[i] = (char)best->iRootName[i];
		n[l] = 0;
		htest_note("WSDSTAT %s: %u swaps, %d bytes (%s)", n, best->iWsdSwaps, best->iRealDataSize + best->iRealBssSize,
		           best->iWsdMap ? "mapped" : "copied");
		best->iWsdSwaps = 0;
		}
	for (SDblQueLink* l = DCodeSeg::GlobalList.First(); l != &DCodeSeg::GlobalList.iA; l = l->iNext)
		((DWin32CodeSeg*)_LOFF(l, DCodeSeg, iLink))->iWsdSwaps = 0;
	DCodeSeg::Signal();
	IpcReport();
	extern void HostedGlTraceDump();
	HostedGlTraceDump();
	extern void HostedSchedTraceDump();
	HostedSchedTraceDump();
	// the next window starts now: samples taken while this diagnosis printed (its traces) are not the phone's
	if (HostedProfileOn())
		HostedProfileReset();
	hprintf("PHONEDIAG end\n");
	}

static void PhoneTimerFn(TAny*)
	{
	static TUint32 Seen;
	volatile TUint32* shm = HostedDisplayShm();
	if (shm && shm[0x80 / 4] != Seen)
		{
		Seen = shm[0x80 / 4];
		PhoneDiagDfc->Enque();
		}
	PhoneTimer->Again(500);
	}

static TInt ProbeEntry(TInt aReason)
	{
	if (aReason == KModuleEntryReasonExtensionInit0)
		return KErrNone;
	(new DKernelEventHandler(&StartHook, NULL))->Add();
#ifdef __aarch64__
	// the translator's counters every 10 s of run time (htest --env XLATSTAT_MS=hex to change, 0 = off); in phone mode every 60 s by default
	XlatStatMs = hgetenv("XLATSTAT_MS") ? hgetenv_hex("XLATSTAT_MS", 0) : hgetenv("PHONE") ? 60000 : 10000;
	if (XlatStatMs)
		{
		XlatStatDfc = new TDfc(&XlatStatFn, 0, K::DfcQ0, 1);
		XlatStatTimer = new NTimer(&XlatStatTimerFn, 0);
		XlatStatTimer->OneShot(XlatStatMs, ETrue);
		}
#endif
	if (hgetenv("PHONE"))
		{
		// htest --phone: the phone runs until the window closes; a diagnosis on request (Ctrl+P in the window:
		// shared word 0x80 bumped): the servers' unanswered messages and every waiting user thread
		PhoneDiagDfc = new TDfc(&PhoneDiag, 0, K::DfcQ0, 3);
		PhoneTimer = new NTimer(&PhoneTimerFn, 0);
		PhoneTimer->OneShot(500, ETrue);
		if (hgetenv("IPCSTAT"))
			{
			extern TUint32 HostedIpcExec;
			HostedIpcExec = hgetenv_hex("IPCEXEC", 0x4f);		// the 808's synchronous send (EXECTOP, DoSendReceive)
			HostedSendTarget = &SendTarget;
			IpcSlots = (SIpcSlot*)Kern::AllocZ(sizeof(SIpcSlot) * KIpcSlots);
			IpcDfc = new TDfc(&IpcSample, 0, K::DfcQ0, 2);
			IpcTimer = new NTimer(&IpcTimerFn, 0);
			if (IpcSlots && IpcDfc && IpcTimer)
				IpcTimer->OneShot(KIpcPeriodMs, ETrue);
			}
		return KErrNone;
		}
	ProbeDfc = new TDfc(&ProbeFn, 0, K::DfcQ0, 3);
	ProbeTimer = new NTimer(&ProbeTimerFn, 0);
	ProbeTimer->OneShot(hgetenv_hex("PROBE_MS", 0) ? hgetenv_hex("PROBE_MS", 0) : 15000, ETrue);	// htest --env PROBE_MS=hex
	return KErrNone;
	}

static const char* strstr_(const char* h, const char* n)
	{
	TInt l = strlen(n);
	for (; *h; ++h)
		if (!memcmp(h, n, l)) return h;
	return 0;
	}

int main(int, char**)
	{
	T0 = hnow_ns();
	ProbeLine("boot", "ok", NULL, 0);		// the kernel image runs (after the nucleus's PROBE 7 image)
	extern void HostedProfileStart();
	if (hgetenv_hex("PROFILE", 0))
		HostedProfileStart();
	SRomArgs a;
	if (!RomReadArgs(a))
		{
		htest_note("SKIP: no phone ROM given (htest --rom DEVICE)");
		hexit(77);
		}
	HCHECK(RomLoad(a), "core ROM loaded at %08x", a.iBase);
	extern TUint HostedRamBytes;
	if (a.iRamMb && a.iRamMb < 2048)
		HostedRamBytes = a.iRamMb << 20;		// the phone's RAM (profile board.ram_mb)
	htest_note("RAM %u MB", HostedRamBytes >> 20);
	LxInit();
#ifdef __arm__
	// the native engine traps the svc of EUSER's exec stubs (arm/vectors_cpu.cpp); the translator calls the kernel itself
	HCHECK(HostedExecTrapInit(a.iStubLo, a.iStubHi) == 0, "exec trap on EUSER's stubs %08x..%08x", a.iStubLo, a.iStubHi);
#endif
	extern TInt HostedBoardInit(const char* aBoardConfig, const char* aRofsImage);
	HCHECK(HostedBoardInit(a.iBoardConfig, a.iRofs[0] ? a.iRofs : NULL) == KErrNone, "hosted board: I/O area, board config, ROFS window %s", a.iRofs);
	extern TInt HostedBoardDrives(const char* aNvmem, const char* aNvmem2);
	HCHECK(HostedBoardDrives(a.iNvmem, a.iNvmem2) == KErrNone, "NVMemory drives C: %s, E: %s (private mappings)", a.iNvmem, a.iNvmem2);
	extern TInt HostedFbAttach(TInt aWidth, TInt aHeight);
	HCHECK(a.iFbWidth && HostedFbAttach(a.iFbWidth, a.iFbHeight) == KErrNone, "framebuffer %ux%u", a.iFbWidth, a.iFbHeight);
	hsys(SYS_prctl, 15 /* PR_SET_NAME */, "symbian");		// the process as Linux's top shows it
	if (hgetenv("PHONE") && !hgetenv("PHONE_NODISPLAY"))
		{
		// htest --phone: PHONE = the ivshmem BAR's sysfs file; the host window (tools/hosted/phone.py) maps it too
		extern TInt HostedDisplayStart(const char* aPath);
		HCHECK(HostedDisplayStart(hgetenv("PHONE")) == KErrNone, "the phone's screen in shared memory %s", hgetenv("PHONE"));
		}
	if (hgetenv("GLCHAN"))
		{
		// htest --gl: syborg-gl on the host GL server (the phones that compose on the GPU)
		extern TInt HostedGlAttach(const char* aPath);
		HCHECK(HostedGlAttach(hgetenv("GLCHAN")) == KErrNone, "syborg-gl on the host GL server (%s)", hgetenv("GLCHAN"));
		}
	if (a.iTouch)
		{
		extern TInt HostedPtrAttach();
		HCHECK(HostedPtrAttach() == KErrNone, "touch screen (syborg-pointer, the mouse in the phone window)");
		}
	extern TInt HostedKeybAttach();
	HCHECK(HostedKeybAttach() == KErrNone, "keyboard (syborg-keyboard, keys from the phone window)");
	extern TInt HostedSndAttach();
	HCHECK(HostedSndAttach() == KErrNone, "sound device (syborg-snd, no output)");
	extern TInt HostedLightAttach(const char* aBacklightDir);
	HCHECK(HostedLightAttach(NULL) == KErrNone, "light device (syborg-light: backlight %s)",
	       hgetenv("HOST_BACKLIGHT") ? hgetenv("HOST_BACKLIGHT") : "none, logged");
	extern TInt HostedHostBridgeAttach(const char* aSocket);
	HCHECK(HostedHostBridgeAttach(NULL) == KErrNone, "host bridge (syborg-hostbridge: daemon %s)",
	       hgetenv("HOST_BRIDGE_SOCKET") ? hgetenv("HOST_BRIDGE_SOCKET") : "none, KErrNotReady");
	extern TInt HostedModemAttach(const char* aConfig, const char* aReplies);
	HCHECK(HostedModemAttach(a.iBoardConfig, a.iReplies) == KErrNone, "fake modem (shared core), replies %s", a.iReplies);
	HostedUseTestVariant();
	htest_note("exec personality %u", a.iPersonality);
	HostedSetKernelConfig(a.iPersonality << 25);		// the device's user-side exec numbering
	HostedSetKernelConfig(EKernelConfigPlatSecDiagnostics);	// print every failed capability check
	HostedAddExtension(&ProbeEntry);
	HostedSetDebugMask(0, hgetenv_hex("KTRACE", (1u << KBOOT) | (1u << KPANIC)));
	extern TInt HostedTickSkip;
	HostedTickSkip = hgetenv_hex("TICK_SKIP", 1);
	HostedTraceExecs = hgetenv_hex("XTRACE", 0);	// htest --xtrace N: the first N exec calls (execnames.py)
	extern const char* HostedTraceExecsMatch;
	HostedTraceExecsMatch = hgetenv("XTRACE_THREAD");	// htest --env XTRACE_THREAD=FbServ: only those
	HostedFaultHook = &FaultHook;
	// htest --env PROBES=addr[:rN=V],...: code probes at ROM addresses (Thumb with bit 0 set); one-shot, or with a
	// register condition (hex value) armed until it matches (e.g. User::Panic with r1 = 0xb: a USER 11 panic)
	extern TInt HostedAddProbe(TUint32 aAddr);
	extern TInt HostedAddProbeIf(TUint32 aAddr, TInt aReg, TUint32 aValue);
	if (const char* pr = hgetenv("PROBES"))
		for (const char* q = pr; *q; )
			{
			TUint32 x = 0, v = 0;
			TInt reg = -1;
			while (*q && *q != ',' && *q != ':') { x = x * 16 + (*q <= '9' ? *q - '0' : (*q | 32) - 'a' + 10); ++q; }
			if (q[0] == ':' && q[1] == 'r')
				{
				q += 2;
				reg = 0;
				while (*q >= '0' && *q <= '9') reg = reg * 10 + (*q++ - '0');
				if (*q == '=') ++q;
				while (*q && *q != ',') { v = v * 16 + (*q <= '9' ? *q - '0' : (*q | 32) - 'a' + 10); ++q; }
				}
			if (*q == ',') ++q;
			if (x) reg >= 0 ? HostedAddProbeIf(x, reg, v) : HostedAddProbe(x);
			}
	// htest --env CAPTURE=addr[:nth],...: capture the inputs of a block's nth execution for replay on the PC
	// (nkern/linux/arm/lxprobe.cpp, tools/xlat/capture.py; hosted-arm64 P2, plan 8.2)
	extern TInt HostedAddCapture(TUint32 aAddr, TUint32 aNth);
	if (const char* cp = hgetenv("CAPTURE"))
		for (const char* q = cp; *q; )
			{
			TUint32 x = 0, nth = 1;
			while (*q && *q != ',' && *q != ':') { x = x * 16 + (*q <= '9' ? *q - '0' : (*q | 32) - 'a' + 10); ++q; }
			if (*q == ':')
				{
				++q;
				nth = 0;
				while (*q >= '0' && *q <= '9') nth = nth * 10 + (*q++ - '0');
				}
			if (*q == ',') ++q;
			if (x) HostedAddCapture(x, nth);
			}
	HostedBootEpoc(a.iBase);
	return htest_done();
	}

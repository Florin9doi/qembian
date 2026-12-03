// Hosted EKA2 port of memmodel/emul/win32/mutils.cpp (EPL v1.0, Nokia; header above): class names kept,
// Win32 virtual memory calls through lxwin32.h (mmap/mprotect). Other changes are marked "hosted:".
// Copyright (c) 1994-2009 Nokia Corporation and/or its subsidiary(-ies).
// All rights reserved.
// This component and the accompanying materials are made available
// under the terms of the License "Eclipse Public License v1.0"
// which accompanies this distribution, and is available
// at the URL "http://www.eclipse.org/legal/epl-v10.html".
//
// Initial Contributors:
// Nokia Corporation - initial contribution.
//
// Contributors:
//
// Description:
// e32\memmodel\emul\win32\mutils.cpp
// 
//

#include "memmodel.h"
#include "lxwin32.h"
#include <kernel/cache.h>
void MM::Panic(MM::TMemModelPanic aPanic)
	{
	Kern::Fault("MemModel", aPanic);
	}

TInt M::PageSizeInBytes()
	{
	return MM::RamPageSize;
	}

TBool M::IsRomAddress(const TAny* )
	{
	return EFalse;
	}

TUint32 MM::RoundToPageSize(TUint32 aSize)
	{
	TUint32 m=MM::RamPageSize-1;
	return (aSize+m)&~m;
	}

EXPORT_C TUint32 Kern::RoundToPageSize(TUint32 aSize)
	{
	return MM::RoundToPageSize(aSize);
	}

EXPORT_C TUint32 Kern::RoundToChunkSize(TUint32 aSize)
	{
	return MM::RoundToChunkSize(aSize);
	}

volatile TUint32 HostedExeDataSwitches;	// count of EXE data switches (tests check the path ran)

void MM::Init1()
	{
	if (hgetenv_hex("DATAEXEC", 0))
		HostedUserDataProt = PROT_READ | PROT_WRITE | PROT_EXEC;
	TheScheduler.SetProcessHandler((TLinAddr)DoProcessSwitch);
	}
void MM::Wait()
	{
	Kern::MutexWait(*RamAllocatorMutex);
	if (RamAllocatorMutex->iHoldCount==1)
		{
		InitialFreeMemory=FreeMemory;
		AllocFailed=EFalse;
		}
	}

TInt MM::Commit(TLinAddr aBase, TInt aSize, TInt aClearByte, TBool aExecute)
//
// Get win32 to commit the pages.
// We know they are not already committed - this is guaranteed by the caller so we can update the memory info easily
//
	{
	__ASSERT_MUTEX(RamAllocatorMutex);

	if (aSize==0)
		return KErrNone;

	if (MM::FreeMemory+MM::CacheMemory >= aSize)
		{
		__LOCK_HOST;
		DWORD protect = aExecute ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
		if (VirtualAlloc(LPVOID(aBase), aSize, MEM_COMMIT, protect))
			{
			TInt reclaimed = aSize - MM::FreeMemory;
			if(reclaimed<=0)
				MM::FreeMemory -= aSize;
			else
				{
				// some cache memory was needed for this commit...
				MM::FreeMemory = 0;
				MM::CacheMemory -= reclaimed;
				MM::ReclaimedCacheMemory += reclaimed;
				}
			MM::CheckMemoryCounters();

			// Clear memory to value determined by chunk member
			memset(reinterpret_cast<void*>(aBase), aClearByte, aSize);

			return KErrNone;
			}
		}
	MM::AllocFailed = ETrue;
	return KErrNoMemory;
	}

TInt MM::Decommit(TLinAddr aBase, TInt aSize)
//
// Get win32 to decommit the pages.
// The pages may or may not be committed: we need to find out which ones are so that the memory info is updated correctly
//
	{
	__ASSERT_MUTEX(RamAllocatorMutex);

	TInt freed = 0;
	TInt remain = aSize;
	TLinAddr base = aBase;
	__LOCK_HOST;
	while (remain > 0)
		{
		MEMORY_BASIC_INFORMATION info;
		VirtualQuery(LPVOID(base), &info, sizeof(info));
		TInt size = Min(remain, info.RegionSize);
		if (info.State == MEM_COMMIT)
			freed += size;

#ifdef BTRACE_CHUNKS
		BTraceContext12(BTrace::EChunks,BTrace::EChunkMemoryDeallocated,NULL,base,size);
#endif

		base += info.RegionSize;
		remain -= info.RegionSize;
		}
	VirtualFree(LPVOID(aBase), aSize, MEM_DECOMMIT);
	MM::FreeMemory += freed;
	__KTRACE_OPT(KMEMTRACE, {Kern::Printf("MT:A %d %x %x %O",NTickCount(),NULL,aSize,NULL);});

	return freed;
	}

void MM::CheckMemoryCounters()
	{
	__NK_ASSERT_ALWAYS(MM::CacheMemory>=0);
	__NK_ASSERT_ALWAYS(MM::ReclaimedCacheMemory>=0);
	__NK_ASSERT_ALWAYS(MM::FreeMemory+MM::CacheMemory>=0);
	}

void MM::Signal()
	{
	if (RamAllocatorMutex->iHoldCount>1)
		{
		Kern::MutexSignal(*RamAllocatorMutex);
		return;
		}
	TInt initial=InitialFreeMemory;
	TBool failed=AllocFailed;
	TInt final=FreeMemory;
	Kern::MutexSignal(*RamAllocatorMutex);
	K::CheckFreeMemoryLevel(initial,final,failed);
	}

extern TBool HostedWsdTraced(DCodeSeg* aSeg);	// mprocess.cpp: WSD_TRACE
TUint32 HostedWsdMaps, HostedWsdCopied;		// GLSTAT: DLL data switched by mapping, bytes copied
static volatile TUint32 HostedAsLocal[2];		// AS_SEQ, AS_PID until the GL channel is attached (hgl.cpp)
volatile TUint32* HostedAsWords = HostedAsLocal;

// ---- the WSD window (KWsdWinBase, memmodel.h): every large DLL data area lives there, and each process keeps all of
// its own in one sparse file (DWin32Process::iWsdFd). The window maps one process's file at a time; a switch to
// another process with large DLL data maps its file over the window: one mmap per switch, whatever the number of
// DLLs (N9 2026-12-03, menu scroll: 1260 per-DLL maps/s for 1447 switches/s, libc + libEGL + libm + libpthread +
// ...: ~9% of the CPU in mmap2). Kernel locked for all of it.
static DWin32Process* WsdWinLive;		// whose file the window shows (NULL: none, or stale)
static TLinAddr WsdWinTop = KWsdWinBase;	// end of the highest data area ever placed in the window
static TLinAddr WsdWinMapped;			// end of WsdWinLive's mapping

static void WsdWinMap(DWin32Process* aProc, TLinAddr aFrom)
	{
	TAny* m = hmmap((TAny*)aFrom, WsdWinTop - aFrom, KUserDataProt, MAP_SHARED | MAP_FIXED, aProc->iWsdFd,
	                aFrom - KWsdWinBase);
	__NK_ASSERT_ALWAYS((TLinAddr)m == aFrom);
	WsdWinMapped = WsdWinTop;
	++HostedWsdMaps;
	}

// a data area placed up to aEnd (mcodeseg.cpp RegionAlloc): the live file is mapped there too, as on a switch-in
void HostedWsdWinGrow(TLinAddr aEnd)
	{
	__NK_ASSERT_LOCKED;
	if (aEnd <= WsdWinTop)
		return;
	WsdWinTop = aEnd;
	if (WsdWinLive)
		WsdWinMap(WsdWinLive, WsdWinMapped);
	}

// aProcess's file is closing (process end): the window no longer shows a live file (the next switch-in maps one)
void HostedWsdWinDropped(DWin32Process* aProcess)
	{
	__NK_ASSERT_LOCKED;
	if (WsdWinLive == aProcess)
		WsdWinLive = NULL;
	}

// is aSeg's data at its address aProcess's (IPC and tests)? The window's DLLs: the window shows aProcess's file
TBool HostedWsdLive(DWin32CodeSeg* aSeg, DWin32Process* aProcess)
	{
	return aSeg->iWsdMap ? WsdWinLive == aProcess && aProcess->iWsdFd >= 0 : aSeg->iLiveProcess == aProcess;
	}

void MM::DoProcessSwitch(TAny* aAddressSpace)
// Kernel locked on entry and exit
	{
	__NK_ASSERT_LOCKED;
	
	if (!aAddressSpace)
		return;
	
	DWin32Process* proc = (DWin32Process*)aAddressSpace;

	if (proc == K::TheKernelProcess) return;
	// hosted: the GL server reads the requester's memory directly while this process is in place (syborg_glchan.h
	// AS_SEQ/AS_PID, a seqlock: odd during the switch). HostedAsWords points into the GL channel once it is attached.
	volatile TUint32* asw = HostedAsWords;
	__atomic_store_n(&asw[0], asw[0] + 1, __ATOMIC_SEQ_CST);

	ExeDataSwitch(proc);
	LocalSwitch(proc);				// hosted: its local chunks displaced by another process's (mlocal.cpp)

	int count = proc->iDllData.Count();
	for (int ii=0; ii<count; ii++)
		{
		SProcessDllDataBlock& procData = proc->iDllData[ii];
		DWin32CodeSeg* codeSeg = procData.iCodeSeg;
		if (!codeSeg)
			continue;
		DWin32Process*& liveProc = codeSeg->iLiveProcess;
		if (procData.iFd >= 0)
			{
			// hosted, large DLL data: the window shows this process's file (its kernel views are the same pages:
			// nothing to copy out); mapped once for all of its DLLs. Not populated: MAP_POPULATE made each map cost
			// more than copying 64 KB out and in under TCG (808 home page 2: 18.7% in hmmap vs 13% copying)
			if (WsdWinLive != proc)
				{
				WsdWinMap(proc, KWsdWinBase);
				WsdWinLive = proc;
				}
			if (liveProc != proc)
				++codeSeg->iWsdSwaps;
			liveProc = proc;
			continue;
			}
		if (liveProc == proc)
			continue;			// no change in live mapping
		if (liveProc)
			{
			// copy out old process data
			TInt liveIx = liveProc->iDllData.FindInUnsignedKeyOrder(procData);
			__ASSERT_ALWAYS(liveIx >= 0,MM::Panic(MM::EWsdDllNotInProcess));
			SProcessDllDataBlock& oldProcData = liveProc->iDllData[liveIx];
			memcpy(oldProcData.iDataCopy, (const TAny*)codeSeg->iDataDest, codeSeg->iRealDataSize);
			memcpy(oldProcData.iBssCopy, (const TAny*)codeSeg->iBssDest, codeSeg->iRealBssSize);
			}
		// copy new data in
		if (HostedWsdTraced(codeSeg))
			Kern::Printf("WSD switch %C: %O -> %O, live words %08x %08x, incoming %08x %08x", codeSeg, liveProc, proc,
						 ((TUint32*)codeSeg->iDataDest)[0], codeSeg->iRealDataSize > 0x10 ? ((TUint32*)codeSeg->iDataDest)[4] : 0,
						 ((TUint32*)procData.iDataCopy)[0],
						 codeSeg->iRealDataSize > 0x10 ? ((TUint32*)procData.iDataCopy)[4] : 0);
		HostedWsdCopied += 2 * (codeSeg->iRealDataSize + codeSeg->iRealBssSize);
		++codeSeg->iWsdSwaps;
		memcpy((TAny*)codeSeg->iDataDest, procData.iDataCopy, codeSeg->iRealDataSize);
		memcpy((TAny*)codeSeg->iBssDest, procData.iBssCopy, codeSeg->iRealBssSize);
		liveProc = proc;
		}
	__atomic_store_n(&asw[1], proc->iId, __ATOMIC_SEQ_CST);
	__atomic_store_n(&asw[0], asw[0] + 1, __ATOMIC_SEQ_CST);	// even: in place
	}

// ---- hosted: EXE .data/.bss (a fixed run address shared by every EXE) ----
// One live window at the EXE data run address holds the running process's .data/.bss; each process keeps
// its own copy in its memory file (iExeDataAlias). A process switch saves the window into the old owner's
// copy and loads the new one's (a few KB: far cheaper than remapping, which flushed the translated code under
// TCG on every switch: ~10% of the CPU). The window is mapped once, grown when a bigger area is needed.
// IPC to a process's EXE data goes to the live window or to its copy, with the kernel locked (no switch in
// between), as DLL static data.
static DWin32Process* LiveExeProcess;	// whose data is in the live window
static TLinAddr LiveExeBase;			// the window (the EXE data run address, 0x00400000)
static TInt LiveExeMapped;				// bytes mapped read/write there
static TInt LiveExeShared;				// bytes of the window mapped from a process's own file (0: anonymous)
volatile TUint32 HostedExeDataMaps;		// switches that mapped instead of copying
volatile TUint64 HostedExeDataCopied;	// bytes copied by EXE data switches

// large EXE data (re3: megabytes) is mapped from the process's own file at the window, as large DLL data
// (KWsdMapMin): a switch is one mmap instead of copying the whole area out and in. 2026-11-28: re3 on the
// Pixel 3a spent 74% of its thread in memcpy; each GL request lets another process run. EXEMAPMIN (hex bytes)
// overrides the size from which an EXE's data is mapped (tests: 0 maps every EXE's)
static TInt ExeMapMin()
	{
	static TInt min = -1;
	if (min < 0)
		min = (TInt)hgetenv_hex("EXEMAPMIN", KWsdMapMin);
	return min;
	}

static TBool LiveExeWindow(TLinAddr aBase, TInt aSize)
	{
	if (LiveExeMapped && aBase != LiveExeBase)
		return EFalse;					// every N95 EXE has its data at 0x00400000
	if (aSize <= LiveExeMapped)
		return ETrue;
	TInt size = (aSize + 0xffff) & ~0xffff;
	TAny* m = hmmap((TAny*)(aBase + LiveExeMapped), size - LiveExeMapped, KUserDataProt,
	                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	if ((TLinAddr)m != aBase + LiveExeMapped)
		return EFalse;
	LiveExeBase = aBase;
	LiveExeMapped = size;
	return ETrue;
	}

void MM::ExeDataSwitch(DWin32Process* aProcess)
// Kernel locked (or the process is being created/destroyed under the system lock)
	{
	if (aProcess->iExeDataFd < 0 || aProcess == LiveExeProcess)
		return;
	__NK_ASSERT_ALWAYS(LiveExeWindow(aProcess->iExeDataBase, aProcess->iExeDataSize));
	// the old owner's data: already in its file when the window was mapped from it, else copied back
	if (LiveExeProcess && !LiveExeShared)
		{
		memcpy((TAny*)LiveExeProcess->iExeDataAlias, (const TAny*)LiveExeBase, LiveExeProcess->iExeDataSize);
		HostedExeDataCopied += LiveExeProcess->iExeDataSize;
		}
	if (aProcess->iExeDataSize >= ExeMapMin())
		{
		TAny* m = hmmap((TAny*)LiveExeBase, aProcess->iExeDataSize, KUserDataProt, MAP_SHARED | MAP_FIXED,
		                aProcess->iExeDataFd, 0);
		__NK_ASSERT_ALWAYS((TLinAddr)m == LiveExeBase);
		LiveExeShared = Max(LiveExeShared, aProcess->iExeDataSize);	// what must turn anonymous again later
		++HostedExeDataMaps;
		}
	else
		{
		if (LiveExeShared)
			{
			// a file's pages are still there: anonymous memory again before a copy lands on them (it would
			// write into that process's data)
			TAny* m = hmmap((TAny*)LiveExeBase, LiveExeShared, KUserDataProt,
			                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
			__NK_ASSERT_ALWAYS((TLinAddr)m == LiveExeBase);
			LiveExeShared = 0;
			}
		memcpy((TAny*)LiveExeBase, (const TAny*)aProcess->iExeDataAlias, aProcess->iExeDataSize);
		HostedExeDataCopied += aProcess->iExeDataSize;
		}
	++HostedExeDataSwitches;
	LiveExeProcess = aProcess;
	}

void MM::ExeDataRelease(DWin32Process* aProcess)
	{
	if (aProcess->iExeDataFd < 0)
		return;
	NKern::Lock();
	if (LiveExeProcess == aProcess)
		LiveExeProcess = NULL;			// the window's content is dropped with it
	NKern::Unlock();
	hmunmap((TAny*)aProcess->iExeDataAlias, aProcess->iExeDataSize);
	hsys(SYS_close, aProcess->iExeDataFd);
	aProcess->iExeDataFd = -1;
	}

TAny* MM::CurrentAddress(DThread* aThread, const TAny* aPtr, TInt aSize, TBool aWrite, TBool& aLocked)
	{
	// a process's EXE data: the live window while it is the live one, else its copy; kernel locked until
	// the caller has copied (the owner of the window can only change at a process switch)
	DWin32Process* proc = (DWin32Process*)aThread->iOwningProcess;
	TLinAddr p = (TLinAddr)aPtr;
	if (proc->iExeDataFd >= 0 && p - proc->iExeDataBase < (TUint32)proc->iExeDataSize)
		{
		if (aSize < 0 || p + aSize > proc->iExeDataBase + proc->iExeDataSize)
			{
			aLocked = EFalse;
			return NULL;
			}
		NKern::Lock();
		aLocked = ETrue;
		return proc == LiveExeProcess ? (TAny*)p : (TAny*)(proc->iExeDataAlias + (p - proc->iExeDataBase));
		}
	return DllDataAddress(aThread, aPtr, aSize, aWrite, aLocked);
	}

TAny* MM::DllDataAddress(DThread* aThread, const TAny* aPtr, TInt aSize, TBool /*aWrite*/, TBool& aLocked)
// Enter and leave with system locked
// Kernel unlocked on entry
// Kernel may be locked on exit, iff aPtr is in DLL WSD.
// this is because the returned address is only valid until the
// target process DLL WSD changes live status, which can happen 
// independently when another thread runs.
// Lock status signaled in aLocked.
// Why? This allows the optimisation that WSD is only copied on
// process switch when necessary. The gain from that optimisation is
// expected to be much higher than the cost of leaving the kernel locked
// during (rare) IPC to DLL WSD
	{
	DWin32Process* proc = (DWin32Process*)aThread->iOwningProcess;
	// Is the address in DLL static data?
	NKern::Lock();
		
	TInt count = proc->iDllData.Count();
	TLinAddr p = (TLinAddr)aPtr;
	TLinAddr base = 0;
	TInt size = 0;
	TBool data = EFalse;
	aLocked = EFalse;
	for (TInt ii=0; ii<count; ii++)
		{
		const SProcessDllDataBlock& procData = proc->iDllData[ii];
		DWin32CodeSeg* codeSeg = procData.iCodeSeg;
		if (codeSeg->iDataDest <= p && p < codeSeg->iDataDest + codeSeg->iRealDataSize)
			{
			base = codeSeg->iDataDest;
			size = codeSeg->iRealDataSize;
			data = ETrue;
			}
		else if (codeSeg->iBssDest <= p && p < codeSeg->iBssDest + codeSeg->iRealBssSize)
			{
			base = codeSeg->iBssDest;
			size = codeSeg->iRealBssSize;
			}
		if (base)
			{
			// This is a DLL static address, check range validity
			if (p + aSize > base + size)
				{
				NKern::Unlock();
				return NULL;
				}
			
			if (HostedWsdLive(codeSeg, proc))
				{
				// If the target process is live, don't remap
				NKern::Unlock();
				return (TAny*)aPtr;
				}
			else
				{
				aLocked = ETrue;
				TLinAddr procBase = (TLinAddr)(data ? procData.iDataCopy : procData.iBssCopy);
				TLinAddr remapped = procBase + (p - base);
				return (TAny*) remapped;
				}
			}
		}
	NKern::Unlock();
	// No, the address does not need to be remapped
	return (TAny*)aPtr;
	}

void M::BTracePrime(TUint aCategory)
	{
	(void)aCategory;
#ifdef BTRACE_KERNEL_MEMORY
	// Must check for -1 as that is the default value of aCategory for
	// BTrace::Prime() which is intended to prime all categories that are 
	// currently enabled via a single invocation of BTrace::Prime().
	if(aCategory==BTrace::EKernelMemory || (TInt)aCategory == -1)
		{
		BTrace4(BTrace::EKernelMemory,BTrace::EKernelMemoryInitialFree,TheSuperPage().iTotalRamSize);
		BTrace4(BTrace::EKernelMemory,BTrace::EKernelMemoryCurrentFree,Kern::FreeRamInBytes());
		}
#endif
	}

/** 
Restart the system. 
On hardware targets this calls the Restart Vector in the ROM Header.
Note, aMode is set to zero when this function is used by Kern::Fault()

@param aMode Argument passed to the restart routine. The meaning of this value
depends on the bootstrap implementation. 		
*/
EXPORT_C void Kern::Restart(TInt)
	{
	hexit(0);		// hosted: the whole system is this process
	}

EXPORT_C TInt TInternalRamDrive::MaxSize()
	{
	return PP::RamDriveMaxSize;
	}

void M::FsRegisterThread()
	{
	}

void P::SetSuperPageSignature()
	{
	TUint32* sig = TheSuperPage().iSignature;
	sig[0] = 0xb504f333;
	sig[1] = 0xf9de6484;
	}

TBool P::CheckSuperPageSignature()
	{
	const TUint32* sig = TheSuperPage().iSignature;
	return ( sig[0]==0xb504f333 && sig[1]==0xf9de6484 );
	}

// Dummy implementation of kernel pin APIs

class TVirtualPinObject
	{	
	};

TInt M::CreateVirtualPinObject(TVirtualPinObject*& aPinObject)
	{
	aPinObject = new TVirtualPinObject;
	return aPinObject != NULL ? KErrNone : KErrNoMemory;
	}

TInt M::PinVirtualMemory(TVirtualPinObject* aPinObject, TLinAddr, TUint, DThread*)
	{
	__ASSERT_DEBUG(aPinObject, K::Fault(K::EVirtualPinObjectBad));
	(void)aPinObject;
	return KErrNone;
	}

TInt M::CreateAndPinVirtualMemory(TVirtualPinObject*& aPinObject, TLinAddr, TUint)
	{
	aPinObject = 0;
	return KErrNone;
	}

void M::UnpinVirtualMemory(TVirtualPinObject* aPinObject)
	{
	__ASSERT_DEBUG(aPinObject, K::Fault(K::EVirtualPinObjectBad));
	(void)aPinObject;
	}

void M::DestroyVirtualPinObject(TVirtualPinObject*& aPinObject)
	{
	TVirtualPinObject* object = (TVirtualPinObject*)__e32_atomic_swp_ord_ptr(&aPinObject, 0);
	if (object)
		Kern::AsyncFree(object);
	}


class TPhysicalPinObject
	{	
	};

TInt M::CreatePhysicalPinObject(TPhysicalPinObject*& aPinObject)
	{
	aPinObject = new TPhysicalPinObject;
	return aPinObject != NULL ? KErrNone : KErrNoMemory;
	}

TInt M::PinPhysicalMemory(TPhysicalPinObject* aPinObject, TLinAddr, TUint, TBool, TPhysAddr&, TPhysAddr*, TUint32&, TUint&, DThread*)
	{
	__ASSERT_DEBUG(aPinObject, K::Fault(K::EPhysicalPinObjectBad));
	(void)aPinObject;
	return KErrNone;
	}

void M::UnpinPhysicalMemory(TPhysicalPinObject* aPinObject)
	{
	__ASSERT_DEBUG(aPinObject, K::Fault(K::EPhysicalPinObjectBad));
	(void)aPinObject;
	}

void M::DestroyPhysicalPinObject(TPhysicalPinObject*& aPinObject)
	{
	TPhysicalPinObject* object = (TPhysicalPinObject*)__e32_atomic_swp_ord_ptr(&aPinObject, 0);
	if (object)
		Kern::AsyncFree(object);
	}

//
// Kernel map and pin (Not supported on the emulator).
//

TInt M::CreateKernelMapObject(TKernelMapObject*&, TUint)
	{
	return KErrNotSupported;
	}


TInt M::MapAndPinMemory(TKernelMapObject*, DThread*, TLinAddr, TUint, TUint, TLinAddr&, TPhysAddr*)
	{
	return KErrNotSupported;
	}


void M::UnmapAndUnpinMemory(TKernelMapObject*)
	{
	}


void M::DestroyKernelMapObject(TKernelMapObject*&)
	{
	}


// Misc DPagingDevice methods

EXPORT_C NFastMutex* DPagingDevice::NotificationLock()
	{
	// use the system lock
	return &TheScheduler.iLock;
	}

EXPORT_C void DPagingDevice::NotifyIdle()
	{
	// Not used on this memory model
	}

EXPORT_C void DPagingDevice::NotifyBusy()
	{
	// Not used on this memory model
	}

EXPORT_C TInt Cache::SyncPhysicalMemoryBeforeDmaWrite(TPhysAddr* , TUint , TUint , TUint , TUint32 )
	{
	CHECK_PRECONDITIONS(MASK_THREAD_STANDARD,"Cache::SyncPhysicalMemoryBeforeDmaWrite");
	return KErrNotSupported;
	}

EXPORT_C TInt Cache::SyncPhysicalMemoryBeforeDmaRead(TPhysAddr* , TUint , TUint , TUint , TUint32 )
	{
	CHECK_PRECONDITIONS(MASK_THREAD_STANDARD,"Cache::SyncPhysicalMemoryBeforeDmaRead");
	return KErrNotSupported;
	}
EXPORT_C TInt Cache::SyncPhysicalMemoryAfterDmaRead(TPhysAddr* , TUint , TUint , TUint , TUint32 )
	{
	CHECK_PRECONDITIONS(MASK_THREAD_STANDARD,"Cache::SyncPhysicalMemoryAfterDmaRead");
	return KErrNotSupported;
	}

// No demand paging on the hosted kernel: a DDemandPagingLock never holds memory. GCC emits the class's inline
// destructor (hence a reference to Free) in klib/dbase.cpp; clang did not (hosted-arm64 P3a, the a64 kernel layer).
EXPORT_C void DDemandPagingLock::Free()
	{
	}

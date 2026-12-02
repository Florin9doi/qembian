// Hosted EKA2: process-local chunks (heaps and other non-global user chunks) in a local window, as the multiple
// memory model's local section: every process may use the whole window [KLocalWindowLo, KLocalWindowHi), so
// local chunks of different processes may have the same addresses, and each chunk keeps its full maximum.
// Design: docs/hosted-eka2/chunk-address-space.md. Original work for qembian.
//
// All Symbian processes are one Linux process here, so only one set of pages can be mapped at an address.
//  - Reservation is logical: a process's allocator (64 KB units). A new chunk gets addresses no other process
//    uses while the window has room for that, else addresses another process uses as well.
//  - A process's committed pages live in its sparse memory file, at offset (address - KLocalWindowLo).
//    A committed run is mapped at its address and stays mapped until another process's chunk needs that address
//    (it is then "displaced": DWin32Chunk::iLocalMapped false). A process switch maps the incoming process's
//    displaced chunks again, so most switches cost nothing (addresses rarely collide).
//  - The kernel reaches the local memory of a process other than the current thread's with pread/pwrite on that
//    process's file (LocalCopy), never through the shared addresses.
//  - Uncommitted pages fault while nobody else maps the address. Deviation [G]: a page of a chunk that is not
//    committed but is committed in another process's chunk at the same address is that process's page.
// The page table below (one owner per page of the window) and the chunk lists change with the kernel locked, as
// the process switch (MM::DoProcessSwitch) reads them with the kernel locked.

#include "memmodel.h"

static const TInt KUnitShift = 16;
static const TInt KUnits = (KLocalWindowHi - KLocalWindowLo) >> KUnitShift;
static const TInt KPages = (KLocalWindowHi - KLocalWindowLo) >> 12;
static TUint16 UnitUse[KUnits];				// how many processes reserved each unit
static DWin32Chunk* PageOwner[KPages];		// whose committed page is mapped there (NULL: PROT_NONE)
static TUint16 UnitMapped[KUnits];			// mapped pages per unit (placement of chunks on shared addresses)
// chunks whose committed range (plus a growth margin) covers each unit: where pages will be, not only where they are
// now (placement on shared addresses: a new chunk's head goes where the others are cold). 808 2026-11-13: the home
// screen's heap was placed over AknIconSrv's (fewest pages mapped *then*) and they displaced each other ~350 times a
// second each while home page 2 animated.
static TUint16 UnitHot[KUnits];
static TUint32 CostPrefix[KUnits + 1];		// FindSharedUnits' scratch (MM::Wait held)
static SLocalSpace* LiveSpace;				// the process last switched in
static TInt SharedUnits;					// units more than one process reserved: displacement possible
static TBool WindowReady;
TUint32 HostedLocalMaps, HostedLocalDisplaced, HostedLocalCopies, HostedLocalSharedAddr;	// tests
TUint32 HostedLocalScanned;				// pages MapChunk looked at (GLSTAT): the cost of a switch-in remap

// who remaps on a switch-in and whom that displaces (Ctrl+P with --env GLSTAT=1: HostedLocalReport); process
// pointers only, checked against the process container before they are named
struct SLocalStat { DProcess* iProcess; TUint32 iSwitchMaps, iScanned, iDisplaced; };
static const TInt KLocalStats = 16;
SLocalStat HostedLocalStats[KLocalStats];
static SLocalStat* LocalStat(DProcess* aProcess)
	{
	for (TInt i = 0; i < KLocalStats; ++i)
		if (HostedLocalStats[i].iProcess == aProcess || !HostedLocalStats[i].iProcess)
			{
			HostedLocalStats[i].iProcess = aProcess;
			return &HostedLocalStats[i];
			}
	return &HostedLocalStats[KLocalStats - 1];		// full: the last row collects the rest
	}

// debugging: htest --env LOCALTRACE=1 prints chunk creation, commits and displacements
static TInt Tracing()
	{
	static TInt t = -1;
	if (t < 0)
		t = hgetenv("LOCALTRACE") ? 1 : 0;
	return t;
	}

static TInt Fallocate(TInt aFd, TInt aMode, TUint32 aOff, TUint32 aLen)
	{
	return hfallocate(aFd, aMode, aOff, aLen);
	}

static TBool WindowInit()
	{
	if (WindowReady)
		return ETrue;
	TAny* m = hmmap((TAny*)KLocalWindowLo, KLocalWindowHi - KLocalWindowLo, PROT_NONE,
	                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
	if ((TLinAddr)m != KLocalWindowLo)
		{
		Kern::Printf("HOSTED: the local chunk window %08x-%08x is taken (%08x)", KLocalWindowLo, KLocalWindowHi, m);
		return EFalse;
		}
	WindowReady = ETrue;
	return ETrue;
	}

// tests (kn_efile): the next local chunk at this unit (-1: normal placement); the first run of units no process uses
TInt HostedLocalForceUnit = -1;
TInt HostedLocalFreeUnit(TInt aUnits)
	{
	for (TInt u = 0, run = 0; u < KUnits; ++u)
		{
		run = UnitUse[u] ? 0 : run + 1;
		if (run == aUnits)
			return u - aUnits + 1;
		}
	return -1;
	}

TBool LocalChunkWanted(DWin32Chunk* aChunk)
	{
	return aChunk->iOwningProcess && aChunk->iChunkType == EUserData;
	}

// a new space (kernel heap: not under the RAM allocator mutex, which ranks below it)
static SLocalSpace* NewSpace(DWin32Process* aProcess)
	{
	SLocalSpace* s = new SLocalSpace;
	if (!s)
		return NULL;
	s->iUnits = TBitMapAllocator::New(KUnits, ETrue);
	s->iFd = hmemfd("local");
	if (!s->iUnits || s->iFd < 0 || hftruncate(s->iFd, KLocalWindowHi - KLocalWindowLo) < 0)
		{
		if (s->iFd >= 0)
			hsys(SYS_close, s->iFd);
		delete s->iUnits;
		delete s;
		return NULL;
		}
	s->iRefs = 1;
	s->iProcess = aProcess;
	return s;
	}

static void DeleteSpace(SLocalSpace* aSpace)
	{
	hsys(SYS_close, aSpace->iFd);
	delete aSpace->iUnits;
	delete aSpace;
	}

static void SpaceClose(SLocalSpace* aSpace)
	{
	NKern::Lock();
	TBool last = --aSpace->iRefs == 0;
	if (last && LiveSpace == aSpace)
		LiveSpace = NULL;
	NKern::Unlock();
	if (last)
		DeleteSpace(aSpace);
	}

// aUnits free in the process's allocator, unused by every other process: the first such run
// the process's largest free run if [aFirst, aFirst + aUnits) were taken
static TInt LargestFreeIf(SLocalSpace* aSpace, TInt aFirst, TInt aUnits)
	{
	TInt best = 0;
	for (TInt u = 0, run = 0; u < KUnits; ++u)
		{
		TBool used = aSpace->iUnits->NotFree(u, 1) || (u >= aFirst && u < aFirst + aUnits);
		run = used ? 0 : run + 1;
		best = Max(best, run);
		}
	return best;
	}

// Placement keeps a process able to reserve a large chunk later: a choice that would leave its largest free run under
// half the window is replaced by one at an edge of a free run (packed against its other chunks or the window's ends).
// Bug 2026-11-28: the N8 Delight's widgetui got its 544 MB heap and a 34 MB chunk mid-window, its free space split
// into 175 + 148 + 90 MB, and its 256 MB chunk had no room (OSAllocator -4, state 117, reset), although 834 of the
// window's 992 MB fit, as on the phone. Only then: placing every chunk at an edge tripled the 808's displacements.
static const TInt KKeepFree = KUnits / 2;

// an edge position of a free run of the process where aOk(first) holds; -1 if none
template <class T> static TInt EdgeUnits(SLocalSpace* aSpace, TInt aUnits, T aOk)
	{
	for (TInt u = 0; u < KUnits; )
		{
		if (aSpace->iUnits->NotFree(u, 1))
			{
			++u;
			continue;
			}
		TInt end = u;
		while (end < KUnits && !aSpace->iUnits->NotFree(end, 1))
			++end;
		if (end - u >= aUnits)
			{
			if (aOk(u))
				return u;
			if (aOk(end - aUnits))
				return end - aUnits;
			}
		u = end;
		}
	return -1;
	}

static TBool UnusedByOthers(TInt aFirst, TInt aUnits)
	{
	for (TInt i = aFirst; i < aFirst + aUnits; ++i)
		if (UnitUse[i])
			return EFalse;
	return ETrue;
	}

// addresses no other process has reserved: the lowest run (first fit), or an edge (see KKeepFree)
static TInt FindUnits(SLocalSpace* aSpace, TInt aUnits)
	{
	TInt found = -1;
	for (TInt u = 0, run = 0; u < KUnits && found < 0; ++u)
		{
		TBool ok = !aSpace->iUnits->NotFree(u, 1) && !UnitUse[u];
		run = ok ? run + 1 : 0;
		if (run == aUnits)
			found = u - aUnits + 1;
		}
	if (found < 0 || LargestFreeIf(aSpace, found, aUnits) >= KKeepFree)
		return found;
	TInt e = EdgeUnits(aSpace, aUnits, [aUnits](TInt f) { return UnusedByOthers(f, aUnits); });
	return e >= 0 ? e : found;
	}

// a unit's heat for placement: pages mapped there now, and chunks whose committed range (+ margin) covers it
static inline TUint32 Heat(TInt aUnit)
	{
	return UnitMapped[aUnit] + 16 * UnitHot[aUnit];
	}

// KHeadUnits: a chunk's head (its first 2 MB), where most of its pages will be (heaps grow up from the base)
static const TInt KHeadUnits = 32;

// The placement cost of [aStart, aStart + aUnits): its heat, the head's counted 4 times (MM::Wait held)
TUint32 HostedLocalPlacementCost(TInt aStart, TInt aUnits)
	{
	TInt head = Min(aUnits, KHeadUnits);
	return CostPrefix[aStart + aUnits] - CostPrefix[aStart] + 3 * (CostPrefix[aStart + head] - CostPrefix[aStart]);
	}

// the window is full: aUnits free in the process's allocator, where the new chunk's head lands on the others' cold
// units (neither mapped nor in a committed range + margin). 808 at 15 s: 5357 displacements with first fit; then
// fewest pages mapped at creation, which put the home screen's heap over AknIconSrv's growing one.
static TInt FindSharedUnits(SLocalSpace* aSpace, TInt aUnits)
	{
	if (aUnits > KUnits)
		return -1;
	CostPrefix[0] = 0;
	for (TInt u = 0; u < KUnits; ++u)
		CostPrefix[u + 1] = CostPrefix[u] + Heat(u);
	TInt best = -1;
	TUint32 bestCost = 0xffffffffu;
	for (TInt u = 0, own = 0; u < KUnits; ++u)
		{
		own += aSpace->iUnits->NotFree(u, 1) ? 1 : 0;
		if (u >= aUnits)
			own -= aSpace->iUnits->NotFree(u - aUnits, 1) ? 1 : 0;
		if (u < aUnits - 1 || own)
			continue;
		TUint32 cost = HostedLocalPlacementCost(u - aUnits + 1, aUnits);
		if (cost < bestCost)
			{
			best = u - aUnits + 1;
			bestCost = cost;
			if (!cost)
				break;
			}
		}
	if (best < 0 || LargestFreeIf(aSpace, best, aUnits) >= KKeepFree)
		return best;
	// see KKeepFree: the coolest edge position instead
	TInt edge = -1;
	TUint32 edgeCost = 0xffffffffu;
	EdgeUnits(aSpace, aUnits, [&](TInt f) {
		TUint32 c = HostedLocalPlacementCost(f, aUnits);
		if (c < edgeCost) { edgeCost = c; edge = f; }
		return EFalse; });				// visit every edge
	return edge >= 0 ? edge : best;
	}

// tests (kn_efile): a process's free units and its largest free run (placement keeps them equal)
void HostedLocalFree(DProcess* aProcess, TInt& aFree, TInt& aLargest)
	{
	SLocalSpace* s = ((DWin32Process*)aProcess)->iLocalSpace;
	aFree = aLargest = 0;
	for (TInt u = 0, run = 0; u < KUnits; ++u)
		{
		TBool used = s && s->iUnits->NotFree(u, 1);
		run = used ? 0 : run + 1;
		aFree += used ? 0 : 1;
		aLargest = Max(aLargest, run);
		}
	}

// tests (kn_efile): a run of aUnits that neither process has reserved (others may share it), -1 if none
TInt HostedLocalUnitsFor(DProcess* aA, DProcess* aB, TInt aUnits)
	{
	SLocalSpace* a = ((DWin32Process*)aA)->iLocalSpace;
	SLocalSpace* b = ((DWin32Process*)aB)->iLocalSpace;
	for (TInt u = 0, run = 0; u < KUnits; ++u)
		{
		TBool used = (a && a->iUnits->NotFree(u, 1)) || (b && b->iUnits->NotFree(u, 1));
		run = used ? 0 : run + 1;
		if (run == aUnits)
			return u - aUnits + 1;
		}
	return -1;
	}

// tests (kn_efile): the hot counts of [aStart, aStart + aUnits) summed
TUint32 HostedLocalHotAt(TInt aStart, TInt aUnits)
	{
	TUint32 h = 0;
	for (TInt u = aStart; u < aStart + aUnits && u < KUnits; ++u)
		h += UnitHot[u];
	return h;
	}

// tests (kn_efile): the placement cost of [aStart, aStart + aUnits) as FindSharedUnits sees it now
TUint32 HostedLocalCostAt(TInt aStart, TInt aUnits)
	{
	MM::Wait();
	CostPrefix[0] = 0;
	for (TInt u = 0; u < KUnits; ++u)
		CostPrefix[u + 1] = CostPrefix[u] + Heat(u);
	TUint32 c = HostedLocalPlacementCost(aStart, aUnits);
	MM::Signal();
	return c;
	}

TInt LocalChunkCreate(DWin32Chunk* aChunk)
	{
	if (!WindowInit())
		return KErrNoMemory;
	TInt units = (aChunk->iMaxSize + (1 << KUnitShift) - 1) >> KUnitShift;
	TBitMapAllocator* pages = TBitMapAllocator::New(aChunk->iMaxSize >> 12, ETrue);
	if (!pages)
		return KErrNoMemory;
	DWin32Process* proc = (DWin32Process*)aChunk->iOwningProcess;
	SLocalSpace* spare = proc->iLocalSpace ? NULL : NewSpace(proc);
	MM::Wait();
	if (!proc->iLocalSpace && spare)
		{
		proc->iLocalSpace = spare;
		spare = NULL;
		}
	SLocalSpace* s = proc->iLocalSpace;
	TInt u = s ? (HostedLocalForceUnit >= 0 ? HostedLocalForceUnit : FindUnits(s, units)) : -1;
	if (s && u < 0)
		{
		u = FindSharedUnits(s, units);		// addresses another process uses as well
		if (u >= 0)
			++HostedLocalSharedAddr;
		}
	if (u < 0)
		{
		MM::Signal();
		delete pages;
		if (spare)
			DeleteSpace(spare);
		if (!s)		// NewSpace failed: the process's memory file (bug 2026-12-02: open files exhausted, the message said "no room")
			Kern::Printf("HOSTED: local chunk %O of max %x bytes: its process has no local memory file", aChunk, aChunk->iMaxSize);
		else
			Kern::Printf("HOSTED: local chunk %O of max %x bytes: its process has no room for it", aChunk, aChunk->iMaxSize);
		return KErrNoMemory;
		}
	s->iUnits->Alloc(u, units);
	for (TInt i = u; i < u + units; ++i)
		if (++UnitUse[i] == 2)
			++SharedUnits;
	++s->iRefs;
	aChunk->iLocalSpace = s;
	aChunk->iLocalPages = pages;
	aChunk->iLocalMapped = ETrue;
	aChunk->iBase = (TUint8*)(KLocalWindowLo + (u << KUnitShift));
	if (Tracing())
		Kern::Printf("LOCAL: create %O at %08x max %x (%s)", aChunk, aChunk->iBase, aChunk->iMaxSize,
		             UnitUse[u] > 1 ? "shared addresses" : "own addresses");
	NKern::Lock();
	aChunk->iLocalNext = s->iChunks;
	s->iChunks = aChunk;
	NKern::Unlock();
	MM::Signal();
	if (spare)
		DeleteSpace(spare);			// another thread of the process made one meanwhile
	return KErrNone;
	}

// page aRel of aChunk is (or may be) committed but not mapped at its address; kernel locked
static void Displace(DWin32Chunk* aChunk, TInt aRel, TInt aCount)
	{
	aChunk->iLocalMapped = EFalse;
	if (aChunk->iLocalDispLo >= aChunk->iLocalDispHi)
		{
		aChunk->iLocalDispLo = aRel;
		aChunk->iLocalDispHi = aRel + aCount;
		return;
		}
	aChunk->iLocalDispLo = Min(aChunk->iLocalDispLo, aRel);
	aChunk->iLocalDispHi = Max(aChunk->iLocalDispHi, aRel + aCount);
	}

// map pages [aFirst, aFirst + aCount) of the window (committed pages of aChunk) at their addresses; kernel locked
void HostedGuestMemChanged(TLinAddr aBase, TUint aSize);	// guest/guest.cpp

static void MapRun(DWin32Chunk* aChunk, TInt aFirst, TInt aCount)
	{
	TLinAddr a = KLocalWindowLo + (aFirst << 12);
	HostedGuestMemChanged(a, aCount << 12);		// another process's pages may have been here: translations go
	TAny* m = hmmap((TAny*)a, aCount << 12, KUserDataProt, MAP_SHARED | MAP_FIXED, aChunk->iLocalSpace->iFd,
	                a - KLocalWindowLo);
	__NK_ASSERT_ALWAYS((TLinAddr)m == a);
	++HostedLocalMaps;
	for (TInt p = aFirst; p < aFirst + aCount; ++p)
		{
		DWin32Chunk* old = PageOwner[p];
		if (old && old != aChunk)
			{
			Displace(old, p - (((TLinAddr)old->iBase - KLocalWindowLo) >> 12), 1);
			++HostedLocalDisplaced;
			if (old->iLocalSpace)
				++LocalStat(old->iLocalSpace->iProcess)->iDisplaced;
			}
		if (!old)
			++UnitMapped[p >> (KUnitShift - 12)];
		PageOwner[p] = aChunk;
		}
	}

// unmap the pages of [aFirst, aFirst + aCount) that aChunk has mapped; kernel locked
static void UnmapOwned(DWin32Chunk* aChunk, TInt aFirst, TInt aCount)
	{
	for (TInt p = aFirst; p < aFirst + aCount; )
		{
		if (PageOwner[p] != aChunk)
			{
			++p;
			continue;
			}
		TInt q = p;
		while (q < aFirst + aCount && PageOwner[q] == aChunk)
			{
			PageOwner[q] = NULL;
			--UnitMapped[q++ >> (KUnitShift - 12)];
			}
		HostedGuestMemChanged(KLocalWindowLo + (p << 12), (q - p) << 12);
		hmmap((TAny*)(KLocalWindowLo + (p << 12)), (q - p) << 12, PROT_NONE,
		      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
		p = q;
		}
	}

// map every committed run of aChunk that is not mapped; kernel locked. Only the displaced range is walked: the
// whole maximum (13,000 pages for the 808 home screen's heap, ~8 M page tests a second on page 2) was ~16% of the CPU
static void MapChunk(DWin32Chunk* aChunk)
	{
	TInt first = ((TLinAddr)aChunk->iBase - KLocalWindowLo) >> 12;
	TInt n = aChunk->iMaxSize >> 12;
	TInt lo = 0;
	if (aChunk->iLocalDispLo < aChunk->iLocalDispHi)
		{
		lo = Max(aChunk->iLocalDispLo, 0);
		n = Min(aChunk->iLocalDispHi, n);
		}
	aChunk->iLocalDispLo = aChunk->iLocalDispHi = 0;
	HostedLocalScanned += n - lo;
	for (TInt i = lo; i < n; )
		{
		if (aChunk->iLocalPages->NotAllocated(i, 1) || PageOwner[first + i] == aChunk)
			{
			++i;
			continue;
			}
		TInt j = i;
		while (j < n && !aChunk->iLocalPages->NotAllocated(j, 1) && PageOwner[first + j] != aChunk)
			++j;
		MapRun(aChunk, first + i, j - i);
		i = j;
		}
	aChunk->iLocalMapped = ETrue;
	}

TInt LocalCommit(DWin32Chunk* aChunk, TInt aOffset, TInt aSize)
	{
	__ASSERT_MUTEX(MM::RamAllocatorMutex);
	if (aSize <= 0)
		return KErrNone;
	if (MM::FreeMemory + MM::CacheMemory < aSize)
		{
		MM::AllocFailed = ETrue;
		return KErrNoMemory;
		}
	TInt reclaimed = aSize - MM::FreeMemory;
	if (reclaimed <= 0)
		MM::FreeMemory -= aSize;
	else
		{
		MM::FreeMemory = 0;
		MM::CacheMemory -= reclaimed;
		MM::ReclaimedCacheMemory += reclaimed;
		}
	MM::CheckMemoryCounters();
	SLocalSpace* s = aChunk->iLocalSpace;
	TInt first = ((TLinAddr)aChunk->iBase + aOffset - KLocalWindowLo) >> 12, n = aSize >> 12;
	TLinAddr a = (TLinAddr)aChunk->iBase + aOffset;
	NKern::Lock();
	aChunk->iLocalPages->Alloc(aOffset >> 12, n);
	// mapped now if its process is the live one (it may displace others), or nobody else maps these addresses
	if (TheCurrentThread->iOwningProcess == s->iProcess)
		LiveSpace = s;						// its thread runs (the space may be newer than its last switch-in)
	TBool map = LiveSpace == s;
	if (!map)
		{
		map = ETrue;
		for (TInt p = first; p < first + n; ++p)
			if (PageOwner[p] && PageOwner[p] != aChunk)
				map = EFalse;
		}
	if (map)
		{
		MapRun(aChunk, first, n);
		if (aChunk->iClearByte)
			memset((TAny*)a, aChunk->iClearByte, aSize);
		}
	else
		Displace(aChunk, aOffset >> 12, n);
	// the hot map: the committed range's units plus a growth margin (half of it, at least 1 MB)
	TInt units = (aChunk->iMaxSize + (1 << KUnitShift) - 1) >> KUnitShift;
	TInt top = (aOffset + aSize + (1 << KUnitShift) - 1) >> KUnitShift;
	TInt hot = Min(units, top + Max(16, top / 2));
	if (hot > aChunk->iLocalHotEnd)
		{
		TInt u0 = ((TLinAddr)aChunk->iBase - KLocalWindowLo) >> KUnitShift;
		for (TInt u = aChunk->iLocalHotEnd; u < hot; ++u)
			++UnitHot[u0 + u];
		aChunk->iLocalHotEnd = hot;
		}
	NKern::Unlock();
	if (Tracing())
		Kern::Printf("LOCAL: commit %O %08x+%x %s (live %d)", aChunk, a, aSize, map ? "mapped" : "not mapped", LiveSpace == s);
	if (!map && aChunk->iClearByte)			// the file's new pages read as zeros
		{
		TUint8 fill[256];
		memset(fill, aChunk->iClearByte, sizeof(fill));
		for (TInt done = 0; done < aSize; done += sizeof(fill))
			hpwrite(s->iFd, fill, sizeof(fill), a - KLocalWindowLo + done);
		}
	return KErrNone;
	}

TInt LocalDecommit(DWin32Chunk* aChunk, TInt aOffset, TInt aSize)
	{
	__ASSERT_MUTEX(MM::RamAllocatorMutex);
	TInt first = ((TLinAddr)aChunk->iBase + aOffset - KLocalWindowLo) >> 12, n = aSize >> 12, freed = 0;
	NKern::Lock();
	for (TInt i = aOffset >> 12; i < (aOffset >> 12) + n; ++i)
		if (!aChunk->iLocalPages->NotAllocated(i, 1))
			{
			aChunk->iLocalPages->Free(i);
			freed += 0x1000;
			}
	UnmapOwned(aChunk, first, n);
	NKern::Unlock();
	// the memory goes back, and a later commit reads as zeros
	Fallocate(aChunk->iLocalSpace->iFd, 3 /* FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE */,
	          (TLinAddr)aChunk->iBase + aOffset - KLocalWindowLo, aSize);
	MM::FreeMemory += freed;
	return freed;
	}

void LocalChunkDestroy(DWin32Chunk* aChunk)
	{
	SLocalSpace* s = aChunk->iLocalSpace;
	if (!s)
		return;
	MM::Wait();
	LocalDecommit(aChunk, 0, aChunk->iMaxSize);
	NKern::Lock();
	for (DWin32Chunk** pp = &s->iChunks; *pp; pp = &(*pp)->iLocalNext)
		if (*pp == aChunk)
			{
			*pp = aChunk->iLocalNext;
			break;
			}
	NKern::Unlock();
	TInt units = (aChunk->iMaxSize + (1 << KUnitShift) - 1) >> KUnitShift;
	TInt u = ((TLinAddr)aChunk->iBase - KLocalWindowLo) >> KUnitShift;
	for (TInt i = 0; i < aChunk->iLocalHotEnd; ++i)
		--UnitHot[u + i];
	aChunk->iLocalHotEnd = 0;
	s->iUnits->Free(u, units);
	for (TInt i = u; i < u + units; ++i)
		if (--UnitUse[i] == 1)
			--SharedUnits;
	MM::Signal();
	delete aChunk->iLocalPages;
	aChunk->iLocalPages = NULL;
	aChunk->iLocalSpace = NULL;
	aChunk->iBase = NULL;
	SpaceClose(s);
	}

// a process switch (kernel locked): its displaced chunks are mapped again
void LocalSwitch(DWin32Process* aProcess)
	{
	SLocalSpace* s = aProcess->iLocalSpace;
	LiveSpace = s;
	if (!s)
		return;
	TUint32 m0 = HostedLocalMaps, s0 = HostedLocalScanned;
	for (DWin32Chunk* c = s->iChunks; c; c = c->iLocalNext)
		if (!c->iLocalMapped)
			MapChunk(c);
	if (HostedLocalScanned != s0)
		{
		SLocalStat* st = LocalStat(s->iProcess);
		st->iSwitchMaps += HostedLocalMaps - m0;
		st->iScanned += HostedLocalScanned - s0;
		}
	}

void LocalSpaceRelease(DWin32Process* aProcess)
	{
	SLocalSpace* s = aProcess->iLocalSpace;
	if (!s)
		return;
	aProcess->iLocalSpace = NULL;
	s->iProcess = NULL;
	SpaceClose(s);
	}

// every page of [aAddr, aAddr + aLength) mapped for aChunk; kernel locked
static TBool Mapped(DWin32Chunk* aChunk, TLinAddr aAddr, TInt aLength)
	{
	for (TInt p = (aAddr - KLocalWindowLo) >> 12, e = (aAddr + aLength - 1 - KLocalWindowLo) >> 12; p <= e; ++p)
		if (PageOwner[p] != aChunk)
			return EFalse;
	return ETrue;
	}

// every page of the range mapped for one of aProcess's chunks; kernel locked
static TBool MappedFor(DWin32Process* aProcess, TLinAddr aAddr, TInt aLength)
	{
	if (aAddr + aLength > KLocalWindowHi || !aProcess->iLocalSpace)
		return EFalse;
	for (TInt p = (aAddr - KLocalWindowLo) >> 12, e = (aAddr + aLength - 1 - KLocalWindowLo) >> 12; p <= e; ++p)
		if (!PageOwner[p] || PageOwner[p]->iLocalSpace != aProcess->iLocalSpace)
			return EFalse;
	return ETrue;
	}

// The kernel's access to aThread's process at aAddr (RawRead, RawWrite, descriptor headers): 1 when the caller can
// go on as before (not the local window; the current thread's own process; or no address is shared by two
// processes, so nothing is displaced: a direct copy, ~2% faster N95 start-up than a file copy each), else the
// copy's result: KErrNone, or KErrBadDescriptor when the range is not committed in one of its local chunks.
TInt LocalCopy(DThread* aThread, TLinAddr aAddr, TAny* aBuf, TInt aLength, TBool aWrite)
	{
	if (aAddr - KLocalWindowLo >= KLocalWindowHi - KLocalWindowLo)
		return 1;
	DWin32Process* proc = (DWin32Process*)aThread->iOwningProcess;
	if (proc == TheCurrentThread->iOwningProcess)
		return 1;							// its chunks are mapped while its thread runs
	if (!SharedUnits)
		return 1;							// no address is shared: every committed page is mapped where it belongs
	if (aLength < 0 || aAddr + aLength > KLocalWindowHi)
		return KErrBadDescriptor;
	if (!aLength)
		return KErrNone;
	TInt r = KErrBadDescriptor;
	NKern::Lock();
	SLocalSpace* s = proc->iLocalSpace;
	for (DWin32Chunk* c = s ? s->iChunks : NULL; c; c = c->iLocalNext)
		{
		TLinAddr b = (TLinAddr)c->iBase;
		if (aAddr < b || aAddr + aLength > b + c->iMaxSize)
			continue;
		TInt first = (aAddr - b) >> 12, last = (aAddr + aLength - 1 - b) >> 12;
		if (c->iLocalPages->NotAllocated(first, last - first + 1))
			break;
		// mapped where it belongs: a plain copy (nothing displaces it while the kernel is locked), when the other side
		// is not in the local window or is mapped there (else a fault here would be under the kernel lock)
		if (Mapped(c, aAddr, aLength) && ((TLinAddr)aBuf - KLocalWindowLo >= KLocalWindowHi - KLocalWindowLo ||
		                                  MappedFor((DWin32Process*)TheCurrentThread->iOwningProcess, (TLinAddr)aBuf, aLength)))
			{
			aWrite ? memcpy((TAny*)aAddr, aBuf, aLength) : memcpy(aBuf, (const TAny*)aAddr, aLength);
			r = KErrNone;
			break;
			}
		TInt n = aWrite ? hpwrite(s->iFd, aBuf, aLength, aAddr - KLocalWindowLo) : hpread(s->iFd, aBuf, aLength, aAddr - KLocalWindowLo);
		r = n == aLength ? KErrNone : KErrBadDescriptor;
		++HostedLocalCopies;
		break;
		}
	NKern::Unlock();
	return r;
	}

// a page of the local window is mapped for the current process (its committed page is there): the guest may read, write
// and execute it (guest/guest.h xg_k_query_page, mquery.cpp)
TBool HostedLocalPageMapped(TLinAddr aAddr)
	{
	if (aAddr < KLocalWindowLo || aAddr >= KLocalWindowHi)
		return EFalse;
	return PageOwner[(aAddr - KLocalWindowLo) >> 12] != NULL;
	}

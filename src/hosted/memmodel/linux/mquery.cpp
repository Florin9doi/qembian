// The guest's rights on a page (guest/guest.h xg_k_query_page; hosted-arm64 P2, plan 3.4): from the memory model, not
// from the host's protections (which the native engine's own needs change: patched stub pages, the loader's writes).
// Execute = read for user pages: the phone's memory models set no XN for user data (p0-facts.md P0.6, accprobe on the N95
// and 808 boards). The translator asks at translation time and on faults, with its lock held: never blocks. Original work for qembian.
#include "hosted_layout.h"
#include "memmodel.h"
#include "../../guest/guest.h"

TBool HostedLocalPageMapped(TLinAddr aAddr);		// mlocal.cpp
TBool HostedVirtualCommitted(TLinAddr aAddr);		// lxwin32.cpp

static const uint32_t KUserRwx = XG_PAGE_READ | XG_PAGE_WRITE | XG_PAGE_EXEC;
static const uint32_t KKernelBoundary = HOSTED_KSIDE_BASE;	// everything from here up is kernel-only (P0.6; hosted_layout.h)

// Code segments' pages, as reference counts per 4 KB page: code (read/execute) and static data (read/write/execute) of
// loaded images, kept when a segment is created and dropped when it goes away (mcodeseg.cpp), so a query never walks
// the code segment list. Bug 2026-12-01 (hosted-arm64): the walk took the code segment mutex, and the translator asks
// with its lock held (the kernel's lock count): TScheduler::Reschedule asserted on the Pixel at Wserv's start.
static TUint8 CodePages[1u << 20], DataPages[1u << 20];
void HostedSegRights(TLinAddr aBase, TUint32 aSize, TBool aCode, TInt aDelta)
	{
	if (!aSize)
		return;
	TUint8* t = aCode ? CodePages : DataPages;
	for (TUint32 p = aBase >> 12, e = (TUint32)(((TUint64)aBase + aSize + 0xfff) >> 12); p < e && p < (1u << 20); ++p)
		__atomic_add_fetch(&t[p], (TUint8)aDelta, __ATOMIC_RELAXED);
	}

static uint32_t CodeSegRights(TLinAddr aAddr)
	{
	TUint32 p = aAddr >> 12;
	return __atomic_load_n(&CodePages[p], __ATOMIC_RELAXED) ? XG_PAGE_READ | XG_PAGE_EXEC | XG_PAGE_CODE :
	       __atomic_load_n(&DataPages[p], __ATOMIC_RELAXED) ? KUserRwx : 0;
	}

extern "C" uint32_t xg_k_query_page(uint32_t aAddr)
	{
	if (aAddr >= KKernelBoundary)
		return 0;
	const TRomHeader& h = Epoc::RomHeader();
	if (aAddr - h.iRomBase < h.iUncompressedSize)
		return XG_PAGE_READ | XG_PAGE_EXEC | XG_PAGE_CODE | XG_PAGE_ROM;
	if (HostedLocalPageMapped(aAddr) || HostedVirtualCommitted(aAddr))
		return KUserRwx;
	return CodeSegRights(aAddr);
	}

// ---- code identities for the translator's persistent cache (guest/guest.h xg_k_code_identity) ----
// RAM-loaded code segments: a fixed table filled when a segment's code is final (DWin32CodeSeg::Loaded, after the loader
// relocated it) and emptied when it goes away; read without a lock (a slot is published by its size last).
struct SCodeIdSlot { volatile TUint32 iClaim, iBase, iSize; TUint32 iDataBase, iDataSize; TUint64 iId[2]; };
static const TInt KCodeIdSlots = 2048;
static SCodeIdSlot CodeIds[KCodeIdSlots];
TUint32 HostedCodeIdsLive, HostedCodeIdsFull;
TUint32 HostedCodeIdMisses, HostedCodeIdMissAt[8];		// RAM-code-region addresses with no identity (diagnostics)

static void Mix(TUint64& aH, TUint64& aG, const TUint8* aP, TUint32 aN)
	{
	for (TUint32 i = 0; i < aN; ++i)
		{
		aH = (aH ^ aP[i]) * 0x100000001b3ull;				// FNV-1a 64
		aG = (aG + aP[i] + 1) * 0x9e3779b97f4a7c15ull; aG ^= aG >> 29;	// a second, unrelated mix
		}
	}

// aKey: the file's identity words (mcodeseg.cpp: name, UIDs, version, sizes), not the loaded bytes (P4b)
void HostedCodeIdentityAdd(TLinAddr aBase, TUint32 aSize, TLinAddr aDataBase, TUint32 aDataSize, const TUint8* aKey,
                           TInt aKeyLen)
	{
	TUint64 h = 0xcbf29ce484222325ull, g = 0x84222325cbf29ce4ull;
	Mix(h, g, aKey, aKeyLen);
	for (TInt i = 0; i < KCodeIdSlots; ++i)
		{
		TUint32 free = 0;
		if (__atomic_compare_exchange_n(&CodeIds[i].iClaim, &free, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
			{
			CodeIds[i].iBase = aBase;
			CodeIds[i].iDataBase = aDataBase;
			CodeIds[i].iDataSize = aDataSize;
			CodeIds[i].iId[0] = h;
			CodeIds[i].iId[1] = g;
			__atomic_store_n(&CodeIds[i].iSize, aSize, __ATOMIC_RELEASE);
			__atomic_add_fetch(&HostedCodeIdsLive, 1, __ATOMIC_RELAXED);
			return;
			}
		}
	++HostedCodeIdsFull;		// no identity: its code is translated but never persisted
	}

void HostedCodeIdentityRemove(TLinAddr aBase)
	{
	for (TInt i = 0; i < KCodeIdSlots; ++i)
		if (CodeIds[i].iSize && CodeIds[i].iBase == aBase)
			{
			__atomic_store_n(&CodeIds[i].iSize, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&CodeIds[i].iClaim, 0, __ATOMIC_RELEASE);
			__atomic_sub_fetch(&HostedCodeIdsLive, 1, __ATOMIC_RELAXED);
			}
	}

// ROM modules: the code range of every XIP image in the ROM's directory, sorted, built on first use (identities are
// asked with the machine's lock held: one builder; the table is published by its count last). Read without a lock.
struct SRomModule { TUint32 iBase, iSize; TUint64 iId[2]; };
static const TInt KRomModulesMax = 4096;
static SRomModule RomModules[KRomModulesMax];
static volatile TInt RomModuleCount = -1;		// -1 = not built yet
TUint32 HostedRomModulesSkipped;			// images beyond the table (their code is the whole-ROM unit's)

static void RomModulesAdd(const TRomDir& aDir, TInt aDepth, TInt& aN)
	{
	const TRomHeader& h = Epoc::RomHeader();
	const TUint8* p = (const TUint8*)&aDir.iEntry;
	const TUint8* end = p + aDir.iSize;
	while (p < end)
		{
		const TRomEntry* e = (const TRomEntry*)p;
		if (e->iAtt & 0x10)	// KEntryAttDir
			{
			if (aDepth < 8)
				RomModulesAdd(*(const TRomDir*)e->iAddressLin, aDepth + 1, aN);
			}
		else if (e->iAddressLin - h.iRomBase < h.iUncompressedSize)
			{
			// an XIP image: its header, then its code (data files have no such header) [inferred: rombuild's layout]
			const TRomImageHeader& img = *(const TRomImageHeader*)e->iAddressLin;
			TUint32 code = img.iCodeAddress, size = img.iCodeSize;
			TBool image = (img.iUid1 == KExecutableImageUidValue || img.iUid1 == KDynamicLibraryUidValue) &&
			              code == e->iAddressLin + sizeof(TRomImageHeader) && size &&
			              code - h.iRomBase < h.iUncompressedSize && size <= h.iUncompressedSize - (code - h.iRomBase);
			TBool dup = EFalse;
			for (TInt i = 0; image && i < aN && !dup; ++i)
				dup = RomModules[i].iBase == code;		// one image under two names
			if (image && !dup)
				{
				if (aN == KRomModulesMax)
					++HostedRomModulesSkipped;
				else
					{
					TUint64 a = 0xcbf29ce484222325ull, b = 0x84222325cbf29ce4ull;
					TUint32 k[5] = { h.iCheckSum, (TUint32)h.iTime, (TUint32)(h.iTime >> 32), code, size };
					Mix(a, b, (const TUint8*)k, sizeof(k));
					RomModules[aN].iBase = code;
					RomModules[aN].iSize = size;
					RomModules[aN].iId[0] = a;
					RomModules[aN].iId[1] = b;
					++aN;
					}
				}
			}
		p += (_FOFF(TRomEntry, iName) + e->iNameLength * 2 + 3) & ~3;
		}
	}

extern TLinAddr HostedRomRootDir();
static const SRomModule* RomModuleAt(TUint32 aAddr)
	{
	TInt n = __atomic_load_n(&RomModuleCount, __ATOMIC_ACQUIRE);
	if (n < 0)
		{
		n = 0;
		TLinAddr root = HostedRomRootDir();
		if (root)
			RomModulesAdd(*(const TRomDir*)root, 0, n);
		for (TInt i = 1; i < n; ++i)		// by address (insertion: once, ~1-2k images)
			{
			SRomModule t = RomModules[i];
			TInt j = i;
			for (; j > 0 && RomModules[j - 1].iBase > t.iBase; --j)
				RomModules[j] = RomModules[j - 1];
			RomModules[j] = t;
			}
		__atomic_store_n(&RomModuleCount, n, __ATOMIC_RELEASE);
		}
	TInt lo = 0, hi = n;		// the last module starting at or below aAddr
	while (lo < hi)
		{
		TInt m = (lo + hi) / 2;
		if (RomModules[m].iBase <= aAddr)
			lo = m + 1;
		else
			hi = m;
		}
	return lo && aAddr - RomModules[lo - 1].iBase < RomModules[lo - 1].iSize ? &RomModules[lo - 1] : NULL;
	}

TInt HostedRomModuleCount() { return RomModuleCount; }

extern "C" int32_t xg_k_code_identity(uint32_t aAddr, xg_code_id* aOut)
	{
	const TRomHeader& h = Epoc::RomHeader();
	if (aAddr - h.iRomBase < h.iUncompressedSize)
		{
		// one identity per ROM module (store budget, 2026-12-02): a module the phone stops using (FM radio, Qt) goes
		// out of the store on its own; the whole ROM as one unit was 56 MB that could only stay or go as a whole
		const SRomModule* rm = RomModuleAt(aAddr);
		if (rm)
			{
			aOut->base = rm->iBase;
			aOut->size = rm->iSize;
			aOut->kind = 1;
			aOut->flags = 0;
			aOut->id[0] = rm->iId[0];
			aOut->id[1] = rm->iId[1];
			aOut->data_base = aOut->data_size = 0;
			return 0;
			}
		// outside every module's code (headers, data files, the bootstrap): the ROM as one unit, as before
		aOut->base = h.iRomBase;
		aOut->size = h.iUncompressedSize;
		aOut->kind = 1;
		aOut->flags = 0;
		aOut->id[0] = ((TUint64)h.iCheckSum << 32) ^ h.iUncompressedSize;
		aOut->id[1] = (TUint64)h.iTime;
		aOut->data_base = aOut->data_size = 0;
		return 0;
		}
	for (TInt i = 0; i < KCodeIdSlots; ++i)
		{
		TUint32 n = __atomic_load_n(&CodeIds[i].iSize, __ATOMIC_ACQUIRE);
		if (n && aAddr - CodeIds[i].iBase < n)
			{
			aOut->base = CodeIds[i].iBase;
			aOut->size = n;
			aOut->kind = 2;
			aOut->flags = XG_CODE_RELOCATABLE;
			aOut->data_base = CodeIds[i].iDataBase;
			aOut->data_size = CodeIds[i].iDataSize;
			aOut->id[0] = CodeIds[i].iId[0];
			aOut->id[1] = CodeIds[i].iId[1];
			return 0;
			}
		}
	// a miss inside the RAM code region: code of a segment with no identity yet (the XLAT report lists the first few)
	if (aAddr - 0x70000000u < 0x08000000u)
		{
		TUint32 n = __atomic_fetch_add(&HostedCodeIdMisses, 1, __ATOMIC_RELAXED);
		if (n < sizeof(HostedCodeIdMissAt) / sizeof(HostedCodeIdMissAt[0]))
			HostedCodeIdMissAt[n] = aAddr;
		}
	return -1;
	}

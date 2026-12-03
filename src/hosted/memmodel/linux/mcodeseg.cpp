// Hosted EKA2: code segments. Replaces memmodel/emul/win32/mcodeseg.cpp (which loads Windows DLLs);
// structure and names follow it (EPL v1.0, Nokia). Kinds:
// - EKERN: the hosted process itself (nothing to load).
// - ROM (XIP) images: the loader passes the TRomImageHeader in iCodeLoadAddress; code and export
//   directory are used in place; writable static data is the ROM's .data copied to its run address and
//   .bss zeroed (per process for DLLs, swapped on process switch as in the emulator model: iDataCopy,
//   iDataDest, iBssDest).
// - RAM-loaded E32 images (ROFS, C:, E:): as the multiple memory model's DMemModelCodeSeg::DoCreateRam:
//   code at a run address in the RAM code region, which is also the load address (the loader writes
//   the code there, the .data template right after it, and relocates for the run address); an EXE's data
//   is its process's data area (copied in when loaded), a DLL's data gets an address in the DLL data
//   region, the same in every process, and a copy per process like ROM DLL data.

#include "memmodel.h"
#include <e32rom.h>
#include "lxwin32.h"

static DWin32CodeSeg* KernelCodeSeg;

DCodeSeg* M::NewCodeSeg(TCodeSegCreateInfo&)
	{
	__KTRACE_OPT(KDLL,Kern::Printf("M::NewCodeSeg"));
	return new DWin32CodeSeg;
	}

extern TInt HostedFindModule(const TDesC& aRootName);
extern TInt HostedModuleEntry(TInt aModule, TInt aReason);
extern TLinAddr HostedModuleExport(TInt aModule, TInt aOrdinal);

DWin32CodeSeg::DWin32CodeSeg()
	: iModule(-1)
	{
	}

// a kernel module's entry point as the kernel calls it (TLibraryEntry) -> the built-in's
// the kernel calls a module's entry as TLibraryEntry(reason): one thunk per module index
template <TInt N> static TInt ModuleThunk(TInt aReason) { return HostedModuleEntry(N, aReason); }
typedef TInt (*TThunk)(TInt);
static const TThunk Thunks[] = {
	ModuleThunk<0>, ModuleThunk<1>, ModuleThunk<2>, ModuleThunk<3>, ModuleThunk<4>, ModuleThunk<5>,
	ModuleThunk<6>, ModuleThunk<7>, ModuleThunk<8>, ModuleThunk<9>, ModuleThunk<10>, ModuleThunk<11>,
	ModuleThunk<12>, ModuleThunk<13>, ModuleThunk<14>, ModuleThunk<15>, ModuleThunk<16>, ModuleThunk<17>,
	ModuleThunk<18>, ModuleThunk<19>, ModuleThunk<20>, ModuleThunk<21>, ModuleThunk<22>, ModuleThunk<23>,
	ModuleThunk<24>, ModuleThunk<25>, ModuleThunk<26>, ModuleThunk<27>, ModuleThunk<28>, ModuleThunk<29>,
	ModuleThunk<30>, ModuleThunk<31>, ModuleThunk<32>, ModuleThunk<33>, ModuleThunk<34>, ModuleThunk<35>,
	ModuleThunk<36>, ModuleThunk<37>, ModuleThunk<38>, ModuleThunk<39>, ModuleThunk<40>, ModuleThunk<41>,
	ModuleThunk<42>, ModuleThunk<43>, ModuleThunk<44>, ModuleThunk<45>, ModuleThunk<46>, ModuleThunk<47> };
static TThunk ModuleEntryThunk(TInt aModule)
	{
	__NK_ASSERT_ALWAYS(aModule >= 0 && aModule < (TInt)(sizeof(Thunks) / sizeof(Thunks[0])));
	return Thunks[aModule];
	}

// the guest's page rights of this segment's code and static data (mquery.cpp: a table, so the translator's queries
// never take the code segment mutex): registered once the addresses are known, dropped with the segment
void HostedSegRights(TLinAddr aBase, TUint32 aSize, TBool aCode, TInt aDelta);
void DWin32CodeSeg::SetGuestRights()
	{
	if (iRam && iRamCodeRun && !(iGuestRights & 1))
		{
		HostedSegRights(iRamCodeRun, iRamMapSize, ETrue, 1);
		iGuestRights |= 1;
		}
	if (iDataDest && (iRealDataSize + iRealBssSize) && !(iGuestRights & 2))
		{
		HostedSegRights(iDataDest, iRealDataSize + iRealBssSize, EFalse, 1);
		iGuestRights |= 2;
		}
	}

static void RamRegionsFree(TLinAddr aCode, TInt aCodeSize, TLinAddr aData, TInt aDataSize);	// below

DWin32CodeSeg::~DWin32CodeSeg()
	{
	__KTRACE_OPT(KDLL,Kern::Printf("DWin32CodeSeg::Destruct %C", this));
	if (iGuestRights & 1)
		HostedSegRights(iRamCodeRun, iRamMapSize, ETrue, -1);
	if (iGuestRights & 2)
		HostedSegRights(iDataDest, iRealDataSize + iRealBssSize, EFalse, -1);
	iGuestRights = 0;
	// the code and DLL-data pages go back to their regions (after the engine dropped what it made there: below)
	TBool giveBack = iRam && iRamCodeRun;
	extern void HostedModuleUnloaded(TInt aModule);
	if (iModule >= 0)
		HostedModuleUnloaded(iModule);
	extern void HostedGuestCodeUnloaded(TLinAddr aBase, TUint aSize);
	if (iRam && iRamCodeRun)
		{
		extern void HostedCodeIdentityRemove(TLinAddr aBase);
		HostedCodeIdentityRemove(iRamCodeRun);
		HostedGuestCodeUnloaded(iRamCodeRun, iRamMapSize);	// before the pages can be reused
		}
	K::TheKernelProcess->UnmapCodeSeg(this);
	if (giveBack)
		RamRegionsFree(iRamCodeRun, iRamMapSize, iRegionData, iRegionDataSize);
	Kern::Free(iDataCopy);
	DCodeSeg::Destruct();
	}

// a fixed address range readable and writable (pages already mapped by an earlier code segment stay)
static TBool MapFixedRw(TLinAddr aBase, TInt aSize)
	{
	TLinAddr a = aBase & ~0xfffu, end = (aBase + aSize + 0xfff) & ~0xfffu;
	for (; a < end; a += 0x1000)
		{
		TAny* m = hmmap((TAny*)a, 0x1000, KUserDataProt, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
		if ((TLinAddr)m != a && (TInt)(TLinAddr)m != -17 /* EEXIST: ours already */)
			return EFalse;
		}
	return ETrue;
	}

// ---- RAM-loaded images: the regions (reserved whole at first use, so no host mapping lands there)
static const TLinAddr KRamCodeBase = 0x70000000u, KRamCodeSize = 0x08000000u;		// as the phone: 0x7xxxxxxx
// RAM DLL data ends at 0x7e000000: the flexible memory model (N8, 808) puts the ROM's own DLL static data
// just below 0x7f000000 (808: 0x7efc0000..0x7effc010), mapped at its fixed address (MapFixedRw). Bug
// 2026-11-12: the region reached 0x7ff00000, the ROM DLL data pages stayed inside its inaccessible
// reservation and the first process switch faulted the kernel (808 DEVAGENT.EXE). 0x7ff00000+: exec trampolines.
// Regression: kn_efile on the 808 (the switch copies ROM DLL data).
// Its top 32 MB is the WSD window (KWsdWinBase, memmodel.h): large DLL data, switched by one mapping per process.
static const TLinAddr KDllDataBase = 0x78000000u, KDllDataSize = 0x06000000u;
// The two regions are allocated page by page and given back when a segment goes away. Bug 2026-12-02 (Pixel, 808
// translated): a bump allocator that never freed (the region would run out after enough app launches). Where a module
// lands no longer matters to the translator: its persistent units are relocatable (P4b; the placement hint that
// reloaded modules at their old addresses is gone).
struct SRegionMap
	{
	TLinAddr iBase;
	TUint32 iPages;
	TUint32 iCursor;		// first-fit starts here (wraps)
	TUint8* iUsed;			// one byte per page
	TBool iWsdWindow;		// the WSD window: its pages are the live process's window file (no protection changes)
	};
static TUint8 RamCodeUsed[0x08000000u >> 12], DllDataUsed[(KWsdWinBase - 0x78000000u) >> 12], WsdWinUsed[KWsdWinSize >> 12];
static SRegionMap RamCodeMap = { 0x70000000u, 0x08000000u >> 12, 0, RamCodeUsed, EFalse };
static SRegionMap DllDataMap = { 0x78000000u, (KWsdWinBase - 0x78000000u) >> 12, 0, DllDataUsed, EFalse };
static SRegionMap WsdWinMap = { KWsdWinBase, KWsdWinSize >> 12, 0, WsdWinUsed, ETrue };
__ASSERT_COMPILE(KWsdWinBase + KWsdWinSize == KDllDataBase + KDllDataSize);
extern void HostedWsdWinGrow(TLinAddr aEnd);		// mutils.cpp: the live window covers a new top
static TBool RegionsReady;


static TBool ReserveRegions()
	{
	if (RegionsReady)
		return ETrue;
	TAny* c = hmmap((TAny*)KRamCodeBase, KRamCodeSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
	TAny* d = hmmap((TAny*)KDllDataBase, KDllDataSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
	if ((TLinAddr)c != KRamCodeBase || (TLinAddr)d != KDllDataBase)
		{
		Kern::Printf("HOSTED: RAM code/DLL data regions %08x/%08x not free", KRamCodeBase, KDllDataBase);
		return EFalse;
		}
	RegionsReady = ETrue;
	return ETrue;
	}

static TBool RangeFree(const SRegionMap& aR, TUint32 aFirst, TUint32 aN)
	{
	if (aFirst + aN > aR.iPages || aFirst + aN < aFirst)
		return EFalse;
	for (TUint32 p = aFirst; p < aFirst + aN; ++p)
		if (aR.iUsed[p])
			return EFalse;
	return ETrue;
	}

// a page-rounded range of a region, made accessible: at aHint if that is free, else first fit; 0 when full
static TLinAddr RegionAlloc(SRegionMap& aR, TInt aSize, TInt aProt, TLinAddr aHint)
	{
	TUint32 n = ((TUint32)aSize + 0xfff) >> 12;
	if (!n || n > aR.iPages)
		return 0;
	TUint32 first = 0xffffffffu;
	NKern::Lock();			// the maps: allocation (DCodeSeg mutex) and freeing (segment destruction) may race
	if (aHint && aHint - aR.iBase < (aR.iPages << 12) && RangeFree(aR, (aHint - aR.iBase) >> 12, n))
		first = (aHint - aR.iBase) >> 12;
	for (TUint32 k = 0; first == 0xffffffffu && k < aR.iPages; )
		{
		TUint32 p = (aR.iCursor + k) % aR.iPages;
		if (p + n <= aR.iPages && RangeFree(aR, p, n))
			first = p;
		else
			++k;
		}
	if (first == 0xffffffffu)
		{
		NKern::Unlock();
		return 0;
		}
	for (TUint32 p = first; p < first + n; ++p)
		aR.iUsed[p] = 1;
	aR.iCursor = (first + n) % aR.iPages;
	TLinAddr a = aR.iBase + (first << 12);
	if (aR.iWsdWindow)
		{
		// the window is the live process's file, read/write from end to end (or still the reservation)
		HostedWsdWinGrow(a + (n << 12));
		NKern::Unlock();
		return a;
		}
	NKern::Unlock();
	if (hprotect(a, n << 12, aProt) != 0)
		{
		NKern::Lock();
		for (TUint32 p = first; p < first + n; ++p)
			aR.iUsed[p] = 0;
		NKern::Unlock();
		return 0;
		}
	return a;
	}

// back to the region: no access, zero contents (the next module there starts clean), the pages free
static void RegionFree(SRegionMap& aR, TLinAddr aAddr, TInt aSize)
	{
	TUint32 n = ((TUint32)aSize + 0xfff) >> 12;
	if (!aAddr || !n || aAddr - aR.iBase >= (aR.iPages << 12))
		return;
	// the WSD window keeps the live process's file mapped: each process freed its pages of the module (a hole in
	// its file, mprocess.cpp DllDataFree), so the next module placed here starts from zeros in every file
	if (!aR.iWsdWindow)
		hmmap((TAny*)aAddr, n << 12, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
	NKern::Lock();
	for (TUint32 p = (aAddr - aR.iBase) >> 12, e = p + n; p < e && p < aR.iPages; ++p)
		aR.iUsed[p] = 0;
	NKern::Unlock();
	}

static void RamRegionsFree(TLinAddr aCode, TInt aCodeSize, TLinAddr aData, TInt aDataSize)
	{
	RegionFree(RamCodeMap, aCode, aCodeSize);
	if (aData)
		RegionFree(aData >= KWsdWinBase ? WsdWinMap : DllDataMap, aData, aDataSize);
	}

TInt DWin32CodeSeg::DoCreateRam(TCodeSegCreateInfo& aInfo, DProcess* aProcess, TBool aExe)
	{
	if (iAttr & ECodeSegAttKernel)
		{
		// a kernel-side module loaded from ROFS (the N8 Delight's lightpdd.pdd): served by the built-in module of the
		// same file name as a ROM one is (DoCreate); the loader still copies the ARM image into the RAM code area,
		// which is never run. Bug 2026-11-28: refused, the light server panicked (-5) and the N8 faulted (KERN 102).
		iModule = HostedFindModule(iRootName);
		if (iModule < 0)
			{
			Kern::Printf("HOSTED: RAM-loaded kernel module %S has no hosted build", &iRootName);
			return KErrNotSupported;
			}
		}
	if (aInfo.iCodeSize <= 0)
		return KErrCorrupt;
	DCodeSeg::Wait();
	TBool ok = ReserveRegions();
	TLinAddr code = 0, data = 0;
	TInt map = aInfo.iCodeSize + aInfo.iDataSize;
	TInt total = aInfo.iDataSize + aInfo.iBssSize;
	if (ok)
		code = RegionAlloc(RamCodeMap, map, PROT_READ | PROT_WRITE | PROT_EXEC, 0);
	TBool window = EFalse;
	if (code && total && !aExe)
		{
		// large DLL data (libc 64 KB, libEGL, libcrypto, QtGui, WebKit on the 808) goes into the WSD window: a process
		// switch maps the incoming process's window file once, not one file per DLL (N9 2026-12-03: 1260 maps/s,
		// ~9% of the CPU in mmap2 on a menu scroll). The window full: the plain region, copied on switches.
		if (total >= KWsdMapMin)
			window = (data = RegionAlloc(WsdWinMap, total, PROT_READ | PROT_WRITE, 0)) != 0;
		if (!data)
			data = RegionAlloc(DllDataMap, total, PROT_READ | PROT_WRITE, 0);
		}
	iRegionData = data;
	iRegionDataSize = data ? total : 0;
	DCodeSeg::Signal();
	if (!code || (total && !aExe && !data))
		return KErrNoMemory;
	iRam = ETrue;
	iRamCodeRun = code;
	iRamCodeSize = aInfo.iCodeSize;
	iRamTextSize = aInfo.iTextSize;
	iRamMapSize = map;
	iRamDataLoad = aInfo.iDataSize ? code + aInfo.iCodeSize : 0;
	if (aExe)
		{
		iRamDataRun = total ? 0x00400000u : 0;		// the process data area (KUserLocalDataBase)
		iExeProcess = (DWin32Process*)aProcess;
		}
	else
		{
		iRamDataRun = data;
		// large DLL data (libc 64 KB, libcrypto, iris, QtGui, WebKit on the 808): swapped by mapping each process's
		// window file on switch-in, not by copying out and in (13% of the CPU on the 808's home page 2). The DLL's
		// data region is page-aligned and its own (RegionAlloc).
		iWsdMap = window;
		}
	iRealDataSize = aInfo.iDataSize;
	iRealBssSize = aInfo.iBssSize;
	iDataDest = iRamDataRun;
	iBssDest = iRamDataRun + aInfo.iDataSize;
	SetGuestRights();
	iRamExportDirCount = aInfo.iExportDirCount;
	// as DEpocCodeSeg::DoCreate (pcodeseg.cpp): the loader's offsets become run addresses
	aInfo.iFileEntryPoint += code;
	aInfo.iExportDir += code;
	iRamExportDir = aInfo.iExportDir;
	aInfo.iCodeLoadAddress = code;
	aInfo.iCodeRunAddress = code;
	aInfo.iDataLoadAddress = iRamDataLoad;
	aInfo.iDataRunAddress = iRamDataRun;
	iRamExceptionDescriptor = aInfo.iExceptionDescriptor ? aInfo.iExceptionDescriptor + code : 0;
	aInfo.iExceptionDescriptor = iRamExceptionDescriptor;
	iRunAddress = code;
	iSize = map;
	if (iModule >= 0)
		aInfo.iFileEntryPoint = (TLinAddr)ModuleEntryThunk(iModule);	// the built-in module (see above)
	if (total)
		iMark |= EMarkData | EMarkDataPresent | (aExe ? 0 : EMarkDataInit);
	__KTRACE_OPT(KDLL,Kern::Printf("DWin32CodeSeg %C RAM: code %08x+%x data run %08x load %08x size %x+%x",
		this, code, aInfo.iCodeSize, iRamDataRun, iRamDataLoad, aInfo.iDataSize, aInfo.iBssSize));
	if (aExe && aProcess && total)
		return aProcess->CreateDataBssStackArea((TProcessCreateInfo&)aInfo);	// filled when loaded
	return KErrNone;
	}

TInt DWin32CodeSeg::DoCreate(TCodeSegCreateInfo& aInfo, DProcess* aProcess)
	{
	__KTRACE_OPT(KDLL,Kern::Printf("DWin32CodeSeg::DoCreate %C proc %O", this, aProcess));
	TBool exe = (iExeCodeSeg == this);
	if (exe && (iAttr & ECodeSegAttKernel))
		{
		// EKERN: the hosted kernel is this process; with a ROM its identity (exports for the loader's
		// import checks, version) is the ROM's primary image (P::KernelInfo)
		if (aInfo.iTotalDataSize)
			iMark |= EMarkData | EMarkDataPresent;
		if (aInfo.iCodeLoadAddress)
			{
			const TRomImageHeader& k = *(const TRomImageHeader*)aInfo.iCodeLoadAddress;
			iRomImage = aInfo.iCodeLoadAddress;
			iRunAddress = k.iCodeAddress;
			iSize = k.iCodeSize;
			}
		KernelCodeSeg = this;
		return KErrNone;
		}
	if (!aInfo.iCodeLoadAddress)
		return DoCreateRam(aInfo, aProcess, exe);
	const TRomImageHeader& h = *(const TRomImageHeader*)aInfo.iCodeLoadAddress;
	if (iAttr & ECodeSegAttKernel)
		{
		// a kernel-side module: its ROM image is ARM code linked to the ARM kernel. Serve it from the
		// built-in module of the same file name, or refuse (KErrNotSupported) when there is none.
		iModule = HostedFindModule(iRootName);
		__KTRACE_OPT(KDLL,Kern::Printf("DWin32CodeSeg %C: kernel module, built-in %d", this, iModule));
		if (iModule < 0)
			{
			Kern::Printf("HOSTED: kernel module %S has no hosted build", &iRootName);
			return KErrNotSupported;
			}
		iRomImage = aInfo.iCodeLoadAddress;
		iRunAddress = h.iCodeAddress;
		iSize = h.iCodeSize;
		aInfo.iFileEntryPoint = (TLinAddr)ModuleEntryThunk(iModule);
		return KErrNone;
		}
	iRomImage = aInfo.iCodeLoadAddress;
	iRunAddress = h.iCodeAddress;
	iSize = h.iCodeSize;
	iRealDataSize = h.iDataSize;
	iRealBssSize = h.iBssSize;
	iDataDest = h.iDataBssLinearBase;
	iBssDest = h.iDataBssLinearBase + h.iDataSize;
	SetGuestRights();
	// the create info from the ROM image, as the phone memory model's DEpocCodeSeg::DoCreate (XIP).
	// Bug 2026-11-12: a loader-created EXE (EStart.exe) kept a zero data load address and the kernel
	// copied its .data from address 0 (kn_efile: second process).
	aInfo.iFileEntryPoint = h.iEntryPoint;
	aInfo.iExportDir = h.iExportDir;
	aInfo.iCodeLoadAddress = h.iCodeAddress;
	aInfo.iCodeRunAddress = h.iCodeAddress;
	aInfo.iDataLoadAddress = h.iDataAddress;
	aInfo.iDataRunAddress = h.iDataBssLinearBase;
	aInfo.iExceptionDescriptor = h.iExceptionDescriptor;
	// the ROM builder's data flags, as DEpocCodeSeg::DoCreate (XIP): DataInit says this image or a non-EXE
	// dependency needs its entry point called at attach (static constructors), and the flags cover the whole
	// dependency graph (EMarkRecursiveFlagsValid). Bug 2026-11-28: hosted set Data/DataPresent only, so no ROM DLL's
	// entry point ran; the 808's dscstore.dll kept its zero-initialised query length and the state manager's
	// command thread panicked USER 11 formatting its SQL (state 117, reset), hosted only. Regression: kn_efile.
	iMark |= (h.iFlags & (KRomImageFlagData | KRomImageFlagDataInit | KRomImageFlagDataPresent)) | EMarkRecursiveFlagsValid;
	if (iRealDataSize)
		{
		// the initial .data is in the ROM at iDataAddress: keep a copy as the template for each process
		iDataCopy = Kern::Alloc(iRealDataSize);
		if (!iDataCopy)
			return KErrNoMemory;
		memcpy(iDataCopy, (const TAny*)h.iDataAddress, iRealDataSize);
		}
	if (iRealDataSize || iRealBssSize)
		{
		iMark |= EMarkData | EMarkDataPresent;
		// the live copy's address (the multiple model's ROM DLL data, below 0x40000000): mapped here, each
		// process's copy is swapped in on process switch (MM::DoProcessSwitch). Bug 2026-11-12: unmapped,
		// the first ROM DLL with static data (MmfAudioServer's) faulted the kernel in the switch.
		if (!exe && !MapFixedRw(iDataDest, iRealDataSize + iRealBssSize))
			return KErrNoMemory;
		}
	// a user process's EXE: its .data/.bss area at the fixed run address, as the phone memory model's
	// DEpocCodeSeg::DoCreate does (pcodeseg.cpp). Bug 2026-11-12: missing, efile.exe ran with zeroed
	// .data and faulted on its first static list (kn_efile checks .data against the ROM).
	if (exe && aProcess && !(aProcess->iAttributes & DProcess::ESupervisor))
		{
		TInt r = aProcess->CreateDataBssStackArea((TProcessCreateInfo&)aInfo);
		if (r != KErrNone)
			return r;
		}
	return KErrNone;
	}

TInt DWin32CodeSeg::CopyDataBss()
	{
	return KErrNone;		// DoCreate took the .data template from the ROM
	}

TInt DWin32CodeSeg::ProcessImports(DProcess*)
	{
	return KErrNone;		// ROM images are prelinked; the loader resolves their dependencies
	}

// debugging (htest --env PROBE_CODE=NAME:OFFSET[,NAME:OFFSET...]): a one-shot probe (lxhost.cpp HostedAddProbe:
// logs pc, lr, r0, r1 when hit) at OFFSET (odd: Thumb) into the code of a RAM-loaded image whose file name
// contains NAME, planted when the image is loaded
void DWin32CodeSeg::ArmCodeProbes()
	{
	const char* spec = hgetenv("PROBE_CODE");
	if (!spec || !iFileName)
		return;
	extern TInt HostedAddProbe(TUint32 aAddr);
	TBuf8<64> name;
	name.Copy(iFileName->Left(Min(iFileName->Length(), 64)));
	for (TInt i = 0; i < name.Length(); ++i)
		if (name[i] >= 'A' && name[i] <= 'Z')
			name[i] = (TUint8)(name[i] + 32);
	for (const char* p = spec; *p; )
		{
		const char* colon = p;
		while (*colon && *colon != ':')
			++colon;
		if (!*colon)
			break;
		TPtrC8 want((const TUint8*)p, colon - p);
		const char* e = colon + 1;
		TUint32 off = 0;
		if (e[0] == '0' && (e[1] == 'x' || e[1] == 'X'))
			e += 2;
		for (; (*e >= '0' && *e <= '9') || (*e >= 'a' && *e <= 'f'); ++e)
			off = off * 16 + (*e <= '9' ? *e - '0' : *e - 'a' + 10);
		TInt condReg = -1;
		TUint32 condVal = 0;
		if (e[0] == ':' && e[1] == 'r')			// NAME:OFFSET:rN=VALUE (hex): conditional, stays armed
			{
			e += 2;
			condReg = 0;
			while (*e >= '0' && *e <= '9')
				condReg = condReg * 10 + (*e++ - '0');
			if (*e == '=')
				++e;
			if (e[0] == '0' && (e[1] == 'x' || e[1] == 'X'))
				e += 2;
			for (; (*e >= '0' && *e <= '9') || (*e >= 'a' && *e <= 'f'); ++e)
				condVal = condVal * 16 + (*e <= '9' ? *e - '0' : *e - 'a' + 10);
			}
		if (name.Find(want) >= 0)
			{
			extern TInt HostedAddProbeIf(TUint32 aAddr, TInt aReg, TUint32 aValue);
			TInt r = condReg >= 0 ? HostedAddProbeIf(iRamCodeRun + off, condReg, condVal) : HostedAddProbe(iRamCodeRun + off);
			Kern::Printf("HOSTED: probe at %S+%x = %08x: %d", iFileName, off, iRamCodeRun + off, r);
			}
		p = *e == ',' ? e + 1 : e;
		}
	}

TInt DWin32CodeSeg::Loaded(TCodeSegCreateInfo& aInfo)
	{
	if (iRam)
		{
		// the loader has written the code and the .data template: the template is kept (each process's
		// copy starts from it), an EXE's data goes into its process's area, the code becomes read/execute
		if (iRealDataSize && !iDataCopy)
			{
			iDataCopy = Kern::Alloc(iRealDataSize);
			if (!iDataCopy)
				return KErrNoMemory;
			memcpy(iDataCopy, (const TAny*)iRamDataLoad, iRealDataSize);
			}
		if (iExeProcess && iExeCodeSeg == this && iExeProcess->iExeDataFd >= 0 && iRealDataSize)
			memcpy((TAny*)(iExeProcess->iExeDataAlias + (iRamDataRun - iExeProcess->iExeDataBase)), iDataCopy, iRealDataSize);
		// its identity for the translator's persistent cache: the relocated code as it now is (mquery.cpp)
		// the identity of the FILE (P4b relocatable units): full name, UIDs, module version, section sizes
		extern void HostedCodeIdentityAdd(TLinAddr aBase, TUint32 aSize, TLinAddr aDataBase, TUint32 aDataSize,
		                                  const TUint8* aKey, TInt aKeyLen);
		TUint8 key[256 + 64];
		TInt n = 0;
		if (iFileName)
			for (TInt i = 0; i < iFileName->Length() && n < 256; ++i)
				key[n++] = (TUint8)((*iFileName)[i] | 0x20);		// case-insensitive (Symbian file names)
		TUint32 words[] = { iUids.iUid[0].iUid, iUids.iUid[1].iUid, iUids.iUid[2].iUid, iModuleVersion, (TUint32)iRamCodeSize,
		                    (TUint32)iRamTextSize, (TUint32)iRealDataSize, (TUint32)iRealBssSize };
		memcpy(key + n, words, sizeof(words));
		n += sizeof(words);
		HostedCodeIdentityAdd(iRamCodeRun, iRamCodeSize, iDataDest, iRealDataSize + iRealBssSize, key, n);
		// the engine learns of the new code (native: an I-cache flush; the translator: drops what it had there)
		extern void HostedGuestCodeLoaded(TLinAddr aBase, TUint aSize);
		HostedGuestCodeLoaded(iRamCodeRun, iRamMapSize);
		hprotect(iRamCodeRun, (iRamMapSize + 0xfff) & ~0xfffu, PROT_READ | PROT_EXEC);
		// the SYBCODE line (where each RAM-loaded image lives: tools/syb_sym.py, catch dumps) comes from the generic
		// DCodeSeg::Loaded (scodeseg.cpp, patch kernelhwsrv 0007) now that GetMemoryInfo answers
		ArmCodeProbes();
		}
	return DCodeSeg::Loaded(aInfo);
	}

// the export directory with its ordinal-0 word, for the loader (RAM images; ROM ones it reads itself)
void DWin32CodeSeg::ReadExportDir(TUint32* aDest)
	{
	if (iRam && iRamExportDir)
		kumemput(aDest, (const TAny*)(iRamExportDir - sizeof(TLinAddr)), (iRamExportDirCount + 1) * sizeof(TLinAddr));
	}

TBool DWin32CodeSeg::FindCheck(DProcess*)
	{
	return ETrue;
	}

TBool DWin32CodeSeg::OpenCheck(DProcess* aProcess)
	{
	if (!aProcess)
		return EFalse;		// never reuse EXE code segments
	return ETrue;
	}

// a built-in hosted module (its exports are the host build's, kmodules.cpp) (tests)
TBool HostedCodeSegBuiltIn(DCodeSeg* aSeg) { return ((DWin32CodeSeg*)aSeg)->iModule >= 0; }

// as DEpocCodeSeg::Lookup (pcodeseg.cpp): ordinal 0 is the named symbol table, only for images that have one
// (STDDLL/STDEXE: ECodeSegAttNmdExpData); an export slot holding the entry point is an absent export (NULL).
// Bug 2026-11-12: ordinal 0 always returned the word before the export directory, so libdl's dlopen took a
// count (2) for the table of a Qt plugin (qvggraphicssystem.dll) and weatherpublisher crashed (KERN-EXEC 3).
// Regression: kn_efile (ordinal 0 of a DLL without named exports).
TLibraryFunction DWin32CodeSeg::Lookup(TInt aOrdinal)
	{
	if (iModule >= 0)
		return (TLibraryFunction)HostedModuleExport(iModule, aOrdinal);
	if (aOrdinal < 0 || (aOrdinal == 0 && !(iAttr & ECodeSegAttNmdExpData)))
		return NULL;
	TInt count;
	const TLinAddr* dir;
	if (iRam)
		{
		count = iRamExportDirCount;
		dir = (const TLinAddr*)iRamExportDir;
		}
	else if (iRomImage)
		{
		const TRomImageHeader& h = *(const TRomImageHeader*)iRomImage;
		count = h.iExportDirCount;
		dir = (const TLinAddr*)h.iExportDir;
		}
	else
		return NULL;
	if (!dir || aOrdinal > count)
		return NULL;
	TLibraryFunction f = (TLibraryFunction)dir[aOrdinal - 1];		// ordinal 0: the word before the directory
	if ((TLinAddr)f == (TLinAddr)iFileEntryPoint)
		f = NULL;
	__KTRACE_OPT(KDLL,Kern::Printf("DWin32CodeSeg::Lookup(%d)->%08x", aOrdinal, f));
	return f;
	}

// as the phone memory model (pcodeseg.cpp): the loaded code segment of a ROM image, by its code address.
// Bug 2026-11-12: NULL (Win32), so the loader never found the running EKERN as ELOCD.LDD's dependency
// and tried to create it (Fserv fault 33). Regression: kn_efile.
DCodeSeg* DCodeSeg::FindRomCode(const TAny* aRomImgHdr)
	{
	const TRomImageHeader& rih = *(const TRomImageHeader*)aRomImgHdr;
	DCodeSeg* s = CodeSegsByAddress.Find(rih.iCodeAddress);
	__KTRACE_OPT(KDLL, Kern::Printf("FindRomCode hdr %08x code %08x -> %08x", aRomImgHdr, rih.iCodeAddress, s));
	return s;
	}

void DWin32CodeSeg::InitData()
	{
	}

TUint32 HostedCodeSegMemoryInfos;		// kn_efile

// as DEpocCodeSeg::GetMemoryInfo (pcodeseg.cpp): code, constant data and data of a ROM image or RAM-loaded
// segment (RLibrary::GetRamSizes, RProcess::GetMemoryInfo). Gap found 2026-11-12: KErrNotSupported (the Win32
// emulator's answer), while the 808 asks ~1500 times by 90 s (kn_efile notes the count).
TInt DWin32CodeSeg::GetMemoryInfo(TModuleMemoryInfo& aInfo, DProcess*)
	{
	TUint32 code, text, size, data, dsize, bsize;
	if (iRomImage && iModule < 0)
		{
		const TRomImageHeader& h = *(const TRomImageHeader*)iRomImage;
		code = h.iCodeAddress; text = h.iTextSize; size = h.iCodeSize;
		data = h.iDataBssLinearBase; dsize = h.iDataSize; bsize = h.iBssSize;
		}
	else if (iRam)
		{
		code = iRamCodeRun; text = iRamTextSize; size = iRamCodeSize;
		data = iRamDataRun; dsize = iRealDataSize; bsize = iRealBssSize;
		}
	else
		return KErrNotSupported;		// a built-in (hosted) module: no image layout
	aInfo.iCodeBase = code;
	aInfo.iCodeSize = text;
	aInfo.iConstDataSize = size - text;
	aInfo.iConstDataBase = size > text ? code + text : 0;
	aInfo.iInitialisedDataBase = data;
	aInfo.iInitialisedDataSize = dsize;
	aInfo.iUninitialisedDataSize = bsize;
	aInfo.iUninitialisedDataBase = data + dsize;
	++HostedCodeSegMemoryInfos;
	return KErrNone;
	}

void DWin32CodeSeg::Info(TCodeSegCreateInfo& aInfo)
	{
	if (iRomImage)
		{
		const TRomImageHeader& h = *(const TRomImageHeader*)iRomImage;
		aInfo.iTextSize = h.iTextSize;
		aInfo.iCodeSize = h.iCodeSize;
		aInfo.iDataSize = h.iDataSize;
		aInfo.iBssSize = h.iBssSize;
		aInfo.iTotalDataSize = h.iTotalDataSize;
		aInfo.iExportDir = h.iExportDir;
		aInfo.iExportDirCount = h.iExportDirCount;
		// as the phone memory model (DEpocCodeSeg::Info, pcodeseg.cpp): the *code* address. Bug
		// 2026-11-12: the image header's address was reported; the 9.2 loader compares it with the ROM
		// image of a dependency (EKERN) and refused ELOCD.LDD (Fserv fault 33). Regression: kn_efile.
		aInfo.iCodeLoadAddress = h.iCodeAddress;
		aInfo.iCodeRunAddress = h.iCodeAddress;
		aInfo.iDataLoadAddress = h.iDataAddress;
		aInfo.iDataRunAddress = h.iDataBssLinearBase;
		aInfo.iExceptionDescriptor = h.iExceptionDescriptor;
		}
	else if (iRam)
		{
		aInfo.iTextSize = iRamTextSize;
		aInfo.iCodeSize = iRamCodeSize;
		aInfo.iDataSize = iRealDataSize;
		aInfo.iBssSize = iRealBssSize;
		aInfo.iTotalDataSize = iRealDataSize + iRealBssSize;
		aInfo.iExportDir = iRamExportDir;
		aInfo.iExportDirCount = iRamExportDirCount;
		aInfo.iCodeLoadAddress = iRamCodeRun;
		aInfo.iCodeRunAddress = iRamCodeRun;
		aInfo.iDataLoadAddress = iRamDataLoad;
		aInfo.iDataRunAddress = iRamDataRun;
		aInfo.iExceptionDescriptor = iRamExceptionDescriptor;
		}
	DCodeSeg::Info(aInfo);
	}

// as the phone memory model (pcodeseg.cpp): the image's exception index (C++ unwinding, User::Leave)
TLinAddr DCodeSeg::ExceptionDescriptor()
	{
	DWin32CodeSeg* s = (DWin32CodeSeg*)this;
	if (s->iRam)
		return s->iRamExceptionDescriptor;
	if (s->iRomImage && s->iModule < 0)
		return ((const TRomImageHeader*)s->iRomImage)->iExceptionDescriptor;
	return 0;
	}

// as the phone memory model (pcodeseg.cpp): names are used as the loader gives them (the Win32 emulator
// prefixed Z:\sys\bin to bare names)
void P::NormalizeExecutableFileName(TDes&)
	{
	}

// as memmodel/epoc/putils.cpp (EPL, Nokia): process creation info from a ROM image header
EXPORT_C void Epoc::RomProcessInfo(TProcessCreateInfo& aInfo, const TRomImageHeader& a)
	{
	aInfo.iUids=*(const TUidType*)&a.iUid1;
	aInfo.iCodeSize=a.iCodeSize;
	aInfo.iTextSize=a.iTextSize;
	aInfo.iDataSize=a.iDataSize;
	aInfo.iBssSize=a.iBssSize;
	aInfo.iTotalDataSize=a.iTotalDataSize;
	aInfo.iEntryPtVeneer=a.iEntryPoint;
	aInfo.iFileEntryPoint=a.iEntryPoint;
	aInfo.iDepCount=a.iDllRefTable ? a.iDllRefTable->iNumberOfEntries : 0;
	aInfo.iExportDir=a.iExportDir;
	aInfo.iExportDirCount=a.iExportDirCount;
	aInfo.iCodeLoadAddress=(TLinAddr)&a;
	aInfo.iCodeRunAddress=a.iCodeAddress;
	aInfo.iDataLoadAddress=a.iDataAddress;
	aInfo.iDataRunAddress=a.iDataBssLinearBase;
	aInfo.iExceptionDescriptor = a.iExceptionDescriptor;
	aInfo.iHeapSizeMin=a.iHeapSizeMin;
	aInfo.iHeapSizeMax=a.iHeapSizeMax;
	aInfo.iStackSize=a.iStackSize;
	aInfo.iPriority=a.iPriority;
	aInfo.iHandle=NULL;
	aInfo.iS = a.iS;
	aInfo.iModuleVersion = a.iModuleVersion;
	if (a.iFlags&KRomImageFlagsKernelMask)
		aInfo.iAttr=ECodeSegAttKernel;
	else
		aInfo.iAttr=ECodeSegAttGlobal;
	if (a.iFlags&KRomImageFlagFixedAddressExe)
		aInfo.iAttr|=ECodeSegAttFixed;
	aInfo.iAttr &= ~ECodeSegAttABIMask;
	aInfo.iAttr |= (a.iFlags & KRomImageABIMask);
	if(a.iFlags&KRomImageSMPSafe)
		aInfo.iAttr |= ECodeSegAttSMPSafe;
	aInfo.iClientHandle = KCurrentThreadHandle;
	aInfo.iClientProcessHandle = 0;
	aInfo.iFinalHandle = 0;
	aInfo.iOwnerType = EOwnerProcess;
	aInfo.iFlags &= ~(TProcessCreateInfo::EDataPagingMask);
	if(a.iFlags&KRomImageFlagDataPaged)
		aInfo.iFlags |= TProcessCreateInfo::EDataPaged;
	if(a.iFlags&KRomImageFlagDataUnpaged)
		aInfo.iFlags |= TProcessCreateInfo::EDataUnpaged;
	}

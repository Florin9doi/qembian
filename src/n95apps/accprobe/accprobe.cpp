// accprobe.exe: what user code may touch (hosted-arm64 P0.6, docs/hosted-eka2/arm64/p0-facts.md; plan section 3.4).
// Each probe runs in a thread of its own; the probe's exit (Kill 0 = it ran through; Panic KERN-EXEC 3 = the access
// faulted) is printed as one line:  ACCPROBE: <probe> <addr> exit=<type> <category> <reason>
// The phone's MMU (QEMU board) and the native hosted engine answer differently; the translator must answer as the
// phone. Original work.
//   accprobe [KERNADDR]      KERNADDR: a kernel data address (hex, default c8000000)
#include <e32std.h>
#include <e32base.h>
#include <e32debug.h>

static TUint32 KernAddr = 0xc8000000u;
static TUint32 RomAddr = 0x80000000u;
static TUint32 DataWord = 0x12345678u;		// the EXE's own .data
static RChunk CodeChunk;

typedef TInt (*TFn)();
static const TUint32 KRetArm[2] = { 0xe3a0002au, 0xe12fff1eu };	// mov r0, #42; bx lr

static void PlaceRet(TUint32* aAt)
	{
	aAt[0] = KRetArm[0];
	aAt[1] = KRetArm[1];
	User::IMB_Range(aAt, aAt + 2);
	}

static TInt Probe(TAny* aWhich)
	{
	switch ((TInt)aWhich)
		{
	case 0:	// read kernel data
		return *(volatile TUint32*)KernAddr == 0xdeadbeefu ? 1 : 0;
	case 1:	{ // write kernel data: the same value back (harmless where it succeeds)
		volatile TUint32* p = (volatile TUint32*)KernAddr;
		*p = *p;
		return 0; }
	case 2:	{ // execute from the heap (a plain RW data page)
		TUint32* h = (TUint32*)User::Alloc(64);
		PlaceRet(h);
		return ((TFn)h)() == 42 ? 0 : 1; }
	case 3:	{ // execute from the stack
		TUint32 s[4];
		PlaceRet(s);
		return ((TFn)s)() == 42 ? 0 : 1; }
	case 4:	{ // execute from the EXE's .data
		static TUint32 d[4] = { 1, 2, 3, 4 };
		PlaceRet(d);
		return ((TFn)d)() == 42 ? 0 : 1; }
	case 5:	{ // execute from a local code chunk (RChunk::CreateLocalCode: allowed on the phone)
		TUint32* c = (TUint32*)CodeChunk.Base();
		PlaceRet(c);
		return ((TFn)c)() == 42 ? 0 : 1; }
	case 6:	{ // write to this EXE's own (loaded, read-only) code
		volatile TUint32* p = (volatile TUint32*)((TUint32)&Probe & ~3u);
		*p = *p;
		return 0; }
	case 7:	// read the ROM (allowed)
		return *(volatile TUint32*)RomAddr == 0xdeadbeefu ? 1 : 0;
	case 8:	// read an unmapped page (control: must fault everywhere)
		return *(volatile TUint32*)0x00001000u;
	case 9:	{ // jump to an unmapped page
		return ((TFn)0x00002000u)(); }
	case 10: // read the EXE's own .data (control)
		return DataWord == 0x12345678u ? 0 : 1;
		}
	return 0;
	}

static const char* const KNames[] = { "kernel-read", "kernel-write", "exec-heap", "exec-stack", "exec-exedata",
                                      "exec-codechunk", "write-own-code", "rom-read", "unmapped-read",
                                      "unmapped-jump", "exedata-read" };

static void RunOne(TInt aWhich)
	{
	RThread t;
	TBuf<32> name;
	name.Format(_L("accprobe%d"), aWhich);
	TInt r = t.Create(name, Probe, 0x4000, NULL, (TAny*)aWhich);
	if (r != KErrNone)
		{
		RDebug::Printf("ACCPROBE: %s create failed %d", KNames[aWhich], r);
		return;
		}
	TRequestStatus st;
	t.Logon(st);
	User::SetJustInTime(EFalse);
	t.Resume();
	User::WaitForRequest(st);
	TExitCategoryName cat = t.ExitCategory();
	TBuf8<32> cat8;
	cat8.Copy(cat);
	cat8.ZeroTerminate();
	const char* type = t.ExitType() == EExitKill ? "kill" : t.ExitType() == EExitPanic ? "panic" :
	                   t.ExitType() == EExitTerminate ? "terminate" : "pending";
	RDebug::Printf("ACCPROBE: %s exit=%s %s %d", KNames[aWhich], type, cat8.Ptr(), t.ExitReason());
	t.Close();
	}

TInt E32Main()
	{
	TBuf<16> arg;
	User::CommandLine(arg);
	TLex lex(arg);
	TUint32 a;
	if (lex.Val(a, EHex) == KErrNone)
		KernAddr = a;
	TInt r = CodeChunk.CreateLocalCode(0x1000, 0x1000);
	RDebug::Printf("ACCPROBE: start kernel %08x rom %08x codechunk %d at %08x heap %08x stack ~%08x exedata %08x code %08x",
	               KernAddr, RomAddr, r, r == KErrNone ? (TUint32)CodeChunk.Base() : 0, (TUint32)User::Alloc(4),
	               (TUint32)&arg, (TUint32)&DataWord, (TUint32)&Probe);
	for (TInt i = 0; i < (TInt)(sizeof KNames / sizeof KNames[0]); ++i)
		RunOne(i);
	RDebug::Printf("ACCPROBE: done");
	return 0;
	}

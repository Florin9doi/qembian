// ehprobe: the clang exception path on a phone (tools/clang/symbian-clang.sh SC_EXCEPTIONS=1, the template's
// clean-room personality in tools/clang/rt/ehabi.c). A Leave is a C++ throw on 9.x (__LEAVE_EQUALS_THROW__).
// Checks: TRAP catches User::Leave(-7); a destructor runs while a Leave unwinds through its frame; a Leave
// from a nested call two frames down; a second TRAP after the first (state restored). Exit value = number of
// failed checks (0 = all passed); also C:\ehprobe.txt. Run: sydb rerun build/n95apps/ehprobe.exe --wait 10
#include <e32base.h>
#include <f32file.h>

static TInt gDtors = 0;
struct TGuard { ~TGuard() { gDtors++; } };

static void __attribute__((noinline)) LeaveDeep(TInt aDepth, TInt aCode)
	{
	TGuard g;
	if (aDepth == 0)
		User::Leave(aCode);
	LeaveDeep(aDepth - 1, aCode);
	}

static TInt Run(TDes8& aLog)
	{
	TInt fails = 0;
	TRAPD(r1, User::Leave(-7));
	aLog.AppendFormat(_L8("leave -7 trapped as %d\n"), r1); if (r1 != -7) fails++;
	gDtors = 0;
	TRAPD(r2, LeaveDeep(2, -18));
	aLog.AppendFormat(_L8("nested leave -18 trapped as %d, %d destructors\n"), r2, gDtors);
	if (r2 != -18) fails++;
	if (gDtors != 3) fails++;
	TRAPD(r3, { TGuard g; });
	aLog.AppendFormat(_L8("no leave: %d\n"), r3); if (r3 != KErrNone) fails++;
	return fails;
	}

GLDEF_C TInt E32Main()
	{
	CTrapCleanup* cleanup = CTrapCleanup::New();
	TBuf8<256> log;
	TInt fails = Run(log);
	log.AppendFormat(_L8("failures %d\n"), fails);
	RFs fs;
	if (fs.Connect() == KErrNone)
		{
		RFile f;
		if (f.Replace(fs, _L("C:\\ehprobe.txt"), EFileWrite) == KErrNone) { f.Write(log); f.Close(); }
		fs.Close();
		}
	delete cleanup;
	return fails;
	}

// ---- startup glue (as dafs.cpp/dbset.cpp: devagent's startup.s branches here; exception globals for the throw) ----
struct SDaThreadCreateInfo { TAny* iHandle; TInt iType; TThreadFunction iFunction; TAny* iPtr; };
struct SStdEpocThreadCreateInfo;
IMPORT_C TInt DaSetupThreadHeap(TBool, SStdEpocThreadCreateInfo&)
    asm("_ZN8UserHeap15SetupThreadHeapEiR24SStdEpocThreadCreateInfo");
IMPORT_C void DaExceptionsGlobals(TAny*) asm("_ZN23TCppRTExceptionsGlobalsC1Ev");


extern "C" void DaRunThread(TBool aNotFirst, SDaThreadCreateInfo& aInfo)
    {
    TUint64 exceptionGlobals[64];
    TInt r = DaSetupThreadHeap(aNotFirst, (SStdEpocThreadCreateInfo&)aInfo);
    if (r == KErrNone)
        {
        DaExceptionsGlobals(exceptionGlobals);
        if (aNotFirst)
            r = (*aInfo.iFunction)(aInfo.iPtr);
        else
            { User::InitProcess(); r = E32Main(); }
        }
    User::Exit(r);
    }
extern "C" void DaInvariant() { User::Invariant(); }
extern "C" void DaHandleException(TAny* aInfo) { User::HandleException(aInfo); }

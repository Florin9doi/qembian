// capask.exe: capability / IPC reachability probe for the stock N95 (RM-320).
//
// It is deliberately built with NO capabilities (see build.sh).  For each service it
// creates a session and calls the first opcodes with no arguments, logging the result
// through RDebug ("CAPASK:"), i.e. the serial log / sydb log.
//
// The interesting target is !ABServer: the stock sbengine.exe policy allows connect and
// opcodes 0..10 without a capability check.  InstallServer is expected to fail with
// KErrPermissionDenied / KERN-EXEC because its CustomSecurityTest requires TrustedUI.
//
// This is a probe, not a fuzzer.  It is intentionally small so it can be run on a real
// phone as a self-signed SIS and its output read from the serial log.

#include <e32base.h>
#include <e32debug.h>

// ------------------------------------------------------------------------------------------------
// logging

static void LogLine(const TDesC& aLine)
	{
	RDebug::Print(_L("CAPASK: %S"), &aLine);
	}

static void LogNum(const TDesC& aWhat, TInt aValue)
	{
	TBuf<256> b;
	b.Format(_L("%S -> %d"), &aWhat, aValue);
	LogLine(b);
	}

// ------------------------------------------------------------------------------------------------
// raw session

class RCapSession : public RSessionBase
	{
public:
	TInt Open(const TDesC& aName)
		{
		return CreateSession(aName, TVersion(0, 0, 0), 1);
		}
	TInt Open(const TDesC& aName, const TVersion& aVersion)
		{
		return CreateSession(aName, aVersion, 1);
		}
	TInt Call(TInt aFn)
		{
		return SendReceive(aFn);
		}
	TInt Call(TInt aFn, const TIpcArgs& aArgs)
		{
		return SendReceive(aFn, aArgs);
		}
	};

static TBool OpenService(const TDesC& aName, RCapSession& aSession)
	{
	TInt r = aSession.Open(aName);
	TBuf<128> b;
	b.Format(_L("connect %S"), &aName);
	LogNum(b, r);
	if (r != KErrNone)
		{
		aSession.Close();
		return EFalse;
		}
	return ETrue;
	}

static TBool OpenServiceV(const TDesC& aName, const TVersion& aVersion, RCapSession& aSession)
	{
	TInt r = aSession.Open(aName, aVersion);
	TBuf<160> b;
	b.Format(_L("connect %S v%d.%d.%d"), &aName, aVersion.iMajor, aVersion.iMinor, aVersion.iBuild);
	LogNum(b, r);
	if (r != KErrNone)
		{
		aSession.Close();
		return EFalse;
		}
	return ETrue;
	}

static void LogDesc8(const TDesC& aLabel, const TDesC8& aData)
	{
	TBuf<256> hex;
	TInt n = aData.Length();
	if (n > 16)
		n = 16;
	for (TInt i = 0; i < n; ++i)
		{
		TBuf<4> h;
		h.Format(_L("%02x"), aData[i]);
		hex.Append(h);
		}
	TBuf<300> b;
	b.Format(_L("%S len=%d data=%S"), &aLabel, aData.Length(), &hex);
	LogLine(b);
	}

static void CallFn(RCapSession& aSession, const TDesC& aName, TInt aFn, TInt aArgKind)
	{
	TInt r = KErrNone;
	switch (aArgKind)
		{
	case 0:
		r = aSession.Call(aFn);
		break;
	case 1:
		r = aSession.Call(aFn, TIpcArgs((TInt)0));
		break;
	case 2:
		r = aSession.Call(aFn, TIpcArgs((TInt)0, (TInt)0));
		break;
	default:
		r = aSession.Call(aFn, TIpcArgs((TInt)0, (TInt)0, (TInt)0, (TInt)0));
		break;
		}

	TBuf<160> b;
	b.Format(_L("%S fn %d arg%d"), &aName, aFn, aArgKind);
	LogNum(b, r);
	}

// Probe one service.  aMaxFn is inclusive.  aArgKind: 0 = no args, 1 = one int,
// 2 = two ints, 3 = four ints.
static TBool StartExe(const TDesC& aPath)
	{
	RProcess p;
	TInt r = p.Create(aPath, _L(""));
	TBuf<192> b;
	b.Format(_L("start %S"), &aPath);
	LogNum(b, r);
	if (r == KErrNone)
		{
		p.Resume();
		p.Close();
		User::After(500000);		// let CServer2 announce its name
		return ETrue;
		}
	return EFalse;
	}

static void TryVersion(const TDesC& aName, TInt aMajor, TInt aMinor, TInt aBuild)
	{
	RCapSession s;
	TInt r = s.Open(aName, TVersion(aMajor, aMinor, aBuild));
	TBuf<160> b;
	b.Format(_L("connect %S v%d.%d.%d"), &aName, aMajor, aMinor, aBuild);
	LogNum(b, r);
	s.Close();
	}

static void ProbeService(const TDesC& aName, TInt aMaxFn, TInt aArgKind)
	{
	RCapSession s;
	if (!OpenService(aName, s))
		return;

	for (TInt fn = 0; fn <= aMaxFn; ++fn)
		{
		CallFn(s, aName, fn, aArgKind);
		User::After(20000);			// 20 ms; keeps the serial log readable
		}
	s.Close();
	}

// ------------------------------------------------------------------------------------------------
// services

_LIT(KFileServer, "!FileServer");
_LIT(KLoader, "!Loader");
_LIT(KABServer, "!ABServer");
_LIT(KSBEServer, "!SBEServer");
_LIT(KInstallServer, "!InstallServer");
_LIT(KSisRegistryServer, "!SisRegistryServer");
_LIT(KCentralRepository, "!CentralRepository");
_LIT(KEComServer, "!ecomserver");
_LIT(KFeatMgrServer, "!FeatMgrServer");
_LIT(KHWRMServer, "!HWRMServer");
_LIT(KSisLauncherServer, "!SisLauncherServer");
_LIT(KBackupSrv, "BackupSrv");
_LIT(KStarterServer, "StarterServer");

static void CallAB(RCapSession& aSession, TInt aFn, TInt aShape)
	{
	TInt r = KErrNone;
	TBuf8<512> d1;
	TBuf8<512> d2;
	TBuf8<512> d3;
	TBuf16<128> w1;
	switch (aShape)
		{
	case 0:		// no arguments
		r = aSession.Call(aFn);
		break;
	case 1:		// one integer
		r = aSession.Call(aFn, TIpcArgs((TInt)0));
		break;
	case 2:		// two integers
		r = aSession.Call(aFn, TIpcArgs((TInt)0, (TInt)0));
		break;
	case 3:		// four integers
		r = aSession.Call(aFn, TIpcArgs((TInt)0, (TInt)0, (TInt)0, (TInt)0));
		break;
	case 4:		// one writable 8-bit descriptor
		r = aSession.Call(aFn, TIpcArgs(&d1));
		break;
	case 5:		// two writable 8-bit descriptors
		r = aSession.Call(aFn, TIpcArgs(&d1, &d2));
		break;
	case 6:		// descriptor + integer
		r = aSession.Call(aFn, TIpcArgs(&d1, (TInt)0));
		break;
	case 7:		// integer + descriptor
		r = aSession.Call(aFn, TIpcArgs((TInt)0, &d1));
		break;
	case 8:		// one writable 16-bit descriptor
		r = aSession.Call(aFn, TIpcArgs(&w1));
		break;
	case 9:		// integer + two writable descriptors (abclient op0)
		r = aSession.Call(aFn, TIpcArgs((TInt)0, &d1, &d2));
		break;
	case 10:	// integer + two descriptors + integer
		r = aSession.Call(aFn, TIpcArgs((TInt)0, &d1, &d2, (TInt)0));
		break;
	case 11:	// descriptor + descriptor + handle (old, incorrect reading of 0x124)
		{
		TIpcArgs args(&d1, &d2, (TInt)0);
		args.iFlags = 0x124;		// EDes8, EDes8, EHandle
		r = aSession.Call(aFn, args);
		}
		break;
	case 12:	// three writable 8-bit descriptors (correct reading of abclient 0x124)
		r = aSession.Call(aFn, TIpcArgs(&d1, &d2, &d3));
		break;
	default:
		return;
		}

	TBuf<192> b;
	b.Format(_L("%S fn %d shape%d"), &KABServer, aFn, aShape);
	LogNum(b, r);

	if (aShape == 4 || aShape == 6 || aShape == 7)
		LogDesc8(_L("  arg0"), d1);
	else if (aShape == 5 || aShape == 9 || aShape == 10 || aShape == 12)
		{
		LogDesc8(_L("  arg0"), d1);
		LogDesc8(_L("  arg1"), d2);
		LogDesc8(_L("  arg2"), d3);
		}
	}

static void ProbeAB()
	{
	// CreateSession("!ABServer") does not start sbengine.exe by name on this build;
	// abclient.dll normally starts it.  Start it explicitly and then connect.
	StartExe(_L("z:\\sys\\bin\\sbengine.exe"));

	RCapSession s;
	if (!OpenService(KABServer, s))
		return;

	// Only the no-argument opcodes that we have verified not to kill the server.
	// op0/1/3..8 need exact abclient TIpcArgs shapes; a wrong shape makes sbengine
	// panic KERN-EXEC 46 on the process-isolation check, and every later request
	// returns KErrNotReady (-15).
	CallAB(s, 2, 0);		// state query (no arguments)
	User::After(20000);
	CallAB(s, 9, 0);		// abclient op9: no arguments
	User::After(20000);
	CallAB(s, 10, 0);		// abclient op10: no arguments
	User::After(20000);
	s.Close();
	}

static void StartSupport()
	{
	// CABServer loads BackupRestore/ECom plugins; in this image the supporting
	// servers are not all started by the boot.  Start the ones whose absence
	// turns !ABServer requests into KErrNotReady.
	StartExe(_L("z:\\sys\\bin\\EComServer.exe"));
	StartExe(_L("z:\\sys\\bin\\centralrepositorysrv.exe"));
	StartExe(_L("z:\\sys\\bin\\sisregistryserver.exe"));
	StartExe(_L("z:\\sys\\bin\\sislauncherserver.exe"));
	StartExe(_L("z:\\sys\\bin\\EikSrvs.exe"));
	StartExe(_L("z:\\sys\\bin\\installserver.exe"));
	StartExe(_L("z:\\sys\\bin\\sbengine.exe"));
	}

// One opcode, one process: if the shape is wrong, sbengine panics and the
// process is gone; the caller can then restart it and try the next shape.
static void ProbeABOne(TInt aFn, TInt aShape)
	{
	StartSupport();
	StartExe(_L("z:\\sys\\bin\\sbengine.exe"));
	RCapSession s;
	if (!OpenServiceV(KABServer, TVersion(1, 0, 0), s))
		return;
	CallAB(s, aFn, aShape);
	s.Close();
	}

static TInt ParseInt(const TDesC& aToken, TInt aDefault)
	{
	TLex lex(aToken);
	TInt v = aDefault;
	if (lex.Val(v) != KErrNone)
		return aDefault;
	return v;
	}

static TBool IsMode(const TDesC& aToken)
	{
	return aToken.CompareF(_L("ab")) == 0
		|| aToken.CompareF(_L("svc")) == 0
		|| aToken.CompareF(_L("connect")) == 0
		|| aToken.CompareF(_L("all")) == 0;
	}

// Command line (sydb run/rerun passes it to RProcess::Create):
//   capask.exe ab FN SHAPE
//   capask.exe svc NAME MAJOR MINOR BUILD FN SHAPE
//   capask.exe connect NAME MAJOR MINOR BUILD
//   capask.exe all
// With no recognised command the app runs the safe default matrix.
static TBool RunCommandLine()
	{
	TBuf<256> cmd;
	User::CommandLine(cmd);
	TBuf<300> lb;
	lb.Format(_L("cmd '%S'"), &cmd);
	LogLine(lb);

	TLex lex(cmd);
	TPtrC mode = lex.NextToken();
	if (!IsMode(mode))
		mode.Set(lex.NextToken());	// skip the executable path if present
	if (!IsMode(mode))
		return EFalse;

	if (mode.CompareF(_L("all")) == 0)
		return EFalse;			// caller runs ProbeAll()

	if (mode.CompareF(_L("ab")) == 0)
		{
		TInt fn = ParseInt(lex.NextToken(), -1);
		TInt shape = ParseInt(lex.NextToken(), 0);
		if (fn < 0)
			{
			LogLine(_L("ab: missing function number"));
			return ETrue;
			}
		ProbeABOne(fn, shape);
		return ETrue;
		}

	TPtrC name = lex.NextToken();
	if (name.Length() == 0)
		{
		LogLine(_L("missing service name"));
		return ETrue;
		}

	StartSupport();

	if (mode.CompareF(_L("connect")) == 0)
		{
		TInt major = ParseInt(lex.NextToken(), 0);
		TInt minor = ParseInt(lex.NextToken(), 0);
		TInt build = ParseInt(lex.NextToken(), 0);
		RCapSession s;
		OpenServiceV(name, TVersion(major, minor, build), s);
		s.Close();
		return ETrue;
		}

	// svc NAME MAJOR MINOR BUILD FN SHAPE
	TInt major = ParseInt(lex.NextToken(), 0);
	TInt minor = ParseInt(lex.NextToken(), 0);
	TInt build = ParseInt(lex.NextToken(), 0);
	TInt fn = ParseInt(lex.NextToken(), -1);
	TInt shape = ParseInt(lex.NextToken(), 0);
	if (fn < 0)
		{
		LogLine(_L("svc: missing function number"));
		return ETrue;
		}
	RCapSession s;
	if (!OpenServiceV(name, TVersion(major, minor, build), s))
		return ETrue;
	CallAB(s, fn, shape);
	s.Close();
	return ETrue;
	}

static void ProbeAll()
	{
	StartSupport();

	ProbeAB();

	// Secure backup engine and the installer gate.  Both are expected to fail at connect.
	ProbeService(KSBEServer, 1, 0);
	ProbeService(KInstallServer, 1, 0);

	// File server: opcode 0 is a privileged filesystem operation; it should return
	// KErrPermissionDenied rather than panic, proving the session is reachable.
	ProbeService(KFileServer, 2, 0);

	// Other reachable infrastructure servers.
	ProbeService(KSisRegistryServer, 1, 0);
	ProbeService(KCentralRepository, 1, 0);
	ProbeService(KEComServer, 1, 0);
	ProbeService(KFeatMgrServer, 1, 0);
	ProbeService(KHWRMServer, 1, 0);
	ProbeService(KSisLauncherServer, 1, 0);
	ProbeService(KBackupSrv, 1, 0);
	ProbeService(KLoader, 1, 0);
	ProbeService(KStarterServer, 1, 0);

	// A few servers rejected the 0.0.0 version probe; ask with the S60 3rd FP1
	// version normally used by their clients.
	TryVersion(KEComServer, 1, 0, 0);
	TryVersion(KCentralRepository, 1, 0, 0);
	TryVersion(KSisRegistryServer, 1, 0, 0);
	TryVersion(KSisLauncherServer, 1, 0, 0);
	TryVersion(KInstallServer, 1, 0, 0);
	TryVersion(KSBEServer, 1, 0, 0);
	}

// ------------------------------------------------------------------------------------------------
// entry point

GLDEF_C TInt E32Main()
	{
	LogLine(_L("start"));
	CTrapCleanup* cleanup = CTrapCleanup::New();

	RThread me;
	TBuf<128> b;
	b.Format(_L("self sid=0x%08x"), me.SecureId().iId);
	LogLine(b);

	if (!RunCommandLine())
		ProbeAll();

	delete cleanup;
	LogLine(_L("done"));
	return KErrNone;
	}

// Startup glue called from startup.s (same as dsbtest.cpp; see its comments).
struct SCapThreadCreateInfo
	{
	TAny* iHandle;
	TInt iType;
	TThreadFunction iFunction;
	TAny* iPtr;
	};
struct SStdEpocThreadCreateInfo;
IMPORT_C TInt CapSetupThreadHeap(TBool, SStdEpocThreadCreateInfo&)
	asm("_ZN8UserHeap15SetupThreadHeapEiR24SStdEpocThreadCreateInfo");

extern "C" void CapRunThread(TBool aNotFirst, SCapThreadCreateInfo& aInfo)
	{
	TInt r = CapSetupThreadHeap(aNotFirst, (SStdEpocThreadCreateInfo&)aInfo);
	if (r == KErrNone)
		{
		if (aNotFirst)
			r = (*aInfo.iFunction)(aInfo.iPtr);
		else
			{
			User::InitProcess();
			r = E32Main();
			}
		}
	User::Exit(r);
	}

extern "C" void CapInvariant() { User::Invariant(); }
extern "C" void CapHandleException(TAny* aInfo) { User::HandleException(aInfo); }

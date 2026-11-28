// dbset: force a column value in the N-Gage gamepurchase.db (Symbian DBMS).
// Usage: dbset.exe [value]   (default 2) -> UPDATE Game2/GamePackage SET installationStatus=value
// Logs to C:\dbset.log. Built with the devagent toolchain (runs on our platform).
// No TRAP/leaves at top level (this toolchain, like devagent): return codes only.
#include <e32std.h>
#include <e32base.h>
#include <f32file.h>
#include <d32dbms.h>

GLREF_C TInt Main();

// ---- startup glue (mirrors dafs.cpp; startup.s branches here) ----
struct SDaThreadCreateInfo { TAny* iHandle; TInt iType; TThreadFunction iFunction; TAny* iPtr; };
struct SStdEpocThreadCreateInfo;
IMPORT_C TInt DaSetupThreadHeap(TBool, SStdEpocThreadCreateInfo&)
    asm("_ZN8UserHeap15SetupThreadHeapEiR24SStdEpocThreadCreateInfo");
IMPORT_C void DaExceptionsGlobals(TAny*) asm("_ZN23TCppRTExceptionsGlobalsC1Ev");

GLDEF_C TInt E32Main() { return Main(); }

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

// ---- the work ----
_LIT(KDb,  "C:\\private\\20003B85\\gamepurchase.db");
_LIT(KLog, "C:\\dbset.log");

LOCAL_C void LogLine(RFile& f, const TDesC8& s) { f.Write(s); f.Write(_L8("\r\n")); f.Flush(); }

GLDEF_C TInt Main()
    {
    CTrapCleanup* tc = CTrapCleanup::New();   // DBMS internals use the CleanupStack
    RFs fs; TInt r = fs.Connect();
    if (r != KErrNone) { delete tc; return r; }
    RFile log;
    if (log.Replace(fs, KLog, EFileWrite) != KErrNone)
        log.Open(fs, KLog, EFileWrite);

    TInt value = 2;
    TBuf<64> cmd; User::CommandLine(cmd);
    TLex lex(cmd); lex.SkipSpace();
    if (!lex.Eos()) { TInt v; if (lex.Val(v) == KErrNone) value = v; }
    TBuf8<96> m; m.Format(_L8("dbset value=%d"), value); LogLine(log, m);

    RDbNamedDatabase db;
    r = db.Open(fs, KDb);
    m.Format(_L8("open r=%d"), r); LogLine(log, m);
    if (r == KErrNone)
        {
        TBuf<160> sql;
        sql.Format(_L("UPDATE Game2 SET installationStatus=%d"), value);
        TInt n = db.Execute(sql);
        m.Format(_L8("UPDATE Game2 r=%d"), n); LogLine(log, m);
        sql.Format(_L("UPDATE GamePackage SET installationStatus=%d"), value);
        n = db.Execute(sql);
        m.Format(_L8("UPDATE GamePackage r=%d"), n); LogLine(log, m);
        (void)db.Compact();
        db.Close();
        }
    log.Close();
    fs.Close();
    delete tc;
    return KErrNone;
    }

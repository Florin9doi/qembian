// loctest.exe: a location client for the host bridge's `location` service seen through the whole LBS stack
// (RPositioner -> eposserver -> lbsgpsagpspsy -> lbsgpslocmanager -> our agpsnpeintegmodule.dll -> hostbridged;
// docs/hostbridge/location.md). Original work.
//   loctest            both: the default proxy, then the GPS PSY (module 0x101fe98a)
//   loctest default    RPositioner::Open(server): the default proxy walks the priority list (AGPS PSY first)
//   loctest gps        RPositioner::Open(server, 0x101fe98a) with a TPositionSatelliteInfo (satellites, course)
//   loctest N          (a number) the GPS PSY, N fixes in a row (tracking at 1 s)
// Every result prints "LOCTEST: ..." (RDebug: the serial log); the end "LOCTEST: done pass=N fail=M".
#include <e32std.h>
#include <e32base.h>
#include <e32debug.h>
#include <lbs.h>
#include <lbssatellite.h>

static TInt Pass, Fail;
const TInt KGpsPsy = 0x101fe98a;
const TInt KTimeoutUs = 90000000;		// the first fix: the PSY starts the LBS stack and the GPS module on demand

static void Check(TBool aOk, const char* aWhat, TInt aV = 0)
	{
	aOk ? ++Pass : ++Fail;
	RDebug::Printf("LOCTEST: %s %s (%d)", aOk ? "ok" : "FAIL", aWhat, aV);
	}

static void Deg(const char* aWhat, TReal64 aV, char* aOut)	// RDebug::Printf has no %f
	{
	TInt64 u = (TInt64)((aV < 0 ? -aV : aV) * 1000000.0 + 0.5);
	TInt i = (TInt)(u / 1000000), f = (TInt)(u % 1000000);
	TPtr8 p((TUint8*)aOut, 0, 48);
	p.Format(_L8("%s=%s%d.%06d"), aWhat, aV < 0 ? "-" : "", i, f);
	p.ZeroTerminate();
	}

static void Print(const char* aWho, const TPositionInfo& aInfo)
	{
	TPosition pos;
	aInfo.GetPosition(pos);
	char la[48], lo[48];
	Deg("lat", pos.Latitude(), la);
	Deg("lon", pos.Longitude(), lo);
	TReal32 alt = pos.Altitude();
	TReal32 acc = pos.HorizontalAccuracy();
	TTime now;
	now.UniversalTime();
	TInt age = (TInt)((now.Int64() - pos.Time().Int64()) / 1000);	// the fix's time against the phone's clock, ms
	RDebug::Printf("LOCTEST: fix %s %s %s alt %d m hacc %d m module 0x%x age %d ms", aWho, la, lo,
		Math::IsNaN(alt) ? -9999 : (TInt)alt, Math::IsNaN(acc) ? -1 : (TInt)acc, aInfo.ModuleId().iUid, age);
	}

// one fix; aWait us at most; KErrNone with aInfo filled
static TInt Fix(RPositioner& aPos, TPositionInfoBase& aInfo, TInt aWait)
	{
	TRequestStatus s;
	aPos.NotifyPositionUpdate(aInfo, s);
	RTimer t;
	t.CreateLocal();
	TRequestStatus ts;
	t.After(ts, aWait);
	User::WaitForRequest(s, ts);
	if (s == KRequestPending)
		{
		aPos.CancelRequest(EPositionerNotifyPositionUpdate);
		User::WaitForRequest(s);
		t.Close();
		return KErrTimedOut;
		}
	t.Cancel();
	User::WaitForRequest(ts);
	t.Close();
	return s.Int();
	}

static TInt OpenPositioner(RPositionServer& aSrv, RPositioner& aPos, TBool aGps)
	{
	TInt r = aGps ? aPos.Open(aSrv, TPositionModuleId::Uid(KGpsPsy)) : aPos.Open(aSrv);
	if (r != KErrNone)
		return r;
	r = aPos.SetRequestor(CRequestor::ERequestorService, CRequestor::EFormatApplication, _L("loctest"));
	return r;
	}

static void Default(RPositionServer& aSrv)
	{
	RPositioner pos;
	TInt r = OpenPositioner(aSrv, pos, EFalse);
	Check(r == KErrNone, "open default proxy + requestor", r);
	if (r != KErrNone)
		return;
	TPositionInfo info;
	r = Fix(pos, info, KTimeoutUs);
	Check(r == KErrNone, "default proxy: a fix", r);
	if (r == KErrNone)
		Print("default", info);
	pos.Close();
	}

static void Gps(RPositionServer& aSrv, TInt aCount)
	{
	TPositionModuleInfo mi;
	TInt r = aSrv.GetModuleInfoById(TPositionModuleId::Uid(KGpsPsy), mi);
	TBuf<64> name;
	if (r == KErrNone)
		mi.GetModuleName(name);
	TBuf8<64> n8;
	n8.Copy(name);
	n8.ZeroTerminate();
	RDebug::Printf("LOCTEST: module 0x%x info %d available %d name %s", KGpsPsy, r, r == KErrNone ? mi.IsAvailable() : -1,
		n8.Ptr());
	RPositioner pos;
	r = OpenPositioner(aSrv, pos, ETrue);
	Check(r == KErrNone, "open GPS PSY 0x101fe98a + requestor", r);
	if (r != KErrNone)
		return;
	if (aCount > 1)
		{
		TPositionUpdateOptions o;
		o.SetUpdateInterval(TTimeIntervalMicroSeconds(1000000));
		o.SetUpdateTimeOut(TTimeIntervalMicroSeconds(KTimeoutUs));
		o.SetAcceptPartialUpdates(EFalse);
		Check(pos.SetUpdateOptions(o) == KErrNone, "tracking 1 s");
		}
	for (TInt i = 0; i < aCount; i++)
		{
		TPositionSatelliteInfo info;
		r = Fix(pos, info, KTimeoutUs);
		Check(r == KErrNone, "GPS PSY: a fix", r);
		if (r != KErrNone)
			break;
		Print("gps", info);
		TCourse c;
		info.GetCourse(c);
		TReal32 sp = c.Speed(), hd = c.Heading();
		RDebug::Printf("LOCTEST: course speed %d cm/s heading %d deg sats %d used %d hdop x100 %d", Math::IsNaN(sp) ? -1 :
			(TInt)(sp * 100), Math::IsNaN(hd) ? -1 : (TInt)hd, info.NumSatellitesInView(), info.NumSatellitesUsed(),
			Math::IsNaN(info.HorizontalDoP()) ? -1 : (TInt)(info.HorizontalDoP() * 100));
		}
	pos.Close();
	}

static void MainL()
	{
	TBuf<32> arg;
	User::CommandLine(arg);
	RPositionServer srv;
	TInt r = srv.Connect();
	Check(r == KErrNone, "connect position server", r);
	if (r != KErrNone)
		return;
	TLex lex(arg);
	TInt n = 0;
	if (arg.Length() && lex.Val(n) == KErrNone && n > 0)
		Gps(srv, n);
	else
		{
		if (arg.Length() == 0 || arg == _L("default"))
			Default(srv);
		if (arg.Length() == 0 || arg == _L("gps"))
			Gps(srv, 1);
		}
	srv.Close();
	}

TInt E32Main()
	{
	CTrapCleanup* tc = CTrapCleanup::New();
	TRAPD(r, MainL());
	if (r != KErrNone)
		Check(EFalse, "left", r);
	RDebug::Printf("LOCTEST: done pass=%d fail=%d", Pass, Fail);
	delete tc;
	return KErrNone;
	}

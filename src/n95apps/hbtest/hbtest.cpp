// hbtest.exe: the host bridge seen from a Symbian program (RHostBridge in hostbridge.dll -> hostbridge.ldd ->
// syborg-hostbridge -> hostbridged's built-in echo and clock services). docs/hosted-eka2/host-bridge.md.
//   hbtest            (capability PowerMgmt: it kills its child) open/request/overflow/oversize/cancel/notify/clock checks, then a child process killed while
//                     its request is outstanding (the daemon log shows its channel closed)
//   hbtest offline    the daemon is not running: Open succeeds, requests complete with KErrNotReady
//   hbtest child      (started by hbtest) opens echo, sends a 10 s delayed request, waits
// Every check prints "HBTEST: ok|FAIL ..." (RDebug: the serial log), the end "HBTEST: done pass=N fail=M".
#include <e32std.h>
#include <e32base.h>
#include <e32debug.h>
#include "hostbridge.h"

static TInt Pass, Fail;
static void Check(TBool aOk, const char* aWhat, TInt aV = 0)
	{
	aOk ? ++Pass : ++Fail;
	RDebug::Printf("HBTEST: %s %s (%d)", aOk ? "ok" : "FAIL", aWhat, aV);
	}

static TInt WaitMs(TRequestStatus& aS, TInt aMs)		// the status's value, or KRequestPending after aMs
	{
	RTimer t;
	t.CreateLocal();
	TRequestStatus ts;
	t.After(ts, aMs * 1000);
	User::WaitForRequest(aS, ts);
	if (ts == KRequestPending)
		{
		t.Cancel();
		User::WaitForRequest(ts);
		}
	t.Close();
	return aS.Int();
	}

static void Online()
	{
	RHostBridge none;
	Check(none.Open(_L8("nosuch")) == KErrNotFound, "open of an unknown service: KErrNotFound");
	RHostBridge b;
	TInt r = b.Open(_L8("echo"));
	Check(r == KErrNone, "open echo", r);
	if (r != KErrNone)
		return;
	Check(b.State() == (EHbStateConnected | EHbStateOpen), "state: connected and open", b.State());
	TBuf8<64> out;
	TRequestStatus s;
	TInt id = b.Request(1, _L8("hello bridge"), out, s);
	Check(id > 0, "request id", id);
	Check(WaitMs(s, 3000) == KErrNone && out == _L8("hello bridge"), "echo reply", s.Int());

	TBuf8<4> small;
	b.Request(1, _L8("too long for it"), small, s);
	Check(WaitMs(s, 3000) == KErrOverflow && small == _L8("too "), "reply longer than the buffer: cut, KErrOverflow", s.Int());

	HBufC8* big = HBufC8::New(KHostBridgeMaxPayload + 1);
	big->Des().SetLength(KHostBridgeMaxPayload + 1);
	r = b.Request(1, *big, out, s);
	Check(r == KErrTooBig && s == KErrTooBig, "oversize request: KErrTooBig at once", r);
	big->Des().SetLength(KHostBridgeMaxPayload);
	big->Des().Fill('q');
	HBufC8* back = HBufC8::New(KHostBridgeMaxPayload);
	TPtr8 bp = back->Des();
	b.Request(1, *big, bp, s);
	Check(WaitMs(s, 3000) == KErrNone && *back == *big, "an 8 KB payload both ways", s.Int());
	delete big;
	delete back;

	// cancel: a reply delayed 400 ms, cancelled at once; its late reply must not complete anything
	TBuf8<16> d;
	d.SetLength(4);
	*(TUint32*)d.Ptr() = 400;
	d.Append(_L8("late"));
	id = b.Request(2, d, out, s);
	Check(b.Cancel(id) == KErrNone, "cancel accepted", id);
	Check(s == KErrCancel, "cancelled request completed at once with KErrCancel", s.Int());
	User::WaitForRequest(s);
	Check(b.Cancel(id) == KErrNotFound, "a second cancel: KErrNotFound");
	TRequestStatus s2;
	b.Request(1, _L8("after"), out, s2);
	Check(WaitMs(s2, 3000) == KErrNone && out == _L8("after"), "the next request works", s2.Int());
	User::After(600000);					// the late reply arrives now and is dropped
	b.Request(1, _L8("still"), out, s2);
	Check(WaitMs(s2, 3000) == KErrNone && out == _L8("still"), "after the late reply: nothing confused", s2.Int());

	// notify: echo op 3 sends the payload back as a notification
	TBuf8<64> nb;
	TRequestStatus ns;
	b.Notify(nb, ns);
	Check(ns == KRequestPending, "notify pending");
	b.Request(3, _L8("note"), s);
	Check(WaitMs(s, 3000) == KErrNone, "op 3 replied", s.Int());
	Check(WaitMs(ns, 3000) == KErrNone && nb.Length() == (TInt)sizeof(THostBridgeNotice) + 4, "notify completed", ns.Int());
	const THostBridgeNotice* n = (const THostBridgeNotice*)nb.Ptr();
	Check(n->iOp == 3 && nb.Mid(sizeof(THostBridgeNotice)) == _L8("note"), "notify carries op 3 and the payload", n->iOp);
	b.Request(3, _L8("queued"), s);			// no Notify outstanding: kept until the next one
	WaitMs(s, 3000);
	b.Notify(nb, ns);
	Check(WaitMs(ns, 3000) == KErrNone && nb.Mid(sizeof(THostBridgeNotice)) == _L8("queued"), "a notification queued while none was asked for");
	b.Notify(nb, ns);
	b.NotifyCancel();
	Check(WaitMs(ns, 1000) == KErrCancel, "notify cancel", ns.Int());

	RHostBridge c;
	Check(c.Open(_L8("clock")) == KErrNone, "open clock");
	TBuf8<128> t;			// TIME: 29 bytes + the zone name (docs/hostbridge/clock.md)
	c.Request(1, KNullDesC8, t, s);
	Check(WaitMs(s, 3000) == KErrNone && t.Length() >= 29, "clock: TIME of host time", t.Length());
	if (t.Length() >= 29)
		RDebug::Printf("HBTEST: host time %u s since 1970", (TUint32)(*(TUint64*)t.Ptr() / 1000000000ULL));
	c.Close();
	b.Close();

	// client death: a child process with an outstanding request is killed
	RProcess p;
	r = p.Create(_L("hbtest"), _L("child"));
	Check(r == KErrNone, "child started", r);
	if (r == KErrNone)
		{
		TRequestStatus ds;
		p.Logon(ds);
		p.Resume();
		User::After(800000);
		p.Kill(KErrDied);
		User::WaitForRequest(ds);
		Check(p.ExitType() == EExitKill, "child killed with its request outstanding (its channel closes: SYBHB close)");
		p.Close();
		}
	}

static void Offline()
	{
	RHostBridge b;
	TInt r = b.Open(_L8("echo"));
	Check(r == KErrNone, "no daemon: open still succeeds", r);
	Check(b.State() == 0, "no daemon: state neither connected nor open", b.State());
	TBuf8<16> out;
	TRequestStatus s;
	b.Request(1, _L8("x"), out, s);
	Check(WaitMs(s, 3000) == KErrNotReady, "no daemon: request completes with KErrNotReady", s.Int());
	b.Close();
	}

static void Child()
	{
	RHostBridge b;
	TInt r = b.Open(_L8("echo"));
	RDebug::Printf("HBTEST: child open %d", r);
	TBuf8<16> d, out;
	d.SetLength(4);
	*(TUint32*)d.Ptr() = 10000;
	TRequestStatus s;
	b.Request(2, d, out, s);
	RDebug::Printf("HBTEST: child waiting");
	User::WaitForRequest(s);
	}

TInt E32Main()
	{
	TBuf<16> arg;
	User::CommandLine(arg);
	if (arg == _L("child"))
		{
		Child();
		return 0;
		}
	TBuf8<17> arg8;
	arg8.Copy(arg);
	RDebug::Printf("HBTEST: start (%s)", (const char*)arg8.PtrZ());
	if (arg == _L("offline"))
		Offline();
	else
		Online();
	RDebug::Printf("HBTEST: done pass=%d fail=%d", Pass, Fail);
	return 0;
	}

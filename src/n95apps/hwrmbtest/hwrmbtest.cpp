// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// hwrmbtest: guest-side check of our HWRM light/vibra plug-ins over the host bridge (src/adaptation/hwrmbridge),
// through the phone's own HWRM server and the public client API (CHWRMVibra, CHWRMLight): every call must succeed,
// i.e. HWRM got exactly one answer per command from our plug-in. The host side is read from the session's
// hostbridge.log (`haptics: op=vibra-start ...`, `light: op=on ...`). Serial lines "HWRMBTEST: ..."; the last one is
// "HWRMBTEST: done N failed". Original work.
#include <e32base.h>
#include <e32debug.h>
#include <hwrmvibra.h>
#include <hwrmlight.h>
#include <centralrepository.h>
#include <hwrmvibrasdkcrkeys.h>

static TInt Failed;

static void Check(const char* aWhat, TInt aErr)
	{
	RDebug::Printf("HWRMBTEST: %s -> %d%s", aWhat, aErr, aErr ? " FAIL" : "");
	if (aErr)
		++Failed;
	}

static void Wait(TInt aMs)
	{
	User::After(aMs * 1000);
	}

static void RunL()
	{
	// the profile's "vibrating alert" (HWRM refuses vibra with KErrAccessDenied while it is off): on for the test,
	// the old value back at the end
	CRepository* rep = CRepository::NewLC(KCRUidVibraCtrl);
	TInt was = 0;
	rep->Get(KVibraCtrlProfileVibraEnabled, was);
	Check("vibra profile setting on", rep->Set(KVibraCtrlProfileVibraEnabled, 1));
	Wait(300);
	CHWRMVibra* vibra = CHWRMVibra::NewLC();
	RDebug::Printf("HWRMBTEST: vibra settings mode %d", vibra->VibraSettings());
	TRAPD(r, vibra->StartVibraL(400));					// 2002 then HWRM's own 2003 after 400 ms
	Check("StartVibraL(400)", r);
	Wait(700);
	TRAP(r, vibra->StartVibraL(2000, 60));				// 2001 intensity 60
	Check("StartVibraL(2000, 60)", r);
	Wait(200);
	TRAP(r, vibra->StopVibraL());						// 2003
	Check("StopVibraL", r);
	CleanupStack::PopAndDestroy(vibra);
	rep->Set(KVibraCtrlProfileVibraEnabled, was);
	CleanupStack::PopAndDestroy(rep);

	CHWRMLight* light = CHWRMLight::NewLC();
	TRAP(r, light->LightOnL(CHWRMLight::EPrimaryDisplay, 1000, 30, EFalse));	// 1001 intensity 30
	Check("LightOnL(display, 1000 ms, 30)", r);
	Wait(1500);
	CleanupStack::PopAndDestroy(light);
	RDebug::Printf("HWRMBTEST: done %d failed", Failed);
	}

GLDEF_C TInt E32Main()
	{
	CTrapCleanup* tc = CTrapCleanup::New();
	CActiveScheduler* as = new CActiveScheduler;
	CActiveScheduler::Install(as);
	TRAPD(r, RunL());
	if (r)
		RDebug::Printf("HWRMBTEST: left %d; done 1 failed", r);
	delete as;
	delete tc;
	return 0;
	}

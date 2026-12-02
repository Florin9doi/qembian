// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// wlanpdd.pdd stand-in (H-wlan-hostbridge, docs/hostbridge/wlan.md): the 808's WLAN engine loads wlanpdd.pdd before
// wlanldd.ldd and gives up when it is missing, so the kernel needs a physical device of the 808's PDD name
// ("wlan.phys", src/recovered/wlanldd/README.md). Our WLAN LDD (wlanldd.cpp) asks for no PDD: this object is
// never used to make a channel; it only lets the load succeed.
#include <kernel/kernel.h>

class DWlanPddObject : public DBase
	{
	};

class DWlanPdd : public DPhysicalDevice
	{
public:
	DWlanPdd() { iVersion = TVersion(1, 0, 0); }
	virtual TInt Install() { _LIT(KName, "wlan.phys"); return SetName(&KName); }
	virtual void GetCaps(TDes8&) const {}
	virtual TInt Create(DBase*& aChannel, TInt, const TDesC8*, const TVersion&)
		{ aChannel = new DWlanPddObject; return aChannel ? KErrNone : KErrNoMemory; }
	virtual TInt Validate(TInt, const TDesC8*, const TVersion&) { return KErrNone; }
	};

DECLARE_STANDARD_PDD()
	{
	return new DWlanPdd;
	}

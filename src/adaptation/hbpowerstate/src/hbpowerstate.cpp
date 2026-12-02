// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// hbpowerstate: our HWRM power state plug-in (ECom interface 0x10205042), swapped into the 808's ROM in place of
// emadaptation.dll (implementation 0x102069AD, same ECom registration; tools/recovered/build.py makes the blob and
// redirects emadaptation's export 1 to our ImplementationGroupProxy). Battery values come from the host bridge's
// `power` service (tools/hostbridge/services/power.py, docs/hostbridge/power.md) instead of the SA server's EM service
// and the fake modem. Contract: src/recovered/emadaptation/README.md "Interface our replacement must implement".
//
//   construction: open the channel, ask `get` (op 1); no callback here (HWRM sets it after NewL returns)
//   get's reply, then every NOTIFY op 2 `changed`: {i32 level, i32 battery status, i32 charging status}
//     -> HbPower::TRules (inc/powerrules.h): key 3 on change, key 2 always, key 1 on change, in that order
//   no daemon: get fails with KErrNotReady; the daemon pushes a NOTIFY when the channel is (re)opened at HOSTUP
//
// ROM code (replaces an XIP module): no writable static data, and no Leave may pass through our frames (the blob has
// no unwind tables): nothing here leaves, except NewL on out-of-memory at boot.
#include <e32base.h>
#include <e32debug.h>
#include <ecom/implementationproxy.h>
#include "hwrm/hwrmpowerstateplugin.h"
#include "hostbridge_inline.h"
#include "powerrules.h"

namespace {

const TUint32 KOpGet = 1;			// REQUEST: -> {level, status, charging}
const TUint32 KOpChanged = 2;		// NOTIFY:  {level, status, charging}
const TInt KPayload = 12;
_LIT8(KService, "power");

class CHbPowerState;

// the one active object: first the `get` request, then the Notify loop
class CHbPowerWatcher : public CActive
	{
public:
	CHbPowerWatcher(CHbPowerState& aOwner) : CActive(EPriorityStandard), iOwner(aOwner), iGetId(0), iErrors(0)
		{
		CActiveScheduler::Add(this);
		}
	~CHbPowerWatcher() { Cancel(); iChannel.Close(); }
	void Start();
private:
	void RunL();
	void DoCancel();
	void Listen();
	void Deliver(const TDesC8& aPayload);
private:
	CHbPowerState& iOwner;
	RHostBridgeChannel iChannel;
	enum { EIdle, EGet, ENotify } iState;
	TInt iGetId;
	TInt iErrors;
	TBuf8<KPayload + 4> iReply;
	TBuf8<sizeof(THostBridgeNotice) + KPayload + 4> iNotice;
	};

class CHbPowerState : public CHWRMPowerStatePlugin, public HbPower::MSink
	{
public:
	static CHbPowerState* NewL();
	~CHbPowerState() { delete iWatcher; }
	void Reading(TInt aLevel, TInt aStatus, TInt aCharging);
	// HbPower::MSink
	void Publish(unsigned aKey, int aValue);
private:
	CHbPowerState() {}
private:
	CHbPowerWatcher* iWatcher;
	HbPower::TRules iRules;
	};

// ------------------------------------------------------------------ the plug-in

CHbPowerState* CHbPowerState::NewL()
	{
	CHbPowerState* self = new CHbPowerState;			// zero-filled (CBase)
	if (!self)
		User::LeaveNoMemory();
	self->iWatcher = new CHbPowerWatcher(*self);
	if (self->iWatcher)
		self->iWatcher->Start();
	else
		RDebug::Printf("HBPOWER: out of memory: no battery values");
	return self;
	}

void CHbPowerState::Reading(TInt aLevel, TInt aStatus, TInt aCharging)
	{
	RDebug::Printf("HBPOWER: level %d status %d charging %d", aLevel, aStatus, aCharging);
	iRules.Apply(aLevel, aStatus, aCharging, *this);
	}

void CHbPowerState::Publish(unsigned aKey, int aValue)
	{
	RDebug::Printf("HBPOWER: publish key %u = %d", aKey, aValue);
	if (iNotificationCallback)
		iNotificationCallback->NotifyStateChange(aKey, aValue);
	}

// ------------------------------------------------------------------ the channel

void CHbPowerWatcher::Start()
	{
	TInt r = iChannel.Open(KService);
	if (r != KErrNone)
		{
		RDebug::Printf("HBPOWER: host bridge channel \"power\": %d (no hostbridge.ldd?): no battery values", r);
		iState = EIdle;
		return;
		}
	iState = EGet;
	iReply.Zero();
	iGetId = iChannel.Request(KOpGet, KNullDesC8, &iReply, iStatus);	// < 0: iStatus is completed with it
	SetActive();
	}

void CHbPowerWatcher::Listen()
	{
	iState = ENotify;
	iNotice.Zero();
	iChannel.Notify(iNotice, iStatus);
	SetActive();
	}

void CHbPowerWatcher::Deliver(const TDesC8& aPayload)
	{
	if (aPayload.Length() < KPayload)
		{
		RDebug::Printf("HBPOWER: short payload (%d bytes)", aPayload.Length());
		return;
		}
	const TUint8* p = aPayload.Ptr();
	TInt v[3];
	for (TInt i = 0; i < 3; i++)
		v[i] = (TInt)(p[4 * i] | p[4 * i + 1] << 8 | p[4 * i + 2] << 16 | (TUint32)p[4 * i + 3] << 24);
	iOwner.Reading(v[0], v[1], v[2]);
	}

void CHbPowerWatcher::RunL()
	{
	TInt r = iStatus.Int();
	if (iState == EGet)
		{
		iGetId = 0;
		if (r == KErrNone)
			Deliver(iReply);
		else
			RDebug::Printf("HBPOWER: get: %d (values follow when the daemon connects)", r);
		Listen();
		return;
		}
	if (iState != ENotify || r == KErrCancel)
		return;
	if (r == KErrNone)
		{
		iErrors = 0;
		if (iNotice.Length() >= (TInt)sizeof(THostBridgeNotice))
			{
			THostBridgeNotice n;
			Mem::Copy(&n, iNotice.Ptr(), sizeof(n));
			if (n.iOp == KOpChanged && n.iStatus == KErrNone)
				Deliver(iNotice.Mid(sizeof(THostBridgeNotice)));
			}
		}
	else if (r != KErrOverflow && ++iErrors > 8)
		{
		RDebug::Printf("HBPOWER: notify failed %d times (last %d): stopped", iErrors, r);
		iState = EIdle;
		return;
		}
	Listen();
	}

void CHbPowerWatcher::DoCancel()
	{
	if (iState == EGet && iGetId > 0)
		iChannel.Cancel(iGetId);			// completes the request at once with KErrCancel
	else if (iState == ENotify)
		iChannel.NotifyCancel();
	iGetId = 0;
	}

const TImplementationProxy KImplementations[] =
	{
	IMPLEMENTATION_PROXY_ENTRY(0x102069AD, CHbPowerState::NewL)	// emadaptation's implementation, swapped in place
	};

} // namespace

EXPORT_C const TImplementationProxy* ImplementationGroupProxy(TInt& aTableCount)
	{
	aTableCount = sizeof(KImplementations) / sizeof(KImplementations[0]);
	return KImplementations;
	}

// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// clocknitzplugin.dll (ours): clockserver's time-source plug-in (ECom interface 0x200159a7, implementation
// 0x200159a5 "Clock-NITZ-Plugin": the 808's own registration, kept) over the host bridge's `clock` service
// (tools/hostbridge/services/clock.py, docs/hostbridge/clock.md) instead of ETel NITZ. Shadows the XIP original
// from ROFS3 (hack H-clock-hostbridge). Written against the recovered contract
// (src/recovered/clocknitzplugin/README.md "Interface our replacement must implement"); original work, no EPL code.
//
// Flow: open "clock" (the daemon subscribes the channel at its open and sends TIME at once and on every change) ->
// Notify loop -> on a synchronised TIME: set the zone by its Olson name (RTz::SetTimeZoneL: clockserver's own resolver
// finds no zone from an offset alone offline, MCC "9999") -> iObserver->NotifyTimeChangeL(*this) -> clockserver pulls
// UTC (attr 0), zone (2) and DST (1) and calls User::SetUTCTime. No daemon: the channel stays open and silent (the LDD
// re-opens it when one connects; the daemon then sends TIME again); clockserver is never blocked.
#include <e32base.h>
#include <e32debug.h>
#include <ecom/ecom.h>
#include <ecom/implementationproxy.h>
#include <tz.h>
#include "hostbridge_inline.h"
#include "hbclockmap.h"

const TInt KImplUid = 0x200159a5;
_LIT8(KService, "clock");
const TInt KMaxErrors = 8;				// consecutive failed notifies before the loop stops

// clockserver's view of a plug-in (recovered: src/recovered/_shared/inc/clock/clocktimesource.h): the base of
// clocktimesourceinterface.dll with the same layout, declared here so that we do not link that DLL (its NewL is
// clockserver's business; its destructor is the ECom clean-up below).
struct TClockTimeInfo
	{
	TDateTime iUtcDateTime;		// +0x00
	TInt iTimeZoneOffset;		// +0x1c minutes (standard time); -1 unknown
	TInt iDstOffset;			// +0x20 minutes; -1 unknown
	};

class CTimeSourceBase;

class MTimeSourceObserver
	{
public:
	virtual void NotifyTimeChangeL(CTimeSourceBase& aPlugin) = 0;		// slot 0
	};

class CTimeSourceBase : public CBase
	{
public:
	~CTimeSourceBase() { REComSession::DestroyedImplementation(iDtorIDKey); }	// slots 0, 1
	// slot 2: CBase::Extension_
	virtual void GetTimeInformationL(TInt aAttr, TClockTimeInfo* aInfo) = 0;	// slot 3: attr 0 UTC, 1 DST, 2 zone
	virtual void NotifyOnTimeChange() = 0;										// slot 4
	virtual TUid GetPluginUid() = 0;											// slot 5
	virtual void GetDataIfAvailableL() = 0;										// slot 6
protected:
	MTimeSourceObserver* iObserver;		// +0x04, set by clockserver's NewL after ours
	TInt iReserved;						// +0x08
	TUid iDtorIDKey;					// +0x0c, ECom's
	};

// The interface classes above have external linkage on purpose: in an anonymous namespace GCC sees that nothing in
// this file implements MTimeSourceObserver and turns the call through clockserver's observer into a call of
// __cxa_pure_virtual (clockserver KERN-EXEC 3 at the first TIME, 2026-11-30; regression test: tests/hostbridge_test.py
// ClockPlugin.test_observer_call_not_devirtualised).
namespace {

class CHbClock;

class CNoticeWatcher : public CActive
	{
public:
	CNoticeWatcher(CHbClock& aOwner, RHostBridgeChannel& aChannel)
		: CActive(EPriorityStandard), iOwner(aOwner), iChannel(aChannel), iErrors(0)
		{
		CActiveScheduler::Add(this);
		}
	~CNoticeWatcher() { Cancel(); }
	void Start()
		{
		if (IsActive())
			return;
		iBuf.Zero();
		iChannel.Notify(iBuf, iStatus);
		SetActive();
		}
private:
	void RunL();
	void DoCancel() { iChannel.NotifyCancel(); }
	TInt RunError(TInt) { return KErrNone; }
private:
	CHbClock& iOwner;
	RHostBridgeChannel& iChannel;
	TInt iErrors;
	TBuf8<sizeof(THostBridgeNotice) + HbClock::KMaxTime> iBuf;
	};

class CHbClock : public CTimeSourceBase
	{
public:
	static CHbClock* NewL();
	~CHbClock();
	void GetTimeInformationL(TInt aAttr, TClockTimeInfo* aInfo);
	void NotifyOnTimeChange();
	TUid GetPluginUid() { return TUid::Uid(KImplUid); }
	void GetDataIfAvailableL();
	void Received(const TDesC8& aPayload);
private:
	CHbClock() {}
	void ConstructL();
	void ApplyZone();
	void SetZoneL(const TDesC8& aName);
	void Tell();
private:
	RHostBridgeChannel iChannel;
	CNoticeWatcher* iWatcher;
	TBool iOpen;
	TBool iHave;					// iTime holds a usable TIME
	TBool iZoneByName;				// iZone was set by name (RTz) and is the host's
	HbClock::TTimeMsg iTime;
	TBuf8<HbClock::KMaxName> iZone;	// the zone name last set
	};

void CNoticeWatcher::RunL()
	{
	TInt r = iStatus.Int();
	if (r == KErrCancel)
		return;
	if (r == KErrNone && iBuf.Length() >= (TInt)sizeof(THostBridgeNotice))
		{
		iErrors = 0;
		const THostBridgeNotice* n = reinterpret_cast<const THostBridgeNotice*>(iBuf.Ptr());
		if (n->iOp == HbClock::KOpTime && n->iStatus == KErrNone)
			iOwner.Received(iBuf.Mid(sizeof(THostBridgeNotice)));
		}
	else if (++iErrors >= KMaxErrors)
		{
		RDebug::Printf("HBCLOCK: notify failed %d times (last %d): stopped", iErrors, r);
		return;
		}
	Start();
	}

CHbClock* CHbClock::NewL()
	{
	CHbClock* self = new (ELeave) CHbClock;
	CleanupStack::PushL(self);
	self->ConstructL();
	CleanupStack::Pop(self);
	return self;
	}

void CHbClock::ConstructL()
	{
	TInt r = iChannel.Open(KService);
	RDebug::Printf("HBCLOCK: open clock %d", r);
	if (r != KErrNone)
		return;				// no LDD / no such service: a plug-in that never reports (clockserver keeps going)
	iOpen = ETrue;
	iWatcher = new (ELeave) CNoticeWatcher(*this, iChannel);
	iWatcher->Start();
	}

CHbClock::~CHbClock()
	{
	delete iWatcher;
	if (iOpen)
		iChannel.Close();
	}

void CHbClock::Received(const TDesC8& aPayload)
	{
	HbClock::TTimeMsg t;
	if (HbClock::Parse(aPayload.Ptr(), aPayload.Length(), t) != 0)
		{
		RDebug::Printf("HBCLOCK: bad TIME (%d bytes)", aPayload.Length());
		return;
		}
	RDebug::Printf("HBCLOCK: TIME %u.%06u off %d dst %d flags %u zone %s", (TUint)(t.iRealtimeNs / 1000000000ULL),
		(TUint)(t.iRealtimeNs / 1000 % 1000000), t.iOffsetS, t.iDstS, t.iFlags, t.iName);
	if (!HbClock::Usable(t))
		return;				// the host has no trustworthy time yet: keep ours
	iTime = t;
	iHave = ETrue;
	ApplyZone();
	Tell();
	}

void CHbClock::ApplyZone()
	{
	if (!(iTime.iFlags & HbClock::KFlagZone) || iTime.iNameLen == 0)
		{
		iZoneByName = EFalse;	// clockserver gets the offsets and may find a zone from them
		return;
		}
	TPtrC8 name(reinterpret_cast<const TUint8*>(iTime.iName), iTime.iNameLen);
	if (iZoneByName && iZone == name)
		return;				// set already: a time step alone does not touch the zone
	TRAPD(r, SetZoneL(name));
	RDebug::Printf("HBCLOCK: zone %s: SetTimeZoneL %d", iTime.iName, r);
	iZoneByName = r == KErrNone;
	if (iZoneByName)
		iZone = name;
	}

void CHbClock::SetZoneL(const TDesC8& aName)
	{
	// RTz in a buffer larger than the 9.2 header's class: the 808's tzclient may have added members [I]
	TUint64 store[32];
	RTz* tz = new (store) RTz;
	TInt r = tz->Connect();
	if (r == KErrNone)
		{
		CTzId* id = NULL;
		TRAP(r, id = CTzId::NewL(aName); tz->SetTimeZoneL(*id));
		delete id;
		tz->Close();
		}
	tz->~RTz();
	User::LeaveIfError(r);
	}

void CHbClock::Tell()
	{
	if (!iObserver)
		return;
	TRAPD(r, iObserver->NotifyTimeChangeL(*this));
	if (r != KErrNone)
		RDebug::Printf("HBCLOCK: clockserver's NotifyTimeChangeL left %d", r);
	}

void CHbClock::GetTimeInformationL(TInt aAttr, TClockTimeInfo* aInfo)
	{
	if (!aInfo)
		return;
	switch (aAttr)
		{
	case 0:					// UTC
		if (iHave)
			{
			HbClock::TCivil c = HbClock::Civil(iTime.iRealtimeNs);
			User::LeaveIfError(aInfo->iUtcDateTime.Set(c.iYear, TMonth(c.iMonth - 1), c.iDay - 1, c.iHour, c.iMinute,
				c.iSecond, c.iMicro));
			}
		else
			aInfo->iUtcDateTime = TTime(MAKE_TINT64(-1, -1)).DateTime();
		return;
	case 1:					// DST, minutes
		aInfo->iDstOffset = iHave ? HbClock::DstMinutes(iTime, iZoneByName) : -1;
		return;
	case 2:					// zone (standard time), minutes
		aInfo->iTimeZoneOffset = iHave ? HbClock::ZoneMinutes(iTime, iZoneByName) : -1;
		return;
	default:
		return;
		}
	}

void CHbClock::NotifyOnTimeChange()
	{
	if (iWatcher)
		iWatcher->Start();	// idempotent
	}

void CHbClock::GetDataIfAvailableL()
	{
	if (iHave)
		Tell();				// what the host said last (it tells every change, so this is current)
	}

CTimeSourceBase* NewPluginL()
	{
	return CHbClock::NewL();
	}

const TImplementationProxy KImplementationTable[] =
	{
	IMPLEMENTATION_PROXY_ENTRY(KImplUid, NewPluginL)
	};

}	// namespace

EXPORT_C const TImplementationProxy* ImplementationGroupProxy(TInt& aTableCount)
	{
	aTableCount = sizeof(KImplementationTable) / sizeof(KImplementationTable[0]);
	return KImplementationTable;
	}

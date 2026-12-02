// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// agpsnpeintegmodule.dll (ours): the 808's A-GPS integration module (ECom interface 0x10281d73, implementation
// 0x102871e3: the firmware's registration and locmods/agpsintegmodule.ini, kept) over the host bridge's `location`
// service (tools/hostbridge/services/location.py, docs/hostbridge/location.md) instead of the Nokia Positioning
// Engine (locationengine_api -> gpscost5control -> ISI PN_LOCATION). Shadows the original from ROFS3 (hack
// H-location-hostbridge). Written against the recovered contract (src/recovered/agpsnpeintegmodule/README.md
// "Interface our replacement must implement"); original work, no EPL code.
//
// lbsgpslocmanager -> RequestLocationUpdate(target, quality) -> START {0 (one fix), max fix s, h/v accuracy, ms to
// the target}; the daemon sends FIX (NOTIFY 4) -> one TPositionExtendedSatelliteInfo -> UpdateLocation(KErrNone,
// {&info}, 1, target); STATUS (NOTIFY 5) -> UpdateDeviceStatus / UpdateDataQualityStatus. AdvisePowerMode(4 close)
// -> POWER 4, the channel closed, Shutdown(). No daemon / no LDD: EDeviceError, no fixes, nothing blocks.
#include <e32base.h>
#include <e32debug.h>
#include <ecom/ecom.h>
#include <ecom/implementationproxy.h>
#include <lbspositioninfo.h>
#include <lbssatellite.h>
#include <lbscommon.h>
#include "hostbridge_inline.h"
#include "hblocationmap.h"

const TInt KImplUid = 0x102871e3;
_LIT8(KService, "location");
const TInt KMaxErrors = 8;				// consecutive failed notifies before the loop stops
const TInt KRequestTimeoutUs = 2000000;	// a request the daemon does not answer in time is cancelled

// The 808's TPositionExtendedSatelliteInfo (lbs.dll ordinal 406, exported by the 808 and the Symbian^3 SDK's lbs.dso;
// not in the 9.2 SDK headers). Its constructor sets class type |= 0x20 and size 0x410 [verified in the 808's lbs.dll:
// TPositionSatelliteInfo is 0x3a0]. lbsgpslocmanager copies sizeof(TPositionExtendedSatelliteInfo) bytes from the
// first satellite-class entry of UpdateLocation's array, so a plain TPositionSatelliteInfo would be read past its end.
class TPositionExtendedSatelliteInfo : public TPositionSatelliteInfo
	{
public:
	IMPORT_C TPositionExtendedSatelliteInfo();
private:
	TUint8 iExtended[0x410 - 0x3a0];	// timing measurement, error report, geoidal separation, ... (left as built)
	};
typedef TUint8 TCheckSatSize[sizeof(TPositionSatelliteInfo) == 0x3a0 ? 1 : -1];
typedef TUint8 TCheckExtSize[sizeof(TPositionExtendedSatelliteInfo) == 0x410 ? 1 : -1];

// lbsgpslocmanager's view of a module (recovered: src/recovered/agpsnpeintegmodule/inc/agpsnpeintegmodule.h). Declared
// here with the layout the 808 uses, so that we do not link lbslocdatasource.dll. External linkage on purpose: in an
// anonymous namespace GCC may devirtualise calls through the observer to __cxa_pure_virtual (the clocknitzplugin
// KERN-EXEC 3 of 2026-11-30; regression test tests/hostbridge_test.py LocationPlugin).
class TLbsLocRequestQuality;
class TLbsGpsOptions;

class MLbsLocationSourceGpsObserver
	{
public:
	virtual TVersion Version() = 0;																	// +0x00
	virtual void UpdateLocation(TInt aStatus, const TPositionInfoBase* aPosInfoArray[], TInt aNumItems,
								const TTime& aTargetTime) = 0;										// +0x04
	virtual void UpdateDeviceStatus(TPositionModuleStatus::TDeviceStatus aStatus) = 0;				// +0x08
	virtual void UpdateDataQualityStatus(TPositionModuleStatus::TDataQualityStatus aQuality) = 0;	// +0x0c
	virtual TInt GetAssistanceDataItem(TUint32 aItem, TAny* aReader, TTime& aTimeStamp) = 0;		// +0x10
	virtual TInt GetAssistanceDataItemTimeStamp(TUint32 aItem, TTime& aTimeStamp) = 0;				// +0x14
	virtual void RequestAssistanceData(TUint32 aMask) = 0;											// +0x18
	virtual void Shutdown() = 0;																	// +0x1c
	};

// CLbsLocationSourceGpsBase (lbslocdatasource.dll) as the 808 builds it [verified, Ghidra lbslocdatasource.dll.elf]:
// ctor ord12 = vptr + iObserver; NewL ord11 = REComSession::CreateImplementationL(uid, 0xc, observer), so ECom's
// destructor key is at +0xc; dtor ord15 = DestroyedImplementation(+0xc); vtable slot 8 = ord10 (returns 0).
class CLbsLocationSourceGpsBase : public CBase
	{
public:
	~CLbsLocationSourceGpsBase() { REComSession::DestroyedImplementation(iDtorIDKey); }	// slots 0, 1
	// slot 2: CBase::Extension_
	virtual void RequestLocationUpdate(const TTime& aTargetTime, const TLbsLocRequestQuality& aQuality) = 0;	// 3
	virtual void CancelLocationRequest() = 0;																	// 4
	virtual void AdvisePowerMode(TInt aMode) = 0;																// 5
	virtual void SetGpsOptions(const TLbsGpsOptions& aOptions) = 0;												// 6
	virtual void AssistanceDataEvent(TInt aError, TUint32 aMask) = 0;											// 7
	virtual TAny* ExtendedInterface(TInt, TAny*, TAny*) { return NULL; }										// 8
protected:
	MLbsLocationSourceGpsObserver* iObserver;	// +0x04
	TInt iBaseReserved;							// +0x08
	TUid iDtorIDKey;							// +0x0c, ECom's
	};

// TLbsLocRequestQuality's fields as lbslocdatasource's accessors read them [verified: ord19 +8 horizontal accuracy,
// ord18 +0xc vertical accuracy, ord17 +0x10 max fix time (TTimeIntervalMicroSeconds, 64-bit)]
inline TReal32 QualityHAcc(const TLbsLocRequestQuality& aQ) { return *(const TReal32*)((const TUint8*)&aQ + 8); }
inline TReal32 QualityVAcc(const TLbsLocRequestQuality& aQ) { return *(const TReal32*)((const TUint8*)&aQ + 0xc); }
inline TInt64 QualityMaxFixUs(const TLbsLocRequestQuality& aQ)
	{
	const TUint32* p = (const TUint32*)((const TUint8*)&aQ + 0x10);
	return MAKE_TINT64(p[1], p[0]);
	}

namespace {

class CHbLocation;

class CNoticeWatcher : public CActive
	{
public:
	CNoticeWatcher(CHbLocation& aOwner, RHostBridgeChannel& aChannel)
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
	CHbLocation& iOwner;
	RHostBridgeChannel& iChannel;
	TInt iErrors;
	TBuf8<sizeof(THostBridgeNotice) + HbLocation::KMaxFix> iBuf;
	TBuf8<HbLocation::KMaxFix> iCopy;
	};

class CHbLocation : public CLbsLocationSourceGpsBase
	{
public:
	static CHbLocation* NewL(MLbsLocationSourceGpsObserver* aObserver);
	~CHbLocation();
	void RequestLocationUpdate(const TTime& aTargetTime, const TLbsLocRequestQuality& aQuality);
	void CancelLocationRequest();
	void AdvisePowerMode(TInt aMode);
	void SetGpsOptions(const TLbsGpsOptions& aOptions);
	void AssistanceDataEvent(TInt aError, TUint32 aMask);
	void Notice(TUint32 aOp, TInt aStatus, const TDesC8& aPayload);
private:
	CHbLocation(MLbsLocationSourceGpsObserver* aObserver) { iObserver = aObserver; }
	void ConstructL();
	TInt Send(TUint32 aOp, const TDesC8& aIn);
	void Fix(const TDesC8& aPayload);
	void Status(const TDesC8& aPayload);
	void CloseChannel();
	TInt SendStart();
private:
	RHostBridgeChannel iChannel;
	CNoticeWatcher* iWatcher;
	TBool iOpen;
	TTime iTarget;					// the last requested target time
	TInt iFixes;
	TBool iPending;					// a request lbsgpslocmanager made and no fix answered yet
	TUint32 iMaxFixS;				// that request's quality
	TReal32 iHAcc, iVAcc;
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
		TUint32 op = n->iOp;
		TInt status = n->iStatus;
		iCopy = iBuf.Mid(sizeof(THostBridgeNotice));	// the driver may fill iBuf again once re-armed
		Start();					// re-armed first: the owner may close the channel from the callbacks
		iOwner.Notice(op, status, iCopy);
		return;
		}
	if (++iErrors >= KMaxErrors)
		{
		RDebug::Printf("HBLOC: notify failed %d times (last %d): stopped", iErrors, r);
		return;
		}
	Start();
	}

CHbLocation* CHbLocation::NewL(MLbsLocationSourceGpsObserver* aObserver)
	{
	CHbLocation* self = new (ELeave) CHbLocation(aObserver);
	CleanupStack::PushL(self);
	self->ConstructL();
	CleanupStack::Pop(self);
	return self;
	}

void CHbLocation::ConstructL()
	{
	iObserver->UpdateDeviceStatus(TPositionModuleStatus::EDeviceInitialising);	// as the original
	TInt r = iChannel.Open(KService);
	RDebug::Printf("HBLOC: open location %d", r);
	if (r != KErrNone)
		{
		iObserver->UpdateDeviceStatus(TPositionModuleStatus::EDeviceError);	// no LDD / no service: no GPS
		return;
		}
	iOpen = ETrue;
	iWatcher = new (ELeave) CNoticeWatcher(*this, iChannel);
	iWatcher->Start();				// the daemon sends STATUS after the open (ready, or error without a source)
	}

CHbLocation::~CHbLocation()
	{
	CloseChannel();
	}

void CHbLocation::CloseChannel()
	{
	delete iWatcher;
	iWatcher = NULL;
	if (iOpen)
		iChannel.Close();
	iOpen = EFalse;
	}

// one request, waited for (the daemon answers at once; a silent one is cancelled after 2 s): the module's calls are
// fire-and-forget for lbsgpslocmanager, the outcome arrives as STATUS / FIX
TInt CHbLocation::Send(TUint32 aOp, const TDesC8& aIn)
	{
	if (!iOpen)
		return KErrNotReady;
	TRequestStatus s;
	TInt id = iChannel.Request(aOp, aIn, NULL, s);
	if (id < 0)
		{
		User::WaitForRequest(s);
		return id;
		}
	RTimer t;
	if (t.CreateLocal() != KErrNone)
		{
		User::WaitForRequest(s);
		return s.Int();
		}
	TRequestStatus ts;
	t.After(ts, KRequestTimeoutUs);
	User::WaitForRequest(s, ts);
	if (s == KRequestPending)
		{
		iChannel.Cancel(id);
		User::WaitForRequest(s);
		}
	else
		{
		t.Cancel();
		User::WaitForRequest(ts);
		}
	t.Close();
	return s.Int();
	}

static void Put32(TDes8& aB, TUint32 aV)
	{
	aB.Append(TUint8(aV));
	aB.Append(TUint8(aV >> 8));
	aB.Append(TUint8(aV >> 16));
	aB.Append(TUint8(aV >> 24));
	}

static void PutF32(TDes8& aB, TReal32 aV)
	{
	union { TReal32 f; TUint32 u; } v;
	v.f = aV;
	Put32(aB, v.u);
	}

void CHbLocation::RequestLocationUpdate(const TTime& aTargetTime, const TLbsLocRequestQuality& aQuality)
	{
	iTarget = aTargetTime;
	iMaxFixS = HbLocation::MaxFixSeconds(QualityMaxFixUs(aQuality));
	iHAcc = QualityHAcc(aQuality);
	iVAcc = QualityVAcc(aQuality);
	iPending = ETrue;
	TInt r = SendStart();
	if (r != KErrNone)
		iObserver->UpdateDeviceStatus(TPositionModuleStatus::EDeviceError);
	}

// START for the outstanding request (delay = time left to its target): from RequestLocationUpdate, and again when the
// channel was re-opened (a restarted daemon knows no request: without this a tracking client stalled after a
// hostbridged restart until lbsgpslocmanager asked again, i.e. forever; regression test LocationPlugin.test_resend_*)
TInt CHbLocation::SendStart()
	{
	TTime now;
	now.UniversalTime();
	TUint32 delay = HbLocation::DelayMs(iTarget.Int64(), now.Int64());
	TBuf8<20> b;
	Put32(b, 0);																	// one fix per request
	Put32(b, iMaxFixS);
	PutF32(b, iHAcc);
	PutF32(b, iVAcc);
	Put32(b, delay);
	TInt r = Send(HbLocation::KOpStart, b);
	if (iFixes < 3 || r != KErrNone)
		RDebug::Printf("HBLOC: request (max %us, delay %ums) -> %d", iMaxFixS, delay, r);
	return r;
	}

void CHbLocation::CancelLocationRequest()
	{
	iPending = EFalse;
	Send(HbLocation::KOpStop, KNullDesC8);
	}

void CHbLocation::AdvisePowerMode(TInt aMode)
	{
	TBuf8<4> b;
	Put32(b, HbLocation::PowerMode(aMode));
	if (aMode >= 2)
		iPending = EFalse;			// standby/off/close stop the service's request too
	TInt r = Send(HbLocation::KOpPower, b);
	RDebug::Printf("HBLOC: power mode %d -> %d", aMode, r);
	if (aMode == 4)					// close: as the original, the engine goes, then the manager is told
		{
		CloseChannel();
		iObserver->Shutdown();
		}
	}

void CHbLocation::SetGpsOptions(const TLbsGpsOptions& /*aOptions*/)
	{
	// autonomous (terminal-based) only: no assistance data on the Pixel, the options change nothing here
	}

void CHbLocation::AssistanceDataEvent(TInt /*aError*/, TUint32 /*aMask*/)
	{
	// never asked for (RequestAssistanceData is not called): nothing to forward
	}

void CHbLocation::Notice(TUint32 aOp, TInt aStatus, const TDesC8& aPayload)
	{
	if (aStatus != KErrNone)
		return;
	if (aOp == HbLocation::KOpFix)
		Fix(aPayload);
	else if (aOp == HbLocation::KOpStatus)
		Status(aPayload);
	}

void CHbLocation::Status(const TDesC8& aPayload)
	{
	if (aPayload.Length() < 8)
		return;
	TInt dev = HbLocation::DeviceStatus(HbLocation::Le32(aPayload.Ptr()));
	TInt q = HbLocation::QualityStatus(HbLocation::Le32(aPayload.Ptr() + 4));
	RDebug::Printf("HBLOC: status device %d quality %d", dev, q);
	if (dev >= 0)
		iObserver->UpdateDeviceStatus(dev);
	if (q >= 0)
		iObserver->UpdateDataQualityStatus(q);
	if (HbLocation::ResendOnStatus(HbLocation::Le32(aPayload.Ptr()), iPending))
		{
		TInt r = SendStart();		// the daemon sends "ready" only after an open: a (re)opened channel
		RDebug::Printf("HBLOC: channel re-opened with a request outstanding: START again -> %d", r);
		}
	}

void CHbLocation::Fix(const TDesC8& aPayload)
	{
	HbLocation::TFix f;
	if (HbLocation::ParseFix(aPayload.Ptr(), aPayload.Length(), f) != 0)
		{
		RDebug::Printf("HBLOC: bad FIX (%d bytes)", aPayload.Length());
		return;
		}
	// 1 KB on the heap: lbsgpslocmanager's thread stack is not ours to spend
	TPositionExtendedSatelliteInfo* info = new TPositionExtendedSatelliteInfo;
	if (!info)
		return;
	// position time = the phone's clock at receipt, the GNSS time = satellite time: lbsgpslocmanager / the PSY compare the
	// position time with the request's target time (the phone's clock); a fix stamped by a host clock behind the phone's
	// was taken as stale and tracking stalled after its first fix (QEMU's guest clock drifts by seconds; regression test
	// tests/hostbridge_test.py LocationPlugin.test_position_time_is_phone_time; reproduced with location.json
	// time_offset_s -30)
	TTime when(HbLocation::TimeUs(f.iUtcNs));
	TTime received;
	received.UniversalTime();
	if (f.iFixType >= 2 && iPending && received < iTarget)
		{
		// before the request's target time by the phone's clock: lbsgpslocmanager drops such a fix and does not ask again
		// (1 s tracking stalled when the guest clock ran slower than the host's, QEMU under load); hold the request and
		// ask the daemon again for the time left
		TInt early = (TInt)((iTarget.Int64() - received.Int64()) / 1000);
		TInt r = SendStart();
		RDebug::Printf("HBLOC: fix %d ms before the target time: asked again -> %d", early, r);
		return;
		}
	TPosition pos;
	if (HbLocation::IsNan(f.iAlt))
		pos.SetCoordinate(f.iLat, f.iLon);
	else
		pos.SetCoordinate(f.iLat, f.iLon, f.iAlt);
	pos.SetAccuracy(f.iHAcc, f.iVAcc);
	pos.SetTime(received);
	info->SetPosition(pos);
	TCourse course;
	course.SetSpeed(f.iSpeed);
	course.SetHeading(f.iCourse);
	course.SetSpeedAccuracy(f.iSpeedAcc);
	course.SetHeadingAccuracy(f.iCourseAcc);
	info->SetCourse(course);
	for (TInt i = 0; i < f.iNumSats; i++)
		{
		TSatelliteData sd;
		sd.SetSatelliteId(f.iSats[i].iPrn);
		sd.SetAzimuth(f.iSats[i].iAzimuth);
		sd.SetElevation(f.iSats[i].iElevation);
		sd.SetSignalStrength(f.iSats[i].iCn0);
		sd.SetIsUsed(f.iSats[i].iUsed);
		info->AppendSatelliteData(sd);
		}
	info->SetSatelliteTime(when);
	info->SetHorizontalDoP(f.iHdop);
	info->SetVerticalDoP(f.iVdop);
	TInt status = HbLocation::FixStatus(f);
	if (status == KErrNone)
		iPending = EFalse;			// answered: the daemon's one-shot request is over
	if (iFixes++ < 3)
		RDebug::Printf("HBLOC: fix %d type %d lat %d.%06d lon %d.%06d sats %d/%d", status, f.iFixType,
			(TInt)f.iLat, (TInt)((f.iLat - (TInt)f.iLat) * 1e6) * (f.iLat < 0 ? -1 : 1), (TInt)f.iLon,
			(TInt)((f.iLon - (TInt)f.iLon) * 1e6) * (f.iLon < 0 ? -1 : 1), f.iNumUsed, f.iNumSats);
	const TPositionInfoBase* arr[1] = { info };
	iObserver->UpdateLocation(status, arr, 1, iTarget);
	delete info;
	}

CLbsLocationSourceGpsBase* NewModuleL(TAny* aObserver)
	{
	return CHbLocation::NewL(static_cast<MLbsLocationSourceGpsObserver*>(aObserver));
	}

const TImplementationProxy KImplementationTable[] =
	{
	IMPLEMENTATION_PROXY_ENTRY(KImplUid, NewModuleL)
	};

}	// namespace

EXPORT_C const TImplementationProxy* ImplementationGroupProxy(TInt& aTableCount)
	{
	aTableCount = sizeof(KImplementationTable) / sizeof(KImplementationTable[0]);
	return KImplementationTable;
	}

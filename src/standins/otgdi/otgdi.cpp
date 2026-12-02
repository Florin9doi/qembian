// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// otgdi.ldd stand-in: the USB On-The-Go driver interface (RUsbOtgDriver, d32otgdi.h/.inl: device "USBOTGDRIVER")
// on a phone with nothing on its Micro-AB connector, ever. The 808's usbsvr (!usbman) loads "otgdi" first and leaves
// KErrNotFound without it; the server died about once a minute on the Pixel and was started again each time
// (2026-12-02, KIPC trace: LoaderThread "otgdi" -> -1, then usbman Killed -1).
//
// Protocol (d32otgdi.inl): DoControl(TOtgControl) for test mode, stacks, bus actions and the cancels; DoRequest(
// TOtgRequest, status, &value) for the reports. The four "current state" reports (ID pin, VBUS, connection, state)
// "complete immediately and return the *current* state"; the client queues them again at once, so a repeat stays
// pending until the state changes (never here) [inferred: an immediate completion every time would loop the client].
// The event and message requests stay pending (no event, no message). A cancel control completes its request with
// KErrCancel (the client's CActive::Cancel waits for that). Every call is logged ("SYBSTUB: otgdi ...").
#include <kernel/kern_priv.h>	// DThread (Open/Close of the client)

namespace {

// d32otgdi.h (RUsbOtgDriver) values
enum TReq { EQueueOtgEventRequest = 0, EQueueOtgStateRequest, EQueueOtgMessageRequest, EQueueOtgIdPinNotification,
			EQueueOtgVbusNotification, EQueueOtgConnectionNotification, EQueueOtgStateNotification, ENumReqs };
enum TCtl { EActivateOptTestMode = 0, EStartStacks, EStopStacks, ECancelOtgEventRequest, ECancelOtgStateRequest,
			ECancelOtgMessageRequest, ECancelOtgIdPinNotification, ECancelOtgVbusNotification,
			ECancelOtgConnectionNotification, ECancelOtgStateNotification, EBusRequest, EBusRespondSrp, EBusDrop,
			EBusClearError };
const TInt KIdPinBPlug = 1;			// EIdPinBPlug: no A plug (no OTG adapter) on the connector
const TInt KVbusLow = 1;			// EVbusLow: no cable
const TInt KConnectionIdle = 1;		// EConnectionIdle
const TInt KStateBIdle = 1 << 5;	// EStateBIdle = 1 << EStateIndexBIdle (Reset 0, A: 1..4, B idle 5)

_LIT(KOtgName, "USBOTGDRIVER");

class DOtgChannel : public DLogicalChannelBase
	{
public:
	DOtgChannel() : iClient(NULL) { for (TInt i = 0; i < ENumReqs; ++i) { iPending[i] = NULL; iReported[i] = EFalse; } }
	virtual ~DOtgChannel()
		{
		for (TInt i = 0; i < ENumReqs; ++i)
			if (iPending[i] && iClient)
				Kern::RequestComplete(iClient, iPending[i], KErrCancel);
		if (iClient)
			iClient->Close(NULL);
		}
	virtual TInt DoCreate(TInt aUnit, const TDesC8*, const TVersion& aVer)
		{
		iClient = &Kern::CurrentThread();
		iClient->Open();
		Kern::Printf("SYBSTUB: otgdi open unit %d ver %d.%d.%d by %O", aUnit, aVer.iMajor, aVer.iMinor, aVer.iBuild,
					 iClient);
		return KErrNone;
		}
	virtual TInt Request(TInt aFn, TAny* a1, TAny* a2)
		{
		if (aFn < 0 && aFn != (TInt)KMaxTInt)
			return DoRequest(~aFn, (TRequestStatus*)a1, a2);
		if (aFn == (TInt)KMaxTInt)
			return KErrNone;			// DoCancel: not used by RUsbOtgDriver (it cancels by control)
		Kern::Printf("SYBSTUB: otgdi control %d", aFn);
		if (aFn >= ECancelOtgEventRequest && aFn <= ECancelOtgStateNotification)
			{
			TInt r = aFn - ECancelOtgEventRequest;	// the controls follow the request order
			if (iPending[r])
				Kern::RequestComplete(iClient, iPending[r], KErrCancel);
			return KErrNone;
			}
		if (aFn > EBusClearError)
			return KErrNotSupported;
		return KErrNone;		// test mode, stacks on/off, bus request/drop/SRP/clear error: accepted, nothing changes
		}
private:
	TInt DoRequest(TInt aReq, TRequestStatus* aStatus, TAny* a2)
		{
		TUint32 args[2] = {0, 0};
		if (a2)
			Kern::ThreadRawRead(iClient, a2, args, sizeof(args));
		if (aReq < 0 || aReq >= ENumReqs)
			{
			Kern::Printf("SYBSTUB: otgdi request %d unknown", aReq);
			Kern::RequestComplete(iClient, aStatus, KErrNotSupported);
			return KErrNone;
			}
		TInt value = -1;
		switch (aReq)
			{
		case EQueueOtgIdPinNotification: value = KIdPinBPlug; break;
		case EQueueOtgVbusNotification: value = KVbusLow; break;
		case EQueueOtgConnectionNotification: value = KConnectionIdle; break;
		case EQueueOtgStateNotification: value = KStateBIdle; break;
		default: break;
			}
		if (value >= 0 && !iReported[aReq])
			{
			iReported[aReq] = ETrue;
			TInt r = Kern::ThreadRawWrite(iClient, (TAny*)args[0], &value, sizeof(value));
			Kern::Printf("SYBSTUB: otgdi request %d -> %d (current state, %d)", aReq, value, r);
			Kern::RequestComplete(iClient, aStatus, r);
			return KErrNone;
			}
		if (iPending[aReq])		// queued again while pending: the client's bug; the old one is completed
			Kern::RequestComplete(iClient, iPending[aReq], KErrInUse);
		iPending[aReq] = aStatus;
		Kern::Printf("SYBSTUB: otgdi request %d pending", aReq);
		return KErrNone;
		}
	DThread* iClient;
	TRequestStatus* iPending[ENumReqs];
	TBool iReported[ENumReqs];		// a current-state report was given on this channel
	};

class DOtgFactory : public DLogicalDevice
	{
public:
	DOtgFactory()
		{
		iVersion = TVersion(255, 255, 0xffff);		// any client version
		iParseMask = 0;
		}
	virtual TInt Install()
		{
		Kern::Printf("SYBSTUB: install %S (USB OTG, nothing on the connector)", &KOtgName);
		return SetName(&KOtgName);
		}
	virtual void GetCaps(TDes8&) const {}
	virtual TInt Create(DLogicalChannelBase*& aChannel)
		{
		aChannel = new DOtgChannel;
		return aChannel ? KErrNone : KErrNoMemory;
		}
	};

}	// namespace

DECLARE_STANDARD_LDD()
	{
	return new DOtgFactory;
	}

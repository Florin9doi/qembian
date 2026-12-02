// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// h4plushciv2_hctl.dll (ours, "hbbt"): the 808's Bluetooth HCI transport plug-in (ECom interface 0x102056b9,
// implementation 0x102056be), forwarding raw H4 packets to the host bridge's `bt` service
// (tools/hostbridge/services/bt.py, docs/hostbridge/bt.md) instead of the BC02 UART (BC02.LDD / bc02_uart1.pdd and
// the H4+ baud handshake). Shadows the XIP original from ROFS3 (hack H-bt-hostbridge). Written against the recovered
// HCTL contract (src/recovered/h4plushciv2_hctl, src/recovered/_shared/inc/bt/hctl.h; CoreHCI's side in
// src/recovered/h4plushciv2_corehci/README.md); original work, no EPL code.
//
// What the 808's CoreHCI needs from an HCTL and how we answer it (each row: the original's behaviour [V], ours):
// - Interface(): 0x102736E9 MHCTLInterface, 0x1027407F MHardResetInitiator, 0x102797AB MHCTLPowerInterface,
//   0x102797AC Nokia's H4+ vendor interface (all four mandatory in practice: CoreHCI panics "CoreHCI" 0 without
//   0x102736E9 / 0x1027407F / 0x102797AC, and faults without 0x102797AB).
// - Writes: byte 0 of the caller's descriptor is the H4 type slot (overhead header 1, trailer 0); one frame at a time:
//   accepted -> MhcoChannelClosed(7), sent -> MhcoChannelOpen(7); a second write meanwhile KErrInUse, writes while
//   off KErrNotReady.
// - Power: starts off. MhpiSetPower(same state) -> KErrAlreadyExists; otherwise KErrNone and later
//   McsoProcessPowerChange(error, EBTFatalChange, state) (the original reports every change as "fatal"); on: channels
//   open first. Ours: on = the service's OPEN (the daemon resets the controller), off = CLOSE.
// - Received packets: type byte dropped; event cut to its length + 2, ACL to its length + 4, SCO whole (hbbtmap.h).
// - The vendor interface: chip bytes from the H4+ handshake, a 4 Mbaud switch, type-8 frames for the HCI server.
//   There is no UART and no H4+ chip here: the chip bytes are fixed (KChipByte0/1), the switch and the end of vendor
//   mode do nothing, type-8 frames are refused (KErrNotSupported).
// Lost controller (DOWN, daemon gone, a failed TX): McsoProcessPowerChange(KErrNone, fatal, off), channels closed, so
// the stack sees Bluetooth switched off by the hardware instead of hanging on a frame.
#include <e32base.h>
#include <e32debug.h>
#include <ecom/implementationproxy.h>
#include "hostbridge_inline.h"
#include "bt/hctl.h"
#include "hbbtmap.h"

_LIT8(KService, "bt");
const TInt KTxBufSize = 0x410;		// the original's sender buffer is 0x402 (ACL 1021 + 5)
const TInt KLogFirst = 12;			// packets logged one by one, each way; then every 256th
const TUint KAllChannels = KRecHctlAllChannels;
// What the original's H4+ handshake reads from the chip (type-6 reply bytes 12/13), stored as words [V 0x8086eb82].
// The initialisor accepts only a first byte with high nibble 3 (TI), else post-reset fails KErrNotSupported [V
// src/recovered/h4plushciv2_initialisor/README.md]; it then sends its embedded TI script, which the service answers
// without a chip. [inferred] 0x30 / 0x00: any 0x3X passes; the second byte is not read by the initialisor slice.
const TUint KChipByte0 = 0x30;
const TUint KChipByte1 = 0x00;

// the 808's hctl_base.dll base class (src/recovered/_shared/inc/bt/hctl.h "CHCTLBase": 8 bytes, vptr + ECom key);
// constructor = ordinal 15, destructor = ordinal 17 (imports/hctl_base.def), as the original imports them
class CHCTLBase : public CBase
	{
public:
	IMPORT_C ~CHCTLBase();
	virtual TAny* Interface(TUid aUid) = 0;
protected:
	IMPORT_C CHCTLBase();
private:
	TUid iInstanceId;
	};

enum { EPowerOn = 0, EPowerOff = 1 };						// TBTPowerState as CoreHCI passes it
enum { ENonFatal = 0, EFatal = 1 };
enum { EResetStarted = 0, EResetComplete = 1 };				// [inferred] TBTHardResetState order (hctl.h doubt)

class CHbHctl;

class CHbAo : public CActive
	{
public:
	enum TKind { EOpen, ERecv, ETx, EClose };
	CHbAo(CHbHctl& aOwner, TKind aKind) : CActive(EPriorityStandard), iId(0), iOwner(aOwner), iKind(aKind)
		{
		CActiveScheduler::Add(this);
		}
	~CHbAo() { Cancel(); }
	void Go() { SetActive(); }
	TRequestStatus& Status() { return iStatus; }
	TInt iId;
private:
	void RunL();
	void DoCancel();
	CHbHctl& iOwner;
	TKind iKind;
	};

class CHbHctl : public CHCTLBase, public MRecHCTLInterface, public MRecH4PlusVendorInterface,
				public MRecHCTLPowerInterface, public MRecHardResetInitiator
	{
public:
	static CHbHctl* NewL();
	~CHbHctl();
	TAny* Interface(TUid aUid);
	// MHCTLInterface
	TInt MhiWriteCommand(const TDesC8& aData) { return Write(HbBt::KH4Command, aData); }
	TInt MhiWriteAclData(const TDesC8& aData) { return Write(HbBt::KH4Acl, aData); }
	TInt MhiWriteSynchronousData(const TDesC8& aData) { return Write(HbBt::KH4Sco, aData); }
	void MhiGetAclDataTransportOverhead(TUint& aHeader, TUint& aTrailer) const { aHeader = 1; aTrailer = 0; }
	void MhiGetSynchronousDataTransportOverhead(TUint& aHeader, TUint& aTrailer) const { aHeader = 1; aTrailer = 0; }
	void MhiGetCommandTransportOverhead(TUint& aHeader, TUint& aTrailer) const { aHeader = 1; aTrailer = 0; }
	void MhiSetDataObserver(MRecHCTLDataObserver& aObserver) { iDataObserver = &aObserver; }
	void MhiSetEventObserver(MRecHCTLEventObserver& aObserver) { iEventObserver = &aObserver; }
	void MhiSetChannelObserver(MRecHCTLChannelObserver& aObserver) { iChannelObserver = &aObserver; }
	void MhiSetControllerStateObserver(MRecControllerStateObserver& aObserver) { iStateObserver = &aObserver; }
	void MhiSetQdpPluginInterfaceFinder(MRecQdpPluginInterfaceFinder& /*aFinder*/) {}
	// Nokia's H4+ vendor interface
	void GetChipBytes(TUint& aByte0, TUint& aByte1) { aByte0 = KChipByte0; aByte1 = KChipByte1; }
	void SwitchToHighSpeed() {}
	TInt SendBreakSync() { return KErrNone; }
	void SetVendorPacketObserver(TAny* aObserver) { iVendorObserver = aObserver; }
	TInt WriteVendorPacket(const RMessage2& aMsg, TInt aParam);
	void EndVendorMode() {}
	// MHCTLPowerInterface
	TInt MhpiGetPower(TInt& aState) { aState = iPower; return KErrNone; }
	TInt MhpiSetPower(TInt aState);
	// MHardResetInitiator
	void MhriStartHardReset();
	// from the active objects
	void Done(CHbAo::TKind aKind, TInt aStatus);
	void CancelAo(CHbAo::TKind aKind, TInt aId);
private:
	CHbHctl() : iRxPtr(NULL, 0), iTxPtr(NULL, 0) { iPower = EPowerOff; }
	void ConstructL();
	TInt Write(TUint8 aType, const TDesC8& aData);
	void StartRecv();
	void Deliver(const TDesC8& aBatch);
	void PowerReached(TInt aError, TInt aState);
	void ControllerLost(TInt aReason);
	void StopTraffic();
	void ChannelsOpen();
	void ChannelsClosed();
	static void Log(const char* aDir, TUint aCount, const TUint8* aP, TInt aLen);
private:
	RHostBridgeChannel iCh;
	TBool iChOpen;
	TInt iPower;					// EPowerOn / EPowerOff: what the stack was last told
	TInt iTarget;					// the state an OPEN / CLOSE in flight goes to
	TBool iResetting;				// a hard reset in progress (off + on), reported as reset phases
	CHbAo* iOpen;
	CHbAo* iRecv;
	CHbAo* iTx;
	CHbAo* iClose;
	HBufC8* iRxBuf;
	TPtr8 iRxPtr;
	HBufC8* iTxBuf;
	TPtr8 iTxPtr;
	TBuf8<16> iOpenOut;
	MRecHCTLDataObserver* iDataObserver;
	MRecHCTLEventObserver* iEventObserver;
	MRecHCTLChannelObserver* iChannelObserver;
	MRecControllerStateObserver* iStateObserver;
	TAny* iVendorObserver;
	TUint iTxCount, iRxCount, iDropped;
	};

// ---------------------------------------------------------------- active objects

void CHbAo::RunL()
	{
	iOwner.Done(iKind, iStatus.Int());
	}

void CHbAo::DoCancel()
	{
	iOwner.CancelAo(iKind, iId);
	}

// ---------------------------------------------------------------- the plug-in

CHbHctl* CHbHctl::NewL()
	{
	CHbHctl* self = new (ELeave) CHbHctl;
	CleanupStack::PushL(self);
	self->ConstructL();
	CleanupStack::Pop(self);
	return self;
	}

void CHbHctl::ConstructL()
	{
	iRxBuf = HBufC8::NewL(HbBt::KMaxPayload);
	iRxPtr.Set(iRxBuf->Des());
	iTxBuf = HBufC8::NewL(KTxBufSize);
	iTxPtr.Set(iTxBuf->Des());
	iOpen = new (ELeave) CHbAo(*this, CHbAo::EOpen);
	iRecv = new (ELeave) CHbAo(*this, CHbAo::ERecv);
	iTx = new (ELeave) CHbAo(*this, CHbAo::ETx);
	iClose = new (ELeave) CHbAo(*this, CHbAo::EClose);
	// the bridge's channel opens without a daemon too (requests then answer KErrNotReady): power-on fails cleanly
	TInt r = iCh.Open(KService);
	iChOpen = (r == KErrNone);
	RDebug::Printf("HBBT: HCTL created, channel %d (state %d)", r, iChOpen ? iCh.State() : 0);
	}

CHbHctl::~CHbHctl()
	{
	delete iOpen;
	delete iRecv;
	delete iTx;
	if (iChOpen && iPower == EPowerOn && !iClose->IsActive())
		{
		// the controller goes back to the host (real mode: BlueZ may take it); nobody waits for the answer
		iClose->iId = iCh.Request(HbBt::KOpClose, KNullDesC8, NULL, iClose->Status());
		User::WaitForRequest(iClose->Status());
		}
	delete iClose;
	if (iChOpen)
		iCh.Close();
	delete iRxBuf;
	delete iTxBuf;
	}

TAny* CHbHctl::Interface(TUid aUid)
	{
	switch (aUid.iUid)
		{
	case KRecHctlInterfaceUid:
		return static_cast<MRecHCTLInterface*>(this);
	case KRecHctlHardResetUid:
		return static_cast<MRecHardResetInitiator*>(this);
	case KRecHctlPowerInterfaceUid:
		return static_cast<MRecHCTLPowerInterface*>(this);
	case KRecHctlNokiaVendorUid:
		return static_cast<MRecH4PlusVendorInterface*>(this);
	default:
		return NULL;
		}
	}

void CHbHctl::Log(const char* aDir, TUint aCount, const TUint8* aP, TInt aLen)
	{
	if (aCount > KLogFirst && (aCount & 255))
		return;
	if (aLen >= 4 && aP[0] == HbBt::KH4Command)
		RDebug::Printf("HBBT: %s #%u command %04x (%d bytes)", aDir, aCount, aP[1] | (aP[2] << 8), aLen);
	else if (aLen >= 6 && aP[0] == HbBt::KH4Event && (aP[1] == 0x0e || aP[1] == 0x0f))
		RDebug::Printf("HBBT: %s #%u event %02x for %04x status %02x", aDir, aCount, aP[1],
					   aP[1] == 0x0e ? (aP[4] | (aP[5] << 8)) : (aLen >= 7 ? aP[5] | (aP[6] << 8) : 0),
					   aP[1] == 0x0e ? (aLen >= 7 ? aP[6] : 0xff) : aP[3]);
	else
		RDebug::Printf("HBBT: %s #%u type %d code %02x (%d bytes)", aDir, aCount, aLen ? aP[0] : -1,
					   aLen > 1 ? aP[1] : 0, aLen);
	}

// ---------------------------------------------------------------- channels and power

void CHbHctl::ChannelsOpen()
	{
	if (iChannelObserver)
		iChannelObserver->MhcoChannelOpen(KAllChannels);
	}

void CHbHctl::ChannelsClosed()
	{
	if (iChannelObserver)
		iChannelObserver->MhcoChannelClosed(KAllChannels);
	}

TInt CHbHctl::MhpiSetPower(TInt aState)
	{
	if (aState != EPowerOn && aState != EPowerOff)
		return KErrArgument;
	if (iOpen->IsActive() || iClose->IsActive())
		return KErrInUse;							// CoreHCI keeps one MhpiSetPower outstanding [V corehci README]
	if (aState == iPower)
		return KErrAlreadyExists;					// CoreHCI counts it as done at once
	iTarget = aState;
	RDebug::Printf("HBBT: power %s requested", aState == EPowerOn ? "on" : "off");
	if (aState == EPowerOn)
		{
		iOpenOut.Zero();
		iOpen->iId = iCh.Request(HbBt::KOpOpen, KNullDesC8, &iOpenOut, iOpen->Status());
		iOpen->Go();
		}
	else
		{
		StopTraffic();
		iClose->iId = iCh.Request(HbBt::KOpClose, KNullDesC8, NULL, iClose->Status());
		iClose->Go();
		}
	return KErrNone;
	}

void CHbHctl::MhriStartHardReset()
	{
	// [inferred] the original's power controller reports a hard reset as phases: off -> started, on -> complete;
	// ours power-cycles the controller through the service (CLOSE, then OPEN, which resets it)
	RDebug::Printf("HBBT: hard reset");
	if (iOpen->IsActive() || iClose->IsActive())
		return;
	iResetting = ETrue;
	if (iStateObserver)
		iStateObserver->McsoProcessHardResetPhaseChange(KErrNone, EFatal, EResetStarted);
	StopTraffic();
	ChannelsClosed();
	iPower = EPowerOff;
	iTarget = EPowerOn;
	iOpenOut.Zero();
	iOpen->iId = iCh.Request(HbBt::KOpOpen, KNullDesC8, &iOpenOut, iOpen->Status());
	iOpen->Go();
	}

void CHbHctl::PowerReached(TInt aError, TInt aState)
	{
	if (aError == KErrNone)
		iPower = aState;
	if (iPower == EPowerOn)
		{
		ChannelsOpen();
		StartRecv();
		}
	else
		ChannelsClosed();
	if (iResetting)
		{
		iResetting = EFalse;
		if (iStateObserver)
			iStateObserver->McsoProcessHardResetPhaseChange(aError, EFatal, EResetComplete);
		return;
		}
	if (iStateObserver)
		iStateObserver->McsoProcessPowerChange(aError, EFatal, aState);
	}

void CHbHctl::StopTraffic()
	{
	iRecv->Cancel();
	iTx->Cancel();
	}

void CHbHctl::ControllerLost(TInt aReason)
	{
	if (iPower == EPowerOff)
		return;
	RDebug::Printf("HBBT: controller lost (%d): Bluetooth off", aReason);
	StopTraffic();
	iPower = EPowerOff;
	ChannelsClosed();
	// reported as an accepted change to "off" (CoreHCI: error 0 = new state taken over [V corehci README]); with an
	// error the stack keeps believing it is on and the UI shows Bluetooth on [V 808 QEMU 2026-12-01: daemon stopped,
	// btui still "on" with KErrHardwareNotAvailable]
	if (iStateObserver)
		iStateObserver->McsoProcessPowerChange(KErrNone, EFatal, EPowerOff);
	}

// ---------------------------------------------------------------- data

TInt CHbHctl::Write(TUint8 aType, const TDesC8& aData)
	{
	if (iPower != EPowerOn)
		return KErrNotReady;
	if (iTx->IsActive())
		return KErrInUse;
	if (aData.Length() < 1 || aData.Length() > KTxBufSize)
		return KErrTooBig;
	iTxPtr.Copy(aData);
	iTxPtr[0] = aType;								// the transport header slot CoreHCI left free
	Log("tx", ++iTxCount, iTxPtr.Ptr(), iTxPtr.Length());
	iTx->iId = iCh.Request(HbBt::KOpTx, iTxPtr, NULL, iTx->Status());
	iTx->Go();
	ChannelsClosed();								// one frame at a time, as the original
	return KErrNone;
	}

void CHbHctl::StartRecv()
	{
	if (iPower != EPowerOn || iRecv->IsActive())
		return;
	iRxPtr.Zero();
	iRecv->iId = iCh.Request(HbBt::KOpRecv, KNullDesC8, &iRxPtr, iRecv->Status());
	iRecv->Go();
	}

void CHbHctl::Deliver(const TDesC8& aBatch)
	{
	HbBt::TBatch b;
	if (HbBt::BatchStart(b, aBatch.Ptr(), aBatch.Length()) < 0)
		{
		RDebug::Printf("HBBT: malformed RECV reply (%d bytes) dropped", aBatch.Length());
		return;
		}
	const HbBt::u8* p = NULL;
	TInt l;
	while ((l = HbBt::BatchNext(b, &p)) >= 0)
		{
		TInt off, len;
		HbBt::TSink sink = HbBt::Classify(p, l, &off, &len);
		Log("rx", ++iRxCount, p, l);
		TPtrC8 pkt(p + off, len);
		switch (sink)
			{
		case HbBt::EEvent:
			if (iEventObserver)
				iEventObserver->MheoProcessEvent(pkt);
			break;
		case HbBt::EAcl:
			if (iDataObserver)
				iDataObserver->MhdoProcessAclData(pkt);
			break;
		case HbBt::ESco:
			if (iDataObserver)
				iDataObserver->MhdoProcessSynchronousData(pkt);
			break;
		default:
			if (!(iDropped++ & 63))
				RDebug::Printf("HBBT: packet type %d (%d bytes) dropped", l ? p[0] : -1, l);
			break;
			}
		if (iPower != EPowerOn)						// an observer switched us off: the rest is stale
			break;
		}
	}

TInt CHbHctl::WriteVendorPacket(const RMessage2& aMsg, TInt /*aParam*/)
	{
	// type-8 frames are the BC02 chip's own channel (FM radio, test commands): no such chip here
	RDebug::Printf("HBBT: vendor (type 8) frame refused");
	aMsg.Complete(KErrNotSupported);
	return KErrNone;
	}

void CHbHctl::Done(CHbAo::TKind aKind, TInt aStatus)
	{
	switch (aKind)
		{
	case CHbAo::EOpen:
		RDebug::Printf("HBBT: OPEN %d (%s, addr %02x:%02x:%02x:%02x:%02x:%02x)", aStatus,
					   iOpenOut.Length() >= 1 && (iOpenOut[0] & 1) ? "real" : "fake",
					   iOpenOut.Length() >= 7 ? iOpenOut[6] : 0, iOpenOut.Length() >= 7 ? iOpenOut[5] : 0,
					   iOpenOut.Length() >= 7 ? iOpenOut[4] : 0, iOpenOut.Length() >= 7 ? iOpenOut[3] : 0,
					   iOpenOut.Length() >= 7 ? iOpenOut[2] : 0, iOpenOut.Length() >= 7 ? iOpenOut[1] : 0);
		PowerReached(aStatus, EPowerOn);
		break;
	case CHbAo::EClose:
		// the controller is off for us whatever the daemon answered (gone, restarted: it has nothing open)
		PowerReached(KErrNone, EPowerOff);
		break;
	case CHbAo::ETx:
		if (aStatus == KErrNone || aStatus == KErrArgument)
			{
			if (aStatus != KErrNone)
				RDebug::Printf("HBBT: the service refused a frame (%d)", aStatus);
			if (iPower == EPowerOn)
				ChannelsOpen();
			}
		else if (aStatus != KErrCancel)
			ControllerLost(aStatus);
		break;
	case CHbAo::ERecv:
		switch (HbBt::RecvAction(aStatus))
			{
		case HbBt::EDeliver:
			Deliver(iRxPtr);
			StartRecv();
			break;
		case HbBt::EControllerLost:
			ControllerLost(aStatus);
			break;
		default:
			break;
			}
		break;
		}
	}

void CHbHctl::CancelAo(CHbAo::TKind aKind, TInt aId)
	{
	// the bridge completes a cancelled request at once with KErrCancel (host-bridge.md "As built")
	if (aId > 0 && iChOpen)
		iCh.Cancel(aId);
	else
		{
		CHbAo* ao = aKind == CHbAo::EOpen ? iOpen : aKind == CHbAo::ERecv ? iRecv : aKind == CHbAo::ETx ? iTx : iClose;
		if (ao->Status() == KRequestPending)
			{
			TRequestStatus* s = &ao->Status();
			User::RequestComplete(s, KErrCancel);
			}
		}
	}

// ---------------------------------------------------------------- ECom

static CHCTLBase* CreateHctlL()
	{
	return CHbHctl::NewL();
	}

const TImplementationProxy KImplementationTable[] =
	{
	IMPLEMENTATION_PROXY_ENTRY(0x102056BE, CreateHctlL)
	};

EXPORT_C const TImplementationProxy* ImplementationGroupProxy(TInt& aTableCount)
	{
	aTableCount = sizeof(KImplementationTable) / sizeof(TImplementationProxy);
	return KImplementationTable;
	}

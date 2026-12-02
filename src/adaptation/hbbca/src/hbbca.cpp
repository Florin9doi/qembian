// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// bcatoisc.dll (ours, "hbbca"): the 808's packet-data BCA, the DLL rawip.dll loads by CommsDat ModemBearer.BCAStack
// ("BcaToIsc"), carrying IP datagrams over the host bridge's `net` service (tools/hostbridge/services/net.py,
// docs/hostbridge/net.md "(a) as built") instead of the ISA data channel to the modem. Shadows the XIP original from
// ROFS3 (hack H-net-hostbridge). Written against the recovered MBca contract (src/recovered/bcatoisc/README.md
// "Interface our replacement must implement", src/recovered/_shared/inc/bca/bca.h); original work, no EPL code.
//
// The control plane is untouched: nokiatsy + the fake modem's GPDS still create and activate the context (and the
// address the phone uses); only the data plane moves. rawip passes the context's channel name ("Int_<n>"): logged only.
//
// Flow: Open -> host-bridge channel "net" + OPEN -> one RECV kept outstanding (the daemon answers it with a batch of
// packets as soon as one is queued) -> Read hands out the batch one datagram per call. Write -> TX, completed on the
// daemon's reply (that reply is the flow control). Errors the daemon or the bridge reports are absorbed: Write always
// completes KErrNone; a RECV/TX answered KErrNotReady (no daemon, a restarted one: the LDD re-opens the channel, the
// new daemon knows no link) makes us send OPEN again every 300 ms until it works. Only DOWN (KErrDisconnected: the
// Linux side of the link went away) reaches rawip, as the pending Read's error, which tears the connection down.
#include <e32base.h>
#include <e32debug.h>
#include "hostbridge_inline.h"
#include "bca/bca.h"
#include "hbbcamap.h"

_LIT8(KService, "net");
const TInt KRetryUs = 300000;
const TInt KLogFirst = 6;				// packets logged one by one, each way; then every 1024th

class CHbBca;

// one active object per outstanding thing: the OPEN request, the RECV, the TX, the retry timer
class CHbAo : public CActive
	{
public:
	enum TKind { ECtl, ERecv, ETx, ERetry };
	CHbAo(CHbBca& aOwner, TKind aKind) : CActive(EPriorityStandard), iId(0), iOwner(aOwner), iKind(aKind)
		{
		CActiveScheduler::Add(this);
		}
	~CHbAo() { Cancel(); }
	void Go() { SetActive(); }
	TRequestStatus& Status() { return iStatus; }
	TInt iId;							// the host-bridge request id (> 0), or the error Request returned
private:
	void RunL();
	void DoCancel();
	CHbBca& iOwner;
	TKind iKind;
	};

class CHbBca : public CBase, public MBca
	{
public:
	static CHbBca* NewL();
	~CHbBca();
	// MBca
	void Release();
	void Open(TRequestStatus& aStatus, const TDesC& aChannelId);
	void Close();
	void Shutdown(TRequestStatus& aStatus);
	void Read(TRequestStatus& aStatus, TDes8& aBuf);
	void Write(TRequestStatus& aStatus, const TDesC8& aBuf);
	void CancelRead();
	void CancelWrite();
	void Ioctl(TRequestStatus& aStatus, TUint aOptLevel, TUint aOptName, TDes8& aOpt);
	void CancelIoctl();
	// from the active objects
	void Done(CHbAo::TKind aKind, TInt aStatus);
	void CancelAo(CHbAo::TKind aKind, TInt aId);
private:
	CHbBca() : iRxPtr(NULL, 0) {}
	void ConstructL();
	void SendOpen();
	void StartRecv();
	void TryDeliver();
	void ScheduleRetry();
	void StopAll();
	static void Complete(TRequestStatus*& aStatus, TInt aResult);
	static void LogPacket(const char* aDir, TUint aCount, const TDesC8& aPkt);
private:
	RHostBridgeChannel iCh;
	TBool iChOpen;
	TBool iUp;							// OPEN answered and no error since
	TBool iDown;						// DOWN seen: reads fail with KErrDisconnected until the next Open
	TInt iMtu;
	CHbAo* iCtl;
	CHbAo* iRecv;
	CHbAo* iTx;
	CHbAo* iRetry;
	RTimer iTimer;
	TBuf<HbBca::KMaxChannelName> iName;
	TBuf8<2 + HbBca::KMaxChannelName> iOpenIn;
	TBuf8<8> iOpenOut;
	HBufC8* iRxBuf;
	TPtr8 iRxPtr;
	HbBca::TBatch iBatch;
	TRequestStatus* iOpenStatus;
	TRequestStatus* iReadStatus;
	TDes8* iReadBuf;
	TRequestStatus* iWriteStatus;
	TUint iTxCount, iRxCount, iDropped, iRetries;
	};

class CHbBcaFactory : public CBase, public MBcaFactory
	{
public:
	void Release() { delete this; }
	MBca* NewBcaL() { return CHbBca::NewL(); }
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

// ---------------------------------------------------------------- the BCA

CHbBca* CHbBca::NewL()
	{
	CHbBca* self = new (ELeave) CHbBca;
	CleanupStack::PushL(self);
	self->ConstructL();
	CleanupStack::Pop(self);
	return self;
	}

void CHbBca::ConstructL()
	{
	iRxBuf = HBufC8::NewL(HbBca::KMaxPayload);
	iRxPtr.Set(iRxBuf->Des());
	User::LeaveIfError(iTimer.CreateLocal());
	iCtl = new (ELeave) CHbAo(*this, CHbAo::ECtl);
	iRecv = new (ELeave) CHbAo(*this, CHbAo::ERecv);
	iTx = new (ELeave) CHbAo(*this, CHbAo::ETx);
	iRetry = new (ELeave) CHbAo(*this, CHbAo::ERetry);
	iMtu = HbBca::KMtu;
	}

CHbBca::~CHbBca()
	{
	StopAll();
	delete iCtl;
	delete iRecv;
	delete iTx;
	delete iRetry;
	iTimer.Close();
	delete iRxBuf;
	}

void CHbBca::Complete(TRequestStatus*& aStatus, TInt aResult)
	{
	if (aStatus)
		{
		User::RequestComplete(aStatus, aResult);		// sets aStatus to NULL
		aStatus = NULL;
		}
	}

void CHbBca::LogPacket(const char* aDir, TUint aCount, const TDesC8& aPkt)
	{
	if (aCount > KLogFirst && (aCount & 1023))
		return;
	const TUint8* p = aPkt.Ptr();
	if (aPkt.Length() >= 20 && (p[0] >> 4) == 4)
		RDebug::Printf("HBBCA: %s #%u %d bytes proto %u %u.%u.%u.%u -> %u.%u.%u.%u", aDir, aCount, aPkt.Length(), p[9],
					   p[12], p[13], p[14], p[15], p[16], p[17], p[18], p[19]);
	else
		RDebug::Printf("HBBCA: %s #%u %d bytes (first byte %02x)", aDir, aCount, aPkt.Length(),
					   aPkt.Length() ? p[0] : 0);
	}

void CHbBca::Release()
	{
	delete this;									// the destructor stops everything
	}

void CHbBca::Open(TRequestStatus& aStatus, const TDesC& aChannelId)
	{
	TRequestStatus* s = &aStatus;
	aStatus = KRequestPending;
	StopAll();										// opened again: start clean
	iName = aChannelId.Left(HbBca::KMaxChannelName);
	TInt r = iCh.Open(KService);
	RDebug::Printf("HBBCA: open channel %d (state %d)", r, r == KErrNone ? iCh.State() : 0);
	if (r != KErrNone)
		{
		Complete(s, r);
		return;
		}
	iChOpen = ETrue;
	iDown = EFalse;
	iOpenStatus = s;
	SendOpen();
	}

void CHbBca::SendOpen()
	{
	TUint8* b = const_cast<TUint8*>(iOpenIn.Ptr());
	iOpenIn.SetLength(HbBca::PackOpen(b, iName.Ptr(), iName.Length()));
	iOpenOut.Zero();
	iCtl->iId = iCh.Request(HbBca::KOpOpen, iOpenIn, &iOpenOut, iCtl->Status());
	iCtl->Go();
	}

void CHbBca::StartRecv()
	{
	if (!iChOpen || !iUp || iRecv->IsActive() || iBatch.iLeft > 0)
		return;
	iRxPtr.Zero();
	iRecv->iId = iCh.Request(HbBca::KOpRecv, KNullDesC8, &iRxPtr, iRecv->Status());
	iRecv->Go();
	}

void CHbBca::ScheduleRetry()
	{
	iUp = EFalse;
	if (!iChOpen || iDown || iRetry->IsActive() || iCtl->IsActive())
		return;
	iTimer.After(iRetry->Status(), KRetryUs);
	iRetry->Go();
	}

void CHbBca::TryDeliver()
	{
	while (iReadStatus && iBatch.iLeft > 0)
		{
		const HbBca::u8* p = NULL;
		TInt l = HbBca::BatchNext(iBatch, &p);
		if (l < 0)
			break;
		if (l == 0 || l > iReadBuf->MaxLength())
			{
			if (!(iDropped++ & 63))
				RDebug::Printf("HBBCA: %d-byte packet dropped (read buffer %d; %u dropped)", l, iReadBuf->MaxLength(),
							   iDropped);
			continue;
			}
		iReadBuf->Copy(p, l);
		LogPacket("rx", ++iRxCount, *iReadBuf);
		Complete(iReadStatus, KErrNone);
		}
	if (iBatch.iLeft <= 0)
		StartRecv();
	}

void CHbBca::Done(CHbAo::TKind aKind, TInt aStatus)
	{
	switch (aKind)
		{
	case CHbAo::ECtl:
		if (aStatus == KErrNone)
			{
			iUp = ETrue;
			iMtu = HbBca::OpenMtu(iOpenOut.Ptr(), iOpenOut.Length());
			RDebug::Printf("HBBCA: link up (%s, mtu %d, retries %u)", iOpenStatus ? "open" : "re-open", iMtu, iRetries);
			Complete(iOpenStatus, KErrNone);
			StartRecv();
			}
		else if (iOpenStatus)
			{
			RDebug::Printf("HBBCA: OPEN failed %d", aStatus);		// no daemon / no link: rawip fails the connection
			Complete(iOpenStatus, aStatus);
			}
		else
			ScheduleRetry();
		break;
	case CHbAo::ERecv:
		switch (HbBca::RecvAction(aStatus))
			{
		case HbBca::EDeliver:
			if (HbBca::BatchStart(iBatch, iRxPtr.Ptr(), iRxPtr.Length()) < 0)
				{
				RDebug::Printf("HBBCA: malformed RECV reply (%d bytes)", iRxPtr.Length());
				iBatch.iLeft = 0;
				}
			TryDeliver();
			break;
		case HbBca::EDown:
			RDebug::Printf("HBBCA: link down (DOWN)");
			iUp = EFalse;
			iDown = ETrue;
			iBatch.iLeft = 0;
			Complete(iReadStatus, KErrDisconnected);
			break;
		case HbBca::EReopen:
			if (!(iRetries & 31))
				RDebug::Printf("HBBCA: RECV %d: opening again", aStatus);
			++iRetries;
			ScheduleRetry();
			break;
		default:
			break;
			}
		break;
	case CHbAo::ETx:
		Complete(iWriteStatus, KErrNone);			// dropped or not: never an error to rawip
		if (aStatus == KErrNotReady || aStatus == KErrBadHandle)
			ScheduleRetry();
		break;
	case CHbAo::ERetry:
		if (aStatus == KErrNone && iChOpen && !iDown && !iCtl->IsActive())
			SendOpen();
		break;
		}
	}

void CHbBca::CancelAo(CHbAo::TKind aKind, TInt aId)
	{
	if (aKind == CHbAo::ERetry)
		iTimer.Cancel();
	else if (aId > 0)
		iCh.Cancel(aId);							// the LDD completes it at once with KErrCancel
	// aId < 0: Request failed and already completed the status; CActive::Cancel just collects it
	}

void CHbBca::Read(TRequestStatus& aStatus, TDes8& aBuf)
	{
	TRequestStatus* s = &aStatus;
	aStatus = KRequestPending;
	if (iReadStatus)
		{
		Complete(s, KErrInUse);
		return;
		}
	if (iDown)
		{
		Complete(s, KErrDisconnected);
		return;
		}
	if (!iChOpen)
		{
		Complete(s, KErrNotReady);
		return;
		}
	iReadStatus = s;
	iReadBuf = &aBuf;
	TryDeliver();
	}

void CHbBca::Write(TRequestStatus& aStatus, const TDesC8& aBuf)
	{
	TRequestStatus* s = &aStatus;
	aStatus = KRequestPending;
	if (iWriteStatus)
		{
		Complete(s, KErrInUse);
		return;
		}
	if (!iChOpen)
		{
		Complete(s, KErrNotReady);
		return;
		}
	LogPacket("tx", ++iTxCount, aBuf);
	if (!iUp || aBuf.Length() == 0 || aBuf.Length() > HbBca::KMaxPayload)
		{
		++iDropped;									// link not (yet again) up: the packet is lost, as on a radio
		Complete(s, KErrNone);
		return;
		}
	iWriteStatus = s;
	iTx->iId = iCh.Request(HbBca::KOpTx, aBuf, NULL, iTx->Status());
	iTx->Go();
	}

void CHbBca::CancelRead()
	{
	Complete(iReadStatus, KErrCancel);				// the RECV stays outstanding: its packets wait in the batch
	}

void CHbBca::CancelWrite()
	{
	if (iWriteStatus)
		{
		iTx->Cancel();
		Complete(iWriteStatus, KErrCancel);
		}
	}

void CHbBca::Ioctl(TRequestStatus& aStatus, TUint aOptLevel, TUint aOptName, TDes8& /*aOpt*/)
	{
	RDebug::Printf("HBBCA: Ioctl %u/%u: not supported", aOptLevel, aOptName);
	TRequestStatus* s = &aStatus;
	User::RequestComplete(s, KErrNotSupported);		// as bcatoisc: every option
	}

void CHbBca::CancelIoctl()
	{
	}

void CHbBca::StopAll()
	{
	if (iRetry)
		{
		iRetry->Cancel();
		iCtl->Cancel();
		iRecv->Cancel();
		iTx->Cancel();
		}
	Complete(iOpenStatus, KErrCancel);
	Complete(iReadStatus, KErrCancel);
	Complete(iWriteStatus, KErrCancel);
	iBatch.iLeft = 0;
	iUp = EFalse;
	if (iChOpen)
		{
		RDebug::Printf("HBBCA: close (tx %u rx %u dropped %u retries %u)", iTxCount, iRxCount, iDropped, iRetries);
		iCh.Close();								// the daemon's net handler closes the link with the channel
		iChOpen = EFalse;
		}
	}

void CHbBca::Close()
	{
	StopAll();
	}

void CHbBca::Shutdown(TRequestStatus& aStatus)
	{
	StopAll();
	TRequestStatus* s = &aStatus;
	User::RequestComplete(s, KErrNone);
	}

// ordinal 1, as bcatoisc.dll's
EXPORT_C MBcaFactory* NewBcaFactoryL()
	{
	return new (ELeave) CHbBcaFactory;
	}

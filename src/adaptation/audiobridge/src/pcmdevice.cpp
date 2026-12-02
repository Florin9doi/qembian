// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// rawhwdevice.dll (ours): the PCM16 hardware device under A3F's audiocodec, over the host bridge's `audio` service in
// message mode (one REQUEST per buffer, answered when the host has queued it). Original work; contract in
// inc/audiobridge.h and src/recovered/rawhwdevice/README.md, protocol in docs/hostbridge/audio.md.
//
// Play:   Start(decode) opens a channel + stream; one buffer at a time is lent to the observer (FillThisHwBuffer,
//         always from RunL); a filled buffer becomes a WRITE (the LDD copies the payload at once, so the buffer can be
//         lent again); at most KMaxWrites WRITEs wait for the host, which paces the stream. The last buffer (flag or
//         empty) is followed by DRAIN; its answer ends the stream: Stopped() (asynchronously, once).
// Record: Start(encode) opens the stream and READs; each answer goes to the observer (EmptyThisHwBuffer,
//         synchronous) and the next READ is sent when the buffer comes back (ThisHwBufferEmptied).
// Errors: no channel / no daemon / stream refused -> Start returns the error (nothing posted). A request failing
//         while running -> Error(KErrDied) once, then stopped. Underruns are the host's business (silence, counted).
#include <e32debug.h>
#include <ecom/implementationproxy.h>
#include "audiobridge.h"
#include "hostbridge_inline.h"

namespace {

_LIT8(KService, "audio");
const TInt KMaxWrites = 2;				// WRITEs waiting for the host (+ one buffer with the observer)
const TInt KOpenTimeout = 2000000;		// us: a daemon that does not answer OPEN fails Start, no hang
const TInt KReadBytes = 8192;			// READ answer buffer (the host answers at most what we asked for)

class CPcmBridge;

// one request on the channel
class CBridgeReq : public CActive
	{
public:
	enum TKind { EWrite, ERead, EDrain, EControl };
	CBridgeReq(CPcmBridge& aOwner) : CActive(EPriorityStandard), iOwner(aOwner), iOutPtr(NULL, 0)
		{ CActiveScheduler::Add(this); }
	~CBridgeReq() { Cancel(); delete iOut; }
	// < 0: not sent (the error is returned, nothing completes later)
	TInt Send(RHostBridgeChannel& aBridge, TKind aKind, TUint32 aOp, const TDesC8& aIn, TInt aOutMax);
	TKind Kind() const { return iKind; }
	const TDesC8& Out() const { return iOutPtr; }
private:
	void RunL();
	void DoCancel();
private:
	CPcmBridge& iOwner;
	RHostBridgeChannel* iBridge;
	TKind iKind;
	TInt iId;
	HBufC8* iOut;
	TPtr8 iOutPtr;
	};

// posts the observer calls that must not happen inside the caller's call (FillThisHwBuffer, Stopped)
class CPoster : public CActive
	{
public:
	CPoster(CPcmBridge& aOwner) : CActive(EPriorityStandard), iOwner(aOwner) { CActiveScheduler::Add(this); }
	~CPoster() { Cancel(); }
	void Post();
private:
	void RunL();
	void DoCancel() {}
	CPcmBridge& iOwner;
	};

class CPcmBridge : public CHwDeviceSeam
	{
public:
	static CPcmBridge* NewL();
	~CPcmBridge();
	// the seam
	TInt Start(TInt aFunc, TInt aFlow);
	TInt Stop();
	TInt Pause();
	TInt Init(THwInitParams& aParams);
	TAny* CustomInterface(TUid aInterface);
	TInt ThisHwBufferFilled(CMMFBuffer& aBuffer);
	TInt ThisHwBufferEmptied(CMMFBuffer& aBuffer);
	TInt SetConfig(THwTaskConfig& aConfig);
	TInt StopAndDeleteCodec();
	TInt DeleteCodec();
	// from the active objects
	void RequestDone(CBridgeReq* aReq, TInt aStatus);
	void Posted();
private:
	enum TState { ENew, EStopped, EPlaying, ERecording, EDeleted };
	CPcmBridge() : iHz(8000), iChannels(1) {}
	void ConstructL();
	TInt OpenStream(TInt aDir);
	void CloseStream();				// cancels every request, closes the channel (the host drops the stream)
	TInt Send(CBridgeReq::TKind aKind, TUint32 aOp, const TDesC8& aIn, TInt aOutMax);
	void SendControl(TUint32 aOp);
	TInt Outstanding(CBridgeReq::TKind aKind) const;
	void Fill();
	void SendRead();
	void Fail(TInt aError);
	void PostStopped();
private:
	MHwDeviceObserver* iObserver;
	TState iState;
	TBool iPaused;
	TBool iLent;					// iBuffer is with the observer
	TBool iEnding;					// play: the last buffer came, DRAIN sent
	TBool iWantFill;
	TBool iWantStopped;
	TInt iHz;
	TInt iChannels;
	TInt iBytes;					// buffer size of the running stream
	TBool iBridgeOpen;
	RHostBridgeChannel iBridge;
	CMMFDataBuffer* iBuffer;
	CPoster* iPoster;
	RPointerArray<CBridgeReq> iReqs;
	};

// ------------------------------------------------------------------ CBridgeReq

TInt CBridgeReq::Send(RHostBridgeChannel& aBridge, TKind aKind, TUint32 aOp, const TDesC8& aIn, TInt aOutMax)
	{
	iBridge = &aBridge;
	iKind = aKind;
	TDes8* out = NULL;
	if (aOutMax > 0)
		{
		if (!iOut || iOut->Des().MaxLength() < aOutMax)
			{
			delete iOut;
			iOut = NULL;
			iOut = HBufC8::New(aOutMax);
			if (!iOut)
				return KErrNoMemory;
			}
		iOutPtr.Set(iOut->Des());
		iOutPtr.Zero();
		out = &iOutPtr;
		}
	else
		iOutPtr.Set(NULL, 0, 0);
	iId = aBridge.Request(aOp, aIn, out, iStatus);
	if (iId < 0)
		{
		User::WaitForRequest(iStatus);		// Request completed it with the error: consume the signal
		return iId;
		}
	SetActive();
	return KErrNone;
	}

void CBridgeReq::RunL()
	{
	iId = 0;
	iOwner.RequestDone(this, iStatus.Int());
	}

void CBridgeReq::DoCancel()
	{
	// the LDD completes a cancelled request at once (KErrCancel); a late reply is dropped by id
	if (iId > 0)
		iBridge->Cancel(iId);
	iId = 0;
	}

// ------------------------------------------------------------------ CPoster

void CPoster::Post()
	{
	if (IsActive())
		return;
	iStatus = KRequestPending;
	SetActive();
	TRequestStatus* s = &iStatus;
	User::RequestComplete(s, KErrNone);
	}

void CPoster::RunL()
	{
	iOwner.Posted();
	}

// ------------------------------------------------------------------ CPcmBridge

CPcmBridge* CPcmBridge::NewL()
	{
	CPcmBridge* self = new (ELeave) CPcmBridge;
	CleanupStack::PushL(self);
	self->ConstructL();
	CleanupStack::Pop(self);
	return self;
	}

void CPcmBridge::ConstructL()
	{
	iPoster = new (ELeave) CPoster(*this);
	}

CPcmBridge::~CPcmBridge()
	{
	CloseStream();					// silently: nothing is posted
	delete iPoster;
	iReqs.ResetAndDestroy();
	delete iBuffer;
	}

TInt CPcmBridge::Init(THwInitParams& aParams)
	{
	if (iState == EPlaying || iState == ERecording)
		return KErrInUse;
	iObserver = aParams.iObserver;
	iState = EStopped;
	return KErrNone;
	}

TInt CPcmBridge::SetConfig(THwTaskConfig& aConfig)
	{
	TInt hz = AudioBridgeRateHz(aConfig.iRate);
	if (hz)
		iHz = hz;
	iChannels = aConfig.iStereoMode == 1 ? 1 : 2;
	return KErrNone;
	}

TAny* CPcmBridge::CustomInterface(TUid /*aInterface*/)
	{
	return NULL;					// as the original: audiocodec skips what it gets NULL for
	}

TInt CPcmBridge::Outstanding(CBridgeReq::TKind aKind) const
	{
	TInt n = 0;
	for (TInt i = 0; i < iReqs.Count(); ++i)
		if (iReqs[i]->IsActive() && iReqs[i]->Kind() == aKind)
			++n;
	return n;
	}

TInt CPcmBridge::Send(CBridgeReq::TKind aKind, TUint32 aOp, const TDesC8& aIn, TInt aOutMax)
	{
	if (!iBridgeOpen)
		return KErrNotReady;
	CBridgeReq* r = NULL;
	for (TInt i = 0; i < iReqs.Count() && !r; ++i)
		if (!iReqs[i]->IsActive())
			r = iReqs[i];
	if (!r)
		{
		r = new CBridgeReq(*this);
		if (!r)
			return KErrNoMemory;
		TInt e = iReqs.Append(r);
		if (e != KErrNone)
			{
			delete r;
			return e;
			}
		}
	return r->Send(iBridge, aKind, aOp, aIn, aOutMax);
	}

void CPcmBridge::SendControl(TUint32 aOp)
	{
	TInt r = Send(CBridgeReq::EControl, aOp, KNullDesC8, 0);
	if (r != KErrNone)
		Fail(r);
	}

TInt CPcmBridge::OpenStream(TInt aDir)
	{
	TInt r = iBridge.Open(KService);
	if (r != KErrNone)
		{
		RDebug::Printf("AUDIOBRIDGE: no host-bridge channel (%d)", r);
		return r == KErrNotFound ? KErrNotSupported : KErrNotReady;
		}
	iBridgeOpen = ETrue;
	iBytes = AudioBridgeBufferBytes(iHz, iChannels);
	TBuf8<28> in;
	const TUint32 w[6] = { (TUint32)aDir, (TUint32)iHz, (TUint32)iChannels | (KAudioFormatS16LE << 16), (TUint32)iBytes,
						   4, KAudioTransportMessage };
	in.Copy(reinterpret_cast<const TUint8*>(w), sizeof(w));
	TBuf8<16> out;
	TRequestStatus s;
	TInt id = iBridge.Request(EAudioOpen, in, &out, s);
	if (id < 0)
		{
		User::WaitForRequest(s);
		r = id;
		}
	else
		{
		RTimer t;
		r = t.CreateLocal();
		if (r == KErrNone)
			{
			TRequestStatus ts;
			t.After(ts, KOpenTimeout);
			User::WaitForRequest(s, ts);
			if (s == KRequestPending)
				{
				iBridge.Cancel(id);
				User::WaitForRequest(s);
				r = KErrTimedOut;
				}
			else
				{
				t.Cancel();
				User::WaitForRequest(ts);
				r = s.Int();
				}
			t.Close();
			}
		else
			{
			iBridge.Cancel(id);
			User::WaitForRequest(s);
			}
		}
	if (r == KErrNone && (!iBuffer || (TInt)iBuffer->Data().MaxLength() < iBytes))
		{
		delete iBuffer;
		iBuffer = NULL;
		TRAP(r, iBuffer = CMMFDataBuffer::NewL(iBytes));
		}
	RDebug::Printf("AUDIOBRIDGE: open %s %d Hz %d ch, %d-byte buffers -> %d", aDir == KAudioDirPlay ? "play" : "record",
				   iHz, iChannels, iBytes, r);
	if (r != KErrNone)
		{
		CloseStream();
		return r == KErrNotFound || r == KErrArgument ? KErrNotSupported : r;
		}
	return KErrNone;
	}

void CPcmBridge::CloseStream()
	{
	for (TInt i = 0; i < iReqs.Count(); ++i)
		iReqs[i]->Cancel();
	if (iBridgeOpen)
		iBridge.Close();			// the daemon closes the stream with the channel (queued data dropped)
	iBridgeOpen = EFalse;
	iWantFill = EFalse;
	}

TInt CPcmBridge::Start(TInt aFunc, TInt /*aFlow*/)
	{
	if (iState == ENew || iState == EDeleted)
		return KErrNotReady;
	if (iState == EPlaying || iState == ERecording)
		{
		if (!iPaused)
			return KErrAlreadyExists;
		iPaused = EFalse;
		SendControl(EAudioResume);
		if (iState == EPlaying)
			Fill();
		else if (!iLent && Outstanding(CBridgeReq::ERead) == 0)
			SendRead();
		return KErrNone;
		}
	if (aFunc != KDevDecode && aFunc != KDevEncode)
		return KErrNotSupported;
	TInt r = OpenStream(aFunc == KDevDecode ? KAudioDirPlay : KAudioDirRecord);
	if (r != KErrNone)
		return r;
	iPaused = iLent = iEnding = EFalse;
	if (aFunc == KDevDecode)
		{
		iState = EPlaying;
		Fill();
		}
	else
		{
		iState = ERecording;
		SendRead();
		}
	return KErrNone;
	}

TInt CPcmBridge::Pause()
	{
	if ((iState != EPlaying && iState != ERecording) || iPaused)
		return KErrNotReady;
	iPaused = ETrue;
	iWantFill = EFalse;
	if (iState == ERecording)
		for (TInt i = 0; i < iReqs.Count(); ++i)
			if (iReqs[i]->Kind() == CBridgeReq::ERead)
				iReqs[i]->Cancel();
	SendControl(EAudioPause);
	return KErrNone;
	}

TInt CPcmBridge::Stop()
	{
	if (iState != EPlaying && iState != ERecording)
		return KErrNone;
	CloseStream();
	iState = EStopped;
	iPaused = iLent = iEnding = EFalse;
	PostStopped();
	return KErrNone;
	}

TInt CPcmBridge::StopAndDeleteCodec()
	{
	Stop();
	return DeleteCodec();
	}

TInt CPcmBridge::DeleteCodec()
	{
	CloseStream();
	if (iState == EPlaying || iState == ERecording)
		iState = EStopped;
	delete iBuffer;
	iBuffer = NULL;
	iState = EDeleted;
	return KErrNone;
	}

void CPcmBridge::PostStopped()
	{
	iWantStopped = ETrue;
	iPoster->Post();
	}

void CPcmBridge::Fill()
	{
	iWantFill = ETrue;
	iPoster->Post();
	}

void CPcmBridge::Posted()
	{
	if (iWantStopped)
		{
		iWantStopped = EFalse;
		if (iObserver)
			iObserver->Stopped();
		}
	if (iWantFill)
		{
		iWantFill = EFalse;
		if (iState == EPlaying && !iPaused && !iLent && !iEnding && iBuffer &&
			Outstanding(CBridgeReq::EWrite) < KMaxWrites)
			{
			iBuffer->Data().SetLength(iBytes);
			iBuffer->SetPosition(0);
			iBuffer->SetLastBuffer(EFalse);
			iLent = ETrue;
			iObserver->FillThisHwBuffer(*iBuffer);
			}
		}
	}

TInt CPcmBridge::ThisHwBufferFilled(CMMFBuffer& aBuffer)
	{
	iLent = EFalse;
	if (iState != EPlaying || iEnding)
		return KErrNone;			// stopped meanwhile: the data goes nowhere
	const TDesC8& data = static_cast<CMMFDataBuffer&>(aBuffer).Data();
	const TBool last = aBuffer.LastBuffer() || data.Length() == 0;
	if (data.Length() > 0)
		{
		TInt r = Send(CBridgeReq::EWrite, EAudioWrite, data.Left(KHostBridgeMaxPayload), 0);
		if (r != KErrNone)
			{
			Fail(r);
			return KErrNone;
			}
		}
	if (last)
		{
		iEnding = ETrue;
		TInt r = Send(CBridgeReq::EDrain, EAudioDrain, KNullDesC8, 0);		// after the writes on the channel
		if (r != KErrNone)
			Fail(r);
		}
	else if (!iPaused)
		Fill();
	return KErrNone;
	}

void CPcmBridge::SendRead()
	{
	TUint32 max = iBytes;
	TPckgC<TUint32> in(max);
	TInt r = Send(CBridgeReq::ERead, EAudioRead, in, KReadBytes);
	if (r != KErrNone)
		Fail(r);
	}

TInt CPcmBridge::ThisHwBufferEmptied(CMMFBuffer& /*aBuffer*/)
	{
	iLent = EFalse;
	if (iState == ERecording && !iPaused && Outstanding(CBridgeReq::ERead) == 0)
		SendRead();
	return KErrNone;
	}

void CPcmBridge::RequestDone(CBridgeReq* aReq, TInt aStatus)
	{
	if (iState != EPlaying && iState != ERecording)
		return;
	if (aStatus == KErrCancel)
		return;
	if (aStatus != KErrNone)
		{
		RDebug::Printf("AUDIOBRIDGE: request %d failed %d", aReq->Kind(), aStatus);
		Fail(aStatus);
		return;
		}
	switch (aReq->Kind())
		{
		case CBridgeReq::EWrite:
			if (!iPaused && !iEnding)
				Fill();
			break;
		case CBridgeReq::EDrain:
			RDebug::Printf("AUDIOBRIDGE: play drained");
			CloseStream();
			iState = EStopped;
			iEnding = EFalse;
			PostStopped();
			break;
		case CBridgeReq::ERead:
			if (iPaused || !iBuffer)
				break;
			iBuffer->Data().Copy(aReq->Out().Left(iBuffer->Data().MaxLength()));
			iBuffer->SetPosition(0);
			iBuffer->SetLastBuffer(EFalse);
			iLent = ETrue;
			iObserver->EmptyThisHwBuffer(*iBuffer);		// synchronous; the next READ when it comes back
			break;
		default:
			break;
		}
	}

void CPcmBridge::Fail(TInt aError)
	{
	if (iState != EPlaying && iState != ERecording)
		return;
	RDebug::Printf("AUDIOBRIDGE: stream lost (%d): Error(KErrDied)", aError);
	CloseStream();
	iState = EStopped;
	iPaused = iLent = iEnding = EFalse;
	if (iObserver)
		iObserver->Error(KErrDied);
	}

TAny* NewPcmBridgeL()
	{
	return static_cast<CHwDeviceSeam*>(CPcmBridge::NewL());
	}

const TImplementationProxy KProxy[] = { IMPLEMENTATION_PROXY_ENTRY(0x1020659D, NewPcmBridgeL) };

}

EXPORT_C const TImplementationProxy* ImplementationGroupProxy(TInt& aCount)
	{
	aCount = sizeof(KProxy) / sizeof(KProxy[0]);
	return KProxy;
	}

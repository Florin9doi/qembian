// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// aamdaif.dll (ours): the 808's audio link factory (export 2, the only one any module imports: AudioServerProxy's
// CAudioLink and audioprocessingengine.dll). Original work, written against the recovered contract
// (src/recovered/aamdaif/README.md, docs/hostbridge/audio.md "The aamdaif seam"); no EPL code.
//
// Who asks for which link [V: Ghidra aamdaif / audioprocessingengine / mixeraudiolink / saaudioserver, 2026-11-30]:
//   types 1..6   a codec HW device (through CAudioLink) asks for a MIXER link: an input of the audio processing
//                engine (EAP) inside the audio server. The server's stream Activate sends an EAP control for that
//                input and panics "AudioServer -2" unless the link attached it (libeapcontrolup ord24 with the
//                stream handle from RAudioLink Query). These are made by the ORIGINAL factory (its code stays in the
//                ROM; our factory owns one and tail-calls its CreateLinkL, so its leaves never cross our frames).
//
// This module is a ROM blob (tools/recovered/build.py): no unwind tables, so nothing may leave through our frames:
// everything here is non-leaving (allocation failure = NULL), and the one call that can leave is a tail call.
//   types 7..20  the EAP asks for its DEVICE links (7 = 48 kHz stereo out, 8 = 48 kHz stereo in, 9..12 = 8/16 kHz
//                mono, 0x0e.. accessories/HDMI/car mode): the mixed output of every stream (PCM, decoded AAC/MP3,
//                tones) with the phone's volume applied. These are ours: CHostLink, PCM to/from the host bridge's
//                `audio` service. A codec device that asks for 9..12 directly gets one too.
//
// The link interface (slots of the stock CRawMdaifAudioLink as its clients call them): 0/1 destructor, 3 SetParamsL
// (TAudioLinkParams), 4 Params(), 6 SetObserver, 7 StartL(0), 8 StopL, 9 Pause, 10 play buffer back (filled),
// 11 record buffer back (emptied), 12 one parameter, 14 SetMode(m) -> error, 16 Mode() -> 0/2. The observer:
// {0 LinkError(e), 1 ToBeFilled(buffer) (play), 2 ToBeEmptied(buffer) (record), 3 event}. The EAP fills / reads
// Length() bytes in blocks of 160/320/480 samples x bytes-per-sample (8/16/48 kHz), planar in each block for stereo
// (left half, then right half) [V audioprocessingengine 0x808fba40, 0x808fcb76].
#include <e32debug.h>
#include <mmf/server/mmfdatabuffer.h>
#include "audiobridge.h"
#include "hostbridge_inline.h"

// ------------------------------------------------------------------ ROM libraries, by ordinal (imports/*.def)
extern "C" {
TAny* AacParamsCtor(TAny* aParams);						// aacommon 24: TAudioLinkParams() (88 bytes)
void AacSetSampleRate(TAny* aParams, TInt aRateBit);	// aacommon 16
void AacSetChannels(TAny* aParams, TInt aStereoMode);	// aacommon 17
void AacSetMode(TAny* aParams, TInt aMode);				// aacommon 19
void AacSetDirection(TAny* aParams, TInt aDir);			// aacommon 21: 1 play, 2 record
TInt AacSampleRate(TAny* aParams);						// aacommon 28: TTaskSampleRate bit
TInt AacChannels(TAny* aParams);						// aacommon 29: 1 mono, else stereo
TInt AacBytesPerSample(TAny* aParams);					// aacommon 35
TAny* HbOriginalFactory();								// the original aamdaif.dll export 2 (may leave: OOM)
}

// The client's observer. Declared outside the anonymous namespace: with no implementation in this file, GCC would
// otherwise prove every call pure and emit __cxa_pure_virtual (regression: "Pure virtual 174" in the EAP, 2026-12-01).
class MLinkObserver
	{
public:
	virtual void LinkError(TInt aError) = 0;
	virtual TInt ToBeFilled(CMMFBuffer* aBuffer) = 0;
	virtual TInt ToBeEmptied(CMMFBuffer* aBuffer) = 0;
	virtual TInt Event(TInt aEvent) = 0;
	};


namespace {

// ------------------------------------------------------------------ the seam's shapes (ours, laid out as called)

struct TLinkConfig					// CAudioLink::FillConfig / the EAP's config builder
	{
	TInt iRate;						// TTaskSampleRate bit
	TInt iChannels;					// stereo mode (1 mono)
	TInt iType;						// link type
	TInt iSubType;
	TInt iServerArg4;				// RAudioLink Query argument (mixer)
	TInt iServerArg5;				// RAudioServer* (mixer)
	};

// one signature for every slot: the arguments arrive in r1..r3 whatever the caller meant
#define LINK_SLOT(n) virtual TInt S##n(TInt a1, TInt a2, TInt a3)

class CLinkSeam : public CBase		// slots 0/1 ~, 2 Extension_ (CBase), 3..20
	{
public:
	LINK_SLOT(3) = 0; LINK_SLOT(4) = 0; LINK_SLOT(5) = 0; LINK_SLOT(6) = 0; LINK_SLOT(7) = 0; LINK_SLOT(8) = 0;
	LINK_SLOT(9) = 0; LINK_SLOT(10) = 0; LINK_SLOT(11) = 0; LINK_SLOT(12) = 0; LINK_SLOT(13) = 0; LINK_SLOT(14) = 0;
	LINK_SLOT(15) = 0; LINK_SLOT(16) = 0; LINK_SLOT(17) = 0; LINK_SLOT(18) = 0; LINK_SLOT(19) = 0; LINK_SLOT(20) = 0;
	};

_LIT8(KService, "audio");
const TInt KMaxWrites = 2;
const TInt KBuffers = 2;
const TInt KRetryUs = 2000000;		// daemon down: OPEN again this often
const TInt KMaxLoggedCalls = 4;		// per unknown slot

class CHostLink;

class CLinkReq : public CActive
	{
public:
	enum TKind { EWrite, ERead, EDrain, EControl };
	CLinkReq(CHostLink& aOwner) : CActive(EPriorityStandard), iOwner(aOwner), iOutPtr(NULL, 0) { CActiveScheduler::Add(this); }
	~CLinkReq() { Cancel(); delete iOut; }
	TInt Send(RHostBridgeChannel& aBridge, TKind aKind, TUint32 aOp, const TDesC8& aIn, TInt aOutMax, CMMFDataBuffer* aBuf);
	TKind Kind() const { return iKind; }
	CMMFDataBuffer* Buffer() const { return iBuf; }
	const TDesC8& Out() const { return iOutPtr; }
private:
	void RunL();
	void DoCancel();
	CHostLink& iOwner;
	RHostBridgeChannel* iBridge;
	TKind iKind;
	TInt iId;
	CMMFDataBuffer* iBuf;
	HBufC8* iOut;
	TPtr8 iOutPtr;
	};

// the link the EAP (and mono codec devices) get: PCM to / from the host bridge
class CHostLink : public CLinkSeam
	{
public:
	static CHostLink* New(const TLinkConfig& aConfig);
	~CHostLink();
	// slots
	TInt S3(TInt a1, TInt, TInt);						// SetParamsL(const TAudioLinkParams&)
	TInt S4(TInt, TInt, TInt) { return (TInt)iParams; }			// Params()
	TInt S5(TInt a1, TInt a2, TInt a3) { return Unknown(5, a1, a2, a3); }
	TInt S6(TInt a1, TInt, TInt)
		{
		iObserver = (MLinkObserver*)a1;
		const TUint32* vt = a1 ? *(const TUint32**)a1 : NULL;
		RDebug::Printf("AUDIOBRIDGE: link type %d observer %08x vtable %08x [%08x %08x %08x %08x]", iType, a1, (TUint32)vt,
					   vt ? vt[0] : 0, vt ? vt[1] : 0, vt ? vt[2] : 0, vt ? vt[3] : 0);
		return KErrNone;
		}
	TInt S7(TInt, TInt, TInt) { Start(); return KErrNone; }
	TInt S8(TInt, TInt, TInt) { Stop(); return KErrNone; }
	TInt S9(TInt, TInt, TInt) { Pause(); return KErrNone; }
	TInt S10(TInt a1, TInt, TInt) { BufferBack((CMMFBuffer*)a1, ETrue); return KErrNone; }
	TInt S11(TInt a1, TInt, TInt) { BufferBack((CMMFBuffer*)a1, EFalse); return KErrNone; }
	TInt S12(TInt a1, TInt a2, TInt a3) { return Unknown(12, a1, a2, a3); }
	TInt S13(TInt a1, TInt a2, TInt a3) { return Unknown(13, a1, a2, a3); }
	TInt S14(TInt a1, TInt, TInt) { iMode = a1; return KErrNone; }
	TInt S15(TInt a1, TInt a2, TInt a3) { return Unknown(15, a1, a2, a3); }
	TInt S16(TInt, TInt, TInt) { return (iMode == 0 || iMode == 3) ? 0 : 2; }
	TInt S17(TInt a1, TInt a2, TInt a3) { return Unknown(17, a1, a2, a3); }
	TInt S18(TInt a1, TInt a2, TInt a3) { return Unknown(18, a1, a2, a3); }
	TInt S19(TInt a1, TInt a2, TInt a3) { return Unknown(19, a1, a2, a3); }
	TInt S20(TInt a1, TInt a2, TInt a3) { return Unknown(20, a1, a2, a3); }
	// from the active objects
	void RequestDone(CLinkReq* aReq, TInt aStatus);
	static TInt Tick(TAny* aSelf);
private:
	CHostLink(const TLinkConfig& aConfig) : iType(aConfig.iType) {}
	TBool Construct(const TLinkConfig& aConfig);
	TInt Unknown(TInt aSlot, TInt a1, TInt a2, TInt a3);
	void Start();
	void Stop();
	void Pause();
	TInt OpenStream();
	void CloseStream();
	TInt Send(CLinkReq::TKind aKind, TUint32 aOp, const TDesC8& aIn, TInt aOutMax, CMMFDataBuffer* aBuf);
	TInt Outstanding(CLinkReq::TKind aKind) const;
	void Kick();						// lend buffers / ask for data, from the timer (never inside a slot call)
	void Lend();
	void BufferBack(CMMFBuffer* aBuffer, TBool aFilled);
	TBool Record() const;
private:
	TInt iType;
	TAny* iParams;						// TAudioLinkParams, 88 bytes (aacommon)
	MLinkObserver* iObserver;
	TInt iMode;
	TInt iHz, iChannels, iBps, iChunk;	// stream format: bytes per sample, planar frames per channel (0 interleaved)
	TInt iBytes;						// per buffer
	TBool iRunning, iPaused;
	TBool iSink;						// no daemon: buffers are taken and dropped in real time
	TBool iBridgeOpen;
	RHostBridgeChannel iBridge;
	CMMFDataBuffer* iBuf[KBuffers];
	TBool iLent[KBuffers];
	RPointerArray<CLinkReq> iReqs;
	CPeriodic* iTimer;
	TInt iSinkDue;						// sink mode: buffers that may be lent now
	TInt iSinkLent;						// sink mode: buffers lent since iSinkStart
	TTime iSinkStart;
	TTime iNextRetry;
	TInt iUnknownCalls[21];
	TInt iTrace;
	};

// ------------------------------------------------------------------ CLinkReq

TInt CLinkReq::Send(RHostBridgeChannel& aBridge, TKind aKind, TUint32 aOp, const TDesC8& aIn, TInt aOutMax,
					CMMFDataBuffer* aBuf)
	{
	iBridge = &aBridge;
	iKind = aKind;
	iBuf = aBuf;
	TDes8* out = NULL;
	if (aOutMax > 0)
		{
		if (!iOut || iOut->Des().MaxLength() < aOutMax)
			{
			delete iOut;
			iOut = HBufC8::New(aOutMax);
			if (!iOut)
				return KErrNoMemory;
			}
		iOutPtr.Set(iOut->Des());
		iOutPtr.Zero();
		out = &iOutPtr;
		}
	iId = aBridge.Request(aOp, aIn, out, iStatus);
	if (iId < 0)
		{
		User::WaitForRequest(iStatus);
		return iId;
		}
	SetActive();
	return KErrNone;
	}

void CLinkReq::RunL()
	{
	iId = 0;
	iOwner.RequestDone(this, iStatus.Int());
	}

void CLinkReq::DoCancel()
	{
	if (iId > 0)
		iBridge->Cancel(iId);
	iId = 0;
	}

// ------------------------------------------------------------------ CHostLink

CHostLink* CHostLink::New(const TLinkConfig& aConfig)
	{
	CHostLink* self = new CHostLink(aConfig);
	if (self && !self->Construct(aConfig))
		{
		delete self;
		self = NULL;
		}
	return self;
	}

TBool CHostLink::Record() const
	{
	return iType == 8 || iType == 10 || iType == 12 || iType == 0x0f || iType == 0x10 || iType == 0x12;
	}

TBool CHostLink::Construct(const TLinkConfig& aConfig)
	{
	iParams = User::AllocZ(128);
	iTimer = CPeriodic::New(CActive::EPriorityStandard);
	if (!iParams || !iTimer)
		return EFalse;
	AacParamsCtor(iParams);
	AacSetDirection(iParams, Record() ? 2 : 1);
	AacSetMode(iParams, iType == 7 ? 3 : 0);			// as the original's MDAIF links
	AacSetSampleRate(iParams, aConfig.iRate);
	AacSetChannels(iParams, aConfig.iChannels);
	RDebug::Printf("AUDIOBRIDGE: link type %d (%s) rate bit 0x%x stereo mode %d", iType, Record() ? "record" : "play",
				   aConfig.iRate, aConfig.iChannels);
	return ETrue;
	}

CHostLink::~CHostLink()
	{
	if (iTimer)
		iTimer->Cancel();
	delete iTimer;
	CloseStream();
	iReqs.ResetAndDestroy();
	for (TInt i = 0; i < KBuffers; ++i)
		delete iBuf[i];
	User::Free(iParams);
	}

TInt CHostLink::Unknown(TInt aSlot, TInt a1, TInt a2, TInt a3)
	{
	if (iUnknownCalls[aSlot]++ < KMaxLoggedCalls)
		RDebug::Printf("AUDIOBRIDGE: link type %d slot %d (%x %x %x): answered 0", iType, aSlot, a1, a2, a3);
	return 0;
	}

TInt CHostLink::S3(TInt a1, TInt, TInt)
	{
	if (a1)
		Mem::Copy(iParams, (TAny*)a1, 88);
	return KErrNone;
	}

TInt CHostLink::Outstanding(CLinkReq::TKind aKind) const
	{
	TInt n = 0;
	for (TInt i = 0; i < iReqs.Count(); ++i)
		if (iReqs[i]->IsActive() && iReqs[i]->Kind() == aKind)
			++n;
	return n;
	}

TInt CHostLink::Send(CLinkReq::TKind aKind, TUint32 aOp, const TDesC8& aIn, TInt aOutMax, CMMFDataBuffer* aBuf)
	{
	if (!iBridgeOpen)
		return KErrNotReady;
	CLinkReq* r = NULL;
	for (TInt i = 0; i < iReqs.Count() && !r; ++i)
		if (!iReqs[i]->IsActive())
			r = iReqs[i];
	if (!r)
		{
		r = new CLinkReq(*this);
		if (!r)
			return KErrNoMemory;
		TInt e = iReqs.Append(r);
		if (e != KErrNone)
			{
			delete r;
			return e;
			}
		}
	return r->Send(iBridge, aKind, aOp, aIn, aOutMax, aBuf);
	}

TInt CHostLink::OpenStream()
	{
	// the format the client writes: the EAP derives it from our params [V 0x808fba40]
	TInt rateBit = AacSampleRate(iParams);
	iHz = AudioBridgeRateHz(rateBit);
	iChannels = AacChannels(iParams) == 1 ? 1 : 2;
	iBps = AacBytesPerSample(iParams);
	if (iBps != 2 && iBps != 4)
		iBps = 2;
	TInt block = rateBit == 1 ? 160 : rateBit == 4 ? 320 : 480;		// samples per EAP block
	iChunk = iChannels == 2 ? block / 2 : 0;
	TInt blockBytes = block * iBps;
	TInt n = KHostBridgeMaxPayload / blockBytes;
	TInt want = (iHz * iChannels * iBps / 1000) * 20 / blockBytes;		// ~20 ms
	if (want < 1)
		want = 1;
	iBytes = blockBytes * (n < want ? n : want);
	if (!iHz || !iBytes)
		return KErrNotSupported;
	for (TInt i = 0; i < KBuffers; ++i)
		if (!iBuf[i] || iBuf[i]->Data().MaxLength() < iBytes)
			{
			delete iBuf[i];
			iBuf[i] = NULL;
			iBuf[i] = CMMFDataBuffer::NewL(iBytes);		// leaves only when out of memory (no TRAP in a blob)
			}
	TInt r = iBridge.Open(KService);
	if (r != KErrNone)
		return r == KErrNotFound ? KErrNotSupported : KErrNotReady;
	iBridgeOpen = ETrue;
	const TUint32 w[7] = { Record() ? (TUint32)KAudioDirRecord : (TUint32)KAudioDirPlay, (TUint32)iHz,
						   (TUint32)iChannels | ((iBps == 4 ? KAudioFormatS24In32 : KAudioFormatS16LE) << 16),
						   (TUint32)iBytes, 4, KAudioTransportMessage, (TUint32)iChunk };
	TPtrC8 in(reinterpret_cast<const TUint8*>(w), sizeof(w));
	TBuf8<16> out;
	TRequestStatus s;
	TInt id = iBridge.Request(EAudioOpen, in, &out, s);
	User::WaitForRequest(s);		// the daemon answers OPEN at once (no device wait); no daemon: KErrNotReady at once
	r = id < 0 ? id : s.Int();
	RDebug::Printf("AUDIOBRIDGE: link type %d open %d Hz %d ch %d-byte samples chunk %d, %d-byte buffers -> %d", iType,
				   iHz, iChannels, iBps, iChunk, iBytes, r);
	if (r != KErrNone)
		CloseStream();
	return r;
	}

void CHostLink::CloseStream()
	{
	for (TInt i = 0; i < iReqs.Count(); ++i)
		iReqs[i]->Cancel();
	if (iBridgeOpen)
		iBridge.Close();
	iBridgeOpen = EFalse;
	}

void CHostLink::Start()
	{
	if (iRunning && !iPaused)
		return;
	if (iRunning && iPaused)
		{
		iPaused = EFalse;
		if (iBridgeOpen)
			Send(CLinkReq::EControl, EAudioResume, KNullDesC8, 0, NULL);
		Kick();
		return;
		}
	iRunning = ETrue;
	iPaused = EFalse;
	if (!iBridgeOpen)
		{
		TInt r = OpenStream();
		iSink = r != KErrNone;
		iSinkStart.UniversalTime();
		iSinkLent = 0;
		if (iSink)
			{
			RDebug::Printf("AUDIOBRIDGE: link type %d: no host audio (%d): data dropped in real time", iType, r);
			iNextRetry.UniversalTime();
			iNextRetry += TTimeIntervalMicroSeconds32(KRetryUs);
			}
		}
	if (!iTimer->IsActive())
		{
		TInt period = iHz ? (TInt)((TInt64)iBytes * 1000000 / (iHz * iChannels * iBps)) : 20000;
		iTimer->Start(0, period, TCallBack(Tick, this));
		}
	iSinkDue = KBuffers;
	}

void CHostLink::Stop()
	{
	if (!iRunning)
		return;
	iRunning = EFalse;
	iPaused = EFalse;
	iTimer->Cancel();
	if (iBridgeOpen)
		{
		// the client hands its last buffers just before StopL: let them play out, then the stream closes
		if (!Record() && Send(CLinkReq::EDrain, EAudioDrain, KNullDesC8, 0, NULL) == KErrNone)
			return;
		CloseStream();
		}
	}

void CHostLink::Pause()
	{
	if (!iRunning || iPaused)
		return;
	iPaused = ETrue;
	if (iBridgeOpen)
		Send(CLinkReq::EControl, EAudioPause, KNullDesC8, 0, NULL);
	}

TInt CHostLink::Tick(TAny* aSelf)
	{
	CHostLink* self = static_cast<CHostLink*>(aSelf);
	if (self->iSink)
		{
		// real time from the clock, not from the tick count (the timer rounds to the kernel tick: 20 ms became 31 ms)
		TTime now;
		now.UniversalTime();
		TInt64 us = now.MicroSecondsFrom(self->iSinkStart).Int64();
		TInt64 bytesPerS = (TInt64)self->iHz * self->iChannels * self->iBps;
		TInt64 due = self->iBytes ? us * bytesPerS / ((TInt64)self->iBytes * 1000000) + 1 : 1;
		self->iSinkDue = (TInt)(due - self->iSinkLent);
		if (now >= self->iNextRetry && self->OpenStream() == KErrNone)
			self->iSink = EFalse;
		else if (now >= self->iNextRetry)
			{
			self->iNextRetry = now;
			self->iNextRetry += TTimeIntervalMicroSeconds32(KRetryUs);
			}
		}
	self->Kick();
	return 1;
	}

void CHostLink::Kick()
	{
	if (!iRunning || iPaused || !iObserver)
		return;
	if (Record() && !iSink)
		{
		if (Outstanding(CLinkReq::ERead) == 0)
			{
			TInt b = -1;
			for (TInt i = 0; i < KBuffers && b < 0; ++i)
				if (!iLent[i])
					b = i;
			if (b >= 0)
				{
				TPckgBuf<TUint32> max(iBytes);
				if (Send(CLinkReq::ERead, EAudioRead, max, iBytes, iBuf[b]) == KErrNone)
					iLent[b] = ETrue;			// with the host until the READ answers
				}
			}
		return;
		}
	Lend();
	}

void CHostLink::Lend()
	{
	for (TInt i = 0; i < KBuffers; ++i)
		{
		if (iLent[i] || !iRunning || iPaused)
			continue;
		if (!iSink && Outstanding(CLinkReq::EWrite) >= KMaxWrites)
			return;
		if (iSink && iSinkDue <= 0)
			return;
		if (iSink)
			--iSinkDue, ++iSinkLent;
		CMMFDataBuffer* b = iBuf[i];
		b->Data().SetMax();
		if (Record())
			b->Data().FillZ();					// sink mode record: silence
		b->Data().SetLength(iBytes);
		b->SetPosition(0);
		b->SetLastBuffer(EFalse);
		iLent[i] = ETrue;
		TInt r = Record() ? iObserver->ToBeEmptied(b) : iObserver->ToBeFilled(b);
		if (r != KErrNone)
			{
			iLent[i] = EFalse;
			if (iUnknownCalls[0]++ < KMaxLoggedCalls)
				RDebug::Printf("AUDIOBRIDGE: link type %d: the observer refused a buffer (%d)", iType, r);
			return;
			}
		}
	}

void CHostLink::BufferBack(CMMFBuffer* aBuffer, TBool /*aFilled*/)
	{
	TInt i = 0;
	while (i < KBuffers && iBuf[i] != aBuffer)
		++i;
	if (i == KBuffers)
		return;							// not ours
	iLent[i] = EFalse;
	if (Record() || iSink || !iRunning || !iBridgeOpen)
		return;							// the timer lends the next one
	const TDesC8& data = iBuf[i]->Data();
	if (data.Length() > 0)
		{
		TInt r = Send(CLinkReq::EWrite, EAudioWrite, data.Left(KHostBridgeMaxPayload), 0, NULL);
		if (r != KErrNone)
			{
			RDebug::Printf("AUDIOBRIDGE: link type %d write failed %d: dropping data", iType, r);
			CloseStream();
			iSink = ETrue;
			iSinkStart.UniversalTime();
			iSinkLent = 0;
			iNextRetry.UniversalTime();
			iNextRetry += TTimeIntervalMicroSeconds32(KRetryUs);
			}
		}
	}

void CHostLink::RequestDone(CLinkReq* aReq, TInt aStatus)
	{
	if (aStatus == KErrCancel)
		return;
	if (aReq->Kind() == CLinkReq::EDrain)
		{
		if (!iRunning)
			CloseStream();
		return;
		}
	if (aStatus != KErrNone)
		{
		RDebug::Printf("AUDIOBRIDGE: link type %d request %d failed %d: dropping data until the host is back", iType,
					   aReq->Kind(), aStatus);
		for (TInt i = 0; i < KBuffers; ++i)
			if (Record() && iBuf[i] == aReq->Buffer())
				iLent[i] = EFalse;
		CloseStream();
		iSink = iRunning;
		iSinkStart.UniversalTime();
		iSinkLent = 0;
		iNextRetry.UniversalTime();
		iNextRetry += TTimeIntervalMicroSeconds32(KRetryUs);
		return;
		}
	if (aReq->Kind() == CLinkReq::EWrite)
		Lend();
	else if (aReq->Kind() == CLinkReq::ERead)
		{
		CMMFDataBuffer* b = aReq->Buffer();
		TInt i = 0;
		while (i < KBuffers && iBuf[i] != b)
			++i;
		if (i == KBuffers)
			return;
		b->Data().Copy(aReq->Out().Left(b->Data().MaxLength()));
		b->SetPosition(0);
		if (!iRunning || iPaused || !iObserver || iObserver->ToBeEmptied(b) != KErrNone)
			iLent[i] = EFalse;			// nobody took it
		Kick();
		}
	}

// ------------------------------------------------------------------ the factory
// Our factory object, as its users call it: vtable {~ (slot 0), ~ + free (slot 1), Extension_, CreateLinkL (slot 3)},
// +4 the original factory. Slot 3 is HbCreateLink (assembly below): types 1..6 tail-call the original factory's
// CreateLinkL (it may leave: the mixer engine not up, the server's stream not found) with our frame gone; the rest
// go to HbCreateHostLink.

struct THbFactory
	{
	const TAny* const* iVtbl;
	TAny* iOriginal;
	};

void HbFactoryDtor(THbFactory* aSelf)
	{
	if (aSelf->iOriginal)
		{
		typedef void (*TDel)(TAny*);
		TDel del = (TDel)(*(TAny***)aSelf->iOriginal)[1];		// the original's deleting destructor
		del(aSelf->iOriginal);
		aSelf->iOriginal = NULL;
		}
	}

void HbFactoryDelete(THbFactory* aSelf)
	{
	HbFactoryDtor(aSelf);
	User::Free(aSelf);
	}

TInt HbFactoryExtension(THbFactory*, TUint, TAny*&, TAny*)
	{
	return KErrExtensionNotSupported;
	}

}

extern "C" TAny* HbCreateHostLink(THbFactory* /*aSelf*/, const TLinkConfig* aConfig)
	{
	if ((aConfig->iType >= 7 && aConfig->iType <= 0x12) || aConfig->iType == 0x14)
		return static_cast<CBase*>(CHostLink::New(*aConfig));
	RDebug::Printf("AUDIOBRIDGE: link type %d refused", aConfig->iType);
	return NULL;
	}

extern "C" TAny* HbCreateLink(THbFactory* aSelf, const TLinkConfig* aConfig);
asm(
"	.text\n"
"	.arm\n"
"	.align 2\n"
"	.global HbCreateLink\n"
"	.hidden HbCreateLink\n"
"	.type HbCreateLink, %function\n"
"HbCreateLink:\n"
"	ldr r2, [r1, #8]\n"			// aConfig->iType
"	sub r3, r2, #1\n"
"	cmp r3, #5\n"
"	bhi 1f\n"
"	ldr r0, [r0, #4]\n"			// the original factory
"	ldr r2, [r0]\n"
"	ldr r2, [r2, #12]\n"		// its CreateLinkL (slot 3)
"	bx r2\n"					// tail call: r0 = original, r1 = config, lr = our caller
"1:	b HbCreateHostLink\n"
);

namespace {
const TAny* const KHbFactoryVtbl[4] =
	{ (const TAny*)&HbFactoryDtor, (const TAny*)&HbFactoryDelete, (const TAny*)&HbFactoryExtension,
	  (const TAny*)&HbCreateLink };
}

// ------------------------------------------------------------------ exports (the original's ordinals 1..12)

EXPORT_C TAny* AamDaifCreateLinkL(TAny* aFactory, const TAny* aConfig)	// ord1 (the original's CreateLinkL member)
	{
	return HbCreateLink(static_cast<THbFactory*>(aFactory), static_cast<const TLinkConfig*>(aConfig));
	}

EXPORT_C TAny* AamDaifFactory()			// ord2: the factory; the caller deletes it through slot 1
	{
	THbFactory* f = static_cast<THbFactory*>(User::AllocZ(sizeof(THbFactory)));
	if (!f)
		return NULL;
	f->iVtbl = KHbFactoryVtbl;
	f->iOriginal = HbOriginalFactory();		// leaves only when out of memory
	return f;
	}

#define AAMDAIF_UNUSED(n) EXPORT_C TInt AamDaifUnused##n() { return KErrNotSupported; }
AAMDAIF_UNUSED(3) AAMDAIF_UNUSED(4) AAMDAIF_UNUSED(5) AAMDAIF_UNUSED(6) AAMDAIF_UNUSED(7) AAMDAIF_UNUSED(8)
AAMDAIF_UNUSED(9) AAMDAIF_UNUSED(10) AAMDAIF_UNUSED(11) AAMDAIF_UNUSED(12)

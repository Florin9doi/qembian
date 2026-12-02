// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// pcmtest.exe: PCM play and record through the phone's MMF stream API (DevSound -> A3F -> the PCM16 hardware device),
// the guest test of the host bridge's `audio` service (src/adaptation/audiobridge, docs/hostbridge/audio.md).
//   pcmtest play MS [RATE [CH]]   MS ms of a 1 kHz sine at 1/4 full scale (CMdaAudioOutputStream), default 16000 Hz mono
//   pcmtest record MS             MS ms of 8 kHz mono (CMdaAudioInputStream), then Stop
// Output on RDebug:
//   "PCMTEST: play done E bytes N ms T"            E = MaoscPlayComplete's error (KErrUnderflow -10 = played out)
//   "PCMTEST: record done E bytes N peak P zero Z" P = largest |sample|, Z = zero samples
//   "PCMTEST: timeout" when nothing ended within MS + 8 s (a hang); "PCMTEST: exit E"
// The host side checks the fake's WAV (exact frame count, rate) and the record data (its sine). Original work.
#include <e32base.h>
#include <e32debug.h>
#include <mdaaudiooutputstream.h>
#include <mdaaudioinputstream.h>
#include <mda/common/audio.h>

static TTime Started;

static TInt Ms()
	{
	TTime now;
	now.UniversalTime();
	return (TInt)(now.MicroSecondsFrom(Started).Int64() / 1000);
	}

static TInt RateCap(TInt aHz)
	{
	switch (aHz)
		{
		case 8000: return TMdaAudioDataSettings::ESampleRate8000Hz;
		case 11025: return TMdaAudioDataSettings::ESampleRate11025Hz;
		case 16000: return TMdaAudioDataSettings::ESampleRate16000Hz;
		case 22050: return TMdaAudioDataSettings::ESampleRate22050Hz;
		case 32000: return TMdaAudioDataSettings::ESampleRate32000Hz;
		case 44100: return TMdaAudioDataSettings::ESampleRate44100Hz;
		case 48000: return TMdaAudioDataSettings::ESampleRate48000Hz;
		default: return 0;
		}
	}

// sin(2 pi k / 16) * 8192 for k = 0..15: a 1 kHz sine at 16 kHz (resampled index at other rates)
static const TInt16 KSine16[16] = { 0, 3135, 5793, 7568, 8192, 7568, 5793, 3135, 0, -3135, -5793, -7568, -8192, -7568,
									-5793, -3135 };

class CTest : public CBase, public MMdaAudioOutputStreamCallback, public MMdaAudioInputStreamCallback
	{
public:
	TInt iErr;
	TBool iRecord;
	TInt iMs, iHz, iCh;
	TInt iBytes;				// played: written; record: received
	TInt iWant;
	TInt iPeak, iZero;
	TInt iQueued;				// play buffers with the stream
	TInt iSample;				// next sample index (play)
	TInt iCalls;				// record callbacks (the first ones are logged)
	TBool iStopping;
	CMdaAudioOutputStream* iOut;
	CMdaAudioInputStream* iIn;
	HBufC8* iBuf[4];
	TPtr8* iPtr[4];
	TMdaAudioDataSettings iSettings;
	CPeriodic* iWatchdog;
	~CTest()
		{
		delete iOut;
		delete iIn;
		delete iWatchdog;
		for (TInt i = 0; i < 4; ++i)
			{
			delete iPtr[i];
			delete iBuf[i];
			}
		}
	void ConstructL()
		{
		for (TInt i = 0; i < 4; ++i)
			{
			iBuf[i] = HBufC8::NewL(4096);
			iPtr[i] = new (ELeave) TPtr8(iBuf[i]->Des());
			}
		iWatchdog = CPeriodic::NewL(CActive::EPriorityStandard);
		iWatchdog->Start((iMs + 8000) * 1000, (iMs + 8000) * 1000, TCallBack(Timeout, this));
		}
	static TInt Timeout(TAny* aSelf)
		{
		RDebug::Printf("PCMTEST: timeout");
		CTest* t = static_cast<CTest*>(aSelf);
		t->iErr = KErrTimedOut;
		t->iWatchdog->Cancel();
		CActiveScheduler::Stop();
		return 0;
		}
	void Done(TInt aErr)
		{
		iErr = aErr;
		iWatchdog->Cancel();
		CActiveScheduler::Stop();
		}
	// ---- play
	void FillNext()
		{
		while (iBytes < iWant && iQueued < 3)
			{
			TPtr8& p = *iPtr[(iBytes / 4096) % 4];
			p.Zero();
			const TInt step = 16000;			// table index advances 16000/iHz per sample
			while (p.Length() + 2 * iCh <= p.MaxLength() && iBytes + p.Length() < iWant)
				{
				TInt16 s = KSine16[(TInt)(((TInt64)iSample * step / iHz) % 16)];
				for (TInt c = 0; c < iCh; ++c)
					p.Append(reinterpret_cast<const TUint8*>(&s), 2);
				++iSample;
				}
			iBytes += p.Length();
			++iQueued;
			TRAPD(e, iOut->WriteL(p));
			if (e)
				{
				RDebug::Printf("PCMTEST: WriteL left %d", e);
				Done(e);
				return;
				}
			}
		}
	void MaoscOpenComplete(TInt aError)
		{
		RDebug::Printf("PCMTEST: open %d", aError);
		if (aError) { Done(aError); return; }
		TRAPD(e, iOut->SetAudioPropertiesL(RateCap(iHz), iCh == 2 ? TMdaAudioDataSettings::EChannelsStereo :
										   TMdaAudioDataSettings::EChannelsMono));
		if (e) { RDebug::Printf("PCMTEST: SetAudioPropertiesL left %d", e); Done(e); return; }
		iOut->SetVolume(iOut->MaxVolume() / 2);
		Started.UniversalTime();
		FillNext();
		}
	void MaoscBufferCopied(TInt aError, const TDesC8& /*aBuffer*/)
		{
		--iQueued;
		if (aError && aError != KErrAbort)
			RDebug::Printf("PCMTEST: buffer copied %d", aError);
		if (!aError)
			FillNext();
		}
	void MaoscPlayComplete(TInt aError)
		{
		RDebug::Printf("PCMTEST: play done %d bytes %d ms %d", aError, iBytes, Ms());
		Done(aError == KErrUnderflow ? KErrNone : aError);
		}
	// ---- record
	void ReadNext()
		{
		TPtr8& p = *iPtr[0];
		p.Zero();
		p.Set(const_cast<TUint8*>(iBuf[0]->Ptr()), 0, 640);		// 40 ms per read: the callbacks show progress
		TRAPD(e, iIn->ReadL(p));
		if (e) { RDebug::Printf("PCMTEST: ReadL left %d", e); Done(e); }
		}
	void MaiscOpenComplete(TInt aError)
		{
		RDebug::Printf("PCMTEST: record open %d", aError);
		if (aError) { Done(aError); return; }
		Started.UniversalTime();
		ReadNext();
		}
	void MaiscBufferCopied(TInt aError, const TDesC8& aBuffer)
		{
		if (aError)
			{
			if (iStopping && aError == KErrAbort)
				return;				// our own Stop
			RDebug::Printf("PCMTEST: record buffer %d", aError);
			return;					// MaiscRecordComplete follows
			}
		if (iCalls++ < 2)
			RDebug::Printf("PCMTEST: record buffer %d bytes", aBuffer.Length());
		for (TInt i = 0; i + 1 < aBuffer.Length(); i += 2)
			{
			TInt s = (TInt16)(aBuffer[i] | (aBuffer[i + 1] << 8));
			if (s < 0) s = -s;
			if (s > iPeak) iPeak = s;
			if (!s) ++iZero;
			}
		iBytes += aBuffer.Length();
		if (iBytes >= iWant)
			{
			// Stop() completes the pending read with KErrAbort and calls no MaiscRecordComplete [V QEMU 2026-12-01]:
			// report here (the old code waited for that callback and timed out: a test bug, not a record failure)
			iStopping = ETrue;
			iIn->Stop();
			RDebug::Printf("PCMTEST: record done 0 bytes %d peak %d zero %d ms %d", iBytes, iPeak, iZero, Ms());
			Done(KErrNone);
			}
		else
			ReadNext();
		}
	void MaiscRecordComplete(TInt aError)
		{
		RDebug::Printf("PCMTEST: record done %d bytes %d peak %d zero %d ms %d", aError, iBytes, iPeak, iZero, Ms());
		Done(iBytes >= iWant ? KErrNone : (aError ? aError : KErrGeneral));
		}
	};

static TInt Arg(TLex& aLex, TInt aDefault)
	{
	TInt v;
	aLex.SkipSpace();
	return aLex.Val(v) == KErrNone ? v : aDefault;
	}

static TInt RunL()
	{
	TBuf<128> cmd;
	User::CommandLine(cmd);
	TLex lex(cmd);
	TPtrC mode = lex.NextToken();
	CTest* t = new (ELeave) CTest;
	CleanupStack::PushL(t);
	t->iRecord = mode.CompareF(_L("record")) == 0;
	if (!t->iRecord && mode.CompareF(_L("play")) != 0)
		{
		RDebug::Printf("PCMTEST: usage: pcmtest play MS [RATE [CH]] | record MS");
		User::Leave(KErrArgument);
		}
	t->iMs = Arg(lex, 1000);
	t->iHz = t->iRecord ? 8000 : Arg(lex, 16000);
	t->iCh = t->iRecord ? 1 : Arg(lex, 1);
	if (!RateCap(t->iHz) || t->iCh < 1 || t->iCh > 2)
		User::Leave(KErrArgument);
	t->iWant = (TInt)((TInt64)t->iMs * t->iHz / 1000) * 2 * t->iCh;
	t->ConstructL();
	RDebug::Printf("PCMTEST: %s %d ms %d Hz %d ch (%d bytes)", t->iRecord ? "record" : "play", t->iMs, t->iHz, t->iCh,
				   t->iWant);
	if (t->iRecord)
		{
		t->iIn = CMdaAudioInputStream::NewL(*t);
		t->iSettings.iSampleRate = TMdaAudioDataSettings::ESampleRate8000Hz;
		t->iSettings.iChannels = TMdaAudioDataSettings::EChannelsMono;
		t->iIn->Open(&t->iSettings);
		}
	else
		{
		t->iOut = CMdaAudioOutputStream::NewL(*t);
		t->iOut->Open(&t->iSettings);
		}
	CActiveScheduler::Start();
	TInt err = t->iErr;
	CleanupStack::PopAndDestroy(t);
	return err;
	}

GLDEF_C TInt E32Main()
	{
	CTrapCleanup* tc = CTrapCleanup::New();
	CActiveScheduler* as = new CActiveScheduler;
	CActiveScheduler::Install(as);
	TInt err = KErrNone;
	TRAPD(leave, err = RunL());
	if (leave)
		err = leave;
	RDebug::Printf("PCMTEST: exit %d", err);
	delete as;
	delete tc;
	return err;
	}

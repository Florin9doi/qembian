// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// audiobridge: our PCM16 hardware device (rawhwdevice.dll's place: ECom interface 0x101F4AA8, implementation
// 0x1020659D "PCM16 -> PCM16 Codec") over the host bridge's `audio` service (tools/hostbridge/services/audio.py,
// docs/hostbridge/audio.md). Original work, written against the recovered contract
// (src/recovered/rawhwdevice/README.md "Interface our replacement must implement"); no EPL code.
//
// The seam's classes are declared here as the 808's audiocodec.dll calls them (our declarations, laid out as read in
// the binary): the device's vtable {~D1, ~D0, Extension_ (CBase), Start, Stop, Pause, Init, CustomInterface,
// ThisHwBufferFilled, ThisHwBufferEmptied, SetConfig, StopAndDeleteCodec, DeleteCodec} [V rawhwdevice 0x81150978],
// +4 an observer word the original leaves unused, +8 the ECom destructor key; the observer's vtable {FillThisHwBuffer,
// EmptyThisHwBuffer, MsgFromHwDevice, Stopped, Error}; Init's argument starts with the observer; SetConfig's
// argument is {rate bit, stereo mode, uid}. Buffers are the platform's CMMFDataBuffer (mmfserverbaseclasses.dll).
#ifndef AUDIOBRIDGE_H
#define AUDIOBRIDGE_H

#include <e32base.h>
#include <ecom/ecom.h>
#include <mmf/server/mmfdatabuffer.h>

// ------------------------------------------------------------------ the seam (audiocodec's side)

enum { KDevEncode = 1, KDevDecode = 2 };			// Start's first argument: record / play [V audiocodec 0x80da0622]

class MHwDeviceObserver
	{
public:
	virtual TInt FillThisHwBuffer(CMMFBuffer& aBuffer) = 0;		// lend a buffer to be filled (play): asynchronous
	virtual TInt EmptyThisHwBuffer(CMMFBuffer& aBuffer) = 0;	// captured data (record): synchronous
	virtual TInt MsgFromHwDevice(TUid aType, const TDesC8& aMsg) = 0;	// never used
	virtual void Stopped() = 0;									// once per stop, asynchronous
	virtual void Error(TInt aError) = 0;
	};

struct THwInitParams			// THwDeviceInitParams: the observer first; the rest (connections, init args) unused
	{
	MHwDeviceObserver* iObserver;
	};

struct THwTaskConfig			// TTaskConfig
	{
	TInt iRate;					// TTaskSampleRate bit
	TInt iStereoMode;			// 1 = mono, else interleaved stereo
	TInt iUid;
	};

class CHwDeviceSeam : public CBase
	{
public:
	virtual TInt Start(TInt aFunc, TInt aFlow) = 0;				// slot 3
	virtual TInt Stop() = 0;
	virtual TInt Pause() = 0;
	virtual TInt Init(THwInitParams& aParams) = 0;
	virtual TAny* CustomInterface(TUid aInterface) = 0;
	virtual TInt ThisHwBufferFilled(CMMFBuffer& aBuffer) = 0;
	virtual TInt ThisHwBufferEmptied(CMMFBuffer& aBuffer) = 0;
	virtual TInt SetConfig(THwTaskConfig& aConfig) = 0;
	virtual TInt StopAndDeleteCodec() = 0;
	virtual TInt DeleteCodec() = 0;								// slot 12
	~CHwDeviceSeam() { REComSession::DestroyedImplementation(iDtorIdKey); }
public:
	TAny* iUnusedObserver;		// +4
	TUid iDtorIdKey;			// +8: ECom's key (CreateImplementationL's offset)
	};

// ------------------------------------------------------------------ the host-bridge `audio` service (audio.md)

enum TAudioOp
	{
	EAudioOpen = 1,			// {u32 dir, u32 rate Hz, u16 channels, u16 format, u32 period bytes, u32 periods,
							//  u32 transport} -> {u32 stream, u32 host buffer bytes, u32 ring}
	EAudioWrite = 2,		// PCM -> reply when the host queued it: {u32 frames queued (low word), u32 xruns}
	EAudioRead = 3,			// {u32 max bytes} -> captured PCM, a whole number of frames
	EAudioPause = 4,
	EAudioResume = 5,
	EAudioDrain = 6,		// reply when everything written has been played
	EAudioStop = 7,			// drop queued data, the stream stays open
	EAudioClose = 8,
	EAudioPosition = 9,		// -> {u64 frames, u32 xruns, u32 delay frames}
	EAudioSetVolume = 10,	// {u32 0..0x10000}
	EAudioSetRoute = 11		// {u32 device id, u8 on, u8 output, name[30]} (audiodevicecontrolplugin's record)
	};
// OPEN's u16 format: 1 S16_LE, 2 S24 in 32-bit LE words (right-justified); optional 7th word = planar chunk (frames
// per channel, left chunk then right chunk; 0 interleaved)
enum { KAudioDirPlay = 0, KAudioDirRecord = 1, KAudioFormatS16LE = 1, KAudioFormatS24In32 = 2, KAudioTransportMessage = 0 };

// ------------------------------------------------------------------ helpers shared with the host-side tests

// TTaskSampleRate bit -> Hz; 0 for a bit we do not take (the previous rate is kept)
inline TInt AudioBridgeRateHz(TInt aBit)
	{
	switch (aBit)
		{
		case 0x1: return 8000;
		case 0x2: return 11025;
		case 0x4: return 16000;
		case 0x8: return 22050;
		case 0x10: return 32000;
		case 0x20: return 44100;
		case 0x40: return 48000;
		case 0x200: return 12000;
		case 0x400: return 24000;
		default: return 0;
		}
	}

// bytes per buffer: ~40 ms, a multiple of 4, 512..8192 (one REQUEST each)
inline TInt AudioBridgeBufferBytes(TInt aHz, TInt aChannels)
	{
	TInt b = (aHz * aChannels * 2 / 1000) * 40;
	b &= ~3;
	if (b < 512)
		b = 512;
	if (b > 8192)
		b = 8192;
	return b;
	}

#endif

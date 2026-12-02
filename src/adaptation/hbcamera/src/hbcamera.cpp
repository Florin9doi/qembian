// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// Our cameraplugin.dll: the 808's ECam plug-in (ECom interface 0x1020707F, implementation 0x101F87DC "ECam Nokia
// Plugin"; info plug-in 0x10207080 / 0x101F87DD) over the host bridge's `camera` service (docs/hostbridge/camera.md,
// tools/hostbridge/services/camera.py: libcamera on the Pixel, a test pattern in QEMU sessions), instead of the
// firmware's client of camservercore.exe (VideoCore ISP; src/recovered/cameraplugin). Hack H-camera-hostbridge.
// Original work: the contract it keeps (events, callbacks, viewfinder on a window background surface, buffers) is the
// one recovered in src/recovered/cameraplugin/README-chunk*.md.
//
//   Reserve      -> RESERVE (async) -> HandleEvent(KUidECamEventReserveComplete, err) / ReserveComplete(err)
//   PowerOn      -> (no host call) async -> HandleEvent(KUidECamEventPowerOnComplete, 0) / PowerOnComplete(0)
//   StartViewFinderDirectL -> our own GCE surface (RGB565) as the window's background surface, VF_START, frames by
//                   VF_FRAME chunks copied into the surface, SubmitUpdate per frame (the original registers the camera
//                   server's surface the same way: README-chunk0.md CNGAViewFinder)
//   StartViewFinderBitmapsL -> a CFbsBitmap (EColor64K) per frame: ViewFinderReady(buffer) / ViewFinderFrameReady(bmp)
//   CaptureImage -> CAPTURE + CAPTURE_READ chunks -> ImageBufferReady(buffer: DataL = JPEG) / ImageReady(NULL, data)
//   CustomInterface -> our advanced settings (inc/hbadvsettings.h) for 0x1020E76D and its 2/3/5 siblings, NULL
//                   otherwise (logged: the uids the camera app asks for, docs/hostbridge/camera.md)
// Daemon down: every request completes KErrNotReady at once (hostbridge.ldd), so nothing hangs: Reserve completes
// with it, the viewfinder start leaves with it.
#include <e32base.h>
#include <e32debug.h>
#include <ecom/implementationproxy.h>
#include <w32std.h>
#include <fbs.h>
#include <graphics/surface.h>
#include <graphics/surfacemanager.h>
#include <pixelformats.h>
#include "ecam/ecamplugin.h"
#include "hostbridge_inline.h"
#include "hbsurfaceupdate.h"
#include "hbcameramap.h"
#include "hbadvsettings.h"

using namespace HbCamera;

_LIT8(KService, "camera");
const TInt KFrameRetryUs = 500000;              // viewfinder frame request failed (daemon gone): try again
const TInt KVfFps = 15;
const TInt KSurfaceUpdateSlots = 4;

#define LOG(...) RDebug::Printf("HBCAM: " __VA_ARGS__)

class CHbCamera;

// one asynchronous host request (or a self-completion); RunL hands the result to the camera
class CHbAo : public CActive
	{
public:
	enum TKind { EReserve, EPowerOn, EFrame, ECapture, ECaptureRead, ERetry };
	CHbAo(CHbCamera& aCam, TKind aKind) : CActive(EPriorityStandard), iCam(aCam), iKind(aKind), iId(0)
		{ CActiveScheduler::Add(this); }
	~CHbAo() { Cancel(); }
	TRequestStatus& Status() { return iStatus; }
	void Go() { SetActive(); }
	void SelfComplete(TInt aErr) { iStatus = KRequestPending; SetActive(); TRequestStatus* s = &iStatus; User::RequestComplete(s, aErr); }
	TInt iIdValue() const { return iId; }
protected:
	void RunL();
	void DoCancel();
public:
	CHbCamera& iCam;
	TKind iKind;
	TInt iId;                                   // host request id (> 0) while outstanding
	RTimer iTimer;                              // ERetry only
	};

// MCameraBuffer for ImageBufferReady / ViewFinderReady: owns the JPEG data or points at the viewfinder bitmap
class CHbBuffer : public CBase, public MCameraBuffer
	{
public:
	static CHbBuffer* NewData(HBufC8* aData) { CHbBuffer* b = new CHbBuffer; if (b) b->iData = aData; return b; }
	static CHbBuffer* NewBitmap(CFbsBitmap* aBitmap, TBool aOwned)
		{ CHbBuffer* b = new CHbBuffer; if (b) { b->iBitmap = aBitmap; b->iOwned = aOwned; } return b; }
	~CHbBuffer() { delete iData; if (iOwned) delete iBitmap; }
	TInt NumFrames() { return 1; }
	TDesC8* DataL(TInt aIndex) { if (aIndex != 0 || !iData) User::Leave(KErrNotSupported); return iData; }
	CFbsBitmap& BitmapL(TInt aIndex) { if (aIndex != 0 || !iBitmap) User::Leave(KErrNotSupported); return *iBitmap; }
	RChunk& ChunkL() { User::Leave(KErrNotSupported); return *(RChunk*)NULL; }
	TInt ChunkOffsetL(TInt) { User::Leave(KErrNotSupported); return 0; }
	TInt FrameSize(TInt aIndex) { return aIndex == 0 && iData ? iData->Length() : KErrArgument; }
	void Release() { delete this; }
private:
	CHbBuffer() { iIndexOfFirstFrameInBuffer = 0; iElapsedTime = 0; }
	HBufC8* iData;
	CFbsBitmap* iBitmap;
	TBool iOwned;
	};

class CHbCamera : public CCameraPlugin, public MHbAdvOwner
	{
public:
	static CHbCamera* NewL() { return new (ELeave) CHbCamera; }
	~CHbCamera();
	void Done(CHbAo& aAo, TInt aErr);

	// CCameraPlugin construction (+0xD0..+0xDC)
	void Construct2L(MCameraObserver& aObserver, TInt aCameraIndex) { iObs1 = &aObserver; ConstructL(aCameraIndex); }
	void Construct2DupL(MCameraObserver&, TInt) { LOG("duplicate (v1) not supported"); User::Leave(KErrNotSupported); }
	void Construct2L(MCameraObserver2& aObserver, TInt aCameraIndex, TInt aPriority)
		{ iObs2 = &aObserver; iPriority = aPriority; ConstructL(aCameraIndex); }
	void Construct2DupL(MCameraObserver2&, TInt) { LOG("duplicate not supported"); User::Leave(KErrNotSupported); }

	// CCamera
	void CameraInfo(TCameraInfo& aInfo) const { aInfo = iInfo; }
	void Reserve();
	void Release();
	void PowerOn();
	void PowerOff();
	TInt Handle() { return 0x48424300 | iIndex; }
	void SetZoomFactorL(TInt aZoom) { iZoom = aZoom; Set(KSetZoom, aZoom); }
	TInt ZoomFactor() const { return iZoom; }
	void SetDigitalZoomFactorL(TInt aZoom) { iDigitalZoom = aZoom; Set(KSetDigitalZoom, aZoom); }
	TInt DigitalZoomFactor() const { return iDigitalZoom; }
	void SetContrastL(TInt aV) { iContrast = aV; Set(KSetContrast, aV); }
	TInt Contrast() const { return iContrast; }
	void SetBrightnessL(TInt aV) { iBrightness = aV; Set(KSetBrightness, aV); }
	TInt Brightness() const { return iBrightness; }
	void SetFlashL(TFlash aFlash) { iFlash = aFlash; Set(KSetFlash, aFlash); }
	TFlash Flash() const { return iFlash; }
	void SetExposureL(TExposure aExposure) { iExposure = aExposure; Set(KSetExposure, aExposure); }
	TExposure Exposure() const { return iExposure; }
	void SetWhiteBalanceL(TWhiteBalance aWb) { iWb = aWb; Set(KSetWhiteBalance, aWb); }
	TWhiteBalance WhiteBalance() const { return iWb; }
	void StartViewFinderDirectL(RWsSession& aWs, CWsScreenDevice& aDevice, RWindowBase& aWindow, TRect& aScreenRect);
	void StartViewFinderDirectL(RWsSession& aWs, CWsScreenDevice& aDevice, RWindowBase& aWindow, TRect& aScreenRect,
								TRect&)
		{ StartViewFinderDirectL(aWs, aDevice, aWindow, aScreenRect); }
	void StartViewFinderBitmapsL(TSize& aSize);
	void StartViewFinderBitmapsL(TSize& aSize, TRect&) { StartViewFinderBitmapsL(aSize); }
	void StartViewFinderL(TFormat aFormat, TSize&) { LOG("StartViewFinderL format %x: not supported", aFormat); User::Leave(KErrNotSupported); }
	void StartViewFinderL(TFormat aFormat, TSize&, TRect&) { LOG("StartViewFinderL format %x: not supported", aFormat); User::Leave(KErrNotSupported); }
	void StopViewFinder();
	TBool ViewFinderActive() const { return iVfMode != EVfNone; }
	void SetViewFinderMirrorL(TBool aMirror) { iMirror = aMirror; }
	TBool ViewFinderMirror() const { return iMirror; }
	void PrepareImageCaptureL(TFormat aFormat, TInt aSizeIndex);
	void PrepareImageCaptureL(TFormat aFormat, TInt aSizeIndex, const TRect&) { PrepareImageCaptureL(aFormat, aSizeIndex); }
	void CaptureImage();
	void CancelCaptureImage();
	void EnumerateCaptureSizes(TSize& aSize, TInt aSizeIndex, TFormat aFormat) const;
	void PrepareVideoCaptureL(TFormat, TInt, TInt, TInt, TInt) { LOG("video capture: not supported"); User::Leave(KErrNotSupported); }
	void PrepareVideoCaptureL(TFormat, TInt, TInt, TInt, TInt, const TRect&) { LOG("video capture: not supported"); User::Leave(KErrNotSupported); }
	void StartVideoCapture() {}
	void StopVideoCapture() {}
	TBool VideoCaptureActive() const { return EFalse; }
	void EnumerateVideoFrameSizes(TSize& aSize, TInt, TFormat) const { aSize = TSize(0, 0); }
	void EnumerateVideoFrameRates(TReal32& aRate, TInt, TFormat, TInt, TExposure) const { aRate = 0; }
	void GetFrameSize(TSize& aSize) const { aSize = TSize(0, 0); }
	TReal32 FrameRate() const { return 0; }
	TInt BuffersInUse() const { return 0; }
	TInt FramesPerBuffer() const { return 0; }
	void SetJpegQuality(TInt aQuality) { iJpegQuality = aQuality < 1 ? 1 : aQuality > 100 ? 100 : aQuality; }
	TInt JpegQuality() const { return iJpegQuality; }
	TAny* CustomInterface(TUid aInterface);

	// MHbAdvOwner
	void AdvSet(TInt aKey, TInt aValue) { if (aKey) Set(aKey, aValue); }
	void AdvEvent(TUid aUid, TInt aErr);
	TInt AdvCameraIndex() const { return iIndex; }

private:
	enum TVfMode { EVfNone, EVfDirect, EVfBitmaps };
	CHbCamera() : iRxPtr(NULL, 0), iCapRxPtr(NULL, 0), iJpegQuality(90), iFlash(EFlashNone), iExposure(EExposureAuto), iWb(EWBAuto) {}
	void ConstructL(TInt aIndex);
	TInt Sync(TUint32 aOp, const TDesC8& aIn, TDes8* aOut);
	void Set(TInt aKey, TInt aValue);
	TInt QueryInfo();
	void FillInfo();
	void Event(TUid aUid, TInt aErr);
	void StartVfL(TInt aW, TInt aH);
	void RequestFrame(TUint32 aOffset);
	void FrameDone(TInt aErr);
	void FrameComplete();
	void CaptureStep(TInt aErr, TBool aRead);
	void CaptureFinished(TInt aErr);
	void FreeSurface();
	static TInt DrainEvents(TAny* aSelf);
	void ResumeVf();

	RHostBridgeChannel iCh;
	TBool iChOpen;
	MCameraObserver* iObs1;
	MCameraObserver2* iObs2;
	TInt iIndex, iPriority;
	TInfo iHost;                                // the host's INFO for this camera (or FallbackInfo: iNoHost)
	TBool iNoHost;                              // constructed without a host camera: Reserve asks again
	TInt iVfLastErr;                            // the last viewfinder frame error (logged once)
	TCameraInfo iInfo;
	TBool iReserved, iPowered;
	TInt iZoom, iDigitalZoom, iContrast, iBrightness, iJpegQuality;
	TFlash iFlash;
	TExposure iExposure;
	TWhiteBalance iWb;
	TBool iMirror;
	CHbAo* iReserveAo;
	CHbAo* iPowerAo;
	CHbAo* iFrameAo;
	CHbAo* iCaptureAo;
	CHbAo* iRetryAo;
	TBuf8<16> iReqIn;                           // the in-payload of the viewfinder frame requests
	TBuf8<4> iResIn;                            // RESERVE's
	TBuf8<16> iCapIn;
	HBufC8* iRx;                                // 8192: viewfinder frame chunks
	TPtr8 iRxPtr;
	HBufC8* iCapRx;                             // 8192: capture replies (a capture runs beside the viewfinder)
	TPtr8 iCapRxPtr;
	// viewfinder
	TVfMode iVfMode;
	TInt iVfW, iVfH, iVfStride;
	TUint32 iVfAfter;
	TBool iBitmapHeld;                          // the client holds the bitmap (ViewFinderReady not yet released)
	RSurfaceManager iSm;
	TBool iSmOpen;
	TSurfaceId iSurface;
	RChunk iSurfaceChunk;
	TInt iSurfaceOffset;
	RSurfaceUpdateSession iSus;
	TBool iSusOpen;
	RWsSession* iWs;
	RWindowBase* iWindow;
	TInt iScreen;
	CFbsBitmap* iVfBitmap;
	TBool iFbsConnected;
	TInt iFrames;
	TBool iVfLost;                              // the host lost our viewfinder (daemon restarted): reserve + start again
	// still capture
	TFormat iCapFormat;
	TInt iCapSize;
	TBool iCapPrepared;
	HBufC8* iCapData;
	TInt iCapTotal, iCapW, iCapH;
	CHbAdvSettings* iAdv;
	RArray<TECAMEvent> iEvents;                 // AdvEvent queue, drained by iEventCb
	CAsyncCallBack* iEventCb;
	friend class CHbAo;
	};

// ---------------------------------------------------------------- CHbAo

void CHbAo::RunL()
	{
	iId = 0;
	iCam.Done(*this, iStatus.Int());
	}

void CHbAo::DoCancel()
	{
	if (iKind == ERetry)
		iTimer.Cancel();
	else if (iId > 0)
		iCam.iCh.Cancel(iId);                   // the LDD completes it KErrCancel at once
	else
		{
		// a self-completion in flight completes on its own; a request that never got an id has been completed already
		}
	iId = 0;
	}

// ---------------------------------------------------------------- construction

void CHbCamera::ConstructL(TInt aIndex)
	{
	iIndex = aIndex;
	TInt r = iCh.Open(KService);
	iChOpen = (r == KErrNone);
	LOG("construct index %d priority %d version %d: channel %d (state %d)", aIndex, iPriority, CameraVersion(), r,
		iChOpen ? iCh.State() : 0);
	User::LeaveIfError(r);
	iRx = HBufC8::NewL(KMaxPayload);
	iRxPtr.Set(iRx->Des());
	iCapRx = HBufC8::NewL(KMaxPayload);
	iCapRxPtr.Set(iCapRx->Des());
	// the camera must exist (the original leaves KErrNotSupported on a bad index: README-chunk0.md), except camera 0:
	// with no camera on the host or no daemon yet it constructs with the fallback sizes (hbcameramap.h FallbackInfo:
	// the camera app dies on an empty size list) and Reserve asks the host again
	r = QueryInfo();
	TInt choice = ConstructChoice(aIndex, r, r == KErrNone ? iHost.iStill : 0);
	if (choice < 0)
		{
		LOG("no camera %d on the host (%d)", aIndex, r);
		User::Leave(KErrNotSupported);
		}
	if (choice > 0)
		{
		LOG("INFO %d: no camera on the host yet, camera %d with the fallback sizes (Reserve asks again)", r, aIndex);
		FallbackInfo(iHost);
		iNoHost = ETrue;
		}
	FillInfo();
	iReserveAo = new (ELeave) CHbAo(*this, CHbAo::EReserve);
	iPowerAo = new (ELeave) CHbAo(*this, CHbAo::EPowerOn);
	iFrameAo = new (ELeave) CHbAo(*this, CHbAo::EFrame);
	iCaptureAo = new (ELeave) CHbAo(*this, CHbAo::ECapture);
	iRetryAo = new (ELeave) CHbAo(*this, CHbAo::ERetry);
	User::LeaveIfError(iRetryAo->iTimer.CreateLocal());
	iAdv = new (ELeave) CHbAdvSettings(*this);
	iEventCb = new (ELeave) CAsyncCallBack(TCallBack(DrainEvents, this), CActive::EPriorityStandard);
	LOG("camera %d: facing %d, %d still sizes (first %dx%d), %d viewfinder sizes", aIndex, iHost.iFacing, iHost.iStill,
		iHost.iStill ? iHost.iStillSize[0].iW : 0, iHost.iStill ? iHost.iStillSize[0].iH : 0, iHost.iVf);
	}

// INFO for this camera into iHost; KErrNone, KErrNotFound (no such camera on the host), another error (no daemon)
TInt CHbCamera::QueryInfo()
	{
	TBuf8<4> in;
	in.SetLength(4);
	Put32((TU8*)in.Ptr(), (TU32)iIndex);
	TBuf8<16 + 64 * 8 * 2 + 4> out;             // own buffer (a viewfinder chunk may be landing in iRx); ParseInfo takes <= 64 sizes
	TInt r = Sync(KOpInfo, in, &out);
	TInfo info;
	if (r == KErrNone)
		r = ParseInfo(out.Ptr(), out.Length(), info);
	if (r == KErrNone)
		iHost = info;
	return r;
	}

void CHbCamera::FillInfo()
	{
	Mem::FillZ(&iInfo, sizeof(iInfo));
	iInfo.iHardwareVersion = TVersion(1, 0, 0);
	iInfo.iSoftwareVersion = TVersion(1, 0, 0);
	iInfo.iOrientation = iHost.iFacing ? TCameraInfo::EOrientationInwards : TCameraInfo::EOrientationOutwards;
	iInfo.iOptionsSupported = TCameraInfo::EViewFinderDirectSupported | TCameraInfo::EViewFinderBitmapsSupported |
		TCameraInfo::EImageCaptureSupported | TCameraInfo::EContrastSupported | TCameraInfo::EBrightnessSupported;
	iInfo.iFlashModesSupported = EFlashNone;
	iInfo.iExposureModesSupported = EExposureAuto;
	iInfo.iWhiteBalanceModesSupported = EWBAuto;
	iInfo.iMinZoom = 0;
	iInfo.iMaxZoom = 0;
	iInfo.iMaxDigitalZoom = 0;
	iInfo.iMinZoomFactor = 0;
	iInfo.iMaxZoomFactor = 0;
	iInfo.iMaxDigitalZoomFactor = 1;
	iInfo.iNumImageSizesSupported = iHost.iStill;
	iInfo.iImageFormatsSupported = EFormatExif | EFormatJpeg | EFormatFbsBitmapColor16M | EFormatFbsBitmapColor16MU;
	iInfo.iNumVideoFrameSizesSupported = 0;
	iInfo.iNumVideoFrameRatesSupported = 0;
	iInfo.iVideoFrameFormatsSupported = 0;
	iInfo.iMaxFramesPerBufferSupported = 0;
	iInfo.iMaxBuffersSupported = 0;
	}

CHbCamera::~CHbCamera()
	{
	LOG("destroy camera %d", iIndex);
	StopViewFinder();
	CancelCaptureImage();
	delete iReserveAo; delete iPowerAo; delete iFrameAo; delete iCaptureAo;
	if (iRetryAo)
		{
		iRetryAo->Cancel();
		iRetryAo->iTimer.Close();
		delete iRetryAo;
		}
	delete iRx;
	delete iCapRx;
	delete iCapData;
	delete iEventCb;
	iEvents.Close();
	delete iAdv;
	if (iChOpen)
		{
		if (iReserved)
			Sync(KOpRelease, KNullDesC8, NULL);
		iCh.Close();
		}
	if (iFbsConnected)
		RFbsSession::Disconnect();
	}

// a host request answered before returning (the daemon gone: KErrNotReady at once, no hang)
TInt CHbCamera::Sync(TUint32 aOp, const TDesC8& aIn, TDes8* aOut)
	{
	TRequestStatus s;
	TInt id = iCh.Request(aOp, aIn, aOut, s);
	User::WaitForRequest(s);
	return id < 0 ? id : s.Int();
	}

void CHbCamera::Set(TInt aKey, TInt aValue)
	{
	TBuf8<8> in;
	in.SetLength(8);
	Put32((TU8*)in.Ptr(), (TU32)aKey);
	Put32((TU8*)in.Ptr() + 4, (TU32)aValue);
	TInt r = Sync(KOpSet, in, NULL);
	if (r != KErrNone)
		LOG("set %d = %d: %d", aKey, aValue, r);
	}

void CHbCamera::Event(TUid aUid, TInt aErr)
	{
	if (iObs2)
		{
		TECAMEvent e(aUid, aErr);
		iObs2->HandleEvent(e);
		}
	else if (iObs1)
		{
		if (aUid == KUidECamEventReserveComplete)
			iObs1->ReserveComplete(aErr);
		else if (aUid == KUidECamEventPowerOnComplete)
			iObs1->PowerOnComplete(aErr);
		}
	}

// ---------------------------------------------------------------- extension interfaces

// the uids the camera app's engine asks (in this order at start-up [V QEMU log]): 0x20031E14 usage orientation,
// 0x20031E09 tracking, 0x2002EA1A use-case hint, 0x1020E76D advanced settings (+ 0x102737D6, 0x102825FA, 0x10283221,
// 0x2003E147 asked by its wrapper), 0x2003A663 ROI, 0x102737A9 histogram, 0x1020E76E image processing, 0x102737AB
// snapshot, 0x2001E2AE UI orientation override. Only advanced settings is required (cxengine uses it without a NULL
// check: src/recovered/camext/README.md); the others are NULL-checked and only lose their feature.
TAny* CHbCamera::CustomInterface(TUid aInterface)
	{
	TAny* r = NULL;
	switch (aInterface.iUid)
		{
	case KRecECamAdvancedSettingsUid: r = static_cast<MCameraAdvancedSettings*>(iAdv); break;
	case KRecECamAdvancedSettings2Uid: r = static_cast<MCameraAdvancedSettings2*>(iAdv); break;
	case KRecECamAdvancedSettings3Uid: r = static_cast<MCameraAdvancedSettings3*>(iAdv); break;
	case KRecECamAdvancedSettings5Uid: r = static_cast<MCameraAdvancedSettings5*>(iAdv); break;
	default: break;
		}
	LOG("CustomInterface 0x%08x: %s", aInterface.iUid, r ? "ours" : "none");
	return r;
	}

void CHbCamera::AdvEvent(TUid aUid, TInt aErr)
	{
	if (iEvents.Append(TECAMEvent(aUid, aErr)) == KErrNone)
		iEventCb->CallBack();
	}

TInt CHbCamera::DrainEvents(TAny* aSelf)
	{
	CHbCamera* self = static_cast<CHbCamera*>(aSelf);
	while (self->iEvents.Count())
		{
		TECAMEvent e = self->iEvents[0];
		self->iEvents.Remove(0);
		if (self->iObs2)
			self->iObs2->HandleEvent(e);
		}
	return KErrNone;
	}

// ---------------------------------------------------------------- reserve, power

void CHbCamera::Reserve()
	{
	LOG("Reserve camera %d", iIndex);
	if (iReserveAo->IsActive())
		return;
	if (iNoHost)
		{
		// constructed without a host camera: ask again (the daemon may be up now); still none: the app's "camera not
		// available" path (the error completes ReserveComplete; the host's sizes replace the fallback ones, which are
		// the same lists camera.py reports)
		TInt r = QueryInfo();
		if (r != KErrNone || iHost.iStill == 0)
			{
			LOG("Reserve: no camera on the host (INFO %d): %d", r, KErrHardwareNotAvailable);
			FallbackInfo(iHost);
			iReserveAo->SelfComplete(KErrHardwareNotAvailable);
			return;
			}
		iNoHost = EFalse;
		FillInfo();
		LOG("Reserve: the host has camera %d now", iIndex);
		}
	iResIn.SetLength(4);
	Put32((TU8*)iResIn.Ptr(), (TU32)iIndex);
	TInt id = iCh.Request(KOpReserve, iResIn, NULL, iReserveAo->Status());
	iReserveAo->iId = id > 0 ? id : 0;
	iReserveAo->Go();
	}

void CHbCamera::Release()
	{
	LOG("Release camera %d", iIndex);
	StopViewFinder();
	CancelCaptureImage();
	iReserveAo->Cancel();
	iPowerAo->Cancel();
	if (iReserved)
		Sync(KOpRelease, KNullDesC8, NULL);
	iReserved = iPowered = EFalse;
	}

void CHbCamera::PowerOn()
	{
	LOG("PowerOn camera %d (reserved %d)", iIndex, iReserved);
	if (iPowerAo->IsActive())
		return;
	iPowerAo->SelfComplete(iReserved ? KErrNone : KErrNotReady);
	}

void CHbCamera::PowerOff()
	{
	LOG("PowerOff camera %d", iIndex);
	StopViewFinder();
	CancelCaptureImage();
	iPowerAo->Cancel();
	iPowered = EFalse;
	}

void CHbCamera::Done(CHbAo& aAo, TInt aErr)
	{
	switch (aAo.iKind)
		{
	case CHbAo::EReserve:
		iReserved = (aErr == KErrNone);
		LOG("reserve complete %d", aErr);
		Event(KUidECamEventReserveComplete, aErr);
		break;
	case CHbAo::EPowerOn:
		iPowered = (aErr == KErrNone);
		LOG("power on complete %d", aErr);
		Event(KUidECamEventPowerOnComplete, aErr);
		break;
	case CHbAo::EFrame:
		FrameDone(aErr);
		break;
	case CHbAo::ERetry:
		if (iVfMode != EVfNone)
			ResumeVf();
		break;
	case CHbAo::ECapture:
		CaptureStep(aErr, EFalse);
		break;
	case CHbAo::ECaptureRead:
		CaptureStep(aErr, ETrue);
		break;
		}
	}

// ---------------------------------------------------------------- viewfinder

void CHbCamera::StartVfL(TInt aW, TInt aH)
	{
	TBuf8<16> in;
	in.SetLength(16);
	Put32((TU8*)in.Ptr(), (TU32)aW); Put32((TU8*)in.Ptr() + 4, (TU32)aH);
	Put32((TU8*)in.Ptr() + 8, KVfRgb565); Put32((TU8*)in.Ptr() + 12, KVfFps);
	TBuf8<16> out;
	TInt r = Sync(KOpVfStart, in, &out);
	LOG("VF_START %dx%d: %d", aW, aH, r);
	User::LeaveIfError(r);
	if (out.Length() < 16)
		User::Leave(KErrCorrupt);
	iVfW = (TInt)Get32(out.Ptr()); iVfH = (TInt)Get32(out.Ptr() + 4); iVfStride = (TInt)Get32(out.Ptr() + 8);
	iVfAfter = 0;
	iFrames = 0;
	}

void CHbCamera::StartViewFinderDirectL(RWsSession& aWs, CWsScreenDevice& aDevice, RWindowBase& aWindow, TRect& aScreenRect)
	{
	LOG("StartViewFinderDirectL rect %d,%d-%d,%d window %dx%d", aScreenRect.iTl.iX, aScreenRect.iTl.iY,
		aScreenRect.iBr.iX, aScreenRect.iBr.iY, aWindow.Size().iWidth, aWindow.Size().iHeight);
	if (iVfMode != EVfNone)
		User::Leave(KErrInUse);                 // as the original (README-chunk0.md)
	if (!iReserved)
		User::Leave(KErrNotReady);
	TInt pick = PickVfSize(iHost, aScreenRect.Width(), aScreenRect.Height());
	if (pick < 0)
		User::Leave(KErrNotReady);
	TInt w = iHost.iVfSize[pick].iW, h = iHost.iVfSize[pick].iH;
	User::LeaveIfError(iSm.Open());
	iSmOpen = ETrue;
	RSurfaceManager::TSurfaceCreationAttributesBuf attrBuf;
	RSurfaceManager::TSurfaceCreationAttributes& a = attrBuf();
	a.iSize = TSize(w, h);
	a.iBuffers = 1;
	a.iPixelFormat = EUidPixelFormatRGB_565;
	a.iStride = w * 2;
	a.iOffsetToFirstBuffer = 0;
	a.iAlignment = 4;
	a.iContiguous = EFalse;
	a.iMappable = ETrue;
	TInt r = iSm.CreateSurface(attrBuf, iSurface);
	if (r == KErrNone)
		r = iSm.MapSurface(iSurface, iSurfaceChunk);
	if (r == KErrNone)
		r = iSm.GetBufferOffset(iSurface, 0, iSurfaceOffset);
	if (r != KErrNone)
		{
		LOG("surface %dx%d: %d", w, h, r);
		FreeSurface();
		User::Leave(r);
		}
	Mem::FillZ(iSurfaceChunk.Base() + iSurfaceOffset, w * 2 * h);
	iWs = &aWs;
	iWindow = &aWindow;
	iScreen = aDevice.GetScreenNumber();
	r = aWs.RegisterSurface(iScreen, iSurface);
	if (r == KErrNone)
		r = aWindow.SetBackgroundSurface(iSurface);
	if (r == KErrNone)
		{
		r = iSus.Connect(KSurfaceUpdateSlots);
		iSusOpen = (r == KErrNone);
		}
	if (r != KErrNone)
		{
		LOG("background surface: %d", r);
		FreeSurface();
		User::Leave(r);
		}
	aWs.Flush();
	TRAP(r, StartVfL(w, h));
	if (r != KErrNone)
		{
		FreeSurface();
		User::Leave(r);
		}
	iVfMode = EVfDirect;
	LOG("viewfinder: surface %08x %dx%d on screen %d", iSurface.iInternal[0], w, h, iScreen);
	RequestFrame(0);
	}

void CHbCamera::StartViewFinderBitmapsL(TSize& aSize)
	{
	LOG("StartViewFinderBitmapsL %dx%d", aSize.iWidth, aSize.iHeight);
	if (iVfMode != EVfNone)
		User::Leave(KErrInUse);
	if (!iReserved)
		User::Leave(KErrNotReady);
	TInt pick = PickVfSize(iHost, aSize.iWidth, aSize.iHeight);
	if (pick < 0)
		User::Leave(KErrNotReady);
	TInt w = iHost.iVfSize[pick].iW, h = iHost.iVfSize[pick].iH;
	if (!RFbsSession::GetSession())
		{
		User::LeaveIfError(RFbsSession::Connect());
		iFbsConnected = ETrue;
		}
	iVfBitmap = new (ELeave) CFbsBitmap;
	TInt r = iVfBitmap->Create(TSize(w, h), EColor64K);
	if (r == KErrNone)
		TRAP(r, StartVfL(w, h));
	if (r != KErrNone)
		{
		delete iVfBitmap;
		iVfBitmap = NULL;
		User::Leave(r);
		}
	aSize = TSize(w, h);
	iVfMode = EVfBitmaps;
	RequestFrame(0);
	}

void CHbCamera::RequestFrame(TUint32 aOffset)
	{
	iReqIn.SetLength(8);
	Put32((TU8*)iReqIn.Ptr(), iVfAfter);
	Put32((TU8*)iReqIn.Ptr() + 4, aOffset);
	iRxPtr.Zero();
	TInt id = iCh.Request(KOpVfFrame, iReqIn, &iRxPtr, iFrameAo->Status());
	iFrameAo->iId = id > 0 ? id : 0;
	iFrameAo->Go();
	}

void CHbCamera::FrameDone(TInt aErr)
	{
	if (iVfMode == EVfNone)
		return;
	TFrameChunk c;
	if (aErr == KErrNone)
		aErr = ParseFrameChunk(iRx->Ptr(), iRx->Length(), c);
	if (aErr != KErrNone)
		{
		if (aErr == KErrCancel)
			return;
		if (aErr != iVfLastErr)                 // once per error (the host's camera may stay broken: retried forever)
			LOG("viewfinder frame: %d, again in %d ms", aErr, KFrameRetryUs / 1000);
		iVfLastErr = aErr;
		iVfLost = (aErr == KErrNotReady);
		iRetryAo->iTimer.After(iRetryAo->Status(), KFrameRetryUs);
		iRetryAo->Go();
		return;
		}
	TU8* dst = NULL;
	TInt dstStride = 0;
	if (iVfMode == EVfDirect)
		{
		dst = iSurfaceChunk.Base() + iSurfaceOffset;
		dstStride = iVfW * 2;
		}
	else if (!iBitmapHeld)
		{
		iVfBitmap->LockHeap();
		dst = (TU8*)iVfBitmap->DataAddress();
		dstStride = CFbsBitmap::ScanLineLength(iVfW, EColor64K);
		}
	if (dst)
		CopyChunk(dst, dstStride, iVfStride, iVfH, c.iOffset, c.iData, c.iLen);
	if (iVfMode == EVfBitmaps && dst)
		iVfBitmap->UnlockHeap();
	iVfLastErr = KErrNone;
	TUint32 next = c.iOffset + (TUint32)c.iLen;
	if (next < c.iTotal && c.iLen > 0)
		{
		RequestFrame(next);                     // the rest of this frame (same seq on the host)
		return;
		}
	iVfAfter = c.iSeq;
	FrameComplete();
	if (iVfMode != EVfNone && !iFrameAo->IsActive())
		RequestFrame(0);
	}

// after a frame failed KErrNotReady (no daemon, or a restarted one that forgot us): reserve the camera and start the
// viewfinder again at the same size; until that works, try every KFrameRetryUs (the screen keeps the last frame)
void CHbCamera::ResumeVf()
	{
	if (iVfLost)
		{
		TBuf8<4> in;
		in.SetLength(4);
		Put32((TU8*)in.Ptr(), (TU32)iIndex);
		TInt r = Sync(KOpReserve, in, NULL);
		if (r == KErrNone)
			TRAP(r, StartVfL(iVfW, iVfH));
		if (r != KErrNone)
			{
			iRetryAo->iTimer.After(iRetryAo->Status(), KFrameRetryUs);
			iRetryAo->Go();
			return;
			}
		LOG("viewfinder resumed");
		iVfLost = EFalse;
		}
	RequestFrame(0);
	}

void CHbCamera::FrameComplete()
	{
	if (++iFrames == 1 || iFrames % 300 == 0)
		LOG("viewfinder frame %d (seq %u)", iFrames, iVfAfter);
	if (iVfMode == EVfDirect)
		{
		if (iSusOpen)
			iSus.SubmitUpdate(iScreen, iSurface, 0, NULL);
		return;
		}
	if (iBitmapHeld)
		return;                                 // the client still holds the last one: this frame is dropped
	if (iObs2)
		{
		CHbBuffer* b = CHbBuffer::NewBitmap(iVfBitmap, EFalse);
		if (b)
			iObs2->ViewFinderReady(*b, KErrNone);
		}
	else if (iObs1)
		iObs1->ViewFinderFrameReady(*iVfBitmap);
	}

void CHbCamera::FreeSurface()
	{
	if (iWindow && iSmOpen)
		{
		iWindow->RemoveBackgroundSurface(ETrue);
		if (iWs)
			{
			iWs->UnregisterSurface(iScreen, iSurface);
			iWs->Flush();
			}
		}
	iWindow = NULL;
	iWs = NULL;
	if (iSusOpen)
		{
		iSus.Close();
		iSusOpen = EFalse;
		}
	iSurfaceChunk.Close();
	if (iSmOpen)
		{
		if (!iSurface.IsNull())
			iSm.CloseSurface(iSurface);
		iSm.Close();
		iSmOpen = EFalse;
		}
	iSurface = TSurfaceId::CreateNullId();
	}

void CHbCamera::StopViewFinder()
	{
	if (iVfMode == EVfNone)
		return;
	LOG("StopViewFinder after %d frames", iFrames);
	TVfMode mode = iVfMode;
	iVfMode = EVfNone;
	iFrameAo->Cancel();
	iRetryAo->Cancel();
	Sync(KOpVfStop, KNullDesC8, NULL);
	if (mode == EVfDirect)
		FreeSurface();
	delete iVfBitmap;                           // [inferred] a client holding a ViewFinderReady buffer past Stop is a client bug
	iVfBitmap = NULL;
	}

// ---------------------------------------------------------------- still capture

void CHbCamera::EnumerateCaptureSizes(TSize& aSize, TInt aSizeIndex, TFormat aFormat) const
	{
	if (aSizeIndex < 0 || aSizeIndex >= iHost.iStill || !(aFormat & iInfo.iImageFormatsSupported))
		{
		aSize = TSize(0, 0);
		return;
		}
	aSize = TSize(iHost.iStillSize[aSizeIndex].iW, iHost.iStillSize[aSizeIndex].iH);
	}

void CHbCamera::PrepareImageCaptureL(TFormat aFormat, TInt aSizeIndex)
	{
	LOG("PrepareImageCaptureL format %x size %d", aFormat, aSizeIndex);
	if (aSizeIndex < 0 || aSizeIndex >= iHost.iStill || !(aFormat & iInfo.iImageFormatsSupported))
		User::Leave(KErrNotSupported);
	iCapFormat = aFormat;
	iCapSize = aSizeIndex;
	iCapPrepared = ETrue;
	}

void CHbCamera::CaptureImage()
	{
	LOG("CaptureImage");
	if (iCaptureAo->IsActive())
		return;
	if (!iCapPrepared || !iReserved)
		{
		iCaptureAo->iKind = CHbAo::ECapture;
		iCaptureAo->SelfComplete(KErrNotReady);
		return;
		}
	iCapW = iHost.iStillSize[iCapSize].iW;
	iCapH = iHost.iStillSize[iCapSize].iH;
	TBool jpeg = (iCapFormat == EFormatExif || iCapFormat == EFormatJpeg);
	iCapIn.SetLength(16);
	Put32((TU8*)iCapIn.Ptr(), (TU32)iCapW); Put32((TU8*)iCapIn.Ptr() + 4, (TU32)iCapH);
	Put32((TU8*)iCapIn.Ptr() + 8, jpeg ? KCapJpeg : KCapXrgb8888);
	Put32((TU8*)iCapIn.Ptr() + 12, (TU32)iJpegQuality);
	iCapRxPtr.Zero();
	iCaptureAo->iKind = CHbAo::ECapture;
	TInt id = iCh.Request(KOpCapture, iCapIn, &iCapRxPtr, iCaptureAo->Status());
	iCaptureAo->iId = id > 0 ? id : 0;
	iCaptureAo->Go();
	}

void CHbCamera::CaptureStep(TInt aErr, TBool aRead)
	{
	if (aErr != KErrNone)
		{
		CaptureFinished(aErr);
		return;
		}
	if (!aRead)
		{
		if (iCapRx->Length() < 12)
			{
			CaptureFinished(KErrCorrupt);
			return;
			}
		iCapTotal = (TInt)Get32(iCapRx->Ptr());
		delete iCapData;
		iCapData = HBufC8::New(iCapTotal);
		if (!iCapData)
			{
			CaptureFinished(KErrNoMemory);
			return;
			}
		}
	else
		{
		TPtr8 d = iCapData->Des();
		if (d.Length() + iCapRx->Length() > iCapTotal)
			{
			CaptureFinished(KErrCorrupt);
			return;
			}
		d.Append(*iCapRx);
		if (d.Length() == iCapTotal || iCapRx->Length() == 0)
			{
			CaptureFinished(d.Length() == iCapTotal ? KErrNone : KErrCorrupt);
			return;
			}
		}
	iCapIn.SetLength(4);
	Put32((TU8*)iCapIn.Ptr(), (TU32)iCapData->Length());
	iCapRxPtr.Zero();
	iCaptureAo->iKind = CHbAo::ECaptureRead;
	TInt id = iCh.Request(KOpCaptureRead, iCapIn, &iCapRxPtr, iCaptureAo->Status());
	iCaptureAo->iId = id > 0 ? id : 0;
	iCaptureAo->Go();
	}

void CHbCamera::CaptureFinished(TInt aErr)
	{
	LOG("capture %dx%d format %x: %d bytes, %d", iCapW, iCapH, iCapFormat, iCapData ? iCapData->Length() : 0, aErr);
	HBufC8* data = aErr == KErrNone ? iCapData : NULL;
	if (aErr != KErrNone)
		delete iCapData;
	iCapData = NULL;
	CFbsBitmap* bmp = NULL;
	if (aErr == KErrNone && !(iCapFormat == EFormatExif || iCapFormat == EFormatJpeg))
		{
		// XRGB8888 from the host -> the asked bitmap mode
		TDisplayMode mode = iCapFormat == EFormatFbsBitmapColor16MU ? EColor16MU : EColor16M;
		if (!RFbsSession::GetSession() && RFbsSession::Connect() == KErrNone)
			iFbsConnected = ETrue;
		bmp = new CFbsBitmap;
		aErr = bmp ? bmp->Create(TSize(iCapW, iCapH), mode) : KErrNoMemory;
		if (aErr == KErrNone)
			{
			TPtrC8 src(*data);
			for (TInt y = 0; y < iCapH; y++)
				{
				TPtrC8 row = src.Mid(y * iCapW * 4, iCapW * 4);
				TPtr8 line((TUint8*)NULL, 0);
				HBufC8* conv = HBufC8::New(iCapW * 4);
				if (!conv)
					{
					aErr = KErrNoMemory;
					break;
					}
				TPtr8 c = conv->Des();
				if (mode == EColor16MU)
					c.Copy(row);
				else
					for (TInt x = 0; x < iCapW; x++)
						c.Append(row.Mid(x * 4, 3));
				bmp->SetScanLine(c, y);
				delete conv;
				}
			}
		delete data;
		data = NULL;
		if (aErr != KErrNone)
			{
			delete bmp;
			bmp = NULL;
			}
		}
	if (iObs2)
		{
		CHbBuffer* b = data ? CHbBuffer::NewData(data) : CHbBuffer::NewBitmap(bmp, ETrue);
		if (!b)
			{
			delete data;
			delete bmp;
			aErr = KErrNoMemory;
			b = CHbBuffer::NewData(NULL);
			}
		if (b)
			iObs2->ImageBufferReady(*b, aErr);  // the client releases it
		}
	else if (iObs1)
		iObs1->ImageReady(bmp, data, aErr);     // ownership passes to the client
	else
		{
		delete data;
		delete bmp;
		}
	}

void CHbCamera::CancelCaptureImage()
	{
	if (iCaptureAo)
		iCaptureAo->Cancel();
	delete iCapData;
	iCapData = NULL;
	}

// ---------------------------------------------------------------- info plug-in

class CHbCameraInfo : public CCameraInfoPlugin
	{
public:
	static CHbCameraInfo* NewL() { return new (ELeave) CHbCameraInfo; }
	TInt CamerasAvailable()
		{
		RHostBridgeChannel ch;
		TInt n = 0, err = KErrNotReady;
		if (ch.Open(KService) == KErrNone)
			{
			TBuf8<4> in;
			in.SetLength(4);
			Put32((TU8*)in.Ptr(), 0);
			TBuf8<32> out;
			TRequestStatus s;
			TInt id = ch.Request(KOpInfo, in, &out, s);
			User::WaitForRequest(s);
			if (id > 0 && out.Length() >= 4)
				n = (TInt)Get32(out.Ptr());
			ch.Close();
			err = id > 0 ? s.Int() : id;
			}
		// at least 1: camera 0 always exists for the app (hbcameramap.h ReportedCameras / FallbackInfo)
		TInt reported = ReportedCameras(err, n);
		LOG("CamerasAvailable: host %d (%d), reported %d", n, err, reported);
		return reported;
		}
	};

// ---------------------------------------------------------------- ECom

const TImplementationProxy KImplementationTable[] =
	{
	IMPLEMENTATION_PROXY_ENTRY(KUidNokiaCameraImplValue, CHbCamera::NewL),
	IMPLEMENTATION_PROXY_ENTRY(KUidNokiaCameraInfoImplValue, CHbCameraInfo::NewL)
	};

EXPORT_C const TImplementationProxy* ImplementationGroupProxy(TInt& aTableCount)
	{
	aTableCount = sizeof(KImplementationTable) / sizeof(TImplementationProxy);
	return KImplementationTable;
	}

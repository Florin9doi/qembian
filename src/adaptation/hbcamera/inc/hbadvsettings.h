// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// CHbAdvSettings: the ECam advanced-settings interfaces of our camera plug-in (CustomInterface uids 0x1020E76D,
// 0x102737D6, 0x102825FA, 0x2003E147; slot order: src/recovered/_shared/inc/ecam/ecamintf.h). The camera app's engine
// (cxengine) cannot run without 0x1020E76D: it calls CCameraAdvancedSettings::SupportedFlashModes() etc. on the wrapper
// without a NULL check [V: KERN-EXEC 3 at cxengine 0x1609a with CustomInterface NULL, src/recovered/camext/README.md].
// The values are a plausible phone camera's (auto focus, ISO 100..800, EV -2..+2 in 1/2 steps, digital zoom 1x..4x,
// flash auto/on/off); setters keep the value and report it to the host (SET) where the host has a key. Setters complete
// with the setting's ECam event as the ECam API documents it [inferred: cxengine's waits on these events were not
// read; sending them is what a plug-in owes]. One object serves all four interfaces; it belongs to the camera, so the
// wrappers' Release() calls do nothing.
#ifndef HBADVSETTINGS_H
#define HBADVSETTINGS_H
#include <ecam.h>
#include <ecamadvsettings.h>
#include "ecam/ecamintf.h"

typedef CCamera::CCameraAdvancedSettings CAS;

class MHbAdvOwner
	{
public:
	virtual void AdvSet(TInt aKey, TInt aValue) = 0;                // to the host (hbcameramap.h TSetKey), 0 = none
	virtual void AdvEvent(TUid aUid, TInt aErr) = 0;                // HandleEvent to the client, asynchronously
	virtual TInt AdvCameraIndex() const = 0;
	};

class CHbAdvSettings : public CBase, public MCameraAdvancedSettings, public MCameraAdvancedSettings2,
	public MCameraAdvancedSettings3, public MCameraAdvancedSettings5
	{
public:
	CHbAdvSettings(MHbAdvOwner& aOwner) : iOwner(aOwner), iFocusMode(CAS::EFocusModeAuto),
		iFocusRange(CAS::EFocusRangeAuto), iAfType(CAS::EAutoFocusTypeSingle), iIso(100), iAperture(240),
		iShutter(16667), iDriveMode(CAS::EDriveModeSingleShot), iFlash(CCamera::EFlashAuto),
		iExposure(CCamera::EExposureAuto), iWb(CCamera::EWBAuto), iDigitalZoom(KECamFineResolutionFactor),
		iShootClick(ETrue), iBurst(1), iIsoType(CAS::EISOAutoUnPrioritised) {}

	// ---- MCameraAdvancedSettings (0x1020E76D, 131 slots) ----
	void Release() {}
	CAS::TCameraType CameraType() const { return CAS::ECameraOnBoard; }
	CAS::TCameraType CameraType(TInt aIndex) { return aIndex >= 0 && aIndex < 2 ? CAS::ECameraOnBoard : CAS::ECameraUnknown; }
	TBool IsCameraPresent() const { return ETrue; }
	TBool IsCameraPresent(TInt aIndex) { return aIndex >= 0 && aIndex < 2; }
	TInt CameraIndex() const { return iOwner.AdvCameraIndex(); }
	TInt SupportedStabilizationModes() const { return CAS::EStabilizationModeOff; }
	CAS::TStabilizationMode StabilizationMode() const { return CAS::EStabilizationModeOff; }
	void SetStabilizationMode(CAS::TStabilizationMode) { Done(KUidECamEventCameraSettingStabilizationMode); }
	TInt SupportedFocusModes() const { return CAS::EFocusModeAuto; }
	CAS::TFocusMode FocusMode() const { return iFocusMode; }
	void SetFocusMode(CAS::TFocusMode aMode) { iFocusMode = aMode; Done(KUidECamEventCameraSettingFocusMode); }
	TInt SupportedFocusRanges() const { return CAS::EFocusRangeAuto | CAS::EFocusRangeMacro | CAS::EFocusRangeNormal | CAS::EFocusRangeInfinite; }
	CAS::TFocusRange FocusRange() const { return iFocusRange; }
	void SetFocusRange(CAS::TFocusRange aRange) { iFocusRange = aRange; Done(KUidECamEventCameraSettingFocusRange2); }
	TInt SupportedAutoFocusTypes() const { return CAS::EAutoFocusTypeSingle | CAS::EAutoFocusTypeContinuous; }
	CAS::TAutoFocusType AutoFocusType() const { return iAfType; }
	void SetAutoFocusType(CAS::TAutoFocusType aType)
		{
		// single AF = "focus now": the fake lens is always in focus, so the focus completes at once [inferred]
		iAfType = aType;
		Done(KUidECamEventCameraSettingAutoFocusType2);
		if (aType != CAS::EAutoFocusTypeOff)
			iOwner.AdvEvent(KUidECamEventCameraSettingsOptimalFocus, KErrNone);
		}
	TInt SupportedAutoFocusAreas() const { return CAS::EAutoFocusTypeAuto; }
	CAS::TAutoFocusArea AutoFocusArea() const { return CAS::EAutoFocusTypeAuto; }
	void SetAutoFocusArea(CAS::TAutoFocusArea) { Done(KUidECamEventCameraSettingAutoFocusArea); }
	TInt FocusDistance() const { return 0; }
	void SetFocusDistance(TInt) { Done(KUidECamEventCameraSettingFocusDistance); }
	TInt GetMinFocalLength() const { return KErrNotSupported; }
	void GetSupportedIsoRatesL(RArray<TInt>& aRates) const
		{ aRates.Reset(); for (TInt r = 100; r <= 800; r *= 2) aRates.AppendL(r); }
	TInt IsoRate() const { return iIso; }
	void SetIsoRate(TInt aRate) { iIso = aRate; Done(KUidECamEventCameraSettingIsoRate); }
	void GetAperturesL(RArray<TInt>& aStops, TValueInfo& aInfo) const { aStops.Reset(); aStops.AppendL(240); aInfo = EDiscreteSteps; }
	TInt Aperture() const { return iAperture; }
	void SetAperture(TInt aStop) { iAperture = aStop; Done(KUidECamEventCameraSettingAperture); }
	void GetShutterSpeedsL(RArray<TInt>& aSpeeds, TValueInfo& aInfo) const { aSpeeds.Reset(); aInfo = ENotActive; }
	TInt ShutterSpeed() const { return iShutter; }
	void SetShutterSpeed(TInt aSpeed) { iShutter = aSpeed; Done(KUidECamEventCameraSettingShutterSpeed); }
	TInt SupportedMeteringModes() const { return CAS::EMeteringModeAuto; }
	CAS::TMeteringMode MeteringMode() const { return CAS::EMeteringModeAuto; }
	void SetMeteringMode(CAS::TMeteringMode) { Done(KUidECamEventCameraSettingMeteringMode); }
	TInt SupportedDriveModes() const { return CAS::EDriveModeSingleShot; }
	CAS::TDriveMode DriveMode() const { return iDriveMode; }
	void SetDriveMode(CAS::TDriveMode aMode) { iDriveMode = aMode; Done(KUidECamEventCameraSettingDriveMode); }
	TInt SupportedBracketModes() const { return CAS::EBracketModeOff; }
	CAS::TBracketMode BracketMode() const { return CAS::EBracketModeOff; }
	void SetBracketMode(CAS::TBracketMode) { Done(KUidECamEventCameraSettingBracketMode); }
	TInt SupportedBracketParameters() const { return CAS::EBracketParameterNone; }
	CAS::TBracketParameter BracketParameter() const { return CAS::EBracketParameterNone; }
	void SetBracketParameter(CAS::TBracketParameter) { Done(KUidECamEventCameraSettingBracketParameter); }
	TInt SupportedBracketSteps() const { return CAS::EBracketStepNonConfig; }
	CAS::TBracketStep BracketStep() const { return CAS::EBracketStepNonConfig; }
	void SetBracketStep(CAS::TBracketStep) { Done(KUidECamEventCameraSettingBracketStep); }
	void GetBracketMerge(TInt& aStart, TInt& aFrames) const { aStart = 0; aFrames = 0; }
	void SetBracketMerge(TInt, TInt) { Done(KUidECamEventBracketMerge); }
	TInt SupportedFlashModes() const { return CCamera::EFlashNone | CCamera::EFlashAuto | CCamera::EFlashForced; }
	CCamera::TFlash FlashMode() const { return iFlash; }
	void SetFlashMode(CCamera::TFlash aMode) { iFlash = aMode; iOwner.AdvSet(3, aMode); Done(KUidECamEventCameraSettingFlashMode); }
	TBool RedEyeReduceOn() const { return EFalse; }
	void SetRedEyeReduceOn(TBool) { Done(KUidECamEventCameraSettingFlashRedEyeReduce); }
	void GetFlashCompensationStepsL(RArray<TInt>& aSteps, TValueInfo& aInfo) const { aSteps.Reset(); aInfo = ENotActive; }
	TInt FlashCompensationStep() const { return 0; }
	TInt GetFlashCompensationStep(TInt& aStep) const { aStep = 0; return KErrNone; }
	void SetFlashCompensationStep(TInt) { Done(KUidECamEventCameraSettingFlashCompensationStep); }
	void GetFlashCompensationRangeInSteps(TInt& aNeg, TInt& aPos) const { aNeg = 0; aPos = 0; }
	TInt FlashCompensation() const { return 0; }
	TInt GetFlashCompensation(TInt& aComp) const { aComp = 0; return KErrNone; }
	void SetFlashCompensation(TInt) { Done(KUidECamEventCameraSettingFlashCompensation); }
	TBool IsExternalFlashPresent() const { return EFalse; }
	void GetManualFlashPowerLevelsL(RArray<TInt>& aLevels, TValueInfo& aInfo) const { aLevels.Reset(); aInfo = ENotActive; }
	TInt ManualFlashPowerLevel() const { return 0; }
	void SetManualFlashPowerLevel(TInt) { Done(KUidECamEventCameraSettingFlashManualPower); }
	TInt SupportedExposureModes() const
		{ return CCamera::EExposureAuto | CCamera::EExposureNight | CCamera::EExposureBacklight | CCamera::EExposureSport; }
	CCamera::TExposure ExposureMode() const { return iExposure; }
	void SetExposureMode(CCamera::TExposure aMode) { iExposure = aMode; iOwner.AdvSet(4, aMode); Done(KUidECamEventCameraSettingExposureMode); }
	void GetExposureCompensationStepsL(RArray<TInt>& aSteps, TValueInfo& aInfo) const
		{ aSteps.Reset(); for (TInt s = -200; s <= 200; s += 50) aSteps.AppendL(s); aInfo = EDiscreteSteps; }
	TInt ExposureCompensationStep() const { return iEvStep; }
	TInt GetExposureCompensationStep(TInt& aStep) const { aStep = iEvStep; return KErrNone; }
	void SetExposureCompensationStep(TInt aStep) { iEvStep = aStep; Done(KUidECamEventCameraSettingExposureCompensationStep); }
	void GetExposureCompensationRangeInSteps(TInt& aNeg, TInt& aPos) const { aNeg = -4; aPos = 4; }
	TInt ExposureCompensation() const { return iEv; }
	TInt GetExposureCompensation(TInt& aComp) const { aComp = iEv; return KErrNone; }
	void SetExposureCompensation(TInt aSteps) { iEv = aSteps; Done(KUidECamEventCameraSettingExposureCompensation); }
	TInt SupportedWhiteBalanceModes() const
		{ return CCamera::EWBAuto | CCamera::EWBDaylight | CCamera::EWBCloudy | CCamera::EWBTungsten | CCamera::EWBFluorescent; }
	CCamera::TWhiteBalance WhiteBalanceMode() const { return iWb; }
	void SetWhiteBalanceMode(CCamera::TWhiteBalance aMode) { iWb = aMode; iOwner.AdvSet(5, aMode); Done(KUidECamEventCameraSettingWhiteBalanceMode); }
	TBool ApertureExposureLockOn() const { return EFalse; }
	void SetApertureExposureLockOn(TBool) { Done(KUidECamEventAELock); }
	TBool ShootClickOn() const { return iShootClick; }
	void SetShootClickOn(TBool aOn) { iShootClick = aOn; Done(KUidECamEventSoundClick); }
	void GetTimerIntervalsL(RArray<TInt>& aIntervals, TValueInfo& aInfo) const { aIntervals.Reset(); aInfo = ENotActive; }
	TInt TimerInterval() const { return 0; }
	void SetTimerInterval(TInt) { Done(KUidECamEventCameraSettingTimerInterval); }
	void GetTimeLapsePeriodRange(TTime& aMin, TTime& aMax) const { aMin = 0; aMax = 0; }
	void GetTimeLapse(TTime& aStart, TTime& aEnd, TTime& aInterval) const { aStart = 0; aEnd = 0; aInterval = 0; }
	void SetTimeLapse(const TTime&, const TTime&, const TTime&) { Done(KUidECamEventCameraSettingTimeLapse); }
	CAS::TPictureOrientation PictureOrientation() const { return iOrientation; }
	void SetPictureOrientation(CAS::TPictureOrientation aO) { iOrientation = aO; Done(KUidECamEventCameraSettingPictureOrientation); }
	TInt SupportedPixelAspectRatios() const { return CAS::EPixelAspect1To1; }
	CAS::TPixelAspectRatio PixelAspectRatio() const { return CAS::EPixelAspect1To1; }
	void SetPixelAspectRatio(CAS::TPixelAspectRatio) { Done(KUidECamEventPixelAspectRatio); }
	TInt SupportedYuvRanges() const { return CAS::EYuvRangeFull; }
	CAS::TYuvRange YuvRange() const { return CAS::EYuvRangeFull; }
	void SetYuvRange(CAS::TYuvRange) { Done(KUidECamEventYuvRange); }
	TInt BurstImages() const { return iBurst; }
	void SetBurstImages(TInt aImages) { iBurst = aImages; Done(KUidECamEventBurstImages); }
	void GetOpticalZoomStepsL(RArray<TInt>& aSteps, TValueInfo& aInfo) const
		{ aSteps.Reset(); aSteps.AppendL(KECamFineResolutionFactor); aInfo = EDiscreteSteps; }
	TInt OpticalZoom() const { return KECamFineResolutionFactor; }
	void SetOpticalZoom(TInt) { Done(KUidECamEventCameraSettingOpticalZoom); }
	void GetDigitalZoomStepsL(RArray<TInt>& aSteps, TValueInfo& aInfo) const
		{
		aSteps.Reset();
		for (TInt z = KECamFineResolutionFactor; z <= 4 * KECamFineResolutionFactor; z += KECamFineResolutionFactor / 4)
			aSteps.AppendL(z);
		aInfo = EDiscreteSteps;
		}
	TInt DigitalZoom() const { return iDigitalZoom; }
	void SetDigitalZoom(TInt aZoom) { iDigitalZoom = aZoom; iOwner.AdvSet(2, aZoom); Done(KUidECamEventCameraSettingDigitalZoom); }
	TBool ExposureLockOn() const { return iAeLock; }
	void SetExposureLockOn(TBool aOn) { iAeLock = aOn; Done(KUidECamEventCameraSettingExposureLock); }
	TBool AutoFocusLockOn() const { return iAfLock; }
	void SetAutoFocusLockOn(TBool aOn) { iAfLock = aOn; Done(KUidECamEventCameraSettingAutoFocusLock); }
	void GetSupportedSettingsL(RArray<TUid>& aSettings) const { aSettings.Reset(); }
	void GetActiveSettingsL(RArray<TUid>& aSettings) const { aSettings.Reset(); }
	void GetDisabledSettingsL(RArray<TUid>& aSettings) const { aSettings.Reset(); }
	TBool AutomaticSizeSelectionChangeOn() const { return EFalse; }
	void SetAutomaticSizeSelectionChangeOn(TBool) { Done(KUidECamEventCameraSettingAutomaticSizeSelection); }
	void GetSupportedContinuousAutoFocusTimeoutsL(RArray<TInt>& aT, TValueInfo& aInfo) const { aT.Reset(); aInfo = ENotActive; }
	TInt ContinuousAutoFocusTimeout() const { return 0; }
	void SetContinuousAutoFocusTimeout(TInt) { Done(KUidECamEventCameraSettingsContinuousAutoFocusTimeout); }
	TInt SupportedStabilizationEffects() const { return CAS::EStabilizationOff; }
	CAS::TStabilizationEffect StabilizationEffect() const { return CAS::EStabilizationOff; }
	void SetStabilizationEffect(CAS::TStabilizationEffect) { Done(KUidECamEventCameraSettingsStabilizationEffect); }
	TInt SupportedStabilizationComplexityValues() const { return CAS::EStabilizationComplexityAuto; }
	CAS::TStabilizationAlgorithmComplexity StabilizationComplexity() const { return CAS::EStabilizationComplexityAuto; }
	void SetStabilizationComplexity(CAS::TStabilizationAlgorithmComplexity) { Done(KUidECamEventSettingsStabilizationAlgorithmComplexity); }
	CAS::TWBUnits SupportedWBUnits() const { return CAS::EWBUnknown; }
	void GetWBRgbValue(TRgb& aValue) const { aValue = TRgb(255, 255, 255); }
	void SetWBRgbValue(const TRgb&) { Done(KUidECamEventCameraSettingsWBValue); }
	void GetWBSupportedColorTemperaturesL(RArray<TInt>& aT, TValueInfo& aInfo) const { aT.Reset(); aInfo = ENotActive; }
	TInt WBColorTemperature() const { return 0; }
	void SetWBColorTemperature(TInt) { Done(KUidECamEventCameraSettingsWBValue); }

	// ---- MCameraAdvancedSettings2 (0x102737D6) ----
	TInt IsFlashReady(TBool& aReady) const { aReady = ETrue; return KErrNone; }
	void GetCurrentFocusModeStepsL(RArray<TInt>& aSteps, TValueInfo& aInfo) const { aSteps.Reset(); aInfo = ENotActive; }

	// ---- MCameraAdvancedSettings3 (0x102825FA) ----
	void GetSupportedISORateTypeL(TInt& aTypes) const { aTypes = CAS::EISOManual | CAS::EISOAutoUnPrioritised; }
	void SetISORateL(CAS::TISORateType aType, TInt aParam)
		{
		iIsoType = aType;
		if (aType == CAS::EISOManual)
			iIso = aParam;
		Done(KUidECamEventCameraSettingIsoRateType);
		}
	void GetISORateL(CAS::TISORateType& aType, TInt& aParam, TInt& aRate) const { aType = iIsoType; aParam = iIso; aRate = iIso; }
	void SetReferenceScreenL(CWsScreenDevice&) {}
	void GetDigitalZoomStepsForStillL(RArray<TInt>& aSteps, TValueInfo& aInfo, TInt, CCamera::TFormat, TBool& aInfluence) const
		{ GetDigitalZoomStepsL(aSteps, aInfo); aInfluence = EFalse; }
	void GetDigitalZoomStepsForVideoL(RArray<TInt>& aSteps, TValueInfo& aInfo, TInt, TInt, CCamera::TFormat, TBool& aInfluence,
									  CCamera::TExposure) const
		{ GetDigitalZoomStepsL(aSteps, aInfo); aInfluence = EFalse; }
	void GetPreCaptureWarningSupportedL(CAS::TCameraMode, TInt& aSupported) const { aSupported = 0; }
	void SubscribeToPreCaptureWarningL(TInt) {}
	void UnSubscribePreCaptureWarningL() {}
	void GetPreCaptureWarningL(TInt& aWarning) const { aWarning = 0; }
	void GetSupportedAFAssistantLightL(TInt& aSupported) const { aSupported = CAS::EAFAssistantLightOff; }
	void GetAFAssistantLightL(CAS::TAFAssistantLight& aLight) const { aLight = CAS::EAFAssistantLightOff; }
	void SetAFAssistantLightL(CAS::TAFAssistantLight) { Done(KUidECamEventCameraSettingAFAssistantLight); }

	// ---- MCameraAdvancedSettings5 (0x2003E147, Nokia; ords 432..434; meaning a [doubt]) ----
	void GetValueL(TInt& aValue) const { aValue = iNokia5; }
	void Slot2L(TAny*) {}
	void SetValueL(TInt aValue) { iNokia5 = aValue; }

private:
	void Done(TUid aSetting) { iOwner.AdvEvent(aSetting, KErrNone); }
	MHbAdvOwner& iOwner;
	CAS::TFocusMode iFocusMode;
	CAS::TFocusRange iFocusRange;
	CAS::TAutoFocusType iAfType;
	TInt iIso, iAperture, iShutter;
	CAS::TDriveMode iDriveMode;
	CCamera::TFlash iFlash;
	CCamera::TExposure iExposure;
	CCamera::TWhiteBalance iWb;
	TInt iDigitalZoom;
	TBool iShootClick;
	TInt iBurst;
	CAS::TISORateType iIsoType;
	TInt iEv, iEvStep;
	CAS::TPictureOrientation iOrientation;
	TBool iAeLock, iAfLock;
	TInt iNokia5;
	};
#endif

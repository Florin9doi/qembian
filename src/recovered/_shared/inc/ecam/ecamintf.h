// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// The ECam extension interfaces the 808's wrapper DLLs (Belle FP2 113.010.1508) call through CCamera::CustomInterface,
// as our own declarations: one pure-virtual class per interface uid, slots in vtable order. A replacement ECam
// plug-in returns objects implementing these from CustomInterface(uid).
// RECOVERED DECLARATION: src/recovered/ecamadvsettings/README.md (wrapper -> iImpl field -> vtable slot table, read
// from ECamAdvSettings.dll, ECamSnapshot.dll, ECamHistogram.dll, ecamusageorientation.dll, ecamroi.dll,
// ecamtracking.dll in Ghidra). Each wrapper method loads its interface pointer from this+N and jumps to vtable slot K;
// the comment after each slot names that wrapper method and its address. Signatures are the wrapper's own (public
// Symbian^3 SDK v1.0 headers ecamadvsettings.h / ecamimageprocessing.h / ecam.h); where the SDK has no header
// (snapshot, histogram) or the DLL is Nokia-private, argument types are raw ABI words, marked [inferred].
// Class names: the SDK's KECamM...Uid constant names without the K/Uid; private ones named by what they do.
#ifndef RECOVERED_ECAMINTF_H
#define RECOVERED_ECAMINTF_H
#include <ecam.h>
#include <ecamadvsettings.h>      // CCameraAdvancedSettings, CCameraPresets, CCameraContinuousZoom, TValueInfo
#include <ecamimageprocessing.h>  // CCameraImageProcessing, MImplementationFactory

class CWsScreenDevice;
class MHistogramBuffer;           // HistogramDataL's result (no SDK v1.0 header) [inferred]

// ---- uids (what each wrapper's ConstructL asks CCamera::CustomInterface, CCamera vtable +0xCC) ----
// M = mandatory (wrapper NewL leaves KErrNotSupported (-5) on NULL), O = optional (kept NULL; methods behind it
// leave -5 or return -5). [verified] per ConstructL address in the README.
const TInt KRecECamAdvancedSettingsUid   = 0x1020E76D; // M  CCameraAdvancedSettings  +0x08
const TInt KRecECamAdvancedSettings2Uid  = 0x102737D6; // O  CCameraAdvancedSettings  +0x0C
const TInt KRecECamAdvancedSettings3Uid  = 0x102825FA; // O  CCameraAdvancedSettings  +0x10
const TInt KRecECamAdvancedSettings4Uid  = 0x10283221; // O  CCameraAdvancedSettings  +0x14 (camext does not answer it)
const TInt KRecECamAdvancedSettings5Uid  = 0x2003E147; // O  CCameraAdvancedSettings  +0x18 (Nokia, 808-only ords 432..434)
const TInt KRecECamPresetsUid            = 0x1020E76C; // M  CCameraPresets           +0x08 (camext does not answer it)
const TInt KRecECamPresets2Uid           = 0x10283220; // O  CCameraPresets           +0x0C
const TInt KRecECamImageProcessingUid    = 0x1020E76E; // M  CCameraImageProcessing   +0x08
const TInt KRecECamImageProcessing2Uid   = 0x10282627; // O  CCameraImageProcessing   +0x0C (camext does not answer it)
const TInt KRecECamImageProcessing3Uid   = 0x10283222; // O  CCameraImageProcessing   +0x10 (camext does not answer it)
const TInt KRecECamSnapshotUid           = 0x102737AB; // M  CCameraSnapshot          +0x08
const TInt KRecECamSnapshot2Uid          = 0x10283226; // O  CCameraSnapshot          +0x0C (camext does not answer it)
const TInt KRecECamSnapshotNokiaUid      = 0x2003DF77; // O  CCameraSnapshot          +0x10 (Nokia, ord34)
const TInt KRecECamHistogramUid          = 0x102737A9; // M  CCameraHistogram         +0x08
const TInt KRecECamUsageOrientationUid   = 0x20031E14; // M  ecamusageorientation.dll object +0x08
const TInt KRecECamTrackingUid           = 0x20031E09; // M  ecamtracking.dll object +0x08
const TInt KRecECamRoiUid                = 0x2003A663; // M  ecamroi.dll object +0x08

// ===== ECamAdvSettings.dll: CCamera::CCameraAdvancedSettings (0x1C bytes: vptr, +4 CCamera*, +8..+0x18 impls) =====

// 0x1020E76D, 131 slots (camext's item has 131 [camext README]). ConstructL @0x80bed9d0.
// Wrappers marked "wrapper adds work" post-process only when CCamera::CameraVersion() == 1 (mask the bitfield,
// drop newer uids from an RArray); with New2L clients (version 2) the slot's value goes through unchanged.
// RECOVERED DECLARATION: ECamAdvSettings.dll CCameraAdvancedSettings::ConstructL @0x80bed9d0 (+0x08), wrappers @0x80beda5e..0x80bee17a
class MCameraAdvancedSettings
	{
public:
	virtual void Release() = 0;  // 0: called by CCameraAdvancedSettings destructor @0x80bee188
	virtual CCamera::CCameraAdvancedSettings::TCameraType CameraType() const = 0;  // 1: CCamera::CCameraAdvancedSettings::CameraType @0x80beda5e
	virtual CCamera::CCameraAdvancedSettings::TCameraType CameraType(TInt aCameraIndex) = 0;  // 2: CCamera::CCameraAdvancedSettings::CameraType @0x80beda66
	virtual TBool IsCameraPresent() const = 0;  // 3: CCamera::CCameraAdvancedSettings::IsCameraPresent @0x80beda6e
	virtual TBool IsCameraPresent(TInt aCameraIndex) = 0;  // 4: CCamera::CCameraAdvancedSettings::IsCameraPresent @0x80beda76
	virtual TInt CameraIndex() const = 0;  // 5: CCamera::CCameraAdvancedSettings::CameraIndex @0x80beda7e
	virtual TInt SupportedStabilizationModes() const = 0;  // 6: CCamera::CCameraAdvancedSettings::SupportedStabilizationModes @0x80beda86
	virtual CCamera::CCameraAdvancedSettings::TStabilizationMode StabilizationMode() const = 0;  // 7: CCamera::CCameraAdvancedSettings::StabilizationMode @0x80beda8e
	virtual void SetStabilizationMode(CCamera::CCameraAdvancedSettings::TStabilizationMode aStabilizationMode) = 0;  // 8: CCamera::CCameraAdvancedSettings::SetStabilizationMode @0x80beda96
	virtual TInt SupportedFocusModes() const = 0;  // 9: CCamera::CCameraAdvancedSettings::SupportedFocusModes @0x80beda9e
	virtual CCamera::CCameraAdvancedSettings::TFocusMode FocusMode() const = 0;  // 10: CCamera::CCameraAdvancedSettings::FocusMode @0x80bedaa6
	virtual void SetFocusMode(CCamera::CCameraAdvancedSettings::TFocusMode aFocusMode) = 0;  // 11: CCamera::CCameraAdvancedSettings::SetFocusMode @0x80bedaae
	virtual TInt SupportedFocusRanges() const = 0;  // 12: CCamera::CCameraAdvancedSettings::SupportedFocusRanges @0x80bedab6 (wrapper adds work around the call)
	virtual CCamera::CCameraAdvancedSettings::TFocusRange FocusRange() const = 0;  // 13: CCamera::CCameraAdvancedSettings::FocusRange @0x80bedad6 (wrapper adds work around the call)
	virtual void SetFocusRange(CCamera::CCameraAdvancedSettings::TFocusRange aFocusRange) = 0;  // 14: CCamera::CCameraAdvancedSettings::SetFocusRange @0x80bedaf8
	virtual TInt SupportedAutoFocusTypes() const = 0;  // 15: CCamera::CCameraAdvancedSettings::SupportedAutoFocusTypes @0x80bedb00
	virtual CCamera::CCameraAdvancedSettings::TAutoFocusType AutoFocusType() const = 0;  // 16: CCamera::CCameraAdvancedSettings::AutoFocusType @0x80bedb08
	virtual void SetAutoFocusType(CCamera::CCameraAdvancedSettings::TAutoFocusType aAutoFocusType) = 0;  // 17: CCamera::CCameraAdvancedSettings::SetAutoFocusType @0x80bedb10
	virtual TInt SupportedAutoFocusAreas() const = 0;  // 18: CCamera::CCameraAdvancedSettings::SupportedAutoFocusAreas @0x80bedb18
	virtual CCamera::CCameraAdvancedSettings::TAutoFocusArea AutoFocusArea() const = 0;  // 19: CCamera::CCameraAdvancedSettings::AutoFocusArea @0x80bedb20
	virtual void SetAutoFocusArea(CCamera::CCameraAdvancedSettings::TAutoFocusArea aAutoFocusArea) = 0;  // 20: CCamera::CCameraAdvancedSettings::SetAutoFocusArea @0x80bedb28
	virtual TInt FocusDistance() const = 0;  // 21: CCamera::CCameraAdvancedSettings::FocusDistance @0x80bedb30
	virtual void SetFocusDistance(TInt aDistance) = 0;  // 22: CCamera::CCameraAdvancedSettings::SetFocusDistance @0x80bedb38
	virtual TInt GetMinFocalLength() const = 0;  // 23: CCamera::CCameraAdvancedSettings::GetMinFocalLength @0x80bedb40
	virtual void GetSupportedIsoRatesL(RArray<TInt>& aSupportedIsoRates) const = 0;  // 24: CCamera::CCameraAdvancedSettings::GetSupportedIsoRatesL @0x80bedb48
	virtual TInt IsoRate() const = 0;  // 25: CCamera::CCameraAdvancedSettings::IsoRate @0x80bedb50
	virtual void SetIsoRate(TInt aRate) = 0;  // 26: CCamera::CCameraAdvancedSettings::SetIsoRate @0x80bedb58
	virtual void GetAperturesL(RArray<TInt>& aFStops, TValueInfo& aInfo) const = 0;  // 27: CCamera::CCameraAdvancedSettings::GetAperturesL @0x80bedb60
	virtual TInt Aperture() const = 0;  // 28: CCamera::CCameraAdvancedSettings::Aperture @0x80bedb68
	virtual void SetAperture(TInt aFStop) = 0;  // 29: CCamera::CCameraAdvancedSettings::SetAperture @0x80bedb70
	virtual void GetShutterSpeedsL(RArray<TInt>& aShutterSpeeds, TValueInfo& aInfo) const = 0;  // 30: CCamera::CCameraAdvancedSettings::GetShutterSpeedsL @0x80bedb78
	virtual TInt ShutterSpeed() const = 0;  // 31: CCamera::CCameraAdvancedSettings::ShutterSpeed @0x80bedb80
	virtual void SetShutterSpeed(TInt aShutterSpeed) = 0;  // 32: CCamera::CCameraAdvancedSettings::SetShutterSpeed @0x80bedb88
	virtual TInt SupportedMeteringModes() const = 0;  // 33: CCamera::CCameraAdvancedSettings::SupportedMeteringModes @0x80bedb92
	virtual CCamera::CCameraAdvancedSettings::TMeteringMode MeteringMode() const = 0;  // 34: CCamera::CCameraAdvancedSettings::MeteringMode @0x80bedb9c
	virtual void SetMeteringMode(CCamera::CCameraAdvancedSettings::TMeteringMode aMeteringMode) = 0;  // 35: CCamera::CCameraAdvancedSettings::SetMeteringMode @0x80bedba6
	virtual TInt SupportedDriveModes() const = 0;  // 36: CCamera::CCameraAdvancedSettings::SupportedDriveModes @0x80bedbb0 (wrapper adds work around the call)
	virtual CCamera::CCameraAdvancedSettings::TDriveMode DriveMode() const = 0;  // 37: CCamera::CCameraAdvancedSettings::DriveMode @0x80bedbd2 (wrapper adds work around the call)
	virtual void SetDriveMode(CCamera::CCameraAdvancedSettings::TDriveMode aDriveMode) = 0;  // 38: CCamera::CCameraAdvancedSettings::SetDriveMode @0x80bedbf6
	virtual TInt SupportedBracketModes() const = 0;  // 39: CCamera::CCameraAdvancedSettings::SupportedBracketModes @0x80bedc00
	virtual CCamera::CCameraAdvancedSettings::TBracketMode BracketMode() const = 0;  // 40: CCamera::CCameraAdvancedSettings::BracketMode @0x80bedc0a
	virtual void SetBracketMode(CCamera::CCameraAdvancedSettings::TBracketMode aBracketMode) = 0;  // 41: CCamera::CCameraAdvancedSettings::SetBracketMode @0x80bedc14
	virtual TInt SupportedBracketParameters() const = 0;  // 42: CCamera::CCameraAdvancedSettings::SupportedBracketParameters @0x80bedc1e
	virtual CCamera::CCameraAdvancedSettings::TBracketParameter BracketParameter() const = 0;  // 43: CCamera::CCameraAdvancedSettings::BracketParameter @0x80bedc28
	virtual void SetBracketParameter(CCamera::CCameraAdvancedSettings::TBracketParameter aBracketParameter) = 0;  // 44: CCamera::CCameraAdvancedSettings::SetBracketParameter @0x80bedc32
	virtual TInt SupportedBracketSteps() const = 0;  // 45: CCamera::CCameraAdvancedSettings::SupportedBracketSteps @0x80bedc3c
	virtual CCamera::CCameraAdvancedSettings::TBracketStep BracketStep() const = 0;  // 46: CCamera::CCameraAdvancedSettings::BracketStep @0x80bedc46
	virtual void SetBracketStep(CCamera::CCameraAdvancedSettings::TBracketStep aBracketStep) = 0;  // 47: CCamera::CCameraAdvancedSettings::SetBracketStep @0x80bedc50
	virtual void GetBracketMerge(TInt& aStartIndex, TInt& aFrames) const = 0;  // 48: CCamera::CCameraAdvancedSettings::GetBracketMerge @0x80bedc5a
	virtual void SetBracketMerge(TInt aStartIndex, TInt aFrames) = 0;  // 49: CCamera::CCameraAdvancedSettings::SetBracketMerge @0x80bedc64
	virtual TInt SupportedFlashModes() const = 0;  // 50: CCamera::CCameraAdvancedSettings::SupportedFlashModes @0x80bedc6e (wrapper adds work around the call)
	virtual CCamera::TFlash FlashMode() const = 0;  // 51: CCamera::CCameraAdvancedSettings::FlashMode @0x80bedc90 (wrapper adds work around the call)
	virtual void SetFlashMode(CCamera::TFlash aMode) = 0;  // 52: CCamera::CCameraAdvancedSettings::SetFlashMode @0x80bedcb4
	virtual TBool RedEyeReduceOn() const = 0;  // 53: CCamera::CCameraAdvancedSettings::RedEyeReduceOn @0x80bedcbe
	virtual void SetRedEyeReduceOn(TBool aState) = 0;  // 54: CCamera::CCameraAdvancedSettings::SetRedEyeReduceOn @0x80bedcc8
	virtual void GetFlashCompensationStepsL(RArray<TInt>& aFlashCompensationSteps, TValueInfo& aInfo) const = 0;  // 55: CCamera::CCameraAdvancedSettings::GetFlashCompensationStepsL @0x80bedcd2
	virtual TInt FlashCompensationStep() const = 0;  // 56: CCamera::CCameraAdvancedSettings::FlashCompensationStep @0x80bedcdc
	virtual TInt GetFlashCompensationStep(TInt& aFlashCompensationStep) const = 0;  // 57: CCamera::CCameraAdvancedSettings::GetFlashCompensationStep @0x80bedce6
	virtual void SetFlashCompensationStep(TInt aFlashCompensationStep) = 0;  // 58: CCamera::CCameraAdvancedSettings::SetFlashCompensationStep @0x80bedcf0
	virtual void GetFlashCompensationRangeInSteps(TInt& aNegativeCompensation, TInt& aPositiveCompensation) const = 0;  // 59: CCamera::CCameraAdvancedSettings::GetFlashCompensationRangeInSteps @0x80bedcfa
	virtual TInt FlashCompensation() const = 0;  // 60: CCamera::CCameraAdvancedSettings::FlashCompensation @0x80bedd04
	virtual TInt GetFlashCompensation(TInt& aFlashCompensation) const = 0;  // 61: CCamera::CCameraAdvancedSettings::GetFlashCompensation @0x80bedd0e
	virtual void SetFlashCompensation(TInt aFlashCompensationInSteps) = 0;  // 62: CCamera::CCameraAdvancedSettings::SetFlashCompensation @0x80bedd18
	virtual TBool IsExternalFlashPresent() const = 0;  // 63: CCamera::CCameraAdvancedSettings::IsExternalFlashPresent @0x80bedd22
	virtual void GetManualFlashPowerLevelsL(RArray<TInt>& aManualFlashPowerLevels, TValueInfo& aInfo) const = 0;  // 64: CCamera::CCameraAdvancedSettings::GetManualFlashPowerLevelsL @0x80bedd2c
	virtual TInt ManualFlashPowerLevel() const = 0;  // 65: CCamera::CCameraAdvancedSettings::ManualFlashPowerLevel @0x80bedd38
	virtual void SetManualFlashPowerLevel(TInt aManualFlashPowerLevel) = 0;  // 66: CCamera::CCameraAdvancedSettings::SetManualFlashPowerLevel @0x80bedd44
	virtual TInt SupportedExposureModes() const = 0;  // 67: CCamera::CCameraAdvancedSettings::SupportedExposureModes @0x80bedd50
	virtual CCamera::TExposure ExposureMode() const = 0;  // 68: CCamera::CCameraAdvancedSettings::ExposureMode @0x80bedd5c
	virtual void SetExposureMode(CCamera::TExposure aExposureMode) = 0;  // 69: CCamera::CCameraAdvancedSettings::SetExposureMode @0x80bedd68
	virtual void GetExposureCompensationStepsL(RArray<TInt>& aExposureCompensationSteps, TValueInfo& aInfo) const = 0;  // 70: CCamera::CCameraAdvancedSettings::GetExposureCompensationStepsL @0x80bedd74
	virtual TInt ExposureCompensationStep() const = 0;  // 71: CCamera::CCameraAdvancedSettings::ExposureCompensationStep @0x80bedd80
	virtual TInt GetExposureCompensationStep(TInt& aExposureCompensationStep) const = 0;  // 72: CCamera::CCameraAdvancedSettings::GetExposureCompensationStep @0x80bedd8c
	virtual void SetExposureCompensationStep(TInt aExposureCompensationStep) = 0;  // 73: CCamera::CCameraAdvancedSettings::SetExposureCompensationStep @0x80bedd98
	virtual void GetExposureCompensationRangeInSteps(TInt& aNegativeCompensation, TInt& aPositiveCompensation) const = 0;  // 74: CCamera::CCameraAdvancedSettings::GetExposureCompensationRangeInSteps @0x80bedda4
	virtual TInt ExposureCompensation() const = 0;  // 75: CCamera::CCameraAdvancedSettings::ExposureCompensation @0x80beddb0
	virtual TInt GetExposureCompensation(TInt& aExposureCompensation) const = 0;  // 76: CCamera::CCameraAdvancedSettings::GetExposureCompensation @0x80beddc4
	virtual void SetExposureCompensation(TInt aExposureCompensationInSteps) = 0;  // 77: CCamera::CCameraAdvancedSettings::SetExposureCompensation @0x80beddd0
	virtual TInt SupportedWhiteBalanceModes() const = 0;  // 78: CCamera::CCameraAdvancedSettings::SupportedWhiteBalanceModes @0x80bedddc (wrapper adds work around the call)
	virtual CCamera::TWhiteBalance WhiteBalanceMode() const = 0;  // 79: CCamera::CCameraAdvancedSettings::WhiteBalanceMode @0x80bede00 (wrapper adds work around the call)
	virtual void SetWhiteBalanceMode(CCamera::TWhiteBalance aWhiteBalanceMode) = 0;  // 80: CCamera::CCameraAdvancedSettings::SetWhiteBalanceMode @0x80bede28
	virtual TBool ApertureExposureLockOn() const = 0;  // 81: CCamera::CCameraAdvancedSettings::ApertureExposureLockOn @0x80bede34
	virtual void SetApertureExposureLockOn(TBool aAELock) = 0;  // 82: CCamera::CCameraAdvancedSettings::SetApertureExposureLockOn @0x80bede40
	virtual TBool ShootClickOn() const = 0;  // 83: CCamera::CCameraAdvancedSettings::ShootClickOn @0x80bede4c
	virtual void SetShootClickOn(TBool aShootClickOn) = 0;  // 84: CCamera::CCameraAdvancedSettings::SetShootClickOn @0x80bede58
	virtual void GetTimerIntervalsL(RArray<TInt>& aTimerIntervals, TValueInfo& aInfo) const = 0;  // 85: CCamera::CCameraAdvancedSettings::GetTimerIntervalsL @0x80bede64
	virtual TInt TimerInterval() const = 0;  // 86: CCamera::CCameraAdvancedSettings::TimerInterval @0x80bede70
	virtual void SetTimerInterval(TInt aTimerInterval) = 0;  // 87: CCamera::CCameraAdvancedSettings::SetTimerInterval @0x80bede7c
	virtual void GetTimeLapsePeriodRange(TTime& aTimeLapseMin, TTime& aTimeLapseMax) const = 0;  // 88: CCamera::CCameraAdvancedSettings::GetTimeLapsePeriodRange @0x80bede88
	virtual void GetTimeLapse(TTime& aStart, TTime& aEnd, TTime& aInterval) const = 0;  // 89: CCamera::CCameraAdvancedSettings::GetTimeLapse @0x80bede94 (wrapper adds work around the call)
	virtual void SetTimeLapse(const TTime& aStart, const TTime& aEnd, const TTime& aInterval) = 0;  // 90: CCamera::CCameraAdvancedSettings::SetTimeLapse @0x80bedea6 (wrapper adds work around the call)
	virtual CCamera::CCameraAdvancedSettings::TPictureOrientation PictureOrientation() const = 0;  // 91: CCamera::CCameraAdvancedSettings::PictureOrientation @0x80bedeb8
	virtual void SetPictureOrientation(CCamera::CCameraAdvancedSettings::TPictureOrientation aOrientation) = 0;  // 92: CCamera::CCameraAdvancedSettings::SetPictureOrientation @0x80bedec4
	virtual TInt SupportedPixelAspectRatios() const = 0;  // 93: CCamera::CCameraAdvancedSettings::SupportedPixelAspectRatios @0x80beded0 (wrapper adds work around the call)
	virtual CCamera::CCameraAdvancedSettings::TPixelAspectRatio PixelAspectRatio() const = 0;  // 94: CCamera::CCameraAdvancedSettings::PixelAspectRatio @0x80bedef4 (wrapper adds work around the call)
	virtual void SetPixelAspectRatio(CCamera::CCameraAdvancedSettings::TPixelAspectRatio aPixelAspectRatio) = 0;  // 95: CCamera::CCameraAdvancedSettings::SetPixelAspectRatio @0x80bedf18
	virtual TInt SupportedYuvRanges() const = 0;  // 96: CCamera::CCameraAdvancedSettings::SupportedYuvRanges @0x80bedf24
	virtual CCamera::CCameraAdvancedSettings::TYuvRange YuvRange() const = 0;  // 97: CCamera::CCameraAdvancedSettings::YuvRange @0x80bedf30
	virtual void SetYuvRange(CCamera::CCameraAdvancedSettings::TYuvRange aYuvRange) = 0;  // 98: CCamera::CCameraAdvancedSettings::SetYuvRange @0x80bedf3c
	virtual TInt BurstImages() const = 0;  // 99: CCamera::CCameraAdvancedSettings::BurstImages @0x80bedf48
	virtual void SetBurstImages(TInt aImages) = 0;  // 100: CCamera::CCameraAdvancedSettings::SetBurstImages @0x80bedf54
	virtual void GetOpticalZoomStepsL(RArray<TInt>& aOpticalZoomSteps, TValueInfo& aInfo) const = 0;  // 101: CCamera::CCameraAdvancedSettings::GetOpticalZoomStepsL @0x80bedf60
	virtual TInt OpticalZoom() const = 0;  // 102: CCamera::CCameraAdvancedSettings::OpticalZoom @0x80bedf6c
	virtual void SetOpticalZoom(TInt aOpticalZoom) = 0;  // 103: CCamera::CCameraAdvancedSettings::SetOpticalZoom @0x80bedf78
	virtual void GetDigitalZoomStepsL(RArray<TInt>& aDigitalZoomSteps, TValueInfo& aInfo) const = 0;  // 104: CCamera::CCameraAdvancedSettings::GetDigitalZoomStepsL @0x80bedf84
	virtual TInt DigitalZoom() const = 0;  // 105: CCamera::CCameraAdvancedSettings::DigitalZoom @0x80bedf90
	virtual void SetDigitalZoom(TInt aDigitalZoom) = 0;  // 106: CCamera::CCameraAdvancedSettings::SetDigitalZoom @0x80bedf9c
	virtual TBool ExposureLockOn() const = 0;  // 107: CCamera::CCameraAdvancedSettings::ExposureLockOn @0x80bedfa8
	virtual void SetExposureLockOn(TBool aState) = 0;  // 108: CCamera::CCameraAdvancedSettings::SetExposureLockOn @0x80bedfb4
	virtual TBool AutoFocusLockOn() const = 0;  // 109: CCamera::CCameraAdvancedSettings::AutoFocusLockOn @0x80bedfc0
	virtual void SetAutoFocusLockOn(TBool aState) = 0;  // 110: CCamera::CCameraAdvancedSettings::SetAutoFocusLockOn @0x80bedfcc
	virtual void GetSupportedSettingsL(RArray<TUid>& aSettings) const = 0;  // 111: CCamera::CCameraAdvancedSettings::GetSupportedSettingsL @0x80bedfd8 (wrapper adds work around the call)
	virtual void GetActiveSettingsL(RArray<TUid>& aActiveSettings) const = 0;  // 112: CCamera::CCameraAdvancedSettings::GetActiveSettingsL @0x80bee022 (wrapper adds work around the call)
	virtual void GetDisabledSettingsL(RArray<TUid>& aDisabledSettings) const = 0;  // 113: CCamera::CCameraAdvancedSettings::GetDisabledSettingsL @0x80bee06c (wrapper adds work around the call)
	virtual TBool AutomaticSizeSelectionChangeOn() const = 0;  // 114: CCamera::CCameraAdvancedSettings::AutomaticSizeSelectionChangeOn @0x80bee0b6
	virtual void SetAutomaticSizeSelectionChangeOn(TBool aSetOn) = 0;  // 115: CCamera::CCameraAdvancedSettings::SetAutomaticSizeSelectionChangeOn @0x80bee0c2
	virtual void GetSupportedContinuousAutoFocusTimeoutsL(RArray<TInt>& aTimeouts, TValueInfo& aInfo) const = 0;  // 116: CCamera::CCameraAdvancedSettings::GetSupportedContinuousAutoFocusTimeoutsL @0x80bee0ce
	virtual TInt ContinuousAutoFocusTimeout() const = 0;  // 117: CCamera::CCameraAdvancedSettings::ContinuousAutoFocusTimeout @0x80bee0da
	virtual void SetContinuousAutoFocusTimeout(TInt aTimeout) = 0;  // 118: CCamera::CCameraAdvancedSettings::SetContinuousAutoFocusTimeout @0x80bee0e6
	virtual TInt SupportedStabilizationEffects() const = 0;  // 119: CCamera::CCameraAdvancedSettings::SupportedStabilizationEffects @0x80bee0f2
	virtual CCamera::CCameraAdvancedSettings::TStabilizationEffect StabilizationEffect() const = 0;  // 120: CCamera::CCameraAdvancedSettings::StabilizationEffect @0x80bee0fe
	virtual void SetStabilizationEffect(CCamera::CCameraAdvancedSettings::TStabilizationEffect aEffect) = 0;  // 121: CCamera::CCameraAdvancedSettings::SetStabilizationEffect @0x80bee10a
	virtual TInt SupportedStabilizationComplexityValues() const = 0;  // 122: CCamera::CCameraAdvancedSettings::SupportedStabilizationComplexityValues @0x80bee116
	virtual CCamera::CCameraAdvancedSettings::TStabilizationAlgorithmComplexity StabilizationComplexity() const = 0;  // 123: CCamera::CCameraAdvancedSettings::StabilizationComplexity @0x80bee122
	virtual void SetStabilizationComplexity(CCamera::CCameraAdvancedSettings::TStabilizationAlgorithmComplexity aComplexity) = 0;  // 124: CCamera::CCameraAdvancedSettings::SetStabilizationComplexity @0x80bee12e
	virtual CCamera::CCameraAdvancedSettings::TWBUnits SupportedWBUnits() const = 0;  // 125: CCamera::CCameraAdvancedSettings::SupportedWBUnits @0x80bee13a
	virtual void GetWBRgbValue(TRgb& aValue) const = 0;  // 126: CCamera::CCameraAdvancedSettings::GetWBRgbValue @0x80bee146
	virtual void SetWBRgbValue(const TRgb& aValue) = 0;  // 127: CCamera::CCameraAdvancedSettings::SetWBRgbValue @0x80bee152
	virtual void GetWBSupportedColorTemperaturesL(RArray<TInt>& aWBColorTemperatures, TValueInfo& aInfo) const = 0;  // 128: CCamera::CCameraAdvancedSettings::GetWBSupportedColorTemperaturesL @0x80bee15e (wrapper adds work around the call)
	virtual TInt WBColorTemperature() const = 0;  // 129: CCamera::CCameraAdvancedSettings::WBColorTemperature @0x80bee16c (wrapper adds work around the call)
	virtual void SetWBColorTemperature(TInt aWBColorTemperature) = 0;  // 130: CCamera::CCameraAdvancedSettings::SetWBColorTemperature @0x80bee17a (wrapper adds work around the call)
	};

// 0x102737D6, 3 slots. NULL -> IsFlashReady returns KErrNotSupported, GetCurrentFocusModeStepsL leaves -5.
// RECOVERED DECLARATION: ECamAdvSettings.dll ConstructL @0x80bed9d0 (+0x0C), wrappers @0x80bee1e0, @0x80bee1f6
class MCameraAdvancedSettings2
	{
public:
	virtual void Release() = 0;  // 0: called by CCameraAdvancedSettings destructor @0x80bee188
	virtual TInt IsFlashReady(TBool& aReady) const = 0;  // 1: CCamera::CCameraAdvancedSettings::IsFlashReady @0x80bee1e0 (wrapper adds work around the call)
	virtual void GetCurrentFocusModeStepsL(RArray<TInt>& aFocusModeSteps, TValueInfo& aInfo) const = 0;  // 2: CCamera::CCameraAdvancedSettings::GetCurrentFocusModeStepsL @0x80bee1f6 (wrapper adds work around the call)
	};

// 0x102825FA, 14 slots. NULL -> every wrapper leaves KErrNotSupported (checked @0x80bee21e, same shape in all).
// RECOVERED DECLARATION: ECamAdvSettings.dll ConstructL @0x80bed9d0 (+0x10), wrappers @0x80bee21e..0x80bee3b2
class MCameraAdvancedSettings3
	{
public:
	virtual void Release() = 0;  // 0: called by CCameraAdvancedSettings destructor @0x80bee188
	virtual void GetSupportedISORateTypeL(TInt& aSupportedISORateTypes) const = 0;  // 1: CCamera::CCameraAdvancedSettings::GetSupportedISORateTypeL @0x80bee21e (wrapper adds work around the call)
	virtual void SetISORateL(CCamera::CCameraAdvancedSettings::TISORateType aISORateType, TInt aParam) = 0;  // 2: CCamera::CCameraAdvancedSettings::SetISORateL @0x80bee238 (wrapper adds work around the call)
	virtual void GetISORateL(CCamera::CCameraAdvancedSettings::TISORateType& aISORateType, TInt& aParam, TInt& aISORate) const = 0;  // 3: CCamera::CCameraAdvancedSettings::GetISORateL @0x80bee252 (wrapper adds work around the call)
	virtual void SetReferenceScreenL(CWsScreenDevice& aScreenDevice) = 0;  // 4: CCamera::CCameraAdvancedSettings::SetReferenceScreenL @0x80bee26c (wrapper adds work around the call)
	virtual void GetDigitalZoomStepsForStillL(RArray<TInt>& aDigitalZoomSteps, TValueInfo& aInfo, TInt aSizeIndex, CCamera::TFormat aFormat, TBool& aIsInfluencePossible) const = 0;  // 5: CCamera::CCameraAdvancedSettings::GetDigitalZoomStepsForStillL @0x80bee286 (wrapper adds work around the call)
	virtual void GetDigitalZoomStepsForVideoL(RArray<TInt>& aDigitalZoomSteps, TValueInfo& aInfo, TInt aFrameRateIndex, TInt aSizeIndex, CCamera::TFormat aFormat, TBool& aIsInfluencePossible, CCamera::TExposure aExposure) const = 0;  // 6: CCamera::CCameraAdvancedSettings::GetDigitalZoomStepsForVideoL @0x80bee2b0 (wrapper adds work around the call)
	virtual void GetPreCaptureWarningSupportedL(CCamera::CCameraAdvancedSettings::TCameraMode aCameraMode, TInt& aPreCaptureWarningSupported) const = 0;  // 7: CCamera::CCameraAdvancedSettings::GetPreCaptureWarningSupportedL @0x80bee2e6 (wrapper adds work around the call)
	virtual void SubscribeToPreCaptureWarningL(TInt aPreCaptureWarning) = 0;  // 8: CCamera::CCameraAdvancedSettings::SubscribeToPreCaptureWarningL @0x80bee318 (wrapper adds work around the call)
	virtual void UnSubscribePreCaptureWarningL() = 0;  // 9: CCamera::CCameraAdvancedSettings::UnSubscribePreCaptureWarningL @0x80bee332 (wrapper adds work around the call)
	virtual void GetPreCaptureWarningL(TInt& aPreCaptureWarning) const = 0;  // 10: CCamera::CCameraAdvancedSettings::GetPreCaptureWarningL @0x80bee34c (wrapper adds work around the call)
	virtual void GetSupportedAFAssistantLightL(TInt& aSupportedAFAssistantLight) const = 0;  // 11: CCamera::CCameraAdvancedSettings::GetSupportedAFAssistantLightL @0x80bee37e (wrapper adds work around the call)
	virtual void GetAFAssistantLightL(CCamera::CCameraAdvancedSettings::TAFAssistantLight& aAFAssistantLight) const = 0;  // 12: CCamera::CCameraAdvancedSettings::GetAFAssistantLightL @0x80bee398 (wrapper adds work around the call)
	virtual void SetAFAssistantLightL(CCamera::CCameraAdvancedSettings::TAFAssistantLight aAFAssistantLight) = 0;  // 13: CCamera::CCameraAdvancedSettings::SetAFAssistantLightL @0x80bee3b2 (wrapper adds work around the call)
	};

// 0x10283221, 10 slots. NULL -> leave KErrNotSupported. camext answers NULL for it.
// RECOVERED DECLARATION: ECamAdvSettings.dll ConstructL @0x80bed9d0 (+0x14), wrappers @0x80bee3cc..0x80bee512
class MCameraAdvancedSettings4
	{
public:
	virtual void Release() = 0;  // 0: called by CCameraAdvancedSettings destructor @0x80bee188
	virtual void GetSupportedContinuousZoomTypeL(TUint& aSupportedContinuousZoomType) const = 0;  // 1: CCamera::CCameraAdvancedSettings::GetSupportedContinuousZoomTypeL @0x80bee3cc (wrapper adds work around the call)
	virtual void GetFocalLengthInfoL(TInt& aMinFocalLength, TInt& aCurrentFocalLength, TInt& aMaxFocalLength) const = 0;  // 2: CCamera::CCameraAdvancedSettings::GetFocalLengthInfoL @0x80bee3e6 (wrapper adds work around the call)
	virtual void GetNumOperationPreferenceL(TUint& aNumOperationPreferenceSupported) const = 0;  // 3: CCamera::CCameraAdvancedSettings::GetNumOperationPreferenceL @0x80bee400 (wrapper adds work around the call)
	virtual void EnumerateOperationPreferenceL(TUint aOperationPreferenceIndex, CCamera::CCameraAdvancedSettings::TPerformanceLevel& aSpeedLevel, CCamera::CCameraAdvancedSettings::TPerformanceLevel& aQualityLevel, CCamera::CCameraAdvancedSettings::TPerformanceLevel& aLowMemoryConsumptionLevel, CCamera::CCameraAdvancedSettings::TPerformanceLevel& aLowPowerConsumptionLevel) const = 0;  // 4: CCamera::CCameraAdvancedSettings::EnumerateOperationPreferenceL @0x80bee41a (wrapper adds work around the call)
	virtual void SetOperationPreferenceL(TUint aOperationPreferenceIndex) = 0;  // 5: CCamera::CCameraAdvancedSettings::SetOperationPreferenceL @0x80bee444 (wrapper adds work around the call)
	virtual void GetOperationPreferenceL(TInt& aOperationPreferenceIndex) const = 0;  // 6: CCamera::CCameraAdvancedSettings::GetOperationPreferenceL @0x80bee45e (wrapper adds work around the call)
	virtual void GetSupportedEventsL(RArray<TUid>& aSupportedEvents) const = 0;  // 7: CCamera::CCameraAdvancedSettings::GetSupportedEventsL @0x80bee478 (wrapper adds work around the call)
	virtual void GetIndirectFeatureChangesL(TUid aRequestedSetting, RArray<TUid>& aIndirectFeatureChanges) const = 0;  // 8: CCamera::CCameraAdvancedSettings::GetIndirectFeatureChangesL @0x80bee492 (wrapper adds work around the call)
	virtual void CreateContinuousZoomImplFactoryL(MImplementationFactory*& aFactory) const = 0;  // 9: CCamera::CCameraAdvancedSettings::CreateContinuousZoomL @0x80bee512 calls it with &local, builds the zoom object from the factory, then calls factory slot 0 (release) [verified]; name from EPL [inferred]
	};

// 0x2003E147 (Nokia, not in SDK v1.0), 4 slots (camext item "CAdvSettingsCustomInterface5", main camera only).
// Reached by 808-only exports ord432..434 (wrapper loads +0x18; NULL -> leave -5 [inferred: same 12-instruction
// shape as the AdvancedSettings3 wrappers]). cxengine calls ord432/434 inside TRAPs (@0x00015cc0, @0x000156c4).
// Names are ours: what the setting is is a [doubt] (exposure path in cxengine).
// RECOVERED DECLARATION: ECamAdvSettings.dll ConstructL @0x80bed9d0 (+0x18), ords 432..434 @0x80bee55e..0x80bee592
class MCameraAdvancedSettings5
	{
public:
	virtual void Release() = 0;  // 0: called by CCameraAdvancedSettings destructor @0x80bee188
	virtual void GetValueL(TInt& aValue) const = 0;  // 1: ord434 @0x80bee55e; cxengine passes &local (out, 0-initialised) [inferred: getter]
	virtual void Slot2L(TAny* aArg) = 0;             // 2: ord433 @0x80bee578; no caller in cxengine; arguments [doubt]
	virtual void SetValueL(TInt aValue) = 0;         // 3: ord432 @0x80bee592; cxengine passes an int from a QVariant [inferred: setter]
	};

// ===== ECamAdvSettings.dll: CCamera::CCameraPresets (0x10 bytes: vptr, +4 CCamera*, +8, +0xC) =====
// ConstructL @0x80bee718. Not asked by cxengine; camext answers neither uid, so CCameraPresets::NewL leaves -5.

// 0x1020E76C, 6 slots
// RECOVERED DECLARATION: ECamAdvSettings.dll CCameraPresets::ConstructL @0x80bee718 (+0x08), wrappers @0x80bee7b2..0x80bee81a
class MCameraPresets
	{
public:
	virtual void Release() = 0;  // 0: called by CCameraPresets destructor @0x80bee838
	virtual void GetSupportedPresetsL(RArray<TUid>& aPresets) const = 0;  // 1: CCamera::CCameraPresets::GetSupportedPresetsL @0x80bee7b2 (wrapper adds work around the call)
	virtual void SetPreset(TUid aPreset) = 0;  // 2: CCamera::CCameraPresets::SetPreset @0x80bee7ce
	virtual TUid Preset() const = 0;  // 3: CCamera::CCameraPresets::Preset @0x80bee7d6 (wrapper adds work around the call)
	virtual void GetAffectedSettingsL(RArray<TUid>& aSettings) const = 0;  // 4: CCamera::CCameraPresets::GetAffectedSettingsL @0x80bee7fc (wrapper adds work around the call)
	virtual void GetAssociatedSettingsL(TUid aPreset, RArray<TUid>& aSettings) const = 0;  // 5: CCamera::CCameraPresets::GetAssociatedSettingsL @0x80bee81a (wrapper adds work around the call)
	};

// 0x10283220, 6 slots; NULL -> leave -5
// RECOVERED DECLARATION: ECamAdvSettings.dll CCameraPresets::ConstructL @0x80bee718 (+0x0C), wrappers @0x80bee86c..0x80bee8e8
class MCameraPresets2
	{
public:
	virtual void Release() = 0;  // 0: called by CCameraPresets destructor @0x80bee838
	virtual void GetRangeRestrictedSettingsL(RArray<TUid>& aRangeRestrictedSettings) const = 0;  // 1: CCamera::CCameraPresets::GetRangeRestrictedSettingsL @0x80bee86c (wrapper adds work around the call)
	virtual void GetFeatureRestrictedSettingsL(RArray<TUid>& aFeatureRestrictedSettings) const = 0;  // 2: CCamera::CCameraPresets::GetFeatureRestrictedSettingsL @0x80bee886 (wrapper adds work around the call)
	virtual void IsPresetUnlockSupportedL(TBool& aUnlockSupported) const = 0;  // 3: CCamera::CCameraPresets::IsPresetUnlockSupportedL @0x80bee8b4 (wrapper adds work around the call)
	virtual void LockPresetL() = 0;  // 4: CCamera::CCameraPresets::LockPresetL @0x80bee8ce (wrapper adds work around the call)
	virtual void UnlockPresetL() = 0;  // 5: CCamera::CCameraPresets::UnlockPresetL @0x80bee8e8 (wrapper adds work around the call)
	};

// ===== ECamAdvSettings.dll: CCamera::CCameraImageProcessing (vptr, +4 CCamera*, +8, +0xC, +0x10) =====
// ConstructL @0x80bef134 (CustomInterface form); ConstructL(MImplementationFactory&) @0x80bef1a4 asks the same three
// uids through the factory (factory slot 1) and leaves on any error.

// 0x1020E76E, 11 slots (camext item has 11)
// RECOVERED DECLARATION: ECamAdvSettings.dll CCameraImageProcessing::ConstructL @0x80bef134 (+0x08), wrappers @0x80bef23e..0x80bef3d6
class MCameraImageProcessing
	{
public:
	virtual void Release() = 0;  // 0: called by CCameraImageProcessing destructor @0x80bef3de
	virtual void GetSupportedTransformationsL(RArray<TUid>& aTransformations) const = 0;  // 1: CCamera::CCameraImageProcessing::GetSupportedTransformationsL @0x80bef23e (wrapper adds work around the call)
	virtual void GetActiveTransformationsL(RArray<TUid>& aTransformations) const = 0;  // 2: CCamera::CCameraImageProcessing::GetActiveTransformationsL @0x80bef284 (wrapper adds work around the call)
	virtual void GetTransformationSupportedValuesL(TUid aTransformation, RArray<TInt>& aValues, TValueInfo& aInfo) const = 0;  // 3: CCamera::CCameraImageProcessing::GetTransformationSupportedValuesL @0x80bef2ca (wrapper adds work around the call)
	virtual TInt TransformationValue(TUid aTransformation) const = 0;  // 4: CCamera::CCameraImageProcessing::TransformationValue @0x80bef30e (wrapper adds work around the call)
	virtual TInt GetTransformationValue(TUid aTransformation, TInt& aTransformationValue) const = 0;  // 5: CCamera::CCameraImageProcessing::GetTransformationValue @0x80bef340 (wrapper adds work around the call)
	virtual void SetTransformationValue(TUid aTransformation, TInt aValue) = 0;  // 6: CCamera::CCameraImageProcessing::SetTransformationValue @0x80bef378
	virtual void GetActiveTransformSequenceL(RArray<TUid>& aTransformSequence) const = 0;  // 7: CCamera::CCameraImageProcessing::GetActiveTransformSequenceL @0x80bef380 (wrapper adds work around the call)
	virtual void SetActiveTransformSequenceL(RArray<TUid>& aTransformSequence) = 0;  // 8: CCamera::CCameraImageProcessing::SetActiveTransformSequenceL @0x80bef3c6
	virtual void SetSourceRect(const TRect& aRect) = 0;  // 9: CCamera::CCameraImageProcessing::SetSourceRect @0x80bef3ce
	virtual void GetSourceRect(TRect& aRect) const = 0;  // 10: CCamera::CCameraImageProcessing::GetSourceRect @0x80bef3d6
	};

// 0x10282627, 15 slots; NULL -> leave -5
// RECOVERED DECLARATION: ECamAdvSettings.dll CCameraImageProcessing::ConstructL @0x80bef134 (+0x0C), wrappers @0x80bef41e..0x80bef582
class MCameraImageProcessing2
	{
public:
	virtual void Release() = 0;  // 0: called by CCameraImageProcessing destructor @0x80bef3de
	virtual void GetConcurrentColorSwappingsSupportedL(TInt& aConcurrentColorSwappingSupported) const = 0;  // 1: CCamera::CCameraImageProcessing::GetConcurrentColorSwappingsSupportedL @0x80bef41e (wrapper adds work around the call)
	virtual void GetColorSwapCapabilitiesL(TInt aIndex, CCamera::CCameraImageProcessing::TColorOperationCapabilities& aColorSwapCapabilities) const = 0;  // 2: CCamera::CCameraImageProcessing::GetColorSwapCapabilitiesL @0x80bef438 (wrapper adds work around the call)
	virtual void SetColorSwapEntryL(TInt aIndex, const CCamera::CCameraImageProcessing::TColorOperationEntry& aColorSwapParameters) = 0;  // 3: CCamera::CCameraImageProcessing::SetColorSwapEntryL @0x80bef452 (wrapper adds work around the call)
	virtual void RemoveColorSwapEntryL(TInt aIndex) = 0;  // 4: CCamera::CCameraImageProcessing::RemoveColorSwapEntryL @0x80bef46c (wrapper adds work around the call)
	virtual void GetColorSwapEntryL(TInt aIndex, CCamera::CCameraImageProcessing::TColorOperationEntry& aColorSwapParameters) const = 0;  // 5: CCamera::CCameraImageProcessing::GetColorSwapEntryL @0x80bef486 (wrapper adds work around the call)
	virtual void StartColorSwappingL() = 0;  // 6: CCamera::CCameraImageProcessing::StartColorSwappingL @0x80bef4a0 (wrapper adds work around the call)
	virtual void CancelColorSwappingL() = 0;  // 7: CCamera::CCameraImageProcessing::CancelColorSwappingL @0x80bef4ba (wrapper adds work around the call)
	virtual void GetConcurrentColorAccentSupportedL(TInt& aConcurrentColorAccentSupported) const = 0;  // 8: CCamera::CCameraImageProcessing::GetConcurrentColorAccentSupportedL @0x80bef4d4 (wrapper adds work around the call)
	virtual void GetColorAccentCapabilitiesL(TInt aIndex, CCamera::CCameraImageProcessing::TColorOperationCapabilities& aColorAccentCapabilities) const = 0;  // 9: CCamera::CCameraImageProcessing::GetColorAccentCapabilitiesL @0x80bef4ee (wrapper adds work around the call)
	virtual void SetColorAccentEntryL(TInt aIndex, const CCamera::CCameraImageProcessing::TColorOperationEntry& aColorAccentParameters) = 0;  // 10: CCamera::CCameraImageProcessing::SetColorAccentEntryL @0x80bef508 (wrapper adds work around the call)
	virtual void RemoveColorAccentEntryL(TInt aIndex) = 0;  // 11: CCamera::CCameraImageProcessing::RemoveColorAccentEntryL @0x80bef534 (wrapper adds work around the call)
	virtual void GetColorAccentEntryL(TInt aIndex, CCamera::CCameraImageProcessing::TColorOperationEntry& aColorAccentParameters) const = 0;  // 12: CCamera::CCameraImageProcessing::GetColorAccentEntryL @0x80bef54e (wrapper adds work around the call)
	virtual void StartColorAccentL() = 0;  // 13: CCamera::CCameraImageProcessing::StartColorAccentL @0x80bef568 (wrapper adds work around the call)
	virtual void CancelColorAccentL() = 0;  // 14: CCamera::CCameraImageProcessing::CancelColorAccentL @0x80bef582 (wrapper adds work around the call)
	};

// 0x10283222, 4 slots; NULL -> leave -5
// RECOVERED DECLARATION: ECamAdvSettings.dll CCameraImageProcessing::ConstructL @0x80bef134 (+0x10), wrappers @0x80bef59c..0x80bef5e0
class MCameraImageProcessing3
	{
public:
	virtual void Release() = 0;  // 0: called by CCameraImageProcessing destructor @0x80bef3de
	virtual void GetSupportedRelativeOrientationOptionsL(CCamera::CCameraImageProcessing::TOrientationReference aOrientationReference, TUint& aSupportedRelativeRotation, TUint& aSupportedRelativeMirroring, TUint& aSupportedRelativeFlipping) const = 0;  // 1: CCamera::CCameraImageProcessing::GetSupportedRelativeOrientationOptionsL @0x80bef59c (wrapper adds work around the call)
	virtual void GetCurrentRelativeOrientationOptionsL(CCamera::CCameraImageProcessing::TOrientationReference& aOrientationReference, CCamera::CCameraImageProcessing::TRelativeRotation& aRelativeRotation, CCamera::CCameraImageProcessing::TRelativeMirror& aRelativeMirror, CCamera::CCameraImageProcessing::TRelativeFlipping& aRelativeFlipping) const = 0;  // 2: CCamera::CCameraImageProcessing::GetCurrentRelativeOrientationOptionsL @0x80bef5be (wrapper adds work around the call)
	virtual void SetRelativeOrientationOptionsL(CCamera::CCameraImageProcessing::TOrientationReference aOrientationReference, CCamera::CCameraImageProcessing::TRelativeRotation aRelativeRotation, CCamera::CCameraImageProcessing::TRelativeMirror aRelativeMirror, CCamera::CCameraImageProcessing::TRelativeFlipping aRelativeFlipping) = 0;  // 3: CCamera::CCameraImageProcessing::SetRelativeOrientationOptionsL @0x80bef5e0 (wrapper adds work around the call)
	};

// ===== ECamSnapshot.dll: CCamera::CCameraSnapshot (vptr, +4 CCamera*, +8, +0xC, +0x10) =====
// NewL (ord9) @0x80bf156a -> ConstructL @0x80bf1520. No SDK v1.0 header for this class: arguments of the
// TSnapshotParameters/TSnapshotState/TSnapshotVideoFrames kinds are given as raw words [inferred: ARM EABI passes
// enums as int and references as pointers]. Release is the LAST slot here (destructor ord12 @0x80bf164e calls +0x24).

// 0x102737AB, 10 slots (camext item has 10)
// RECOVERED DECLARATION: ECamSnapshot.dll ConstructL @0x80bf1520 (+0x08), ords 8,7,6,1,2,13,5,3,4 @0x80bf15ca..0x80bf1624
class MCameraSnapshot
	{
public:
	virtual TUint32 SupportedFormats() = 0;  // 0: CCameraSnapshot::SupportedFormats (ord8) @0x80bf15ca; bitfield of CCamera::TFormat [inferred]
	virtual void PrepareSnapshotL(CCamera::TFormat aFormat, const TPoint& aPosition, const TSize& aSize, const TRgb& aBgColor, TBool aMaintainAspectRatio) = 0;  // 1: ord7 @0x80bf15d2
	virtual void PrepareSnapshotL(CCamera::TFormat aFormat, const TSize& aSize, TBool aMaintainAspectRatio) = 0;  // 2: ord6 @0x80bf15ee (cxengine's call)
	virtual void SetBgColorL(const TRgb& aBgColor) = 0;  // 3: ord1 @0x80bf15fc
	virtual void SetPositionL(const TPoint& aPosition) = 0;  // 4: ord2 @0x80bf1604
	virtual TBool IsSnapshotActive() const = 0;  // 5: ord13 @0x80bf160c
	virtual void StartSnapshot() = 0;  // 6: ord5 @0x80bf1614
	virtual void StopSnapshot() = 0;  // 7: ord3 @0x80bf161c
	virtual MCameraBuffer& SnapshotDataL(RArray<TInt>& aFrameIndexOrder) = 0;  // 8: ord4 @0x80bf1624; return type [inferred: SDK documentation of SnapshotDataL]
	virtual void Release() = 0;  // 9: destructor ord12 @0x80bf164e
	};

// 0x10283226, 10 slots [inferred count: highest slot used is 9]. camext answers NULL; wrappers leave -5.
// RECOVERED DECLARATION: ECamSnapshot.dll ConstructL @0x80bf1520 (+0x0C), ords 32,18,23,24,27,25,16,17 @0x80bf158e..0x80bf172a
class MCameraSnapshot2
	{
public:
	virtual void Release() = 0;  // 0: destructor ord12 @0x80bf164e
	virtual void SetClientViewFinderId(TInt aId) = 0;  // 1: no wrapper call seen; name and argument from EPL [inferred]
	virtual void CreateHistogramImplFactoryL(MImplementationFactory*& aFactory) const = 0;  // 2: CreateHistogramHandleL (ord32) @0x80bf158e; then CCameraV2Histogram::CreateL(camera, factory), factory slot 0 (release)
	virtual void PrepareSnapshotL(const TAny* aSnapshotParameters) = 0;  // 3: ord18 @0x80bf168e (const TSnapshotParameters&)
	virtual void GetSnapshotParametersL(TAny* aSnapshotParameters) = 0;  // 4: ord23 @0x80bf16a8 (TSnapshotParameters&)
	virtual void SetSnapshotParametersL(const TAny* aSnapshotParameters) = 0;  // 5: ord24 @0x80bf16c2
	virtual void GetSnapshotStatusL(TInt& aSnapshotState) const = 0;  // 6: ord27 @0x80bf16dc (TSnapshotState&)
	virtual void SelectSnapshotVideoFramesL(TInt aSnapshotVideoFrames) = 0;  // 7: ord25 @0x80bf16f6 (TSnapshotVideoFrames)
	virtual void EnableSnapshotL() = 0;  // 8: ord16 @0x80bf1710
	virtual void DisableSnapshotL() = 0;  // 9: ord17 @0x80bf172a
	};

// 0x2003DF77 (Nokia), 2 slots (camext builds it with the snapshot item). Reached by ord34 @0x80bf162c (NULL ->
// leave -5); cxengine @0x000162ac calls ord34(snapshot, &buf38, &buf58) under a cleanup item. Meaning [doubt].
// RECOVERED DECLARATION: ECamSnapshot.dll ConstructL @0x80bf1520 (+0x10), ord34 @0x80bf162c
class MCameraSnapshotNokia
	{
public:
	virtual void Release() = 0;  // 0: destructor ord12 @0x80bf164e
	virtual void Slot1L(TAny* aArg1, TAny* aArg2) = 0;  // 1: ord34 @0x80bf162c, two stack-buffer pointers [inferred]
	};

// ===== ECamHistogram.dll: CCamera::CCameraHistogram (0xC bytes: vptr, +4 CCamera*, +8 impl) =====
// NewL (ord12) @0x80bf0b54 -> ConstructL @0x80bf0b28. THistogramType given as TInt (no SDK v1.0 header) [inferred].

// 0x102737A9, 12 slots (camext item has 12); Release is slot 6 (destructor ord15 @0x80bf0bf4)
// RECOVERED DECLARATION: ECamHistogram.dll ConstructL @0x80bf0b28 (+0x08), ords 7,6,9,4,3,5,8,11,10,2,1 @0x80bf0b78..0x80bf0bec
class MCameraHistogram
	{
public:
	virtual TUint32 SupportedHistograms() = 0;  // 0: ord7 @0x80bf0b78
	virtual TUint PrepareHistogramL(TInt aType) = 0;  // 1: ord6 @0x80bf0b80; returns a handle [inferred]
	virtual TUint PrepareDSAHistogramL(TInt aType, const TPoint& aPosition, const TSize& aSize, const TRgb& aColor) = 0;  // 2: ord9 @0x80bf0b88
	virtual void StartHistogramL(TUint aHandle) = 0;  // 3: ord4 @0x80bf0b9c
	virtual void StopHistogramL(TUint aHandle) = 0;  // 4: ord3 @0x80bf0ba4
	virtual void DestroyHistogramL(TUint aHandle) = 0;  // 5: ord5 @0x80bf0bac
	virtual void Release() = 0;  // 6: destructor ord15 @0x80bf0bf4
	virtual void GetActiveHistogramsL(RArray<TUint>& aActive) = 0;  // 7: ord8 @0x80bf0bb4
	virtual void UpdateDSAHistogramPropertiesL(TUint aHandle, const TPoint& aPosition, const TSize& aSize, const TRgb& aColor) = 0;  // 8: ord11 @0x80bf0bbc
	virtual void GetDSAHistogramPropertiesL(TUint aHandle, TPoint& aPosition, TSize& aSize, TRgb& aColor) = 0;  // 9: ord10 @0x80bf0bd0
	virtual MHistogramBuffer& HistogramDataL() = 0;  // 10: ord2 @0x80bf0be4
	virtual MHistogramBuffer& HistogramDataL(TUint aHandle) = 0;  // 11: ord1 @0x80bf0bec
	};

// CCameraV2Histogram (ord25 CreateL @0x80bf0cc6, factory form, leaves KErrExtensionNotSupported (-47) for
// CameraVersion 1): its interface comes from MCameraSnapshot2 slot 2's factory, never from CustomInterface, so
// it is not declared here. Slots seen: 0 release (destructor ord28), 2..10 = ords 30,34,20,21,24,33,19,18,29.

// ===== Nokia-private wrappers (no SDK names; exports by ordinal; each object 0xC bytes: vptr, +4 CCamera*, +8 impl;
// NewL = AllocZL(0xC), ctor, ConstructL @0x8098 = CustomInterface(uid), leave -5 on NULL). Slot names are ours. =====

// ecamusageorientation.dll: 0x20031E14, 7 slots. NewL = ord3 @0x80c4 (cxengine engine+0x34). Release slot 0
// (destructor ord5/6 @0x80e8).
// RECOVERED DECLARATION: ecamusageorientation.dll ConstructL @0x8098, exports @0x8110..0x8138
class MCameraUsageOrientationNokia
	{
public:
	virtual void Release() = 0;  // 0: destructor @0x80e8
	virtual TInt Slot1(TAny* a1, TAny* a2, TAny* a3) = 0;  // 1: ord9 @0x8110; arguments [doubt]
	virtual TInt SetUsageOrientation(TInt aValue) = 0;      // 2: ord1 @0x8118; cxengine @0x00014f2a passes 1, no TRAP [inferred: does not leave]
	virtual TInt Slot3(TAny* a1, TAny* a2, TAny* a3) = 0;  // 3: ord8 @0x8120 [doubt]
	virtual TInt Slot4(TAny* a1, TAny* a2, TAny* a3) = 0;  // 4: ord10 @0x8128 [doubt]
	virtual void Slot5L(TInt aValue) = 0;                   // 5: ord2 @0x8130; cxengine @0x00015758 passes 1 inside a TRAP [inferred: leaving setter]
	virtual TInt Slot6(TAny* a1, TAny* a2, TAny* a3) = 0;  // 6: ord7 @0x8138 [doubt]
	};

// ecamtracking.dll (face tracking): 0x20031E09, 12 slots. NewL = ord8 @0x80c4 (cxengine engine+0x4c). Release is
// the LAST slot (destructor ord10/11 @0x80e8 calls +0x2c).
// RECOVERED DECLARATION: ecamtracking.dll ConstructL @0x8098, exports @0x8110..0x8160
class MCameraTrackingNokia
	{
public:
	virtual TUint SupportedTracking() const = 0;           // 0: ord7 @0x8110; cxengine tests bit 0 and stores the flag at +0x50
	virtual void Slot1L(TAny* aArg) = 0;                    // 1: ord1 @0x8118; cxengine @0x00015a9c passes its own argument under TRAP [doubt: type]
	virtual TInt Slot2(TAny* a1, TAny* a2, TAny* a3) = 0;  // 2: ord12 @0x8120 [doubt]
	virtual TInt Slot3(TAny* a1, TAny* a2, TAny* a3) = 0;  // 3: ord2 @0x8128 [doubt]
	virtual TInt Slot4(TAny* a1, TAny* a2, TAny* a3) = 0;  // 4: ord5 @0x8130 [doubt]
	virtual TInt Slot5(TAny* a1, TAny* a2, TAny* a3) = 0;  // 5: ord3 @0x8138 [doubt]
	virtual TInt Slot6(TAny* a1, TAny* a2, TAny* a3) = 0;  // 6: ord15 @0x8140 [doubt]
	virtual TInt Slot7(TAny* a1, TAny* a2, TAny* a3) = 0;  // 7: ord13 @0x8148 [doubt]
	virtual TInt Slot8(TAny* a1, TAny* a2, TAny* a3) = 0;  // 8: ord4 @0x8150 [doubt]
	virtual void Slot9L(TInt aValue) = 0;                   // 9: ord6 @0x8158; cxengine @0x00015758 passes 1 under TRAP when +0x51 is set
	virtual TInt Slot10(TAny* a1, TAny* a2, TAny* a3) = 0; // 10: ord14 @0x8160 [doubt]
	virtual void Release() = 0;                             // 11: destructor @0x80e8
	};

// ecamroi.dll (region of interest): 0x2003A663, 6 slots. NewL = ord4 @0x80c4 (cxengine engine+0x54). Release is
// the LAST slot (destructor ord7/8 @0x80e8 calls +0x14).
// RECOVERED DECLARATION: ecamroi.dll ConstructL @0x8098, exports @0x8110..0x8130
class MCameraRoiNokia
	{
public:
	virtual TUint SupportedRoi() const = 0;                 // 0: ord3 @0x8110; cxengine @0x0001550c tests bit 0
	virtual TInt Slot1(TAny* a1, TAny* a2, TAny* a3) = 0;  // 1: ord9 @0x8118 [doubt]
	virtual void SetRoiL(const TRect& aRect) = 0;           // 2: ord5 @0x8120; cxengine @0x0001550c passes a TRect under TRAP [inferred: TRect]
	virtual void Slot3L(TInt aValue) = 0;                   // 3: ord1 @0x8128; cxengine @0x0001558c passes 1 under TRAP (after resetting its ROI to -1,-1) [inferred: reset/enable]
	virtual TInt Slot4(TAny* a1, TAny* a2, TAny* a3) = 0;  // 4: ord2 @0x8130 [doubt]
	virtual void Release() = 0;                             // 5: destructor @0x80e8
	};

// ===== Asked by cxengine directly (no wrapper DLL); from src/recovered/camext/README.md =====

// RECOVERED DECLARATION: camext item 0x80ccb0cc (vtable 19a4/19cc, 1 slot); cxengine @0x00014f2a
// 0x2001E2AE, 1 slot (no Release slot: the item is owned by camext's container [inferred]).
class MCameraUiOrientationNokia
	{
public:
	virtual void SetScreenModeIndexL(TInt aScreenModeIndex) = 0;  // 0: cxengine passes the index of the screen mode whose rotation field is 1, under TRAP + throwIfError [inferred: may leave]
	};

// RECOVERED DECLARATION: camext item 0x80cce894 (vtable 18fc/192c, 3 slots); cxengine @0x0001503e keeps it at engine+0x48
// 0x2002EA1A, 3 slots; what the slots do is a [doubt] (engine+0x48 uses not followed).
class MCameraPrivate2002EA1A
	{
public:
	virtual TInt Slot0(TAny* a1, TAny* a2, TAny* a3) = 0;  // [doubt]
	virtual TInt Slot1(TAny* a1, TAny* a2, TAny* a3) = 0;  // [doubt]
	virtual TInt Slot2(TAny* a1, TAny* a2, TAny* a3) = 0;  // [doubt]
	};

#endif

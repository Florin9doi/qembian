// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// Our SSY plug-ins of the 808's sensor server over the host bridge's `sensors` service (tools/hostbridge/services/
// sensors.py, docs/hostbridge/sensors.md "As built", hack H-sensors-hostbridge). One source, built four times
// (src/adaptation/hbsensors/build.sh) with the module chosen by a define:
//   HBSSY_ACC  accssy.dll            dll uid 0x20000585, impl 0x20000587: XYZ 0x1020507E, double tap 0x10205081,
//                                    orientation 0x10205088 (the context framework's auto-rotation source on Belle)
//   HBSSY_MAG  magnetometer_ssy.dll  dll uid 0x2000058a, impl 0x2000058b: magnetometer 0x2000BEE0
//   HBSSY_PRX  prxssy.dll            dll uid 0x20000588, impl 0x20000588: proximity 0x2000E585 (phone UI in a call)
//   HBSSY_ALS  alsssy.dll            dll uid 0x2000bf14, impl 0x2000bf14: ambient light 0x2000BF16
// Same file names and uids as the firmware's, whose ECom registration (default_data = the channel list) stays; ours go
// into ROFS3 and shadow the originals. Written against our recovery of prxssy.dll (src/recovered/prxssy/README.md: the
// SSY contract), isolated from EPL. Every answer to the server (ChannelOpened, ChannelClosed, PropertyChanged, a forced
// BufferFilled) is posted from an active object, never made inside the server's call (as the original does it 1 s later;
// we at once). Data come as SAMPLE notices; no daemon / no LDD: the channels still register and open, no data flow,
// nothing blocks (requests to an absent daemon complete with KErrNotReady at once; a silent one is cancelled after 2 s).
#include <e32base.h>
#include <e32debug.h>
#include <ecom/implementationproxy.h>
#include <sensrvgeneralproperties.h>
#include <sensrvaccelerometersensor.h>
#include <sensrvtappingsensor.h>
#include <sensrvorientationsensor.h>
#include <sensrvproximitysensor.h>
#include <sensrvilluminationsensor.h>
#include <sensrvmagnetometersensor.h>
#include "ssyapi.h"
#include "hostbridge_inline.h"
#include "hbsensorsmap.h"

_LIT8(KService, "sensors");
const TInt KRequestTimeoutUs = 2000000;
const TInt KMaxErrors = 8;
const TInt KMaxChannels = 3;

enum TKind { EKindAccelXyz, EKindTap, EKindOrientation, EKindProximity, EKindLight, EKindMagnetometer };

// one channel of the module, as the firmware's ECom default_data lists it (ecom.json of the 808) [verified]
struct SChannelDesc
	{
	TSensrvChannelTypeId iType;
	TInt iContext;
	TInt iQuantity;
	TSensrvChannelDataTypeId iDataType;
	TInt iItemSize;
	TInt iKind;
	TUint32 iSensor;
	};

#if defined(HBSSY_ACC)
const TInt KImplUid = 0x20000587;
_LIT8(KLocation, "NoLoc");
_LIT8(KVendor, "Nokia");
#define HBSSY_TAG "acc"
static const SChannelDesc KChannels[] =
	{
	{ KSensrvChannelTypeIdAccelerometerXYZAxisData, ESensrvContextTypeDevice, ESensrvQuantityAcceleration,
	  TSensrvAccelerometerAxisData::KDataTypeId, sizeof(TSensrvAccelerometerAxisData), EKindAccelXyz,
	  HbSensors::KSensorAccel },
	{ KSensrvChannelTypeIdAccelerometerDoubleTappingData, ESensrvContextTypeDevice, ESensrvQuantityTapping,
	  TSensrvTappingData::KDataTypeId, sizeof(TSensrvTappingData), EKindTap, 0 },
	{ KSensrvChannelTypeIdOrientationData, ESensrvContextTypeUser, ESensrvQuantityOrientation,
	  TSensrvOrientationData::KDataTypeId, sizeof(TSensrvOrientationData), EKindOrientation, HbSensors::KSensorAccel },
	};
#elif defined(HBSSY_MAG)
const TInt KImplUid = 0x2000058b;
_LIT8(KLocation, "NoLoc");
_LIT8(KVendor, "Nokia");
#define HBSSY_TAG "mag"
static const SChannelDesc KChannels[] =
	{
	{ KSensrvChannelTypeIdMagnetometerXYZAxisData, ESensrvContextTypeAmbient, ESensrvQuantityMagnetic,
	  TSensrvMagnetometerAxisData::KDataTypeId, sizeof(TSensrvMagnetometerAxisData), EKindMagnetometer,
	  HbSensors::KSensorMagnetometer },
	};
#elif defined(HBSSY_PRX)
const TInt KImplUid = 0x20000588;
_LIT8(KLocation, "UnKnown");
_LIT8(KVendor, "Nokia");
#define HBSSY_TAG "prx"
static const SChannelDesc KChannels[] =
	{
	{ KSensrvChannelTypeIdProximityMonitor, ESensrvContextTypeDevice, ESensrvQuantityNotUsed,
	  TSensrvProximityData::KDataTypeId, sizeof(TSensrvProximityData), EKindProximity, HbSensors::KSensorProximity },
	};
#elif defined(HBSSY_ALS)
const TInt KImplUid = 0x2000bf14;
_LIT8(KLocation, "SsyAls");
_LIT8(KVendor, "SsyAls");
#define HBSSY_TAG "als"
static const SChannelDesc KChannels[] =
	{
	{ KSensrvChannelTypeIdAmbientLightData, ESensrvContextTypeAmbient, ESensrvQuantityNotUsed,
	  TSensrvAmbientLightData::KDataTypeId, sizeof(TSensrvAmbientLightData), EKindLight, HbSensors::KSensorLight },
	};
#else
#error "define one of HBSSY_ACC, HBSSY_MAG, HBSSY_PRX, HBSSY_ALS"
#endif

const TInt KChannelCount = sizeof(KChannels) / sizeof(KChannels[0]);
typedef TUint8 TCheckCount[KChannelCount <= KMaxChannels ? 1 : -1];

// the data items as the server's clients read them (SDK classes, sizes checked against the 808's registrations)
typedef TUint8 TCheckXyz[sizeof(TSensrvAccelerometerAxisData) == 24 ? 1 : -1];
typedef TUint8 TCheckOri[sizeof(TSensrvOrientationData) == 16 ? 1 : -1];
typedef TUint8 TCheckPrx[sizeof(TSensrvProximityData) == 16 ? 1 : -1];	// prxssy's item size [verified]
typedef TUint8 TCheckAls[sizeof(TSensrvAmbientLightData) == 16 ? 1 : -1];
typedef TUint8 TCheckMag[sizeof(TSensrvMagnetometerAxisData) == 32 ? 1 : -1];

class CHbSsy;

// ------------------------------------------------------------------------------------------------ one open channel

class CHbChannel : public CBase, public MSsyChannelDataProvider, public MSsyPropertyProvider
	{
public:
	CHbChannel(CHbSsy& aSsy, TSensrvChannelId aId, const SChannelDesc& aDesc)
		: iSsy(aSsy), iId(aId), iDesc(aDesc), iLastOrientation(-1), iRateHz(0)
		{
		}
	~CHbChannel() { iProps.Close(); }
	void ConstructL();
	// MSsyChannelDataProvider
	void StartChannelDataL(TSensrvChannelId aChannelId, TUint8* aBuffer, TInt aCount);
	void StopChannelDataL(TSensrvChannelId aChannelId);
	void ForceBufferFilledL(TSensrvChannelId aChannelId);
	void GetChannelDataProviderInterfaceL(TUid, TAny*& aInterface) { aInterface = NULL; }
	// MSsyPropertyProvider
	void CheckPropertyDependenciesL(TSensrvChannelId aChannelId, const TSensrvProperty& aProperty,
									RSensrvChannelList& aAffected);
	void SetPropertyL(TSensrvChannelId aChannelId, const TSensrvProperty& aProperty);
	void GetPropertyL(TSensrvChannelId aChannelId, TSensrvProperty& aProperty);
	void GetAllPropertiesL(TSensrvChannelId aChannelId, RSensrvPropertyList& aList);
	void GetPropertyProviderInterfaceL(TUid, TAny*& aInterface) { aInterface = NULL; }
	// ours
	void Sample(const HbSensors::TSample& aSample);
	void FlushNow();
	TInt WantedPeriod() const;			// -1: no host data wanted
	TSensrvChannelId Id() const { return iId; }
	const SChannelDesc& Desc() const { return iDesc; }
	TBool Listening() const { return iListening; }
private:
	void CheckIdL(TSensrvChannelId aChannelId) const { if (aChannelId != iId) User::Leave(KErrNotFound); }
	TInt Find(const TSensrvProperty& aKey) const;
	void Write(const TAny* aItem);
	void AddL(TSensrvPropertyId aId, TInt aValue, TInt aMin, TInt aMax, TBool aReadOnly);
private:
	CHbSsy& iSsy;
	TSensrvChannelId iId;
	const SChannelDesc& iDesc;
	RSensrvPropertyList iProps;
	TUint8* iBuffer;
	TInt iCount;
	TInt iWritten;
	TBool iListening;
	TInt iLastOrientation;
	TInt iRateHz;
	};

// ------------------------------------------------------------------------------------------------ answers to the server

class CPoster : public CActive
	{
public:
	enum TType { EOpened, EClosed, EForce, EPropertyChanged };
	struct SPost
		{
		TInt iType;
		TSensrvChannelId iId;
		TInt iError;
		TSensrvProperty iProperty;
		TBool iAffectsSelf;
		};
	CPoster(CHbSsy& aSsy) : CActive(EPriorityStandard), iSsy(aSsy) { CActiveScheduler::Add(this); }
	~CPoster() { Cancel(); iQueue.Close(); }
	void PostL(TInt aType, TSensrvChannelId aId, TInt aError = KErrNone, const TSensrvProperty* aProperty = NULL,
			   TBool aAffectsSelf = EFalse);
	void Drop(TSensrvChannelId aId, TInt aType);
private:
	void Kick();
	void RunL();
	void DoCancel() {}
	TInt RunError(TInt) { Kick(); return KErrNone; }
private:
	CHbSsy& iSsy;
	RArray<SPost> iQueue;
	};

// ------------------------------------------------------------------------------------------------ host notices

class CNoticeWatcher : public CActive
	{
public:
	CNoticeWatcher(CHbSsy& aOwner, RHostBridgeChannel& aChannel)
		: CActive(EPriorityStandard), iOwner(aOwner), iChannel(aChannel), iErrors(0)
		{
		CActiveScheduler::Add(this);
		}
	~CNoticeWatcher() { Cancel(); }
	void Start();
private:
	void RunL();
	void DoCancel() { iChannel.NotifyCancel(); }
	TInt RunError(TInt) { return KErrNone; }
private:
	CHbSsy& iOwner;
	RHostBridgeChannel& iChannel;
	TInt iErrors;
	TBuf8<sizeof(THostBridgeNotice) + HbSensors::KSampleLen + 8> iBuf;
	TBuf8<HbSensors::KSampleLen + 8> iCopy;
	};

// ------------------------------------------------------------------------------------------------ the plug-in

class CHbSsy : public CSsyControl
	{
public:
	static CHbSsy* NewL(MSsyCallback& aCallback);
	~CHbSsy();
	void OpenChannelL(TSensrvChannelId aChannelId);
	void CloseChannelL(TSensrvChannelId aChannelId);
	// ours
	void Notice(TUint32 aOp, TInt aStatus, const TDesC8& aPayload);
	void Post(TInt aType, TSensrvChannelId aId, TInt aError = KErrNone, const TSensrvProperty* aProperty = NULL,
			  TBool aAffectsSelf = EFalse);
	void Deliver(const CPoster::SPost& aPost);
	void UpdateSubscriptions();
	MSsyCallback& Callback() { return iCallback; }
private:
	CHbSsy(MSsyCallback& aCallback) : iCallback(aCallback) {}
	void ConstructL();
	TInt Slot(TSensrvChannelId aChannelId) const;
	TInt Send(TUint32 aOp, TUint32 aA, TUint32 aB, TInt aArgs);
	void Resubscribe();
private:
	MSsyCallback& iCallback;
	RHostBridgeChannel iBridge;
	TBool iBridgeOpen;
	CNoticeWatcher* iWatcher;
	CPoster* iPoster;
	TSensrvChannelId iIds[KMaxChannels];
	CHbChannel* iChannels[KMaxChannels];
	TInt iPeriod[5];				// per sensor bit (index 0..4): the subscription sent, -1 none
	};

static TInt SensorIndex(TUint32 aSensor)
	{
	for (TInt i = 0; i < 5; i++)
		if (aSensor == (1u << i))
			return i;
	return -1;
	}

// ================================================================================================ CHbChannel

void CHbChannel::AddL(TSensrvPropertyId aId, TInt aValue, TInt aMin, TInt aMax, TBool aReadOnly)
	{
	TSensrvProperty p(aId, KSensrvItemIndexNone, aValue, aMax, aMin, aReadOnly, ESensrvIntProperty);
	User::LeaveIfError(iProps.Append(p));
	}

// Properties [inferred: the originals' lists not all read; prxssy's 3/4/6 verified]: power up, availability (the server
// sets it at open), the data format; the accelerometer also rate 40 Hz (10..100: the 808's cenrep rates 40/100), measure
// range 2 g and a scaled range of +-2000 (= milli-g), unit g; the magnetometer rate and a calibration level 3 (calibrated)
void CHbChannel::ConstructL()
	{
	AddL(KSensrvPropIdPower, ESensrvPowerPowerUp, 0, 1, ETrue);
	AddL(KSensrvPropIdAvailability, ESensrvAvailabilityTrue, 0, 1, EFalse);
	switch (iDesc.iKind)
		{
	case EKindAccelXyz:
		iRateHz = 40;
		AddL(KSensrvPropIdChannelDataFormat, ESensrvChannelDataFormatScaled, 0, 2, ETrue);
		AddL(KSensrvPropIdDataRate, iRateHz, 10, 100, EFalse);
		AddL(KSensrvPropIdMeasureRange, HbSensors::KAccelRangeG, HbSensors::KAccelRangeG, HbSensors::KAccelRangeG,
			 EFalse);
		AddL(KSensrvPropIdScaledRange, HbSensors::KAccelScaled, -HbSensors::KAccelScaled, HbSensors::KAccelScaled, ETrue);
		AddL(KSensrvPropIdChannelUnit, ESensrvChannelUnitGravityConstant, 0, 0, ETrue);
		AddL(KSensrvPropIdAxisActive, 1, 0, 1, EFalse);
		break;
	case EKindMagnetometer:
		iRateHz = 10;
		AddL(KSensrvPropIdChannelDataFormat, ESensrvChannelDataFormatAbsolute, 0, 2, ETrue);
		AddL(KSensrvPropIdDataRate, iRateHz, 1, 50, EFalse);
		AddL(KSensrvPropIdChannelUnit, ESensrvChannelUnitMagneticFluxDensity, 0, 0, ETrue);
		AddL(KSensrvPropCalibrationLevel, 3, 0, 3, ETrue);
		AddL(KSensrvPropAutoCalibrationActive, 1, 0, 1, EFalse);
		AddL(KSensrvPropIdAutoCalibrationSupported, 1, 0, 1, ETrue);
		break;
	case EKindTap:
		AddL(KSensrvPropIdChannelDataFormat, ESensrvChannelDataFormatAbsolute, 0, 2, ETrue);
		AddL(KSensrvPropIdDblTapAxisActive, 1, 0, 1, EFalse);
		break;
	default:			// orientation, proximity, ambient light
		AddL(KSensrvPropIdChannelDataFormat, ESensrvChannelDataFormatAbsolute, 0, 2, ETrue);
		break;
		}
	}

TInt CHbChannel::WantedPeriod() const
	{
	if (!iListening || iDesc.iSensor == 0)
		return -1;
	if (iDesc.iKind == EKindAccelXyz || iDesc.iKind == EKindMagnetometer)
		return (TInt)HbSensors::PeriodMs(iRateHz);
	return 0;			// orientation, proximity, light: on change
	}

void CHbChannel::StartChannelDataL(TSensrvChannelId aChannelId, TUint8* aBuffer, TInt aCount)
	{
	CheckIdL(aChannelId);
	if (!aBuffer || aCount <= 0)
		User::Leave(KErrArgument);
	if (iListening)
		User::Leave(KErrAlreadyExists);
	iBuffer = aBuffer;
	iCount = aCount;
	iWritten = 0;
	iLastOrientation = -1;			// the first sample is delivered
	iListening = ETrue;
	RDebug::Printf("HBSSY " HBSSY_TAG ": start channel %d (buffer of %d items)", iId, aCount);
	iSsy.UpdateSubscriptions();
	}

void CHbChannel::StopChannelDataL(TSensrvChannelId aChannelId)
	{
	CheckIdL(aChannelId);
	iListening = EFalse;
	iBuffer = NULL;
	iCount = iWritten = 0;
	iSsy.UpdateSubscriptions();
	}

void CHbChannel::ForceBufferFilledL(TSensrvChannelId aChannelId)
	{
	CheckIdL(aChannelId);
	iSsy.Post(CPoster::EForce, iId);
	}

void CHbChannel::FlushNow()
	{
	if (!iListening)
		return;
	TUint8* buf = NULL;
	TInt count = 0;
	TInt written = iWritten;
	iWritten = 0;
	iSsy.Callback().BufferFilled(iId, written, buf, count);
	iBuffer = buf;
	iCount = count;
	if (!buf || count <= 0)
		iListening = EFalse;		// no buffer given back: the server stopped it [inferred]
	}

void CHbChannel::Write(const TAny* aItem)
	{
	if (!iListening || !iBuffer || iWritten >= iCount)
		return;
	Mem::Copy(iBuffer + iWritten * iDesc.iItemSize, aItem, iDesc.iItemSize);
	if (++iWritten >= iCount)
		FlushNow();
	}

void CHbChannel::Sample(const HbSensors::TSample& aS)
	{
	if (!iListening || aS.iSensor != iDesc.iSensor || !(aS.iFlags & HbSensors::KFlagValid))
		return;
	TTime now;
	now.HomeTime();
	switch (iDesc.iKind)
		{
	case EKindAccelXyz:
		{
		TSensrvAccelerometerAxisData d;
		Mem::FillZ(&d, sizeof(d));		// no stack garbage in the padding
		d.iTimeStamp = now;
		d.iAxisX = HbSensors::AccelScaled(aS.iV[0]);
		d.iAxisY = HbSensors::AccelScaled(aS.iV[1]);
		d.iAxisZ = HbSensors::AccelScaled(aS.iV[2]);
		Write(&d);
		break;
		}
	case EKindOrientation:
		{
		TInt o = HbSensors::Orientation(aS.iV[0], aS.iV[1], aS.iV[2]);
		if (o == iLastOrientation || o == HbSensors::EUndefined)
			break;					// as the original: an item only when the orientation changes
		iLastOrientation = o;
		RDebug::Printf("HBSSY " HBSSY_TAG ": orientation %d (%d,%d,%d)", o, aS.iV[0], aS.iV[1], aS.iV[2]);
		TSensrvOrientationData d;
		Mem::FillZ(&d, sizeof(d));		// no stack garbage in the padding
		d.iTimeStamp = now;
		d.iDeviceOrientation = (TSensrvOrientationData::TSensrvDeviceOrientation)o;
		Write(&d);
		break;
		}
	case EKindProximity:
		{
		TSensrvProximityData d;
		Mem::FillZ(&d, sizeof(d));		// no stack garbage in the padding
		d.iTimeStamp = now;
		d.iProximityState = (TSensrvProximityData::TProximityState)HbSensors::ProximityState(aS.iV[0]);
		RDebug::Printf("HBSSY " HBSSY_TAG ": proximity %d", d.iProximityState);
		Write(&d);
		break;
		}
	case EKindLight:
		{
		TSensrvAmbientLightData d;
		Mem::FillZ(&d, sizeof(d));		// no stack garbage in the padding
		d.iTimeStamp = now;
		d.iAmbientLight = HbSensors::LightLevel(aS.iV[1]);
		RDebug::Printf("HBSSY " HBSSY_TAG ": light %d lux -> level %d", aS.iV[0], d.iAmbientLight);
		Write(&d);
		break;
		}
	case EKindMagnetometer:
		{
		TSensrvMagnetometerAxisData d;
		Mem::FillZ(&d, sizeof(d));		// no stack garbage in the padding
		d.iTimeStamp = now;
		d.iAxisXRaw = aS.iV[0];
		d.iAxisYRaw = aS.iV[1];
		d.iAxisZRaw = aS.iV[2];
		d.iAxisXCalibrated = aS.iV[3];
		d.iAxisYCalibrated = aS.iV[4];
		d.iAxisZCalibrated = aS.iV[5];
		Write(&d);
		break;
		}
	default:
		break;
		}
	}

TInt CHbChannel::Find(const TSensrvProperty& aKey) const
	{
	for (TInt i = 0; i < iProps.Count(); i++)
		if (iProps[i].GetPropertyId() == aKey.GetPropertyId())
			return i;
	return KErrNotFound;
	}

void CHbChannel::CheckPropertyDependenciesL(TSensrvChannelId aChannelId, const TSensrvProperty& aProperty,
											RSensrvChannelList& /*aAffected*/)
	{
	CheckIdL(aChannelId);
	User::LeaveIfError(Find(aProperty));	// no property of ours affects another channel
	}

void CHbChannel::SetPropertyL(TSensrvChannelId aChannelId, const TSensrvProperty& aProperty)
	{
	CheckIdL(aChannelId);
	TInt i = User::LeaveIfError(Find(aProperty));
	if (iProps[i].ReadOnly())
		User::Leave(KErrAccessDenied);
	if (aProperty.PropertyType() != ESensrvIntProperty)
		User::Leave(KErrArgument);
	TInt v, min, max;
	aProperty.GetValue(v);
	iProps[i].GetMinValue(min);
	iProps[i].GetMaxValue(max);
	if (v < min || v > max)
		User::Leave(KErrArgument);
	iProps[i].SetValue(v);
	TBool self = EFalse;
	if (aProperty.GetPropertyId() == KSensrvPropIdDataRate)
		{
		iRateHz = v;
		iSsy.UpdateSubscriptions();
		}
	else if (aProperty.GetPropertyId() == KSensrvPropIdAvailability)
		self = ETrue;
	iSsy.Post(CPoster::EPropertyChanged, iId, KErrNone, &iProps[i], self);
	}

void CHbChannel::GetPropertyL(TSensrvChannelId aChannelId, TSensrvProperty& aProperty)
	{
	CheckIdL(aChannelId);
	TInt i = User::LeaveIfError(Find(aProperty));
	aProperty = iProps[i];
	}

void CHbChannel::GetAllPropertiesL(TSensrvChannelId aChannelId, RSensrvPropertyList& aList)
	{
	CheckIdL(aChannelId);
	for (TInt i = 0; i < iProps.Count(); i++)
		User::LeaveIfError(aList.Append(iProps[i]));
	}

// ================================================================================================ CPoster

void CPoster::PostL(TInt aType, TSensrvChannelId aId, TInt aError, const TSensrvProperty* aProperty, TBool aAffectsSelf)
	{
	SPost p;
	p.iType = aType;
	p.iId = aId;
	p.iError = aError;
	if (aProperty)
		p.iProperty = *aProperty;
	p.iAffectsSelf = aAffectsSelf;
	User::LeaveIfError(iQueue.Append(p));
	Kick();
	}

void CPoster::Drop(TSensrvChannelId aId, TInt aType)
	{
	for (TInt i = iQueue.Count() - 1; i >= 0; i--)
		if (iQueue[i].iId == aId && iQueue[i].iType == aType)
			iQueue.Remove(i);
	}

void CPoster::Kick()
	{
	if (IsActive() || iQueue.Count() == 0)
		return;
	iStatus = KRequestPending;
	SetActive();
	TRequestStatus* s = &iStatus;
	User::RequestComplete(s, KErrNone);
	}

void CPoster::RunL()
	{
	if (iQueue.Count() == 0)
		return;
	SPost p = iQueue[0];
	iQueue.Remove(0);
	Kick();							// the next one, after this (the server may call us back from the callback)
	iSsy.Deliver(p);
	}

// ================================================================================================ CNoticeWatcher

void CNoticeWatcher::Start()
	{
	if (IsActive())
		return;
	iBuf.Zero();
	iChannel.Notify(iBuf, iStatus);
	SetActive();
	}

void CNoticeWatcher::RunL()
	{
	TInt r = iStatus.Int();
	if (r == KErrCancel)
		return;
	if (r == KErrNone && iBuf.Length() >= (TInt)sizeof(THostBridgeNotice))
		{
		iErrors = 0;
		const THostBridgeNotice* n = reinterpret_cast<const THostBridgeNotice*>(iBuf.Ptr());
		TUint32 op = n->iOp;
		TInt status = n->iStatus;
		iCopy = iBuf.Mid(sizeof(THostBridgeNotice)).Left(iCopy.MaxLength());
		Start();
		iOwner.Notice(op, status, iCopy);
		return;
		}
	if (++iErrors >= KMaxErrors)
		{
		RDebug::Printf("HBSSY " HBSSY_TAG ": notify failed %d times (last %d): stopped", iErrors, r);
		return;
		}
	Start();
	}

// ================================================================================================ CHbSsy

CHbSsy* CHbSsy::NewL(MSsyCallback& aCallback)
	{
	CHbSsy* self = new (ELeave) CHbSsy(aCallback);
	CleanupStack::PushL(self);
	self->ConstructL();
	CleanupStack::Pop(self);
	return self;
	}

void CHbSsy::ConstructL()
	{
	for (TInt i = 0; i < 5; i++)
		iPeriod[i] = -1;
	iPoster = new (ELeave) CPoster(*this);
	TInt r = iBridge.Open(KService);
	RDebug::Printf("HBSSY " HBSSY_TAG ": open sensors %d", r);
	if (r == KErrNone)
		{
		iBridgeOpen = ETrue;
		iWatcher = new (ELeave) CNoticeWatcher(*this, iBridge);
		iWatcher->Start();
		}
	// every channel of the resource (the server rejects a list that lacks one), whether or not the host has the sensor
	RSensrvChannelInfoList list;
	CleanupClosePushL(list);
	for (TInt i = 0; i < KChannelCount; i++)
		{
		const SChannelDesc& d = KChannels[i];
		TSensrvChannelInfo info(0, d.iContext, d.iQuantity, d.iType, KLocation, KVendor, d.iItemSize, d.iDataType);
		User::LeaveIfError(list.Append(info));
		}
	iCallback.RegisterChannelsL(list);			// the server fills in the ids
	for (TInt i = 0; i < KChannelCount && i < list.Count(); i++)
		iIds[i] = list[i].iChannelId;
	RDebug::Printf("HBSSY " HBSSY_TAG ": %d channels registered (first id %d)", list.Count(), list.Count() ? iIds[0] : 0);
	CleanupStack::PopAndDestroy(&list);
	}

CHbSsy::~CHbSsy()
	{
	delete iWatcher;
	delete iPoster;
	for (TInt i = 0; i < KMaxChannels; i++)
		delete iChannels[i];
	if (iBridgeOpen)
		iBridge.Close();
	}

TInt CHbSsy::Slot(TSensrvChannelId aChannelId) const
	{
	for (TInt i = 0; i < KChannelCount; i++)
		if (iIds[i] == aChannelId)
			return i;
	return KErrNotFound;
	}

void CHbSsy::OpenChannelL(TSensrvChannelId aChannelId)
	{
	TInt s = User::LeaveIfError(Slot(aChannelId));
	if (iChannels[s])
		User::Leave(KErrAlreadyExists);
	CHbChannel* c = new (ELeave) CHbChannel(*this, aChannelId, KChannels[s]);
	CleanupStack::PushL(c);
	c->ConstructL();
	CleanupStack::Pop(c);
	iChannels[s] = c;
	Post(CPoster::EOpened, aChannelId);
	RDebug::Printf("HBSSY " HBSSY_TAG ": open channel %d (type 0x%08x)", aChannelId, KChannels[s].iType);
	}

void CHbSsy::CloseChannelL(TSensrvChannelId aChannelId)
	{
	TInt s = User::LeaveIfError(Slot(aChannelId));
	if (!iChannels[s])
		User::Leave(KErrNotFound);
	delete iChannels[s];
	iChannels[s] = NULL;
	iPoster->Drop(aChannelId, CPoster::EForce);
	iPoster->Drop(aChannelId, CPoster::EPropertyChanged);
	UpdateSubscriptions();
	Post(CPoster::EClosed, aChannelId);
	}

void CHbSsy::Post(TInt aType, TSensrvChannelId aId, TInt aError, const TSensrvProperty* aProperty, TBool aAffectsSelf)
	{
	TRAPD(r, iPoster->PostL(aType, aId, aError, aProperty, aAffectsSelf));
	if (r != KErrNone)
		RDebug::Printf("HBSSY " HBSSY_TAG ": post %d for channel %d failed %d", aType, aId, r);
	}

void CHbSsy::Deliver(const CPoster::SPost& aPost)
	{
	TInt s = Slot(aPost.iId);
	CHbChannel* c = s >= 0 ? iChannels[s] : NULL;
	switch (aPost.iType)
		{
	case CPoster::EOpened:
		if (c)
			iCallback.ChannelOpened(aPost.iId, aPost.iError, c, c);
		break;
	case CPoster::EClosed:
		iCallback.ChannelClosed(aPost.iId);
		break;
	case CPoster::EForce:
		if (c)
			c->FlushNow();
		break;
	case CPoster::EPropertyChanged:
		if (c)
			{
			RSensrvChannelList affected;
			if (aPost.iAffectsSelf)
				affected.Append(aPost.iId);
			iCallback.PropertyChanged(aPost.iId, affected, aPost.iProperty);
			affected.Close();
			}
		break;
	default:
		break;
		}
	}

TInt CHbSsy::Send(TUint32 aOp, TUint32 aA, TUint32 aB, TInt aArgs)
	{
	if (!iBridgeOpen)
		return KErrNotReady;
	TBuf8<8> in;
	in.SetLength(aArgs * 4);
	HbSensors::Put32(&in[0], aA);
	if (aArgs > 1)
		HbSensors::Put32(&in[4], aB);
	TRequestStatus s;
	TInt id = iBridge.Request(aOp, in, NULL, s);
	if (id < 0)
		{
		User::WaitForRequest(s);
		return id;
		}
	RTimer t;
	if (t.CreateLocal() != KErrNone)
		{
		User::WaitForRequest(s);
		return s.Int();
		}
	TRequestStatus ts;
	t.After(ts, KRequestTimeoutUs);
	User::WaitForRequest(s, ts);
	if (s == KRequestPending)
		{
		iBridge.Cancel(id);
		User::WaitForRequest(s);
		}
	else
		{
		t.Cancel();
		User::WaitForRequest(ts);
		}
	t.Close();
	return s.Int();
	}

// the host subscription of each sensor from the listening channels (HbSensors::Combine); only changes are sent
void CHbSsy::UpdateSubscriptions()
	{
	TInt want[5] = { -1, -1, -1, -1, -1 };
	for (TInt i = 0; i < KChannelCount; i++)
		{
		CHbChannel* c = iChannels[i];
		if (!c)
			continue;
		TInt x = SensorIndex(c->Desc().iSensor);
		if (x >= 0)
			want[x] = HbSensors::Combine(want[x], c->WantedPeriod());
		}
	for (TInt x = 0; x < 5; x++)
		{
		if (want[x] == iPeriod[x])
			continue;
		TInt r = want[x] < 0 ? Send(HbSensors::KOpUnsubscribe, 1u << x, 0, 1)
							 : Send(HbSensors::KOpSubscribe, 1u << x, want[x], 2);
		RDebug::Printf("HBSSY " HBSSY_TAG ": sensor %d period %d -> %d", 1 << x, want[x], r);
		iPeriod[x] = want[x];		// kept even on failure: READY (a daemon back) subscribes again
		}
	}

// READY: a (re)opened channel; a restarted daemon knows no subscription, so send them all again
void CHbSsy::Resubscribe()
	{
	for (TInt x = 0; x < 5; x++)
		if (iPeriod[x] >= 0)
			{
			TInt r = Send(HbSensors::KOpSubscribe, 1u << x, iPeriod[x], 2);
			RDebug::Printf("HBSSY " HBSSY_TAG ": ready: sensor %d period %d again -> %d", 1 << x, iPeriod[x], r);
			}
	}

void CHbSsy::Notice(TUint32 aOp, TInt aStatus, const TDesC8& aPayload)
	{
	if (aStatus != KErrNone)
		return;
	if (aOp == HbSensors::KOpReady)
		{
		Resubscribe();
		return;
		}
	if (aOp != HbSensors::KOpSample)
		return;
	HbSensors::TSample smp;
	if (HbSensors::ParseSample(aPayload.Ptr(), aPayload.Length(), smp) != 0)
		return;
	for (TInt i = 0; i < KChannelCount; i++)
		if (iChannels[i])
			iChannels[i]->Sample(smp);
	}

// ================================================================================================ ECom

static CSsyControl* CreateL(TAny* aParams)
	{
	return CHbSsy::NewL(*static_cast<MSsyCallback*>(aParams));
	}

static const TImplementationProxy KImplementationTable[] =
	{
	IMPLEMENTATION_PROXY_ENTRY(KImplUid, CreateL)
	};

EXPORT_C const TImplementationProxy* ImplementationGroupProxy(TInt& aTableCount)
	{
	aTableCount = sizeof(KImplementationTable) / sizeof(KImplementationTable[0]);
	return KImplementationTable;
	}

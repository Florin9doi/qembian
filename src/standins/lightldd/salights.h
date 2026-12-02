// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// The "LightDrv" request protocol of SALightsService (salightsservice.dll, Belle; Nokia 808 113.010.1508),
// decoded without kernel types so tests/lightldd_salights_test.py runs it on the host. Contract and evidence:
// docs/research/808-salights-lightdrv.md. Every request is RBusLogicalChannel::DoRequest(n, status, a1, a2):
//   a1 = the light target id (0..13, one request per target of a command), a2 = a pointer to the request's
//   argument block in the client. The service waits for each completion before the next target; KErrNone goes on,
//   anything else ends the command with that error.
//   n  class (RTTI)                       a2 block
//   1  CSASLightDrvApiSetIntensityCmd     { TInt intensity; 0; 0; 0 }                 (16 bytes)
//   3  CSASLightDrvApiSetAlsMatrixCmd     the ALS matrix (not decoded)
//   8  CSASLightDrvApiLightOnCmd          { TInt intensity (a byte); TInt w1; w2; w3 } (16 bytes)
//   9  CSASLightDrvApiLightOffCmd         { TInt w0; TUint8 b4; TUint16 h6 }           (8 bytes)
//   10 CSASLightDrvApiLightBlinkCmd       { TInt w0; TInt w1; TUint8 b8 }               (12 bytes)
// Observed on the 808 (113.010.1508, QEMU session 2026-11-29, docs/research/808-salights-lightdrv.md):
//   - one target only, id 13 = the display backlight; it maps to device target 0 (TConfig::iDisplay);
//   - LightOn byte = the brightness: Settings > Display > Brightness sends 6 (minimum), 12, 20 (maximum); scaled
//     so that TConfig::iFull (the 808: 20) is level 255 [inferred: real-phone luminance per value unknown];
//   - LightOn w1 alternates 1, 0 (a pair per change) [inferred: fade-in flag]; w2 = w3 = 1;
//   - SetIntensity 50 once at start-up on target 13, before any LightOn: logged, not applied [inferred: a default
//     intensity, not the panel's level];
//   - LightOff block all zero; the backlight time-out sends it.
#ifndef SALIGHTS_H
#define SALIGHTS_H

namespace SaLights {

enum TReq { ESetIntensity = 1, ESetAlsMatrix = 3, ELightOn = 8, ELightOff = 9, ELightBlink = 10 };

const int KMaxTarget = 13;		// the service rejects ids >= 14 itself (KErrArgument path)
const int KLevelMax = 255;		// the syborg light device's top level (syborg_light.h SYBORG_LIGHT_MAX)

struct TConfig
	{
	int iDisplay;		// the service's target id of the display (device target 0); -1: ids are device targets
	int iFull;			// the LightOn/Blink value that is level 255 (100: a percentage)
	};

struct TLightOp
	{
	const char* iName;
	int iTarget;		// the device target (DeviceTarget of the service's id)
	int iLevel;			// the new level 0..255, or -1: leave the level (ALS matrix)
	int iBlink;			// blinking requested (shown as lit)
	};

// bytes of the argument block to read for request aReq (0: unknown request)
inline int ArgBytes(int aReq)
	{
	switch (aReq)
		{
	case ESetIntensity: return 16;
	case ESetAlsMatrix: return 16;		// only logged
	case ELightOn: return 16;
	case ELightOff: return 8;
	case ELightBlink: return 12;
	default: return 0;
		}
	}

// the device level for a service value: aFull -> 255, rounded, clamped; a lit value never gives 0
inline int ValueToLevel(int aValue, int aFull)
	{
	if (aFull <= 0)
		aFull = 100;
	if (aValue <= 0)
		return 0;
	if (aValue >= aFull)
		return KLevelMax;
	int l = (aValue * KLevelMax + aFull / 2) / aFull;
	return l ? l : 1;
	}

// the device target of a service target id: the display's id and device target 0 trade places
inline int DeviceTarget(int aId, const TConfig& aCfg)
	{
	if (aCfg.iDisplay < 0 || aCfg.iDisplay == 0)
		return aId;
	if (aId == aCfg.iDisplay)
		return 0;
	if (aId == 0)
		return aCfg.iDisplay;
	return aId;
	}

// decode one request; false: not a LightDrv request we know, or a target out of range (the caller completes it
// with KErrNone anyway, as the table stub did, and logs it)
inline bool Decode(int aReq, unsigned aTarget, const unsigned* aWords, const TConfig& aCfg, TLightOp& aOp)
	{
	aOp.iName = "?";
	aOp.iTarget = aTarget <= (unsigned)KMaxTarget ? DeviceTarget((int)aTarget, aCfg) : (int)aTarget;
	aOp.iLevel = -1;
	aOp.iBlink = 0;
	if (aTarget > (unsigned)KMaxTarget)
		return false;
	switch (aReq)
		{
	case ESetIntensity:
		aOp.iName = "intensity";		// logged only (see above)
		return true;
	case ESetAlsMatrix:
		aOp.iName = "als-matrix";
		return true;
	case ELightOn:
		aOp.iName = "on";
		aOp.iLevel = ValueToLevel((int)(aWords[0] & 0xff), aCfg.iFull);
		return true;
	case ELightOff:
		aOp.iName = "off";
		aOp.iLevel = 0;
		return true;
	case ELightBlink:
		aOp.iName = "blink";
		aOp.iLevel = ValueToLevel((int)(aWords[2] & 0xff), aCfg.iFull);
		aOp.iBlink = 1;
		return true;
	default:
		return false;
		}
	}

}	// namespace SaLights
#endif

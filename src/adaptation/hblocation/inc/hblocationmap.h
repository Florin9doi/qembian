// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// The host-bridge location service's payloads (docs/hostbridge/location.md, tools/hostbridge/services/location.py)
// and their mapping to what lbsgpslocmanager wants from an A-GPS integration module. Plain C++ without Symbian
// headers, so the host test (tests/hostbridge_test.py LocationMapping) compiles it as it is. Original work.
//
//   FIX    = u64 utc_ns, f64 lat, f64 lon, f32 alt, f32 h_acc, f32 v_acc, f32 speed, f32 course, f32 speed_acc,
//            f32 course_acc, u8 fix_type, u8 n_used, u8 n_sat, u8 0, f32 hdop, f32 vdop, f32 pdop (68 bytes),
//            n_sat x {i32 prn, f32 azimuth, f32 elevation, i32 cn0, u8 used, 3 x 0} (20 bytes)
//   STATUS = u32 device (1 ready, 2 active, 3 inactive, 4 error), u32 quality (2 loss, 3 partial, 4 normal)
#ifndef HBLOCATIONMAP_H
#define HBLOCATIONMAP_H

namespace HbLocation {

typedef long long i64;
typedef unsigned long long u64;

enum { KOpInfo = 1, KOpStart = 2, KOpStop = 3, KOpFix = 4, KOpStatus = 5, KOpPower = 6 };
enum { KFixHead = 68, KSatLen = 20, KMaxSats = 20, KMaxFix = KFixHead + KMaxSats * KSatLen };

struct TSat
	{
	int iPrn;
	float iAzimuth, iElevation;
	int iCn0;
	int iUsed;
	};

struct TFix
	{
	u64 iUtcNs;
	double iLat, iLon;
	float iAlt, iHAcc, iVAcc, iSpeed, iCourse, iSpeedAcc, iCourseAcc;
	int iFixType, iNumUsed, iNumSats;
	float iHdop, iVdop, iPdop;
	TSat iSats[KMaxSats];
	};

inline unsigned Le32(const unsigned char* p)
	{
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned)p[3] << 24);
	}

inline u64 Le64(const unsigned char* p)
	{
	return Le32(p) | ((u64)Le32(p + 4) << 32);
	}

inline float F32(const unsigned char* p)
	{
	union { unsigned u; float f; } v;
	v.u = Le32(p);
	return v.f;
	}

inline double F64(const unsigned char* p)
	{
	union { u64 u; double d; } v;
	v.u = Le64(p);
	return v.d;
	}

inline bool IsNan(float aF)
	{
	return aF != aF;
	}

// 0: parsed; -1: shorter than the header or than its satellites; -2: more satellites than a fix holds
inline int ParseFix(const unsigned char* aP, int aLen, TFix& aOut)
	{
	if (aLen < KFixHead)
		return -1;
	aOut.iUtcNs = Le64(aP);
	aOut.iLat = F64(aP + 8);
	aOut.iLon = F64(aP + 16);
	aOut.iAlt = F32(aP + 24);
	aOut.iHAcc = F32(aP + 28);
	aOut.iVAcc = F32(aP + 32);
	aOut.iSpeed = F32(aP + 36);
	aOut.iCourse = F32(aP + 40);
	aOut.iSpeedAcc = F32(aP + 44);
	aOut.iCourseAcc = F32(aP + 48);
	aOut.iFixType = aP[52];
	aOut.iNumUsed = aP[53];
	aOut.iNumSats = aP[54];
	aOut.iHdop = F32(aP + 56);
	aOut.iVdop = F32(aP + 60);
	aOut.iPdop = F32(aP + 64);
	if (aOut.iNumSats > KMaxSats)
		return -2;
	if (aLen < KFixHead + aOut.iNumSats * KSatLen)
		return -1;
	for (int i = 0; i < aOut.iNumSats; i++)
		{
		const unsigned char* s = aP + KFixHead + i * KSatLen;
		aOut.iSats[i].iPrn = (int)Le32(s);
		aOut.iSats[i].iAzimuth = F32(s + 4);
		aOut.iSats[i].iElevation = F32(s + 8);
		aOut.iSats[i].iCn0 = (int)Le32(s + 12);
		aOut.iSats[i].iUsed = s[16] != 0;
		}
	return 0;
	}

// Symbian TTime (us since 0000-01-01) of a Unix UTC time in ns: 1970-01-01 is 62168256000 s after 0 AD
const i64 KUnixEpochUs = 62168256000000000LL;
inline i64 TimeUs(u64 aUtcNs)
	{
	return KUnixEpochUs + (i64)(aUtcNs / 1000ULL);
	}

// TPositionModuleStatus::TDeviceStatus of the service's device status (the original NPE module's mapping)
enum { EDevUnknown = 0, EDevError = 1, EDevDisabled = 2, EDevInactive = 3, EDevInitialising = 4, EDevStandBy = 5,
	EDevReady = 6, EDevActive = 7 };
inline int DeviceStatus(unsigned aService)
	{
	switch (aService)
		{
	case 1: return EDevReady;
	case 2: return EDevActive;
	case 3: return EDevInactive;
	case 4: return EDevError;
	default: return -1;		// not a status: ignored
		}
	}

// TPositionModuleStatus::TDataQualityStatus of the service's quality
enum { EQualUnknown = 0, EQualLoss = 1, EQualPartial = 2, EQualNormal = 3 };
inline int QualityStatus(unsigned aService)
	{
	switch (aService)
		{
	case 2: return EQualLoss;
	case 3: return EQualPartial;
	case 4: return EQualNormal;
	default: return -1;
		}
	}

// re-send the outstanding START on this STATUS? The daemon sends device "ready" (1) only right after a channel open
// (later states are active/inactive/error), so "ready" with a request pending = the channel was re-opened (a restarted
// daemon, HOSTUP) and the new daemon knows nothing of the request
inline bool ResendOnStatus(unsigned aServiceDevice, bool aPending)
	{
	return aPending && aServiceDevice == 1;
	}

// the status lbsgpslocmanager gets with a fix: a position (2D/3D) is KErrNone; a fix without one KPositionQualityLoss
enum { KPositionQualityLoss = 1 };
inline int FixStatus(const TFix& aFix)
	{
	return aFix.iFixType >= 2 ? 0 : KPositionQualityLoss;
	}

// the service's power mode of lbsgpslocmanager's AdvisePowerMode (CLbsLocationSourceGpsBase::TPowerMode:
// 1 on, 2 standby, 3 off, 4 close: same numbers on both sides)
inline unsigned PowerMode(int aMode)
	{
	return aMode >= 1 && aMode <= 4 ? (unsigned)aMode : 1u;
	}

// START's delay: the time from now to the request's target time, ms (0 when the target is now or past; <= 60 s)
inline unsigned DelayMs(i64 aTargetUs, i64 aNowUs)
	{
	if (aTargetUs <= aNowUs)
		return 0;
	i64 d = (aTargetUs - aNowUs) / 1000;
	return d > 60000 ? 60000u : (unsigned)d;
	}

// max fix time in whole seconds of the quality's microseconds (0 = none given; at least 1 otherwise)
inline unsigned MaxFixSeconds(i64 aUs)
	{
	if (aUs <= 0)
		return 0;
	i64 s = (aUs + 999999) / 1000000;
	return s > 0x7fffffff ? 0x7fffffffu : (unsigned)s;
	}

}	// namespace HbLocation

#endif

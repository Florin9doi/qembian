// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// The host-bridge `sensors` service's payloads (docs/hostbridge/sensors.md, tools/hostbridge/services/sensors.py) and the
// little logic our SSYs derive from them. Plain C++ without Symbian headers, so the host test
// (tests/hostbridge_sensors_test.py SensorsMapping) compiles it as it is. Original work.
//
//   op 1 LIST         -> u32 mask of present sensors (the sensor ids below, or-ed)
//   op 2 SUBSCRIBE    u32 sensor, u32 period_ms (0 = on change) -> status; SAMPLE at once, then on change / every period
//   op 3 UNSUBSCRIBE  u32 sensor -> status
//   op 4 READ         u32 sensor -> one SAMPLE payload
//   NOTIFY 5 SAMPLE   u32 sensor, u32 flags (bit 0 valid), i64 host time us, i32 v[6]   (40 bytes)
//   NOTIFY 6 READY    u32 mask: sent after every open (a restarted daemon: the SSYs subscribe again)
// Values: accel v0..2 = x, y, z in milli-g ("up" in device axes: x to the display's right edge, y to its top, z out of
// the display; portrait upright (0, +1000, 0)); magnetometer v0..2 raw, v3..5 calibrated (nT); proximity v0 = 1 near;
// light v0 = lux, v1 = level 0..100 (TSensrvAmbientLightData steps); compass v0 = heading in degrees.
#ifndef HBSENSORSMAP_H
#define HBSENSORSMAP_H

namespace HbSensors {

typedef long long i64;

enum { KOpList = 1, KOpSubscribe = 2, KOpUnsubscribe = 3, KOpRead = 4, KOpSample = 5, KOpReady = 6 };
enum { KSensorAccel = 1, KSensorMagnetometer = 2, KSensorProximity = 4, KSensorLight = 8, KSensorCompass = 16 };
enum { KSampleLen = 40, KValues = 6, KFlagValid = 1 };

// TSensrvOrientationData::TSensrvDeviceOrientation
enum { EUndefined = 0, EDisplayUp = 1, EDisplayDown = 2, EDisplayLeftUp = 3, EDisplayRightUp = 4, EDisplayUpwards = 5,
	   EDisplayDownwards = 6 };

struct TSample
	{
	unsigned iSensor;
	unsigned iFlags;
	i64 iTimeUs;
	int iV[KValues];
	};

inline unsigned Le32(const unsigned char* p)
	{
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned)p[3] << 24);
	}

inline void Put32(unsigned char* p, unsigned v)
	{
	p[0] = (unsigned char)v;
	p[1] = (unsigned char)(v >> 8);
	p[2] = (unsigned char)(v >> 16);
	p[3] = (unsigned char)(v >> 24);
	}

// 0: parsed; -1: shorter than a sample
inline int ParseSample(const unsigned char* aP, int aLen, TSample& aOut)
	{
	if (aLen < KSampleLen)
		return -1;
	aOut.iSensor = Le32(aP);
	aOut.iFlags = Le32(aP + 4);
	aOut.iTimeUs = (i64)(Le32(aP + 8) | ((unsigned long long)Le32(aP + 12) << 32));
	for (int i = 0; i < KValues; i++)
		aOut.iV[i] = (int)Le32(aP + 16 + 4 * i);
	return 0;
	}

// The device orientation of an "up" vector, with the bands of the original's orientation state machine (zenith 45/135,
// azimuth 45/135/225/315 degrees: docs/devices/nokia-n8-rm596/accelerometer.md 8), in integers: zenith < 45 <=> z > 0
// and z^2 > x^2 + y^2; the azimuth band is the dominant one of |x| and |y|. A zero vector is undefined.
inline int Orientation(int aX, int aY, int aZ)
	{
	i64 x = aX, y = aY, z = aZ;
	i64 h = x * x + y * y;
	if (h == 0 && z == 0)
		return EUndefined;
	if (z * z > h)
		return z > 0 ? EDisplayUpwards : EDisplayDownwards;
	if ((x < 0 ? -x : x) >= (y < 0 ? -y : y))
		return x > 0 ? EDisplayRightUp : EDisplayLeftUp;
	return y > 0 ? EDisplayUp : EDisplayDown;
	}

// TSensrvProximityData::TProximityState from the service's near flag: 1 indiscernible (nothing near), 2 discernible
inline int ProximityState(int aNear)
	{
	return aNear ? 2 : 1;
	}

// TSensrvAmbientLightData::iAmbientLight (0..100) from the service's level, clamped
inline unsigned char LightLevel(int aLevel)
	{
	return (unsigned char)(aLevel < 0 ? 0 : aLevel > 100 ? 100 : aLevel);
	}

// a value of the accelerometer's scaled range (+-KAccelScaled for +-KAccelRangeG g): milli-g clamped
enum { KAccelScaled = 2000, KAccelRangeG = 2 };
inline int AccelScaled(int aMilliG)
	{
	return aMilliG > KAccelScaled ? KAccelScaled : aMilliG < -KAccelScaled ? -KAccelScaled : aMilliG;
	}

// the host period for a channel's data rate (Hz): 0 Hz = on change
inline unsigned PeriodMs(int aRateHz)
	{
	return aRateHz <= 0 ? 0 : (unsigned)(1000 / aRateHz);
	}

// the subscription a sensor needs from the channels using it: the shortest non-zero period wins, 0 (on change) only if
// no channel streams; -1: none active (unsubscribe)
inline int Combine(int aCurrent, int aWanted)
	{
	if (aWanted < 0)
		return aCurrent;
	if (aCurrent < 0)
		return aWanted;
	if (aCurrent == 0)
		return aWanted;
	if (aWanted == 0)
		return aCurrent;
	return aWanted < aCurrent ? aWanted : aCurrent;
	}

}

#endif

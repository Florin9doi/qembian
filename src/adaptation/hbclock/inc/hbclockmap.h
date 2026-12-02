// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// The host-bridge clock service's TIME payload (docs/hostbridge/clock.md, tools/hostbridge/services/clock.py) and
// its mapping to what clockserver pulls from a time-source plug-in. Plain C++ without Symbian headers, so the host
// test (tests/hostbridge_test.py ClockMapping) compiles it as it is. Original work.
//
//   TIME = u64 realtime_ns, u64 monotonic_ns, i32 utc_offset_s (incl. DST), i32 dst_s, u32 flags, u8 name_len, name
#ifndef HBCLOCKMAP_H
#define HBCLOCKMAP_H

namespace HbClock {

typedef long long i64;
typedef unsigned long long u64;

enum { KOpTime = 1, KOpSubscribe = 2, KOpStop = 3, KOpSet = 4 };
enum { KFlagSynced = 1, KFlagZone = 2 };
enum { KHeaderLen = 29, KMaxName = 64, KMaxTime = KHeaderLen + KMaxName };

struct TTimeMsg
	{
	u64 iRealtimeNs;
	u64 iMonotonicNs;
	int iOffsetS;			// UTC offset, DST included
	int iDstS;
	unsigned iFlags;
	int iNameLen;
	char iName[KMaxName + 1];	// NUL-terminated
	};

// the broken-down UTC time clockserver wants (TDateTime fields, month and day 1-based here)
struct TCivil
	{
	int iYear, iMonth, iDay, iHour, iMinute, iSecond, iMicro;
	};

inline unsigned Le32(const unsigned char* p)
	{
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned)p[3] << 24);
	}

inline u64 Le64(const unsigned char* p)
	{
	return Le32(p) | ((u64)Le32(p + 4) << 32);
	}

// 0: parsed; -1: shorter than the header or than its name; -2: name too long
inline int Parse(const unsigned char* aP, int aLen, TTimeMsg& aOut)
	{
	if (aLen < KHeaderLen)
		return -1;
	aOut.iRealtimeNs = Le64(aP);
	aOut.iMonotonicNs = Le64(aP + 8);
	aOut.iOffsetS = (int)Le32(aP + 16);
	aOut.iDstS = (int)Le32(aP + 20);
	aOut.iFlags = Le32(aP + 24);
	aOut.iNameLen = aP[28];
	if (aOut.iNameLen > KMaxName)
		return -2;
	if (aLen < KHeaderLen + aOut.iNameLen)
		return -1;
	for (int i = 0; i < aOut.iNameLen; ++i)
		aOut.iName[i] = (char)aP[KHeaderLen + i];
	aOut.iName[aOut.iNameLen] = 0;
	return 0;
	}

// days since 1970-01-01 -> proleptic Gregorian date (H. Hinnant's civil_from_days)
inline void CivilFromDays(i64 aDays, int& aYear, int& aMonth, int& aDay)
	{
	aDays += 719468;
	i64 era = (aDays >= 0 ? aDays : aDays - 146096) / 146097;
	unsigned doe = (unsigned)(aDays - era * 146097);
	unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	i64 y = (i64)yoe + era * 400;
	unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	unsigned mp = (5 * doy + 2) / 153;
	aDay = (int)(doy - (153 * mp + 2) / 5 + 1);
	aMonth = (int)(mp < 10 ? mp + 3 : mp - 9);
	aYear = (int)(y + (aMonth <= 2));
	}

// CLOCK_REALTIME ns (since 1970, UTC) -> broken-down UTC
inline TCivil Civil(u64 aRealtimeNs)
	{
	TCivil c;
	i64 us = (i64)(aRealtimeNs / 1000);
	i64 secs = us / 1000000;
	c.iMicro = (int)(us % 1000000);
	i64 days = secs / 86400;
	int sod = (int)(secs % 86400);
	CivilFromDays(days, c.iYear, c.iMonth, c.iDay);
	c.iHour = sod / 3600;
	c.iMinute = sod / 60 % 60;
	c.iSecond = sod % 60;
	return c;
	}

// what GetTimeInformationL reports for the zone (attr 2) and DST (attr 1), minutes; -1 = not known. As the 808's own
// NITZ plug-in: the zone is the STANDARD offset (DST taken out). aZoneByName: the plug-in already set the zone by its
// name (RTz::SetTimeZoneL): -1 for both, so clockserver's offset-only guess (clocktimezoneresolver with MCC "9999")
// cannot override it.
inline int ZoneMinutes(const TTimeMsg& aT, bool aZoneByName)
	{
	if (aZoneByName)
		return -1;
	return (aT.iOffsetS - aT.iDstS) / 60;
	}

inline int DstMinutes(const TTimeMsg& aT, bool aZoneByName)
	{
	if (aZoneByName)
		return -1;
	return aT.iDstS / 60;
	}

// a message worth passing on: the host says its clock is synchronised (NTP) and the time is after 2000
inline bool Usable(const TTimeMsg& aT)
	{
	return (aT.iFlags & KFlagSynced) && aT.iRealtimeNs >= 946684800ULL * 1000000000ULL;
	}

}	// namespace HbClock

#endif

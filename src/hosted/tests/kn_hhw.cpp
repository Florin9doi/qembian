// kn_hhw: phone services on the hosted board without a phone ROM (docs/hosted-eka2/phone-services.md #2, #3):
// the Linux power supply as fake sysfs files in /tmp (capacity, status, online), read by hhw.cpp and turned into the
// fake modem's EM replies (17 0A -> 0B) and indications (17 21) on a subscribed channel; missing and garbage files;
// the vibra hook's mapping (strength, length) with no force-feedback device present (the test VM has none).
#include "../include/hosted_layout.h"
#include <kernel/kern_priv.h>

// SYB_BAT_* of syborg_modem_core.h (the test build has no path to the modem core's hosted environment header)
enum { SYB_BAT_UNKNOWN = 0, SYB_BAT_CHARGING, SYB_BAT_DISCHARGING, SYB_BAT_NOT_CHARGING, SYB_BAT_FULL };

extern TInt HostedBoardInit(const char* aBoardConfig, const char* aRofsImage);
extern TInt HostedModemAttach(const char* aConfig, const char* aReplies);
extern TInt HostedHwInit(const char* aBattery, const char* aCharger, const char* aHaptics, TBool aThread);
extern TBool HostedHwPoll();
extern TInt HostedHwParseCapacity(const char* aText);
extern TInt HostedHwParseStatus(const char* aText);
extern TUint16 HostedHwRumbleStrength(TUint32 aMagnitude);
extern TUint16 HostedHwRumbleLength(TUint32 aMs);
extern void HostedHwVibraState(TUint32& aCount, TBool& aOn, TUint16& aStrength, TUint16& aLength);
extern TUint32 HostedIoRead(TUint32 aAddr);
extern void HostedIoWrite(TUint32 aAddr, TUint32 aValue);

static const TUint32 KBase = HOSTED_IO_BASE + 0x19 * 0x1000;		// modem port 0
enum { KTxChannel = 0x04, KTxLen = 0x08, KTxGo = 0x0C, KRxCount = 0x10, KRxChannel = 0x14, KRxLen = 0x18,
	KRxKind = 0x1C, KRxPop = 0x20, KTxBuf = 0x1000, KRxBuf = 0x1800 };

static TUint32 Rd(TUint32 aOff) { return HostedIoRead(KBase + aOff); }
static void Wr(TUint32 aOff, TUint32 aV) { HostedIoWrite(KBase + aOff, aV); }

static void Send(TUint32 aChannel, TUint32 aKind, const TUint8* aData, TInt aLen)
	{
	for (TInt i = 0; i < aLen; i += 4)
		{
		TUint32 w = 0;
		for (TInt k = 0; k < 4 && i + k < aLen; ++k)
			w |= (TUint32)aData[i + k] << (8 * k);
		Wr(KTxBuf + i, w);
		}
	Wr(KTxChannel, aChannel);
	Wr(KTxLen, aLen);
	Wr(KTxGo, aKind);
	}

// the next delivered ISI frame (log frames skipped), its length or -1
static TInt Next(TUint8* aOut)
	{
	while (Rd(KRxCount))
		{
		TUint32 kind = Rd(KRxKind);
		TInt len = Rd(KRxLen);
		for (TInt i = 0; i < len; i += 4)
			{
			TUint32 w = Rd(KRxBuf + i);
			for (TInt k = 0; k < 4 && i + k < len; ++k)
				aOut[i + k] = (TUint8)(w >> (8 * k));
			}
		Wr(KRxPop, 1);
		if (kind == 1)
			return len;
		}
	return -1;
	}

static void Drain() { TUint8 m[2048]; while (Next(m) >= 0) {} }

// ISI frames queued (log frames do not count), all popped
static TInt Delivered() { TUint8 m[2048]; TInt n = 0; while (Next(m) >= 0) ++n; return n; }

static void Put(const char* aPath, const char* aText)
	{
	TInt fd = hsys(SYS_openat, -100, aPath, 0x41 | 0x200, 0644);	// O_WRONLY|O_CREAT|O_TRUNC
	hsys(SYS_write, fd, aText, strlen(aText));
	hsys(SYS_close, fd);
	}

static void Remove(const char* aPath) { hsys(SYS_unlinkat, -100, aPath, 0); }

// ask 17 0A {mask, FF} and return the reply's data (after the message id) in aD, its length
static TInt Em0A(TUint32 aCh, TUint8 aMask, TUint8* aD)
	{
	TUint8 req[12] = { 0x00, 0x00, 0x00, 0x17, 0x06, 0x00, 0x07, 0x00, 0x33, 0x0A, aMask, 0xFF };
	Send(aCh, 1, req, sizeof req);
	TUint8 m[2048];
	TInt n = Next(m);
	if (n < 10 || m[3] != 0x17 || m[9] != 0x0B)
		return -1;
	memcpy(aD, m + 10, n - 10);
	return n - 10;
	}

// the pending EM indication 17 21 {00 0C, 4 bytes, sb 13 14 15 16}: (charger 15, bars 16, charging 13, sb 14), or -1
static TInt Ind(TInt& aCharger, TInt& aBars, TInt* aCharging = 0, TInt* aNone = 0)
	{
	TUint8 m[2048];
	TInt n = Next(m);
	if (n != 32 || m[3] != 0x17 || m[9] != 0x21 || m[10] != 0x00 || m[11] != 0x0C || m[16] != 0x13 || m[20] != 0x14
	    || m[24] != 0x15 || m[28] != 0x16 || m[30] != 0x07)
		return -1;
	aCharger = m[26];
	aBars = m[31];
	if (aCharging)
		*aCharging = m[18];
	if (aNone)
		*aNone = m[22];
	return 0;
	}

int main(int, char**)
	{
	// parsers and the vibra mapping first (no files needed)
	HCHECK(HostedHwParseCapacity("0") == 0 && HostedHwParseCapacity("100") == 100 && HostedHwParseCapacity("57") == 57,
	       "capacity: 0, 100, 57");
	HCHECK(HostedHwParseCapacity("150") == 100, "capacity over 100 clamps to 100");
	HCHECK(HostedHwParseCapacity("") == -1 && HostedHwParseCapacity("abc") == -1 && HostedHwParseCapacity("-5") == -1
	       && HostedHwParseCapacity("12a") == -1 && HostedHwParseCapacity("1000") == -1 && HostedHwParseCapacity(0) == -1,
	       "capacity garbage (empty, letters, sign, 4 digits, NULL) is unknown");
	HCHECK(HostedHwParseStatus("Charging") == SYB_BAT_CHARGING && HostedHwParseStatus("Discharging") == SYB_BAT_DISCHARGING
	       && HostedHwParseStatus("Not charging") == SYB_BAT_NOT_CHARGING && HostedHwParseStatus("Full") == SYB_BAT_FULL
	       && HostedHwParseStatus("Unknown") == SYB_BAT_UNKNOWN && HostedHwParseStatus("charging") == SYB_BAT_UNKNOWN,
	       "status strings (case matters, as sysfs writes them)");
	HCHECK(HostedHwRumbleStrength(0) == 0 && HostedHwRumbleStrength(10000) == 0xFFFF && HostedHwRumbleStrength(5000) == 0x7FFF
	       && HostedHwRumbleStrength(20000) == 0xFFFF, "rumble strength: 0, full, half, over-range clamps");
	HCHECK(HostedHwRumbleLength(0) == 30000 && HostedHwRumbleLength(25) == 25 && HostedHwRumbleLength(1000000) == 30000,
	       "rumble length: until-stopped and over-long capped at 30 s");

	// fake sysfs
	hsys(SYS_mkdirat, -100, "/tmp/kn_hhw", 0755);
	hsys(SYS_mkdirat, -100, "/tmp/kn_hhw/bat", 0755);
	hsys(SYS_mkdirat, -100, "/tmp/kn_hhw/usb", 0755);
	Put("/tmp/kn_hhw/bat/capacity", "100\n");
	Put("/tmp/kn_hhw/bat/status", "Discharging\n");
	Put("/tmp/kn_hhw/usb/online", "0\n");
	Put("/tmp/kn_hhw.tab", "17 0A 0B 0A 01 02 15 04 01 00 16 04 07 07\n17 08 09 06 01 01 13 04 01 00\n");

	HCHECK(HostedBoardInit(NULL, NULL) == KErrNone, "board");
	HCHECK(HostedModemAttach("", "/tmp/kn_hhw.tab") == KErrNone, "modem attached (no HOST_* in the VM: no hardware)");
	TUint32 ch = 1 << 8 | 35;			// the SA server's channel on the 808
	Send(ch, 3, NULL, 0);
	TUint8 d[256];
	TInt n = Em0A(ch, 0x03, d);
	HCHECK(n == 10 && d[0] == 1 && d[1] == 2 && d[4] == 0x01 && d[8] == 0x07 && d[9] == 0x07,
	       "no host values yet: the table's charger 1 (none) and 7/7 bars (H-em): %d %02x %02x %02x %02x %02x", n, d[0],
	       d[1], d[4], d[8], d[9]);

	HCHECK(HostedHwInit("/tmp/kn_hhw/bat", "/tmp/kn_hhw/usb", "kn-no-such-haptics", EFalse) == KErrNone, "hw init");
	const TUint8 subs[2] = { 0x17, 0x21 };
	Send(ch, 2, subs, 2);
	HCHECK(HostedHwPoll(), "first poll hands values over");
	TInt chg = 0, bars = 0, charging = 0, none = 0;
	HCHECK(Ind(chg, bars, &charging, &none) == 0 && chg == 1 && bars == 7 && charging == 1 && none == 1,
	       "first values: 7 bars, no charger as before, but sub-block 14 {01} = not connected (the table said 00)");
	HCHECK(Delivered() == 0, "one indication only");
	n = Em0A(ch, 0x02, d);
	HCHECK(n == 6 && d[2] == 0x16 && d[4] == 0x07 && d[5] == 7, "17 0A bars from the host: 100%% -> 7");

	Put("/tmp/kn_hhw/bat/capacity", "40\n");
	HCHECK(HostedHwPoll(), "capacity change seen");
	HCHECK(Ind(chg, bars) == 0 && chg == 1 && bars == 3, "indication 17 21: 40%% -> 3 bars, no charger (%d, %d)", chg, bars);
	HCHECK(!HostedHwPoll() && Delivered() == 0, "unchanged files: no poll change, no indication");

	Put("/tmp/kn_hhw/usb/online", "1\n");
	Put("/tmp/kn_hhw/bat/status", "Charging\n");
	HCHECK(HostedHwPoll() && Ind(chg, bars, &charging, &none) == 0 && chg == 1 && bars == 3 && charging == 2 && none == 0,
	       "charger plugged: battery status 1 (ok, not low: regression 2026-11-29), charging status 2 (HWRM: charging), 14 {00}");
	n = Em0A(ch, 0x01, d);
	HCHECK(n == 6 && d[2] == 0x15 && d[4] == 1, "17 0A battery status from the host on the charger: 1 (ok)");
	TUint8 req08[12] = { 0x00, 0x00, 0x00, 0x17, 0x06, 0x00, 0x07, 0x00, 0x34, 0x08, 0x03, 0xFF };
	Send(ch, 1, req08, sizeof req08);
	TUint8 r08[2048];
	n = Next(r08);
	HCHECK(n == 20 && r08[9] == 0x09 && r08[12] == 0x13 && r08[14] == 2 && r08[16] == 0x14 && r08[18] == 0,
	       "17 08 charging status from the host: 13 {02}, 14 {00}");
	Put("/tmp/kn_hhw/bat/status", "Not charging\n");
	HCHECK(HostedHwPoll() && Ind(chg, bars, &charging) == 0 && chg == 1 && charging == 1,
	       "plugged but not charging: battery status 1, charging status 1 (HWRM: not charging)");
	Put("/tmp/kn_hhw/bat/status", "Full\n");
	Put("/tmp/kn_hhw/bat/capacity", "100\n");
	HCHECK(HostedHwPoll() && Ind(chg, bars, &charging) == 0 && chg == 1 && bars == 7 && charging == 4,
	       "full on the charger: 7 bars, battery status 1, charging status 4 (HWRM: complete)");

	Put("/tmp/kn_hhw/bat/capacity", "zz\n");
	HostedHwPoll();
	HCHECK(Delivered() == 0, "garbage capacity: bars from the table (7, as the phone has): no indication");
	Put("/tmp/kn_hhw/bat/capacity", "0\n");
	HCHECK(HostedHwPoll() && Ind(chg, bars) == 0 && bars == 1, "0%% -> 1 bar (%d)", bars);

	// missing files: the charger from the battery's status; everything missing = no values, nothing sent
	Remove("/tmp/kn_hhw/usb/online");
	Put("/tmp/kn_hhw/bat/status", "Discharging\n");
	HCHECK(HostedHwPoll() && Ind(chg, bars, &charging, &none) == 0 && chg == 3 && none == 1,
	       "online missing: Discharging -> no charger; 0%% unplugged -> battery status 3 (empty)");
	Remove("/tmp/kn_hhw/bat/capacity");
	Remove("/tmp/kn_hhw/bat/status");
	HCHECK(!HostedHwPoll() && Delivered() == 0, "all files missing: no values, no indication (defaults stay)");

	// an unsubscribed channel gets no indication
	Put("/tmp/kn_hhw/bat/capacity", "60\n");
	Send(ch, 2, NULL, 0);
	HCHECK(HostedHwPoll() && Delivered() == 0, "no subscriber: no indication");

	// vibra through the modem: 1C 67 start/stop (no FF device: mapped, not played)
	TUint8 vib[13] = { 0x00, 0x00, 0x00, 0x1C, 0x07, 0x00, 0x23, 0x00, 0x44, 0x67, 0x40, 50, 0x01 };
	Send(ch, 1, vib, sizeof vib);
	TUint8 m[2048];
	n = Next(m);
	HCHECK(n == 12 && m[9] == 0x68 && m[10] == 0, "1C 67 -> 1C 68 {00} (OK)");
	TUint32 cnt = 0;
	TBool on = EFalse;
	TUint16 st = 0, len = 0;
	HostedHwVibraState(cnt, on, st, len);
	HCHECK(cnt == 1 && on && st == HostedHwRumbleStrength(5000) && len == 30000, "vibra on 50%%: strength %u length %u", st, len);
	vib[11] = 0;
	vib[12] = 0x04;
	Send(ch, 1, vib, sizeof vib);
	Drain();
	HostedHwVibraState(cnt, on, st, len);
	HCHECK(cnt == 2 && !on, "vibra stop");
	return htest_done();
	}

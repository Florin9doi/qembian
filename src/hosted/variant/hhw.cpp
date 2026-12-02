// Hosted EKA2: the Linux phone's own hardware behind the fake modem's host hooks (docs/hosted-eka2/phone-services.md
// rows #2 and #3). The modem core decodes what the Symbian side asks for (syborg_modem_core.c: vibra from ISI 1C 9E /
// 1C 67, battery and charger for the EM server 0x17); this file talks to Linux:
//   vibra   the evdev device whose name is HOST_HAPTICS (EVIOCGNAME over /dev/input/event*): one FF_RUMBLE effect,
//           uploaded (EVIOCSFF, 32-bit struct ff_effect: 44 bytes) and played/stopped with EV_FF writes
//   power   HOST_BATTERY/capacity and /status, HOST_CHARGER/online (sysfs power_supply), read every 2 s by a host
//           thread; a change goes to the modem (HostedModemSetPower), which sends the EM indication
// Paths come from the host profile (platform/hosts/<id>.toml -> HOST_* by tools/hosted/device-bundle.py --host). A
// missing file or device is logged once and leaves the defaults (the reply table's 7/7 bars, no charger: H-em).
// Original work for qembian.

#include <kernel/kern_priv.h>
extern "C" {
#define SYBMODEM_HOSTED
#include "syborg_modem_core.h"
}

extern void HostedModemSetPower(const SybModemPower* aPower);	// hmodem.cpp: under the modem lock

enum { KORdOnly = 0, KORdWr = 2, KOCloExec = 0x80000 };

// ---- configuration
static char BatDir[160], ChgDir[160];
static TBool PowerConfigured;
static TUint32 Missing;				// files already reported missing or unreadable (bit per file)
static SybModemPower Last = { -1, -1, SYB_BAT_UNKNOWN };
static TBool LastValid;
static volatile TInt PollSeq, PollTid;

static void CopyStr(char* aDst, TInt aMax, const char* aSrc)
	{
	TInt i = 0;
	for (; aSrc && aSrc[i] && i < aMax - 1; ++i)
		aDst[i] = aSrc[i];
	aDst[i] = 0;
	}

// ---- sysfs: one small text file, NUL-terminated, trailing newline/blanks cut; -1 if it cannot be read
static TInt ReadSmall(const char* aDir, const char* aName, char* aOut, TInt aMax)
	{
	char path[200];
	hsnprintf(path, sizeof path, "%s/%s", aDir, aName);
	TInt fd = hsys(SYS_openat, -100, path, KORdOnly | KOCloExec, 0);
	if (fd < 0)
		return -1;
	TInt n = hsys(SYS_read, fd, aOut, aMax - 1);
	hsys(SYS_close, fd);
	if (n < 0)
		return -1;
	while (n > 0 && (aOut[n - 1] == '\n' || aOut[n - 1] == ' ' || aOut[n - 1] == '\r' || aOut[n - 1] == '\t'))
		--n;
	aOut[n] = 0;
	return n;
	}

// "57" -> 57; anything else (empty, letters, sign, more than 3 digits) -> -1. Clamped to 0..100.
TInt HostedHwParseCapacity(const char* aText)
	{
	if (!aText || !*aText)
		return -1;
	TInt v = 0, n = 0;
	for (; *aText; ++aText, ++n)
		{
		if (*aText < '0' || *aText > '9' || n == 3)
			return -1;
		v = v * 10 + (*aText - '0');
		}
	return v > 100 ? 100 : v;
	}

// power_supply "status" (Documentation/ABI/testing/sysfs-class-power) -> SYB_BAT_*
TInt HostedHwParseStatus(const char* aText)
	{
	if (!aText)
		return SYB_BAT_UNKNOWN;
	if (!strcmp(aText, "Charging"))
		return SYB_BAT_CHARGING;
	if (!strcmp(aText, "Discharging"))
		return SYB_BAT_DISCHARGING;
	if (!strcmp(aText, "Not charging"))
		return SYB_BAT_NOT_CHARGING;
	if (!strcmp(aText, "Full"))
		return SYB_BAT_FULL;
	return SYB_BAT_UNKNOWN;
	}

static void Report(TInt aBit, const char* aDir, const char* aName, const char* aWhy)
	{
	if (Missing & (1u << aBit))
		return;
	Missing |= 1u << aBit;
	hprintf("HHW: %s/%s %s: keeping the default\n", aDir, aName, aWhy);
	}

// read the host's battery/charger now; ETrue and *aOut when there is at least one value
static TBool ReadPower(SybModemPower& aOut)
	{
	char t[48];
	aOut.capacity = -1;
	aOut.charger = -1;
	aOut.status = SYB_BAT_UNKNOWN;
	if (BatDir[0])
		{
		if (ReadSmall(BatDir, "capacity", t, sizeof t) < 0)
			Report(0, BatDir, "capacity", "missing");
		else if ((aOut.capacity = HostedHwParseCapacity(t)) < 0)
			Report(1, BatDir, "capacity", "not a percentage");
		if (ReadSmall(BatDir, "status", t, sizeof t) < 0)
			Report(2, BatDir, "status", "missing");
		else
			aOut.status = HostedHwParseStatus(t);
		}
	if (ChgDir[0])
		{
		if (ReadSmall(ChgDir, "online", t, sizeof t) < 0)
			Report(3, ChgDir, "online", "missing");
		else if (!strcmp(t, "0") || !strcmp(t, "1"))
			aOut.charger = t[0] - '0';
		else
			Report(4, ChgDir, "online", "not 0/1");
		}
	if (aOut.charger < 0 && aOut.status != SYB_BAT_UNKNOWN)	// no charger file: the battery's status tells
		aOut.charger = aOut.status == SYB_BAT_CHARGING || aOut.status == SYB_BAT_FULL ? 1 : 0;
	return aOut.capacity >= 0 || aOut.charger >= 0;
	}

// one poll: the modem hears of a change (and of the first values). ETrue if something changed. Tests call it
// directly; the poll thread every 2 s.
TBool HostedHwPoll()
	{
	if (!PowerConfigured)
		return EFalse;
	SybModemPower p;
	if (!ReadPower(p))
		return EFalse;
	if (LastValid && p.capacity == Last.capacity && p.charger == Last.charger && p.status == Last.status)
		return EFalse;
	Last = p;
	LastValid = ETrue;
	hprintf("HHW: power supply: capacity %d%%, charger %d, status %d\n", p.capacity, p.charger, p.status);
	HostedModemSetPower(&p);
	return ETrue;
	}

static int PollThread(void*)
	{
	hsys(SYS_prctl, 15 /* PR_SET_NAME */, "h-hwpoll");
	for (;;)
		{
		TInt seq = __atomic_load_n(&PollSeq, __ATOMIC_SEQ_CST);
		HostedHwPoll();
		hpfutex_wait_us(&PollSeq, seq, 2000000);
		}
	}

// ---- vibra: evdev force feedback
static TInt HapticsFd = -1;
static TInt EffectId = -1;
static TUint32 VibraCount;
static TUint16 LastStrength, LastLength;
static TBool LastOn;

static const TUint32 KEviocsff = 0x40000000u | 44u << 16 | 'E' << 8 | 0x80;	// _IOW('E', 0x80, struct ff_effect)
static TUint32 Eviocgname(TUint32 aLen) { return 0x80000000u | aLen << 16 | 'E' << 8 | 0x06; }
enum { KEvFf = 0x15, KFfRumble = 0x50 };
static const TUint16 KMaxMs = 30000;		// a "until stopped" vibration ends here even if the stop never comes

static TInt OpenHaptics(const char* aName)
	{
	for (TInt i = 0; i < 64; ++i)
		{
		char path[32], name[128];
		hsnprintf(path, sizeof path, "/dev/input/event%d", i);
		TInt fd = hsys(SYS_openat, -100, path, KORdWr | KOCloExec, 0);
		if (fd < 0)
			continue;
		TInt n = hsys(SYS_ioctl, fd, Eviocgname(sizeof name), name);
		if (n > 0 && n <= (TInt)sizeof name)
			{
			name[n < (TInt)sizeof name ? n : (TInt)sizeof name - 1] = 0;	// n counts the NUL (when it fits)
			if (!strcmp(name, aName))
				{
				hprintf("HHW: vibra: %s (\"%s\")\n", path, aName);
				return fd;
				}
			}
		hsys(SYS_close, fd);
		}
	hprintf("HHW: vibra: no evdev device named \"%s\": vibration is not played\n", aName);
	return -1;
	}

// magnitude 0..10000 -> FF strength 0..0xFFFF; ms 0 (until stopped) or over the cap -> the cap
TUint16 HostedHwRumbleStrength(TUint32 aMagnitude)
	{
	return (TUint16)((aMagnitude > 10000 ? 10000 : aMagnitude) * 0xFFFFu / 10000);
	}

TUint16 HostedHwRumbleLength(TUint32 aMs)
	{
	return (TUint16)(aMs == 0 || aMs > KMaxMs ? KMaxMs : aMs);
	}

void HostedHwVibra(const SybModemVibra* aV)
	{
	++VibraCount;
	LastOn = aV->on;
	if (aV->on)
		{
		LastStrength = HostedHwRumbleStrength(aV->magnitude);
		LastLength = HostedHwRumbleLength(aV->ms);
		}
	if (HapticsFd < 0)
		return;
	struct { TUint32 iSec, iUsec; TUint16 iType, iCode; TInt32 iValue; } ev = { 0, 0, KEvFf, 0, 0 };
	if (aV->on)
		{
		TUint8 e[44];		// struct ff_effect, 32-bit layout
		memset(e, 0, sizeof e);
		*(TUint16*)(e + 0) = KFfRumble;
		*(TInt16*)(e + 2) = (TInt16)EffectId;		// -1: a new effect; else this one is updated
		*(TUint16*)(e + 10) = LastLength;			// replay.length (ms)
		*(TUint16*)(e + 16) = LastStrength;			// u.rumble.strong_magnitude
		*(TUint16*)(e + 18) = LastStrength;			// u.rumble.weak_magnitude
		TInt r = hsys(SYS_ioctl, HapticsFd, KEviocsff, e);
		if (r < 0)
			{
			hprintf("HHW: vibra: EVIOCSFF failed (%d)\n", r);
			return;
			}
		EffectId = *(TInt16*)(e + 2);
		ev.iValue = 1;
		}
	else if (EffectId < 0)
		return;
	ev.iCode = (TUint16)EffectId;
	hsys(SYS_write, HapticsFd, &ev, sizeof ev);
	}

// tests: what the last vibra command became
void HostedHwVibraState(TUint32& aCount, TBool& aOn, TUint16& aStrength, TUint16& aLength)
	{
	aCount = VibraCount;
	aOn = LastOn;
	aStrength = LastStrength;
	aLength = LastLength;
	}

// set-up (before boot): NULL/empty = that service off. aThread: poll the power supply every 2 s (tests poll by hand).
TInt HostedHwInit(const char* aBattery, const char* aCharger, const char* aHaptics, TBool aThread)
	{
	CopyStr(BatDir, sizeof BatDir, aBattery);
	CopyStr(ChgDir, sizeof ChgDir, aCharger);
	PowerConfigured = BatDir[0] || ChgDir[0];
	Missing = 0;
	LastValid = EFalse;
	if (aHaptics && aHaptics[0] && HapticsFd < 0)
		HapticsFd = OpenHaptics(aHaptics);
	if (PowerConfigured)
		hprintf("HHW: power supply: battery %s, charger %s\n", BatDir[0] ? BatDir : "-", ChgDir[0] ? ChgDir : "-");
	if (PowerConfigured && aThread && !PollTid)
		{
		TAny* stack = hmmap(0, 0x8000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (HMAP_FAILED(stack) || hthread(&PollThread, NULL, stack, 0x8000, &PollTid) < 0)
			return KErrNoMemory;
		}
	return KErrNone;
	}

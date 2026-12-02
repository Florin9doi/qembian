// kn_light: the hosted light device (src/hosted/variant/hlight.cpp) without a phone ROM: the display level goes to a
// fake host backlight (a temporary directory with brightness and max_brightness, as /sys/class/backlight/<x>),
// scaled to max_brightness; other targets and repeated values write nothing; the panel power without a GL channel
// is only logged; without a backlight directory every change is only logged. docs/hosted-eka2/phone-services.md #1.
#include "../include/hosted_layout.h"
#include <kernel/kern_priv.h>
#include "syborg_light.h"

extern TInt HostedBoardInit(const char* aBoardConfig, const char* aRofsImage);
extern TInt HostedLightAttach(const char* aBacklightDir);
extern TUint32 HostedIoRead(TUint32 aAddr);
extern void HostedIoWrite(TUint32 aAddr, TUint32 aValue);
extern TUint32 HostedLightWrites, HostedLightLastHost;

static const TUint32 KLight = HOSTED_IO_BASE + 0x1d800;		// KHwBaseSensor + 0x800, as the stand-in reaches it

static TUint32 Rd(TInt aReg) { return HostedIoRead(KLight + (aReg << 2)); }
static void Wr(TInt aReg, TUint32 aV) { HostedIoWrite(KLight + (aReg << 2), aV); }

static void WriteFile(const char* aPath, const char* aText)
	{
	TInt fd = hsys(SYS_openat, -100, aPath, 0x41 | 0x200 /* O_WRONLY|O_CREAT|O_TRUNC */, 0644);
	hsys(SYS_write, fd, aText, strlen(aText));
	hsys(SYS_close, fd);
	}

static TInt ReadFile(const char* aPath)
	{
	char b[24];
	TInt fd = hsys(SYS_openat, -100, aPath, 0, 0);
	if (fd < 0)
		return -1;
	TInt n = hsys(SYS_read, fd, b, sizeof(b) - 1);
	hsys(SYS_close, fd);
	TInt v = 0;
	for (TInt i = 0; i < n && b[i] >= '0' && b[i] <= '9'; ++i)
		v = v * 10 + (b[i] - '0');
	return n > 0 ? v : -1;
	}

int main(int, char**)
	{
	const char* dir = "/tmp/kn_light";
	hsys(SYS_mkdirat, -100, dir, 0755);
	WriteFile("/tmp/kn_light/max_brightness", "1023\n");
	WriteFile("/tmp/kn_light/brightness", "777\n");
	HCHECK(HostedBoardInit(NULL, NULL) == KErrNone, "board");

	// the scaling helper (shared with QEMU)
	HCHECK(syborg_light_scale(0, 1023) == 0 && syborg_light_scale(255, 1023) == 1023 && syborg_light_scale(128, 1023) == 514,
	       "scale: 0 -> 0, 255 -> max, 128 -> 514 of 1023 (%u)", syborg_light_scale(128, 1023));
	HCHECK(syborg_light_scale(1, 100) == 1 && syborg_light_scale(300, 1023) == 1023 && syborg_light_scale(10, 0) == 0,
	       "scale: a lit level never maps to 0, levels past 255 clamp, max 0 stays 0");

	HCHECK(HostedLightAttach(dir) == KErrNone, "light device attached with backlight %s", dir);
	HCHECK(Rd(SYBORG_LIGHT_R_ID) == SYBORG_ID_LIGHT, "ID register %08x", Rd(SYBORG_LIGHT_R_ID));
	HCHECK(Rd(SYBORG_LIGHT_R_TARGETS) == 16 && Rd(SYBORG_LIGHT_R_MAX) == 255 && Rd(SYBORG_LIGHT_R_POWER) == 1,
	       "TARGETS 16, MAX 255, POWER 1 at reset");
	HCHECK(Rd(SYBORG_LIGHT_R_LEVEL) == 255 && ReadFile("/tmp/kn_light/brightness") == 777,
	       "reset level 255; the host backlight untouched until the phone sets a level");

	Wr(SYBORG_LIGHT_R_LEVEL + SYBORG_LIGHT_DISPLAY, 128);
	HCHECK(ReadFile("/tmp/kn_light/brightness") == 514 && Rd(SYBORG_LIGHT_R_LEVEL) == 128,
	       "display level 128 -> brightness 514 (%d)", ReadFile("/tmp/kn_light/brightness"));
	HCHECK(Rd(SYBORG_LIGHT_R_SEQ) == 1, "SEQ counts the change");
	TUint32 w = HostedLightWrites;
	Wr(SYBORG_LIGHT_R_LEVEL + SYBORG_LIGHT_DISPLAY, 128);
	HCHECK(HostedLightWrites == w && Rd(SYBORG_LIGHT_R_SEQ) == 1, "the same level again writes nothing");
	Wr(SYBORG_LIGHT_R_LEVEL + SYBORG_LIGHT_KEYPAD, 40);
	HCHECK(HostedLightWrites == w && ReadFile("/tmp/kn_light/brightness") == 514 && Rd(SYBORG_LIGHT_R_LEVEL + 1) == 40,
	       "another target (keypad) is kept, not written to the display backlight");
	Wr(SYBORG_LIGHT_R_LEVEL + SYBORG_LIGHT_DISPLAY, 999);
	HCHECK(ReadFile("/tmp/kn_light/brightness") == 1023 && Rd(SYBORG_LIGHT_R_LEVEL) == 255, "a level past 255 is 255: full brightness");
	Wr(SYBORG_LIGHT_R_LEVEL + SYBORG_LIGHT_DISPLAY, 1);
	HCHECK(ReadFile("/tmp/kn_light/brightness") == 4, "level 1 -> 4 of 1023 (%d)", ReadFile("/tmp/kn_light/brightness"));
	Wr(SYBORG_LIGHT_R_LEVEL + SYBORG_LIGHT_DISPLAY, 0);
	HCHECK(ReadFile("/tmp/kn_light/brightness") == 0 && HostedLightLastHost == 0, "level 0 -> brightness 0");

	// the panel power: no GL channel in this test (logged), the register follows
	TUint32 seq = Rd(SYBORG_LIGHT_R_SEQ);
	Wr(SYBORG_LIGHT_R_POWER, 0);
	HCHECK(Rd(SYBORG_LIGHT_R_POWER) == 0 && Rd(SYBORG_LIGHT_R_SEQ) == seq + 1, "POWER off");
	Wr(SYBORG_LIGHT_R_POWER, 7);
	HCHECK(Rd(SYBORG_LIGHT_R_POWER) == 1, "any non-zero POWER is on");

	// a backlight directory without max_brightness, and none at all: only logged, nothing written
	w = HostedLightWrites;
	HCHECK(HostedLightAttach("/tmp/kn_light_missing") == KErrNone, "attach with an unreadable backlight directory");
	Wr(SYBORG_LIGHT_R_LEVEL, 50);
	HCHECK(HostedLightWrites == w, "unreadable backlight: the level is only logged");
	HCHECK(HostedLightAttach(NULL) == KErrNone, "attach without HOST_BACKLIGHT");
	Wr(SYBORG_LIGHT_R_LEVEL, 60);
	HCHECK(HostedLightWrites == w && Rd(SYBORG_LIGHT_R_LEVEL) == 60, "no HOST_BACKLIGHT: a no-op that logs");
	return htest_done();
	}

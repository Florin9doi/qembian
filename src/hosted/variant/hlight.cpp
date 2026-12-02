// Hosted EKA2: the syborg light device (QEMU: src/qemu-syborg/hw/arm/syborg_light.c, registers in syborg_light.h)
// on the Linux phone. The lightldd stand-in writes the levels and the panel power (docs/research/
// 808-salights-lightdrv.md); here the display's level (target 0) goes to the host backlight, HOST_BACKLIGHT/brightness,
// scaled to HOST_BACKLIGHT/max_brightness (read once at attach), and the panel power goes to the GL server, which
// blanks the panel with --kms (hgl.cpp HostedGlPanelPower; glserver kms_panel). Without HOST_BACKLIGHT (the test VM,
// a PC) a change is only logged. The host profile sets HOST_BACKLIGHT (platform/hosts/<id>.toml [host] backlight,
// tools/hosted/device-bundle.py --host). docs/hosted-eka2/phone-services.md #1. Original work.
#include "../include/hosted_layout.h"
#include <kernel/kern_priv.h>
#include "syborg_light.h"

extern TInt HostedIoAttach(TUint32 aBase, TUint32 aSize, TUint32 (*aRead)(TAny*, TUint32),
                           void (*aWrite)(TAny*, TUint32, TUint32), TAny* aCtx);
extern TBool HostedGlPanelPower(TBool aOn);

static const TUint32 KLightIo = HOSTED_IO_BASE + (SYBORG_LIGHT_PHYS - 0xC0000000u);	// KHwBaseSensor + 0x800

static TUint32 Level[SYBORG_LIGHT_TARGETS];
static TUint32 Power = 1, Seq;
static char Dir[192];					// the host backlight directory ("" = none)
static TUint32 HostMax;					// its max_brightness
TUint32 HostedLightWrites;				// brightness values written to the host (tests)
TUint32 HostedLightLastHost;			// the last one

static TInt ReadNumber(const char* aPath, TUint32& aValue)
	{
	TInt fd = hsys(SYS_openat, -100, aPath, 0 /* O_RDONLY */, 0);
	if (fd < 0)
		return fd;
	char b[24];
	TInt n = hsys(SYS_read, fd, b, sizeof(b) - 1);
	hsys(SYS_close, fd);
	if (n <= 0)
		return -1;
	TUint32 v = 0;
	TInt i = 0;
	for (; i < n && b[i] >= '0' && b[i] <= '9'; ++i)
		v = v * 10 + (b[i] - '0');
	if (!i)
		return -1;
	aValue = v;
	return 0;
	}

static void WriteHost(TUint32 aLevel)
	{
	if (!Dir[0])
		{
		hprintf("HOSTED: light: display level %u (no HOST_BACKLIGHT: not shown)\n", aLevel);
		return;
		}
	char path[224];
	hsnprintf(path, sizeof(path), "%s/brightness", Dir);
	const TUint32 v = syborg_light_scale(aLevel, HostMax);
	char b[16];
	TInt n = hsnprintf(b, sizeof(b), "%u\n", v);
	TInt fd = hsys(SYS_openat, -100, path, 1 /* O_WRONLY */, 0);
	TInt w = fd >= 0 ? hsys(SYS_write, fd, b, n) : fd;
	if (fd >= 0)
		hsys(SYS_close, fd);
	++HostedLightWrites;
	HostedLightLastHost = v;
	hprintf("HOSTED: light: display level %u -> %s = %u/%u%s\n", aLevel, path, v, HostMax, w == n ? "" : " (write failed)");
	}

static TUint32 LightRead(TAny*, TUint32 aOff)
	{
	const TUint32 r = aOff >> 2;
	if (r >= SYBORG_LIGHT_R_LEVEL && r < SYBORG_LIGHT_R_LEVEL + SYBORG_LIGHT_TARGETS)
		return Level[r - SYBORG_LIGHT_R_LEVEL];
	switch (r)
		{
	case SYBORG_LIGHT_R_ID: return SYBORG_ID_LIGHT;
	case SYBORG_LIGHT_R_TARGETS: return SYBORG_LIGHT_TARGETS;
	case SYBORG_LIGHT_R_POWER: return Power;
	case SYBORG_LIGHT_R_SEQ: return Seq;
	case SYBORG_LIGHT_R_MAX: return SYBORG_LIGHT_MAX;
	default: return 0;
		}
	}

// called by the stand-in's request (a nanothread; rare: a light command), so the file write happens right here
static void LightWrite(TAny*, TUint32 aOff, TUint32 aValue)
	{
	const TUint32 r = aOff >> 2;
	if (r >= SYBORG_LIGHT_R_LEVEL && r < SYBORG_LIGHT_R_LEVEL + SYBORG_LIGHT_TARGETS)
		{
		const TUint32 v = aValue > SYBORG_LIGHT_MAX ? SYBORG_LIGHT_MAX : aValue;
		const TUint32 t = r - SYBORG_LIGHT_R_LEVEL;
		if (Level[t] == v)
			return;
		Level[t] = v;
		++Seq;
		if (t == SYBORG_LIGHT_DISPLAY)
			WriteHost(v);
		return;
		}
	if (r == SYBORG_LIGHT_R_POWER)
		{
		const TUint32 v = aValue ? 1 : 0;
		if (Power == v)
			return;
		Power = v;
		++Seq;
		const TBool asked = HostedGlPanelPower(v);
		hprintf("HOSTED: light: panel %s%s\n", v ? "on" : "off", asked ? "" : " (no GL channel: backlight only)");
		}
	}

// aBacklightDir: the host's backlight class directory; NULL = HOST_BACKLIGHT (absent: changes are only logged)
TInt HostedLightAttach(const char* aBacklightDir)
	{
	const char* d = aBacklightDir ? aBacklightDir : hgetenv("HOST_BACKLIGHT");
	Dir[0] = 0;
	HostMax = 0;
	for (TInt i = 0; i < SYBORG_LIGHT_TARGETS; ++i)
		Level[i] = SYBORG_LIGHT_MAX;
	Power = 1;
	Seq = 0;
	if (d && d[0])
		{
		char path[224];
		hsnprintf(path, sizeof(path), "%s/max_brightness", d);
		if (ReadNumber(path, HostMax) == 0 && HostMax)
			hsnprintf(Dir, sizeof(Dir), "%s", d);
		hprintf("HOSTED: light: host backlight %s, max_brightness %u%s\n", d, HostMax,
				Dir[0] ? "" : " (unreadable: changes are only logged)");
		}
	else
		hprintf("HOSTED: light: no HOST_BACKLIGHT, changes are only logged\n");
	return HostedIoAttach(KLightIo, SYBORG_LIGHT_SIZE, &LightRead, &LightWrite, NULL);
	}

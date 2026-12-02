// LightLdd.ldd stand-in (see tablestub.h). "LightDrv" is the backlight driver used by SALightsService (SAServer)
// for the display/keypad lights behind HWRM. Without the driver pair SALightsService leaves -5, HWRM's light plugin
// is never created and SysAp shows "Feature not supported".
//
// Two protocol variants, declared per phone ([[standins]] config, board config "lightldd.api"):
//   (none)  hack H-lightdrv: every request completes at once with KErrNone, controls return 0, nothing is driven
//           (the N95 and the other phones whose LightDrv contract is not known yet)
//   sa      Belle's SALightsService requests (salights.h; docs/research/808-salights-lightdrv.md), with
//           "lightldd.display" (the service's display target id, the 808: 13) and "lightldd.full" (the brightness
//           value that is full level, the 808: 20, Settings' maximum): each light command sets that target's level on the syborg light device (syborg_light.h; QEMU logs it, the hosted
//           board drives the Linux phone's backlight). The display target at level 0 also powers the panel off
//           (POWER = 0: the hosted board blanks it), any lit level powers it on. Requests still complete with
//           KErrNone at once.
#include "tablestub.h"
#include "boardconfig.h"
#include "salights.h"

// the syborg light device: the upper half of the accelerometer's page (src/qemu-syborg/hw/arm/syborg_light.h;
// tests/light_device_test.py keeps these numbers equal to it)
static const TUint32 KHwBaseLight = KHwBaseSensor + 0x800;
static const TUint32 KLightId = 0xc51d0050u;
enum { ELightRId = 0, ELightRPower = 2, ELightRLevel = 16 };
static const TInt KLightTargets = 16;
static const TInt KLightDisplay = 0;		// device target 0 = the primary display (the service's target id 0)

static TInt Api = -1;						// -1 not read yet, 0 table stub, 1 SALightsService
static SaLights::TConfig Cfg = { -1, 100 };

static TInt LightRequest(DThread* aClient, TInt aReq, const TUint32* aArgs, TInt)
	{
	if (Api < 0)
		{
		char v[8];
		Api = BoardConfig("lightldd.api", v, sizeof(v)) == 2 && v[0] == 's' && v[1] == 'a' ? 1 : 0;
		TUint32 id = Api ? ReadReg(KHwBaseLight, ELightRId) : 0;
		Kern::Printf("SYBLIGHT: api %s, device id %08x%s", Api ? "sa" : "table stub", id,
					 Api && id != KLightId ? " (no light device: nothing is driven)" : "");
		if (Api && id != KLightId)
			Api = 0;
		Cfg.iDisplay = BoardConfigInt("lightldd.display", -1);
		Cfg.iFull = BoardConfigInt("lightldd.full", 100);
		if (Api)
			Kern::Printf("SYBLIGHT: display target id %d, full level at %d", Cfg.iDisplay, Cfg.iFull);
		}
	if (!Api)
		return KStubNotHandled;
	TUint32 w[4] = {0, 0, 0, 0};
	const TInt n = SaLights::ArgBytes(aReq);
	TInt rr = KErrNone;
	if (n && aArgs[1])
		rr = Kern::ThreadRawRead(aClient, (const TAny*)aArgs[1], w, n);
	SaLights::TLightOp op;
	const unsigned words[4] = { w[0], w[1], w[2], w[3] };
	if (rr != KErrNone || !SaLights::Decode(aReq, aArgs[0], words, Cfg, op))
		{
		Kern::Printf("SYBLIGHT: request %d target %d not decoded (read %d) [%08x %08x %08x %08x]", aReq, aArgs[0], rr,
					 w[0], w[1], w[2], w[3]);
		return KStubNotHandled;
		}
	if (op.iLevel >= 0 && op.iTarget < KLightTargets)
		{
		WriteReg(KHwBaseLight, ELightRLevel + op.iTarget, op.iLevel);
		if (op.iTarget == KLightDisplay)
			WriteReg(KHwBaseLight, ELightRPower, op.iLevel ? 1 : 0);
		}
	Kern::Printf("SYBLIGHT: %s target %d (device %d) level %d%s [%08x %08x %08x %08x]", op.iName, aArgs[0], op.iTarget, op.iLevel,
				 op.iBlink ? " (blink shown lit)" : "", w[0], w[1], w[2], w[3]);
	return KErrNone;
	}

NO_CONTROLS
TABLE_STUB_LDD_HOOK("LightDrv", KCtl, LightRequest)

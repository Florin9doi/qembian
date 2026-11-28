// custom.ldd stand-in (see tablestub.h): EStart's start-up handshake with Nokia's Custom driver.
// Two interfaces; the device profile declares which one ([[standins]] custom config = { api = 1 } ->
// board config "custom.api", default 2):
//   2.0 (N95, 9.2): controls. DoControl 32 must give 0/1, 2 a flag, 1 the startup mode
//                   (4/5 = reset path).
//   1.0 (N73, 9.1): requests (the driver is an ISA client and gets the answers from the modem):
//                   request 0 {}            start-up sync: complete KErrNone
//                   control 1 -> TInt       flag (0)
//                   request 1 {TInt* mode}  start-up mode, written then completed; EStart waits 5 s,
//                                           then takes mode 10; 4/5 = reset path, 0 = normal
//                   (EStart.exe 0xf825a642.. in RM-132 v3.0717; docs/devices/nokia-n73-rm132)
// 2.0 also: control 1024 {TInt* index, TDes8* out (max 9)}: flash chip entry <index> (8 bytes), KErrArgument
//   after the last. EInfoServer's einfoflashtypeplugin.dll (0x808aa672 in RM-320 35.0.001) loops the index
//   from 0 until KErrArgument and appends a 12-byte 0x9D subblock per entry to its PN_EPOC_INFO answer (62/0C,
//   which the modem's ADL server puts into the 6F/01 answer for a flasher). Bug 2026-11-25: the stand-in
//   answered 0 for every index, the plugin appended 255 entries and EInfoServer died (USER 23, descriptor
//   overflow). Entries come from the profile: config custom.flash = 16 hex digits per entry, concatenated
//   (N95 8GB: one entry, Samsung 0xEC device 0x40 [V: the RM-320 capture's 6F/21], byte layout [I]); none
//   declared = an empty list. docs/research/n95-cmt-pc-port.md
#include "tablestub.h"
static const SStubCtl KCtl[] =
	{
	{ 32, EWriteInt, 0, 0, 0 },	// EStart: value must be 0 or 1 to continue normally
	{ 2, EWriteInt, 0, 0, 0 },	// EStart: flag; non-zero triggers extra handling
	{ 1, EWriteInt, 0, 0, 0 },	// EStart: startup mode (2.0) / flag (1.0); 4 or 5 would take the reset path
	};

#include "boardconfig.h"

static TInt CustomReq(DThread* aClient, TInt aReq, const TUint32* aArgs, TInt)
	{
	if (BoardConfigInt("custom.api", 2) != 1)
		return KStubNotHandled;			// 2.0: requests stay pending as before
	if (aReq == 0)
		return KErrNone;
	if (aReq == 1)
		{
		const TInt KStartupModeNormal = 0;
		return Kern::ThreadRawWrite(aClient, (TAny*)aArgs[0], &KStartupModeNormal, sizeof(TInt));
		}
	return KStubNotHandled;
	}

static TInt HexNibble(char c)
	{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
	}

static TInt CustomCtl(DThread* aClient, TInt aFn, TAny*, TAny* a2, const TUint32* aWords)
	{
	const TInt KFlashTypeEntry = 1024;
	if (aFn != KFlashTypeEntry || BoardConfigInt("custom.api", 2) != 2)
		return KStubNotHandled;
	char cfg[128];
	TInt n = BoardConfig("custom.flash", cfg, sizeof(cfg));
	TUint index = aWords[0];
	if (n <= 0 || index >= (TUint)(n / 16))
		return KErrArgument;				// end of the list
	TBuf8<8> entry;
	for (TInt i = 0; i < 8; ++i)
		{
		TInt hi = HexNibble(cfg[index * 16 + i * 2]), lo = HexNibble(cfg[index * 16 + i * 2 + 1]);
		if (hi < 0 || lo < 0)
			return KErrArgument;
		entry.Append((TUint8)(hi << 4 | lo));
		}
	return Kern::ThreadDesWrite(aClient, a2, entry, 0);
	}

TABLE_STUB_LDD_HOOKS("Custom", KCtl, EFalse, CustomReq, CustomCtl)

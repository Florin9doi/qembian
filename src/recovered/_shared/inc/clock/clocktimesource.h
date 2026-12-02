// Clock time-source plug-in API of the 808 (Belle FP2 113.010.1508): the interface between clockserver.exe and its
// ECom time-source plug-ins (only one in the ROM: clocknitzplugin.dll). Our own declarations from the binaries.
//
// RECOVERED DECLARATION: clocktimesourceinterface.dll (XIP 0x816fe648) ord1 NewL @0x816fe714 (ECom
// CreateImplementationL(uid, offset 0x0c), observer stored at +0x04), ord3 = destructor (imported by the plug-in,
// thunk 0x81700538), ord4 @0x816fe768 destructor body, ord2 @0x816fe77e deleting destructor, ord5 @0x816fe81c =
// typeinfo, ord6 @0x816fe844 = typeinfo name (data, not code). Vtable slots from the plug-in's vtable 0x81700bec and
// clockserver's calls in FUN_816fcb8e (slot 3 = +0x0c with attributes 0, 2, 1; slot 5 = +0x14 the plug-in UID) and
// FUN_816fc8b6 (+0x14 compared with the requested protocol UID).
#ifndef RECOVERED_CLOCK_CLOCKTIMESOURCE_H
#define RECOVERED_CLOCK_CLOCKTIMESOURCE_H

#include <e32base.h>

// ECom interface UID of a time-source plug-in (ecom.json: clocknitzplugin interfaces[0].uid).
const TUid KClockTimeSourceInterfaceUid = { 0x200159a7 };
// The NITZ plug-in's implementation UID; clockserver special-cases it in FUN_816fc8b6 (state 1 published when it
// is activated) and the clients activate it by this UID.
const TUid KClockNitzPluginImplUid = { 0x200159a5 };

// Attribute passed to GetTimeInformationL (clockserver asks 0, then 2, then 1).
enum TClockTimeAttribute
	{
	EClockTimeAttrUtcTime = 0,		// the UTC date and time (TDateTime at +0x00)
	EClockTimeAttrDstOffset = 1,	// daylight-saving offset, minutes, at +0x20 (-1 = not known)
	EClockTimeAttrTzOffset = 2		// time-zone offset incl. DST, minutes, at +0x1c (-1 = not known)
	};

// The block clockserver hands to every GetTimeInformationL call: 0x24 bytes, User::AllocL in FUN_816fcb8e,
// initialised as TDateTime(1980, EFebruary? (month 1), 1 ...) = {0x7bc, 0, 1, 0, 0, 0, 0}, then +0x1c / +0x20 = 0.
struct TClockTimeInfo
	{
	TDateTime iUtcDateTime;	// +0x00 (28 bytes)
	TInt iTimeZoneOffset;	// +0x1c minutes east of UTC, DST included
	TInt iDstOffset;		// +0x20 minutes
	};

class CClockTimeSourceInterface;

// Observer = clockserver's main object (+0x04 of the plug-in). Slot 0: called by the plug-in when new time
// information is available (plug-in FUN_817008ca: (*observer->vptr[0])(observer, plugin)); clockserver then
// pulls the three attributes (FUN_816fcb8e).
class MClockTimeSourceObserver
	{
public:
	virtual void NotifyTimeChangeL(CClockTimeSourceInterface& aPlugin) = 0;	// slot 0
	};

// Layout: +0x00 vptr, +0x04 iObserver, +0x08 (unused by the base), +0x0c iDtorIDKey (ECom), +0x10.. derived.
class CClockTimeSourceInterface : public CBase
	{
public:
	// ord1: CreateImplementationL(aImplUid, _FOff(iDtorIDKey) = 0x0c); iObserver = aObserver.
	IMPORT_C static CClockTimeSourceInterface* NewL(const TUid& aImplUid, MClockTimeSourceObserver* aObserver);
	// ord3/ord4 (destructor), ord2 (deleting destructor): REComSession::DestroyedImplementation(iDtorIDKey).
	IMPORT_C virtual ~CClockTimeSourceInterface();						// slots 0, 1
	// slot 2: CBase::Extension_ (0x804c8c13)
	virtual void GetTimeInformationL(TClockTimeAttribute aAttr, TClockTimeInfo* aInfo) = 0;	// slot 3 (+0x0c)
	virtual void NotifyOnTimeChange() = 0;									// slot 4 (+0x10)
	virtual TUid GetPluginUid() = 0;										// slot 5 (+0x14)
	virtual void GetDataIfAvailableL() = 0;									// slot 6 (+0x18)
protected:
	MClockTimeSourceObserver* iObserver;	// +0x04
	TInt iReserved08;					// +0x08 [inferred: padding/unused]
	TUid iDtorIDKey;					// +0x0c
	};

#endif

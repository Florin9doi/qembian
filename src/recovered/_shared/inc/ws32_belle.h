// ws32_belle.h - client-side declarations of the Nokia 808 (Belle FP2, RM-807 113.010.1508) Ws32.dll that the
// Symbian^3 SDK's w32std.h does not have and that other recovered modules may need: the Belle exports 653..677,
// CWsEventWithData (663..675) and the transition-effect payloads. Everything here was read off the binary
// (src/recovered/ws32/README.md has the evidence per item); names are ours unless stated.
//
// The Belle exports are C++ members in the real DLL (they are imported by ordinal; the ROM keeps no names).
// The SDK classes cannot be extended here, so each member is declared as a free function taking the object
// first, and the comment gives the member shape we infer for it.
#ifndef RECOVERED_WS32_BELLE_H
#define RECOVERED_WS32_BELLE_H

#include <e32std.h>
#include <w32std.h>
#include <babitflags.h>

// ---------------------------------------------------------------------------------------------------------
// CWsEventWithData: an event plus up to eight 32-byte data items, fetched with session opcode 0x78.
// RECOVERED DECLARATION: typeinfo 16CWsEventWithData @0x80a548d8 (base CBase), vtable 0x80a54e40
// {D1 0x80a53aa9 = ord669, D0 0x80a53abf = ord667, CBase::Extension_}; object size 8 (User::AllocZL(8) in
// ord663); body 0x140 bytes (User::AllocL(0x140) in 0x80a53a48). Class name from the RTTI [verified];
// member names ours.
struct TWsEventWithDataBody
	{
	TWsEvent iEvent;		// +0x00 (0x30 bytes): ord671 reads 0x140 bytes into the body and tests iType == 5
	TInt iDataKind;			// +0x30 0 = empty, 1 = 32-byte items (ord666 sets it; other kinds -> KErrNotSupported)
	TInt iItemCount;		// +0x34 0..8
	TBuf8<256> iItems;		// +0x38 eight 32-byte items
	};

class CWsEventWithData : public CBase
	{
public:
	enum { KItemSize = 32, KMaxItems = 8 };
	static CWsEventWithData* NewL();			// ord663 0x80a53a88
	~CWsEventWithData();					// ord669 D1 0x80a53aa8, ord667 D0 0x80a53abe (ord668 = D2 alias [inferred])
	TWsEvent* Event() const;				// ord664 0x80a53ad0
	void Reset();						// ord665 0x80a53b32
	TInt AddItem(const TUint8* aItem32);			// ord666 0x80a53af8
	TInt DataKind() const;					// ord672 0x80a53aca
	TInt ItemCount() const;					// ord673 0x80a53ad4
	const TUint8* Item(TInt aIndex) const;			// ord674 0x80a53ada
private:
	CWsEventWithData() {}
	void ConstructL();					// 0x80a53a48
private:
	TWsEventWithDataBody* iBody;				// +4
	};

// RECOVERED DECLARATION: TAdvancedPointerEvent +0x18 (TWsEvent +0x28) carries a CWsEventWithData* for these
// two pointer-event types (ord670 0x80a531f4 / ord675 0x80a53232).
enum { EWsPointerTypeWithData1 = 15, EWsPointerTypeWithData2 = 16 };
TInt Ws32_AttachEventData(TPointerEvent* aPointer, CWsEventWithData* aData);	// ord670 0x80a531f4
CWsEventWithData* Ws32_PointerEventData(const TPointerEvent* aPointer);		// ord675 0x80a53232
TInt Ws32_GetEventWithData(RWsSession* aSession, CWsEventWithData& aEvent);	// ord671 0x80a522da, session op 0x78

// ---------------------------------------------------------------------------------------------------------
// Transition effects (session ops 0x71..0x77, window ops 0x95..0x97). Member shapes follow the later public
// EPL w32std.h names [inferred]; argument layout and opcodes [verified].
void RWsSession_SendEffectCommand(RWsSession* aSession, TInt aTfxCmd, const TDesC8& aTfxCmdData);	// ord653, op 0x71
void RWsSession_RegisterEffect(RWsSession* aSession, TInt aAction, TInt aPurpose, const TFileName& aResourceDir,
	const TFileName& aFilenameOutgoing, const TFileName& aFilenameIncoming, TUint aAppUid, TBitFlags aFlags);	// ord656, op 0x72/0x73
void RWsSession_OverrideEffects(RWsSession* aSession, TInt aAction, const TFileName& aResourceDir,
	const TFileName& aFilenameOutgoing, const TFileName& aFilenameIncoming, TBitFlags aFlags);		// ord657, op 0x75/0x76
void RWsSession_UnregisterAllEffects(RWsSession* aSession);						// ord659, op 0x74
void RWsSession_IndicateAppOrientation(RWsSession* aSession, TInt aOrientation);			// ord661, op 0x77 (TRenderOrientation)
void RWindowBase_Ord654(RWindowBase* aWindow, TInt aValue);						// ord654, window op 0x94 (SetPurpose [inferred])
void RWindowBase_Ord655(RWindowBase* aWindow, TInt aCommand, const TDesC8& aData);			// ord655, window op 0x95 (SendEffectCommand [inferred])
void RWindowBase_Ord660(RWindowBase* aWindow, TInt aAction, const TFileName& aResourceDir,
	const TFileName& aOutgoing, const TFileName& aIncoming, TBitFlags aFlags);				// ord660, window op 0x96/0x97 (OverrideEffects [inferred])
TInt RWindow_Ord662(const RWindow* aWindow, const TRegion& aRegion);					// ord662, window op 0x98 (owner class unknown)
TInt CWsScreenDevice_Ord676(const CWsScreenDevice* aDevice);						// ord676, screen-device op 0x38 (reply)
void CWsScreenDevice_Ord677(const CWsScreenDevice* aDevice, TInt aValue);				// ord677, screen-device op 0x39 (sent only for aValue > 0)

// RECOVERED DECLARATION: 12-byte header of session op 0x71 (ord653 0x80a52210): {command, data length, 0},
// then the data bytes; more than 600 bytes panics W32 22.
struct TWsClCmdSendEffectCommand808
	{
	TInt iTfxCmd;
	TInt iDataLen;
	TInt iSpare;
	};
// RECOVERED DECLARATION: 24-byte payload built by 0x80a53f0c for session op 0x75 / window op 0x96 (names in
// the buffer) or 0x76 / 0x97 (names by IPC); the three 16-bit file names follow, their byte sizes in iLen1..3.
struct TWsCmdOverrideEffects
	{
	TInt iAction;		// +0x00
	TInt iPurpose;		// +0x04
	TInt iLen1;		// +0x08 bytes of the resource dir name
	TInt iLen2;		// +0x0c outgoing file name
	TInt iLen3;		// +0x10 incoming file name
	TUint32 iFlags;		// +0x14 TBitFlags value
	};
// RECOVERED DECLARATION: 28-byte payload built by 0x80a53f1e for session op 0x72/0x73 (0x80a538f6).
struct TWsCmdRegisterEffect
	{
	TInt iAction;
	TInt iPurpose;
	TInt iLen1;
	TInt iLen2;
	TInt iLen3;
	TInt iGroup;		// +0x14 the app UID argument [inferred meaning]
	TUint32 iFlags;		// +0x18
	};

#endif

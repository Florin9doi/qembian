// HWRM haptics adaptation plug-in interface (hwrmhapticspluginservice.dll) as the 808 uses it.
// RECOVERED DECLARATION: hapticsadaptation.dll vtable 0x80F19CB0 (base typeinfo 0x81DAA000 in
// hwrmhapticspluginservice.dll), callback calls at 0x80F19174 (slot 0, two calls in ConstructL) and 0x80F1942A
// (slot 1); hwrmhapticspluginservice.dll exports ord3 @ 0x81DA9EDA (NewLC: AllocZL(0xC), PushL, {error, data
// copy}), ord12 @ 0x81DA9F20 (ExternalizeL), ord1 @ 0x81DA9F4E (InternalizeL), ord10/11 @ 0x81DA9E9C (base ~D1).
// ECom interface 0x2001CBE4 (ECom index: hapticsadaptation.dll impl 0x2001CB6E). Names are ours.
#ifndef RECOVERED_HWRMHAPTICSPLUGINSERVICE_H
#define RECOVERED_HWRMHAPTICSPLUGINSERVICE_H

#include <e32base.h>
#include <s32strm.h>
#include <hwrmlogicalactuators.h>

const TUid KHwrmHapticsPluginInterfaceUid = { 0x2001CBE4 };

namespace HwrmHaptics
    {
    enum TCommand
        {
        ENoCommand = 3000,    // what the plug-in keeps in its "current command" field between requests
        EHapticsCmd = 3001    // every haptics request: aData = one vibe packet from the packetizer plug-in
        };
    const TInt KResponseMaxSize = 128;   // hapticsadaptation externalizes into RBuf8::Create(0x80)
    }

class MHwrmHapticsPluginCallback
    {
public:
    virtual void PluginEnabled(THWRMLogicalActuators aActuator, TBool aEnabled) = 0;           // slot 0
    virtual void ProcessResponseL(TInt aCommandId, TUint8 aTransId, const TDesC8& aData) = 0;   // slot 1
    };

// Base: +0 vptr, +4 iDtorIdKey, +8 iResponseCallback. vtable: ~D1, ~D0, Extension_, ProcessCommandL, CancelCommandL.
class CHwrmHapticsPluginService : public CBase
    {
public:
    IMPORT_C virtual ~CHwrmHapticsPluginService();                                   // ord10/11
    virtual void ProcessCommandL(TInt aCommandId, TUint8 aTransId, TDesC8& aData) = 0;
    virtual void CancelCommandL(TUint8 aTransId, TInt aCommandId) = 0;
public:
    TUid iDtorIdKey;                               // +0x04
    MHwrmHapticsPluginCallback* iResponseCallback; // +0x08
    };

// Response record handed to the server: externalized as Int32 1 (version), Int32 error, Int32 data length,
// then the data as an estor TDesC8 (cardinality header + bytes) [ord12 verified; header format: estor].
class CHwrmHapticsRespData : public CBase
    {
public:
    IMPORT_C static CHwrmHapticsRespData* NewLC(TInt aErrorCode, const TDesC8& aData);   // ord3
    IMPORT_C void ExternalizeL(RWriteStream& aStream) const;                            // ord12
    IMPORT_C void InternalizeL(RReadStream& aStream);                                   // ord1: leaves -5 if version != 1
private:
    TInt iErrorCode;   // +0x04
    HBufC8* iData;     // +0x08
    };

#endif

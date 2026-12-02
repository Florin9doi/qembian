// alf/alfdecoderserverclient.h -- our declarations of what alfdecoderserverclient.dll (Nokia 808 RM-807
// 113.010.1508) exports to its clients, recovered from the import thunks and call sites of alfrenderstage.dll.
// Not an EPL file: names follow the platform where a client's RTTI or behaviour suggests them, layouts and
// numbers come from the 808 binaries. Only what a recovered module uses is declared.
#ifndef RECOVERED_ALF_ALFDECODERSERVERCLIENT_H
#define RECOVERED_ALF_ALFDECODERSERVERCLIENT_H

#include <e32base.h>

// RECOVERED DECLARATION: alfrenderstage 0xAE00 asks the pipeline for this interface id before talking to
// alfredserver (also 0x8858, 0xA4B8, 0xAB3C, 0xABE8); literal 0x2002BCFC at each call.
const TUint KAlfCompositionControllerIfUid = 0x2002BCFC;

// RECOVERED DECLARATION: interface behind KAlfCompositionControllerIfUid. alfrenderstage only ever calls vtable
// slot 13 (+0x34) with (event, pointer): 0xAE00 (1, &TAlfNativeWindowData), 0xA4B8 (2, tree observer;
// 3, flush observer), 0xAB3C/0xABE8 (0, MAlfBridge*), 0x8858 (4, NULL). Slots 0..12 are not called by any
// recovered module; their names and arguments are unknown, they exist only to keep slot 13 at +0x34.
class MAlfCompositionController
    {
public:
    virtual void UnknownSlot00() = 0;
    virtual void UnknownSlot01() = 0;
    virtual void UnknownSlot02() = 0;
    virtual void UnknownSlot03() = 0;
    virtual void UnknownSlot04() = 0;
    virtual void UnknownSlot05() = 0;
    virtual void UnknownSlot06() = 0;
    virtual void UnknownSlot07() = 0;
    virtual void UnknownSlot08() = 0;
    virtual void UnknownSlot09() = 0;
    virtual void UnknownSlot10() = 0;
    virtual void UnknownSlot11() = 0;
    virtual void UnknownSlot12() = 0;
    virtual TInt AlfBridgeCallback(TInt aEvent, TAny* aData) = 0;   // slot 13, +0x34 [result never read]
    };

// RECOVERED DECLARATION: session to alfredserver. alfrenderstage 0xAE00 allocates it with User::AllocL(0xC)
// and zeroes three words, so 12 bytes: RSessionBase (4) + two words. Imports: thunk 0x82A8 ord 8 (Connect,
// result tested against 0), 0x82B0 ord 10 (synchronous send: opcode, TIpcArgs; result -> User::LeaveIfError),
// 0x8350 ord 11 (asynchronous send with a TRequestStatus, used by SendAsyncCmd 0xCCE4), 0x8360 ord 12 (blind send).
class RAlfBridgerClient : public RSessionBase
    {
public:
    IMPORT_C TInt Connect();                                                          // ord 8
    IMPORT_C TInt SendSynch(TInt aOp, const TIpcArgs& aArgs);                         // ord 10
    IMPORT_C void SendAsynchronous(TInt aOp, const TIpcArgs& aArgs, TRequestStatus& aStatus); // ord 11
    IMPORT_C TInt SendBlind(TInt aOp, const TIpcArgs& aArgs);                         // ord 12
private:
    TInt iSpare[2];                                                                   // +4..+0xB (zeroed by the client)
    };

// RECOVERED DECLARATION: opcodes alfrenderstage passes to RAlfBridgerClient, read from the immediate operands at
// the call sites (808 numbering; the platform's later headers number these differently).
enum TAlfBridgerOpcode
    {
    EAlfBridgerOpAsyncData        = 6,       // ord 11 at 0xCCE4: (frame offset, composition-modified flag)
    EAlfBridgerOpSendChunk        = 7,       // ord 10: (min size 50000, chunk handle, open flag)
    EAlfBridgerOpRequestDataBlock = 8,       // ord 10: (&TPckg<TInt> size, screen) -> chunk handle
    EAlfBridgerOpBlind            = 9,       // ord 12: (0)
    EAlfBridgerOpNativeWindows    = 0x0B,    // ord 10 at 0xAE00: (&TPtr8 over 12 bytes) -> TAlfNativeWindowData
    EAlfBridgerOpSynchronize      = 12,      // ord 10 at 0xD098: (sync id)
    EAlfBridgerOpWservScreen      = 0x3E85   // ord 10 at 0xAE00: (screen number), right after Connect
    };

// RECOVERED DECLARATION: alfdecoderserverclient ord 13, thunk 0x8400; alfrenderstage 0xFB54 calls it TRAPped
// with (&iStatus of an active object, 0) and waits for that request: starts alfredserver asynchronously.
class AlfServerStarter
    {
public:
    IMPORT_C static void StartL(TRequestStatus& aStatus, TBool aCreateProcess);      // ord 13
    };

// RECOVERED DECLARATION: alfdecoderserverclient ord 38, thunk 0x82C0; alfrenderstage 0xAE00 calls it with
// (RAlfBridgerClient*, MAlfCompositionController* or NULL) and keeps the result (send buffer +0x21C), deleted
// in ~CAlfRsSendBuffer. Static factory returning an owned C-class; nothing else of it is used.
class CAlfCompositionCntrlClient : public CBase
    {
public:
    IMPORT_C static CAlfCompositionCntrlClient* NewL(RAlfBridgerClient* aClient,
                                                     MAlfCompositionController* aController);   // ord 38
    };

#endif // RECOVERED_ALF_ALFDECODERSERVERCLIENT_H

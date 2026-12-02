// SA server plug-in API (saserver.dll, Nokia 808 Belle FP2 113.010.1508), as its plug-ins use it.
// RECOVERED DECLARATION: import ordinals of saemservice.dll / emadaptation.dll / usb_charging_service.dll
// (saserver.dll ord1..5), their call sites, the plug-ins' RTTI names (CSASServiceFactory, CSASMessageHandler,
// MSASMessageHandler) and vtables (saemservice 0x80f2e294/0x80f2e2e8). Names are ours where the binaries carry none.
//
// The SA server (saserver.exe + saserver.dll, process "SAServer") loads one ECom plug-in per service
// (interface 0x102020A9: saemservice, savibraservice, saaccessoryservice, sastartupservice, usb_charging_service, ...)
// and routes TSAMessages between them, the ISI transport (saiscservice.dll) and client sessions (saclient.dll).
#ifndef RECOVERED_SA_SASERVER_H
#define RECOVERED_SA_SASERVER_H

#include <e32base.h>

// Message "types" seen so far (the first TSAMessage field). Below 0x10000 the type is an ISI resource id and the
// id is the ISI message id; 0x1xxxx are SA-internal channels. [verified at the call sites named]
const TUint32 KSAMsgIsiSend      = 0x10002;   // plug-in -> ISI transport: data = a complete ISI message (saemservice 0x80f2da4c)
const TUint32 KSAMsgEmRequest    = 0x10015;   // emadaptation <-> saemservice request/response channel
const TUint32 KSAMsgEmEvent      = 0x10016;   // saemservice -> subscribed clients (emadaptation) events
const TUint32 KSAIdEmStart       = 0x30000001; // request: read battery level, battery status, charging status now
const TUint32 KSAIdEmStartDone   = 0x30000002; // response: data = TInt error (0 = all three read)
const TUint32 KSAIdEmStateChange = 0x30000003; // event: data = { TUint32 P&S key, TInt value } (KPSUidHWRMPowerState)

// TSAMessage: { type, id, transaction id, data }. Built on the stack by the plug-ins; size unknown beyond 16 bytes
// (callers reserve 16). [inferred layout; ordinals verified]
class TSAMessage
    {
public:
    IMPORT_C TSAMessage(TUint32 aType, TUint32 aId, TInt aTransactionId, const TDesC8& aData); // saserver ord5
    IMPORT_C TInt TransactionId() const;   // saserver ord1 (the tid the reply must carry)
    IMPORT_C const TDesC8& Data() const;   // saserver ord2 (for ISI types: the whole ISI message)
    IMPORT_C TUint32 Type() const;         // saserver ord3
    IMPORT_C TUint32 Id() const;           // saserver ord4
private:
    TUint8 iOpaque[16];
    };

// MSASMessageHandler: the one-slot interface the server delivers messages through (secondary vtable of
// CSASMessageHandler, saemservice 0x80f2e2b0). Returning 1 = consumed. [verified]
class MSASMessageHandler
    {
public:
    virtual TInt HandleMessageL(const TSAMessage& aMessage) = 0;
    };

// MSASServer: what the server hands each plug-in (CreateServiceL argument). Slot numbers from the call sites
// (byte offsets in the vtable). [verified slots, inferred names and the meaning of the unused slots 3 and 6]
class MSASServer
    {
public:
    virtual void SendL(const TSAMessage& aMessage) = 0;                                        // +0x00
    virtual void AddTransactionL(TUint32 aType, TUint32 aId, TInt aTid, MSASMessageHandler* aHandler) = 0; // +0x04
    virtual void SubscribeL(TUint32 aType, TUint32 aId, MSASMessageHandler* aHandler) = 0;    // +0x08
    virtual void Reserved3() = 0;                                                               // +0x0c (not called here)
    virtual void RemoveTransaction(TUint32 aType, TUint32 aId, TInt aTid, MSASMessageHandler* aHandler) = 0; // +0x10
    virtual void Unsubscribe(TUint32 aType, TUint32 aId, MSASMessageHandler* aHandler) = 0;   // +0x14
    virtual void Reserved6() = 0;                                                               // +0x18 (not called here)
    virtual void RemoveTransactions(TInt aTid, MSASMessageHandler* aHandler) = 0;              // +0x1c
    virtual TInt NewTransactionId() = 0;   // +0x20: a fresh tid for a plug-in's own request (savibraservice 0x80F385A0) [inferred name]
    };

// CSASMessageHandler: CBase + MSASMessageHandler (vmi typeinfo, MSASMessageHandler at offset 4). Header-inline in the
// plug-ins (its typeinfo lives in each plug-in). The primary vtable adds one virtual after Extension_ that the
// plug-ins implement (slot 4; saemservice's is empty). [verified layout, inferred name of slot 4]
class CSASMessageHandler : public CBase, public MSASMessageHandler
    {
public:
    virtual void HandleServerEventL() {}   // primary slot 4 (saemservice 0x80f2df3a: bx lr)
    };

// CSASServiceFactory: the ECom implementation object (CBase + one virtual, slot 3). [verified]
class CSASServiceFactory : public CBase
    {
public:
    virtual CSASMessageHandler* CreateServiceL(MSASServer& aServer) = 0;
    };

#endif

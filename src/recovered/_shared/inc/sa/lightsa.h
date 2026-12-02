// Light system adaptation client side (lightsaclient.dll, lightsaserver.dll) as lightsadaptation.dll uses it.
// RECOVERED DECLARATION: lightsaserver.dll ord5/ord6 @ 0x80BA36A0 (stmia r0!,{r1-r4}: 16-byte message),
// ord1 @ 0x80BA36B2 (+8), ord2 @ 0x80BA36B6 (+0xC), ord3 @ 0x80BA36AA (+0), ord4 @ 0x80BA36AE (+4);
// lightsaclient.dll ord5 @ 0x80BA5494 (AllocZL(0x2C), NewL(name, observer)), ord2 @ 0x80BA55D0 (queues a
// request object holding both messages), ord1 @ 0x80BA56D2 (finds the request by transaction id, cancels it,
// LeaveIfError). Observer slots from lightsadaptation's secondary vtable 0x80BA8464.
// Names are ours.
#ifndef RECOVERED_LIGHTSA_H
#define RECOVERED_LIGHTSA_H

#include <e32base.h>

// The message that crosses the light SA client/server boundary. Size 0x10.
class TLightSaMessage
    {
public:
    IMPORT_C TLightSaMessage(TUint aInterface, TInt aFunction, TUint8 aTransId, const TDesC8& aData); // ord5 (C1), ord6 (C2)
    IMPORT_C TUint Interface() const;          // ord3: +0x00
    IMPORT_C TInt Function() const;            // ord4: +0x04
    IMPORT_C TUint8 TransId() const;           // ord1: +0x08
    IMPORT_C const TDesC8& Data() const;       // ord2: *(+0x0C)  (lightsadaptation passes it on as TDesC8&)
private:
    TUint iInterface;          // +0x00 0x00010008 from lightsadaptation [inferred: interface/version tag]
    TInt iFunction;            // +0x04
    TUint iTransId;            // +0x08 (byte value)
    const TDesC8* iData;       // +0x0C not copied: the caller's descriptor
    };

// Function ids of the light SA service (what the server routes to salightsservice.dll).
// RECOVERED DECLARATION: lightsadaptation switch 0x80BA7D46 (request) and 0x80BA7E4C (response).
namespace LightSa
    {
    const TUint KInterfaceHwrmLight = 0x00010008;
    enum TFunction
        {
        ELightOn = 0x20000004,            // HWRM 1001
        ELightOff = 0x20000005,           // HWRM 1004
        ELightBlink = 0x20000006,         // HWRM 1003
        ELightOnSensor = 0x20000007,      // HWRM 1002
        ESetIntensity = 0x20000008,       // HWRM 1005
        ESetSensorSensitivity = 0x20000009, // HWRM 1006
        ESetColor = 0x20000010            // HWRM 1007
        };
    }

// Callback the light SA client calls from its active objects.
class MLightSaClientObserver
    {
public:
    virtual void ResponseL(const TLightSaMessage& aResponse) = 0;           // slot 0: request answered
    virtual void ErrorL(TInt aError, const TLightSaMessage& aRequest) = 0;  // slot 1: request failed
    virtual void IndicationL(TInt aIndication) = 0;                         // slot 2: unsolicited [inferred]
    };

class CLightSaClient : public CBase
    {
public:
    // ord5: connects to the server named aServerName ("LightSAServer").
    IMPORT_C static CLightSaClient* NewL(const TDesC& aServerName, MLightSaClientObserver& aObserver);
    // ord2: queue one request. aRequest carries the HWRM command id, aSaRequest the SA function id; both carry
    // the same transaction id and payload.
    IMPORT_C void SendL(const TLightSaMessage& aRequest, const TLightSaMessage& aSaRequest);
    // ord1: cancel the request with that transaction id (no-op if none); leaves with the cancel's error.
    IMPORT_C void CancelL(TUint8 aTransId);
    };

#endif

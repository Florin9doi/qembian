// SA client API (saclient.dll, Nokia 808 Belle FP2), as the HWRM/SSM adaptation plug-ins use it.
// RECOVERED DECLARATION: emadaptation.dll imports saclient ord2..5 (call sites 0x80f2cce0, 0x80f2cd88) and its
// observer vtable (0x80f2d000, three slots); also imported by accessoryadaptation, startupadaptation,
// featureinfoadaptation, remconadaptation, vibraadaptation. Names are ours.
#ifndef RECOVERED_SA_SACLIENT_H
#define RECOVERED_SA_SACLIENT_H

#include <e32base.h>
#include "saserver.h"

// Observer the client calls back from its active objects. [verified slots, inferred names]
class MSACObserver
    {
public:
    virtual void HandleResponse(const TSAMessage& aMessage) = 0;   // slot 0: a response to SendRequestL
    // slot 1: the request failed; vibraadaptation 0x80F37E8A reads both arguments (aRequest.Id(), TransactionId())
    virtual void HandleError(TInt aError, const TSAMessage& aRequest) = 0;
    virtual void HandleEvent(const TSAMessage& aMessage) = 0;       // slot 2: a subscribed event
    };

// A session to the SA server. Deleted through its virtual destructor (vtable slot 1). [verified]
class CSAClient : public CBase
    {
public:
    IMPORT_C static CSAClient* NewL(const TDesC& aServerName, MSACObserver& aObserver);  // saclient ord5
    IMPORT_C void SendRequestL(const TSAMessage& aRequest, const TSAMessage& aResponse);  // saclient ord2 (asynchronous; the response arrives at HandleResponse)
    IMPORT_C void SubscribeL(TUint32 aEventType);                                         // saclient ord3
    IMPORT_C void Unsubscribe(TUint32 aEventType);                                        // saclient ord4
    IMPORT_C void CancelRequestL(TInt aTransactionId);  // saclient ord1 (vibraadaptation 0x80F37D7A, CancelCommandL)
    };

_LIT(KSAServerName, "SAServer");  // emadaptation 0x80f2cf50 [verified]

#endif

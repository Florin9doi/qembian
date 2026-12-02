// ISC client API (iscapi.dll, RIscApi) as the 808's ISI adaptation plug-ins use it.
// RECOVERED DECLARATION: import ordinals of hapticsadaptation.dll (5, 7, 17, 20, 21, 23, 25, 26, 29, 31) and their
// call sites (0x80F19730 open, 0x80F196C4 receive, 0x80F1983E send, 0x80F19908 connection-status notify), checked
// against the export behaviour read on the N95's iscapi.dll (docs/devices/nokia-n95-8gb-rm320/n95-isc-isi-protocol.md).
// Size from hapticsadaptation: the object sits at +0x20 of a 0x80-byte CActive and the next member is at +0x64.
// Names are ours.
#ifndef RECOVERED_ISC_ISCAPI_H
#define RECOVERED_ISC_ISCAPI_H

#include <e32base.h>

class RIscApi
    {
public:
    IMPORT_C RIscApi();                                                       // ord29
    IMPORT_C ~RIscApi();                                                      // ord31
    // ord21: open ISC channel aChannel; completes aStatus when the link is up. aInfo = list of ISI resources served
    // (NULL for clients that only send requests).
    IMPORT_C void Open(TUint16 aChannel, TRequestStatus& aStatus, TOwnerType aType, const TDesC8* aInfo);
    IMPORT_C void Close();                                                    // ord25
    IMPORT_C TInt Send(const TDesC8& aMessage);                               // ord23 (synchronous)
    // ord26: next message into aBuffer; KErrNoMemory and aNeededLength set when it does not fit.
    IMPORT_C void Receive(TRequestStatus& aStatus, TDes8& aBuffer, TUint16& aNeededLength);
    IMPORT_C void ReceiveCancel();                                            // ord5
    IMPORT_C void NotifyConnectionStatus(TRequestStatus& aStatus, TInt& aConnectionStatus); // ord17
    IMPORT_C void NotifyConnectionStatusCancel();                             // ord20
    // ord7: 23 = subscribe to indications (aParam: TDesC8 of (resource, message id) pairs)
    IMPORT_C TInt CustomFunction(TInt aFunction, TAny* aParam);

    // Packet-data path (ISA data on a pipe channel). RECOVERED DECLARATION: bcatoisc.dll imports and call sites
    // (Ghidra bcatoisc.dll.elf: open 0x8087bb0c, flow watcher 0x8087b89a/0x8087b90c/0x8087b988, writer 0x8087b9e2,
    // read 0x8087bcbc, shutdown/close 0x8087bc00/0x8087bc3e). Names are ours; the N95 driver-control numbers in
    // docs/research/n8-packet-data-mock.md 2 (ctl 14 DataSend, 5 DataReceive, 7 NotifyFlowControlStatus, 16 FlowControlStatus).
    // ord34: synchronous open of ISA channel aChannel (bcatoisc passes 1 as aMode [inferred: data channel]).
    IMPORT_C TInt Open(TUint16 aChannel, TInt aMode);
    IMPORT_C void Close(TUint16 aChannel);                                    // ord33: closes the ord34 open
    IMPORT_C TInt DataSend(const TDesC8& aData);                              // ord28 (synchronous)
    // ord3: next data frame into aBuffer; aNeededLength set when it does not fit (as Receive).
    IMPORT_C void DataReceive(TRequestStatus& aStatus, TDes8& aBuffer, TUint16& aNeededLength);
    IMPORT_C void DataReceiveCancel();                                        // ord13
    IMPORT_C TInt FlowControlStatus();                                        // ord14: 0 = data may flow
    IMPORT_C void NotifyFlowControl(TRequestStatus& aStatus, TInt& aFlowStatus); // ord15
    IMPORT_C void NotifyFlowControlCancel();                                  // ord18
    IMPORT_C void ResetBuffers();                                             // ord8 [inferred: Close calls it before ord33]
private:
    TUint8 iOpaque[0x44];
    };

#endif

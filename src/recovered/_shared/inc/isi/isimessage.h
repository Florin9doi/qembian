// ISI message helpers (isimessage.dll, Nokia 808 Belle FP2), as the SA services and HWRM adaptations use them.
// RECOVERED DECLARATION: imports of saemservice.dll (ord3, 9, 10, 11, 15, 18, 20, 22), poweradaptation.dll
// (also ord23) and usb_charging_service.dll, and their call sites (saemservice 0x80f2da4c builder, 0x80f2db98 /
// 0x80f2ddbe readers). Offsets are whole-message offsets: [0] media, [3] resource, [8] transaction id,
// [9] message id, data from [10]. Names are ours; a member's meaning comes from how every caller uses it.
#ifndef RECOVERED_ISI_ISIMESSAGE_H
#define RECOVERED_ISI_ISIMESSAGE_H

#include <e32base.h>

const TUint KIsiOffsetResourceId    = 3;   // saemservice 0x80f2da4c: Set8bit(3, resource)
const TUint KIsiOffsetTransactionId = 8;   // the 4-byte payload of a request starts here
const TUint KIsiOffsetMessageId     = 9;

// Sub-block header styles accepted by FindSubBlockOffsetById / the TIsiSubBlock builder (nokiatsy).
enum TIsiSubBlockType
    {
    EIsiSubBlockTypeId8Len8 = 1,     // the SA services, PN_MODEM_NETWORK
    EIsiSubBlockTypeId16Len16 = 4    // PN_UICC: 4-byte header (nokiatsy 0x80f6e828/0x80f6e634 sub-block sizes,
                                     // 0x80f3e428 file id at [sb+4]) [layout verified, name inferred]
    };

// Builder over a caller-owned buffer: fills the ISI header (length field) on Complete(). [verified ordinals]
class TIsiSend
    {
public:
    IMPORT_C TIsiSend(TDes8& aBuffer, TInt aLength);                 // ord15
    IMPORT_C void Set8bit(TUint aOffset, TUint8 aValue);             // ord9
    IMPORT_C const TDesC8& Complete();                               // ord10
    IMPORT_C void CopyData(TUint aOffset, const TDesC8& aData);      // ord11
    IMPORT_C void Set16bit(TUint aOffset, TUint16 aValue);           // ord12 (big-endian; hapticsadaptation 0x80F195A8)
    // RECOVERED DECLARATION: prxssy.dll 0x80bbf1d4 / 0x80bbefd0 (PMM record read/write requests)
    IMPORT_C TIsiSend(TDes8& aBuffer);                                // ord14: builder over the whole buffer [inferred]
    IMPORT_C void Set32bit(TUint aOffset, TUint32 aValue);           // ord13 (big-endian) [inferred from use]
private:
    TDes8* iBuffer;  // the builder is 8 bytes on the callers' stacks [inferred]
    TInt iFinalLength;
    };

// Reader over a received message. [verified ordinals]
class TIsiReceiveC
    {
public:
    IMPORT_C TIsiReceiveC(const TDesC8& aMessage);                   // ord3
    IMPORT_C TInt FindSubBlockOffsetById(TUint aStartOffset, TUint aSubBlockId, TIsiSubBlockType aType,
                                         TUint& aSubBlockOffset) const; // ord18: KErrNone or KErrNotFound
    IMPORT_C TUint8 Get8bit(TUint aOffset) const;                    // ord20
    IMPORT_C TUint16 Get16bit(TUint aOffset) const;                  // ord22 (big-endian)
    IMPORT_C TUint32 Get32bit(TUint aOffset) const;                  // ord23 [inferred from poweradaptation's use]
    IMPORT_C TPtrC8 GetData(TUint aOffset, TInt aLength) const;      // ord21 (hapticsadaptation 0x80F194A0)
    IMPORT_C TPtrC8 Buffer() const;                                  // ord24: the whole message (nokiatsy 0x80f46f06)
    IMPORT_C TInt FindSubBlockOffsetByIndex(TUint aStartOffset, TUint aIndex, TIsiSubBlockType aType,
                                            TUint& aSubBlockOffset) const; // ord19 (nokiatsy 0x80f48286)
private:
    const TDesC8* iMessage;  // 4 bytes on the callers' stacks [verified: saemservice 0x80f2ddbe]
    };

#endif

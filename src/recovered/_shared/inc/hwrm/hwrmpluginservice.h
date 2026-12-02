// HWRM adaptation plug-in interface as the 808 (Belle FP2 113.010.1508) binaries use it.
// RECOVERED DECLARATION: vtables of lightsadaptation.dll (0x80BA8420, 0x80BA843C), vibraadaptation.dll and
// hapticsadaptation.dll; ECom interface uid 0x10205028 in their resource files (ECom index); response calls
// through this+8 slot 0 in lightsadaptation 0x80BA7EDA / vibraadaptation; destructor 0x80BA82B8 calls
// REComSession::DestroyedImplementation(this+4).
// Not in the public Symbian^3 SDK. Layout is what the plug-ins read and write; names are ours.
#ifndef RECOVERED_HWRMPLUGINSERVICE_H
#define RECOVERED_HWRMPLUGINSERVICE_H

#include <e32base.h>
#include <ecom/ecom.h>

// ECom interface every HWRM light/vibra/power/FM-TX plug-in implements; HWRM resolves it by default_data:
// "HWRMLight" (lightsadaptation 0x10204CB3), "HWRMVibra" (vibraadaptation 0x10204CB4), "HWRMPower", "HWRMFmTx",
// "HWRMFmTxWatcher" [verified: build/roms/nokia-808-rm807/*/ecom.json].
const TUid KHwrmPluginInterfaceUid = { 0x10205028 };

// Callback the HWRM server hands to the plug-in (stored at CHwrmPluginService+8).
class MHwrmPluginCallback
    {
public:
    // slot 0: a command finished; aData is the command's response (for light/vibra: TPckgBuf<TInt> error code)
    virtual void ProcessResponseL(TInt aCommandId, TUint8 aTransId, TDesC8& aData) = 0;
    // slot 1: unsolicited indication from the adaptation (unused by the 808 light/vibra plug-ins)
    virtual void EventL(TUint32 aIndicationId, TDesC8& aData) = 0;
    };

// Base of the plug-in object. Size 0x0C.
//   +0x00 vptr: [0] ~D1, [1] ~D0, [2] CBase::Extension_, [3] ProcessCommandL, [4] CancelCommandL
//   +0x04 iDtorIdKey   (ECom destructor key, passed to REComSession::DestroyedImplementation)
//   +0x08 iResponseCallback (set by the HWRM side after CreateImplementationL; not owned)
class CHwrmPluginService : public CBase
    {
public:
    virtual ~CHwrmPluginService() { REComSession::DestroyedImplementation(iDtorIdKey); }
    // Start a command. aTransId is HWRM's per-request id; the plug-in answers with ProcessResponseL(aCommandId,
    // aTransId, ...) exactly once, unless the command is cancelled.
    virtual void ProcessCommandL(TInt aCommandId, TUint8 aTransId, TDesC8& aData) = 0;
    // Cancel an outstanding command; after this no response for aTransId is expected.
    virtual void CancelCommandL(TUint8 aTransId, TInt aCommandId) = 0;
public:
    TUid iDtorIdKey;                         // +0x04
    MHwrmPluginCallback* iResponseCallback;  // +0x08
    };

// Command ids and payloads the 808's HWRM sends (TPckgBuf of the struct in aData). Values: the switch tables of
// lightsadaptation 0x80BA7D46 (1001..1007) and vibraadaptation (2001..2004); payload shapes [inferred] from the
// HWRM client side; the plug-ins forward them unparsed.
namespace HwrmLight
    {
    enum TCommand
        {
        ELightsOn = 1001,             // TLightsOn
        ELightsOnSensor = 1002,       // TLightsOnSensor
        ELightsBlink = 1003,          // TLightsBlink
        ELightsOff = 1004,            // TLightsOff
        ESetLightsIntensity = 1005,   // TLightsIntensity
        ESetSensorSensitivity = 1006, // TPckgBuf<TInt>
        ELightsSetColor = 1007        // TLightsColor
        };
    // Targets are a bit mask: 1 primary display, 2 primary keyboard, 4 secondary display, 8 secondary keyboard,
    // 0x10.. custom targets.
    struct TLightsOn        { TInt iTarget; TInt iIntensity; TBool iFadeIn; };
    struct TLightsOnSensor  { TInt iTarget; TInt iSensitivity; TBool iFadeIn; };
    struct TLightsBlink     { TInt iTarget; TInt iIntensity; TInt iOnCycleMs; TInt iOffCycleMs; };
    struct TLightsOff       { TInt iTarget; TBool iFadeOut; };
    struct TLightsIntensity { TInt iTarget; TInt iIntensity; };
    struct TLightsColor     { TInt iTarget; TUint8 iRed; TUint8 iGreen; TUint8 iBlue; TBool iDefaultColor; };
    }

namespace HwrmVibra
    {
    enum TCommand
        {
        EStartVibra = 2001,            // TPckgBuf<TInt> intensity (-100..100)
        EStartVibraDefault = 2002,     // empty
        EStopVibra = 2003,             // empty
        EPulseVibra = 2004             // TPckgBuf<TVibraPulse>
        };
    struct TVibraPulse { TUint iDurationMs; TInt8 iIntensity; };
    }

// Response payload of every light and vibra command: TPckgBuf<TInt> carrying a Symbian error code.
typedef TPckgBuf<TInt> THwrmErrorResponse;

#endif

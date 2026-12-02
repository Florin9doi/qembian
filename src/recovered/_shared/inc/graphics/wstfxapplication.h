// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
// Transition-effect (TFX) object interface. Evidence: sssrenderstage.dll (CSssRenderStage forwards all six
// calls to the next stage's interface, vtable 0xbe08; lifecycle monitor 0x9ff6).
#ifndef RECOVERED_WSTFXAPPLICATION_H
#define RECOVERED_WSTFXAPPLICATION_H

#include <e32base.h>
#include <babitflags.h>
#include <graphics/wsgraphicdrawer.h>

// RECOVERED DECLARATION: object id, sssrenderstage ResolveObjectInterface 0x84e0 (also resolved from Next()).
const TUint KMWsTfxApplication = 0x102872DE;

// RECOVERED DECLARATION: slot 0 ord 15 + 6 slots. Slots 4 and 5 certain by shape (7 args ending in a
// TBitFlags by value; no args); slots 1, 2, 3 and 6 named by argument shape [inferred].
class MWsTfxApplication : public MWsObjectProvider
    {
public:
    virtual void BeginApplication(TInt aClientId, TInt aParam2, TUid aAppUid, TInt aParam4) = 0;   // 1 [inferred]
    virtual TInt TfxSlot2(TInt aArg1, TInt aArg2, TInt aArg3) = 0;                                 // 2 [unknown name]
    virtual void EndApplication(TInt aClientId) = 0;                                               // 3 [inferred]
    virtual void RegisterEffect(TInt aAction, TInt aPurpose, const TFileName& aResourceDir,
                                const TFileName& aFilenameOutgoing, const TFileName& aFilenameIncoming,
                                TUint aAppUid, TBitFlags aFlags) = 0;                              // 4
    virtual void UnregisterAllEffects() = 0;                                                       // 5
    virtual void OverrideEffects(TInt aId, TInt aAction, const TFileName& aResourceDir,
                                 const TFileName& aFilenameOutgoing, const TFileName& aFilenameIncoming,
                                 TInt aPurpose, TBitFlags aFlags) = 0;                             // 6 [inferred]
    };

#endif // RECOVERED_WSTFXAPPLICATION_H

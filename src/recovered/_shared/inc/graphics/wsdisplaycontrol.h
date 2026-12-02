// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
#ifndef RECOVERED_WSDISPLAYCONTROL_H
#define RECOVERED_WSDISPLAYCONTROL_H

#include <e32base.h>
#include <graphics/wsgraphicdrawer.h>

// Display-control value types: not in the Symbian^3 SDK and only passed by reference by the recovered
// code, so they stay incomplete here.
class TResolution;
class TDisplayConfiguration;

// RECOVERED DECLARATION: MDisplayControlBase. gcerenderstage sub-vtable 0x95D8 (CGceRenderStage +0x10):
// five slots, no ResolveObjectInterface; bodies 0x8374, 0x8380, 0x838C, 0x839A, 0x83A8.
class MDisplayControlBase
    {
public:
    virtual TInt NumberOfResolutions() const = 0;                                  // 0
    virtual TInt GetResolutions(RArray<TResolution>& aResolutions) const = 0;      // 1
    virtual void GetConfiguration(TDisplayConfiguration& aConfig) const = 0;       // 2
    virtual TInt SetConfiguration(const TDisplayConfiguration& aConfig) = 0;       // 3
    virtual TInt PreferredDisplayVersion() const = 0;                              // 4
    };

// RECOVERED DECLARATION: MWsDisplayControl, object id 0x10286497 (gcerenderstage ResolveObjectInterface
// 0x82A4; the same uid fetches the GCE object's display control). Sub-vtable 0x95BC (+0xC): ResolveObjectInterface
// thunk + four notifiers (0x8344, 0x8350, 0x835C, 0x8368); MDisplayControlBase follows at +0x10.
class MWsDisplayControl : public MWsObjectProvider, public MDisplayControlBase
    {
public:
    enum { KUidWsDisplayControl = 0x10286497 };
    virtual void NotifyOnDisplayChange(TRequestStatus& aStatus) = 0;               // 1
    virtual void NotifyOnDisplayChangeCancel() = 0;                                // 2
    virtual void NotifyOnConfigChange(TRequestStatus& aStatus) = 0;                // 3
    virtual void NotifyOnConfigChangeCancel() = 0;                                 // 4
    };

#endif // RECOVERED_WSDISPLAYCONTROL_H

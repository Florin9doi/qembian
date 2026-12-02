// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
#ifndef RECOVERED_WSELEMENT_H
#define RECOVERED_WSELEMENT_H

#include <e32base.h>
#include <graphics/surface.h>
#include <graphics/wsgraphicdrawer.h>

// RECOVERED DECLARATION: MWsElement, one composition element of the scene. gcerenderstage sub-vtable
// 0x9678 (CSceneElement<T>): [0] ord 15, then 20 slots; thunks mapped to their bodies (gcerenderstage
// inc/gcerenderstage.h addresses). Slots 15/16 are __cxa_pure_virtual in the template (left to the
// element class, 0x9122/0x912C). Belle: the clipping pair takes a region, not a rectangle.
class MWsElement : public MWsObjectProvider // gce 0x9678
    {
public:
    enum TElementRotation                       // SetSourceRotation 0x8BA6 rejects > 3
        {
        EElementAntiClockwise0   = 0,
        EElementAntiClockwise90  = 1,
        EElementAntiClockwise180 = 2,
        EElementAntiClockwise270 = 3
        };
    enum TElementTargetRendererFlags            // SetTargetRendererFlags 0x8BFE: values > 3 -> KErrNotSupported
        {
        EElementTransparencyGlobalAlpha = 1,    // bit 0 selects the stored global alpha
        EElementTransparencySource      = 2     // bit 1 -> layer source-alpha flag
        };
    enum TElementRenderStageFlags               // stored and returned only (0x8C76/0x8C98); values not seen
        {
        EElementRenderStageFlagsNone = 0        // [inferred placeholder]
        };
    virtual TInt SetSourceRectangle(const TRect& aSrc) = 0;                 // 1  0x898A
    virtual TInt GetSourceRectangle(TRect& aSrc) = 0;                       // 2  0x8A10
    virtual TInt SetDestinationRectangle(const TRect& aDest) = 0;           // 3  0x8A66
    virtual TInt GetDestinationRectangle(TRect& aDest) const = 0;           // 4  0x8AB0
    virtual TInt SetDestinationClippingRegion(const TRegion* aClip) = 0;    // 5  0x8AD8 (Belle: region)
    virtual TInt GetDestinationClippingRegion(TRegion& aClip) const = 0;    // 6  0x8B58 (Belle: region)
    virtual TInt SetSourceRotation(const TElementRotation aRotation) = 0;   // 7  0x8BA6
    virtual TElementRotation SourceRotation() const = 0;                    // 8  0x8BDE
    virtual TInt SetSourceFlipping(const TBool aFlip) = 0;                  // 9  0x8D40
    virtual TBool SourceFlipping() const = 0;                               // 10 0x8D84
    virtual TInt SetTargetRendererFlags(const TUint32& aFlags) = 0;         // 11 0x8BFE
    virtual TInt SetRenderStageFlags(const TUint32& aFlags) = 0;            // 12 0x8C76
    virtual void GetTargetRendererFlags(TUint32& aFlags) const = 0;         // 13 0x8C8C
    virtual void GetRenderStageFlags(TUint32& aFlags) const = 0;            // 14 0x8C98
    virtual MWsElement* ElementAbove() = 0;                                 // 15 (0x9122 in the element)
    virtual MWsElement* ElementBelow() = 0;                                 // 16 (0x912C in the element)
    virtual TInt ConnectSurface(const TSurfaceId& aSurface) = 0;            // 17 0x8CA4
    virtual const TSurfaceId& ConnectedSurface() const = 0;                 // 18 0x8D2E
    virtual TInt SetGlobalAlpha(const TInt aAlpha) = 0;                     // 19 0x8A38
    virtual void GlobalAlpha(TInt& aAlpha) const = 0;                       // 20 0x8A5A
    };

#endif // RECOVERED_WSELEMENT_H

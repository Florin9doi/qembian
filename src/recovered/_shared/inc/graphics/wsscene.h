// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
#ifndef RECOVERED_WSSCENE_H
#define RECOVERED_WSSCENE_H

#include <e32base.h>
#include <graphics/surface.h>
#include <graphics/wsgraphicdrawer.h>
#include <graphics/wselement.h>

// RECOVERED DECLARATION: object id, gcerenderstage ResolveObjectInterface 0x82A4 and alfrenderstage
// 0x8718 (both return their MWsScene sub-object for 36).
const TUint KMWsScene = 36;

// RECOVERED DECLARATION: MWsScene. gcerenderstage sub-vtable 0x9468: [0] ord 15 + 10 slots in the order
// below; alfrenderstage sub-vtable 0x10AD0 also has 10 slots after ResolveObjectInterface, slot 4
// (DestroySceneElement) being its own code 0xA474. Belle adds slot 8, a 5-argument ComposePendingScene
// (gcerenderstage 0x8606 -> CGce vt+0x20 with both elements' layers; aParam meaning unknown).
class MWsScene : public MWsObjectProvider // gce 0x9468
    {
public:
    enum TSceneRotation                         // CGceWrapper::SetSceneRotation 0x8804 rejects > 3
        {
        ESceneAntiClockwise0   = 0,
        ESceneAntiClockwise90  = 1,
        ESceneAntiClockwise180 = 2,
        ESceneAntiClockwise270 = 3
        };
    virtual TInt SetSceneRotation(const TSceneRotation aSceneRotation) = 0;                // 1  0x8804
    virtual TSceneRotation SceneRotation() const = 0;                                      // 2  0x8846
    virtual MWsElement* CreateSceneElementL() = 0;                                         // 3  0x8566
    virtual void DestroySceneElement(MWsElement* aElement) = 0;                            // 4  0x859C
    virtual TInt InsertSceneElement(MWsElement* aInsertElement, MWsElement* aSubordinateElement) = 0; // 5 0x86BE
    virtual TInt RemoveSceneElement(MWsElement* aRemoveElement) = 0;                       // 6  0x874A
    virtual void ComposePendingScene(TSurfaceId& aOffScreenTarget, TRequestStatus* aCompleted) = 0;  // 7 0x85D2
    virtual void ComposePendingScene(TSurfaceId& aOffScreenTarget, TInt aParam, MWsElement* aFirst,
                                     MWsElement* aLast, TRequestStatus* aCompleted) = 0;   // 8  0x8606 Belle
    virtual TInt RegisterSurface(const TSurfaceId& aSurface) = 0;                          // 9  0x8790
    virtual TInt UnregisterSurface(const TSurfaceId& aSurface) = 0;                        // 10 0x87E0
    };

#endif // RECOVERED_WSSCENE_H

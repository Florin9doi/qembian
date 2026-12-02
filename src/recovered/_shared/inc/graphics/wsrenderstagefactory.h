// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
#ifndef RECOVERED_WSRENDERSTAGEFACTORY_H
#define RECOVERED_WSRENDERSTAGEFACTORY_H

#include <e32base.h>
#include <graphics/wsgraphicdrawer.h>

class CWsRenderStage;

// RECOVERED DECLARATION: object id, gcerenderstage 0x8436 / sssrenderstage ResolveObjectInterface compare
// with 14 and return the factory sub-object.
const TUint KMWsRenderStageFactory = 14;

// RECOVERED DECLARATION: MWsRenderStageFactory. gcerenderstage sub-vtable 0x9708 (+0x10): ResolveObjectInterface
// thunk, CreateFinalRenderStageL (0x8462), CreateRenderStageL (0x847A). Belle has only these two (no
// CreateStageL). sssrenderstage 0xbe74 and alfrenderstage 0x10DD0 agree.
class MWsRenderStageFactory : public MWsObjectProvider // gce 0x9708
    {
public:
    virtual CWsRenderStage* CreateFinalRenderStageL(MWsScreen* aScreen, MWsScreenRedraw* aScreenRedraw,
                                                    TInt aScreenNumber) = 0;          // slot 1
    virtual CWsRenderStage* CreateRenderStageL(MWsScreen* aScreen, MWsScreenRedraw* aScreenRedraw,
                                               CWsRenderStage* aNextStage) = 0;       // slot 2
    };

#endif // RECOVERED_WSRENDERSTAGEFACTORY_H

// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
#ifndef RECOVERED_WSCONTENTREADYFORCOMPOSITION_H
#define RECOVERED_WSCONTENTREADYFORCOMPOSITION_H

#include <e32base.h>
#include <graphics/surface.h>
#include <graphics/wsgraphicdrawer.h>

// RECOVERED DECLARATION: object id, gcerenderstage ResolveObjectInterface 0x82A4 returns +0x14 for 37.
const TUint KMWsContentReadyForComposition = 37;

// RECOVERED DECLARATION: gcerenderstage sub-vtable 0x95F4 (+0x14): ResolveObjectInterface thunk, then
// 0x83B4 (surface, 64-bit update number in r2:r3, status on the stack) and 0x83DC (surface).
class MWsContentReadyForComposition : public MWsObjectProvider // gce 0x95F4
    {
public:
    virtual void NotifyContentReady(const TSurfaceId& aSurface, TUint64 aContentUpdate,
                                    TRequestStatus& aNotifyReady) = 0;             // 1
    virtual void NotifyContentReadyCancel(const TSurfaceId& aSurface) = 0;         // 2
    };

#endif // RECOVERED_WSCONTENTREADYFORCOMPOSITION_H

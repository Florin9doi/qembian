// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
// Render stage base class, exported from wsgraphicdrawer.dll.
#ifndef RECOVERED_WSRENDERSTAGE_H
#define RECOVERED_WSRENDERSTAGE_H

#include <e32base.h>
#include <graphics/wsgraphicdrawer.h>

// RECOVERED DECLARATION: CWsRenderStage. gcerenderstage primary vtable 0x955C: D1, D0, CBase::Extension_,
// Begin(const TRegion*), End(TRequestStatus*), ord 85, ord 86 (data imports at 0x9570/0x9574),
// ResolveObjectInterface; sub-vtable 0x95B0 (+4) = MWsObjectProvider. iPimpl at +8 (derived members
// start at +0xC in all three stages). Exports from the importers' call sites: ord 83 BaseConstructL()
// (one argument: this), ord 84 ResolveObjectInterface, ord 85 Next, ord 86 SetNext (alfrenderstage
// ConstructL 0xA4B8), ord 87 constructor, ord 90 destructor. Belle Begin/End take a region and a status.
class CWsRenderStage : public CBase, public MWsObjectProvider // gce 0x955C
    {
public:
    IMPORT_C CWsRenderStage();                                              // ord 87
    IMPORT_C ~CWsRenderStage();                                             // ord 90
    virtual void Begin(const TRegion* aRegion) = 0;                         // vt+0x0C
    virtual void End(TRequestStatus* aFinished) = 0;                        // vt+0x10
    IMPORT_C virtual CWsRenderStage* Next();                                // vt+0x14, ord 85
    IMPORT_C virtual void SetNext(CWsRenderStage* aNext);                   // vt+0x18, ord 86
    IMPORT_C TAny* ResolveObjectInterface(TUint aTypeId);                   // vt+0x1C, ord 84
protected:
    IMPORT_C void BaseConstructL();                                         // ord 83
private:
    class CPimpl;
    CPimpl* iPimpl;                                                         // +0x08
    };

#endif // RECOVERED_WSRENDERSTAGE_H

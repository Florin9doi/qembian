// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
#ifndef RECOVERED_WSSCREENDEVICE_H
#define RECOVERED_WSSCREENDEVICE_H

#include <e32base.h>
#include <graphics/wsgraphicdrawer.h>

// RECOVERED DECLARATION: MWsScreenDevice. alfrenderstage factory 0xA65C asks the next stage for object
// 0x1A and calls vt+4 on the result for the screen number given to CAlfRenderStage::NewL. Slot 0 is taken
// to be ResolveObjectInterface [inferred: obtained through ResolveObjectInterface like every interface here];
// further slots not seen.
class MWsScreenDevice : public MWsObjectProvider // alf 0xA65C
    {
public:
    enum { EWsObjectInterfaceId = 0x1A };
    virtual TInt ScreenNumber() const = 0;                                         // vt+0x04
    };

#endif // RECOVERED_WSSCREENDEVICE_H

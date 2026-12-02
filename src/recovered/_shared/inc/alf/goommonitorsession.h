// alf/goommonitorsession.h -- our declarations of the goommonitor.dll (graphics out-of-memory monitor) exports
// that Nokia 808 RM-807 113.010.1508 clients import, recovered from alfrenderstage.dll's import thunks and call
// sites. Not an EPL file. Ordinals 29..37 have no counterpart in the public platform; names are ours [inferred],
// arguments are what alfrenderstage passes.
#ifndef RECOVERED_ALF_GOOMMONITORSESSION_H
#define RECOVERED_ALF_GOOMMONITORSESSION_H

#include <e32base.h>

class MWsWindowTreeNode;
class MWsElement;

// RECOVERED DECLARATION: alfrenderstage allocates it with User::AllocL(8) and zeroes the first word
// (0xA4B8), so 8 bytes = RSessionBase (4) + one word; closed with RHandleBase::Close in ~CAlfRenderStage (0x8614).
class RGOomMonitorSession : public RSessionBase   // goommonitor.dll
    {
public:
    // thunk 0x8080: TRAPped once in CAlfRenderStage::NewL (0x8500) on screen 0, no arguments
    IMPORT_C static void StaticInitL();                                                // ord 2 [name inferred]
    // thunk 0x81A8: right after the allocation in 0xA4B8; result ignored
    IMPORT_C TInt Connect();                                                           // ord 10
    // thunk 0x8170: imported, no caller in alfrenderstage [open]
    IMPORT_C void UnknownOrd29();                                                      // ord 29
    // thunk 0x8168: window-group name attribute changed (AttributeChanged)
    IMPORT_C void WindowGroupNameChanged(const MWsWindowTreeNode& aNode);              // ord 30
    // thunk 0x8178: (parent node address, child node address) from WindowGroupChained
    IMPORT_C void WindowGroupChained(TInt aParentNode, TInt aChildNode);               // ord 31
    // thunk 0x8160: (node, new position) from SiblingOrderChanged for window groups
    IMPORT_C void WindowGroupOrderChanged(const MWsWindowTreeNode& aNode, TInt aNewPos); // ord 32
    // thunk 0x8140: (node) from NodeCreated for window groups
    IMPORT_C void WindowGroupCreated(const MWsWindowTreeNode& aNode);                  // ord 33
    // thunk 0x8100: (focused window-group id) from the WSERV focus event in DoHandleEvent
    IMPORT_C void FocusWindowGroupChanged(TInt aWgInfo);                               // ord 34
    // thunk 0x8180: (node address) from WindowGroupChainBrokenAfter
    IMPORT_C void WindowGroupChainBroken(TInt aWindowGroupNode);                       // ord 35
    // thunk 0x8148: (node) from NodeReleased for window groups
    IMPORT_C void WindowGroupReleased(const MWsWindowTreeNode& aNode);                 // ord 36
    // thunk 0x8198: (scene element) from the MWsScene destroy-element slot
    IMPORT_C void SceneElementDestroyed(MWsElement* aElement);                         // ord 37
private:
    TInt iSpare;                                                                       // +4 (zeroed) [inferred use]
    };

#endif // RECOVERED_ALF_GOOMMONITORSESSION_H

// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
// WSERV plug-in core: the object-provider base, the drawer environment, the screen, WSERV change events.
// Evidence: gcerenderstage.dll, sssrenderstage.dll, alfrenderstage.dll (Ghidra programs *.dll.elf) and the
// import tables of those modules (tools/import_index.py module X.dll --device nokia-808-rm807).
#ifndef RECOVERED_WSGRAPHICDRAWER_H
#define RECOVERED_WSGRAPHICDRAWER_H

#include <e32base.h>

class MWsScreenRedraw;      // passed through by every render-stage factory, never called by the modules

// RECOVERED DECLARATION: MWsObjectProvider. Slot 0 of every WSERV object interface vtable is the
// imported wsgraphicdrawer.dll ord 15 (gcerenderstage data imports at 0x9468, 0x9500, 0x9678;
// sssrenderstage vtables 0xbf1c/0xbf30; alfrenderstage 0x10C7C). Overridden by the render stages
// (CWsRenderStage's version is ord 84). Returns NULL for an unknown id.
class MWsObjectProvider
    {
public:
    IMPORT_C virtual TAny* ResolveObjectInterface(TUint aTypeId);           // wsgraphicdrawer ord 15
    };

// RECOVERED DECLARATION: TWservCrEvent. Only the two exported accessors the modules import are known;
// the object is always passed by reference, its layout is not needed.
class TWservCrEvent
    {
public:
    enum TEvent
        {
        // alfrenderstage: ConstructL 0xA4B8 registers for mask 0x80 and DoHandleEvent 0x8928 compares
        // Type() with 0x80, then reads WindowGroupIdentifier() -> the window-group change event.
        EWindowGroupChanged       = 0x80
        };
    IMPORT_C TUint32 Type() const;                     // wsgraphicdrawer ord 64 (alfrenderstage 0x8928)
    IMPORT_C TInt WindowGroupIdentifier() const;       // wsgraphicdrawer ord 70 (alfrenderstage 0x8928)
    };

// RECOVERED DECLARATION: MWsEventHandler. alfrenderstage sub-vtable 0x10A2C holds exactly one slot
// (0x8964, copy of DoHandleEvent 0x8928) and no ResolveObjectInterface.
class MWsEventHandler
    {
public:
    virtual void DoHandleEvent(const TWservCrEvent& aEvent) = 0;            // slot 0
    };

// RECOVERED DECLARATION: MWsGraphicDrawerEnvironment. Only slots 11 and 12 are called by the modules
// (alfrenderstage ConstructL 0xA4B8: vt+0x2C(this+0xC, 0x80); destructor 0x8614: vt+0x30(this+0xC)).
// Slots 0..10 are unknown (position only; argument counts not seen).
class MWsGraphicDrawerEnvironment
    {
public:
    virtual void Slot0_Unknown() = 0;
    virtual void Slot1_Unknown() = 0;
    virtual void Slot2_Unknown() = 0;
    virtual void Slot3_Unknown() = 0;
    virtual void Slot4_Unknown() = 0;
    virtual void Slot5_Unknown() = 0;
    virtual void Slot6_Unknown() = 0;
    virtual void Slot7_Unknown() = 0;
    virtual void Slot8_Unknown() = 0;
    virtual void Slot9_Unknown() = 0;
    virtual void Slot10_Unknown() = 0;
    // vt+0x2C: 2 arguments (handler, event mask); the result is not used [return type inferred]
    virtual TBool RegisterWsEventHandler(MWsEventHandler* aHandler, TUint32 aEvents) = 0;
    // vt+0x30: 1 argument (handler); the result is not used [return type inferred]
    virtual TBool UnregisterWsEventHandler(MWsEventHandler* aHandler) = 0;
    };

// RECOVERED DECLARATION: MWsScreen. gcerenderstage ConstructL 0x81FC calls vt+0x10 with no argument and
// gives the result to Gce::CGce::NewL(screen number): a Belle-only fifth virtual. Slot 0 is taken to be
// ResolveObjectInterface [inferred: every WSERV object interface]; slots 1..3 are position only.
class MWsScreen : public MWsObjectProvider
    {
public:
    virtual void Slot1_Unknown() = 0;
    virtual void Slot2_Unknown() = 0;
    virtual void Slot3_Unknown() = 0;
    virtual TInt ScreenNumber() const = 0;                                  // vt+0x10 [name inferred]
    };

#include <graphics/wsgraphicdrawerinterface.h>

#endif // RECOVERED_WSGRAPHICDRAWER_H

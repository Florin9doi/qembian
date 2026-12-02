// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
// Window tree seen by plug-ins (nodes, windows, groups, sprites, standard text cursors), the window-tree and
// draw-annotation observers, and the umbrella for the other object interfaces.
// Evidence: alfrenderstage.dll (NodeCreated 0x8D38, WindowRedrawStart 0x9ED0, DrawTextCursor 0x899C,
// vtables 0x10A48 / 0x10A88).
#ifndef RECOVERED_WSGRAPHICDRAWERINTERFACE_H
#define RECOVERED_WSGRAPHICDRAWERINTERFACE_H

#include <e32base.h>
#include <gdi.h>
#include <graphics/wsgraphicdrawer.h>

class MWsWindow;
class MWsWindowGroup;
class MWsSprite;
class MWsStandardTextCursor;

// RECOVERED DECLARATION: MWsClient. alfrenderstage NodeCreated 0x8D38 (group node): Client() result vt+8
// is sent as the client's secure id. Slots 0 and 1 are position only.
class MWsClient
    {
public:
    virtual void Slot0_Unknown() = 0;
    virtual void Slot1_Unknown() = 0;
    virtual TSecureId SecureId() const = 0;                                 // vt+0x08
    };

// RECOVERED DECLARATION: MWsWindowTreeNode. alfrenderstage NodeCreated 0x8D38 dispatches on vt+0 and
// calls vt+4 (client), vt+8 (sprite), vt+0xC (text cursor), vt+0x10 (group), vt+0x14 (walk to parent).
// No ResolveObjectInterface slot: slot 0 is the node type.
class MWsWindowTreeNode
    {
public:
    enum TType                                     // values compared in NodeCreated 0x8D38
        {
        EWinTreeNodeClient             = 0,
        EWinTreeNodeRoot               = 1,
        EWinTreeNodeGroup              = 2,
        EWinTreeNodeAnim               = 0x10,
        EWinTreeNodeSprite             = 0x11,
        EWinTreeNodeStandardTextCursor = 0x12
        };
    virtual TType NodeType() const = 0;                                     // vt+0x00
    virtual const MWsWindow* Window() const = 0;                            // vt+0x04
    virtual const MWsSprite* Sprite() const = 0;                            // vt+0x08
    virtual const MWsStandardTextCursor* StandardTextCursor() const = 0;    // vt+0x0C
    virtual const MWsWindowGroup* WindowGroup() const = 0;                  // vt+0x10
    virtual const MWsWindowTreeNode* ParentNode() const = 0;                // vt+0x14
    };

// RECOVERED DECLARATION: MWsWindow. alfrenderstage: vt+4 returns a point (origin, DrawTextCursor 0x899C
// gives it to SetOrigin), vt+8 a rectangle (absolute, compared with the window area in 0x9ED0), vt+0xC two
// words (size), vt+0x10 a word (sent as the window id), vt+0x20 a word (ordinal priority), vt+0x24 a
// region pointer (window area/shape, 0x9ED0 and AttributeChanged). Slots 0, 5..7 position only.
class MWsWindow
    {
public:
    virtual void Slot0_Unknown() = 0;
    virtual TPoint Origin() const = 0;                                      // vt+0x04
    virtual TRect AbsRect() const = 0;                                      // vt+0x08
    virtual TSize Size() const = 0;                                         // vt+0x0C [name inferred]
    virtual TUint32 Handle() const = 0;                                     // vt+0x10
    virtual void Slot5_Unknown() = 0;
    virtual void Slot6_Unknown() = 0;
    virtual void Slot7_Unknown() = 0;
    virtual TInt OrdinalPriority() const = 0;                               // vt+0x20
    virtual const TRegion& WindowArea() const = 0;                          // vt+0x24
    // Second name for slot 9 used by alfrenderstage chunk0.cpp (pointer form of the same call).
    inline const TRegion* Slot9_Region() const { return &WindowArea(); }
    };

// RECOVERED DECLARATION: MWsWindowGroup. NodeCreated 0x8D38: vt+0 = identifier, vt+0x10 = owning client.
class MWsWindowGroup
    {
public:
    virtual TInt Identifier() const = 0;                                    // vt+0x00
    virtual void Slot1_Unknown() = 0;
    virtual void Slot2_Unknown() = 0;
    virtual void Slot3_Unknown() = 0;
    virtual const MWsClient* Client() const = 0;                            // vt+0x10
    };

// RECOVERED DECLARATION: MWsSprite. NodeCreated 0x8D38: vt+0 returns a rectangle (hidden result pointer).
class MWsSprite
    {
public:
    virtual TRect Rect() const = 0;                                         // vt+0x00
    };

// RECOVERED DECLARATION: MWsStandardTextCursor. NodeCreated 0x8D38 reads all six slots; no
// ResolveObjectInterface (slot 0 is called with this only and returns a word).
class MWsStandardTextCursor
    {
public:
    virtual TInt Type() const = 0;                                          // vt+0x00
    virtual TRect Rect() const = 0;                                         // vt+0x04
    virtual TRect ClipRect() const = 0;                                     // vt+0x08
    virtual TUint Flags() const = 0;                                        // vt+0x0C
    virtual TRgb Color() const = 0;                                         // vt+0x10
    virtual TTimeIntervalMicroSeconds32 FlashInterval() const = 0;          // vt+0x14
    };

// RECOVERED DECLARATION: MWsWindowTreeObserver. alfrenderstage sub-vtable 0x10A48 (CAlfRenderStage +0x14):
// 14 slots, no ResolveObjectInterface. Belle has ElementAdded (slot 9, 0x9BF4) between
// TransparentRegionChanged and MovedToWindowGroup. Enum values from AttributeChanged/FlagChanged in
// alfrenderstage chunk0.cpp.
class MWsWindowTreeObserver
    {
public:
    enum TFlags { EVisible = 1, ENonFading, EAlphaChannelTransparencyEnabled, ECursorClipRectSet };
    enum TAttributes { ECursorType = 1, ECursorClipRect, ECursorFlags, ECursorColor, EWindowShape, EWindowGroupName };
    virtual void NodeCreated(const MWsWindowTreeNode& aWindowTreeNode, const MWsWindowTreeNode* aParent) = 0;   // 0
    virtual void NodeReleased(const MWsWindowTreeNode& aWindowTreeNode) = 0;                                    // 1
    virtual void NodeActivated(const MWsWindowTreeNode& aWindowTreeNode) = 0;                                   // 2
    virtual void NodeExtentChanged(const MWsWindowTreeNode& aWindowTreeNode, const TRect& aRect) = 0;           // 3
    virtual void SiblingOrderChanged(const MWsWindowTreeNode& aWindowTreeNode, TInt aNewPos) = 0;               // 4
    virtual void FlagChanged(const MWsWindowTreeNode& aWindowTreeNode, TInt aFlag, TBool aNewValue) = 0;        // 5
    virtual void AttributeChanged(const MWsWindowTreeNode& aWindowTreeNode, TInt aAttribute) = 0;               // 6
    virtual void FadeCountChanged(const MWsWindowTreeNode& aWindowTreeNode, TInt aFadeCount) = 0;               // 7
    virtual void TransparentRegionChanged(const MWsWindowTreeNode& aWindowTreeNode,
                                          const TRegion& aNewTransparentRegion,
                                          const TRegion* aNewOpaqueRegion) = 0;                                 // 8
    virtual void ElementAdded(const MWsWindowTreeNode& aWindowTreeNode, const TRect& aElement) = 0;             // 9 Belle
    virtual void MovedToWindowGroup(const MWsWindowTreeNode& aWindowTreeNode,
                                    const MWsWindowTreeNode& aNewWindowGroupNode) = 0;                          // 10
    virtual void WindowGroupChained(const MWsWindowTreeNode& aParent, const MWsWindowTreeNode& aChild) = 0;     // 11
    virtual void WindowGroupChainBrokenAfter(const MWsWindowTreeNode& aWindowGroupNode) = 0;                    // 12
    virtual void FadeAllChildren(const MWsWindowTreeNode& aWindowTreeNode, TBool aFaded) = 0;                   // 13
    };

// RECOVERED DECLARATION: MWsDrawAnnotationObserver, object id 33 (alfrenderstage ResolveObjectInterface
// 0x8718 -> +0x18). Sub-vtable 0x10A88: ResolveObjectInterface thunk (0x87D4) + 9 slots (0xA014..0xA3D4,
// in the order of CAlfRenderStage's annotation methods).
const TUint KMWsDrawAnnotationObserver = 33;
class MWsDrawAnnotationObserver : public MWsObjectProvider // alf 0x10A88
    {
public:
    virtual void WindowRedrawStart(const MWsWindowTreeNode& aWindowTreeNode, const TRegion& aRegion) = 0;     // 1
    virtual void WindowRedrawEnd(const MWsWindowTreeNode& aWindowTreeNode) = 0;                              // 2
    virtual void WindowAnimRedrawStart(const MWsWindowTreeNode& aWindowTreeNode, const TRegion& aRegion) = 0; // 3
    virtual void WindowAnimRedrawEnd(const MWsWindowTreeNode& aWindowTreeNode) = 0;                          // 4
    virtual void SpriteRedrawStart(const MWsWindowTreeNode& aWindowTreeNode, const TRegion& aRegion) = 0;     // 5
    virtual void SpriteRedrawEnd(const MWsWindowTreeNode& aWindowTreeNode) = 0;                              // 6
    virtual void SpriteFlash(const MWsWindowTreeNode& aWindowTreeNode, TBool aFlashOn) = 0;                  // 7
    virtual void SegmentRedrawStart(const TRegion& aRegion) = 0;                                             // 8
    virtual void SegmentRedrawEnd() = 0;                                                                     // 9
    };

#include <graphics/wssplashscreen.h>
#include <graphics/wstfxapplication.h>

#endif // RECOVERED_WSGRAPHICDRAWERINTERFACE_H

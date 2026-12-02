// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
#ifndef RECOVERED_WSCURSOR_H
#define RECOVERED_WSCURSOR_H

#include <e32base.h>
#include <gdi.h>
#include <textcursor.h>
#include <graphics/wsgraphicdrawer.h>

class MWsWindow;

// RECOVERED DECLARATION: object id, alfrenderstage ResolveObjectInterface 0x8718 returns +0x10 for 22.
const TUint KMWsTextCursor = 22;

// RECOVERED DECLARATION: TTextCursorInfo as alfrenderstage DrawTextCursor 0x899C reads it: +0 a pointer to
// the cursor rectangle (passed to DrawRect), +4 a pointer to a region (its count is tested), +8 the cursor
// type (compared with 1 and 2 = TTextCursor::ETypeRectangle/ETypeHollowRectangle), +0xC the window
// (vt+4 origin, vt+8 absolute rectangle). Further fields, if any, are not read.
class TTextCursorInfo
    {
public:
    inline TTextCursorInfo(const TRect& aCursorRect, const TRegion& aRegion, TInt aTextCursorType,
                           const MWsWindow* aWindow)
        : iCursorRect(aCursorRect), iRegion(aRegion), iTextCursorType(aTextCursorType), iWindow(aWindow) {}
public:
    const TRect& iCursorRect;           // +0x0
    const TRegion& iRegion;             // +0x4
    TInt iTextCursorType;               // +0x8
    const MWsWindow* iWindow;           // +0xC
    };

// RECOVERED DECLARATION: alfrenderstage sub-vtable 0x10A38 (+0x10): ResolveObjectInterface thunk 0x87DC
// + DrawTextCursor (thunk 0x8B08 -> 0x899C).
class MWsTextCursor : public MWsObjectProvider // alf 0x10A38
    {
public:
    virtual void DrawTextCursor(const TTextCursorInfo& aTextCursorInfo) = 0;       // 1
    };

#endif // RECOVERED_WSCURSOR_H

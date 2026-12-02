// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
// Application splash-screen interfaces (Belle addition). Evidence: sssrenderstage.dll
// (ResolveObjectInterface 0x84e0, CSssStore vtables 0xbf1c/0xbf30, GetSplashScreen 0x8c28).
#ifndef RECOVERED_WSSPLASHSCREEN_H
#define RECOVERED_WSSPLASHSCREEN_H

#include <e32base.h>
#include <graphics/wsgraphicdrawer.h>

class CFbsBitmap;

// RECOVERED DECLARATION: object ids answered by CSssRenderStage::ResolveObjectInterface 0x84e0.
const TUint KMWsSplashScreenProvider     = 0x27;   // -> CSssStore + 4
const TUint KMWsSplashScreenRegistration = 0x28;   // -> CSssStore + 8

// RECOVERED DECLARATION: request/cache key, 16 bytes hashed and compared as four words; inline
// constructor at sssrenderstage 0xa14c zeroes all four; field names from the module's assert strings.
struct TSplashScreenMetadata
    {
    TUid  iUid;        // +0x0
    TInt  iWidth;      // +0x4
    TInt  iHeight;     // +0x8
    TUint iFlags;      // +0xC
    inline TSplashScreenMetadata() : iUid(KNullUid), iWidth(0), iHeight(0), iFlags(0) {}
    };

// RECOVERED DECLARATION: sssrenderstage vtable 0xbf1c: [0] ord 15, [1] thunk 0x8d6c, [2] thunk 0x8d7a.
// Slot positions verified, names inferred.
class MWsSplashScreenProvider : public MWsObjectProvider
    {
public:
    virtual void GetSplashScreen(const TSplashScreenMetadata& aMetadata, CFbsBitmap& aBitmap,
                                 TRequestStatus& aStatus) = 0;                      // slot 1
    virtual void CancelGetSplashScreen(TRequestStatus& aStatus) = 0;                // slot 2 [arg inferred]
    };

// RECOVERED DECLARATION: sssrenderstage vtable 0xbf30: [0] ord 15, [1] 0x8ef4 (4 arguments).
class MWsSplashScreenRegistration : public MWsObjectProvider
    {
public:
    virtual void RegisterSplashScreen(TUid aUid, TInt aHandle1, TInt aHandle2, TInt aSuppressStored) = 0;  // slot 1
    };

#endif // RECOVERED_WSSPLASHSCREEN_H

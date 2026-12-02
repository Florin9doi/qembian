// HWRM power state plug-in interface (ECom interface 0x10205042), as emadaptation.dll implements it on the 808.
// RECOVERED DECLARATION: emadaptation.dll base-class vtable 0x80f2d014 (dtor, deleting dtor, CBase::Extension_),
// its object layout (+4 ECom destructor key, +8 callback, read at 0x80f2ce58), the callback call
// `callback->vtbl[0](key, value)` at 0x80f2ce5c, and the P&S keys of the public SDK header
// hwrmpowerstatesdkpskeys.h (KPSUidHWRMPowerState 0x10205041) whose values arrive through it.
// Not in the Symbian^3 SDK v1.0. Names are ours.
#ifndef RECOVERED_HWRM_POWERSTATEPLUGIN_H
#define RECOVERED_HWRM_POWERSTATEPLUGIN_H

#include <e32base.h>
#include <ecom/ecom.h>

const TUid KHWRMPowerStatePluginInterfaceUid = { 0x10205042 };  // ECom index: emadaptation.dll impl 0x102069AD

// Implemented by the HWRM server: it publishes aValue under KPSUidHWRMPowerState/aKey
// (1 KHWRMBatteryLevel, 2 KHWRMBatteryStatus, 3 KHWRMChargingStatus). [verified: P&S values seen on the 808 match]
class MHWRMPowerStatePluginCallback
    {
public:
    virtual void NotifyStateChange(const TUint32 aKey, TInt aValue) = 0;
    };

// Base of every power state plug-in. The plug-in has no virtual of its own: it is created, gets the callback
// written into iNotificationCallback by the creator after construction, and pushes values whenever it likes.
class CHWRMPowerStatePlugin : public CBase
    {
public:
    inline static CHWRMPowerStatePlugin* NewL(TUid aImplementationUid, MHWRMPowerStatePluginCallback* aCallback)
        {
        TAny* p = REComSession::CreateImplementationL(aImplementationUid,
            _FOFF(CHWRMPowerStatePlugin, iDestructorIDKey));
        CHWRMPowerStatePlugin* plugin = static_cast<CHWRMPowerStatePlugin*>(p);
        plugin->iNotificationCallback = aCallback;
        return plugin;
        }
    inline virtual ~CHWRMPowerStatePlugin() { REComSession::DestroyedImplementation(iDestructorIDKey); } // 0x80f2cedc
protected:
    TUid iDestructorIDKey;                              // +0x04
    MHWRMPowerStatePluginCallback* iNotificationCallback; // +0x08
    };

#endif

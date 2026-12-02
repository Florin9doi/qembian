// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
#ifndef RECOVERED_WSPLUGIN_H
#define RECOVERED_WSPLUGIN_H

#include <e32base.h>
#include <graphics/wsgraphicdrawer.h>

// RECOVERED DECLARATION: CWsPlugin, the ECom base of every WSERV plug-in. gcerenderstage primary vtable
// 0x96D4: D1, D0, CBase::Extension_, ConstructL(env&, data) 0x842E, PluginName 0x8436, ResolveObjectInterface
// 0x843A; sub-vtable 0x96FC (+4) = MWsObjectProvider. Size 0x10 (MWsRenderStageFactory follows at +0x10 in
// all three factories). Exports: ord 93 constructor, ord 96 destructor (ends in
// REComSession::DestroyedImplementation), ord 91 BaseConstructL(env&), ord 92 Env().
class CWsPlugin : public CBase, public MWsObjectProvider // gce 0x96D4
    {
public:
    IMPORT_C ~CWsPlugin();                                                  // ord 96
    virtual void ConstructL(MWsGraphicDrawerEnvironment& aEnv, const TDesC8& aData) = 0;  // vt+0x0C
    virtual const TDesC& PluginName() const = 0;                            // vt+0x10 [pure: always overridden]
protected:
    IMPORT_C CWsPlugin();                                                   // ord 93
    IMPORT_C void BaseConstructL(MWsGraphicDrawerEnvironment& aEnv);        // ord 91
    IMPORT_C MWsGraphicDrawerEnvironment& Env();                            // ord 92
private:
    TUid iDtor_ID_Key;                                                      // +0x08 [inferred: ECom key]
    TAny* iPimpl;                                                           // +0x0C [inferred]
    };

#endif // RECOVERED_WSPLUGIN_H

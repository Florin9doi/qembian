// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// The 808's ECam plug-in base classes (ECamPluginSupport.dll, Belle FP2 113.010.1508), as our own declarations.
// RECOVERED DECLARATION: src/recovered/ecampluginsupport/README.md (exports 10..18, vtable data ords 8/9:
// CCameraPlugin = CBase's 3 slots + the 49 CCamera virtuals of the SDK's ecam.h + 4 Construct virtuals at
// +0xD0..+0xDC; CCameraInfoPlugin = CBase's 3 slots + CamerasAvailable at +0x0C, ECom destructor key at +4).
// The CCamera virtuals come from the public Symbian^3 SDK's ecam.h (allowed platform API).
#ifndef RECOVERED_ECAMPLUGIN_H
#define RECOVERED_ECAMPLUGIN_H
#include <ecam.h>

// 8 bytes: CCamera's vptr, +4 iCameraStructure (CCameraStructure*: vptr, iDestructorKey, iCameraVersion), set by
// ECamPluginSupport's NewL after the ECom creation (src/recovered/ecampluginsupport/README.md "How the plug-in is found")
class CCameraPlugin : public CCamera
	{
public:
	IMPORT_C CCameraPlugin();                   // ord10: CCamera::CCamera() + vtable
	IMPORT_C ~CCameraPlugin();                  // ord12 (D1) / ord13 (D2): DestroyedImplementation(key), delete structure
	IMPORT_C TInt CameraVersion();              // ord18: 1 = CCamera::NewL, 2 = New2L

	// +0xD0..+0xDC: called by ECamPluginSupport ords 21, 19, 22, 20 right after the creation
	virtual void Construct2L(MCameraObserver& aObserver, TInt aCameraIndex) = 0;
	virtual void Construct2DupL(MCameraObserver& aObserver, TInt aCameraHandle) = 0;
	virtual void Construct2L(MCameraObserver2& aObserver, TInt aCameraIndex, TInt aPriority) = 0;
	virtual void Construct2DupL(MCameraObserver2& aObserver, TInt aCameraHandle) = 0;
private:
	TAny* iCameraStructure;
	};

// 8 bytes: vptr, +4 ECom destructor key (ECom's key-offset creation form, offset 4)
class CCameraInfoPlugin : public CBase
	{
public:
	IMPORT_C CCameraInfoPlugin();               // ord14
	IMPORT_C ~CCameraInfoPlugin();              // ord16 (D1) / ord17 (D2): DestroyedImplementation(iDestructorKey)
	virtual TInt CamerasAvailable() = 0;        // +0x0C
private:
	TUid iDestructorKey;
	};

// ECom identity of the 808's plug-in (cameraplugin.dll, dll uid 0x101F87DB; registration in the firmware)
const TInt KUidOnboardCameraPluginValue = 0x1020707F;       // CCameraPlugin interface
const TInt KUidOnboardCameraInfoPluginValue = 0x10207080;   // CCameraInfoPlugin interface
const TInt KUidNokiaCameraImplValue = 0x101F87DC;           // "ECam Nokia Plugin"
const TInt KUidNokiaCameraInfoImplValue = 0x101F87DD;       // "ECam Nokia InfoPlugin"
#endif

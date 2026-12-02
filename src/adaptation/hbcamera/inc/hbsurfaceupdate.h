// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// RSurfaceUpdateSession of the 808's surfaceupdateclient.dll (uid3 0x10282ff1), the part our camera plug-in uses
// (the Symbian^3 SDK has neither header nor import library).
// RECOVERED DECLARATION: 808 surfaceupdateclient.dll: ord9 (constructor) clears 6 words = 24 bytes [V Ghidra
// 0x80dda3f8]; ord7 Connect(TInt aMessageSlots) creates the session [V 0x80dda424]; ord1 SubmitUpdate(screen, surface,
// buffer, region) [V 0x80dda5be]; ordinals used by the firmware's camctrlgeneral.dll: 1, 2, 5, 6, 7, 8
// (tools/import_index.py); names: the Symbian^3 ABI's mangling of the same calls. Import library: imports/surfaceupdateclient.def.
#ifndef HBSURFACEUPDATE_H
#define HBSURFACEUPDATE_H
#include <e32std.h>
#include <graphics/surface.h>

class TRegion;
class RSurfaceUpdateSession : public RSessionBase
	{
public:
	IMPORT_C RSurfaceUpdateSession();                                                   // ord8 (C1)
	IMPORT_C TInt Connect(TInt aMessageSlots);                                         // ord7
	IMPORT_C void Close();                                                             // ord6
	IMPORT_C TInt SubmitUpdate(TInt aScreen, const TSurfaceId& aSurface, TInt aBuffer, const TRegion* aRegion); // ord1
private:
	TInt iData[5];                              // 24 bytes with the handle [V ord9]
	};
#endif

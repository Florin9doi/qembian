// N95 d_display.ldd stand-in (see tablestub.h): channel "DisplayDriver" used by the N95's
// r_display.dll (CDisplayDriver): scdv.dll (WSERV's screen driver) and, through
// power_save_display_mode.dll, the screensaver. The real driver is documented in
// docs/devices/nokia-n95-8gb-rm320/nokia-d_display.md (section 4 = what this stand-in follows). Geometry and the frame buffer
// come from HAL (our lcd_n95 driver); the Syborg frame buffer is always live, so screen updates
// (ctl 8/9) need no copy.
//
//   ctl 3 {start,end,fullColour}  partial display (screensaver): only panel rows start..end lit.
//                                 Panel rows are rows of the native landscape panel, so in the
//                                 picture they are rows at rotation index 0/2 and columns at 1/3
//                                 (WSERV switches rotation with req 0x8003; the screensaver passes
//                                 its UI Y range at 0/2 and X range at 1/3 accordingly).
//                                 Programmed into the Syborg fb (PARTIAL_* registers)
//   ctl 4                         cancel partial display
//   ctl 5 -> TInt                 partial display active
//   Belle (d_display.partial_belle: the 808's r_display.dll, through power_save_display_mode.dll; the big-clock
//   screensaver, docs/research/808-idle-screen.md):
//   ctl 7 {startRow, endRow, a3, a4}  enter partial mode / move the band (every minute, burn-in): panel rows
//                                 start..end (inclusive) stay lit. a3 a pointer, a4 = 0 [I: buffer, colour mode];
//                                 shown in full colour [I]
//   ctl 8                         leave partial mode (instead of the N95 numbering's screen update)
//   ctl 9 -> TInt                 query before each ctl 7: 0 (r_display ord24 returns it, starting from 0; the
//                                 screensaver goes on to ctl 7 with 0 [V], the value's meaning [I])
//   ctl 10 (screen by value)      select screen: only 0
//   ctl 11 -> 26 words            capabilities (table below; 23 words on the N73, whose
//                                 CDisplayDriver keeps 0x5c bytes for them: board config d_display.caps)
//   ctl 26 -> TInt                current rotation index
//   ctl 31 -> TInt                scan-line bytes
//   req 0x8001 (sub)              panel self-test: sub 0 only
//   req 0x8002 (mode index)       colour mode: 1 = EColor16MU only (our fb is 32 bpp)
//   req 0x8003 (rotation index)   0, 2, 3 (90 degrees is not supported by the panel). ScDv then
//                                 draws the picture in that orientation (240x320 at 3, 320x240 at
//                                 0/2) into the frame buffer, line pitch always 1280 bytes (ctl 31,
//                                 as on the device); the display controller (the Syborg fb,
//                                 ORIENTATION register) rotates it onto the portrait screen
//   req 0x23                      display event notification: stays pending (as on the device)
//   req 0x7f01                    ours (not on the device): complete at the next vsync. Used by the
//                                 sygl blob's eglSwapBuffers (src/n95gl, hack H-vsync-wait)
#include "tablestub.h"
#include "syborg.h"
#include "boardconfig.h"
#include "posting_checks.h"

// Per device (board config from the profile's [board.display], tools/device.py board_config; the
// defaults are the N95's): caps block size, native panel orientation, scan-line bytes (ctl 31 and the
// LCD HAL's stride), panel rows (partial display), and which rotation indexes the panel accepts.
const TInt KMaxCapsWords = 28;		// KCaps below
static TInt CapsWords = 26;			// d_display.caps
static TBool NativeLandscape = ETrue;	// d_display.native=landscape|portrait
static TInt FbPitch = 1280;			// d_display.pitch
static TInt Screen1W = 0, Screen1H = 0;	// d_display.screen1 = "WxH": a second panel (E90 cover); 0 = one screen
static TInt PitchTurned = 0;			// d_display.pitch_turned: the stride while the picture is turned a quarter
										// (portrait panel showing a landscape mode); 0 = FbPitch at every rotation
static TUint PanelRows = 240;			// d_display.rows
static TBool PartialCtls = ETrue;		// d_display.partial: controls 3..5 are the partial display mode
static TBool PartialBelle = EFalse;		// d_display.partial_belle: controls 7/8/9 are Belle's partial display mode
static TBool PanelCopy = EFalse;		// d_display.panel: the panel shows what ctl 8/9 posted (see PanelUpdate)
static TBool Posting = EFalse;			// d_display.posting: the posting (overlay) API ctl 15..22 + 44/45, req 0x2001/0x2002,
										// as the C6-00's d_display.ldd (docs/research/c6-posting-api.md); off = ignored as before
static TInt PanelUpdate(TInt aX, TInt aY, TInt aW, TInt aH);
static void ReadDisplayConfig()
	{
	char b[16];
	CapsWords = BoardConfigInt("d_display.caps", 26);
	if (CapsWords < 1 || CapsWords > KMaxCapsWords)
		CapsWords = 26;
	if (BoardConfig("d_display.native", b, sizeof(b)) > 0)
		NativeLandscape = b[0] == 'l';
	FbPitch = BoardConfigInt("d_display.pitch", 1280);
	PitchTurned = BoardConfigInt("d_display.pitch_turned", 0);
	if (BoardConfig("d_display.screen1", b, sizeof(b)) > 0)
		{
		const char* c = b;			// "WxH"
		while (*c >= '0' && *c <= '9')
			Screen1W = Screen1W * 10 + (*c++ - '0');
		if (*c)
			++c;
		while (*c >= '0' && *c <= '9')
			Screen1H = Screen1H * 10 + (*c++ - '0');
		}
	PanelRows = BoardConfigInt("d_display.rows", NativeLandscape ? 240 : 320);
	// the N95/5800 driver's partial (power save) display mode; the N8's driver has none, and Belle's
	// TV-out behaviour plugin uses control 3 for something else (args 1,0,1,1; it panics on an error)
	PartialCtls = BoardConfigInt("d_display.partial", 1) != 0;
	// Belle's (808) partial mode on controls 7/8/9 (r_display ord15/17/24): the screensaver's big clock
	PartialBelle = BoardConfigInt("d_display.partial_belle", 0) != 0;
	PanelCopy = BoardConfigInt("d_display.panel", 0) != 0;
	Posting = BoardConfigInt("d_display.posting", 0) != 0;
	Kern::Printf("SYBSTUB: DisplayDriver %s panel, %d caps words, stride %d, %d panel rows",
				 NativeLandscape ? "landscape" : "portrait", CapsWords, FbPitch, PanelRows);
	}

static TUint32 KCaps[KMaxCapsWords] =		// N95 26 words, N73 23, 5730 27 (d_display.caps); words 26.. unknown, 0
	{
	1,				// +0  display present
	0,				// +4  caller is the window server (ScDv ignores it)
	1,				// +8  DSB buffers supported (as on the device): CDirectScreenBitmap uses ctl 23/24/25 +
					//     req 0x2003/0x2004, paced by vsync (with 0 ScDv draws on heap memory and its
					//     EndUpdate completes at once: no frame pacing)
	0,				// +12
	0, 0,			// +16 partial-width updates, +20 update retry strategy (0 on the N95)
	0, 0,			// +24/+28 current height/width (real 240/320, swapped after rotation; ScDv
					//         does not need them, left 0 as before)
	240,			// +32 max partial-display lines (power_save_display_mode reports it; = d_display.rows)
	0, 1, 1,		// +36/+40/+44 rotation 90/180/270 (the N95 panel cannot do 90; a portrait panel
					//             gets 1, 1, 1 in Install)
	0,				// +48 EColor4K
	0,				// +52 EColor64K: real 1; off because our frame buffer is 32 bpp only
	0,				// +56 EColor16M
	1,				// +60 EColor16MU (N95 wsini.ini asks for it)
	0,				// +64 EColor16MA
	0, 0, 0, 0, 0,	// +68..+84
	1, 1,			// +88/+92 constants on the device (meaning unknown)
	0, 0,			// +96/+100
	0, 0			// +104/+108 (5730's 27th word; meaning unknown)
	};

// partial-display state (one panel) and the current rotation index (req 0x8003)
static TInt PartialActive;
static TUint PartialStart, PartialEnd;
static TBool PartialFullColour;
static TUint Rotation = 0;

// the stride ScDv draws with (ctl 31) and the frame buffer scans (ROW_PITCH 0: the picture's width x 4) at the current
// rotation. A portrait panel (6720, E52) draws 240x320 with 960-byte lines and 320x240 (Photos) with 1280: one fixed
// pitch broke one of them (stripes, 2026-11-17)
static TInt CurPitch()
	{
	TBool turned = NativeLandscape ? (Rotation & 1) == 0 : (Rotation & 1) != 0;
	return PitchTurned && turned ? PitchTurned : FbPitch;
	}

// Syborg fb registers (src/qemu-syborg/hw/arm/syborg_fb.c)
enum { KFbOrientation = 4, KFbPartialStart = 14, KFbPartialEnd = 15, KFbPartialMode = 16 };

// The phone is held portrait: the portrait UI (rotation index 3) is upright on the screen. The
// controller turns the picture by (3 - index) quarter turns, so at the native index 0 (the
// screensaver) the landscape picture's top is at the screen's left edge (inferred from the
// screensaver passing its portrait X range as panel rows unreversed at index 3; confirmed by the
// owner against the real N95 8GB).
// A native portrait panel (N73) shows rotation index 0 upright, so the controller turns the picture
// by index quarter turns the other way [I: no landscape use seen yet on such a phone].
static void SetFbOrientation()
	{
	WriteReg(KHwBaseClcd, KFbOrientation, (NativeLandscape ? 3 - Rotation : 4 - Rotation) & 3);
	}

static void SetPartial(TBool aOn, TUint aStart, TUint aEnd, TBool aFullColour)
	{
	PartialActive = aOn;
	PartialStart = aStart;
	PartialEnd = aEnd;
	PartialFullColour = aFullColour;
	TBool rows = (Rotation & 1) == 0;	// panel rows are picture rows unless rotated by 90/270
	if (Rotation == 2)					// upside-down landscape: panel row r = picture row 239-r
		{
		TUint s = aStart;
		aStart = PanelRows - 1 - aEnd;
		aEnd = PanelRows - 1 - s;
		}
	WriteReg(KHwBaseClcd, KFbPartialStart, aStart);
	WriteReg(KHwBaseClcd, KFbPartialEnd, aEnd);
	WriteReg(KHwBaseClcd, KFbPartialMode, (aOn ? 1 : 0) | (aFullColour ? 2 : 0) | (rows ? 4 : 0));
	}

// Host GL backend (ours, not on the device): the sygl blob (src/n95gl/hw.c) sends its rasteriser's
// command stream through these controls to the syborg-gl QEMU device (syborg_gl.c,
// syborg_gl_proto.h). The stream is copied into contiguous RAM the device reads; read-backs come back
// the same way. Hack H-gles-host.
//   ctl 0x7f10 -> 2 words          {1 = device present and host GL ready (0 = software), caller's thread id}
//   ctl 0x7f11 {cmd, len, out, outLen}  run a command buffer; out/outLen: where SYGL_READ results go
//   ctl 0x7f12 a1 = SyglKick*        run the buffers it names in place (the device reads and writes
//                                    the caller's memory through its page tables): no copies
//   ctl 0x7f13 -> 1 word             the device's register page mapped user-writable (or 0): the
//                                    caller writes SyglKick addresses to KICK itself, no kernel call;
//                                    its address space is bound to it (0 when it cannot be: shared)
// Host objects (surfaces, textures) belong to a process (the owner id ctl 0x7f10 returns); when a
// process's last DisplayDriver channel closes (exit, kill, panic) the stand-in sends
// SYGL_OWNER_FREE for it, so the device's tables do not fill up with the dead.
// Authority (docs/gpu-boundary-roadmap.md phase 1): the device reaches guest memory with the user's
// permissions only, and lets user mode write KICK alone. The kernel says whose a run is: PID/FLAGS before
// each run it makes (under GlLock), and BIND at ctl 0x7f13, which ties the caller's user address space to
// its process for its own kicks. The window server (SID 0x10003B20) gets the compositor right.
const TUint KHwBaseGl = KHwBasePeripherals + 0x0f * KHwLinSeparation;
enum { KGlId = 0, KGlCaps = 1, KGlBuf = 2, KGlLen = 3, KGlExec = 4, KGlOut = 5, KGlOutLen = 6, KGlKick = 7,
	   KGlPid = 8, KGlFlags = 9, KGlBind = 10 };
const TUint32 KGlRightKernel = 1, KGlRightCompositor = 2;
const TUint32 KWservSid = 0x10003B20;
const TUint32 KGlDeviceId = 0xc51d0011;
const TInt KGlBufSize = 1 << 20;		// commands; and as much again for read-backs (bands: hw.c)
static DPlatChunkHw* GlChunk;
static TPhysAddr GlPhys;
static TInt GlState;					// 0 unknown, 1 ready, -1 none
static DMutex* GlLock;
static DPlatChunkHw* GlUserRegs;		// the register page, user-writable (ctl 0x7f13)
static TInt GlUserRegsState;			// 0 not tried, 1 mapped, -1 failed

static TInt GlReady()
	{
	if (GlState == 0)
		{
		GlState = -1;
		if (ReadReg(KHwBaseGl, KGlId) == KGlDeviceId && ReadReg(KHwBaseGl, KGlCaps) == 1)
			{
			NKern::ThreadEnterCS();
			TInt r = Kern::MutexCreate(GlLock, _L("SyGl"), KMutexOrdGeneral0);
			if (r == KErrNone)
				r = Epoc::AllocPhysicalRam(2 * KGlBufSize, GlPhys, 12);
			if (r == KErrNone)
				r = DPlatChunkHw::New(GlChunk, GlPhys, 2 * KGlBufSize, EMapAttrSupRw | EMapAttrFullyBlocking);
			NKern::ThreadLeaveCS();
			GlState = r == KErrNone ? 1 : -1;
			Kern::Printf("SYBSTUB: DisplayDriver host GL %s (%d)", GlState > 0 ? "ready" : "unavailable", r);
			}
		else
			Kern::Printf("SYBSTUB: DisplayDriver no host GL device: software rendering");
		}
	return GlState > 0;
	}

// a command buffer from the kernel itself (OWNER_FREE at channel close)
static void GlRunKernel(const TUint32* aWords, TInt aCount)
	{
	if (!GlReady())
		return;
	NKern::ThreadEnterCS();
	Kern::MutexWait(*GlLock);
	memcpy((TUint8*)GlChunk->LinearAddress(), aWords, aCount * 4);
	WriteReg(KHwBaseGl, KGlPid, 0);
	WriteReg(KHwBaseGl, KGlFlags, KGlRightKernel);
	WriteReg(KHwBaseGl, KGlBuf, GlPhys);
	WriteReg(KHwBaseGl, KGlLen, aCount * 4);
	WriteReg(KHwBaseGl, KGlOut, GlPhys + KGlBufSize);
	WriteReg(KHwBaseGl, KGlOutLen, 0);
	WriteReg(KHwBaseGl, KGlExec, 1);
	Kern::MutexSignal(*GlLock);
	NKern::ThreadLeaveCS();
	}

// open DisplayDriver channels per process: the host objects go with the last one
const TInt KGlOwners = 256;			// processes with a DisplayDriver channel; beyond that: no host GL
static struct { TUint32 iPid; TInt iCount; } GlOwners[KGlOwners];
static NFastMutex GlOwnersLock;

static void GlOwnerOpened(TUint32 aPid)
	{
	NKern::FMWait(&GlOwnersLock);
	TInt freeSlot = -1;
	for (TInt i = 0; i < KGlOwners; ++i)
		{
		if (GlOwners[i].iCount && GlOwners[i].iPid == aPid)
			{
			GlOwners[i].iCount++;
			NKern::FMSignal(&GlOwnersLock);
			return;
			}
		if (!GlOwners[i].iCount && freeSlot < 0)
			freeSlot = i;
		}
	if (freeSlot >= 0)				// table full: the process gets no host GL (GlOwnerTracked)
		{
		GlOwners[freeSlot].iPid = aPid;
		GlOwners[freeSlot].iCount = 1;
		}
	NKern::FMSignal(&GlOwnersLock);
	}

// host GL only for a process whose objects will be freed at its exit
static TBool GlOwnerTracked(TUint32 aPid)
	{
	TBool found = EFalse;
	NKern::FMWait(&GlOwnersLock);
	for (TInt i = 0; i < KGlOwners && !found; ++i)
		found = GlOwners[i].iCount && GlOwners[i].iPid == aPid;
	NKern::FMSignal(&GlOwnersLock);
	return found;
	}

static TUint32 GlRights(DThread* aClient)
	{
	return Kern::ProcessSecureId(aClient->iOwningProcess) == KWservSid ? KGlRightCompositor : 0;
	}

static void GlOwnerClosed(TUint32 aPid)
	{
	TBool last = EFalse;
	NKern::FMWait(&GlOwnersLock);
	for (TInt i = 0; i < KGlOwners; ++i)
		if (GlOwners[i].iCount && GlOwners[i].iPid == aPid)
			{
			last = --GlOwners[i].iCount == 0;
			break;
			}
	NKern::FMSignal(&GlOwnersLock);
	if (last && GlState > 0)
		{
		const TUint32 cmd[3] = { 9 /* SYGL_OWNER_FREE */, 3, aPid };
		GlRunKernel(cmd, 3);
		}
	}

static TInt GlSubmit(DThread* aClient, const TUint32* aW)
	{
	if (!GlReady())
		return KErrNotSupported;
	TUint len = aW[1], outLen = aW[3];
	if (len < 8 || len > (TUint)KGlBufSize || outLen > (TUint)KGlBufSize)
		return KErrArgument;
	TUint8* in = (TUint8*)GlChunk->LinearAddress();
	TUint8* out = in + KGlBufSize;
	NKern::ThreadEnterCS();
	Kern::MutexWait(*GlLock);
	TInt r = Kern::ThreadRawRead(aClient, (TAny*)aW[0], in, len);
	if (r == KErrNone)
		{
		WriteReg(KHwBaseGl, KGlPid, aClient->iOwningProcess->iId);
		WriteReg(KHwBaseGl, KGlFlags, GlRights(aClient));
		WriteReg(KHwBaseGl, KGlBuf, GlPhys);
		WriteReg(KHwBaseGl, KGlLen, len);
		WriteReg(KHwBaseGl, KGlOut, GlPhys + KGlBufSize);
		WriteReg(KHwBaseGl, KGlOutLen, outLen);
		WriteReg(KHwBaseGl, KGlExec, 1);			// runs synchronously in the device
		TUint32 res = ReadReg(KHwBaseGl, KGlExec);
		if (res)
			r = KErrGeneral;
		if (r == KErrNone && outLen)
			r = Kern::ThreadRawWrite(aClient, (TAny*)aW[2], out, outLen);
		}
	Kern::MutexSignal(*GlLock);
	NKern::ThreadLeaveCS();
	return r;
	}

// a band from a partial-mode request: start..end panel rows, end inclusive; an exclusive bottom (end = panel rows, the
// 5730's screensaver) is taken as the last row. EFalse: outside the panel or empty
static TBool PartialBand(TUint aStart, TUint aEnd, TUint& aEndOut)
	{
	aEndOut = aEnd == PanelRows && aStart < aEnd ? PanelRows - 1 : aEnd;
	return aStart < aEndOut && aEndOut < PanelRows;
	}

// Belle's partial mode (d_display.partial_belle), controls 7/8/9 (see the top of the file)
static TInt BellePartialCtl(DThread* aClient, TInt aFn, TAny* a1, const TUint32* aWords)
	{
	switch (aFn)
		{
	case 7:
		{
		TUint end;
		if (!PartialBand(aWords[0], aWords[1], end))
			return KErrArgument;
		SetPartial(ETrue, aWords[0], end, ETrue);
		Kern::Printf("SYBSTUB: DisplayDriver partial display (Belle) panel rows %d..%d, a3 %08x a4 %d, rotation %d",
					 aWords[0], end, aWords[2], aWords[3], Rotation);
		return KErrNone;
		}
	case 8:
		if (PartialActive)
			Kern::Printf("SYBSTUB: DisplayDriver partial display (Belle) left");
		SetPartial(EFalse, 0, 0, EFalse);
		return KErrNone;
	default:		// 9
		{
		TInt v = 0;
		return Kern::ThreadRawWrite(aClient, a1, &v, sizeof(TInt));
		}
		}
	}

static TInt DisplayCtl(DThread* aClient, TInt aFn, TAny* a1, TAny*, const TUint32* aWords)
	{
	if (!PartialCtls && aFn >= 3 && aFn <= 5)
		return KStubNotHandled;		// not this driver's partial mode: the table / generic answer
	if (PartialBelle && aFn >= 7 && aFn <= 9)
		return BellePartialCtl(aClient, aFn, a1, aWords);
	if (aFn >= 0x7f11 && aFn <= 0x7f13 && !GlOwnerTracked(aClient->iOwningProcess->iId))
		return KErrNotSupported;
	switch (aFn)
		{
	case 0x7f10:	// {ready, owner}: owner = the caller's process id (hw.c's surface ids and texture
		{			// keys are addresses, unique in one process, and any of its threads may use them)
		TUint32 pid = aClient->iOwningProcess->iId;
		TUint32 q[2] = { (TUint32)(GlReady() && GlOwnerTracked(pid)), pid };
		return Kern::ThreadRawWrite(aClient, a1, q, sizeof(q));
		}
	case 0x7f11:
		return GlSubmit(aClient, aWords);
	case 0x7f12:	// in place: the device translates the caller's addresses while this write runs
		{
		if (!GlReady())
			return KErrNotSupported;
		NKern::ThreadEnterCS();
		Kern::MutexWait(*GlLock);			// PID/FLAGS and the kick together
		WriteReg(KHwBaseGl, KGlPid, aClient->iOwningProcess->iId);
		WriteReg(KHwBaseGl, KGlFlags, GlRights(aClient));
		WriteReg(KHwBaseGl, KGlKick, (TUint32)a1);
		TUint32 res = ReadReg(KHwBaseGl, KGlKick);
		Kern::MutexSignal(*GlLock);
		NKern::ThreadLeaveCS();
		return res == 0 ? KErrNone : res == 0xffffffffu ? KErrBadDescriptor : KErrGeneral;
		}
	case 0x7f13:
		{
		TUint32 lin = 0;
		if (GlReady())
			{
			NKern::ThreadEnterCS();
			Kern::MutexWait(*GlLock);
			if (GlUserRegsState == 0)
				{
				TPhysAddr phys = Epoc::LinearToPhysical(KHwBaseGl);
				TInt r = phys == KPhysAddrInvalid ? KErrNotFound
						: DPlatChunkHw::New(GlUserRegs, phys, 0x1000, EMapAttrUserRw | EMapAttrFullyBlocking);
				GlUserRegsState = r == KErrNone ? 1 : -1;
				Kern::Printf("SYBSTUB: DisplayDriver host GL registers for user mode: %d (phys %08x lin %08x)", r,
							 phys, r == KErrNone ? GlUserRegs->LinearAddress() : 0);
				}
			TUint32 bound = 0;
			if (GlUserRegsState > 0)		// this process's own kicks: its address space is its identity
				{
				TUint32 rights = GlRights(aClient);
				WriteReg(KHwBaseGl, KGlFlags, rights);
				WriteReg(KHwBaseGl, KGlBind, aClient->iOwningProcess->iId);
				bound = ReadReg(KHwBaseGl, KGlBind);
				Kern::Printf("SYBSTUB: DisplayDriver host GL bind pid %d sid %08x rights %d: %d",
							 aClient->iOwningProcess->iId, (TUint)Kern::ProcessSecureId(aClient->iOwningProcess),
							 rights, bound);
				}
			Kern::MutexSignal(*GlLock);
			NKern::ThreadLeaveCS();
			if (bound)
				lin = GlUserRegs->LinearAddress();
			}
		return Kern::ThreadRawWrite(aClient, a1, &lin, sizeof(lin));
		}
	case 3:		// {startRow, endRow, fullColour}: start < end < panel rows
		// the 5730's screensaver passes TRect::iBr.iY, an exclusive bottom: a band down to the last row arrives as
		// end = panel rows (docs/research/5730-partial-display.md) and was refused with KErrArgument
		{
		TUint end;
		if (!PartialBand(aWords[0], aWords[1], end))
			return KErrArgument;
		SetPartial(ETrue, aWords[0], end, aWords[2] != 0);
		Kern::Printf("SYBSTUB: DisplayDriver partial display panel rows %d..%d %s, rotation %d -> picture %s",
					 aWords[0], end, aWords[2] ? "full colour" : "8 colours", Rotation,
					 (Rotation & 1) ? "columns" : "rows");
		return KErrNone;
		}
	case 4:
		SetPartial(EFalse, 0, 0, EFalse);
		return KErrNone;
	case 5:
		return Kern::ThreadRawWrite(aClient, a1, &PartialActive, sizeof(TInt));
	case 10:	// screen index by value
		return (TInt)a1 == 0 ? KErrNone : KErrNotSupported;
	case 11:	// capabilities: exactly the client's block size (d_display.caps words)
		return Kern::ThreadRawWrite(aClient, a1, KCaps, CapsWords * sizeof(TUint32));
	case 31:	// scan-line bytes (r_display export 77 on the N95): the frame buffer stride, as on the
				// device (N95: 320 x 4 at every rotation; lcd_n95 programs the same pitch)
		{
		TInt pitch = CurPitch();
		return Kern::ThreadRawWrite(aClient, a1, &pitch, sizeof(TInt));
		}
	case 8:		// update the whole screen (d_display.panel; else the frame buffer is live: nothing to do)
	case 9:		// update a rect: a1 -> {x | w<<16, y | h<<16}, 0xffff = the whole width / height
		{
		if (!PanelCopy)
			return KStubNotHandled;
		TUint32 r[2] = { 0xffffffffu, 0xffffffffu };
		if (aFn == 9 && Kern::ThreadRawRead(aClient, a1, r, sizeof(r)) != KErrNone)
			return KErrArgument;
		TInt x = r[0] & 0xffff, w = r[0] >> 16, y = r[1] & 0xffff, h = r[1] >> 16;
		if (x == 0xffff || w == 0xffff)
			x = 0, w = 0xffff;
		if (y == 0xffff || h == 0xffff)
			y = 0, h = 0xffff;
		return PanelUpdate(x, y, Max(w, 1), Max(h, 1));		// w/h 0 -> 1, as the real driver
		}
	case 26:	// current rotation index (last req 0x8003). r_display ord59 swaps HAL's native
				// 320x240 to the current 240x320 with it (CDirectScreenBitmap checks its rect so)
		return Kern::ThreadRawWrite(aClient, a1, &Rotation, sizeof(TInt));
		}
	return KStubNotHandled;
	}

static TInt DisplayReq(DThread*, TInt aReq, const TUint32* aArgs, TInt)
	{
	switch (aReq)
		{
	case 0x8001: return aArgs[0] == 0 ? KErrNone : KErrNotSupported;
	case 0x8002: return aArgs[0] == 1 ? KErrNone : KErrNotSupported;
	case 0x8003:
		if (aArgs[0] > 3 || (aArgs[0] && !KCaps[8 + aArgs[0]]))	// caps words 9..11: 90/180/270
			return KErrNotSupported;
		Rotation = aArgs[0];
		SetFbOrientation();
		if (PartialActive)		// the panel band stays, its place in the picture moves
			SetPartial(ETrue, PartialStart, PartialEnd, PartialFullColour);
		return KErrNone;
		}
	return KStubNotHandled;
	}

static const SStubCtl KCtl[] =
	{
	{ KStubRequest | 0x23, EPendRequest, 0, 0, 0 },
	};

// ---------------------------------------------------------------------------------------------
// Direct screen bitmap (DSB): CDirectScreenBitmap in ScDv, through r_display (docs/devices/nokia-n95-8gb-rm320/nokia-d_display.md
// section 2, caps word 2 = 1). Games draw into a driver buffer and post it with EndUpdate, which
// completes only after the frame went to the panel: that is the frame pacing games rely on.
//   ctl 23 a1 -> {x | w<<16, y | h<<16}, a2 = 1 double buffer / 2 incremental (single buffer)
//          create the buffer(s): physical RAM mapped user-readable/writable at one global address
//          (like the frame buffer itself, which ScDv also writes from user side)
//   ctl 24 a1 <- {TDisplayMode, address, w, h, line bytes, pixel shift, 0}
//          = BeginUpdate. r_display would treat word 1 as a chunk handle and add word 6 only when
//          caps word 3 != 0; the N95 reports 0 there, so the address is used as it is.
//          -18 no buffer, -39 a buffer is already being drawn (begun, not posted)
//   ctl 25 release (pending EndUpdate completes with KErrCancel)
//   req 0x2003        EndUpdate, whole buffer
//   req 0x2004 a1 ->  EndUpdate for the rect {x | w<<16, y | h<<16} (screen coordinates)
// A posted buffer is copied into the Syborg frame buffer at the next vsync (fb INT_CAUSE bit 0,
// fixed rate, QEMU property syborg-fb.refresh-rate, default 60 Hz) and the request completes then,
// so EndUpdate-paced loops run at the panel rate. WSERV's own updates (ctl 8/9) are not paced:
// the frame buffer is always live. Coordinates are portrait (our frame buffer memory layout).
// ---------------------------------------------------------------------------------------------
const TInt KFbW = 240, KFbH = 320, KBpp = 4;	// stride: FbPitch (ctl 31)
enum { KFbBase = 1, KFbIntMask = 6, KFbIntCause = 7, KFbFrameCount = 17, KFbRefreshRate = 18 };
const TInt KErrDsbBusy = -39;			// value the real driver returns (FUN_8012aa20)
const TInt KDisplayModeColor16MU = 11;	// TDisplayMode EColor16MU

struct SDsb
	{
	DPlatChunkHw* iChunk;	// global mapping of the buffers (user accessible)
	TPhysAddr iPhys;
	TLinAddr iKern;			// address of buffer 0 (same for kernel and user)
	TAny* iOwner;			// channel that created it
	TInt iX, iY, iW, iH;	// screen rect (portrait)
	TInt iBufBytes, iBuffers, iBack;	// buffer size, 1 or 2 buffers, buffer handed out next
	TBool iBegun;			// ctl 24 done, EndUpdate not yet
	// posted frame waiting for the vsync
	TBool iPending;
	DThread* iReqThread;
	TRequestStatus* iReqStatus;
	TAny* iReqChannel;
	TInt iReqBuf, iRx, iRy, iRw, iRh;
	TUint iFrames;			// frames presented
	};
static SDsb Dsb;
static NFastMutex DsbLock;
static DPlatChunkHw* FbChunk;
static TUint8* FbKern;

// ---- the panel (d_display.panel = 1): the real driver has no continuous scan-out; ctl 9/8 copy the rect
// WSERV has finished from its buffer to the panel (docs/devices/nokia-n95-8gb-rm320/nokia-d_display.md, ctl 9).
// Here the panel is a second buffer in physical RAM that the Syborg frame buffer scans out (its BASE register):
// WSERV keeps drawing into the video RAM it got from the LCD HAL, and only posted rects become visible.
// Bug 2026-11-13: with the video RAM scanned out directly, the 5800 and 5230 showed every redraw half done
// (regions blinking black: cleared before they were repainted; the 5230 redraws 2-3x more often).
// Video RAM and panel have the same layout (stride FbPitch), so a rect is at the same offset in both.
static NFastMutex PanelLock;
static TPhysAddr VideoPhys, PanelPhys;
static DPlatChunkHw *VideoChunk, *PanelChunk;
static TUint8 *VideoKern, *PanelKern;
static TInt PanelBytes, PanelRowsMax;
static TInt PanelState;				// 0 not set up, 1 on, -1 failed (the frame buffer stays live)
TUint32 PanelUpdates;				// tests, logs

// the video RAM the frame buffer showed before the panel took over (DSB copies go there too)
static TPhysAddr VideoBase()
	{
	return PanelState > 0 ? VideoPhys : (TPhysAddr)ReadReg(KHwBaseClcd, KFbBase);
	}

// first update: a panel as big as the largest picture (pitch x the larger side), filled from the video RAM, then
// scanned out instead of it. Thread context (WSERV's ctl 9), not under PanelLock.
static TBool PanelSetUp()
	{
	if (PanelState)
		return PanelState > 0;
	PanelState = -1;
	VideoPhys = (TPhysAddr)ReadReg(KHwBaseClcd, KFbBase);
	PanelRowsMax = Max((TInt)PanelRows, FbPitch / KBpp);
	PanelBytes = Kern::RoundToPageSize(FbPitch * PanelRowsMax);
	if (!VideoPhys)
		return EFalse;
	NKern::ThreadEnterCS();
	TInt r = DPlatChunkHw::New(VideoChunk, VideoPhys, PanelBytes, EMapAttrSupRw | EMapAttrBufferedC);
	if (r == KErrNone)
		r = Epoc::AllocPhysicalRam(PanelBytes, PanelPhys, 12);
	if (r == KErrNone)
		r = DPlatChunkHw::New(PanelChunk, PanelPhys, PanelBytes, EMapAttrSupRw | EMapAttrBufferedC);
	NKern::ThreadLeaveCS();
	Kern::Printf("SYBSTUB: DisplayDriver panel buffer %d bytes at %08x (video RAM %08x): %d", PanelBytes, PanelPhys,
				 VideoPhys, r);
	if (r != KErrNone)
		return EFalse;
	VideoKern = (TUint8*)VideoChunk->LinearAddress();
	PanelKern = (TUint8*)PanelChunk->LinearAddress();
	memcpy(PanelKern, VideoKern, PanelBytes);
	PanelState = 1;
	WriteReg(KHwBaseClcd, KFbBase, PanelPhys);
	return ETrue;
	}

// copy the posted rect (picture coordinates, clamped) from the video RAM to the panel
static TInt PanelUpdate(TInt aX, TInt aY, TInt aW, TInt aH)
	{
	if (!PanelSetUp())
		return KErrNone;			// no panel: the frame buffer stays live (as before)
	TInt pitch = CurPitch(), cols = pitch / KBpp, rowsMax = PanelBytes / pitch;
	if (aX >= cols || aY >= rowsMax)
		return KErrNone;
	aW = Min(aW, cols - aX);
	aH = Min(aH, rowsMax - aY);
	NKern::FMWait(&PanelLock);
	// the LCD driver may have set BASE again (power up): the panel takes over again, with the new video RAM
	TPhysAddr base = (TPhysAddr)ReadReg(KHwBaseClcd, KFbBase);
	if (base != PanelPhys)
		{
		if (base == VideoPhys)
			memcpy(PanelKern, VideoKern, PanelBytes);
		WriteReg(KHwBaseClcd, KFbBase, PanelPhys);
		}
	TInt off = aY * pitch + aX * KBpp;
	for (TInt y = 0; y < aH; ++y, off += pitch)
		memcpy(PanelKern + off, VideoKern + off, aW * KBpp);
	++PanelUpdates;
	NKern::FMSignal(&PanelLock);
	return KErrNone;
	}

static void VsyncDfcFn(TAny*);
static TDfc VsyncDfc(VsyncDfcFn, NULL, 1);

// threads waiting for the next vsync (req 0x7f01), protected by DsbLock
const TInt KReqVsyncWait = 0x7f01;
const TInt KMaxVsyncWaiters = 16;
struct SVsyncWaiter { DThread* iThread; TRequestStatus* iStatus; TAny* iChannel; };
static SVsyncWaiter VsyncWaiters[KMaxVsyncWaiters];
static TInt VsyncWaiterCount;

static void SetVsyncIrq(TBool aOn)
	{
	TInt irq = NKern::DisableAllInterrupts();
	TUint m = ReadReg(KHwBaseClcd, KFbIntMask);
	WriteReg(KHwBaseClcd, KFbIntMask, aOn ? (m | 1) : (m & ~1u));
	NKern::RestoreInterrupts(irq);
	}

static void VsyncIsr(TAny*)
	{
	WriteReg(KHwBaseClcd, KFbIntCause, 1);
	VsyncDfc.Add();
	}

// complete a request of another thread and drop our reference on it (DFC or client context)
static void CompleteAndRelease(DThread* aThread, TRequestStatus* aStatus, TInt aReason)
	{
	Kern::RequestComplete(aThread, aStatus, aReason);
	NKern::ThreadEnterCS();
	aThread->Close(NULL);
	NKern::ThreadLeaveCS();
	}

// complete the vsync waiters (all, or those of aChannel) with aReason
static void VsyncWaitersComplete(TAny* aChannel, TInt aReason)
	{
	SVsyncWaiter done[KMaxVsyncWaiters];
	TInt n = 0;
	NKern::FMWait(&DsbLock);
	for (TInt i = 0; i < VsyncWaiterCount; )
		if (!aChannel || VsyncWaiters[i].iChannel == aChannel)
			{
			done[n++] = VsyncWaiters[i];
			VsyncWaiters[i] = VsyncWaiters[--VsyncWaiterCount];
			}
		else
			++i;
	NKern::FMSignal(&DsbLock);
	for (TInt i = 0; i < n; ++i)
		CompleteAndRelease(done[i].iThread, done[i].iStatus, aReason);
	}

static void VsyncWait(DThread* aClient, TAny* aChannel, TRequestStatus* aStatus)
	{
	NKern::FMWait(&DsbLock);
	TBool ok = VsyncWaiterCount < KMaxVsyncWaiters;
	if (ok)
		{
		SVsyncWaiter& w = VsyncWaiters[VsyncWaiterCount++];
		w.iThread = aClient; w.iStatus = aStatus; w.iChannel = aChannel;
		aClient->Open();
		}
	NKern::FMSignal(&DsbLock);
	if (ok)
		SetVsyncIrq(ETrue);
	else
		Kern::RequestComplete(aStatus, KErrOverflow);
	}

static void VsyncDfcFn(TAny*)
	{
	VsyncWaitersComplete(NULL, KErrNone);
	NKern::FMWait(&DsbLock);
	if (!Dsb.iPending)
		{
		TBool waiters = VsyncWaiterCount > 0;		// queued after the completion above
		NKern::FMSignal(&DsbLock);
		if (!waiters)
			SetVsyncIrq(EFalse);
		return;
		}
	const TUint8* src = (const TUint8*)Dsb.iKern + Dsb.iReqBuf * Dsb.iBufBytes
						+ (Dsb.iRy - Dsb.iY) * Dsb.iW * KBpp + (Dsb.iRx - Dsb.iX) * KBpp;
	TInt rw = Dsb.iRw, rh = Dsb.iRh, rx = Dsb.iRx, ry = Dsb.iRy, pitch = Dsb.iW * KBpp;
	DThread* t = Dsb.iReqThread;
	TRequestStatus* s = Dsb.iReqStatus;
	Dsb.iPending = EFalse;
	Dsb.iReqThread = NULL;
	TUint frames = ++Dsb.iFrames;
	NKern::FMSignal(&DsbLock);
	// the frame "goes to the panel": copy into the live frame buffer (with d_display.panel: the video RAM, then
	// the rect to the panel)
	TInt fbPitch = CurPitch();
	TUint8* dst = FbKern + ry * fbPitch + rx * KBpp;
	for (TInt y = 0; y < rh; ++y, src += pitch, dst += fbPitch)
		memcpy(dst, src, rw * KBpp);
	if (PanelState > 0)
		PanelUpdate(rx, ry, rw, rh);
	if (frames == 1 || (frames % 600) == 0)
		Kern::Printf("SYBDSB: frame %d presented at vsync %d (%d Hz)", frames,
					 ReadReg(KHwBaseClcd, KFbFrameCount), ReadReg(KHwBaseClcd, KFbRefreshRate));
	CompleteAndRelease(t, s, KErrNone);
	}

static TBool ClipRect(TInt& aX, TInt& aY, TInt& aW, TInt& aH, TInt aX0, TInt aY0, TInt aW0, TInt aH0)
	{
	TInt x1 = Max(aX, aX0), y1 = Max(aY, aY0);
	TInt x2 = Min(aX + aW, aX0 + aW0), y2 = Min(aY + aH, aY0 + aH0);
	if (x2 <= x1 || y2 <= y1)
		return EFalse;
	aX = x1; aY = y1; aW = x2 - x1; aH = y2 - y1;
	return ETrue;
	}

// cancel a pending EndUpdate (aChannel NULL = any); called in a client thread
static void DsbCancelPending(TAny* aChannel, TInt aReason)
	{
	NKern::FMWait(&DsbLock);
	DThread* t = NULL;
	TRequestStatus* s = NULL;
	if (Dsb.iPending && (!aChannel || Dsb.iReqChannel == aChannel))
		{
		t = Dsb.iReqThread;
		s = Dsb.iReqStatus;
		Dsb.iPending = EFalse;
		Dsb.iReqThread = NULL;
		}
	NKern::FMSignal(&DsbLock);
	if (t)
		CompleteAndRelease(t, s, aReason);
	}

static TInt DsbRelease(TAny* aChannel)
	{
	if (!Dsb.iChunk)
		return KErrNotReady;
	if (aChannel && Dsb.iOwner != aChannel)
		return KErrAccessDenied;
	DsbCancelPending(NULL, KErrCancel);
	NKern::ThreadEnterCS();
	Dsb.iChunk->Close(NULL);
	Epoc::FreePhysicalRam(Dsb.iPhys, Dsb.iBufBytes * Dsb.iBuffers);
	NKern::ThreadLeaveCS();
	Kern::Printf("SYBDSB: released after %d frames", Dsb.iFrames);
	memclr(&Dsb, sizeof(Dsb));
	return KErrNone;
	}

static TInt DsbCreate(DThread* aClient, TAny* aChannel, TAny* a1, TInt aFlags)
	{
	TUint32 r[2];
	TInt e = Kern::ThreadRawRead(aClient, a1, r, sizeof(r));
	if (e != KErrNone)
		return e;
	TInt x = r[0] & 0xffff, w = r[0] >> 16, y = r[1] & 0xffff, h = r[1] >> 16;
	Kern::Printf("SYBDSB: create rect %d,%d %dx%d flags %d by %O", x, y, w, h, aFlags, aClient);
	if ((aFlags != 1 && aFlags != 2) || w <= 0 || h <= 0 || x + w > KFbW || y + h > KFbH)
		return KErrArgument;
	if (Dsb.iChunk)
		return KErrInUse;
	NKern::ThreadEnterCS();
	if (!FbChunk)
		{
		e = DPlatChunkHw::New(FbChunk, VideoBase(), Kern::RoundToPageSize(FbPitch * KFbH),
							  EMapAttrSupRw | EMapAttrBufferedC);
		if (e != KErrNone)
			{
			NKern::ThreadLeaveCS();
			return e;
			}
		FbKern = (TUint8*)FbChunk->LinearAddress();
		}
	SDsb d;
	memclr(&d, sizeof(d));
	d.iX = x; d.iY = y; d.iW = w; d.iH = h;
	d.iBuffers = aFlags == 1 ? 2 : 1;
	d.iBufBytes = Kern::RoundToPageSize(w * h * KBpp);
	TInt total = d.iBufBytes * d.iBuffers;
	e = Epoc::AllocPhysicalRam(total, d.iPhys);
	if (e == KErrNone)
		{
		e = DPlatChunkHw::New(d.iChunk, d.iPhys, total, EMapAttrUserRw | EMapAttrBufferedC);
		if (e != KErrNone)
			Epoc::FreePhysicalRam(d.iPhys, total);
		}
	NKern::ThreadLeaveCS();
	if (e != KErrNone)
		return e;
	d.iKern = d.iChunk->LinearAddress();
	memclr((TAny*)d.iKern, total);
	d.iOwner = aChannel;
	Dsb = d;
	return KErrNone;
	}

static TInt DsbBegin(DThread* aClient, TAny* a1)
	{
	TUint32 info[7] = {0, 0, 0, 0, 0, 0, 0};
	TInt e = KErrNone;
	NKern::FMWait(&DsbLock);
	if (!Dsb.iChunk)
		e = KErrNotReady;
	else if (Dsb.iBegun)
		e = KErrDsbBusy;
	else
		{
		info[0] = KDisplayModeColor16MU;
		info[1] = Dsb.iKern + Dsb.iBack * Dsb.iBufBytes;
		info[2] = Dsb.iW;
		info[3] = Dsb.iH;
		info[4] = Dsb.iW * KBpp;
		info[5] = 5;			// log2(bits per pixel)
		info[6] = 0;
		Dsb.iBegun = ETrue;
		}
	NKern::FMSignal(&DsbLock);
	if (e == KErrDsbBusy)
		return e;			// the real driver leaves the block alone here
	TInt w = Kern::ThreadRawWrite(aClient, a1, info, sizeof(info));
	return e != KErrNone ? e : w;
	}

static void DsbEnd(DThread* aClient, TAny* aChannel, TRequestStatus* aStatus, TInt aReq, TUint32 aRectPtr)
	{
	TInt e = KErrNone;
	TInt x = Dsb.iX, y = Dsb.iY, w = Dsb.iW, h = Dsb.iH;
	if (aReq == 0x2004)
		{
		TUint32 r[2];
		e = Kern::ThreadRawRead(aClient, (TAny*)aRectPtr, r, sizeof(r));
		if (e == KErrNone)
			{
			x = r[0] & 0xffff; w = r[0] >> 16; y = r[1] & 0xffff; h = r[1] >> 16;
			if (!ClipRect(x, y, w, h, Dsb.iX, Dsb.iY, Dsb.iW, Dsb.iH))
				e = KErrArgument;
			}
		}
	NKern::FMWait(&DsbLock);
	if (e == KErrNone && !Dsb.iChunk)
		e = KErrNotReady;
	else if (e == KErrNone && Dsb.iPending)
		e = KErrInUse;		// one posted frame at a time
	if (e == KErrNone)
		{
		Dsb.iPending = ETrue;
		Dsb.iReqThread = aClient;
		Dsb.iReqStatus = aStatus;
		Dsb.iReqChannel = aChannel;
		Dsb.iReqBuf = Dsb.iBack;
		Dsb.iRx = x; Dsb.iRy = y; Dsb.iRw = w; Dsb.iRh = h;
		Dsb.iBegun = EFalse;
		if (Dsb.iBuffers == 2)
			Dsb.iBack ^= 1;
		aClient->Open();	// (fast mutex held: Open is a simple atomic increment)
		}
	NKern::FMSignal(&DsbLock);
	if (e != KErrNone)
		Kern::RequestComplete(aStatus, e);
	else
		SetVsyncIrq(ETrue);
	}

// ---------------------------------------------------------------------------------------------
// Posting (overlay) API, d_display.posting = 1: what the C6-00's own d_display.ldd does (42.0.004; control
// switch FUN_8012fd8c, posting object dev+0x530; docs/research/c6-posting-api.md, [V] there unless marked).
// N-Gage's PostingSurfaceFactory.dll uses it when the game's hardware description asks for back-buffer scaling.
//   ctl 15 a1 -> {src* (9 words), dst* (15 words), screen}: create; checks and error codes as the driver
//   ctl 16 a1 <- 10 words caps, a2 = screen          ctl 17 a1 <- {buffer address, stride, 0} or -2
//   ctl 18/19 post (18: a1 -> 3 words)                ctl 20 a1 -> dst: new destination
//   ctl 21 a1 <- status word                          ctl 22 cancel this channel's req 0x2002 (-3)
//   ctl 44 a1 -> {x, y} offset added to dst; ctl 45 a1 <- it
//   req 0x2001 stop (owner)                           req 0x2002 a buffer is free (completes 0)
// Two buffers of 0xe1000 bytes, mapped user-writable at one global address: ctl 17's word 0 is used by the
// client as is (the factory's buffer object returns it as the data pointer). The real driver allocates them at
// load; here at the first create (same addresses for the session's life). A post is shown at once and its
// "transfer done" is signalled synchronously, so each req 0x2002 completes without waiting (a real panel
// finishes the transfer within a frame).
// ---------------------------------------------------------------------------------------------
const TInt KPostNone = 0xf000;
struct SPost
	{
	TAny* iOwner;				// channel that created the session (dev+0x534)
	TBool iCreated;				// P+0xc
	TUint32 iSrc[9];
	TUint32 iDst[15];
	TInt iNext, iShown, iCredits, iGets;
	TBool iReady;				// P+0x17c: a 0x2002 completed, its buffer not yet taken by ctl 17
	TInt iOffX, iOffY;			// ctl 44/45
	DThread* iWaitThread;		// pending req 0x2002
	TRequestStatus* iWait;
	TAny* iWaitCh;
	DPlatChunkHw* iChunk;
	TPhysAddr iPhys;
	TLinAddr iLin;
	TUint iPosts;
	};
static SPost Post = { NULL, EFalse, {0}, {0}, KPostNone, KPostNone, 0, 0, EFalse, 0, 0, NULL, NULL, NULL, NULL, 0, 0, 0 };
static NFastMutex PostLock;

// the screen extents the driver checks a destination against: the current orientation (S+0x64/+0x68, swapped
// on 90/270 changes): a natively landscape panel is wide at rotation index 0/2
static void PostScreen(TInt& aW, TInt& aH)
	{
	TInt cols = FbPitch / KBpp, rows = PanelRows;
	TBool wide = NativeLandscape ? (Rotation & 1) == 0 : (Rotation & 1) != 0;
	TInt l = Max(cols, rows), s = Min(cols, rows);
	aW = wide ? l : s;
	aH = wide ? s : l;
	}

// FUN_8012b880 against the current orientation, logged when it refuses
static TInt PostCheckDstNow(const TUint32* aSrc, const TUint32* aDst)
	{
	TInt sw, sh;
	PostScreen(sw, sh);
	TInt r = PostCheckDst(aSrc, aDst, sw, sh);
	if (r == -40)
		Kern::Printf("SYBPOST: destination %d,%d %dx%d vs the %dx%d screen (rotation %d): -40",
					 PostShort(aDst, 4), PostShort(aDst, 8), PostShort(aDst, 6), PostShort(aDst, 10), sw, sh, Rotation);
	return r;
	}

static TInt PostAllocBuffers()
	{
	if (Post.iChunk)
		return KErrNone;
	NKern::ThreadEnterCS();
	TInt e = Epoc::AllocPhysicalRam(2 * KPostBufSize, Post.iPhys);
	if (e == KErrNone)
		{
		e = DPlatChunkHw::New(Post.iChunk, Post.iPhys, 2 * KPostBufSize, EMapAttrUserRw | EMapAttrBufferedC);
		if (e != KErrNone)
			Epoc::FreePhysicalRam(Post.iPhys, 2 * KPostBufSize);
		}
	NKern::ThreadLeaveCS();
	if (e == KErrNone)
		{
		Post.iLin = Post.iChunk->LinearAddress();
		memclr((TAny*)Post.iLin, 2 * KPostBufSize);
		}
	return e;
	}

// a pending req 0x2002 completes when the next buffer is not the one last shown (TryComplete); returns the
// request to complete (outside the lock)
static TBool PostTryComplete(DThread*& aT, TRequestStatus*& aS)
	{
	if (!Post.iWait)
		return EFalse;
	TInt cand = Post.iNext == KPostNone ? 0 : (Post.iNext + 1) % 2;
	if (Post.iShown != KPostNone && cand == Post.iShown)
		return EFalse;
	Post.iNext = cand;
	Post.iReady = ETrue;
	aT = Post.iWaitThread; aS = Post.iWait;
	Post.iWait = NULL; Post.iWaitThread = NULL; Post.iWaitCh = NULL;
	return ETrue;
	}

// show buffer aIdx: its crop scaled into the destination rect of the panel (native landscape memory layout).
// [I] 0x01000004 is taken as RGB565 laid out contiguously (what N-Gage's back buffer copies: 2 bytes a pixel)
static void PostPresent(TInt aIdx)
	{
	if (!FbChunk)
		{
		NKern::ThreadEnterCS();
		TInt e = DPlatChunkHw::New(FbChunk, VideoBase(), Kern::RoundToPageSize(FbPitch * (TInt)PanelRows),
								   EMapAttrSupRw | EMapAttrBufferedC);
		NKern::ThreadLeaveCS();
		if (e != KErrNone)
			return;
		FbKern = (TUint8*)FbChunk->LinearAddress();
		}
	const TUint32* d = Post.iDst;
	TInt dx = PostShort(d, 4), dw = PostShort(d, 6), dy = PostShort(d, 8), dh = PostShort(d, 10);	// ctl 44 offset already added
	TInt cx = PostShort(d, 0xc), cw = PostShort(d, 0xe), cy = PostShort(d, 0x10), ch = PostShort(d, 0x12);
	TInt sw = (TInt)Post.iSrc[2];
	TInt cols = FbPitch / KBpp;
	if (dw <= 0 || dh <= 0 || cw <= 0 || ch <= 0 || dx < 0 || dy < 0 || dx + dw > cols || dy + dh > (TInt)PanelRows)
		return;
	const TUint16* src = (const TUint16*)(Post.iLin + aIdx * KPostBufSize);
	for (TInt y = 0; y < dh; ++y)
		{
		const TUint16* row = src + (cy + y * ch / dh) * sw + cx;
		TUint32* out = (TUint32*)(FbKern + (dy + y) * FbPitch) + dx;
		for (TInt x = 0; x < dw; ++x)
			{
			TUint32 p = row[x * cw / dw];
			TUint32 r = (p >> 11) & 0x1f, g = (p >> 5) & 0x3f, b = p & 0x1f;
			out[x] = 0xff000000u | ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
			}
		}
	if (PanelState > 0)
		PanelUpdate(dx, dy, dw, dh);
	}

static TInt PostCreate(DThread* aClient, TAny* aChannel, TAny* a1)
	{
	TUint32 a[3], src[9], dst[15];
	TInt e = Kern::ThreadRawRead(aClient, a1, a, sizeof(a));
	if (e == KErrNone)
		e = Kern::ThreadRawRead(aClient, (TAny*)a[0], src, sizeof(src));
	if (e == KErrNone)
		e = Kern::ThreadRawRead(aClient, (TAny*)a[1], dst, sizeof(dst));
	if (e != KErrNone)
		return e;
	if ((TInt)a[2] > 0)
		e = -25;
	else if (Post.iCreated)
		e = KErrInUse;
	else
		e = PostCheckSrc(src);
	if (e == KErrNone)
		{
		dst[1] += Post.iOffX;			// dst x (low short of word 1) and y (low short of word 2) + the ctl 44 offset
		dst[2] += Post.iOffY;
		e = PostCheckDstNow(src, dst);
		}
	if (e == KErrNone)
		e = PostAllocBuffers();
	Kern::Printf("SYBPOST: create src %dx%d format %08x flags %x, dst %d,%d %dx%d by %O: %d",
				 src[2], src[3], src[4], src[0], PostShort(dst, 4), PostShort(dst, 8), PostShort(dst, 6), PostShort(dst, 10), aClient, e);
	if (e != KErrNone)
		return e;
	NKern::FMWait(&PostLock);
	memcpy(Post.iSrc, src, sizeof(src));
	memcpy(Post.iDst, dst, sizeof(dst));
	Post.iOwner = aChannel;
	Post.iCreated = ETrue;
	Post.iNext = Post.iShown = KPostNone;
	Post.iCredits = Post.iGets = 0;
	Post.iReady = EFalse;
	Post.iPosts = 0;
	NKern::FMSignal(&PostLock);
	return KErrNone;
	}

static TInt PostGetBuffer(DThread* aClient, TAny* a1)
	{
	TUint32 w[3];
	NKern::FMWait(&PostLock);
	if (!Post.iReady)
		{
		NKern::FMSignal(&PostLock);
		return KErrNotFound;		// -2, nothing written (r_display ord16 copies its zeros anyway)
		}
	Post.iReady = EFalse;
	++Post.iGets;
	TInt bpp = PostBpp(Post.iSrc[4]);
	w[0] = Post.iLin + Post.iNext * KPostBufSize;
	w[1] = Post.iDst[6] == 0 && (Post.iSrc[0] & 0x2000) == 0 ? Post.iSrc[2] * bpp : bpp << 11;
	w[2] = 0;
	NKern::FMSignal(&PostLock);
	return Kern::ThreadRawWrite(aClient, a1, w, sizeof(w));
	}

static TInt PostPost()
	{
	NKern::FMWait(&PostLock);
	--Post.iCredits;
	TInt e = KErrNone;
	if (!Post.iCreated)
		e = KErrNotReady;
	else if (!Post.iGets)
		e = -27;
	else if (Post.iCredits < 0)
		e = -20;
	TInt idx = 0;
	if (e == KErrNone)
		idx = Post.iShown == KPostNone ? Post.iNext : (Post.iShown + 1) % 2;
	NKern::FMSignal(&PostLock);
	if (e != KErrNone)
		return e;
	PostPresent(idx);
	DThread* t = NULL;
	TRequestStatus* s = NULL;
	NKern::FMWait(&PostLock);
	Post.iShown = idx;				// "transfer done", synchronously
	TBool done = PostTryComplete(t, s);
	TUint n = ++Post.iPosts;
	NKern::FMSignal(&PostLock);
	if (done)
		CompleteAndRelease(t, s, KErrNone);
	if (n == 1 || (n % 600) == 0)
		Kern::Printf("SYBPOST: frame %d posted (buffer %d)", n, idx);
	return KErrNone;
	}

static void PostWait(DThread* aClient, TAny* aChannel, TRequestStatus* aStatus)
	{
	TInt e = KErrNone;
	DThread* t = NULL;
	TRequestStatus* s = NULL;
	NKern::FMWait(&PostLock);
	if (Post.iWait)
		e = KErrCancel;				// one pending at a time
	else if (!Post.iCreated)
		e = KErrNotReady;
	else
		{
		++Post.iCredits;
		Post.iWait = aStatus; Post.iWaitThread = aClient; Post.iWaitCh = aChannel;
		aClient->Open();
		if (!PostTryComplete(t, s))
			t = NULL;
		}
	NKern::FMSignal(&PostLock);
	if (e != KErrNone)
		Kern::RequestComplete(aClient, aStatus, e);
	else if (t)
		CompleteAndRelease(t, s, KErrNone);
	}

static TInt PostCancelWait(TAny* aChannel, TInt aReason)
	{
	NKern::FMWait(&PostLock);
	DThread* t = NULL;
	TRequestStatus* s = NULL;
	if (Post.iWait && (!aChannel || Post.iWaitCh == aChannel))
		{
		t = Post.iWaitThread; s = Post.iWait;
		Post.iWait = NULL; Post.iWaitThread = NULL; Post.iWaitCh = NULL;
		}
	NKern::FMSignal(&PostLock);
	if (!t)
		return KErrGeneral;
	CompleteAndRelease(t, s, aReason);
	return KErrNone;
	}

static TInt PostStop(TAny* aChannel)
	{
	if (Post.iOwner != aChannel)
		return KErrCancel;
	if (!Post.iCreated)
		return KErrNotReady;
	PostCancelWait(NULL, KErrCancel);
	NKern::FMWait(&PostLock);
	Post.iOwner = NULL;
	Post.iCreated = EFalse;
	Post.iReady = EFalse;
	NKern::FMSignal(&PostLock);
	Kern::Printf("SYBPOST: stopped after %d frames", Post.iPosts);
	return KErrNone;
	}

static const TUint32 KPostCaps[10] = { 0xe1000, 0x300, 0x300, 0x3311, 0x03000335, 3, 1, 1, 0, 0 };

class DDisplayChannel : public DTableStubChannel
	{
public:
	DDisplayChannel(DTableStubFactory* aF) : DTableStubChannel(aF), iPid(0), iScreen(0) {}
	virtual TInt DoCreate(TInt aUnit, const TDesC8* aInfo, const TVersion& aVer)
		{
		TInt r = DTableStubChannel::DoCreate(aUnit, aInfo, aVer);
		if (r == KErrNone)
			{
			iPid = Kern::CurrentThread().iOwningProcess->iId;	// = the owner id of ctl 0x7f10
			GlOwnerOpened(iPid);
			}
		return r;
		}
	virtual ~DDisplayChannel()
		{
		if (iPid)
			GlOwnerClosed(iPid);
		VsyncWaitersComplete(this, KErrCancel);
		DsbCancelPending(this, KErrCancel);
		if (Dsb.iChunk && Dsb.iOwner == this)
			DsbRelease(this);
		if (Posting)
			{
			PostCancelWait(this, KErrCancel);
			if (Post.iOwner == this)
				PostStop(this);
			}
		}
	virtual TInt Request(TInt aFn, TAny* a1, TAny* a2)
		{
		DThread* client = &Kern::CurrentThread();
		switch (aFn)
			{
		case 10:		// the screen this channel serves (the window server opens one per screen): 0, or 1 with a
						// second panel (d_display.screen1, the E90's cover; LCD HAL device 1, patch qemu-baseport 0028)
			if ((TInt)a1 == 0 || ((TInt)a1 == 1 && Screen1W))
				{
				iScreen = (TInt)a1;
				Kern::Printf("SYBSTUB: DisplayDriver channel %08x serves screen %d", this, iScreen);
				return KErrNone;
				}
			return KErrNotSupported;
		case 31:		// scan-line bytes of this channel's screen
			if (iScreen == 1)
				{
				TInt pitch = Screen1W * 4;
				return Kern::ThreadRawWrite(client, a1, &pitch, sizeof(TInt));
				}
			break;
		case 23: return DsbCreate(client, this, a1, (TInt)a2);
		case 24: return DsbBegin(client, a1);			// every frame: not logged
		case 25: return DsbRelease(this);
		case ~0x2003:
		case ~0x2004:
			{
			TUint32 args[2] = {0, 0};
			if (a2)
				Kern::ThreadRawRead(client, a2, args, sizeof(args));
			DsbEnd(client, this, (TRequestStatus*)a1, ~aFn, args[0]);
			return KErrNone;
			}
		case 15: case 16: case 17: case 18: case 19: case 20: case 21: case 22: case 44: case 45:
		case ~0x2001: case ~0x2002:
			if (Posting)
				return PostRequest(client, aFn, a1, a2);
			break;
		case 26:							// rotation index: sygl asks every frame, not logged
			return Kern::ThreadRawWrite(client, a1, &Rotation, sizeof(TInt));
		case ~KReqVsyncWait:				// every frame: not logged
			VsyncWait(client, this, (TRequestStatus*)a1);
			return KErrNone;
		case KMaxTInt:
			VsyncWaitersComplete(this, KErrCancel);
			DsbCancelPending(this, KErrCancel);
			if (Posting)
				PostCancelWait(this, KErrCancel);
			break;
			}
		return DTableStubChannel::Request(aFn, a1, a2);
		}
private:
	TInt PostRequest(DThread* aClient, TInt aFn, TAny* a1, TAny* a2)
		{
		switch (aFn)
			{
		case 15: return PostCreate(aClient, this, a1);
		case 16:
			if ((TInt)a2 >= 1)
				return -25;
			return Kern::ThreadRawWrite(aClient, a1, KPostCaps, sizeof(KPostCaps));
		case 17: return PostGetBuffer(aClient, a1);		// every frame: not logged
		case 18:
			{
			TUint32 w[3];
			TInt e = Kern::ThreadRawRead(aClient, a1, w, sizeof(w));	// w0 only in user-buffer mode (flag 0x2000)
			if (e != KErrNone)
				return e;
			}
			// fall through
		case 19: return PostPost();
		case 20:
			{
			TUint32 dst[15];
			TInt e = Kern::ThreadRawRead(aClient, a1, dst, sizeof(dst));
			if (e != KErrNone)
				return e;
			if (!Post.iCreated)
				return KErrNotReady;
			if (dst[6] != Post.iDst[6])
				return -46;
			dst[1] += Post.iOffX;
			dst[2] += Post.iOffY;
			e = PostCheckDstNow(Post.iSrc, dst);
			if (e == KErrNone)
				memcpy(Post.iDst, dst, sizeof(dst));
			return e;
			}
		case 21:
			{
			if (!Post.iCreated)
				return KErrNotReady;
			TInt st = 0;					// [I] hardware status word
			return Kern::ThreadRawWrite(aClient, a1, &st, sizeof(st));
			}
		case 22: return PostCancelWait(this, KErrCancel);
		case 44:
			{
			TInt w[2];
			TInt e = Kern::ThreadRawRead(aClient, a1, w, sizeof(w));
			if (e == KErrNone)
				Post.iOffX = w[0], Post.iOffY = w[1];
			return e;
			}
		case 45:
			{
			TInt w[2] = { Post.iOffX, Post.iOffY };
			return Kern::ThreadRawWrite(aClient, a1, w, sizeof(w));
			}
		case ~0x2001:
			{
			TRequestStatus* st = (TRequestStatus*)a1;
			Kern::RequestComplete(aClient, st, PostStop(this));
			return KErrNone;
			}
		case ~0x2002:
			PostWait(aClient, this, (TRequestStatus*)a1);
			return KErrNone;
			}
		return KErrNotSupported;
		}
	TUint32 iPid;		// the process that opened the channel
	TInt iScreen;		// ctl 10: 0, or 1 (the second panel)
	};

class DDisplayFactory : public DTableStubFactory
	{
public:
	DDisplayFactory(const TDesC& aName)
		: DTableStubFactory(aName, KCtl, sizeof(KCtl) / sizeof(KCtl[0]), ETrue, ETrue, DisplayReq, DisplayCtl) {}
	virtual TInt Install()
		{
		static TBool bound = EFalse;	// later loads of the LDD create (and drop) more factories
		if (!bound)
			{
			ReadDisplayConfig();
			KCaps[8] = PanelRows;
			if (!NativeLandscape)
				KCaps[9] = KCaps[10] = KCaps[11] = 1;
			VsyncDfc.SetDfcQ(Kern::DfcQue0());
			TInt r = Interrupt::Bind(EIntFb, VsyncIsr, NULL);
			if (r == KErrNone)
				r = Interrupt::Enable(EIntFb);
			bound = r == KErrNone;
			Kern::Printf("SYBDSB: vsync interrupt %d, refresh %d Hz", r, ReadReg(KHwBaseClcd, KFbRefreshRate));
			}
		return DTableStubFactory::Install();
		}
	virtual TInt Create(DLogicalChannelBase*& aChannel)
		{
		aChannel = new DDisplayChannel(this);
		return aChannel ? KErrNone : KErrNoMemory;
		}
	};

// other r_display requests (synchronous DoRequest + WaitForRequest) complete at once
_LIT(KStubName, "DisplayDriver");
DECLARE_STANDARD_LDD()
	{
	return new DDisplayFactory(KStubName);
	}

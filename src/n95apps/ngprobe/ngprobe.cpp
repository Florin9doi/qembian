// ngprobe: what a real Symbian^3 phone's window server, display and screen modes do while the N-Gage app
// starts, written to a text file so it can be compared with qembian (the oracle, docs/real-phone-tracing.md;
// the black N-Gage UI on the emulated 701 Delight: docs/research/ngage-701-black-ui.md).
//
// Started from the application menu (ngprobe_reg.rsc). It writes E:\ngprobe\<n>.txt (C:\data\ngprobe\ if E:
// is missing; a new number per run, nothing overwritten), plus screen captures <n>-<t>.bmp next to it, and
// shows a note with the path when done (~100 s). Records:
//  - phone identity (sw.txt, model.txt, HAL display values);
//  - per screen: screen modes (size, twips, rotation, display mode, allowed rotations), the current mode,
//    the size-mode enforcement, the default size and rotation;
//  - the display controller (MDisplayControl): resolutions with their rotation flags, the configuration;
//  - the window group list (id, priority, name, owner thread), again whenever it changes;
//  - a timeline: screen mode, rotation, enforcement and focus (on every change, sampled every 100 ms), the
//    window server events this probe's own (never-updated, portrait) window group gets, thread deaths;
//  - it launches the N-Gage app (UID 0x20003b78) at 5 s, and captures the screen at 4, 20, 45 and 80 s
//    (with a count of non-black pixels in the text, so the text alone tells black from not black).
// Capability ReadDeviceData (CopyScreenToBitmap); the rest needs none.
// SPDX-License-Identifier: MIT
#include <e32base.h>
#include <e32std.h>
#include <f32file.h>
#include <w32std.h>
#include <fbs.h>
#include <hal.h>
#include <apgcli.h>
#include <apacmdln.h>

// ---- Symbian^3 additions, declared here (the 9.2 headers we build with lack them) ----
// CWsScreenDevice::GetInterface(TUint) (ws32, Symbian^3)
extern "C" TAny *_ZN15CWsScreenDevice12GetInterfaceEj(CWsScreenDevice *aThis, TUint aId);
// RWsSession::NumberOfScreens() const, RWindowGroup::Construct(TUint32, TBool, CWsScreenDevice*)
extern "C" TInt _ZNK10RWsSession15NumberOfScreensEv(const RWsSession *aThis);
extern "C" TInt _ZN12RWindowGroup9ConstructEmiP15CWsScreenDevice(RWindowGroup *aThis, TUint32 aHandle, TBool aFocusable,
	CWsScreenDevice *aDevice);
// methods the 9.2 header declares non-const and the Symbian^3 ws32 exports as const (we link that one only)
extern "C" TInt _ZNK10RWsSession19GetFocusWindowGroupEv(const RWsSession *);
extern "C" TInt _ZNK10RWsSession15WindowGroupListEP13CArrayFixFlatIiE(const RWsSession *, CArrayFixFlat<TInt> *);
extern "C" TInt _ZNK10RWsSession29GetWindowGroupOrdinalPriorityEi(const RWsSession *, TInt);
extern "C" TInt _ZNK10RWsSession32GetWindowGroupNameFromIdentifierEiR6TDes16(const RWsSession *, TInt, TDes16 &);
extern "C" TInt _ZNK10RWsSession28GetWindowGroupClientThreadIdEiR9TThreadId(const RWsSession *, TInt, TThreadId &);
extern "C" void _ZNK10RWsSession8GetEventER8TWsEvent(const RWsSession *, TWsEvent &);
static TInt WsFocus(RWsSession &w) { return _ZNK10RWsSession19GetFocusWindowGroupEv(&w); }
static TInt WsList(RWsSession &w, CArrayFixFlat<TInt> *a) { return _ZNK10RWsSession15WindowGroupListEP13CArrayFixFlatIiE(&w, a); }
static TInt WsPrio(RWsSession &w, TInt id) { return _ZNK10RWsSession29GetWindowGroupOrdinalPriorityEi(&w, id); }
static TInt WsName(RWsSession &w, TInt id, TDes16 &n) { return _ZNK10RWsSession32GetWindowGroupNameFromIdentifierEiR6TDes16(&w, id, n); }
static TInt WsTid(RWsSession &w, TInt id, TThreadId &t) { return _ZNK10RWsSession28GetWindowGroupClientThreadIdEiR9TThreadId(&w, id, t); }
static void WsEvent(RWsSession &w, TWsEvent &e) { _ZNK10RWsSession8GetEventER8TWsEvent(&w, e); }
// RWsSession::DebugInfo(TInt, TDes8&, TInt) const: the window server's scene queries (W32Debug.H, no capability)
extern "C" TInt _ZNK10RWsSession9DebugInfoEiR5TDes8i(const RWsSession *, TInt, TDes8 &, TInt);
// the server sizes its reply by the descriptor's current length (CWsClient::ReplyBufSpace: GetDesLength), so
// the buffer goes out full of zeros; a reply shortens it to what was written, no reply leaves it full -> empty
static TInt WsDebug(RWsSession &w, TInt f, TDes8 &b, TInt p)
{
	b.FillZ(b.MaxLength());
	TInt r = _ZNK10RWsSession9DebugInfoEiR5TDes8i(&w, f, b, p);
	if (b.Length() == b.MaxLength())
		b.Zero();
	return r;
}
enum {	// W32Debug.H TWsDebugInfoFunc
	KDbgUiElementConfig = 0x01000009, KDbgSurfaceWindowList = 0x02000002,
	KDbgElementIdList = 0x03000001, KDbgBackgroundConfig = 0x03000002, KDbgBackgroundFlags = 0x03000004,
	KDbgPlacedConfig = 0x04000001, KDbgPlacedFlags = 0x04000003 };
// MDisplayControl (graphics/displaycontrol.h, displaycontrolbase.h: ETypeId 0x10286499); slots in order
struct TDcResolution { TSize iPixels; TSize iTwips; TUint32 iFlags; TUint32 iSpare; };
struct TDcConfig { TInt iVersion; TUint32 iDefined; TSize iResolution; TInt iRotation; TSize iTwips; TInt iSpare[8]; };
class MDisplayControlIf {
public:
	virtual TInt NumberOfResolutions() const = 0;
	virtual TInt GetResolutions(RArray<TDcResolution> &aResolutions) const = 0;
	virtual void GetConfiguration(TDcConfig &aConfig) const = 0;
	virtual TInt SetConfiguration(const TDcConfig &aConfig) = 0;	// never called
	virtual TInt PreferredDisplayVersion() const = 0;
	virtual TBool DisplayChangeEventsEnabled() const = 0;
};
const TUint KUidDisplayControl = 0x10286499;
const TUint32 KNgageAppUid = 0x20003b78;

const TInt KRunMs = 100000, KPollMs = 100, KLaunchMs = 5000;
static const TInt KShotMs[] = { 4000, 20000, 45000, 80000 };

// one output line at a time, built with appends (the 9.2 SDK's VA_LIST does not fit GCC 14's va_list)
// Every append makes room first (a full line is written out early), so no append can overflow (USER 11).
class TOut {
public:
	TOut(RFile &aF, TUint aStart, TInt aTickUs) : iF(aF), iStart(aStart), iTickUs(aTickUs) {}
	TOut &S(const char *aS) { if (!aS) aS = "(null)"; return D8(TPtrC8((const TUint8 *)aS, User::StringLength((const TUint8 *)aS))); }
	TOut &D(const TDesC &aS) { TBuf8<256> b; b.Copy(aS.Left(b.MaxLength())); return D8(b); }
	TOut &D8(const TDesC8 &aS) { TPtrC8 a(aS.Left(256)); Fit(a.Length()); iB.Append(a); return *this; }
	TOut &N(TInt aV) { Fit(12); iB.AppendNum(aV); return *this; }
	TOut &X(TUint aV) { Fit(12); iB.Append(_L8("0x")); iB.AppendNum(aV, EHex); return *this; }
	TOut &Sz(TSize aS) { return N(aS.iWidth).S("x").N(aS.iHeight); }
	TOut &T() { TUint ms = Ms(); Fit(16); iB.AppendNum(ms / 1000); iB.Append('.');
		iB.AppendNumFixedWidth(ms % 1000, EDecimal, 3); iB.Append(' '); return *this; }
	TInt Ms() const { return (TInt)((TInt64)(User::NTickCount() - iStart) * iTickUs / 1000); }
	void E() { Fit(1); iB.Append('\n'); iF.Write(iB); iF.Flush(); iB.Zero(); }
	void Fit(TInt aN) { if (iB.Length() + aN > iB.MaxLength() - 2) { iF.Write(iB); iB.Zero(); } }
	RFile &iF;
	TBuf8<600> iB;
	TUint iStart;
	TInt iTickUs;
};

// ---- crash safety ----
// The probe's work runs in a worker thread; the main thread supervises it. Every piece of work is a section:
// a leave inside one is trapped and logged (TRAP_SECTION), and the worker notes which section it is in.
// When the worker dies anyway (a panic, an exception) or hangs in one section, the supervisor logs the
// section and the exit reason, switches that section off and starts a new worker that carries on with the
// schedule (the shared state below survives it). So one failing query costs its own lines, not the run.
enum TSection { ESecNone = -1, ESecIdentity, ESecWsini, ESecPatches, ESecHal, ESecModes, ESecDisplayControl,
	ESecOwnGroup, ESecCanaries, ESecScene, ESecGroups, ESecEvents, ESecDeaths, ESecLaunch, ESecShot, ESecCount };
static const char *const KSecName[ESecCount] = { "identity", "wsini", "patches", "hal", "screen modes",
	"display control", "own window group", "canaries", "scene", "window groups", "events", "deaths",
	"launch", "shot" };
struct TShared {
	TUint iStart;			// tick of the probe's start: the timeline and the schedule survive a restarted worker
	TInt iTickUs;
	TFileName iName, iBase;
	volatile TInt iSection;	// the section the worker is in now
	volatile TUint iSectionTick;
	TUint iDisabled;		// sections switched off after they killed or hung a worker
	TInt iWorkers;
	TBool iLaunched;		// schedule progress
	TUint iShot, iCanary;
	TBool iStaticDone;		// identity, wsini, patches, HAL, screen modes written once
	// a constructor, not Mem::FillZ: zeroing the TFileName members zeroes their max length (USER 11 on use)
	TShared() : iStart(0), iTickUs(1000), iSection(ESecNone), iSectionTick(0), iDisabled(0), iWorkers(0),
		iLaunched(EFalse), iShot(0), iCanary(0), iStaticDone(EFalse) {}
};
static TShared *gSh;
static TBool On(TSection aS) { if (gSh->iDisabled & 1u << aS) return EFalse; gSh->iSection = aS; gSh->iSectionTick = User::NTickCount(); return ETrue; }
static void Off() { gSh->iSection = ESecNone; }
#define TRAP_SECTION(o, sec, call) do { if (On(sec)) { TRAPD(err_, call); if (err_ != KErrNone) \
	(o).T().S("section ").S(KSecName[sec]).S(" left with ").N(err_).E(); Off(); } } while (0)

static TInt OpenOutput(RFs &aFs, RFile &aF, TFileName &aName, TFileName &aBase)
{
	const TText *dirs[] = { _S("E:\\ngprobe\\"), _S("C:\\data\\ngprobe\\") };
	for (TUint d = 0; d < sizeof(dirs) / sizeof(dirs[0]); d++) {
		TPtrC dir(dirs[d]);
		TInt r = aFs.MkDirAll(dir);
		if (r != KErrNone && r != KErrAlreadyExists)
			continue;
		for (TInt n = 1; n < 1000; n++) {
			aBase = dir;
			aBase.AppendNum(n);
			aName = aBase;
			aName.Append(_L(".txt"));
			r = aF.Create(aFs, aName, EFileWrite | EFileShareExclusive);
			if (r == KErrNone)
				return KErrNone;
			if (r != KErrAlreadyExists)
				break;
		}
	}
	return KErrNotFound;
}

static void TextFile(TOut &o, RFs &aFs, const TDesC &aPath)
{
	RFile f;
	if (f.Open(aFs, aPath, EFileRead | EFileShareReadersOnly) != KErrNone) {
		o.S("file ").D(aPath).S(": not readable").E();
		return;
	}
	TBuf8<200> b;
	f.Read(b);
	f.Close();
	TBuf<100> t;	// sw.txt/model.txt are UTF-16 (with a BOM) or 8-bit
	if (b.Length() >= 2 && b[0] == 0xFF && b[1] == 0xFE) {
		for (TInt i = 2; i + 1 < b.Length() && t.Length() < t.MaxLength(); i += 2) {
			TUint c = b[i] | b[i + 1] << 8;
			t.Append(c == '\n' || c == '\r' ? '|' : c);
		}
	} else {
		for (TInt i = 0; i < b.Length() && t.Length() < t.MaxLength(); i++)
			t.Append(b[i] == '\n' || b[i] == '\r' ? '|' : b[i]);
	}
	o.S("file ").D(aPath).S(": ").D(t).E();
}

// a whole text file, line by line (wsini.ini decides the size-mode enforcement), 8-bit or UTF-16
static void WholeFile(TOut &o, RFs &aFs, const TDesC &aPath)
{
	RFile f;
	TInt sz = 0;
	if (f.Open(aFs, aPath, EFileRead | EFileShareReadersOnly) != KErrNone || f.Size(sz) != KErrNone) {
		o.S("file ").D(aPath).S(": not readable").E();
		return;
	}
	o.S("file ").D(aPath).S(": ").N(sz).S(" bytes").E();
	TBool u16 = EFalse;
	TBuf8<256> b;
	TBuf8<200> line;
	TInt total = 0;
	for (TBool first = ETrue; total < 32768; first = EFalse) {
		if (f.Read(b) != KErrNone || b.Length() == 0)
			break;
		TInt i = 0;
		if (first && b.Length() >= 2 && b[0] == 0xFF && b[1] == 0xFE) { u16 = ETrue; i = 2; }
		for (; i < b.Length(); i += u16 ? 2 : 1) {
			TUint c = b[i];	// UTF-16LE: wsini is ASCII text, the high byte is 0
			if (c == '\n') { o.S("  | ").D8(line).E(); line.Zero(); continue; }
			if (c != '\r' && line.Length() < line.MaxLength()) line.Append(c < 0x20 || c > 0x7e ? '?' : c);
		}
		total += b.Length();
	}
	if (line.Length()) o.S("  | ").D8(line).E();
	f.Close();
}

// RomPatcher+ keeps its patches here; the tester's phone is stock FP2 with RomPatcher (names only)
static void DirList(TOut &o, RFs &aFs, const TDesC &aDir)
{
	CDir *d = NULL;
	if (aFs.GetDir(aDir, KEntryAttNormal | KEntryAttDir, ESortByName, d) != KErrNone || !d) {
		o.S("dir ").D(aDir).S(": none").E();
		return;
	}
	o.S("dir ").D(aDir).S(": ").N(d->Count()).S(" entries").E();
	for (TInt i = 0; i < d->Count(); i++)
		o.S("  ").D((*d)[i].iName).S(" ").N((*d)[i].iSize).E();
	delete d;
}

static void Versions(TOut &o, RFs &aFs)
{
	TextFile(o, aFs, _L("Z:\\resource\\versions\\sw.txt"));
	TextFile(o, aFs, _L("Z:\\resource\\versions\\model.txt"));
	TextFile(o, aFs, _L("Z:\\resource\\versions\\langsw.txt"));
	TextFile(o, aFs, _L("Z:\\resource\\versions\\customersw.txt"));
}
static void Wsini(TOut &o, RFs &aFs)
{
	WholeFile(o, aFs, _L("Z:\\system\\data\\wsini.ini"));
	WholeFile(o, aFs, _L("C:\\system\\data\\wsini.ini"));
}
static void Patches(TOut &o, RFs &aFs)
{
	DirList(o, aFs, _L("C:\\patches\\*"));
	DirList(o, aFs, _L("E:\\patches\\*"));
}
static void Hal(TOut &o)
{
	static const struct { HAL::TAttribute a; const char *n; } KHal[] = {
		{HAL::EMachineUid,"MachineUid"},{HAL::EModel,"Model"},{HAL::EDisplayXPixels,"DisplayXPixels"},
		{HAL::EDisplayYPixels,"DisplayYPixels"},{HAL::EDisplayXTwips,"DisplayXTwips"},{HAL::EDisplayYTwips,"DisplayYTwips"},
		{HAL::EDisplayMode,"DisplayMode"},{HAL::EDisplayNumModes,"DisplayNumModes"},{HAL::EDisplayState,"DisplayState"},
		{HAL::EDisplayBitsPerPixel,"DisplayBitsPerPixel"},{HAL::EDisplayOffsetBetweenLines,"DisplayOffsetBetweenLines"},
		{HAL::EDisplayNumberOfScreens,"DisplayNumberOfScreens"},
	};
	for (TUint i = 0; i < sizeof(KHal) / sizeof(KHal[0]); i++) {
		TInt v = 0;
		TInt r = HAL::Get(KHal[i].a, v);
		o.S("hal ").S(KHal[i].n).S(" = ");
		if (r == KErrNone) o.N(v).S(" (").X(v).S(")"); else o.S("error ").N(r);
		o.E();
	}
}

// the screen mode state that matters: current mode, its size and rotation, enforcement
struct TModeState {
	TInt iMode, iEnf, iRot;
	TSize iSize;
	TBool operator==(const TModeState &a) const { return iMode == a.iMode && iEnf == a.iEnf && iRot == a.iRot && iSize == a.iSize; }
};
static TModeState ModeState(CWsScreenDevice &aDev)
{
	TModeState s;
	s.iMode = aDev.CurrentScreenMode();
	s.iEnf = aDev.ScreenModeEnforcement();
	TPixelsTwipsAndRotation d;
	aDev.GetDefaultScreenSizeAndRotation(d);
	s.iRot = d.iRotation;
	s.iSize = d.iPixelSize;
	return s;
}
static void PutMode(TOut &o, const char *aWhy, TInt aScreen, const TModeState &s)
{
	o.T().S(aWhy).S(" screen ").N(aScreen).S(": mode ").N(s.iMode).S(" size ").Sz(s.iSize).S(" rotation ")
		.N(s.iRot).S(" enforcement ").N(s.iEnf).E();
}

static void DisplayControl(TOut &o, CWsScreenDevice &aDev, TInt aScreen)
{
	MDisplayControlIf *dc = (MDisplayControlIf *)_ZN15CWsScreenDevice12GetInterfaceEj(&aDev, KUidDisplayControl);
	if (!dc) {
		o.T().S("displaycontrol screen ").N(aScreen).S(": none").E();
		return;
	}
	TInt n = dc->NumberOfResolutions();
	o.T().S("displaycontrol screen ").N(aScreen).S(": resolutions ").N(n).S(" preferred version ")
		.N(dc->PreferredDisplayVersion()).S(" change events ").N(dc->DisplayChangeEventsEnabled()).E();
	RArray<TDcResolution> res;
	TInt r = dc->GetResolutions(res);
	for (TInt i = 0; r == KErrNone && i < res.Count(); i++)
		o.S("  resolution ").N(i).S(": ").Sz(res[i].iPixels).S(" twips ").Sz(res[i].iTwips).S(" flags ")
			.X(res[i].iFlags).S(" (bit0..3 = rotation 0/90/180/270 supported, bit4 = virtual)").E();
	if (r != KErrNone)
		o.S("  GetResolutions error ").N(r).E();
	res.Close();
	TDcConfig c;
	Mem::FillZ(&c, sizeof(c));
	c.iVersion = 4 + 4 + 8 + 4 + 8;	// sizeof(TDisplayConfiguration1)
	dc->GetConfiguration(c);
	o.S("  configuration: defined ").X(c.iDefined).S(" resolution ").Sz(c.iResolution).S(" rotation ")
		.N(c.iRotation).S(" twips ").Sz(c.iTwips).E();
}

static void ScreenModes(TOut &o, CWsScreenDevice &aDev, TInt aScreen)
{
	TInt modes = aDev.NumScreenModes();
	o.S("screen ").N(aScreen).S(": ").N(modes).S(" modes, size now ").Sz(aDev.SizeInPixels()).S(" twips ")
		.Sz(aDev.SizeInTwips()).S(" display mode ").N(aDev.DisplayMode()).E();
	for (TInt m = 0; m < modes; m++) {
		TPixelsTwipsAndRotation s;
		aDev.GetScreenModeSizeAndRotation(m, s);
		o.S("  mode ").N(m).S(": ").Sz(s.iPixelSize).S(" twips ").Sz(s.iTwipsSize).S(" rotation ").N(s.iRotation)
			.S(" display mode ").N(aDev.GetScreenModeDisplayMode(m)).S(" rotations [");
		CArrayFixFlat<TInt> *rots = new CArrayFixFlat<TInt>(4);
		if (rots && aDev.GetRotationsList(m, rots) == KErrNone)
			for (TInt i = 0; i < rots->Count(); i++)
				o.N((*rots)[i]).S(i + 1 < rots->Count() ? " " : "");
		delete rots;
		o.S("]").E();
	}
	PutMode(o, "state", aScreen, ModeState(aDev));
}

// the window group list, front to back: id, priority, name, owner thread
static TUint GroupListSig(RWsSession &aWs, TInt &aFocus)
{
	CArrayFixFlat<TInt> *ids = new CArrayFixFlat<TInt>(64);
	TUint sig = 0;
	aFocus = WsFocus(aWs);
	if (ids && WsList(aWs, ids) == KErrNone)
		for (TInt i = 0; i < ids->Count(); i++)
			sig = sig * 31 + (*ids)[i];
	delete ids;
	return sig;
}
static void GroupList(TOut &o, RWsSession &aWs, const char *aWhy)
{
	CArrayFixFlat<TInt> *ids = new CArrayFixFlat<TInt>(64);
	if (!ids || WsList(aWs, ids) != KErrNone) {
		o.T().S("groups: error").E();
		delete ids;
		return;
	}
	TInt focus = WsFocus(aWs);
	o.T().S("groups (").S(aWhy).S("): ").N(ids->Count()).S(", focus ").N(focus).E();
	for (TInt i = 0; i < ids->Count(); i++) {
		TInt id = (*ids)[i];
		TBuf<120> name;
		WsName(aWs, id, name);
		TThreadId tid;
		TFullName tn;
		if (WsTid(aWs, id, tid) == KErrNone) {
			RThread t;
			if (t.Open(tid) == KErrNone) { tn = t.FullName(); t.Close(); }
		}
		o.S("  ").N(i).S(" id ").N(id).S(" prio ").N(WsPrio(aWs, id))
			.S(id == focus ? " FOCUS" : "").S(" name '").D(name).S("' thread ").D(tn).E();
	}
	delete ids;
}

// a screen capture: BMP next to the text, and the non-black share in the text
static void Shot(TOut &o, RFs &aFs, CWsScreenDevice &aDev, const TDesC &aBase, TInt aMs)
{
	TSize sz = aDev.SizeInPixels();
	CFbsBitmap *bm = new CFbsBitmap;
	if (!bm || bm->Create(sz, EColor16MU) != KErrNone) {
		o.T().S("shot: no bitmap").E();
		delete bm;
		return;
	}
	TInt r = aDev.CopyScreenToBitmap(bm);
	if (r != KErrNone) {
		o.T().S("shot at ").N(aMs / 1000).S(" s: CopyScreenToBitmap error ").N(r).E();
		delete bm;
		return;
	}
	TFileName fn(aBase);
	fn.Append('-');
	fn.AppendNum(aMs / 1000);
	fn.Append(_L("s.bmp"));
	RFile f;
	TInt fr = f.Replace(aFs, fn, EFileWrite);
	TInt row = (sz.iWidth * 3 + 3) & ~3;
	if (fr == KErrNone) {	// BITMAPFILEHEADER + BITMAPINFOHEADER, 24 bpp, bottom-up
		TBuf8<54> h;
		h.SetLength(54);
		h.FillZ();
		TUint8 *p = (TUint8 *)h.Ptr();
		TUint fsize = 54 + row * sz.iHeight;
		p[0] = 'B'; p[1] = 'M';
		p[2] = fsize; p[3] = fsize >> 8; p[4] = fsize >> 16; p[5] = fsize >> 24;
		p[10] = 54; p[14] = 40;
		p[18] = sz.iWidth; p[19] = sz.iWidth >> 8; p[22] = sz.iHeight; p[23] = sz.iHeight >> 8;
		p[26] = 1; p[28] = 24;
		f.Write(h);
	}
	HBufC8 *line = HBufC8::New(row + 4);
	TInt lit = 0, total = 0;
	for (TInt y = sz.iHeight - 1; line && y >= 0; y--) {
		TPtr8 l = line->Des();
		bm->GetScanLine(l, TPoint(0, y), sz.iWidth, EColor16M);	// B, G, R per pixel
		for (TInt x = 0; x < l.Length(); x += 3, total++)
			if (l[x] > 16 || l[x + 1] > 16 || l[x + 2] > 16)
				lit++;
		l.SetLength(row);
		if (fr == KErrNone)
			f.Write(l);
	}
	delete line;
	if (fr == KErrNone)
		f.Close();
	o.T().S("shot at ").N(aMs / 1000).S(" s: ").Sz(sz).S(", ").N(total ? lit * 100 / total : 0)
		.S("% non-black, file ").D(fr == KErrNone ? (const TDesC &)fn : (const TDesC &)_L("(not written)")).E();
	delete bm;
}

static void Launch(TOut &o)
{
#ifdef NGPROBE_FAULT	// supervisor test: launching hangs (the supervisor kills the worker after KHangMs)
	User::After(60000000);
#endif
	RApaLsSession ls;
	TInt r = ls.Connect();
	if (r == KErrNone) {
		TApaAppInfo info;
		r = ls.GetAppInfo(info, TUid::Uid(KNgageAppUid));
		if (r == KErrNone) {
			CApaCommandLine *cmd = NULL;
			TRAP(r, cmd = CApaCommandLine::NewLC(); CleanupStack::Pop(cmd));
			if (r == KErrNone) {
				TRAP(r, cmd->SetExecutableNameL(info.iFullName); cmd->SetCommandL(EApaCommandRun));
				if (r == KErrNone)
					r = ls.StartApp(*cmd);
				delete cmd;
			}
			o.T().S("launch N-Gage ").D(info.iFullName).S(": ").N(r).E();
		} else {
			o.T().S("launch N-Gage: app ").X(KNgageAppUid).S(" not registered (").N(r).S("), open it by hand").E();
		}
		ls.Close();
	} else {
		o.T().S("launch N-Gage: apparc ").N(r).E();
	}
}

static const char *EventName(TInt aType)
{
	switch (aType) {
	case EEventScreenDeviceChanged: return "ScreenDeviceChanged";
	case EEventFocusGroupChanged: return "FocusGroupChanged";
	case EEventWindowGroupListChanged: return "WindowGroupListChanged";
	case EEventWindowGroupsChanged: return "WindowGroupsChanged";
	case EEventFocusLost: return "FocusLost";
	case EEventFocusGained: return "FocusGained";
	case EEventWindowVisibilityChanged: return "WindowVisibilityChanged";
	default: return NULL;
	}
}

// The window server's own view of the composition scene (W32Debug.H debug queries, any client may ask):
// every window that has a surface (ALF's main window, video, N-Gage's own), the window group it belongs to,
// its background element's TSurfaceConfiguration (raw words: size, surface id x4, viewport, orientation,
// extent, flip; layout by version) and the element's flags. Global alpha is not exposed, but the extents and
// orientations are what gcebe is given, so a real phone's values compare directly with qembian's.
static TUint Hash(TUint h, const TDesC8 &b)
{
	for (TInt i = 0; i < b.Length(); i++)
		h = (h ^ b[i]) * 16777619u;
	return h;
}

static void Words(TOut &o, const TDesC8 &b)
{
	for (TInt i = 0; i + 3 < b.Length(); i += 4)
		o.S(" ").X(b[i] | b[i + 1] << 8 | b[i + 2] << 16 | b[i + 3] << 24);
}

// aOut NULL: only the signature (polled every 100 ms to log changes)
static TUint Scene(TOut *aOut, RWsSession &ws, TInt aScreens, const char *aWhy)
{
#ifdef NGPROBE_FAULT	// supervisor test: the second worker (after the hang below) panics in the scene section
	if (gSh->iWorkers == 2 && !aOut && (TInt)((TInt64)(User::NTickCount() - gSh->iStart) * gSh->iTickUs / 1000) > 10000)
		User::Panic(_L("NGFAULT"), 1);
#endif
	TUint h = 2166136261u;
	TBuf8<512> b;
	TBuf8<128> c;
	for (TInt s = 0; s < aScreens; s++) {
		b.Zero();
		TInt n = WsDebug(ws, KDbgSurfaceWindowList, b, s);
		h = Hash(h ^ (TUint)n, b);
		if (aOut)
			aOut->T().S("scene ").S(aWhy).S(" screen ").N(s).S(": surface windows ")
				.N(n >= 0 ? n / 8 : n).S(n < 0 ? " (query refused)" : "").E();
		c.Zero();
		TInt ur = WsDebug(ws, KDbgUiElementConfig, c, s);
		h = Hash(h ^ (TUint)ur, c);
		if (aOut) { aOut->S("  ui element config r=").N(ur); Words(*aOut, c); aOut->E(); }
		for (TInt i = 0; n > 0 && i < n / 8 && i * 8 + 7 < b.Length(); i++) {
			TInt handle = b[i*8] | b[i*8+1] << 8 | b[i*8+2] << 16 | b[i*8+3] << 24;
			TInt group = b[i*8+4] | b[i*8+5] << 8 | b[i*8+6] << 16 | b[i*8+7] << 24;
			TInt p = s | i << 8;
			TBuf8<64> ids;
			TInt nid = WsDebug(ws, KDbgElementIdList, ids, p);
			c.Zero();
			TInt cr = WsDebug(ws, KDbgBackgroundConfig, c, p);
			h = Hash(h ^ (TUint)cr, c);
			TBuf8<16> fl;
			TInt fr = WsDebug(ws, KDbgBackgroundFlags, fl, p);
			h = Hash(h ^ (TUint)fr, fl);
			if (aOut) {
				TBuf<120> name;
				if (group) WsName(ws, group, name); else name = _L("(this probe)");
				aOut->S("  window ").N(i).S(" handle ").X(handle).S(" group ").N(group).S(" '").D(name.Left(40))
					.S("' elements ").N(nid > 0 ? nid / 4 : nid).S(" flags r=").N(fr);
				Words(*aOut, fl);
				aOut->E();
				aOut->S("    background config r=").N(cr);
				Words(*aOut, c);
				aOut->E();
			}
			for (TInt j = 0; nid > 4 && j < nid / 4 - 1 && j < 8; j++) {
				c.Zero();
				TInt pr = WsDebug(ws, KDbgPlacedConfig, c, p | j << 16);
				h = Hash(h ^ (TUint)pr, c);
				if (aOut) { aOut->S("    placed ").N(j).S(" config r=").N(pr); Words(*aOut, c); aOut->E(); }
			}
		}
	}
	return h;
}

// Canaries: three 2x2 blank windows in window groups set up the ways ALF's main window could be, raised to
// the front for about a second at a few moments (before the N-Gage app, after it switched the screen mode,
// later on). The window server's visibility events then say which kinds of window it hides in the current
// mode (a hidden window is ENotVisible even at the front):
//   A: group without an explicit device = the session's primary device, never moved (ALF's main group);
//   B: group with an explicit device, never moved;
//   C: group with an explicit device moved to every new mode with SetAppScreenMode (control: an Avkon app).
struct TCanary {
	RWindowGroup iGrp;
	RBlankWindow iWin;
	TInt iErr;
	char iTag;
	TCanary(RWsSession &ws, char aTag) : iGrp(ws), iWin(ws), iErr(KErrNotReady), iTag(aTag) {}
};
static const TUint32 KCanaryGroup = 0x6e670010, KCanaryWin = 0x6e670020;

static void CanaryMake(TOut &o, TCanary &c, CWsScreenDevice *aDev, TInt aIdx)
{
	c.iErr = aDev ? _ZN12RWindowGroup9ConstructEmiP15CWsScreenDevice(&c.iGrp, KCanaryGroup + aIdx, EFalse, aDev)
		: c.iGrp.Construct(KCanaryGroup + aIdx, EFalse);
	if (c.iErr == KErrNone) {
		TBuf<16> n(_L("ngprobe-canary-"));
		n.Append(c.iTag);
		c.iGrp.SetName(n);
		c.iGrp.EnableReceiptOfFocus(EFalse);
		c.iGrp.SetOrdinalPosition(-1, -1000);
		c.iErr = c.iWin.Construct(c.iGrp, KCanaryWin + aIdx);
		if (c.iErr == KErrNone) {
			c.iWin.SetColor(TRgb(0, 0, 0));
			c.iWin.SetExtent(TPoint(6 * aIdx, 0), TSize(2, 2));	// side by side: none covers another
			c.iWin.EnableVisibilityChangeEvents();
			c.iWin.Activate();
		}
	}
	TBuf8<2> t; t.Append(c.iTag);
	o.S("canary ").D8(t).S(": ").N(c.iErr).S(", group id ").N(c.iErr == KErrNone ? c.iGrp.Identifier() : 0).E();
}

// the window groups in front of the canaries (higher priority): a screensaver or popup there covers them, and
// then "never visible" says nothing about the screen mode
static void Above(TOut &o, RWsSession &aWs)
{
	CArrayFixFlat<TInt> *ids = new CArrayFixFlat<TInt>(64);
	if (ids && WsList(aWs, ids) == KErrNone) {
		o.S("  in front of the canaries:");
		for (TInt i = 0; i < ids->Count() && WsPrio(aWs, (*ids)[i]) > 0; i++) {
			TBuf<120> name;
			WsName(aWs, (*ids)[i], name);
			o.S(" [").N(WsPrio(aWs, (*ids)[i])).S(" '").D(name.Left(40)).S("']");
		}
		o.S(" (nameless ones are usually small: EikSrv, sysap)").E();
	}
	delete ids;
}

static void CanaryRaise(TOut &o, TCanary *aC, TInt aN, TBool aUp, const char *aWhy)
{
	for (TInt i = 0; i < aN; i++)
		if (aC[i].iErr == KErrNone)
			aUp ? aC[i].iGrp.SetOrdinalPosition(0, 0) : aC[i].iGrp.SetOrdinalPosition(-1, -1000);
	o.T().S(aUp ? "canaries raised (" : "canaries lowered (").S(aWhy).S(")").E();
}

static void ShowMode(TOut &o, const char *aWhy, CWsScreenDevice &aDev, TInt aScreen)
{
	PutMode(o, aWhy, aScreen, ModeState(aDev));
}
static void Visibility(TOut &o, const TWsEvent &ev, TUint *aVis)
{
	TUint f = ev.VisibilityChanged()->iFlags;
	TInt k = (TInt)ev.Handle() - (TInt)KCanaryWin;
	if (k >= 0 && k < 3) aVis[k] = f;
	o.S(k >= 0 && k < 3 ? (k == 0 ? " canary A" : k == 1 ? " canary B" : " canary C") : "")
		.S(f & TWsVisibilityChangedEvent::EFullyVisible ? " fully visible" : f & TWsVisibilityChangedEvent::EPartiallyVisible
		? " partially visible" : f & TWsVisibilityChangedEvent::ENotVisible ? " not visible" : " ?").S(" flags ").X(f);
}
static void Death(TOut &o, TInt aHandle)
{
	RThread t;
	t.SetHandle(aHandle);
	TExitCategoryName cat = t.ExitCategory();
	o.T().S("death ").D(t.FullName()).S(t.ExitType() == EExitKill ? " kill " : t.ExitType() == EExitTerminate
		? " terminate " : " panic ").N(t.ExitReason()).S(" ").D(cat).E();
	t.Close();
}

// The probe's work. Runs in a worker thread (Worker below); everything it does is in sections (TRAP_SECTION).
static void Run(TOut &o, RFs &aFs, const TDesC &aBase)
{
	TShared &sh = *gSh;
	if (sh.iWorkers == 1)
		o.S("ngprobe 3: window server / screen modes / display control while the N-Gage app starts").E();
	else
		o.T().S("worker ").N(sh.iWorkers).S(" carries on (sections off: ").X(sh.iDisabled).S(")").E();
	if (!sh.iStaticDone) {
		TRAP_SECTION(o, ESecIdentity, Versions(o, aFs));
		TRAP_SECTION(o, ESecWsini, Wsini(o, aFs));
		TRAP_SECTION(o, ESecPatches, Patches(o, aFs));
		TRAP_SECTION(o, ESecHal, Hal(o));
	}
	RWsSession ws;
	TInt r = ws.Connect();
	if (r != KErrNone) {
		o.T().S("wserv connect error ").N(r).S(": only the file sections were recorded").E();
		return;
	}
	TInt screens = _ZNK10RWsSession15NumberOfScreensEv(&ws);
	o.S("screens ").N(screens).E();
	if (screens < 1 || screens > 4)
		screens = 1;
	CWsScreenDevice *dev[4] = { NULL, NULL, NULL, NULL };
	for (TInt s = 0; s < screens; s++) {
		dev[s] = new CWsScreenDevice(ws);
		if (!dev[s] || dev[s]->Construct(s) != KErrNone) {
			o.S("screen ").N(s).S(": device error").E();
			delete dev[s];
			dev[s] = NULL;
			continue;
		}
		if (!sh.iStaticDone) {
			TRAP_SECTION(o, ESecModes, ScreenModes(o, *dev[s], s));
			TRAP_SECTION(o, ESecDisplayControl, DisplayControl(o, *dev[s], s));
		}
	}
	sh.iStaticDone = ETrue;
	// our own window group, bound to screen 0's device and never moved to another mode (as ALF's main group):
	// the events it gets tell what the window server tells such a client
	RWindowGroup grp(ws);
	TBool haveGrp = EFalse;
	if (dev[0] && On(ESecOwnGroup)) {
		r = _ZN12RWindowGroup9ConstructEmiP15CWsScreenDevice(&grp, 0x6e670001, EFalse, dev[0]);
		if (r == KErrNone) {
			haveGrp = ETrue;
			grp.SetName(_L("ngprobe"));
			grp.EnableReceiptOfFocus(EFalse);
			grp.SetOrdinalPosition(-1, -1000);	// never at the front
			grp.EnableScreenChangeEvents();
			grp.EnableGroupListChangeEvents();
			grp.EnableFocusChangeEvents();
		}
		o.S("own window group: ").N(r).S(", id ").N(haveGrp ? grp.Identifier() : 0).E();
		Off();
	}
	// canary C's device follows the screen mode
	CWsScreenDevice *devC = NULL;
	TCanary can[3] = { TCanary(ws, 'A'), TCanary(ws, 'B'), TCanary(ws, 'C') };
	if (dev[0] && On(ESecCanaries)) {
		devC = new CWsScreenDevice(ws);
		if (devC && devC->Construct(0) != KErrNone) { delete devC; devC = NULL; }
		if (devC) devC->SetAppScreenMode(dev[0]->CurrentScreenMode());
		CanaryMake(o, can[0], NULL, 0);
		CanaryMake(o, can[1], dev[0], 1);
		if (devC) CanaryMake(o, can[2], devC, 2);
		Off();
	}
	static const TInt KCanaryMs[] = { 3000, 12000, 30000, 70000 };
	TUint vis[3] = { 0, 0, 0 };	// last visibility flags per canary (0 = never told: not visible)
	TInt canaryDown = 0;
	TUint scene = 0;
	TRAP_SECTION(o, ESecScene, scene = Scene(&o, ws, screens, "start"));
	TRAP_SECTION(o, ESecGroups, GroupList(o, ws, "start"));
	TInt fbs = RFbsSession::Connect();
	if (fbs != KErrNone)
		o.S("fbserv connect error ").N(fbs).S(" (no captures)").E();
	RUndertaker und;
	TRequestStatus us = KErrNone;
	TInt dying = 0;
	TBool haveUnd = !(sh.iDisabled & 1u << ESecDeaths) && und.Create() == KErrNone;
	if (haveUnd)
		und.Logon(us, dying);
	TBool haveEv = !(sh.iDisabled & 1u << ESecEvents);
	TRequestStatus es = KErrNone;
	if (haveEv)
		ws.EventReady(&es);
	RTimer tm;
	r = tm.CreateLocal();
	if (r != KErrNone) {
		o.T().S("timer error ").N(r).S(": no timeline").E();
		haveEv = haveUnd = EFalse;
	}
	TRequestStatus ts = KErrNone;
	if (r == KErrNone)
		tm.After(ts, KPollMs * 1000);
	TModeState last[4];
	for (TInt s = 0; s < screens; s++)
		if (dev[s]) last[s] = ModeState(*dev[s]);
	TInt focus = 0;
	TUint sig = 0;
	TRAP_SECTION(o, ESecGroups, sig = GroupListSig(ws, focus));
	TInt lastFocus = focus;
	if (sh.iWorkers == 1)
		o.T().S("timeline starts (").N(KRunMs / 1000).S(" s; the N-Gage app is launched at ").N(KLaunchMs / 1000)
			.S(" s; use it normally, e.g. open a menu)").E();
	while (r == KErrNone && o.Ms() < KRunMs) {
		User::WaitForAnyRequest();
		if (haveUnd && us != KRequestPending) {
			TInt died = us.Int(), h = dying;
			if (died == KErrDied) {
				TRAP_SECTION(o, ESecDeaths, Death(o, h));
			}
			if (sh.iDisabled & 1u << ESecDeaths) haveUnd = EFalse; else und.Logon(us, dying);
		}
		if (haveEv && es != KRequestPending) {
			if (On(ESecEvents)) {
				TWsEvent ev;
				WsEvent(ws, ev);
				const char *n = EventName(ev.Type());
				o.T().S("event ");
				if (n) o.S(n); else o.S("type ").N(ev.Type());
				o.S(" handle ").X(ev.Handle());
				if (ev.Type() == EEventWindowVisibilityChanged)
					Visibility(o, ev, vis);
				o.E();
				Off();
				if (ev.Type() == EEventScreenDeviceChanged)
					for (TInt s = 0; s < screens; s++)
						if (dev[s]) {
							TRAP_SECTION(o, ESecModes, ShowMode(o, "after-event", *dev[s], s));
							TRAP_SECTION(o, ESecDisplayControl, DisplayControl(o, *dev[s], s));
						}
			}
			ws.EventReady(&es);
		}
		if (ts != KRequestPending) {
			for (TInt s = 0; s < screens; s++) {
				if (!dev[s] || !On(ESecModes)) continue;
				TModeState m = ModeState(*dev[s]);
				Off();
				if (!(m == last[s])) {
					PutMode(o, "change", s, m);
					TRAP_SECTION(o, ESecDisplayControl, DisplayControl(o, *dev[s], s));
					if (s == 0 && devC && On(ESecCanaries)) {
						devC->SetAppScreenMode(m.iMode);
						o.T().S("canary C device moved to mode ").N(m.iMode).E();
						Off();
					}
					last[s] = m;
				}
			}
			TUint sc = scene;
			TRAP_SECTION(o, ESecScene, sc = Scene(NULL, ws, screens, ""));
			if (sc != scene)
				TRAP_SECTION(o, ESecScene, scene = Scene(&o, ws, screens, "changed"));
			if (canaryDown && o.Ms() >= canaryDown) {
				o.T().S("canary verdict at the front (1 fully, 2 not visible, 5 fully+partially, 0 never visible): A ")
					.X(vis[0]).S(" B ").X(vis[1]).S(" C ").X(vis[2]).E();
				TRAP_SECTION(o, ESecGroups, Above(o, ws));
				TRAP_SECTION(o, ESecCanaries, CanaryRaise(o, can, 3, EFalse, "after 1.2 s"));
				canaryDown = 0;
			}
			if (!canaryDown && sh.iCanary < sizeof(KCanaryMs) / sizeof(KCanaryMs[0]) && o.Ms() >= KCanaryMs[sh.iCanary]) {
				if (dev[0] && !(sh.iDisabled & 1u << ESecCanaries)) {
					TRAP_SECTION(o, ESecModes, ShowMode(o, "canary", *dev[0], 0));
					vis[0] = vis[1] = vis[2] = 0;	// fresh per raise (a lowered canary reports not visible anyway)
					TRAP_SECTION(o, ESecCanaries, CanaryRaise(o, can, 3, ETrue, sh.iCanary == 0 ? "before N-Gage" : "N-Gage up"));
					canaryDown = o.Ms() + 1200;
				}
				sh.iCanary++;
			}
			TUint g = sig;
			TRAP_SECTION(o, ESecGroups, g = GroupListSig(ws, focus));
			if (focus != lastFocus) {
				TBuf<120> name;
				WsName(ws, focus, name);
				o.T().S("focus ").N(focus).S(" '").D(name).S("'").E();
				lastFocus = focus;
			}
			if (g != sig) {
				TRAP_SECTION(o, ESecGroups, GroupList(o, ws, "changed"));
				sig = g;
			}
			if (!sh.iLaunched && o.Ms() >= KLaunchMs) {
				sh.iLaunched = ETrue;
				TRAP_SECTION(o, ESecLaunch, Launch(o));
			}
			if (sh.iShot < sizeof(KShotMs) / sizeof(KShotMs[0]) && o.Ms() >= KShotMs[sh.iShot]) {
				TInt at = KShotMs[sh.iShot];
				sh.iShot++;	// first: a shot that kills the worker is not taken again
				if (dev[0]) {
					TRAP_SECTION(o, ESecModes, ShowMode(o, "shot", *dev[0], 0));
					if (fbs == KErrNone)
						TRAP_SECTION(o, ESecShot, Shot(o, aFs, *dev[0], aBase, at));
				}
				TRAP_SECTION(o, ESecScene, Scene(&o, ws, screens, "shot"));
				if (sh.iShot == 3)
					TRAP_SECTION(o, ESecGroups, GroupList(o, ws, "with N-Gage"));
			}
			tm.After(ts, KPollMs * 1000);
		}
	}
	if (r == KErrNone) { tm.Cancel(); User::WaitForRequest(ts); tm.Close(); }
	if (haveEv) { ws.EventReadyCancel(); User::WaitForRequest(es); }
	if (haveUnd) { und.LogonCancel(); User::WaitForRequest(us); }
	und.Close();
	TRAP_SECTION(o, ESecGroups, GroupList(o, ws, "end"));
	for (TInt s = 0; s < screens; s++)
		if (dev[s]) {
			TRAP_SECTION(o, ESecModes, ShowMode(o, "end", *dev[s], s));
			delete dev[s];
		}
	for (TInt i = 0; i < 3; i++) { can[i].iWin.Close(); can[i].iGrp.Close(); }
	delete devC;
	grp.Close();
	if (fbs == KErrNone)
		RFbsSession::Disconnect();
	ws.Close();
	o.T().S("end").E();
}

// A worker: its own file server session, file handle (shared write, appended), cleanup stack.
static TInt Worker(TAny *)
{
	CTrapCleanup *tc = CTrapCleanup::New();
	RFs fs;
	TInt r = fs.Connect();
	if (r == KErrNone) {
		RFile f;
		r = f.Open(fs, gSh->iName, EFileWrite | EFileShareAny);
		if (r == KErrNone) {
			TInt end = 0;
			f.Seek(ESeekEnd, end);
			TOut o(f, gSh->iStart, gSh->iTickUs);
			Run(o, fs, gSh->iBase);
			f.Close();
		}
		fs.Close();
	}
	delete tc;
	return r;
}

// the supervisor's own lines (worker deaths and hangs), appended to the same file
static void Note(const TDesC8 &aLine)
{
	RFs fs;
	if (fs.Connect() != KErrNone)
		return;
	RFile f;
	if (f.Open(fs, gSh->iName, EFileWrite | EFileShareAny) == KErrNone) {
		TInt end = 0;
		f.Seek(ESeekEnd, end);
		TOut o(f, gSh->iStart, gSh->iTickUs);
		o.T().S("supervisor: ").D8(aLine).E();
		f.Close();
	}
	fs.Close();
}

const TInt KHangMs = 15000;	// one section running this long = hung (the longest, a capture, takes ~1 s)
const TInt KMaxWorkers = 8;

static void Supervise()
{
	TShared &sh = *gSh;
	while (sh.iWorkers < KMaxWorkers) {
		sh.iWorkers++;
		sh.iSection = ESecNone;
		TBuf<24> name(_L("ngprobe-worker"));
		name.AppendNum(sh.iWorkers);
		RThread t;
		TInt r = t.Create(name, Worker, 0x8000, 0x4000, 0x400000, NULL);	// own heap: a dead worker's heap goes with it
		if (r != KErrNone) {
			TBuf8<64> l(_L8("worker create error "));
			l.AppendNum(r);
			Note(l);
			return;
		}
		TRequestStatus st;
		t.Logon(st);
		t.Resume();
		RTimer tm;
		TBool haveTm = tm.CreateLocal() == KErrNone;
		TBool hung = EFalse;
		while (st == KRequestPending) {
			if (!haveTm) { User::WaitForRequest(st); break; }
			TRequestStatus ts;
			tm.After(ts, 1000000);
			User::WaitForRequest(st, ts);
			if (ts == KRequestPending) { tm.Cancel(); User::WaitForRequest(ts); }
			TInt sec = sh.iSection;
			if (st == KRequestPending && sec != ESecNone &&
					(TInt)((TInt64)(User::NTickCount() - sh.iSectionTick) * sh.iTickUs / 1000) > KHangMs) {
				hung = ETrue;
				t.Kill(KErrTimedOut);
				User::WaitForRequest(st);
			}
		}
		if (haveTm) tm.Close();
		TInt sec = sh.iSection;
		TBool clean = !hung && t.ExitType() == EExitKill && t.ExitReason() == KErrNone;
		if (!clean) {
			TBuf8<200> l;
			l.Append(hung ? _L8("worker hung") : t.ExitType() == EExitPanic ? _L8("worker panicked") : _L8("worker ended"));
			if (!hung) {
				TBuf8<KMaxExitCategoryName> cat;
				cat.Copy(t.ExitCategory());
				l.Append(' '); l.Append(cat); l.Append(' '); l.AppendNum(t.ExitReason());
			}
			l.Append(_L8(" in section "));
			if (sec >= 0 && sec < ESecCount) {
				l.Append(TPtrC8((const TUint8 *)KSecName[sec]));
				sh.iDisabled |= 1u << sec;
				l.Append(_L8("; that section is off from now on"));
			} else {
				l.Append(_L8("(none)"));
			}
			Note(l);
		}
		t.Close();
		TInt elapsed = (TInt)((TInt64)(User::NTickCount() - sh.iStart) * sh.iTickUs / 1000);
		if (clean || elapsed >= KRunMs)
			return;
	}
	Note(_L8("too many worker restarts, stopping"));
}

GLDEF_C TInt E32Main()
{
	CTrapCleanup *tc = CTrapCleanup::New();
	TShared *sh = new TShared;
	RFs fs;
	if (!sh || fs.Connect() != KErrNone)
		return KErrNoMemory;
	gSh = sh;
	sh->iStart = User::NTickCount();
	TInt p = 1000;
	HAL::Get(HAL::ENanoTickPeriod, p);
	sh->iTickUs = p > 0 ? p : 1000;		// microseconds per tick
	RFile f;
	TInt r = OpenOutput(fs, f, sh->iName, sh->iBase);
	if (r == KErrNone) {
		f.Close();
		Supervise();
	}
	RNotifier nt;
	if (nt.Connect() == KErrNone) {
		TInt button = 0;
		TRequestStatus st;
		TBuf<80> l1(r == KErrNone ? _L("ngprobe: done, send this file") : _L("ngprobe: no output file"));
		nt.Notify(l1, sh->iName, _L("OK"), KNullDesC, button, st);
		User::WaitForRequest(st);
		nt.Close();
	}
	fs.Close();
	delete sh;
	delete tc;
	return r;
}

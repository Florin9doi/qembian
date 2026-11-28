// glplay: an app's recorded OpenGL ES 2.0 frames played again through the phone's own GLES/EGL libraries
// (our khr stubs on qembian), timed: the GL probe of docs/hosted-eka2/gl-speedup-plan.md (P1). The recording
// is a GPU journal with payloads (syborg_gl_capture.h), cut by tools/glprobe/glcap.py into a probe file.
//
// Started by the boot hook (src/n95apps/devagent/boothook.cpp) when c:\sys\bin\glplay.exe exists, so it runs
// on a phone nobody touches (the Pixel 3a): it waits for the home screen, loads the whole probe file into
// memory (no file access while timed), plays the set-up and two warm-up frames, then the timed frames LOOPS
// times, and reports with RDebug ("GLPLAY: ..." in the serial / phone log) and into
// <drive>:\data\glplay\result.txt. No probe file (c:\data\glplay\probe.glp, else e:): it exits at once.
// Optional <drive>:\data\glplay\args.txt: "loops N" (default 5), "norotate" (keep the screen mode instead of
// switching to the recording's shape, as the app did: re3 runs landscape).
//
// Probe file (little endian): header "GLPLAY01", then u32: header bytes (64), staging bytes, arena bytes,
// set-up bytes, set-up calls, warm-up bytes, warm-up calls, timed bytes, timed calls, timed frames, width,
// height. Then the three parts, each a run of records:
//   u32 fn | nargs << 16 | flags << 24      fn 0xFFFF: eglSwapBuffers; 0xFFFE: glShaderSource(a0, 1, &src, &len)
//   flags & 1: u32 staging mask, u32 arena mask (argument i is an offset into that area)
//   u32 args[nargs]
//   u32 npay, npay x { u32 where (bit 31: arena, else staging) | offset, u32 bytes, data padded to 4 }
//   flags & 2: u32 kind (0: the result, 1: words written at staging offset), u32 offset, u32 count, words
//              (what the recording got: glGen* names, glCreate* ids; a difference is counted)
//   0xFFFE: u32 shader, u32 1, u32 bytes, source padded to 4 (no npay)
// SPDX-License-Identifier: MIT
#include <e32base.h>
#include <e32debug.h>
#include <e32property.h>
#include <f32file.h>
#include <w32std.h>

typedef int EGLint;
typedef unsigned int EGLBoolean, EGLenum;
typedef void *EGLDisplay, *EGLConfig, *EGLSurface, *EGLContext;
extern "C" {
EGLDisplay eglGetDisplay(int);
EGLBoolean eglInitialize(EGLDisplay, EGLint*, EGLint*);
EGLBoolean eglChooseConfig(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*);
EGLBoolean eglBindAPI(EGLenum);
EGLSurface eglCreateWindowSurface(EGLDisplay, EGLConfig, void*, const EGLint*);
EGLContext eglCreateContext(EGLDisplay, EGLConfig, EGLContext, const EGLint*);
EGLBoolean eglMakeCurrent(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
EGLBoolean eglSwapBuffers(EGLDisplay, EGLSurface);
EGLBoolean eglSwapInterval(EGLDisplay, EGLint);
EGLint eglGetError(void);
}
enum { EGL_NONE = 0x3038, EGL_SURFACE_TYPE = 0x3033, EGL_WINDOW_BIT = 4, EGL_RENDERABLE_TYPE = 0x3040,
       EGL_OPENGL_ES2_BIT = 4, EGL_DEPTH_SIZE = 0x3025, EGL_RED_SIZE = 0x3024, EGL_GREEN_SIZE = 0x3023,
       EGL_BLUE_SIZE = 0x3022, EGL_OPENGL_ES_API = 0x30A0, EGL_CONTEXT_CLIENT_VERSION = 0x3098 };

#include "glplay_dispatch.inc"

static RFs Fs;
static RFile Log;
static TBool LogOpen;

// one report line: RDebug and the result file
static void Say(const char* aFmt, TInt a = 0, TInt b = 0, TInt c = 0, TInt d = 0, TInt e = 0, TInt f = 0,
		TInt g = 0, TInt hh = 0)
	{
	TBuf8<256> line;
	TPtrC8 fmt((const TUint8*)aFmt);
	line.Format(fmt, a, b, c, d, e, f, g, hh);
	RDebug::Printf("GLPLAY: %S", &line);
	if (LogOpen)
		{
		line.Append('\n');
		Log.Write(line);
		Log.Flush();
		}
	}

struct THeader
	{
	TUint8 iMagic[8];
	TUint32 iHdr, iStage, iArena, iSetupBytes, iSetupCalls, iWarmBytes, iWarmCalls, iSegBytes, iSegCalls,
		iSegFrames, iWidth, iHeight, iRes0, iRes1;
	};

struct TPlay
	{
	TUint8* iStage;
	TUint8* iArena;
	TUint32 iStageSize, iArenaSize;
	EGLDisplay iDpy;
	EGLSurface iSurf;
	TInt iUnknown, iMismatch, iBad, iErrors, iSwaps;
	TInt iReport;			/* fps every iReport swaps (0: off) */
	TUint32 iMarkMs;
	TInt iMarkSwaps;
	};

// the bytes of the record at aP, or -1 when it does not lie whole before aEnd (streaming: read more first)
static TInt RecSize(const TUint8* aP, const TUint8* aEnd)
	{
	const TUint8* p = aP;
	if (p + 4 > aEnd)
		return -1;
	TUint32 w0 = *(const TUint32*)p;
	p += 4;
	TUint32 fn = w0 & 0xFFFF, nargs = (w0 >> 16) & 0xFF, flags = w0 >> 24;
	if (fn == 0xFFFF)
		return 4;
	if (fn == 0xFFFE)
		{
		if (p + 12 > aEnd)
			return -1;
		TUint32 len = ((const TUint32*)p)[2];
		TInt n = 4 + 12 + (TInt)((len + 3) & ~3u);
		return aP + n <= aEnd ? n : -1;
		}
	p += (flags & 1 ? 8 : 0) + 4 * nargs;
	if (p + 4 > aEnd)
		return -1;
	TUint32 npay = *(const TUint32*)p;
	p += 4;
	for (TUint32 j = 0; j < npay; j++)
		{
		if (p + 8 > aEnd)
			return -1;
		TUint32 n = ((const TUint32*)p)[1];
		p += 8 + ((n + 3) & ~3u);
		if (p > aEnd)
			return -1;
		}
	if (flags & 2)
		{
		if (p + 12 > aEnd)
			return -1;
		p += 12 + 4 * ((const TUint32*)p)[2];
		}
	return p <= aEnd ? p - aP : -1;
	}

// plays aCalls records from aP; returns the bytes used, or -1 on a malformed record
static TInt Play(TPlay& aPlay, const TUint8* aP, TUint32 aBytes, TUint32 aCalls)
	{
	const TUint8* p = aP;
	const TUint8* end = aP + aBytes;
	TUint32 a[32];
	for (TUint32 k = 0; k < aCalls; k++)
		{
		if (RecSize(p, end) < 0)
			break;			/* the rest is the next chunk's (streaming) */
		TUint32 w0 = *(const TUint32*)p;
		p += 4;
		TUint32 fn = w0 & 0xFFFF, nargs = (w0 >> 16) & 0xFF, flags = w0 >> 24;
		if (fn == 0xFFFF)
			{
			eglSwapBuffers(aPlay.iDpy, aPlay.iSurf);
			aPlay.iSwaps++;
			if (aPlay.iReport && aPlay.iSwaps - aPlay.iMarkSwaps >= aPlay.iReport)
				{
				TUint32 now = User::NTickCount(), ms = now - aPlay.iMarkMs;
				TInt n = aPlay.iSwaps - aPlay.iMarkSwaps, fps10 = ms ? (TInt)(n * 10000 / ms) : 0;
				Say("frames %d-%d: %d.%d fps (%d ms)", aPlay.iMarkSwaps, aPlay.iSwaps - 1, fps10 / 10, fps10 % 10, ms);
				aPlay.iMarkMs = now;
				aPlay.iMarkSwaps = aPlay.iSwaps;
				}
			continue;
			}
		if (fn == 0xFFFE)
			{
			const TUint32* h = (const TUint32*)p;
			TUint32 shader = h[0], len = h[2];
			const char* src = (const char*)(h + 3);
			TInt ilen = (TInt)len;
			glShaderSource(shader, 1, (void*)&src, (void*)&ilen);
			p += 12 + ((len + 3) & ~3u);
			continue;
			}
		TUint32 smask = 0, amask = 0;
		if (flags & 1)
			{
			smask = ((const TUint32*)p)[0];
			amask = ((const TUint32*)p)[1];
			p += 8;
			}
		if (nargs > 32)
			return -1;
		for (TUint32 i = 0; i < nargs; i++)
			{
			TUint32 v = ((const TUint32*)p)[i];
			if (smask & (1u << i))
				v = (TUint32)(aPlay.iStage + v);
			else if (amask & (1u << i))
				v = (TUint32)(aPlay.iArena + v);
			a[i] = v;
			}
		p += 4 * nargs;
		TUint32 npay = *(const TUint32*)p;
		p += 4;
		for (TUint32 j = 0; j < npay; j++)
			{
			TUint32 where = ((const TUint32*)p)[0], n = ((const TUint32*)p)[1];
			p += 8;
			TUint32 off = where & 0x7FFFFFFF;
			TBool arena = (where & 0x80000000) != 0;
			if (off + n <= (arena ? aPlay.iArenaSize : aPlay.iStageSize))
				Mem::Copy((arena ? aPlay.iArena : aPlay.iStage) + off, p, n);
			else
				aPlay.iBad++;
			p += (n + 3) & ~3u;
			}
		TBool known;
		TUint32 r = Dispatch(fn, a, nargs, known);
		if (!known)
			aPlay.iUnknown++;
		if (flags & 2)
			{
			const TUint32* e = (const TUint32*)p;
			TUint32 kind = e[0], off = e[1], count = e[2];
			const TUint32* want = e + 3;
			if (kind == 0)
				{
				if (count && r != want[0])
					aPlay.iMismatch++;
				}
			else if (off + 4 * count <= aPlay.iStageSize)
				{
				if (Mem::Compare((const TUint8*)(aPlay.iStage + off), 4 * count, (const TUint8*)want, 4 * count))
					aPlay.iMismatch++;
				}
			p += 12 + 4 * count;
			}
		if (p > end)
			return -1;
		}
	return p - aP;
	}

static TInt ReadAll(RFile& aFile, TInt aPos, TUint8* aTo, TInt aBytes)
	{
	TInt done = 0;
	while (done < aBytes)
		{
		TInt n = Min(aBytes - done, 4 << 20);
		TPtr8 d(aTo + done, n);
		TInt r = aFile.Read(aPos + done, d, n);
		if (r != KErrNone || d.Length() != n)
			return r ? r : KErrEof;
		done += n;
		}
	return KErrNone;
	}

// a local chunk of at least aBytes, committed
static TUint8* Area(RChunk& aChunk, TUint32 aBytes)
	{
	TInt size = (TInt)((aBytes + 0xFFFF) & ~0xFFFFu);
	if (size < 0x10000)
		size = 0x10000;
	if (aChunk.CreateLocal(size, size) != KErrNone)
		return NULL;
	return aChunk.Base();
	}

static TInt Run()
	{
	// the probe file: none, no run (the boot hook starts us at every boot)
	TFileName dir(_L("c:\\data\\glplay\\"));
	TFileName path(dir);
	path.Append(_L("probe.glp"));
	TEntry ent;
	if (Fs.Entry(path, ent) != KErrNone)
		{
		dir[0] = 'e';
		path[0] = 'e';
		if (Fs.Entry(path, ent) != KErrNone)
			return KErrNotFound;
		}
	TFileName res(dir);
	res.Append(_L("result.txt"));
	if (Log.Replace(Fs, res, EFileWrite) == KErrNone)
		LogOpen = ETrue;
	TInt loops = 5, rotate = 1;		/* "norotate": keep the current screen mode */
		{
		TFileName ap(dir);
		ap.Append(_L("args.txt"));
		RFile af;
		if (af.Open(Fs, ap, EFileRead) == KErrNone)
			{
			TBuf8<64> b;
			af.Read(b);
			af.Close();
			TInt at = b.Find(_L8("loops "));
			if (at >= 0)
				{
				TLex8 lx(b.Mid(at + 6));
				lx.Val(loops);
				}
			if (b.Find(_L8("norotate")) >= 0)
				rotate = 0;
			}
		}
	// the home screen first: the startup state (P&S 0x101F8766/0x41) reaches 110 (EIdle), then 5 s more
	TUint32 t0 = User::NTickCount();
	for (TInt i = 0; i < 600; i++)
		{
		TInt st = 0;
		if (RProperty::Get(TUid::Uid(0x101F8766), 0x41, st) == KErrNone && st == 110)
			break;
		User::After(500000);
		}
	User::After(5000000);
	Say("start: waited %d ms for the home screen; probe %d bytes, loops %d", User::NTickCount() - t0, ent.iSize, loops);

	RFile f;
	TInt r = f.Open(Fs, path, EFileRead | EFileShareReadersOnly);
	THeader h;
	TPckg<THeader> hp(h);
	if (r == KErrNone)
		r = f.Read(0, hp, sizeof(h));
	if (r != KErrNone || Mem::Compare(h.iMagic, 8, (const TUint8*)"GLPLAY01", 8) || h.iHdr != 64)
		{
		Say("bad probe file: %d", r);
		return KErrCorrupt;
		}
	RChunk cs, ca, cd;
	TBool stream = (h.iRes0 & 1) != 0;		/* a whole recording: read in chunks while it plays */
	const TUint32 KChunk = 48 << 20;
	TUint32 data = stream ? KChunk : h.iSetupBytes + h.iWarmBytes + h.iSegBytes;
	TPlay play;
	Mem::FillZ(&play, sizeof(play));
	play.iStage = Area(cs, h.iStage);
	play.iArena = Area(ca, h.iArena);
	TUint8* d = Area(cd, data);
	play.iStageSize = h.iStage;
	play.iArenaSize = h.iArena;
	if (!play.iStage || !play.iArena || !d)
		{
		Say("no memory: staging %d, arena %d, data %d bytes", h.iStage, h.iArena, data);
		return KErrNoMemory;
		}
	t0 = User::NTickCount();
	r = stream ? KErrNone : ReadAll(f, 64, d, data);
	if (!stream)
		f.Close();
	Say("loaded %d bytes in %d ms (%d): set-up %d calls, warm-up %d, timed %d calls in %d frames",
		data, User::NTickCount() - t0, r, h.iSetupCalls, h.iWarmCalls, h.iSegCalls, h.iSegFrames);
	if (r != KErrNone)
		return r;

	// a full-screen window with an EGL window surface and an OpenGL ES 2 context
	RWsSession ws;
	r = ws.Connect();
	if (r != KErrNone)
		{
		Say("ws %d", r);
		return r;
		}
	CWsScreenDevice* screen = new CWsScreenDevice(ws);
	screen->Construct();
	// the recording's orientation (re3 draws 640 x 360): the screen mode with that shape (WriteDeviceData)
	TInt oldMode = screen->CurrentScreenMode(), mode = oldMode;
	TBool wantWide = h.iWidth > h.iHeight;
	for (TInt m = 0; rotate && m < screen->NumScreenModes(); m++)
		{
		TPixelsAndRotation pr;
		screen->GetScreenModeSizeAndRotation(m, pr);
		if ((pr.iPixelSize.iWidth > pr.iPixelSize.iHeight) == wantWide)
			{
			mode = m;
			break;
			}
		}
	// the window server shows a window group only while its screen device's app screen mode is the screen's
	// mode: both are set (only the screen's mode: a black screen, 2026-11-28), the group is tied to the device
	TSize size = screen->SizeInPixels();
	if (mode != oldMode)
		{
		TPixelsAndRotation pr;
		screen->GetScreenModeSizeAndRotation(mode, pr);
		screen->SetAppScreenMode(mode);
		screen->SetScreenMode(mode);
		ws.Flush();
		User::After(300000);
		size = pr.iPixelSize;
		}
	RWindowGroup group(ws);
	group.Construct((TUint32)0x61706c67, screen);
	group.SetOrdinalPosition(0, 10);
	RWindow win(ws);
	win.Construct(group, 0x61706c68);
	win.SetExtent(TPoint(0, 0), size);
	win.Activate();
	ws.Flush();
	play.iDpy = eglGetDisplay(0);
	eglInitialize(play.iDpy, NULL, NULL);
	eglBindAPI(EGL_OPENGL_ES_API);
	const EGLint attrs[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 5, EGL_GREEN_SIZE, 6, EGL_BLUE_SIZE, 5, EGL_DEPTH_SIZE, 16, EGL_NONE };
	EGLConfig cfg = 0;
	EGLint ncfg = 0;
	eglChooseConfig(play.iDpy, attrs, &cfg, 1, &ncfg);
	play.iSurf = eglCreateWindowSurface(play.iDpy, cfg, &win, NULL);
	const EGLint cattrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	EGLContext ctx = eglCreateContext(play.iDpy, cfg, 0, cattrs);
	TBool cur = eglMakeCurrent(play.iDpy, play.iSurf, play.iSurf, ctx);
	Say("egl: screen %d x %d (mode %d, was %d), configs %d, surface %d, context %d, current %d", size.iWidth,
		size.iHeight, mode, oldMode, ncfg, play.iSurf != 0, ctx != 0, cur);
	if (!cur)
		return KErrGeneral;

	if (stream)
		{
		// the whole recording in order, read 48 MB at a time between records; fps every 60 frames
		play.iReport = 60;
		play.iMarkMs = t0 = User::NTickCount();
		TUint32 filled = 0, pos = 64, total = h.iSegBytes, done = 0;
		TBool eof = EFalse;
		while (done < total)
			{
			if (!eof && filled < KChunk)
				{
				TInt want = (TInt)Min(KChunk - filled, total - (pos - 64));
				TPtr8 dd(d + filled, want);
				if (want <= 0 || f.Read(pos, dd, want) != KErrNone || dd.Length() == 0)
					eof = ETrue;
				pos += dd.Length();
				filled += dd.Length();
				}
			TInt used = Play(play, d, filled, 0xFFFFFFFFu);
			if (used <= 0)
				{
				if (eof || filled == KChunk)
					{
					Say("stream: a record does not fit or the file ends early at byte %d", 64 + done);
					break;
					}
				continue;
				}
			Mem::Move(d, d + used, filled - used);
			filled -= used;
			done += used;
			}
		f.Close();
		TUint32 ms = User::NTickCount() - t0;
		TInt fps10 = ms ? (TInt)(play.iSwaps * 10000.0 / ms) : 0;
		Say("done: whole recording, %d frames in %d ms = %d.%d fps average; unknown calls %d, mismatched names %d, "
			"payloads out of range %d", play.iSwaps, ms, fps10 / 10, fps10 % 10, play.iUnknown, play.iMismatch,
			play.iBad);
		loops = 0;
		}
	const TUint8* setup = d;
	const TUint8* warm = d + h.iSetupBytes;
	const TUint8* seg = warm + h.iWarmBytes;
	t0 = User::NTickCount();
	TInt used = Play(play, setup, h.iSetupBytes, h.iSetupCalls);
	Say("set-up: %d ms (%d of %d bytes), unknown %d, mismatched names %d", User::NTickCount() - t0, used,
		h.iSetupBytes, play.iUnknown, play.iMismatch);
	t0 = User::NTickCount();
	used = Play(play, warm, h.iWarmBytes, h.iWarmCalls);
	Say("warm-up: %d ms (%d of %d bytes)", User::NTickCount() - t0, used, h.iWarmBytes);
	TInt best = 0;
	for (TInt l = 0; l < loops; l++)
		{
		TInt sw = play.iSwaps;
		t0 = User::NTickCount();
		used = Play(play, seg, h.iSegBytes, h.iSegCalls);
		TUint32 ms = User::NTickCount() - t0;
		TInt frames = play.iSwaps - sw;
		TInt fps10 = ms ? (TInt)(frames * 10000 / ms) : 0;
		best = Max(best, fps10);
		Say("loop %d: %d frames in %d ms = %d.%d fps, %d calls/frame (%d of %d bytes)", l, frames, ms,
			fps10 / 10, fps10 % 10, frames ? (TInt)(h.iSegCalls / frames) : 0, used, h.iSegBytes);
		if (used < 0)
			break;
		}
	Say("done: best %d.%d fps; unknown calls %d, mismatched names %d, payloads out of range %d", best / 10,
		best % 10, play.iUnknown, play.iMismatch, play.iBad);
	win.Close();
	if (mode != oldMode)
		{
		screen->SetAppScreenMode(oldMode);
		screen->SetScreenMode(oldMode);
		}
	group.Close();
	delete screen;
	ws.Close();
	return KErrNone;
	}

GLDEF_C TInt E32Main()
	{
	// one player: the boot hook runs twice per boot (HALSettings INITIALISE, then PERSIST)
	RMutex one;
	if (one.CreateGlobal(_L("glplay")) != KErrNone)
		return KErrAlreadyExists;
	CTrapCleanup* tc = CTrapCleanup::New();
	if (!tc || Fs.Connect() != KErrNone)
		return KErrGeneral;
	TInt r = Run();
	delete tc;
	if (LogOpen)
		Log.Close();
	Fs.Close();
	return r;
	}

# Black N-Gage UI on the emulated Nokia 701 Delight (2026-11-25/26)

Symptom: on `nokia-701-rm774-delight` (Delight v1.1 = the 808's Belle FP2 image in a 701 shell) the N-Gage
app's UI is black; taps do not redraw it. The same happens with the **original**
`ngage-installer-symbian3.sis` on a fresh boot, so it is not the posting changes of the N-Gage repo's
`perf/double-buffer-posting` branch. A real 701 (tester) shows the UI. On the N8 (Belle Refresh) it renders.

## Chain, every link seen at run time [V] (gdb dprintf, catches; window server and ALF read against the EPL source)

1. The N-Gage app starts; `akncapserver` switches screen 0 to **mode 1** (640x360, rotation 1) with
   `CWsScreenDevice::SetScreenMode(1)`.
2. The window server re-checks every window group's screen device. `wsini.ini` has `SIZE_MODE 1`
   (ESizeEnforcementPixelsAndRotation): a device is valid only if its app rotation and pixel size equal the
   current mode's (EwSrv `FUN_00460172` = `DWsScreenDevice::ScreenDeviceValidState`).
3. ALF's main window group (wgid 2, "ALF", thread `EwSrv::alfredserver`) holds `iPlainWindow`, the window
   whose background surface is ALF's EGL surface: the whole Belle UI. The group was built without an
   explicit device, so it uses the session's primary device (ALF's `CCoeEnv` device). Nobody moves that
   device to mode 1: every Avkon app moves its own (`SetScreenSizeAndRotation` from avkon's layout loader),
   ALF's `alfevents` thread moves *its* device (`SetAppScreenMode`, alfappservercore), and
   `CAlfAppUi::HandleResourceChangeL` ends with `// don't base call` (uiaccelerator source).
4. So the window gets `EFlagScreenDeviceInvalid` (flags `0x8012a011`), is hidden, and
   `CWindowElement::SetElementOpacity(0)` sets its element's global alpha to 0. ALF's freeze/thaw for the
   transition saves and restores that 0 (`alfcompositorrs` `FUN_7ea2b5d0` / `FUN_7ea2b494`).
5. gcebe and the host composite what they are given: the only layer, alpha 0. Correct per
   `docs/devices/nokia-n8-rm596/gce-layer-opacity.md` (global alpha always applies). Black.

Why the N8 survives: on Belle Refresh the same ALF surface is in the scene twice from boot (the window's
element at alpha 0 and a second element at z+1000, source alpha, alpha 255). FP2 has only the window element.

Ruled out [V]: the posting DLL and its mode property; ws32 ordinals 598/600 (same functions on N8, 701, 808);
our libEGL's presentation (Broadcom's khclient_vc4 presents through eglwindow.dll's
`RWindowBase::SetBackgroundSurface`, as ours); a stuck ALF thread; `SetScreenModeEnforcement` callers
(only `cameraapp.exe` and `BTMouse_Animation_client.dll` import it).

Confirmation from the other side [V]: the Camera app sets the enforcement off. After Camera ran (and died:
no camera here) the enforcement stayed 0, and the N-Gage UI was visible, though see the second bug below.

## Open: what a real FP2 phone does differently

By the above, a real FP2 phone should hide ALF's window on any landscape mode too, and it does not. The
candidates are the values that come from our board: the display controller (gcebe reports one resolution
360x640 with rotations 0xf, configuration rotation 0, and is never asked to rotate), HAL twips (9638x7370,
landscape-shaped for a portrait panel; wsini mode 0 says 2492x4422), or how the mode switch itself is made.
`src/n95apps/ngprobe` records these on the real phone (screen modes, enforcement, display controller, window
groups and owners, mode/focus timeline, screen captures). On qembian its captures are black because
`CopyScreenToBitmap` composes into an off-screen target, which gcebe does not implement.

### What ngprobe shows on qembian (report 4, 2026-11-26) [V]

- `wsini.ini` (Delight ROM): `SIZE_MODE 1`, `VIRTUALROTATION`, mode 1 360x640 rot 0, mode 2 640x360 rot 90.
- Scene (wserv debug queries): one surface window, group 2 "ALF", background extent 360x640; its element
  flags go `0x0 -> 0x1` (TAttributes::EConcealed) at the switch to mode 1: the window server conceals it.
- Canaries at the front: portrait A/B/C fully visible; landscape (enforcement 1) A (no explicit device, ALF's
  case) and B (explicit device, never moved) not visible, C (device moved) fully visible.
So the real phone's report decides it: canaries A/B visible there = enforcement effectively off (compare
`wsini.ini`, mode list, enforcement); A/B hidden but ALF's flags stay 0 = ALF's group is set up differently
(compare the scene); ALF window not in the scene at all = a different composition route.

### What ngprobe shows on a real Nokia 603 (2026-11-26) [V]

Tester's phone: RM-779, stock Belle FP2 113.010.1506, RomPatcher+ (44 patches in `C:\patches`, none touching
wserv/ALF by name). Started from the app menu. The N-Gage UI was visible: the captures at 45 s and 80 s are
96% non-black and show the N-Gage home view.

These match qembian: the same `wsini.ini` (`SIZE_MODE 1`, `VIRTUALROTATION`, the same two modes), screen modes,
enforcement 1 throughout, the same mode switch at N-Gage start (mode 1, 640x360, rotation 1), the same
window groups (ALF wgid 2, priority -1000).

**The mechanism is the same.** In landscape, canaries A and B (devices never moved) are hidden on the real
phone too: A 0x0, B 0x0, C 0x5 at 30 s and 70 s. The window server conceals ALF's main window there as well.

**The difference: the real phone's scene has no surface window at all.** `surface windows 0` from
start to end, in portrait and in landscape. On qembian, ALF's `iPlainWindow` (group 2) has a background
surface (360x640) from boot. So on the real phone ALF's content never goes through a window background
surface, and hiding that window costs nothing. On qembian, ALF presents through the window background surface,
so concealing that window blanks the UI. The question is no longer the enforcement. It is why ALF's output is
a window background surface on qembian and not on the phone. Candidates: our EGL/eglwindow presentation path,
or a capability or config ALF reads to choose its composition route.

Board values that also differ (they are ours to fix, whatever the cause):

| | real 603 | qembian 701-delight |
|---|---|---|
| HAL screens | 1 | 2 (probe sees a screen 1) |
| HAL DisplayMode / NumModes | 0 / 1 | 1 / 2 |
| HAL BitsPerPixel / OffsetBetweenLines | 24 / 0 | 32 / 1440 |
| HAL twips | 2449x4354 | 9638x7370 |
| MDisplayControl resolution flags | 0x1 (rotation 0 only) | 0xf |
| MDisplayControl twips | 2449x4354 | 9638x7370 |

## Cause and fix (2026-11-26) [V]

ALF's VG renderer (`huirenderpluginvg.dll`, FP2 build, `CHuiVg10RenderSurface::CreateSurface`, FUN_7e966ec0 at
load address 0x7e960000) chooses the native window it gives `eglCreateWindowSurface`:

```
if (RProcess().SecureId() == 0x10003b20 /* EwSrv */ &&
    strstr(eglQueryString(dpy, EGL_EXTENSIONS), "EGL_NOK_window_type_eglwindowbase")) {
    REglStandAloneWindow (eglwindow.dll ord 13 ctor, ord 12 Construct) with screen number, size in twips and
    size for EGL taken from the RWindow, observer = alfdecoderserverclient ord 101 object + 0x1c
    -> native window = that REglStandAloneWindow
} else native window = the RWindow (iPlainWindow)
```

eglwindow.dll tells the two apart by word 1 (-1 = REglWindowBase). For an `REglStandAloneWindow`,
`SetBackgroundSurface` stores the configuration and calls the observer. ALF's compositor then puts the surface
into the scene itself, not as a window background, which is the real phone's `surface windows 0`. The
real FP2-line EGL lists the extension (`build/evidence/eglprobe/n8-delight-real-1.txt`). Our profiles did not
(H-egl-extensions: only extensions we implement), so ALF passed the RWindow. Our guest glue (src/khr/eglos.cpp)
then made the surface that window's background, and the window server concealed it on the landscape switch.

Fix: our glue already implements the extension (REglWindowBase windows: `EglWindowOf`, the vtable's
`SetBackgroundSurface`). So the 701 and 808 profiles now list `EGL_NOK_window_type_eglwindowbase`
(`[gl.identity] egl_extensions`). Nothing else changes: the size-mode enforcement and the concealing of ALF's
window stay as on the phone.

Checked on qembian (701 Delight, own session, ngprobe report 7): from boot `surface windows 0`, as on the 603.
Canaries: A/B hidden and C visible in landscape, as on the 603. The N-Gage UI is visible in landscape. Regression
test: `tests/egl_windowbase_test.py`.

Board values, aligned afterwards (2026-11-26, ngprobe report 9 on qembian) [V]:
- twips: profile `[board.display] twips = [2449, 4354]` -> board config `lcd.twips_w/_h` -> our LCD HAL (baseport
  patch 0029) -> HAL and the display control now report 2449x4354, as the 603.
- display control rotation flags: profile `[composition] rotations = 0x1` -> gcebe reports 0x1 (and refuses other
  rotations), as the 603. Nothing asks the backend to rotate either way; landscape stays the window server's
  virtual rotation. N-Gage landscape unchanged. 3 of 3 later boots reached idle (one earlier boot stalled at
  UI phase 100 with the same ROM: intermittent, not this value).
- screen count 2: a constant in the firmware's own hal.dll (EDisplayNumberOfScreens = 2, no function behind it; read at
  hal.dll's value table) in every Symbian^3 / Belle firmware we have: stock 701 113.010.1506, 701 Delight, stock 808
  113.010.1508 and 112.020.0311, N8 025.007 / 111.040 / Delight, E6 111.140. So a real 701 reports 2 as well; the 603
  (RM-779, its own hal.dll, not in our store) says 1 [V: ngprobe], [I] that it lacks TV-out. Unchanged: it is the
  701 firmware's value. (Corrected 2026-11-26: an earlier version said the 2 came from the 808 image and a stock 701
  would say 1; the stock 701 hal.dll says 2.)
- HAL DisplayMode 1 / NumModes 2 / 32 bpp / stride 1440 vs the 603's 0 / 1 / 24 / 0: the 603's display HAL exposes
  no frame buffer (VideoCore composes); ours is a frame buffer that gcebe writes the composed screen into and
  that the pointer and screen drivers read (H-gcebe). A board design difference, kept.
Tests: tests/board_display_values_test.py.

## Second bug: landscape composition

With the screen in mode 1 and ALF's window visible, the picture is upside down and squeezed into the top half
of the panel (home screen after Camera, N-Gage UI under the probe's note). gcebe/host place landscape layers
(`rot 3`, `dst -280,0-360,360`) wrongly on the portrait panel. Independent of the hidden-window chain. With the fix above, ALF's surface no longer goes through the window,
and the N-Gage UI fills the panel turned by 90 degrees (landscape content on the portrait panel, title at the
right edge). Whether that turn has the real phone's direction is not checked yet.

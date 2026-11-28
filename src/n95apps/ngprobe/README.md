# ngprobe: what a real Symbian^3 phone does when the N-Gage app starts

Why: on the emulated Nokia 701 Delight the N-Gage app's UI is black (docs/research/ngage-701-black-ui.md). The app switches the screen to landscape; the window server then hides ALF's
main window (its screen device stays in portrait, `wsini.ini` SIZE_MODE 1), so the whole Belle UI layer goes
to alpha 0. A real 701 shows the UI, so something on the phone differs: the screen mode, the size-mode
enforcement, the display controller's resolutions/rotations, or which window groups exist. This probe
records exactly that on the real phone, for comparison with qembian.

## What it records (one text file, plus four screen captures)

- phone identity: `sw.txt`, `model.txt`, `langsw.txt`, `customersw.txt`, HAL display values;
- per screen: every screen mode (size, twips, rotation, display mode, allowed rotations), the current mode,
  the size-mode enforcement, the default size and rotation;
- the display controller (`MDisplayControl`): resolutions with their rotation flags, the configuration;
- the window group list (id, priority, name, owner thread) at start, on every change, with N-Gage up, at end;
- a timeline sampled every 100 ms: screen mode / size / rotation / enforcement changes, focus changes, the
  window-server events of the probe's own (portrait, never updated) window group, thread deaths;
- `wsini.ini` (Z: and C:) as the window server reads it (`SIZE_MODE`, the modes, `VIRTUALROTATION`), and the
  RomPatcher+ folders `C:\patches`, `E:\patches` (names; which patch is applied is not visible);
- the window server's own composition scene (`RWsSession::DebugInfo`, W32Debug.H classes 0x01..0x04, no
  capability): every window with a surface, its window group (ALF's main window among them), the background
  element's `TSurfaceConfiguration` (surface id, viewport, orientation, extent) and flags, placed elements;
  at start, on every change, at each capture;
- the mechanism itself, with **canaries**: three 2x2 black windows in window groups made like ALF's main
  group could be (A: no explicit device, the session's primary device never moved = ALF's case; B: an
  explicit device never moved; C: a device moved to every new mode = the control), raised to the front
  for 1.2 s at 3 s (portrait, before N-Gage), 12, 30 and 70 s. Their visibility events say whether the
  window server hides a window whose device does not match the current mode. On qembian A and B are hidden
  in landscape (the black UI); if they stay visible on the real phone, the size-mode enforcement differs and
  the scene/mode values say why; if they are hidden there too, ALF's group differs and the scene shows how;
- it starts the N-Gage app itself at 5 s and captures the screen at 4, 20, 45 and 80 s (BMP files; the text
  says how much of each capture is non-black, so the text alone is enough).

Needs ReadDeviceData (screen capture); the SIS is unsigned, so the phone needs an install server that takes
unsigned packages (a phone that installed the unsigned N-Gage app has one).

Works on any Belle FP2 phone with this screen (701, 700, 603: 360x640); a stock firmware with RomPatcher+
is fine (the report records the firmware and the patch list).

## Crash safety

Nothing in the probe can end the run early. The work runs in a worker thread (own heap); the main thread
supervises it. Every piece of work is a *section*: a leave in one is trapped and logged (`section X left
with N`). If the worker panics, or one section runs longer than 15 s (a hung server call), the supervisor
writes `supervisor: worker panicked CAT N in section X` / `worker hung in section X` to the same file,
switches that section off and starts a new worker, which carries on with the schedule (launch, captures and
canary times are kept). Output lines are built in a buffer that makes room before every append, so no
descriptor can overflow. `NGPROBE_CFLAGS=-DNGPROBE_FAULT build.sh` builds a test variant that hangs in the
launch and panics in the scene section; on qembian it recovers from both and runs to the end (2026-11-26).

The canary verdict also lists the window groups in front of the canaries: a screensaver or popup there
covers them, and then "never visible" says nothing (seen on qembian with the screensaver clock up).

## For the person with the phone

1. Install `ngprobe.sis` (from the PC or a file manager).
2. Make sure the N-Gage app is installed and opens normally.
3. Hold the phone **upright (portrait)**, open the menu and start **ngprobe**.
4. Do nothing for 5 seconds: the probe opens the N-Gage app by itself. Then use the N-Gage app normally for
   about a minute and a half (open a menu or two, let it settle). Don't press the power key. A tiny black
   square may blink in a screen corner a few times: that is the probe's test window.
5. When the note "ngprobe: done, send this file" appears (about 100 s after start), press OK.
6. Send the folder `E:\ngprobe\` (or `C:\data\ngprobe\` if there is no memory card): `1.txt` and
   `1-4s.bmp`, `1-20s.bmp`, `1-45s.bmp`, `1-80s.bmp`. Each run makes a new number; nothing is overwritten.

## Build

`src/n95apps/ngprobe/build.sh` -> `build/n95apps/ngprobe.exe`, `build/n95apps/ngprobe.sis` (GCC 14, the
SDK's eexe.lib, Symbian^3 ws32 for `GetInterface`). Tested end to end on the emulated 701 Delight (there the captures are black: gcebe does not do the
off-screen composition `CopyScreenToBitmap` uses; a real phone captures the screen).

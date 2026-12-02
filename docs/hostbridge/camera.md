# Host-bridge service `camera` (H-camera-hostbridge)

The 808's camera app takes its viewfinder and photos from Linux: libcamera on the Pixel 3a (camss, imx363 back /
imx355 front), a test pattern or a picture file in QEMU sessions. Task `pixel-camera` (objective `pixel-phone`,
docs/hosted-eka2/phone-services.md row "camera").

## The 808's camera path (Phase 1, static + QEMU trace)

```
cameraapp.exe (Qt/QML UI, 713 KB)
  └ cxengine.dll (CxeEngine: CxeCameraDeviceControlSymbian, CxeViewfinderControlSymbian, CxeStillCaptureControl...)
      ├ ECam.dll  CCamera::New2L ──► ECamPluginSupport.dll: ECom interface 0x1020707F, resolver 0x10009D92, "*"
      │                                └► cameraplugin.dll impl 0x101F87DC (CCameraPluginImp)   ◄── THE SEAM
      │                                      client of camservercore.exe (RMsgQueue + shared chunks + events)
      │                                        └ camctrlcommon / camctrlgeneral / rcam / camldd.ldd / dcam*: VideoCore ISP (out of scope)
      └ ECam extension wrappers ECamAdvSettings, ECamSnapshot, ECamHistogram, ecamusageorientation, ecamtracking,
        ecamroi: each NewL asks CCamera::CustomInterface(uid) (original: camext.dll's container)
```

Recovered (isolated): `src/recovered/cameraplugin` (whole, 365 rows), `src/recovered/ecampluginsupport` (whole),
`src/recovered/camext` (slice: the CustomInterface container), `src/recovered/ecamadvsettings` (slice: the extension
interfaces' vtables, declared in `src/recovered/_shared/inc/ecam/ecamintf.h`), base classes in
`src/recovered/_shared/inc/ecam/ecamplugin.h`.

Facts the replacement is built on [V unless marked]:
- **Viewfinder:** the app uses `StartViewFinderDirectL(ws, screen device, window, rect)` with rect 0,0-640,360 (the
  landscape screen) [V QEMU log]. The original's CNGAViewFinder takes a GCE surface id from the camera server,
  `RWsSession::RegisterSurface` + `RWindowBase::SetBackgroundSurface`; frames go into the surface on the VideoCore side;
  no per-frame callback (src/recovered/cameraplugin/README.md). Bitmap viewfinder (`StartViewFinderBitmapsL`) exists
  but the app does not use it.
- **Still capture:** `PrepareImageCaptureL(EFormatExif (0x20), size 0)` then `CaptureImage`; the original never
  encodes: camservercore delivers a ready JPEG/Exif in a shared chunk, and the plug-in hands it on as
  `ImageBufferReady(MCameraBuffer&, err)` (DataL = the file bytes). So **our side must produce the JPEG** (the host
  does). cxengine writes the buffer to `E:\DCIM\100NOKIA\YYYY-MM-DD-NNNN.jpg` and the harvester puts it in Photos [V].
- **Extension interfaces:** at start-up cxengine asks 0x20031E14 (usage orientation), 0x20031E09 (tracking),
  0x2002EA1A (use-case hint), 0x1020E76D (advanced settings; its wrapper then asks 0x102737D6, 0x102825FA,
  0x10283221, 0x2003E147), 0x2003A663 (ROI), 0x102737A9 (histogram), 0x1020E76E (image processing), 0x102737AB
  (snapshot), 0x2001E2AE (UI orientation override) [V log, order = cxengine @0x1503e]. **Only advanced settings is
  required:** cxengine calls `CCameraAdvancedSettings::SupportedFlashModes()` (and stabilisation, exposure, ISO) on
  the wrapper pointer without a NULL check [V: KERN-EXEC 3 at cxengine 0x1609a with every uid NULL]. The rest are
  NULL-checked; NULL loses histogram, face tracking, ROI, orientation hints, post-capture snapshot.
- **Video:** `PrepareVideoCaptureL` / MMF camcorder: not used by the still mode; not done.

## Why the camera app died with KERN-EXEC 3 at boot (firmware plug-in, QEMU)

cameraapp.exe is pre-started at boot (cameraapp_launcher). Its CCamera loads the firmware's cameraplugin, which starts
camservercore.exe; that server finds no camera hardware (no camldd/VideoCore) and is **Killed -19** (KErrUnknown) at
~60 s. The engine's image-quality list (cxengine ord167: qualities derived from the camera's supported image sizes)
is therefore empty, and the app's QAbstractListModel for image quality, `handleImageQualityChanged(QVariant)`
(cameraapp 0x15c00), clamps the index to 0 and reads `list.at(0)->+0x18` of the empty QList: NULL+0x18, KERN-EXEC 3
in thread `______` (FAR 0x18, PC cameraapp+0xdc2a) [V: crash site and code; the empty list as the reason
[inferred]: a camera with sizes (ours) does not crash there]. With our plug-in but every CustomInterface NULL it
died differently (NULL advanced-settings wrapper, above); with advanced settings answered it runs.

## Seam and why

Our own `cameraplugin.dll` with the original's name, dll uid 0x101F87DB and ECom identity (0x101F87DC camera,
0x101F87DD info), derived from ECamPluginSupport's CCameraPlugin as the original, in ROFS3 shadowing the XIP
original (the firmware's ECom registration kept), over the host bridge. Alternatives rejected: under camservercore
(camctrl*/rcam/camldd: the VideoCore use-case protocol, ~100 KB of ISP clients, out of scope by the owner's rule);
replacing cxengine (Qt, out of scope and not 1-to-1). The plug-in is the narrowest interface everything above uses
unchanged (cxengine, the extension wrappers, Qt Mobility's ecam engine).

## Transport decision: message mode now, the ring later

Payload limit 8192 bytes, no shared-memory ring yet (task `hostbridge-pcm-ring`). The viewfinder is a 320x240 RGB565
surface (153,600 bytes = 19 requests per frame) scaled to the screen by the compositor (gcebe/host GPU); the host
paces it (VF_FRAME offset 0 is answered when a newer frame exists). Measured in QEMU: **15 fps = the asked rate**
(300 frames in 19.8 s) [V]. A 2592x1944 JPEG still (~126 KB) is 16 requests. So this task does **not** need the
ring; a 640x480 viewfinder (600 KB/frame) at 30 fps or video recording will (switch: `VF_SIZES` in the service,
`PickVfSize` in the plug-in).

## Protocol

Authoritative: the docstring of `tools/hostbridge/services/camera.py`; guest side `src/adaptation/hbcamera/inc/hbcameramap.h`.

| op | name | in | out / status |
|---|---|---|---|
| 1 | INFO | u32 index | u32 count, facing (0 back, 1 front), mount degrees, nstill + (w,h)*, nvf + (w,h)*; no camera: KErrNotFound with the count |
| 2 | RESERVE | u32 index | KErrNone / KErrNotFound / KErrInUse (another channel) / KErrHardwareNotAvailable |
| 3 | RELEASE | - | KErrNone (also when the channel closes) |
| 4 | VF_START | u32 w, h, format (1 XRGB8888, 2 RGB565), fps | u32 w, h, stride, format; KErrNotReady without RESERVE |
| 5 | VF_STOP | - | KErrNone; a waiting VF_FRAME completes KErrCancel |
| 6 | VF_FRAME | u32 after, offset | u32 seq, total, offset, 0 + <= 8176 bytes; offset 0 waits for seq > after |
| 7 | CAPTURE | u32 w, h, format (1 JPEG, 2 XRGB8888), quality | u32 total, w, h; JPEG without an encoder: KErrNotSupported |
| 8 | CAPTURE_READ | u32 offset | <= 8192 bytes of the still |
| 9 | SET | u32 key, i32 value | KErrNone (zoom, digital zoom, flash, exposure, WB, brightness, contrast, JPEG quality: logged) |

## As built (2026-12-01)

| piece | where |
|---|---|
| plug-in | `src/adaptation/hbcamera` (`build.sh`, Symbian^3 SDK + GCC 14; import libraries for ECamPluginSupport and surfaceupdateclient from `imports/*.def`) |
| advanced settings | `inc/hbadvsettings.h`: uids 0x1020E76D/0x102737D6/0x102825FA/0x2003E147 on one object; plausible values (AF single/continuous, ISO 100..800, EV -2..+2 by 1/2, digital zoom 1..4x, flash none/auto/forced); setters answer with their ECam setting event, AF answers "optimal focus" at once |
| service | `tools/hostbridge/services/camera.py` (fake: pattern / `image`, real: `cam --list` + GStreamer `libcamerasrc`) |
| profile | `models/nokia-808-rm807/model.toml`: `[[rom.rofs_add]] sys/bin/cameraplugin.dll` (hack H-camera-hostbridge), in `[rom] omit_patches`; ROM variants `camera-hostbridge` (QEMU) and `pixel` |
| sydb | `sydb camera [show \| image PATH \| pattern \| cameras N \| fail-reserve ERR \| reset]` (<session>/camera.json; `backend` by hand: `{"backend": "libcamera"}` before the first camera channel) |
| tests | `tests/hostbridge_camera_test.py` (protocol header compiled on the host, service fake mode, built DLL, profile, regression tests of the shared-buffer bug and of the no-camera crash, the real branch's soft failures with a stand-in `cam`/`gst-inspect`, install.sh's packages) |

Guest flow: Reserve -> RESERVE (async, HandleEvent ReserveComplete); PowerOn -> PowerOnComplete at once;
StartViewFinderDirectL -> RSurfaceManager surface (RGB565, host VF size nearest the rect), RegisterSurface +
SetBackgroundSurface(surface), VF_START, then VF_FRAME chunks copied into the surface, `RSurfaceUpdateSession::
SubmitUpdate` per frame; CaptureImage -> CAPTURE + CAPTURE_READ into an HBufC8 -> ImageBufferReady (v1 clients:
ImageReady). Daemon down: requests complete KErrNotReady at once (hostbridge.ldd); a frame failure retries every
500 ms and, once the daemon is back, reserves and restarts the viewfinder itself.

**QEMU acceptance (2026-12-01, session build/sydb-cam, ROM hybrid-camera-hostbridge.img)** [V]: the camera app
starts (no KERN-EXEC), the viewfinder shows the test pattern at 15 fps, the camera key takes a 2592x1944 JPEG
(126 KB) that lands as `E:\DCIM\100NOKIA\2026-12-01-0001.jpg` and in Photos; daemon stopped: the photo fails
-18 at once, the app releases the camera and shows its "error opening Camera" screen (no hang); relaunched with the
daemon back: viewfinder and photo work again. Evidence (screenshots, the photo): build/evidence/pixel-camera/.

Bug fixed on the way: the capture used the viewfinder's receive buffer; a frame chunk landing between CAPTURE and
CAPTURE_READ overwrote it and the photo failed KErrCorrupt (-20). Each request kind has its own buffer now
(regression test `test_capture_during_viewfinder_own_buffers`).

## No camera on the host (task pixel-camera-device, 2026-12-01)

The 808's camera app assumes a camera exists. On the Pixel (2026-12-01, `pixel` variant without our plug-in) the
original camservercore died -19 and cameraapp.exe died KERN-EXEC 3 twice. With our plug-in and **no camera on the host**
it died the same way [V QEMU, `sydb camera cameras 0`, ROM hybrid-camera-hostbridge.img before this fix: PC
cameraapp+0xdc2a, FAR 0x18, the empty image-quality list]: camera 0's construction left KErrNotSupported (the original's
bad-index answer) and the app went on with no sizes. With the daemon not up yet when the pre-started app constructs its
CCamera, camera 0 got zero sizes: the same list, the same crash [inferred: same code path; not run before the fix].

Fix (hbcameramap.h `FallbackInfo`, `ConstructChoice`, `ReportedCameras`; hbcamera.cpp):
- camera 0 always constructs: host answer with sizes = the host's info; no camera (`KErrNotFound`) or no daemon
  (`KErrNotReady`) = the fallback sizes (the service's own STILL_SIZES / VF_SIZES, so nothing changes when the host
  appears). Other indexes still leave KErrNotSupported when the host does not have them.
- the info plug-in (`CamerasAvailable`) reports the host's count, at least 1.
- `Reserve` on a camera built without the host asks INFO again: the host has it now = normal reserve (the daemon came
  up late, the packages were installed, `sydb camera reset`); still none = `ReserveComplete(KErrHardwareNotAvailable)`.
  The app then shows its own "error opening Camera, try again or restart the phone" screen (warning sign) [V].
- frame errors are logged once per error code (the host camera may stay broken: the plug-in retries every 500 ms).

Service side (camera.py): the real branch fails soft. `probe_libcamera` checks `cam`, `gst-launch-1.0`,
`gst-inspect-1.0` and the GStreamer elements (libcamerasrc, videoconvert, videoscale, videorate, fdsink), then
`cam --list`; anything missing or no camera = count 0 and one log line naming what is missing and its package
(`camera: libcamera not usable: missing cam (libcamera-tools), ...`). The probe runs in a thread (the daemon is single
threaded: its other services go on), INFO waits for it at most 15 s. The pipeline's stderr goes into the log
(`camera: gst: ...`); a pipeline that exits makes VF_FRAME answer KErrHardwareNotAvailable (logged once) instead of a
viewfinder that waits for ever. `backend` in `<socket dir>/camera.json` or `$HOSTBRIDGE_CAMERA_BACKEND` (`fake`,
`libcamera`, `none`) overrides the mode's choice: `libcamera` in a QEMU session = the no-camera path on a PC,
`fake` on the Pixel = the test pattern (checks the guest path without libcamera).

**QEMU checks (2026-12-01, session build/sydb-campix, ROM hybrid-pixel.img = variant `pixel` with the camera)** [V]:
1. `{"cameras": 0}`: the pre-started app constructs camera 0 with the fallback sizes (no crash); opening Camera shows
   the error screen (Reserve -44 three times, then the app stops trying); `sydb camera reset`, Idle to the front,
   camera key again: `Reserve: the host has camera 0 now`, viewfinder (test pattern), a 2592x1944 photo (128 KB).
2. `{"backend": "libcamera"}` on the PC (no cam/GStreamer): hostbridge.log `libcamera not usable: missing cam
   (libcamera-tools), gst-inspect-1.0 (gstreamer-tools), gst-launch-1.0 (gstreamer-tools)`; the app shows the error
   screen.
3. daemon stopped before boot (`sydb hostbridge stop`), started after the app's construction (`INFO -18`): opening
   Camera reserves and shows the viewfinder.
Evidence: build/evidence/pixel-camera-device/ (logs per case, screenshots; s0-before-fix-serial.log = the crash).

## Pixel

Run on the Pixel 2026-12-01 (bug camera-pkgs-never-installed, below). In the `pixel` variant since task pixel-camera-device (models/nokia-808-rm807/
model.toml `[rom.variants.pixel] restore_patches`), so a bundle built with `--host google-sargo` has it.

Packages: `tools/hosted/pixel/host-packages.sh` adds `libcamera-tools` (`cam`), `libcamera-gstreamer` (libcamerasrc),
`gstreamer-tools` (gst-launch-1.0, gst-inspect-1.0), `gst-plugins-base` (videoconvert, videoscale, videorate) and
`py3-pillow` (JPEG; ffmpeg is the fallback) with `apk add` when one is missing (CAMERA_PKGS=0: not; a failure is not
fatal) [verified: the names on pmOS edge, Pixel 2026-12-01]. install.sh and **every deploy.sh run** call it. Bug
camera-pkgs-never-installed (Pixel 2026-12-01): the list was only in install.sh, which deploy.sh never runs, so the
Pixel had none of them; hostbridge.log said `camera: libcamera not usable: missing cam (libcamera-tools),
gst-inspect-1.0 (gstreamer-tools), gst-launch-1.0 (gstreamer-tools): no cameras` and the 808 showed "There's a problem
with opening Camera" (Reserve -44). The service probes once per daemon start: after installing by hand, restart the
phone. The names are also in camera.py (`LIBCAMERA_TOOLS`, `LIBCAMERA_ELEMENTS`: the log names the package of what is
missing) and tests keep both lists in step (tests/hostbridge_camera_test.py, tests/pixel_host_packages_test.py).

On the Pixel [verified 2026-12-01, build/evidence/pixel-camera-wifi/ (not committed)]: `sudo cam --list` = "1: Internal
back camera (/base/soc@0/cci@ac4a000/i2c-bus@0/camera@1a)", "2: Internal front camera (.../i2c-bus@1/camera@1a)"
(simple pipeline, soft ISP, imx363 / imx355; as user: /dev/media0 Permission denied, the daemon runs as root); the
808's Camera app reserves camera 0, the viewfinder runs 320x240 from libcamerasrc (the rear camera saw the desk: sensor
noise on screen, the same as gst-launch directly), and a photo (camera key or a held shutter tap) gives a 2592x1944 JPEG
of ~0.5 MB and the thumbnail. The service's own path with the front camera (camtest: LibcameraSource index 1) gave 30
frames in 2.4 s at 320x240 and a correct 1280x960 JPEG of the room. libcamera prints `imx355: Unable to get rectangle
... Not a tty` and `No static properties available for 'imx363'`: harmless, frames come.
- [doubt] A photo is the newest 320x240 viewfinder frame scaled up to the still size (soft, not 12 MP detail); a
  real still pipeline at the sensor size (stop the viewfinder, one capture, restart) is not done.
- The app's video mode (the photo/video switch at the bottom right) shows the error screen: the camcorder's MMF
  controller asks `CCamera::NewDuplicateL` (HBCAM: "duplicate not supported"); the app comes back in photo mode at
  its next start. Video recording is not done (below).

What pmOS has for sargo (web, 2026-12-01; the pmOS wiki itself refused automated reads): front and rear cameras work
in pmOS through libcamera's simple pipeline with the software ISP (imx355 front, imx363 rear; tuning files for both in
libcamera's simple IPA, backported in pmOS's libcamera) [inferred: postmarketOS v24.12 release notes and pmaports MRs
5709/5710, Debian wiki InstallingDebianOn/Google/Pixel3a]; the rear camera has no autofocus (no VCM driver; sdm670-mainline
issue 2) [inferred]; pmOS ships a `device-google-sargo-*-camera` subpackage per UI [inferred: package listing seen in
search results only]. So `cam --list` should list two cameras; the soft ISP runs on the CPU, which costs frames
[doubt: whether 320x240 BGRx at 15 fps keeps up next to the 808; libcamerasrc negotiates the sensor mode itself].

Run on the Pixel: run.sh starts the daemon as root (qembian.service) [inferred: /dev/media*, /dev/video* need root or
the video group]; nothing else may hold the camera (Phosh's camera app, a PipeWire client) [doubt: whether WirePlumber's
libcamera monitor keeps a camera acquired while Phosh is stopped by `qembian-mode symbian`].

## Open doubts

- [inferred] The original's KERN-EXEC 3 comes from the empty image-quality list (camservercore dead -> no sizes); the
  list contents were not dumped.
- [inferred] Sending the ECam setting events from every advanced-settings setter is what the plug-in owes; cxengine's
  waits on them were not read (no hang seen).
- [doubt] AdvancedSettings5 (0x2003E147, ords 432..434): what the value is (exposure path); we keep and return it.
- [doubt] Snapshot (0x102737AB) is NULL: the post-capture view shows the saved file instead of a snapshot; whether
  the app's post-capture preview setting needs it was not checked.
- [doubt] The info plug-in answers the host's camera count (2 in QEMU); the front camera (index 1) was not tried in
  the app.
- [verified: Pixel 2026-12-01, section "Pixel"] Real mode (libcamera via GStreamer) works; a still is the newest
  viewfinder frame scaled up, not a full-resolution capture.
- [verified: Pixel 2026-12-01] The pmOS package names and the sargo soft-ISP tuning (imx363.yaml / imx355.yaml);
  `cam --list` on libcamera 0.8.0 has the "N: name (id)" lines `parse_cam_list` reads.
- [doubt] The soft ISP gave ~12.5 fps at 320x240 (15 asked) with the 808 idle (front camera, camtest); next to a busy
  808 it was not measured.
- [doubt] Whether WirePlumber (or another libcamera client) holds a camera while the 808 runs (RESERVE then works but
  libcamerasrc fails: `camera: gst:` lines).
- [inferred] KErrHardwareNotAvailable from Reserve is what makes the app show its error screen: seen for -44 (and -18
  from a failed capture earlier); other codes were not tried.
- [inferred] The daemon-down-at-construction crash before the fix (zero sizes) follows from the same empty list; only
  the no-camera case was run before the fix.
- [doubt] Video recording (camcorder: MMF controller + PrepareVideoCaptureL) not done; the app's video mode will fail.

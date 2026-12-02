# Host-bridge service `sensors` (proposal, task pixel-sensors, 2026-12-01)

Status: built 2026-12-01 ("As built" at the end; variant pixel / sensors-hostbridge). Contract source: src/recovered/prxssy/README.md (SSY plug-in API + one complete SSY). Build task:
`pixel-sensors-build`. Tags: [V] verified, [I] inferred.

## Seam: our SSY plug-ins over the host bridge (a), not the original SSYs over our drivers (b)

The 808's hardware SSYs sit on four different lower edges [V: imports.json]: accssy on accelerometer.ldd (our stand-in,
QEMU syborg-sensor), magnetometer_ssy on magnetometerldd.ldd (Nokia PDD), prxssy on diproldd/dipropdd (PDD needs
egpio, i2c0, PowerResourceManager) plus an ISI PMM record, alsssy and diprossy on ISI messages to the modem side.
Keeping them (b) means four emulations: the accelerometer stand-in (exists), a dipro LDD stand-in + the PMM record 0x18b
in every modem path, a magnetometer LDD stand-in, and the ALS/dipro ISI messages in the fake modem's reply tables *and*
the hosted fake modem, plus the firmware LDD ABI gaps (task sensor-ldd-replacement-pdd: ordinals 1237/1251). On the
hosted board syborg-sensor is not modelled at all: the page reads as memory (docs/hacks.md, hosted "no model for ...
sensors" row; nothing in src/hosted/variant touches it) [V], so accssy finds no chip id in the INFO block and the
accelerometer channel does not register there [I].

(a) replaces only the bottom: our `accssy.dll`, `magnetometer_ssy.dll`, `prxssy.dll`, `alsssy.dll` (same file names, dll
uids, implementation uids and the firmware's ECom registration `default_data`, i.e. the same channel lists), in ROFS3
shadowing the core as H-hwrm-hostbridge does, linked to hostbridge.dll. Everything above stays original:
sensorserver.exe, sensrvclient, orientationssy (rotation), tiltcompensationssy (compass), sensorsourceplugin + the
Context Framework orientation rules (auto-rotation), phoneuiview (proximity in a call), salightsservice (ALS), Qt/Java
sensor APIs. One host service serves QEMU (fake mode) and the Pixel (real mode). diprossy (0x20026F88, ISI) is left
as is until a trace shows a client opening it [I]; if it blocks start-up, it gets a fourth replacement.

Recommendation: (a). The accelerometer stand-in path stays as the QEMU-only variant until (a) is verified.

## Guest side (what each SSY does)

Each SSY: register its channels (ConstructL -> RegisterChannelsL, all channels of its resource), answer Open/Close/
SetProperty with the callbacks (asynchronously, as prxssy does after 1 s; ours may use 0 s), and on StartChannelDataL
`subscribe` its channel; every daemon `sample` fills one item; BufferFilled when the server's buffer is full or on
ForceBufferFilledL. Properties as the original (prxssy: 3 Power, 4 Availability, 6 data format; accelerometer: data
rate 40/100 Hz and measure range 2 g/8 g, matching cenrep 20000585 [V N8 H-accel-standin]).

## Ops (guest -> daemon, little-endian)

| op | name | payload | reply |
|---|---|---|---|
| 1 | list | - | u32 mask of present sensors: 1 accel, 2 magnetometer, 4 proximity, 8 ambient light, 16 compass heading |
| 2 | subscribe | u32 sensor, u32 period_ms (0 = on change) | status |
| 3 | unsubscribe | u32 sensor | status |
| 4 | read | u32 sensor | one sample (below), for ForceBufferFilled / polling |
| event | sample | u32 sensor, i64 host time us, values | pushed while subscribed |

Sample values, already in the 808's units so the SSYs only copy [I: units of the original items]:
- accel: i32 x, y, z in milli-g in the 808 stand-in convention (
  Turn view (+1000, 0, 0), portrait (0, +1000, 0)); accssy's orientation (0x10205088) and double-tap channels are
  computed in our accssy from the vector (orientation = dominant axis with hysteresis) [I].
- magnetometer: i32 x, y, z raw and calibrated (µT * 1000 or the raw counts the 808 expects [I: to check against
  tiltcompensationssy's scale]).
- proximity: u32 near (0 far, 1 near) -> EProximityIndiscernible / EProximityDiscernible.
- ambient light: u32 lux; alsssy's item is TSensrvAmbientLightData::iAmbientLight, a TUint8 *percent/level*, so the
  daemon maps lux -> 0..100 (log scale, table in the service) [I].

## Host side, real mode (Pixel 3a, sargo, postmarketOS)

Sensors on sargo are not kernel IIO drivers: they live on the SLPI/ADSP sensor core (SSC). postmarketOS reaches them
with hexagonrpcd (FastRPC, serves the sensors registry) + libssc, and iio-sensor-proxy's libssc backend publishes them
on D-Bus (device-google-sargo ships 81-libssc-google-sargo.rules and a hexagonrpcd sensors config) [V: pmaports
MR 5329 / device-google-sargo APKBUILD, web 2026-12-01; not checked on the phone]. So the daemon reads:
- iio-sensor-proxy, system bus `net.hadess.SensorProxy` at `/net/hadess/SensorProxy`: ClaimAccelerometer +
  `AccelerometerOrientation` (string: normal, bottom-up, left-up, right-up, undefined), ClaimLight + `LightLevel`
  (double) with `LightLevelUnit` ("lux" or "vendor"), ClaimProximity + `ProximityNear` (bool); compass on
  `/net/hadess/SensorProxy/Compass` ClaimCompass + `CompassHeading` (degrees) [V: iio-sensor-proxy API; property
  availability on sargo I]. PropertiesChanged = events, no polling.
- iio-sensor-proxy gives no raw vector. Real mode synthesises the accel vector from the orientation string (normal ->
  (0,+1000,0), bottom-up -> (0,-1000,0), left-up -> (-1000,0,0), right-up -> (+1000,0,0), sign/axis per 808 convention,
  checked with Turn view in QEMU) [I]. That is enough for auto-rotation; for raw values (games, tilt compass) a later
  libssc client (ssccli or the library over D-Bus-less access) is the source [I].
- Mount matrix: iio-sensor-proxy already applies the device's mount matrix (udev/hwdb `ACCEL_MOUNT_MATRIX` or the SSC
  registry) before computing the orientation string, so the daemon applies none [I]. The 808 is portrait-native like
  the Pixel, so "normal" = 808 portrait upright.
- Barometer: the Pixel has one, the 808 has no channel for it: not served.
- Known risk: pmaports issue 3702 (accelerometer claim timeout in edge) [V web]. Fallback: no accel -> list mask without
  bit 1, accssy registers nothing new and the UI stays portrait.

## Fake mode (QEMU sessions and tests)

State per sensor in the daemon (`ctx.state`), set by `sydb sensors set accel X,Y,Z | prox near|far | light LUX |
heading DEG` and by the phone window's Turn view (which today does `qom-set /machine/sensor accel`: it sets both while
the stand-in variant exists). Defaults: portrait (0, +1000, 0), far, 200 lux, heading 0. Every op logged
(`<session>/hostbridge.log`, `sensors: op=...`). Accept test (task): Turn view rotates the UI; in a call, `prox near`
blanks the screen (phoneui -> light off through the `light` service, visible as op 1004) and `far` relights.

## Tests to add with the build

tests/hostbridge_sensors_test.py: op parsing, unknown op -> -5, short payload -> -6, lux -> level table edges (0, 1,
10k, 100k lux), orientation string -> vector for all five strings, subscribe/unsubscribe twice, fake-mode defaults.

## As built (2026-12-01, task pixel-sensors-build, hack H-sensors-hostbridge)

Status: built, QEMU-verified with the fake service; in ROM variants `pixel` (the Pixel bundle) and `sensors-hostbridge`
(QEMU test), not in the default ROM (below). Pixel (iio-sensor-proxy) side NOT checked on the phone.

Guest: one source, `src/adaptation/hbsensors/src/hbssy.cpp`, built four times by `src/adaptation/hbsensors/build.sh`
(GCC 14 + the 9.2 SDK; the sensor headers and `sensrvutil.dso` from the Symbian^3 SDK = the 808's ordinals) into
`build/adaptation/hbsensors/{accssy,magnetometer_ssy,prxssy,alsssy}.dll`: same file names and dll uids (0x20000585,
0x2000058a, 0x20000588, 0x2000bf14), implementation uids 0x20000587 / 0x2000058b / 0x20000588 / 0x2000bf14, the
firmware's ECom registration kept; ROFS3 (`[[rom.rofs_add]]`, hack H-sensors-hostbridge) shadows the originals. The SSY
API is declared from our prxssy recovery (`inc/ssyapi.h`); the payload logic is plain C++ (`inc/hbsensorsmap.h`, host
tested). Each SSY registers all channels of its resource (types, contexts, quantities, location/vendor strings and data
types of the firmware's default_data [V ecom.json]), answers open/close/property changes and forced buffer fills from an
active object (at once, not 1 s later as prxssy), and on StartChannelDataL subscribes its sensor: XYZ and magnetometer
streamed at their DataRate (accel 40 Hz, magnetometer 10 Hz), orientation / proximity / light on change. The orientation
channel 0x10205088 (the context framework's auto-rotation source on Belle) is computed in our accssy with the original's
bands (zenith 45/135, azimuth 45/135/225/315) and sends an item only when the orientation changes [no vote timer: the
host data are clean]. Properties [I where not prxssy's]: Power 1 (read-only), Availability (set by the server), data
format; accel DataRate 40 (10..100), MeasureRange 2 g, ScaledRange +-2000 (= milli-g), unit g, AxisActive; magnetometer
DataRate, unit T, CalibrationLevel 3, auto-calibration; tap AxisActive (the double-tap channel never sends).
Proximity item: EProximityIndiscernible 1 / EProximityDiscernible 2; light item: level 0..100.

Service: `tools/hostbridge/services/sensors.py` (ops as above; NOTIFY 5 SAMPLE = u32 sensor, u32 flags, i64 host us,
i32 v[6]; NOTIFY 6 READY after every open, so a restarted daemon gets the subscriptions again). One Hub per daemon
shares the state among the four SSYs' channels.
- fake: `<session>/sensors.json` polled every 100 ms; `sydb sensors set orientation normal|right-up|left-up|bottom-up|
  face-up|face-down`, `set accel X,Y,Z`, `set prox near|far`, `set light LUX`, `set heading DEG`, `reset`; the phone
  window's Turn view and `sydb accel` write `accel` too (and still set QEMU's syborg-sensor for the original accssy).
  The magnetometer is synthesised from heading + accel (20 uT north, 45 uT down) [I: units for tiltcompensationssy].
- real: iio-sensor-proxy through a minimal D-Bus client in the service (AUTH EXTERNAL, Hello, AddMatch, method calls,
  PropertiesChanged / NameOwnerChanged; no python D-Bus library needed on the phone); the connection lives as long as
  the daemon, so claims hold. Claim on the first subscription of a sensor, release on the last; a proxy restart
  (NameOwnerChanged with a new owner) = GetAll + every claim again; a lost bus = retry every 5 s. Orientation string ->
  vector (`ORIENT_VECTOR`), `undefined` keeps the last; LightLevel in lux -> level by `LUX_STEPS` [I], "vendor" unit =
  the level itself [I]; no magnetometer (LIST without bit 2).

Verified in QEMU (session build/sydb-sensb, ROM variant sensors-hostbridge; build/evidence/sensors-hostbridge/):
- auto-rotation: the context framework opens our orientation channel at boot (and again whenever the display light /
  keyguard rule re-activates it); `sydb sensors set orientation right-up` -> `HBSSY acc: orientation 4` -> the home
  screen turns to landscape; `normal` -> portrait; `left-up` -> DisplayLeftUp, portrait stays (the 808's rule rotates
  only on DisplayRightUp, as with the original) [V screenshots right-up*.png, left-up.png].
- every channel through the real client API (`src/n95apps/senstest`, sensrvclient): proximity items 1/2/1 follow
  `prox far/near/far`, light levels 60/100/0 follow 200 / 20000 / 3 lux, the magnetometer at 10 Hz follows `heading`, XYZ
  at 40 Hz, orientation; availability 1 and the property lists read back [V serial-run1.txt].
- daemon down: subscriptions answer KErrNotReady at once, channels still open and close, nothing blocks; daemon back:
  READY -> `ready: sensor 4 period 0 again -> 0`, data flow again [V].
- Not verified [doubt]: proximity in a call (no call could be placed: the seed is in the Offline profile and the dialer's Call
  key did not dial 112; phoneuiview is the consumer [I]); salightsservice does not open the ALS channel in this ROM
  (no `HBSSY als` line until senstest; with H-hwrm-hostbridge its light path is bypassed anyway) [V absent].

Default ROM decision: kept out ([rom] omit_patches). QEMU showed no regression in the variant (boot, rotation, other
services), but QEMU already has a device model under the original accssy (syborg-sensor + the accelerometer stand-in,
H-accel-standin, with the original's vote timer and cenrep hysteresis), and the owner's rule of 2026-12-01 makes
replacement modules opt-in on QEMU. The Pixel runs them (variant `pixel`); `--variant sensors-hostbridge` for QEMU tests.
Tests: `tests/hostbridge_sensors_test.py` (mapping, fake + real service with a fake bus, D-Bus wire and a socket-pair
AUTH/Hello, the built DLLs' uids/imports, the profile).

## Bug 2026-12-01: landscape stuck after the Camera app died (task landscape-stuck-after-app-crash)

On the Pixel the owner opened Camera (a `pixel` ROM without our camera plug-in: camservercore Killed -19, cameraapp
KERN-EXEC 3, docs/hostbridge/camera.md); afterwards the home screen and the idle clock stayed rotated 90 degrees
although our accssy reported `orientation 1 (0,1000,0)` (upright), alternating with 3 (DisplayLeftUp).

- **Reproduced in QEMU** [V: session build/sydb-rot, ROM hybrid-sensors-hostbridge.img, original camera stack;
  build/evidence/landscape-stuck/]: `sydb run z:\sys\bin\cameraapp.exe` -> the app dies with KERN-EXEC 3 about 0.7 s
  after its start -> the home screen is drawn turned (portrait layout inside a landscape screen, the bottom cut off),
  the idle clock too; `sensors set orientation normal` changes nothing.
- **What sticks** [V: catches on Ws32's CWsScreenDevice exports]: cameraapp's own code (thread Main, caller
  cameraapp+0x6243 / +0x6147) calls `SetScreenModeEnforcement` and then `CWsScreenDevice::SetScreenMode(1)` at its
  start: it puts the window server into the landscape screen mode itself, not through akncapserver. akncapserver,
  EikSrvs, peninputserver then only react (`SetScreenSizeAndRotation` for the new mode; alfappservercore
  `SetAppScreenMode`). The app dies before it has registered its orientation with akncapserver, and after the death
  nobody calls `SetScreenMode` again: the window server stays in mode 1 while the home screen (orientation not
  fixed) keeps its portrait layout. A camera app that ran fully and is then killed does go back to portrait
  [V: camera-plugin-killed-portrait.png], so the window is the app's start-up only.
- **Why the sensor does not repair it** [inferred: akncapserver's CEikSgcServer::SetLayoutL in the EPL source keeps
  `iLastScreenModeSet` and calls `SetScreenMode` only when the mode it computes differs; the 808's own binary not
  read]: akncapserver still believes mode 0 is set, so an upright (or DisplayLeftUp: the 808 turns only on
  DisplayRightUp) orientation computes mode 0 = "no change". Only a turn to DisplayRightUp and back makes it set mode 1
  and then 0 [V: `sensors set orientation right-up` then `normal` -> akncapserver sets 101f8773/8 = 1, then 0, and
  the home screen is portrait again: right-up-then-normal-recovers.png]. The owner's Pixel reported only 1 and 3
  (iio-sensor-proxy normal / left-up), so it never recovered.
- **A real 808** [inferred: the same Nokia code path; not checked on a phone]: would stay landscape the same way if the
  camera app died in that start-up window; on the phone it does not die there (its camera server finds the hardware).
- **Fix in our layers**: the crash is ours (no camera hardware behind the original stack). The `pixel` variant now
  carries our camera plug-in (H-camera-hostbridge, commit 2617c988): with no host camera or no daemon it reports
  fallback sizes, the app shows its "error opening Camera" screen instead of dying, and leaving it returns to
  portrait [V: QEMU session build/sydb-rot2, ROM hybrid-pixel.img of 2026-12-01 10:06, daemon stopped before the
  launch: error screen in landscape, no KERN-EXEC; app killed -> home screen portrait;
  pixel-rom-camera-*.png]. Nothing in the SSY, the display stand-in or the hosted GL server is involved: the
  composition was a single portrait UI layer with screen rotation 0 (gcebe's compose command read in gdb), the turn
  is alf drawing the window server's landscape mode.
- QEMU's default ROM still has the original camera stack: opening Camera there leaves the same stuck landscape
  (recover with `sydb sensors set orientation right-up` then `normal`, or the phone window's Turn view twice).
- Regression test: `tests/landscape_stuck_after_app_crash_test.py`.
- Open [doubt]: any other app that sets the screen mode itself and dies during its start leaves the same state; a
  guard (re-asserting the foreground app's mode when a window group dies) would be new code with no counterpart on the
  phone, so none was added.

## Open doubts

- Proximity blanking in a call was never seen in QEMU (no call could be placed from the Offline seed); phoneuiview as
  the consumer is a guess [doubt].
- The ALS channel: salightsservice did not open it in this ROM, so ambient light -> backlight on the 808 is unproven
  [doubt].
- Hosted board: the original accssy finds no chip id in syborg-sensor's (unmodelled) INFO block and registers nothing
  [inferred: from the code path, not traced on hosted].
- iio-sensor-proxy already applies the device's mount matrix before the orientation string, so the daemon applies
  none [inferred: iio-sensor-proxy's documented behaviour; not checked on sargo].
- No raw accelerometer vector on sargo through iio-sensor-proxy (orientation string only); raw values would need a
  libssc client [inferred: not checked on the phone].
- Landscape stuck after a landscape app dies in its start-up window (above): a real 808 would do the same [inferred];
  other apps that set the screen mode themselves were not surveyed [doubt].

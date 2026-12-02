# Host-bridge service `location` (proposal, 2026-12-01)

Status: **built, in the 808's default ROM** (2026-12-01, hack H-location-hostbridge; old path: ROM variant `location-npe`; "As built" at the end). The proposal below is kept as written (task `pixel-location`; build: `pixel-location-build`). Guest: our
A-GPS integration module replacing `agpsnpeintegmodule.dll` (ECom if 0x10281d73 impl 0x102871e3). Contract it
serves: src/recovered/agpsnpeintegmodule/README.md "Interface our replacement must implement". [V] = read in the
808 ROM/binary, [I] = inferred, not checkable statically.

## Which seam, and why

Three candidates were compared on the 808 (chain and PSY list in the README):

| seam | what we write | keeps | cost / risk |
|---|---|---|---|
| (a) own PSY (ECom 0x101f7a7c, `CPositioner`) | NotifyPositionUpdate/Cancel, class handling for TPositionInfo/Course/Satellite/HPositionGenericInfo, tracking, module status, cenrep + priority list entry (or shadow lbsgpsagpspsy's uids 0x101fe98c/0x101fe98a) | eposserver only | medium code; base `CPositioner` (epospluginfw.dll) not in the public SDK, to be declared from the binary; loses the LBS GPS indicator / settings coupling unless the uids are shadowed |
| **(a') A-GPS integration module** (ECom 0x10281d73, `CLbsLocationSourceGpsBase`) | 5 virtuals, 1 observer call per fix (one TPositionExtendedSatelliteInfo) | everything above: both GPS PSYs and their module ids (Maps asks for them), class conversion, tracking, time-outs, status pane GPS indicator, Settings > Positioning | smallest code (the original is 2.4 KB, recovered whole); needs lbsroot + lbsgpslocmanager running [I] |
| (b) answer PN_LOCATION 0x90 in the fake modem core | the NPE/Cost5 GPS protocol: requests 90 03, eight indications 90 05/06/09/0B/10/13/14/21 [V subscriptions], measurement/assistance formats | everything incl. NPE | heavy: gpscost5control.dll is 48 KB of protocol (+ npe_core, SUPL gateway), the formats are unknown; and Direction says ISI goes away |

**Choice: (a')**, a Location Framework plug-in one level under the GPS PSY. It is the smallest code with the widest
reuse, and it keeps the module ids apps already use. Fallback, if the LBS subsystem does not run on hosted: (a) as a
PSY shadowing lbsgpsagpspsy's two implementation uids (same contract seen from eposserver).

## Ops (little-endian; host-bridge messages as in docs/hosted-eka2/host-bridge.md "As built")

| op | request | reply / notify payload | notes |
|---|---|---|---|
| 1 INFO | - | `u32 sources` (bit 0 GNSS, 1 network/cell, 2 fake), `u32 flags` (bit 0 has altitude, 1 speed/course, 2 satellites) | at open; the module reports EDeviceError when `sources == 0` |
| 2 START | `u32 interval_ms` (0 = one fix), `u32 max_fix_s`, `f32 h_acc_m`, `f32 v_acc_m` | status; then NOTIFY op 4 per fix and op 5 on status change | maps RequestLocationUpdate; a repeat replaces the previous request |
| 3 STOP | - | status | CancelLocationRequest, AdvisePowerMode(off/standby) |
| 4 FIX (notify) | `u64 utc_ns`, `f64 lat_deg`, `f64 lon_deg`, `f32 alt_m` (NaN none), `f32 h_acc_m`, `f32 v_acc_m` (NaN), `f32 speed_mps` (NaN), `f32 course_deg` (NaN), `f32 speed_acc`, `f32 course_acc`, `u8 fix_type` (0 none, 2 2D, 3 3D), `u8 n_used`, `u8 n_sat`, `u8 pad`, `f32 hdop`, `f32 vdop`, `f32 pdop`, then `n_sat` x {`i32 prn`, `f32 azimuth`, `f32 elevation`, `i32 cn0_dbhz`, `u8 used`, 3 pad} | -> TPositionExtendedSatelliteInfo: TPosition (lat/lon/alt, TTime from utc), TCourse, TSatelliteData list, satellite time = utc, DOPs |
| 5 STATUS (notify) | `u32 device` (1 ready, 2 active, 3 inactive, 4 error), `u32 quality` (2 loss, 3 partial, 4 normal) | - | the original engine's numbering [V 0x8786 / 0x87dc], so the module maps them exactly as the original |
| 6 POWER | `u32 mode` (1 on, 2 standby, 3 off, 4 close) | status | lets the daemon stop the GNSS engine (ModemManager Setup with 0 sources) |

Errors: unknown op KErrNotSupported (-5), short payload KErrArgument (-6), no source KErrNotFound (-1), no daemon
KErrNotReady (the module reports EDeviceError, no hang).

## Guest mapping (module)

`ConstructL`: `UpdateDeviceStatus(EDeviceInitialising)`, Open("location"), op 1. `RequestLocationUpdate` -> op 2
(`max_fix_s` from the quality's max fix time, accuracies from the quality); each op 4 with `fix_type >= 2` ->
`UpdateLocation(KErrNone, {&info}, 1, target)` where `target` is the last requested target time; `fix_type` 0 with
a time only -> `KPositionPartialUpdate` (2) [I]. op 5 -> UpdateDeviceStatus / UpdateDataQualityStatus. Never call
RequestAssistanceData; AssistanceDataEvent and SetGpsOptions are recorded and ignored. AdvisePowerMode(4) -> op 6,
close, `Shutdown()`. Guest = forwarding only: NMEA parsing, unit conversion and the fake source live on the host.

## Daemon: Linux source on sargo

- **ModemManager Location interface** (D-Bus `org.freedesktop.ModemManager1.Modem.Location`): `Setup(sources,
  signal_location)` with `MM_MODEM_LOCATION_SOURCE_GPS_RAW` (0x2) | `GPS_NMEA` (0x4), `SetGpsRefreshRate(s)`, then
  the `Location` property (a{uv}): 0x2 -> dict `latitude`, `longitude`, `altitude`, `utc-time`; 0x4 -> NMEA
  sentences (RMC for speed/course, GSA for DOP/used, GSV for satellites, GGA for fix/altitude). On sdm670 the GNSS
  engine sits in the modem DSP and is reached by QMI LOC over qrtr; libqmi/MM drive it (QMI LOC start, NMEA and
  position reports) [I: needs MM with qrtr support and the modem's GNSS enabled on the Pixel's postmarketOS image;
  `mmcli -m any --location-status` on the device tells; not checked, static run].
- **Fallback sources** [I]: geoclue2 (needs MM anyway for GNSS; adds Wi-Fi/IP positions as `sources` bit 1), or
  gpsd fed by `gnss-share`/a QMI LOC helper exposing NMEA. The daemon hides which one is used.
- Mainline sargo has no kernel GNSS (/dev/gnss0) driver for this modem [I].
- **Fake mode** (PC, QEMU sessions): `HOSTBRIDGE_LOCATION_FILE` / `<socket dir>/location.json` = a fixed point or
  an NMEA log replayed at 1 Hz; `sydb location [set LAT LON | replay FILE | off]` (to write). This is the QEMU
  test the acceptance asks for.

## Tests (with the build)

tests/hostbridge_test.py: op layouts, START/STOP, FIX notify rate, NMEA-to-FIX conversion (RMC/GGA/GSA/GSV,
empty fields, southern/western hemispheres, no fix), STATUS transitions, daemon absent. Guest: a sydb session with
the fake source, a test client `RPositioner::Open(server, 0x101fe98a)` and default-proxy Open -> lat/lon equal to the
fake point; replay -> course/speed set; STOP -> device inactive.

## As built (2026-12-01)

[V] = seen in a QEMU 808 session (isolated, fake source) or in the binary; [I] = not checked.

- **The LBS stack runs on QEMU** [V serial log]: lbsroot, lbsgpslocmanager, lbsnetgateway, lbsnetlocmanager start;
  lbsgpslocmanager loads agpsnpeintegmodule.dll ~30 s after boot. The stock NPE (`locationengineserver.exe`) dies with
  "ME_DRV failed -1" when its module first asks it (gpscost5control loaded). So seam (a') holds; the PSY fallback (a) is not
  needed.
- **Guest**: `src/adaptation/hblocation` -> `build/adaptation/hblocation/agpsnpeintegmodule.dll` (dll uid 0x102871e5, impl
  0x102871e3), ROFS3, shadowing the ROFS1 original; firmware registration and ini kept. Not linked to lbslocdatasource:
  the base class is declared with the 808's layout [V Ghidra lbslocdatasource.dll: ctor ord12 = vptr + iObserver at +4;
  NewL ord11 = `CreateImplementationL(uid, 0xc, observer)` so ECom's key is at +0xc; dtor ord15; vtable slot 8 = ord10
  returning 0]. Quality fields read at the offsets lbslocdatasource's accessors use (+8 h accuracy, +0xc v accuracy,
  +0x10 max fix time). The fix object is the 808's `TPositionExtendedSatelliteInfo` (lbs ord 406, size 0x410 [V Ghidra
  lbs.dll]; linked through the Symbian^3 SDK's lbs.dso): lbsgpslocmanager copies sizeof(extended) bytes from it.
- **Ops**: as proposed, plus START's optional 5th field `u32 delay_ms` (time to the request's target time: the first fix
  is not sent before it; capped at 60 s). START with `interval_ms` 0 is one-shot: the first fix with `fix_type >= 2` ends
  it (lbsgpslocmanager asks again for each tracking fix; it sends delay ~1000 ms for 1 s tracking [V]). Requests are
  waited for in the module (2 s cap, then cancelled); STATUS ready is sent after each open, error when there is no source.
  The power modes the manager sends are 1 on / 2 standby / 3 off / 4 close (forwarded as they are; 2..4 stop).
- **Daemon** `tools/hostbridge/services/location.py`: fake = `<session>/location.json` read at each fix (fixed point,
  NMEA replay at 1 Hz with today's time, or off), default point Keilaniemi, Espoo; `sydb location [show | set LAT LON
  [ALT] [--acc M] [--speed MPS --course DEG] | replay NMEA [--once] | off | reset]`; `"time_offset_s"` in the file skews
  the fake GNSS time (tests). Real = ModemManager over busctl
  (first modem with a Location interface): Setup(enabled | GPS_RAW | GPS_NMEA, false) + SetGpsRefreshRate(1) on START,
  the two bits cleared on STOP (other sources kept), GetLocation() each second, NMEA preferred (RMC/GGA/GLL/GSA/GSV/GST,
  any talker), raw dict as fallback (accuracy 20 m assumed). Accuracy without GST: DOP x 5 m [I].
- **QEMU check** [V, session build/sydb-loc, 2026-12-01]: `loctest.exe` (src/n95apps/loctest): default proxy -> fix
  52.520008 13.404954 alt 34 hacc 8 from module 0x101fe98c (AGPS PSY); GPS PSY 0x101fe98a -> the same fix with 8
  satellites, HDOP 1.0; `sydb location replay track.nmea` + `loctest 4` -> four fixes ~1 s apart moving along the track,
  speed 5.14 m/s, 7 satellites; device status active/inactive follows.
- **Two bugs found and fixed (tracking stalled after the first fix)** [V QEMU]: (1) the module stamped TPosition with the
  host's GNSS time; with the phone's clock ahead of it lbsgpslocmanager took the fixes as older than the target time
  (reproduced deterministically with `location.json` `"time_offset_s": -30`). Now the position time is the phone's clock
  at receipt, the GNSS time goes to the satellite time. (2) a fix that reaches the phone before the request's target
  time by the phone's clock (the guest clock runs slower than the host's under load: seen up to 600 ms early) is dropped
  by lbsgpslocmanager, which then asks for nothing more; the module now holds it and sends START again for the time left
  (`HBLOC: fix N ms before the target time: asked again`). With both: 20/20 fixes at 1 s across two `sydb hostbridge
  restart` and a -30 s skew, max gap 1.6 s. Regression tests LocationPlugin.test_position_time_is_phone_time,
  test_early_fix_is_held.
- **Daemon restart** [V QEMU]: after HOSTUP the LDD re-opens the channel, the daemon sends STATUS ready, and
  lbsgpslocmanager itself asks again at once (a START with max 30 s); the module also re-sends an outstanding START on
  "ready" (defensive; `ResendOnStatus`). The suspected "START lost across a restart" was not the stall above.
- **In the default ROM** since 2026-12-01 (second pass): the Pixel bundle (tools/hosted/device-bundle.py -> htest
  rom_setup -> `device.py paths` rom) takes the default hybrid.img and has no variant choice. QEMU default = the same ROM
  (verified: default proxy and GPS PSY fixes on hybrid.img).
- **Fallbacks, not written** [doubt: whether sargo's ModemManager has GNSS at all decides if one is needed]: geoclue2 is not cheap from this daemon: its clients live as long as the D-Bus connection
  that made them (GetClient, DesktopId, Start, then LocationUpdated), so the busctl-per-call style used here cannot hold
  one; it needs a persistent D-Bus connection (python3-gi / dbus-next on the device) and, for GNSS, ModemManager anyway.
  gpsd (port 2947, `?WATCH={"json":true}` TPV/SKY) is the next cheapest if MM has no GNSS on sargo [I].
- **Not done / open** [doubt]: ModemManager path untested on a device (sargo needs MM with qrtr/QMI LOC: `mmcli -m any
  --location-status`); Maps not tried (owner's Pixel check, phone-services.md row 14).
- Tests: tests/hostbridge_test.py LocationNmea, LocationService, LocationModemManager, LocationPlugin (mapping header
  compiled for the host, no devirtualised observer call, the extended class from lbs), Daemon.test_location.

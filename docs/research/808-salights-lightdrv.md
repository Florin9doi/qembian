# Nokia 808: SALightsService -> "LightDrv" contract (backlight, screen off)

Scope: nokia-808-rm807 / RM-807 / 113.010.1508 / 04.01+C00.01. Registry task `pixel-backlight-display-power`,
service #1 of docs/hosted-eka2/phone-services.md. Bounded static RE (Ghidra: `salightsservice.dll.elf`, project
`/ui808`) plus one QEMU session that logged every request (2026-11-29, `build/sydb-light`; log excerpts kept in
`build/evidence/light/`). [V] = verified (code or log), [I] = inferred.

## Who talks

`lightsaserver.exe` (thread LightSystemAdaptation) loads salightsservice.dll; its `CSASLightDrvService` loads
`LightPdd`/`LightLdd` and opens the channel "LightDrv" with `RBusLogicalChannel::DoCreate(name, TVersion(1,0,7011),
unit -1, no PDD name, no info)` (FUN_80babb0c) [V: code + boot log `open unit -1 ver 1.0.7011`]. The same DLL also
holds an ISA light path (`CSASIsaLightServerTr`, `CSASIsaLightChannelReqTr`, ...: ISI light messages to the modem)
and an ambient-light listener (`CSASLightSosAlsDataListener`, sensor server); neither was seen driving the display
in the session [V: no ISI light message needed, nothing else blocks] and both are out of scope.

## Requests

Only `DoRequest` is imported (no `DoControl`) [V: imports]. Five thin wrappers (Thumb, 0x80bb19aa..0x80bb1a40) call
`DoRequest(n, status, a1, a2)` with a1 = the target id and a2 = a pointer to a block on the caller's stack. Each
wrapper is called from the issuing method of one command class (mapped through the vtables' RTTI) [V]:

| n | class | a2 block (bytes) | seen on the 808 [V: log] |
|---|---|---|---|
| 1 | CSASLightDrvApiSetIntensityCmd | `{ TInt v; 0; 0; 0 }` (16) | once at start-up: target 13, v = 50 |
| 3 | CSASLightDrvApiSetAlsMatrixCmd | pointer to the command's matrix (size unknown) | never |
| 8 | CSASLightDrvApiLightOnCmd | `{ TInt b (one byte); TInt w1; TInt w2; TInt w3 }` (16) | every light-on / brightness change |
| 9 | CSASLightDrvApiLightOffCmd | `{ TInt w0; TUint8 b4; TUint16 h6 }` (8) | backlight time-out; a quick off/on pair in start-up |
| 10 | CSASLightDrvApiLightBlinkCmd | `{ TInt w0; TInt w1; TUint8 b8 }` (12) | never |

- Targets: a command holds up to 21 target ids (`TInt[21]`, -1 = unused) at the start of its payload; it issues one
  request per id, ids must be < 14, else the command fails with -6 (FUN_80babd2c) [V]. The 808 uses only id 13,
  the display [V: every request in the session; the panel's brightness setting moves it]. No keypad light.
- Completion: the next target is issued when a request completes with KErrNone; any other result ends the command
  with that error (-1 is turned into 0) (FUN_80bac084) [V]. So completing at once with KErrNone, as the table stub
  did, satisfies the service [V: boot to home screen, Settings work].
- LightOn `b`: the brightness. Settings > Display > Brightness sends 6 (minimum), 12 (default), 20 (maximum) [V];
  the time-out dims with 10, then 5, then LightOff [V]. Scale of `b` on the real phone (percent of what?) [I]:
  we take 20 as full level (`full = 20`); with `full = 100` the default would be 12% of the panel.
- LightOn `w1` alternates 1, 0 (each change is sent twice) [V]; meaning fade-in [I]. `w2 = w3 = 1` for setting
  changes, 0 for dimming steps [V]; meaning [I] (fade / ALS flags).
- LightOff `w0`: 0 in start-up, 1 at the time-out [V]; meaning fade-out [I].
- SetIntensity 50: sent before any LightOn; not the panel's level (the panel is lit at 12 right after) [I: default
  or ALS intensity]; logged, not applied.
- Screen off: there is no separate display-power call on this path: the time-out is LightOff on target 13 [V]. The
  d_display stand-in saw no power request in the session [V: no new SYBSTUB d_display control]. So "display light 0"
  is the screen-off signal we use.

## What our stand-in does (`src/standins/lightldd`, `config = { api = "sa", display = 13, full = 20 }`)

Request decoding: `salights.h` (host unit test `tests/lightldd_salights_test.py`). For LightOn/LightOff/Blink it
writes the target's level (0..255, `b * 255 / full`) to the syborg light device (`src/qemu-syborg/hw/arm/
syborg_light.h`, at KHwBaseSensor + 0x800); the display id (13) is device target 0. The display at level 0 writes
POWER = 0, any lit level POWER = 1. Every request still completes with KErrNone. Phones without the config keep the
table stub (H-lightdrv).

Session result [V, QEMU 2026-11-29]: boot -> `target 0 level 153` (12/20); Settings slider -> 77/153/255; time-out
-> 128, 64, 0 + `panel off`; touch -> back on.

## Open

- Real-phone luminance per `b` value (is 20 the panel's maximum?) [I].
- Blink (request 10) and the ALS matrix (request 3) never seen; layouts from code only.
- Belle's "power saver" clock on a dark screen (partial display mode) is not modelled: off is off.

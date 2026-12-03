# Host-bridge service `light` (HWRM lights, 2026-11-29)

Guest: our `lightsadaptation.dll` (src/adaptation/hwrmbridge/src/lights.cpp), HWRM's light plug-in on the 808
(ECom 0x10205028 "HWRMLight", implementation 0x10204CB3, the firmware's registration). Daemon:
tools/hostbridge/services/light.py. Contract served: src/recovered/lightsadaptation/README.md.

The guest only marshals: **op = HWRM command id, payload = HWRM's TPckgBuf as it came, reply = status only**; the plug-in
answers HWRM `ProcessResponseL(command id, transaction id, TPckgBuf<TInt>(status))` once per command, never after
CancelCommandL; it leaves only on a command id outside 1001..1007 (KErrGeneral). No daemon / channel not open: every
command is answered with that error (KErrNotReady).

| op | HWRM command | payload (little-endian) | daemon |
|---|---|---|---|
| 1001 | LightsOn | i32 target, i32 intensity 0..100 (0 = current), i32 fadeIn | display: on at intensity |
| 1002 | LightsOnSensor | i32 target, i32 sensitivity, i32 fadeIn | display: on at the sensitivity level (no light sensor on the host) [I] |
| 1003 | LightsBlink | target, intensity, i32 onMs, i32 offMs | shown lit |
| 1004 | LightsOff | target, i32 fadeOut | display: brightness 0 + panel off (the 808's screen-off: there is no other call); on an OLED host (HOST_PANEL=oled) while the display is in partial mode (the GL channel's GLCHAN_W_PARTIAL: the big-clock screensaver): brightness HOST_IDLE_BRIGHTNESS % and the GL server shows only the band (`panel=idle`, H-idle-band, docs/research/808-idle-screen.md) |
| 1005 | SetIntensity | target, intensity | the level for 1001 with 0, applied if lit by 1001 |
| 1006 | SetSensorSensitivity | i32 1..100 | the level while lit by 1002, applied at once |
| 1007 | SetColor | target, u8 r, g, b, pad, i32 default | KErrNotSupported |

Only target bit 1 (primary display) acts; other bits answer KErrNone (the 808 has no keypad light; HWRM sends 2, 16,
32 at start). Errors: short payload or a value out of range -> KErrArgument (-6), another op -> KErrNotSupported (-5).

What the 808 sends [V: QEMU session 2026-11-29, build/evidence/hwrmbridge-2026-11-29/]: at start 1005 (target 7,
50) and 1006 (50); the screen lit by 1002 (target 7); **Settings > Display > Brightness is the sensor sensitivity**
(1006 with 1, 25, 50, 75, 100 along the slider, then 1002), not an intensity; the backlight time-out (30 s) dims with
1001 intensity 5 then 10; the screen-saver/lock time-out (1 min) sends 1004 (target 7); a touch while dimmed brings
1002 back; with the screen off a touch does nothing and the Menu key wakes it (1002); after a timed LightOnL HWRM
restores with 1004 and 1007 (answered KErrNotSupported, HWRM carries on).

Host side (real mode): `HOST_BACKLIGHT` (sysfs backlight dir; brightness = level * max_brightness / 100, at least 1
when the level is not 0) and the panel power through the GL server's channel `GLCHAN` (run.sh passes it to the
daemon): word GLCHAN_W_PANEL = 1 on / 2 off, the server's bell rung (futex wake when it sleeps); glserver --kms applies
it as DPMS (src/hosted/glserver/glserver.c kms_panel, 500 ms delay for an off). Either missing: only logged. Fake mode
(QEMU sessions): every call recorded (`ctx.records`, `<session>/hostbridge.log` lines `light: op=... level=...`).
Tests: tests/hostbridge_hwrm_test.py.

# Nokia 808: the idle screen (power-saver clock) and why the Pixel goes black

Scope: nokia-808-rm807, RM-807 113.010.1508, default ROM (our HWRM light plug-in, H-hwrm-hostbridge). Question: is the
full blackout at idle on the Pixel 3a a bug in our stack or the 808's behaviour? One isolated QEMU session
(`build/sydb-idle`, seed, stock settings, 2026-12-01), Ghidra (`/ui808/power_save_display_mode.dll.elf`,
`/ui808/r_display.dll.elf`), firmware files. Evidence: `build/evidence/idle-screen/` (screenshots `t75-idle.png`,
`t2-dimmed.png`, `t3-off.png`, `t4-clock-moved.png`; `serial-excerpt.txt`, `hostbridge-light.txt`; firmware files in
`fw/`). [V] = verified, [I] = inferred.

**Verdict: a bug in our stack.** The 808 keeps its big clock lit at idle through the display driver's partial
(power-save) mode, and switches the display *light* off beside it. We answer the partial-mode requests with a
generic "OK" and do nothing, and the light path turns "display light off" into KMS DPMS off on the Pixel, which
blanks the clock too.

## 1. What the real 808 does

- Web: the 808 user guide shows a "big clock" screen saver, turned off with Settings > Themes > Screen saver > None,
  and says power saving mode changes the screen saver [V: manualowl/manualsdir 808 guide p.29-30]. The 808 panel is
  a 4.0" AMOLED [V: public spec]. No 808 "sleep mode" setting was found on the web [I: may not exist on the 808];
  owners of Belle phones complain that the screen saver stays on in a pocket [V: forum report, gsmarena N8 thread].
- Firmware: the clock is `screensaver.exe` (window group PopupClock, UID 0x2000fdc3), which imports
  `power_save_display_mode.dll` ords 2, 3, 4, 13 [V: imports.json]. psdm is a thin wrapper over `r_display.dll`
  ord63 (a DisplayDriver channel object, `RBusLogicalChannel` "DisplayDriver" ver 2.1.7011) [V: Ghidra]:

  | psdm ord | r_display vtable | DisplayDriver control | meaning |
  |---|---|---|---|
  | 3 (NewL) | +0x08 (ord64 open) | open, then ctl 1 and ctl 3 {1,0,1,1} | channel set-up [V code+log]; ctl 3 here is not partial mode [V] |
  | 4 | +0x14 (ord24) | ctl 9, a1 -> TInt written back | query before each set [V]; meaning [I: supported / max lines] |
  | 13 | +0x10 (ord15) | ctl 7, a1 -> {TInt startRow, TInt endRow, TAny* a3, TInt a4} | **enter / move the partial band** [V code+log] |
  | 2 | +0x1c (ord17) | ctl 8 (no argument) | leave partial mode [V code; not seen: never woken] |

  ord1 is ord13 with a3 = 0 [V]. a3 is a pointer (0x08959008 in the session) [I: the band's pixels / a buffer
  address]; a4 = 0 [I: colour mode].
- Light side: one CF rule (`Private/10282BC4/Rules/dfs7x92_screensaver_backlight.rul`, in `fw/`) lights the HWRM
  target `ScreensaverBacklight` at intensity 2 while Screensaver.State = On, DisplayState = On and
  LightDimmedState = Off, and turns it off when DisplayState goes Off [V: file]. Which HWRM target bit that is and
  what changes DisplayState to Off (proximity? time?) [I: not traced; no custom target was lit in the session]
  [doubt: which HWRM target bit is `ScreensaverBacklight` and what switches it off].
- So the design is: normal-mode display light off, panel in its low-power partial mode showing the clock band
  rows, the band moved every minute (burn-in) [V on our emulator, below; I for the real panel's electrical mode].

## 2. What happens in QEMU today (stock settings, seed, no input) [V: serial-excerpt.txt, hostbridge-light.txt]

| uptime | event |
|---|---|
| ~6-61 s | boot; HWRM lights display (target 1) at the sensitivity level |
| ~108 s | backlight time-out: display dims (LightsOn level 5, 10) [screenshot t2-dimmed: home screen] |
| 137.97 | screensaver.exe opens DisplayDriver: ctl 1, ctl 3 {1,0,1,1} (answered "ignored 0") |
| 138.1-138.3 | HWRM LightsOn/Off bursts (targets 1, 2, 0x10, 0x80, 0x100) |
| 139.07 | **ctl 9, then ctl 7 {60, 172, 0x08959008, 0}**: partial band rows 60..172 -> answered "ignored 0", nothing programmed |
| 143.21 | HWRM LightsOff target 7 (both displays + keypad) -> light.py: `level=0 panel=off` |
| 193.41 | ctl 9 + ctl 7 {65, 177, ...}: the band moved 5 rows (the minute changed) |

The clock is drawn into the frame buffer and keeps updating (`t3-off.png` 10:15, `t4-clock-moved.png` 10:17,
lower) [V]. On QEMU the light service runs in fake mode, so "panel off" is only logged and the desktop window still
shows the clock. On the Pixel the same `panel=off` becomes `GLCHAN_W_PANEL` -> glserver KMS DPMS off: full black
[V: light.py `_apply`, glserver `off`/`dpms_prop`; I: not re-run on the Pixel, by rule].

## 3. Where the chain breaks

1. **d_display stand-in** [V]: its partial mode is the N95/5800 numbering (ctl 3/4/5) and the 808 profile turns it
   off with `config = { partial = 0 }` (correct: ctl 3 here is the set-up call, which panics WSERV on an error).
   Belle's partial mode is on **ctl 7/8/9** and nothing handles it: generic "ignored 0". The comment in
   `models/nokia-808-rm807/model.toml` ("no partial (power save) display mode in the N8's driver") is wrong for the
   808: the mode exists on other control numbers.
2. **Light path** [V]: `tools/hostbridge/services/light.py` maps LightsOff on the display bit to backlight 0 + panel
   off unconditionally (docs/hosted-eka2/phone-services.md checklist row 3 even expects "goes dark at the lock
   time-out"). On the 808 that LightsOff arrives 4 s after the partial band was set.
3. **glserver / hosted display** [V]: DPMS off blanks everything; the GL frame path applies no partial-mode effect
   (hacks.md: panel effects only on the VM's own screen copy) and the key strip stays drawn while lit.
   Not a cause: the screensaver itself works (drawn, updated each minute) [V].

## 4. As built (2026-12-01, H-idle-band)

- **Guest protocol** (device profile): `models/nokia-808-rm807/model.toml` d_display `config = { partial = 0,
  partial_belle = 1 }`. `src/standins/d_display/d_display.cpp` `BellePartialCtl`: ctl 7 {start, end, a3, a4} checks the
  band against the panel rows (end inclusive; end = panel rows taken as the last row, as for the N95's ctl 3) and
  programs PARTIAL_START/END/MODE (on, full colour, rows) through `SetPartial`, logging `SYBSTUB: DisplayDriver partial
  display (Belle) panel rows S..E`; ctl 8 clears it; ctl 9 writes 0 (r_display ord24 = `DoControl(9, &v)` with v = 0
  before the call, returns v [V Ghidra]; the screensaver went on to ctl 7 after 0 [V]; meaning [I]). The band is shown in
  full colour, a3/a4 ignored [I]. QEMU (syborg_fb) and the hosted board (`HostedFbCompose`) already render the band.
- **Band to the GL server**: `hboard.cpp` FbWrite of PARTIAL_MODE (written last by SetPartial) -> `HostedGlPartial`
  (`hgl.cpp`) -> GLCHAN_W_PARTIAL / _START / _END (words 178-180, `syborg_glchan.h`) + a ring.
- **Host panel** (host profile, `tools/hosted/host_panel.py`): `[host] panel = "oled" | "lcd"` (default lcd; anything else
  refused at bundle time), `idle_brightness = 1..100` (percent of max_brightness, default 5). google-sargo: oled, 5.
  The bundle's run.sh gives the KMS GL server `--panel P --idle-brightness N --backlight DIR`; the light service gets
  HOST_PANEL / HOST_IDLE_BRIGHTNESS like every [host] key.
- **Decision** (`glserver.c` `panel_tick`, rule `sygl_panel_state` in `syborg_gl_present.h`): light on = lit; light off +
  band + oled = idle (DPMS on, backlight idle level, `kms_overlay` clears everything outside `sygl_band_rect` to black,
  key strip included, `sygl_strip_hit` ignored in both touch readers); light off otherwise = dark (DPMS off, as before).
  Darker states wait 500 ms (the old panel-off delay), lighter ones apply at once; a band that moves re-presents the
  frame. The applied state is published in GLCHAN_W_PANEL_SHOWN (181; 1 + lit/idle/dark), also without a panel.
- **Light service**: LightsOff on an OLED host while the channel's band is on writes the idle level instead of 0 and
  logs `panel=idle` (otherwise the panel would go black for the 500 ms before glserver takes over).

Tests: `tests/oled_idle_test.py` (state rule incl. `test_808_idle_clock_not_blanked_on_oled_host`, lcd still dark, band
rows at 3x, band moving per minute, strip black), `tests/glserver_panel_test.py` (the server loop: oled idle, lcd dark,
the delay, band moves, partial left -> dark, re-entered -> idle at once), `tests/hostbridge_hwrm_test.py` LightIdleClock
(light.py levels, profile defaults), `tests/hosted_host_profile_test.py` HostPanelTest (keys, defaults, bad values
refused, run.sh), `tests/touch_mt_test.c` (strip inert while idle), hosted `kn_gl` (registers -> channel words).

Verified 2026-12-01 (`build/evidence/idle-screen/as-built/`):
- QEMU, isolated session (seed, stock settings, ROM composed with the change): at 137.37 s ctl 9 -> 0, ctl 7 {60, 172} ->
  `partial display (Belle) panel rows 60..172`; LightsOff target 7 at ~141 s; the window shows only the clock band
  (`idle-qemu.png`); at 190.46 s the band moved to 65..177 with the minute (`idle-qemu-moved.png`); the Menu key ->
  ctl 8 `partial display (Belle) left` and the full lock screen (`woken.png`).
- Hosted VM (htest --phone --gl): the same ctl 9/7 sequence, the board's composed screen shows only the band
  (`hosted-idle.png`) and the GL channel carries PARTIAL 7 / 60 / 172. Two bugs found on the way, both with regression
  tests: the hosted test loader cut the board config at 510 chars (the 808's is 537: `d_display.rows=640` was lost,
  320 panel rows; tests/boardconfig_fits_test.py), and the hosted window (tools/hosted/phone.py) showed the GL frame
  over the board's partial composition (tests/oled_idle_test.py HostedWindow).
- Not yet seen on the Pixel's own panel (KMS idle path): see phone-services.md checklist row 3b.

## 5. Proposal (as written before the build)

Two separate facts, two places (docs/devices.md: no per-device literals in code):
- **The guest's protocol** (device profile): declare Belle's partial-mode controls on the d_display stand-in, e.g.
  `config = { partial = 0, partial_belle = 1 }` (ctl 7 = set {start,end,a3,a4}, 8 = leave, 9 = query). The stand-in
  programs the existing partial-mode state (QEMU `syborg_fb` PARTIAL_* registers; hosted hdisplay/hboard) and
  answers ctl 9 [I: value to settle from screensaver.exe's use of psdm ord4]. Same check for the N8/701/C6 Belle and
  Anna profiles (same r_display) [I]. Fix the model.toml comment.
- **The host panel** (host profile `platform/hosts/google-sargo.toml`, `[host] panel = "oled" | "lcd"`, plus
  `idle_brightness = N` for the band's backlight level; exported as HOST_PANEL / HOST_IDLE_BRIGHTNESS by
  `tools/hosted/device-bundle.py`). Rule in light.py / glserver: display light 0 while partial mode is active ->
  OLED: keep the panel powered (no DPMS), backlight at `idle_brightness`, compose only the band rows (everything else
  black, **key strip black**); LCD (or no partial mode): DPMS off as today. Leaving partial mode (ctl 8) or a lit
  display restores the full picture and the strip. The Pixel 3a is OLED [V: public spec]. QEMU's desktop window
  keeps showing the band as the N95 path already does (syborg_fb partial rendering).
- Partial state has to reach the host: hosted board -> GL channel (a new `GLCHAN_W_PARTIAL {start,end}` next to
  `GLCHAN_W_PANEL`) so glserver can decide; light.py then only sends "off" and glserver picks DPMS or band [I: design].

Files an implementation agent would touch: `src/standins/d_display/d_display.cpp` (ctl 7/8/9 behind the new key),
`models/nokia-808-rm807/model.toml` (+ other Belle/Anna profiles after a log check), `src/hosted/hdisplay.cpp` /
`hboard.cpp` (partial state -> GL channel), `src/hosted/glserver/glserver.c` + `syborg_gl_present.h` (band
composition, strip blackout, DPMS only for LCD), `tools/hostbridge/services/light.py`, `platform/hosts/google-sargo.toml`,
`tools/hosted/device-bundle.py`, docs (`docs/hostbridge/light.md`, `docs/hacks.md` H-light-sa/H-hwrm-hostbridge,
`docs/devices.md` host keys, phone-services.md checklist row 3).

Tests to add: a host-side decoder test for ctl 7/8/9 (like `tests/lightldd_salights_test.py`); in
`tests/hostbridge_test.py` the regression `test_808_idle_clock_not_blanked_on_oled_host` (partial active + display
off -> panel stays on, idle level) and `..._lcd_host_panel_off`, plus "partial left -> full picture";
`tests/device_py_test.py` for the new host keys (unknown panel value rejected); a glserver selftest frame check that
rows outside the band and the key strip are black in partial mode; a QEMU check (sydb session) that `SYBSTUB:
DisplayDriver partial display` appears at the screensaver.

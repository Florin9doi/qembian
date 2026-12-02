# Nokia C6-00 (RM-612)

S60 5th Edition (Symbian 9.4), BB5 RAPIDO, resistive single-touch 360x640 with a slide-out QWERTY.
Profile started 2026-11-29 from the 5800 XpressMusic (`models/nokia-5800-rm356`); values not re-checked on the
C6-00's own firmware carry `[5800]` in `model.toml`.

## Firmware

- `v_42.0.004` (sw.txt `v 42.0.004 12-01-12 RM-612`), ROM store `roms/RM-612/v_42.0.004/`.
- The package holds five product variants (`.vpl`); the profile uses 0597997 = RM-612_EURO_CIS_SOUTH_QW_BLACK:
  ROFS2 `V20` (languages: English, Russian, Ukrainian, ...), ROFS3 `C01`, UDA `uda_12` (277 MB FAT, factory C:).
  Other variants: V19 + uda_12 (Russia-Belarus), V06 + uda_1 (Turkey): `tools/device.py firmware-add
  nokia-c6-00-rm612 RM-612/v_42.0.004 --rofs2 19 --uda 12 --name ...` for one of them.

## Findings (2026-11-29)

- ROM header: multiple memory model at 0x80000000, kernel side ends 0x80263120, user window 0x802894A0 [V].
- Personality: EUser stub sequence and slow exec table identical to the 5800's (280 SWI sites, 246 handlers,
  0 differences) -> `sym94` unchanged [V]. `check.py` shows the same `Se9 F0a F0b` note as the 5800.
- Drives: the firmware's ESTARTCOMP.TXT is the 5800's layout (C: 6, E: 2, Z: 9/10/11) [V]; our map is the 5800's.
- Display: wsini.ini 360x640 at rotation 270, same as the 5800 [V]. Touch `rotate = 270` checked on the date
  query (tap "5" gives 5) [V].
- Kernel drivers: the 5800's set, with MEDMMC.PDD in place of MEDSD.PDD (declared missing).
- First boot: region, date, time, writing language, then the factory "Phone setup" app (End closes it) and an
  "Allow connection" query on the home screen. Idle milestone (101f8766/46 = 104) after the time query.
- Second boot from the seed: idle in 18.3 s, agent up (`tests/device-smoke.sh`: boot, agent, screen ok;
  Switch off skipped: no power menu, as on the 5800).
- `sospmmhandler.exe` panics "No PMM partition found from NAND" at 1.4 s on every boot; nothing waits on it so
  far. Do not arm `--catch-panics` without expecting this hit first (`sydb catch resume` continues).

## Trap: `sydb ui` during the first-boot region list

Asking `sydb ui` right after the region was chosen (the popup list closing) made startup.exe panic USER 44
(ETHeapFreeBadNextCell): the call stack has `UIPROBE.DLL` (CUiProbe::RunL -> operator delete) above a fault
handled by the probe's guard (`FaultHandler`) inside a redraw (aknskins, `CWindowGc::BitBltMasked`).
Reproduced twice; the same steps without `sydb ui` (fork of the snapshot) pass. Startup dies, so the first
boot is never recorded and the next boot asks again. Likely cause [I]: the probe's fault guard longjmps out of
a `DrawNow()` (TDumper::Drawn) in the middle of app/skin code, leaving the heap or cleanup state broken. Until
fixed, answer the first boot with taps and screenshots only. Seed: `build/seeds/nokia-c6-00-rm612`.

## Hacks

None of its own. Stand-ins as the 5800 (exyin touch, d_display panel mode, RAPIDO audio, accelerometer).

## Open

See `[status].open` in `model.toml`.

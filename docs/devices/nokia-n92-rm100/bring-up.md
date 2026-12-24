# Nokia N92 (RM-100) bring-up

Firmware V 5.0748.2.0.4. S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel on an OMAP1710. The core, ROFS and ROFX run
**unmodified** (no patched word, no replaced driver) on the Nokia E61i's board: read
[../nokia-e61i-rm227/bring-up.md](../nokia-e61i-rm227/bring-up.md) first; this page has only what differs.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia E61i".

## State (2026-12-25)

City / time / date queries, the **home screen** ("Offline"), the **Menu** grid, its Options and an item or folder of it; a second
boot from the kept flash goes straight to the home screen and Menu [V run].

    python3 eka1/tools/ngage_phone.py --model nokian92 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokian92 --flash FILE start  # a session

Not there: the camera, infrared, Bluetooth, the memory card, Wi-Fi traffic, network and SIM. Not checked: sound.

## The images

`tools/fiasco.py` on the flash files, `python3 -I eka1/tools/bb5_s60v3_core.py FIASCO_DIR eka1/rm100/core` for `ROM.bin`, then
`eka1/tools/rm227_nand.py eka1/rm100/core/nand.img --phone n92 --rofs F --rofx F`.
- The flash files' user area (`*userarea*`, a FAT image with preinstalled content) is not used: the phone formats C: itself.

## What differs from the E61i

| What | Nokia N92 |
|---|---|
| NAND | small pages (98/78, 8192 blocks); ROFS 0x12A0000, ROFX 0x3920000, C: 0x4800000 [V addresses; I which chip] |
| display | 240x320 behind a controller on SoSSI (below); the cover display on SPI device 3: 128x36, 16 bpp, DCS, from column 2 of the panel's memory [V run] (`nokia9500_cover.c`), the window's left picture |
| contacts (switch.dll's table) | GPIO 31 the lid (AE / AF, high = open), GPIO 32 the screen turned (AC / AD, high = turned) [V table, run]. The board: lid open, not turned; the window's "Close fold" button moves line 31 |
| Wi-Fi | the E61i chip model, no radio behind it |
| modem replies, secure ROM, clocks | the E61i's |

A contact can be moved while the phone runs: `ngage_sess.py -s NAME mon "qom-set /machine gpio-in LINE:LEVEL"` (GPIO lines only).

## Stalls

| Symptom | Cause |
|---|---|
| Main display black | it sends no write command (48): the pixels follow the window register (38) at once, as 32-bit words [V trace] (`Rm1Lcd.raw`; test rm100_window_draws_at_once) |
| Only the cover display on, keys dead | the lid read closed: line 31, not 10 [V] |
| Screens after the city list never drawn; the home screen stood still while the phone took keys | the driver reads the panels' status (DCS 09, bit-banged: clock MPUIO 1, data GPIO 46, selects MPUIO 2 and GPIO 44) and the controller's registers 14 / 24 and compares them with what it set (0xF80A894C, 0xF80B40FC); all answered 0, so it set both displays up again twice a second [V]. `nokia6630_dcs.h`; test rm100_panel_status_loop |

## Keys

Digits, `*` (keypad * or F7), `#` (keypad / or F8), arrows, Enter = select, F1 / F2 softkeys, F3 / F4 or Esc call / end, F5 Menu,
Backspace = C. Known by scan code only [doubt which side keys]: F9.. = A2 A3 AB B6 B7 B8 B9 BA E0 (`nokia6630_keys.h` `RM100_KEYS`).

## Open doubts

- [doubt] The home screen shows the headset sign: how the phone detects an accessory was not looked at.

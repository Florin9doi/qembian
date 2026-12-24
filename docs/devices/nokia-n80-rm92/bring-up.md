# Nokia N80 (RM-92) bring-up

Firmware V 5.0719.0.2. S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel on an OMAP1710. The core, ROFS and ROFX run
**unmodified** (no patched word, no replaced driver) on the Nokia E61i's board: read
[../nokia-e61i-rm227/bring-up.md](../nokia-e61i-rm227/bring-up.md) first; this page has only what differs.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia E61i".

## State (2026-12-25)

City / time / date queries, the **home screen** ("Offline"), the **Menu** grid, its Options and an item or folder of it; a second
boot from the kept flash goes straight to the home screen and Menu [V run].

    python3 eka1/tools/ngage_phone.py --model nokian80 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokian80 --flash FILE start  # a session

Not there: the camera, infrared, Bluetooth, the memory card, Wi-Fi traffic, network and SIM. Not checked: sound.

## The images

`tools/fiasco.py` on the flash files, `python3 -I eka1/tools/bb5_s60v3_core.py FIASCO_DIR eka1/rm92/core` for `ROM.bin`, then
`eka1/tools/rm227_nand.py eka1/rm92/core/nand.img --phone n80 --rofs F --rofx F`.
- The flash files' user area (`*userarea*`, a FAT image with preinstalled content) is not used: the phone formats C: itself.

## What differs from the E61i

| What | Nokia N80 |
|---|---|
| NAND | small pages (98/78, 8192 blocks); ROFS 0x12A0000, ROFX 0x3920000, C: 0x4800000 [V addresses; I which chip] |
| display | 352x416 behind a controller on SoSSI, as the N90 (`nokia6630_lcd.h` "Controller mode") |
| contacts (switch.dll's table) | MPUIO 1 (codes A8 / A9, active low) and GPIO 27 (E7 / E8, active high) [V table]; both rest low [doubt which of them is the slide] |
| Wi-Fi | the E61i chip model, no radio behind it |
| modem replies, secure ROM, clocks | the E61i's |

A contact can be moved while the phone runs: `ngage_sess.py -s NAME mon "qom-set /machine gpio-in LINE:LEVEL"` (GPIO lines only).

## Keys

Digits, `*` (keypad * or F7), `#` (keypad / or F8), arrows, Enter = select, F1 / F2 softkeys, F3 / F4 or Esc call / end, F5 Menu,
Backspace = C. Known by scan code only [doubt which side keys]: F9 = AB, F10 = BA (`nokia6630_keys.h` `RM92_KEYS`).

## Open doubts

- [doubt] The home screen shows the headset sign: how the phone detects an accessory was not looked at.

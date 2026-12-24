# Nokia N71 (RM-67) bring-up

Firmware V 4.0642.1.05. S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel on an OMAP1710. The core, ROFS and ROFX run
**unmodified** (no patched word, no replaced driver) on the Nokia E61i's board: read
[../nokia-e61i-rm227/bring-up.md](../nokia-e61i-rm227/bring-up.md) first; this page has only what differs.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia E61i".

## State (2026-12-25)

City / time / date queries, the **home screen** ("Offline"), the **Menu** grid, its Options and an item or folder of it; a second
boot from the kept flash goes straight to the home screen and Menu [V run].

    python3 eka1/tools/ngage_phone.py --model nokian71 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokian71 --flash FILE start  # a session

Not there: the camera, infrared, Bluetooth, the memory card, network and SIM. Not checked: sound.

## The images

`tools/fiasco.py` on the flash files, `python3 -I eka1/tools/bb5_s60v3_core.py FIASCO_DIR eka1/rm67/core` for `ROM.bin`, then
`eka1/tools/rm227_nand.py eka1/rm67/core/nand.img --phone n71 --rofs F --rofx F`.

## What differs from the E61i

| What | Nokia N71 |
|---|---|
| NAND | small pages (98/78, 8192 blocks); ROFS 0xA70000, ROFX 0x2270000, C: 0x3000000 [V addresses; I which chip] |
| display | 240x320 DCS panel on SoSSI; the cover display on SPI device 1: 98x70, 16 bpp, DCS [V run] (`nokia9500_cover.c`), the window's left picture |
| contacts (switch.dll's table) | GPIO 10 the lid (high = open), GPIO 44 a side key (E6) [V table]. The board: lid open; the window's "Close fold" button moves line 10 |
| Wi-Fi | none |
| modem replies, secure ROM, clocks | the E61i's |

A contact can be moved while the phone runs: `ngage_sess.py -s NAME mon "qom-set /machine gpio-in LINE:LEVEL"` (GPIO lines only).

## Stalls

| Symptom | Cause |
|---|---|
| Only the cover display on | the lid read closed [V] |
| The cover display set up again about twice a second | its status read answered 0, as on the N92 ([../nokia-n92-rm100/bring-up.md](../nokia-n92-rm100/bring-up.md)) [V] |
| Cover display: lower rows still show the start-up picture | seen once when the lid was closed, opened and closed within seconds of a boot; complete in the other runs [doubt: the phone's own drawing or ours] |

## Keys

Digits, `*` (keypad * or F7), `#` (keypad / or F8), arrows, Enter = select, F1 / F2 softkeys, F3 / F4 or Esc call / end, F5 Menu,
Backspace = C. Known by scan code only [doubt which side keys]: F9 = AA, F10 = BA (`nokia6630_keys.h` `RM67_KEYS`).

## Open doubts

- [doubt] The home screen shows the headset sign: how the phone detects an accessory was not looked at.

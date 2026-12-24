# Nokia N91 8GB (RM-43) bring-up

Firmware V 3.10.023. S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel on an OMAP1710. The core, ROFS and ROFX run
**unmodified** (no patched word, no replaced driver) on the Nokia E61i's board: read
[../nokia-e61i-rm227/bring-up.md](../nokia-e61i-rm227/bring-up.md) first; this page has only what differs.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia E61i".

## State (2026-12-25)

City / time / date queries, the **home screen** ("Offline"), the **Menu** grid, its Options and an item or folder of it; a second
boot from the kept flash goes straight to the home screen and Menu [V run].

    python3 eka1/tools/ngage_phone.py --model nokian91 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokian91 --flash FILE start  # a session

Not there: the camera, infrared, Bluetooth, the memory card, Wi-Fi traffic, network and SIM, the hard disk. Not checked: sound.

## The images

`tools/fiasco.py` on the flash files, `python3 -I eka1/tools/bb5_s60v3_core.py FIASCO_DIR eka1/rm43/core` for `ROM.bin`, then
`eka1/tools/rm227_nand.py eka1/rm43/core/nand.img --phone n91 --rofs F --rofx F`.

## What differs from the E61i

| What | Nokia N91 8GB |
|---|---|
| NAND | small pages (98/78, 8192 blocks); ROFS 0xB80000, ROFX 0x1F90000, C: 0x3000000 [V addresses; I which chip] |
| display | 176x208 DCS panel on SoSSI, as the 6630 |
| contacts (switch.dll's table) | GPIO 32 (EF / F0): low = keys locked; GPIO 31 (A8 / A9, active low) [V table, run]; GPIO 5 the hard disk's ready line. The board: 32 high, the rest low |
| Wi-Fi | the E61i chip model, no radio behind it |
| modem replies, secure ROM, clocks | the E61i's |

A contact can be moved while the phone runs: `ngage_sess.py -s NAME mon "qom-set /machine gpio-in LINE:LEVEL"` (GPIO lines only).

## Stalls

| Symptom | Cause |
|---|---|
| Keys dead, white screen | line 32 low: locked [V] |
| Stands still with GPIO 5 high | the phone then polls the second MMC controller (0xFFFB7C00) for its hard disk, which is not modelled; the line rests low = no disk [V] |

## Keys

Digits, `*` (keypad * or F7), `#` (keypad / or F8), arrows, Enter = select, F1 / F2 softkeys, F3 / F4 or Esc call / end, F5 Menu,
Backspace = C. Known by scan code only [doubt which side keys]: F9.. = A2 A3 AA B6 B7 B8 B9 (`nokia6630_keys.h` `RM43_KEYS`).

## Open doubts

- [doubt] The home screen shows the headset sign: how the phone detects an accessory was not looked at.

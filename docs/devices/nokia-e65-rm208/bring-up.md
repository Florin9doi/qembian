# Nokia E65 (RM-208) bring-up

Firmware V 4.0633.74.00. S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel on an OMAP1710. The core, ROFS and ROFX run
**unmodified** (no patched word, no replaced driver) on the Nokia E61i's board: read
[../nokia-e61i-rm227/bring-up.md](../nokia-e61i-rm227/bring-up.md) first; this page has only what differs.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia E61i".

## State (2026-12-25)

City / time / date queries, the **home screen** ("Offline") and the **Menu** grid; a second boot from the kept flash goes straight
to the home screen with the settings kept [V run]. 

    python3 eka1/tools/ngage_phone.py --model nokiae65 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokiae65 --flash FILE start  # a session

Not there: the camera, infrared, Bluetooth, the memory card, network and SIM. Not checked: sound.

## The images

`tools/fiasco.py` on the flash files, `python3 -I eka1/tools/bb5_s60v3_core.py FIASCO_DIR eka1/rm208/core` for `ROM.bin`, then
`eka1/tools/rm227_nand.py eka1/rm208/core/nand.img --phone e65 --rofs F --rofx F`.

## What differs from the E61i

| What | Nokia E65 |
|---|---|
| NAND | small pages (98/78, 8192 blocks); ROFS 0xB60000, ROFX 0x2860000, C: 0x3D00000, the E61i's [V addresses; I which chip] |
| display | 240x320 DCS panel on SoSSI, as the N73 |
| contacts | GPIO 31 the slide; the board keeps it high, open [I the level] (`gpio_high`) |
| modem replies, secure ROM, clocks | the E61i's |

## Keys

Numeric keypad, 6 x 6 lines (`RM208_KEYS`); by scan code only [doubt which]: F9.. F15 = A2 A3 AA E0 E1 E2 E3.

## Open doubts

- [doubt] The slide has no button in the window; `ngage_sess.py -s NAME mon "qom-set /machine gpio-in 31:0"` moves it, not tried.

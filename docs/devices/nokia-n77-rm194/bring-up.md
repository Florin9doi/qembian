# Nokia N77 (RM-194) bring-up

Firmware V 3.0820.21.0.1. S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel on an OMAP1710. The core, ROFS and ROFX run
**unmodified** (no patched word, no replaced driver) on the Nokia E61i's board: read
[../nokia-e61i-rm227/bring-up.md](../nokia-e61i-rm227/bring-up.md) first; this page has only what differs.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia E61i".

## State (2026-12-25)

City / time / date queries, the **home screen** ("Offline") and the **Menu** grid; a second boot from the kept flash goes straight
to the home screen with the settings kept [V run]. The second boot asked once about the Tutorial.

    python3 eka1/tools/ngage_phone.py --model nokian77 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokian77 --flash FILE start  # a session

Not there: the camera, infrared, Bluetooth, the memory card, network and SIM. Not checked: sound.

## The images

`tools/fiasco.py` on the flash files, `python3 -I eka1/tools/bb5_s60v3_core.py FIASCO_DIR eka1/rm194/core` for `ROM.bin`, then
`eka1/tools/rm227_nand.py eka1/rm194/core/nand.img --phone n77 --rofs F --rofx F`.

## What differs from the E61i

| What | Nokia N77 |
|---|---|
| NAND | small pages (98/78, 8192 blocks); ROFS 0x1120000, ROFX 0x3E20000 [V]; C: 0x4D00000 [I: the end of the largest variant, rounded up] |
| display | 240x320 behind the N92's kind of controller (window 38, then pixels at once) [V run] |
| Wi-Fi, TV receiver | none / not modelled |
| modem replies, secure ROM, clocks | the E61i's |

## Stalls

| Symptom | Cause |
|---|---|
| coloured noise on the display | its LCD DMA sends each 24-bit pixel as two 16-bit units, taken for RGB565; test `tests/nokia6630_lcd_ssi_test.c` [V run] |

## Keys

Numeric keypad, 5 x 7 lines (`RM194_KEYS`); by scan code only [doubt which]: F9.. F13 = A2 A3 BA E3 E6.

## Open doubts

- [doubt] The flash files' user area (`*userarea*`) is not used: the phone formats C: itself.

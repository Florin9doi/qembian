# Nokia E61 (RM-89) bring-up (own-kernel board)

Firmware V 3.0633.09.04. S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel on an OMAP1710. The core, ROFS and ROFX run
**unmodified** (no patched word, no replaced driver) on the Nokia E61i's board: read
[../nokia-e61i-rm227/bring-up.md](../nokia-e61i-rm227/bring-up.md) first; this page has only what differs.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia E61i".

## State (2026-12-25)

City / time / date queries, the **home screen** ("Offline") and the **Menu** grid; a second boot from the kept flash goes straight
to the home screen with the settings kept [V run]. This is the low-level board; the same phone on our own kernel is in [bring-up.md](bring-up.md).

    python3 eka1/tools/ngage_phone.py --model nokiae61 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokiae61 --flash FILE start  # a session

Not there: the camera, infrared, Bluetooth, the memory card, network and SIM. Not checked: sound.

## The images

`tools/fiasco.py` on the flash files, `python3 -I eka1/tools/bb5_s60v3_core.py FIASCO_DIR eka1/rm89/core` for `ROM.bin`, then
`eka1/tools/rm227_nand.py eka1/rm89/core/nand.img --phone e61 --rofs F --rofx F`.

## What differs from the E61i

| What | Nokia E61 |
|---|---|
| NAND | large pages (EC/A1, 1024 blocks), as the E60; ROFS 0xB80000, ROFX 0x2180000, C: 0x3D00000 [V addresses; I which chip] |
| display | 320x240 DCS panel on SoSSI, the same |
| keyboard | the E61i's with another row 0 and without its two extra keys (0xE0, 0xBA) [V table 0xF806C178] |
| modem replies, secure ROM, clocks | the E61i's |

## Keys

Letters and digits by position as on the E61i (`nokia6630_keys.h` `RM89_KEYS`); F6 = A3, F9 = AA, F10 = A2, F11 = E4 [doubt which keys].

## Open doubts

- None beyond the E61i's.

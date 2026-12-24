# Nokia E60 (RM-49) bring-up

Firmware V 3.0633.09.04 (`RM-049 v.03.06`). S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel. The core, ROFS and
ROFX run **unmodified** (no patched word, no replaced driver) on the Nokia E61i's board: read
[../nokia-e61i-rm227/bring-up.md](../nokia-e61i-rm227/bring-up.md) first; this page has only what differs.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia E61i".

## State (2026-12-24)

NOKIA logo, city / time / date queries (city list about 55 s after a first start), the **home screen** ("Offline") with the
tutorial question, the **Menu** grid; Calendar and its Options, Web, the Help folder, dialling digits; a second boot from the
kept flash goes straight to the home screen [V run].

    python3 eka1/tools/ngage_phone.py --model nokiae60 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokiae60 --flash FILE start  # a session

Not there: infrared, memory card, Bluetooth, Wi-Fi traffic, network and SIM (the phone has no camera).

## The images

`tools/fiasco.py` on the two flash files of the archive. `SOS*CORE` (header + data) holds the deflated core from 0x3D0 and, from
flash address **0xB80000** (0xA60000 into the part), the ROFS; the variant file is the bare ROFX at **0x2180000**. Neither
has the E61i's 0x400-byte header, and this mednand.pdd does not look for one [V].

- `eka1/rm49/core/ROM.bin`: the inflated core without its first 0x30 bytes, zero-filled to 0x1300000.
- `eka1/rm49/core/nand.img`: `eka1/tools/rm227_nand.py OUT --phone e60 --rofs F --rofx F`.

## What differs from the E61i

| What | E60 | Where |
|---|---|---|
| NAND | large pages: EC/A1, 1024 blocks x 64 pages x (2048 + 64); the driver's table (0x640189FC) has only such chips (EC / 2C / 98 A1) [V] | `nokia6630_nand.h` `large`, `eka1/tools/rm227_nand.py` `LARGE` |
| display | 352x416 behind a controller, `genericlcd_lcd.ldd` as on the N90 | `nokia6630_lcd.h` "Controller mode" |
| keys | 6 x 5 matrix, the numeric keypad; no GPIO lines modelled | `nokia6630_keys.h` `RM49_KEYS` |
| modem replies, Wi-Fi chip, secure ROM, UART1, clocks | the same | the E61i's page |

## Stalls

| Symptom | Cause |
|---|---|
| NOKIA logo for ever; only efile, domainSrv, EInfoServer, SecEnvInit and selftestserver run | EwSrv panics WSERV-INTERNAL 13: `Wsini.ini` is in the ROFS, which was never mounted, as the driver refused the board's small-page chip [V] |

## Keys

Digits, `*` (keypad * or F7), `#` (keypad / or F8), arrows, Enter = select, F1 / F2 softkeys, F3 / F4 or Esc call / end, F5 Menu,
Backspace = C, F6 = the edit key (0x12). Known by scan code only [doubt which side keys]: F9 = AA, F10 = A2, F11 = A3.

## Open doubts

- [doubt] The Menu key had no effect while the "view Tutorial later" note was up; it worked right after.

# Nokia N73 Music Edition (RM-133) bring-up

Firmware V 4.0839.42.2.1. S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel on an OMAP1710. The core, ROFS and ROFX run
**unmodified** (no patched word, no replaced driver) on the Nokia E61i's board: read
[../nokia-e61i-rm227/bring-up.md](../nokia-e61i-rm227/bring-up.md) first; this page has only what differs.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia E61i".

## State (2026-12-25)

City / time / date queries, the **home screen** ("Offline"), the **Menu** grid, its Options and an item or folder of it; a second
boot from the kept flash goes straight to the home screen and Menu [V run].

    python3 eka1/tools/ngage_phone.py --model nokian73 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokian73 --flash FILE start  # a session

Not there: the camera, infrared, Bluetooth, the memory card, network and SIM. Not checked: sound.

## The images

`tools/fiasco.py` on the flash files, `python3 -I eka1/tools/bb5_s60v3_core.py FIASCO_DIR eka1/rm133/core` for `ROM.bin`, then
`eka1/tools/rm227_nand.py eka1/rm133/core/nand.img --phone n73 --rofs F --rofx F`.
- The flash files' user area (`*userarea*`, a FAT image with preinstalled content) is not used: the phone formats C: itself.

## What differs from the E61i

| What | Nokia N73 Music Edition |
|---|---|
| NAND | small pages (98/78, 8192 blocks); ROFS 0x12A0000, ROFX 0x3920000, C: 0x4A00000 [V addresses; I which chip] |
| display | 240x320 DCS panel on SoSSI |
| contacts (switch.dll's table) | MPUIO 1 the lens cover (E7 / E8, active low = open) [V table, run]. The board: closed |
| Wi-Fi | none |
| modem replies, secure ROM, clocks | the E61i's |

A contact can be moved while the phone runs: `ngage_sess.py -s NAME mon "qom-set /machine gpio-in LINE:LEVEL"` (GPIO lines only).

## Stalls

| Symptom | Cause |
|---|---|
| Camera started by itself at every boot | the cover's "closed" level was set before QEMU's MPUIO reset, which cleared it [V]; test `tests/rm227_inputs_test.py` |

## Keys

Digits, `*` (keypad * or F7), `#` (keypad / or F8), arrows, Enter = select, F1 / F2 softkeys, F3 / F4 or Esc call / end, F5 Menu,
Backspace = C. Known by scan code only [doubt which side keys]: F9.. = A2 A3 BA E2 E3 E6 (`nokia6630_keys.h` `RM133_KEYS`).

## Open doubts

- [doubt] The home screen shows the headset sign: how the phone detects an accessory was not looked at.
- [doubt] SPI device 0 is written without a pause (8-bit words); what it is was not looked at, nothing waits for it.

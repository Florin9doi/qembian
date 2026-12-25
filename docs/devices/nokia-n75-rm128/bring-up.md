# Nokia N75 (RM-128) bring-up

Firmware V 20.1.172 (AT&T). S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel on an OMAP1710. The core, ROFS and ROFX
run **unmodified** (no patched word, no replaced driver) on the Nokia E61i's board: read
[../nokia-e61i-rm227/bring-up.md](../nokia-e61i-rm227/bring-up.md) first; this page has only what differs.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia E61i".

## State (2026-12-25)

City / time / date queries, the **home screen** ("Offline"), the **Menu** grid, folders, Options, Messaging, Address Book, dialling; the
**cover display** (clock; with the fold closed its own home screen). A second boot from the kept flash asks nothing [V run].

    python3 eka1/tools/ngage_phone.py --model nokian75 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokian75 --flash FILE start  # a session

Not there: the camera, infrared, Bluetooth, the memory card, network and SIM. Not checked: sound.

## The images

`tools/fiasco.py` on `.C00` (core) and `.V71` (variant), `python3 -I eka1/tools/bb5_s60v3_core.py eka1/rm128/fiasco/core eka1/rm128/core`,
then `python3 eka1/tools/rm227_nand.py eka1/rm128/core/nand.img --phone n75 --rofs eka1/rm128/core/rofs.bin --rofx FIASCO_V71/_pre@030a0000.bin`.
The `.U71` user area (a FAT image) is not used: the phone formats C: itself.

## What differs from the E61i

| What | Nokia N75 |
|---|---|
| NAND | small pages (98/78, 8192 blocks); ROFS 0x10A0000, ROFX 0x30A0000 [V]; C: 0x4900000 [I: the N73's address, less the 2022 sectors by which the user area's FAT volume is larger] |
| displays | two DCS panels on the SoSSI (`genericlcd_lcd.ldd`): 240x320 main and 128x160 cover. SoSSI register 04 bit 30 is the chip select, 1 = cover; pixels are 0x00RRGGBB in two 16-bit DMA units, low half first [V trace] (`nokia6630_soc.c` `lcd_selected`) |
| contacts (switch.dll's table) | GPIO 31 the lid (AE / AF, high = open) [V table, run]. The board: open; the window's "Close fold" button moves it |
| Wi-Fi | none |
| modem replies, secure ROM, clocks | the E61i's |

## Stalls

| Symptom | Cause |
|---|---|
| Main display black, the phone running | the N77's controller protocol was assumed; this driver sends plain DCS commands, to both panels over one bus [V] |

## Keys

Digits, `*` (keypad * or F7), `#` (keypad / or F8), arrows, Enter = select, F1 / F2 softkeys, F3 / F4 or Esc call / end, F5 Menu,
F6 Edit, Backspace = C. Known by scan code only [doubt which side or music keys]: F9.. = A2 A3 B6 B8 B9 BA E3 E6
(`nokia6630_keys.h` `RM128_KEYS`).

## Open doubts

- [doubt] The panels' MADCTL (36) is not applied: the driver sends D4 to both, which matches upright pictures here.
- [doubt] The home screen shows the headset sign, as on the N73.

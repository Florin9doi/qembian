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

Not there: the camera, infrared, Bluetooth, the memory card, Wi-Fi traffic, network and SIM. Not checked: sound.

## The images

`tools/fiasco.py` on the flash files, `python3 -I eka1/tools/bb5_s60v3_core.py FIASCO_DIR eka1/rm43/core` for `ROM.bin`, then
`eka1/tools/rm227_nand.py eka1/rm43/core/nand.img --phone n91 --rofs F --rofx F`.

## What differs from the E61i

| What | Nokia N91 8GB |
|---|---|
| NAND | small pages (98/78, 8192 blocks); ROFS 0xB80000, ROFX 0x1F90000, C: 0x3000000 [V addresses; I which chip] |
| display | 176x208 DCS panel on SoSSI, as the 6630 |
| contacts (switch.dll's table) | GPIO 32 (EF / F0): low = keys locked; GPIO 31 (A8 / A9, active low) [V table, run]; GPIO 5 the hard disk's ready line. The board: 32 high, 31 low, 5 high with a disk |
| Wi-Fi | the E61i chip model, no radio behind it |
| modem replies, secure ROM, clocks | the E61i's |

A contact can be moved while the phone runs: `ngage_sess.py -s NAME mon "qom-set /machine gpio-in LINE:LEVEL"` (GPIO lines only).

## Stalls

| Symptom | Cause |
|---|---|
| Keys dead, white screen | line 32 low: locked [V] |
| Stands still with GPIO 5 high | the phone then polls the second MMC controller (0xFFFB7C00) for its hard disk [V]: now there |
| NOKIA logo for ever, CPU busy, with the disk | MEDHDD.PDD asks eGMeter.dll for the accelerometer until it answers [V]: now there, below |
| "Hard drive" opens by itself at every start, "Battery low" | the phone's own check: SysAp writes `C:\HDD_NSI.TMP` when it is switched off properly; DiskUtilApp.exe scans the disk at the next start when the file is missing [V strings]. Closing the emulator is pulling the battery. [doubt] Why the battery is too low for the scan |

## The hard disk

An ATA drive behind SDIO commands on the second MMC controller (IRQ 74, DMA requests 54 / 55, ready line GPIO 5):
`nokia6630_hdd.h` has the registers and commands [V code], `nokia6630_hdd.c` the device. The phone mounts it as E:, one FAT32
volume without a partition table. The image is `PHONE.hdd` next to `PHONE.flash`, made by `eka1/tools/n91_hdd.py` when there is
none: 8 GB, sparse. `--fresh` keeps it. Look inside (phone stopped) with `mdir -i PHONE.hdd ::/`. The phone's files on it survive
a restart [V run].

The accelerometer that parks the drive in a fall is an LIS3LV02DL on I2C address 0x1D, its pin on GPIO 33 [I: registers and
self-test limits in eGMeter.dll]: `nokia6630_accel.h`; the phone lies still.

## Keys

Digits, `*` (keypad * or F7), `#` (keypad / or F8), arrows, Enter = select, F1 / F2 softkeys, F3 / F4 or Esc call / end, F5 Menu,
Backspace = C. Known by scan code only [doubt which side keys]: F9.. = A2 A3 AA B6 B7 B8 B9 (`nokia6630_keys.h` `RM43_KEYS`).

## Open doubts

- [doubt] The home screen shows the headset sign: how the phone detects an accessory was not looked at.

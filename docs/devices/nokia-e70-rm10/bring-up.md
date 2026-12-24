# Nokia E70 (RM-10) bring-up

Firmware V 3.0633.09.04. S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel on an OMAP1710. The core, ROFS and ROFX run
**unmodified** (no patched word, no replaced driver) on the Nokia E61i's board: read
[../nokia-e61i-rm227/bring-up.md](../nokia-e61i-rm227/bring-up.md) first; this page has only what differs.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia E61i".

## State (2026-12-25)

City / time / date queries, the **home screen** ("Offline"), the **Menu** grid, its Options and an item or folder of it; a second
boot from the kept flash goes straight to the home screen and Menu [V run].

    python3 eka1/tools/ngage_phone.py --model nokiae70 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokiae70 --flash FILE start  # a session

Not there: the camera, infrared, Bluetooth, the memory card, Wi-Fi traffic, network and SIM. Not checked: sound.

## The images

`tools/fiasco.py` on the flash files, `python3 -I eka1/tools/bb5_s60v3_core.py FIASCO_DIR eka1/rm10/core` for `ROM.bin`, then
`eka1/tools/rm227_nand.py eka1/rm10/core/nand.img --phone e70 --rofs F --rofx F`.

## What differs from the E61i

| What | Nokia E70 |
|---|---|
| NAND | large pages (EC/A1, 1024 blocks), as the E60; ROFS 0xB80000, ROFX 0x2180000, C: 0x3D00000 [V addresses; I which chip] |
| display | 352x416 behind a controller on SoSSI, as the N90 and E60 |
| contacts (switch.dll's table) | GPIO 9 the fold (AE / AF, active low = opened) [V table]. The board: folded, the upright phone; machine property `unfolded`, the window's "Unfold keyboard" button. Unfolded, the phone draws landscape, sideways on the panel; the window turns it |
| Wi-Fi | the E61i chip model, no radio behind it |
| modem replies, secure ROM, clocks | the E61i's |

A contact can be moved while the phone runs: `ngage_sess.py -s NAME mon "qom-set /machine gpio-in LINE:LEVEL"` (GPIO lines only).

## Stalls

| Symptom | Cause |
|---|---|
| NOKIA logo for ever | euart.pdd (0xF8086BFC) waits until UART3's MDR1 reads back; only UART1 had the OMAP registers [V]. `nokia6630_uartext.h`; test rm10_uart_mdr1_readback |
| First transfer to the keyboard controller never ends | its driver clears the I2C status by writing the bits back; QEMU's OMAP1 has the register read-only [V run]. Patch 0062 |
| The phone restarts when it is folded just after typing | a key tone's request (77 01) and its stop (77 07) were both answered 77 09 (ended); AudioServer.dll closed its stream twice, a null pointer in a system-critical thread [V: break at `Kern::Fault`, 0xF803C510]. `once` in `isi-replies-rm227.txt`; test rm10_two_tone_ends |

## Keys

Digits, `*` (keypad * or F7), `#` (keypad / or F8), arrows, Enter = select, F1 / F2 softkeys, F3 / F4 or Esc call / end, F5 Menu,
Backspace = C. Known by scan code only [doubt which side keys]: F9 = AA. The joystick is five GPIO lines (30, 33, 34, 35, 39) [V]; the other keys
are split between the 7 x 7 matrix and a controller on I2C address 9 (interrupt GPIO 15), with one table folded and one
unfolded: `nokiae70_kbd.h` has the tables and the protocol. Unfolded, the PC's letters, digits, punctuation, Tab, Shift,
Ctrl and Alt = Chr work; at the home screen letters dial digits, as on the phone.

## Open doubts

- [doubt] The home screen shows the headset sign: how the phone detects an accessory was not looked at.

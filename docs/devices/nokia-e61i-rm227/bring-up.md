# Nokia E61i (RM-227) bring-up

Firmware V 03.06 (`RM-227 v.03.06`). S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel. As the Nokia 5500, a
low-level board in the EKA1 boards' QEMU tree, not our kernel on the Syborg board: the core, ROFS and ROFX run **unmodified**
(no patched word, no replaced driver). The modem is a table of replies, as on the 6630 / N70 / N90.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia E61i".

## State (2026-12-24)

NOKIA logo, city / time / date queries, the **home screen** ("Offline"), the Welcome application and the **Menu** grid; Help,
Download!, Messaging, Notes and typing on the QWERTY [V run]. City list about 60 s after a first start.

    python3 eka1/tools/ngage_phone.py --model nokiae61i --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokiae61i --flash FILE start   # a session (no EKA1 catches or object lists)

The factory flash `eka1/rm227/core/nand.img` (git-ignored) is made once from the parts `tools/fiasco.py` extracts:
`eka1/tools/rm227_nand.py OUT --rofs-hdr F --rofs F --rofx-hdr F --rofx F`.

Not there: camera, infrared, memory card, Bluetooth, Wi-Fi traffic (the chip starts, there is no radio), network and SIM.

## The machine

The N70's OMAP1710 board (`nokia9500.c` `rm1_board_init`, `nokia6630_soc.c`) with a 64 MB SDRAM. The ROM is at physical
0x10100000 (VA 0xF8000000), peripherals 0xFFFBxxxx at VA 0x630Bxxxx. New or different here:

| What | Where |
|---|---|
| NAND 128 MB, Samsung XSR (BML / STL, mednand.pdd); programs and erases end with the ready interrupt, level-2 line 63 | `nokia6630_nand.h` |
| 320x240 DCS panel on SoSSI; window coordinates are 16 bits | `nokia6630_lcd.h` |
| Wi-Fi: Conexant CX3110x on McBSP2 as SPI; irq GPIO 61 | `nokia6630_wlan.c` |
| QWERTY matrix 8 x 7 and five active-low joystick lines | `nokia6630_keys.h` `RM227_KEYS` |
| UART1's OMAP registers (MDR1) for the Bluetooth driver | `nokia9500.c` `e61i_uart1_ext` |
| the secure ROM's services | `nokia6630_secrom.c` |
| 19.2 MHz crystal, PLL on | `nokia9500.c` `e61i_osc_ops`, `e61i_pll_reset` |

## Stalls, in order

| Symptom | Cause |
|---|---|
| C: never formatted | the NAND's ready interrupt was missing: the driver sleeps until it comes [V] |
| picture 64 pixels wide | only the low byte of the window coordinates was used [V] |
| `Kern::Fault` "MsTickIsr: ISR took longer than one ms" after about a minute | a host stall between writing the next tick and checking it: the timer now waits for the check (H-rm227-mstick) [V] |
| start-up stops, everybody waits for WlanServer | MCBSPSPI.DLL refuses the Wi-Fi chip's clock (-5) while the PLL reads as off [V] |
| Startup keeps the logo in system state 213 | its state 8 needs a definite SIM state: `09 C0` answered `C1 00 06` (no card), not the N70's 01 [V] |
| the whole phone stops at the first home screen | bc02_uart1 writes UART1's MDR1 and spins until it reads back; QEMU's UART has no such register [V] |
| Menu opens empty and stays so | MenuDRMPlugin starts DRMHELPERSERVER and waits on its semaphore for ever; RightsServer gives up after 30 tries because PA_CRYPT cannot run (-18) without the secure ROM [V] |

## Keys

Letters as typed; host digits press the letter key that carries the digit (R T Y U = 1 2 3 *, F G H J = 4 5 6 #, V B N M = 7 8
9 0). Enter = select, Tab = the keyboard's Enter, F1 / F2 softkeys, F3 / F4 or Esc call / end, F5 Menu. Known by scan code only
[doubt which]: F6 = A3, F10 = A2, F9 = AA, F11 = E4, F12 = E0, F13 = BA.

## Open doubts

- [doubt] The joystick's five GPIO lines: which is which direction (KP 2 4 5 6 8 here); the arrows use the matrix.
- [doubt] PA_CRYPT commands 0A / 0B as seal / unseal; only 0C was seen in a run.
- [doubt] Unanswered modem requests that nothing visible waits for: 43 07, 31 11, 31 06, 09 DE, 09 BA, 08 07, 5A 0D, DB 01, DB 05,
  D7 09, 94 00, 02 06, 02 18, 19 01.

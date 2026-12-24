# Nokia E50 (RM-170) bring-up

Firmware V 07.36 (`RM-170 v.07.36`). S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel. The phone is the
[Nokia 5500](../nokia-5500-rm86/bring-up.md)'s sibling, not the E60's: one ARM926 on Nokia's RAPGSM runs Symbian and the modem
software ISASW together. It uses the 5500's board (`src/qemu-ngage/hw/arm/nokia5500.c`, `ThPhone rm170`) and the flash runs
**unmodified** (no patched word, no replaced driver). Read the 5500's page first; only the differences are here.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia 5500".

## State (2026-12-24)

Boots to the S60 home screen and a stable Menu [V run]. First boot: city list after about 50 s, time, date, home screen
("Offline"). Second boot from the kept flash: home screen with no questions within about 30 s; Menu, the Tools folder, Options and
Contacts open. The clock is wrong after a restart (see Open doubts).

    python3 eka1/tools/ngage_phone.py --model nokiae50 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokiae50 --flash FILE start   # a session (no EKA1 catches or object lists)

The factory flash `eka1/rm170/core/flash.img` (git-ignored) is made once: `python3 -I eka1/tools/rm170_flash.py OUT
RM170p_0736.C01 RM170p_0736.L14 RM170_EMEA.U01`. A phone is two files: `NAME.flash` (164 MB) and `NAME.flash.retu`.

Not there, as on the 5500: camera, infrared, Bluetooth, memory card, sound output, network and SIM, power key.

## What differs from the 5500

| | 5500 | E50 |
|---|---|---|
| 0x00000000 | 32 MB NOR | 32 MB NOR: NOLO, modem storage, ISASW, the core ROM image at 0x381000 (runs in place at 0xf8000000) [V] |
| 0x04000000 | a second NOR | Samsung MuxOneNAND, 1 Gbit, 2 KB pages: `medusii.pdd` [V address and commands; I size, ID 0x0030] |
| C: | in the second NOR (`medlfs.pdd`) | the OneNAND's partition 8, through Samsung's XSR / STL |
| panel | 208x208 | 240x320, the same command set and status check |
| keypad | 6 x 5 lines | 5 driven x 7 sensed lines |

Drivers and kernel are otherwise the same or nearly so (a size-by-size comparison of the modules).

## The OneNAND

The board uses the N800's OneNAND model (`nokian800_onenand.c`) with 1024 blocks. The driver polls the chip (no interrupt is
bound [V]). The flash files give the ROFS (0) and ROFX (0x1300000), partition 4. The XSR's own tables are not in them, since the
phone's flasher writes them; `rm170_flash.py` makes them as `medusii.pdd` reads them: pool blocks `LOCKPCHD` and `ULOCKPCH` in
the last two blocks (0xf8066244), signature sector 0, partition table sector 2, block maps 4 and 6, every unit a pair of
equal sectors with a "valid" bit in the spare area (0xf806600c) [V]. The E60's driver has the same layout.

C: starts blank and the driver formats it. The flash files' C: image (a bare FAT volume, `RM170_EMEA.U01`) is not used: it
would have to go through the STL first. [doubt] What it holds that a blank C: lacks was not looked at.

## Stalls

| Symptom | Cause |
|---|---|
| NOKIA logo for minutes, CPU idle | GPIO line 10 is the memory card switch, high = no card (`epbusmv.dll` 0xf8094acc [V]). It read low, so every look at drive E: waited about 4.5 s for a card that never answered, and the application scan makes many |
| after a minute or so idle no key works, notes stay, the screen saver's clock stands still, for seconds to minutes | `power.dll` adds the time left of the tick to a long sleep as an unsigned number (0xf808673c); the emulated CPU came there more than one tick late, the sum wrapped and the next tick was minutes away. The board shows the tick at most one tick overdue (`TH_TICK_LATE`) [V run] |
| C: formatted again at every start, so the city, time and date were asked each time | the real chip writes a 3-byte ECC into the spare area when it programs a sector (bytes 8-10); the model left them 0xff. The STL gives its block headers an odd number of ones so that both bits of every ECC pair differ, and drops a header where they do not as an interrupted write (0xf80631f4 [V]). The model now computes the ECC (`nokian800_onenand_ecc.h`, test `tests/nokian800_onenand_ecc_test.c`) [V run] |
| the phone's clock runs up to four times too fast when idle | the timer block 0x20040100 runs at 8192 Hz, not 32768 [V for the kernel's sleep counter 3: 0xf8086780; I for the modem's counter 2] |

The first power.dll row and the clock are the 5500's as well (same `power.dll` code), fixed in the shared board. Everything else of the 5500's bring-up (self-test wires, DSP answers, FM radio, Retu, panel status) held unchanged.

## Keys

`ekeyb.dll`: key = driven line * 7 + sensed line; driven GPIO 4, 5, 7, 0, 12, sensed 1, 2, 3, 8, 9, 6, 11; scan codes at
0xf805b7e1 [V]. Host keys as the 5500's (Enter select, F1/F2 softkeys, F5 Menu, F6 Edit, F3/F4 or Esc send/end, arrows, F7 `*`,
F8 `#`). Three side keys are known by scan code only [doubt which]: F9 = A3, F10 = AA, F12 = A2. After a few idle
seconds the screen saver takes the first key press.

## Open doubts

- [doubt] The 5500's: the clock over a restart, and the values of Retu taken from the N95.
- Idle CPU use: `power.dll`'s idle loop polls the interrupt controller (0xf8086948) instead of halting whenever the modem
  software or a due tick forbids sleep [V]; that is what the host pays for on both phones.
- [inferred] The order of the bit pairs inside the OneNAND's ECC bytes, from the data sheets; the driver only compares the two bits
  of a pair. The chip's ECC over the spare area itself (bytes 11-12) is not written; nothing was seen to read it.
- [I] Which spare byte marks a valid pool unit (3 or 5): both are set.

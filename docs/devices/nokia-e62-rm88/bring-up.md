# Nokia E62 (RM-88) bring-up

Firmware V 18.06.17. S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel. Like the [Nokia 5500](../nokia-5500-rm86/bring-up.md)
and the [E50](../nokia-e50-rm170/bring-up.md) it has one ARM926 on Nokia's RAPGSM for Symbian and the modem software ISASW
together, not an OMAP. Same board (`src/qemu-ngage/hw/arm/nokia5500.c`, `ThPhone rm88`), flash **unmodified**. Read those pages
first; only the differences are here.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia 5500".

## State (2026-12-25)

City / time / date queries, the **home screen** ("Offline") and the **Menu** grid; a second boot from the kept flash goes straight
to the home screen with the settings kept [V run]. Media, Notes and typing in it work (the flash files are the Portuguese variant).

    python3 eka1/tools/ngage_phone.py --model nokiae62 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokiae62 --flash FILE start  # a session

Not there: camera, infrared, Bluetooth, memory card, sound output, network and SIM, power key.

## The images

`python3 -I eka1/tools/rm170_flash.py OUT rm88_18.06.17.c00 rm88_18.06.17.V201`: NOR + OneNAND as the E50, ROFX at 0x1200000.

## What differs

| What | Nokia E62 |
|---|---|
| display | 320x240 DCS panel |
| keyboard | the E61's keys behind a controller at address 9 of the first I2C bus, interrupt on GPIO 17 (`nokia5500_e62_kbd.h`); punctuation sits elsewhere than on the E61 [V] |
| NOR | ID 0x22FE, the only 32 MB Samsung chip its NOLO knows (0x37cc) [V] |
| OneNAND | the driver waits for the chip's interrupt pin (GPIO 0, rising edge) after an erase; the E50's polls [V] |
| card switch | GPIO 14 high = no card [V line, epbusmv.dll 0xf808766c; I the level] |

## Stalls

| Symptom | Cause |
|---|---|
| NOLO stops, "ThunderVariant 20000243" | the NOR ID [V] |
| reset with reason 0x18 (DevSync's timer) | the set-up entry for the DSP has type 0x08, not the 5500's 0x18, so the stand-in never sent its first message [V] |
| the keyboard driver reads for ever | the controller must give its type and version in four bytes after a reset; test `tests/nokiae62_kbd_test.c` [V] |
| NOKIA logo for ever, EStart fatal 0x11 | the format of C: never ended: no OneNAND interrupt [V] |
| comma, dot and the like gave other characters | the E61's key positions were used; keys are now found by the driver's scan code [V run] |

## Keys

The PC's letters, digits and punctuation keys by scan code; what the symbols give is up to the phone's language. Softkeys and the
rest as the E61. After a few idle seconds the screen saver takes the first key press.

## Open doubts

- [inferred] The controller's type (3): the first with the driver's later key table; older types were other boards.
- The E50's: the clock is wrong after a restart, idle CPU use.

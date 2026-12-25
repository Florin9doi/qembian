# Nokia 3250 (RM-38) bring-up

Firmware V 04.60. S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel. Like the [Nokia 5500](../nokia-5500-rm86/bring-up.md)
and the [E50](../nokia-e50-rm170/bring-up.md) it has one ARM926 on Nokia's RAPGSM for Symbian and the modem software ISASW
together, not an OMAP. Same board (`src/qemu-ngage/hw/arm/nokia5500.c`, `ThPhone rm38`), flash **unmodified**. Read those pages
first; only the differences are here.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia 5500".

## State (2026-12-25)

City / time / date queries, the **home screen** ("Offline") and the **Menu** grid; a second boot from the kept flash goes straight
to the home screen with the settings kept [V run]. The Menu's Options and Web (Bookmarks) open.

    python3 eka1/tools/ngage_phone.py --model nokia3250 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokia3250 --flash FILE start  # a session

Not there: camera, infrared, Bluetooth, memory card, sound output, network and SIM, power key.

## The images

`python3 -I eka1/tools/rm86_nor.py eka1/rm38/core/nor.img CORE.fpsx VARIANT.fpsx`: two NOR chips as the 5500. The LFFS image
(C:'s factory content) is not used [doubt what it holds].

## What differs

| What | Nokia 3250 |
|---|---|
| display | 176x208 behind an older serial port: everything goes through +0x10, and +0x04 says what it is (bits 0-17 bytes - 1, bit 18 a parameter, bit 31 pixels by DMA); one word a pixel; command 0x32 sets the window (y0 x0 y1 x1) [V run] |
| I2C controllers | version 0x31; its modem software takes 0x21, 0x22, 0x31 and 0x32 (63371f84) [V] |
| battery type | Retu ADC channel 1 = 0x300; it takes 0x288 and up for a battery (6336f66a, 63370a24) [V] |
| card switch | GPIO 14 high = no card [I the level] |

## Stalls

| Symptom | Cause |
|---|---|
| reset with reason 0x0d | the battery type reading, then the I2C version, both above [V] |
| reset with reason 0x18 (DevSync's timer) | the set-up entry for the DSP has type 0x08, not the 5500's 0x18, so the stand-in never sent its first message [V] |
| black screen | the older display port, above [V run] |

## Keys

`ekeyb.dll`'s table on the 5500's lines [V]. Five keys by scan code only [doubt which; the music keys of the turned keypad among
them]: F9 = B6, F10 = FE, F11 = B7, F12 = B8, F13 = B9. The keypad's turn itself is not modelled.

## Open doubts

- The 5500's and E50's: the clock over a restart, idle CPU use.

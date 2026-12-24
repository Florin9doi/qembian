# Nokia 5500 Sport (RM-86) bring-up

Firmware V 04.60 (`RM-086 v.04.60`). S60 **3rd Edition**, Symbian **9.1**, Nokia's own **EKA2** kernel (moving memory
model). Unlike the repo's other EKA2 phones it does not run on our kernel and the Syborg board: this is a low-level board of
the phone's own chip, in the EKA1 boards' QEMU tree, and the flash runs **unmodified** (no patched word, no replaced driver).

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia 5500".

## State (2026-12-24)

NOKIA logo, start-up animation, first boot (city, time and date queries, then "Start Tutorial?"), the **home screen**
("Offline") and the **Menu** grid with its folders, Options menus and Contacts [V run]. First boot takes about 40 s to the city
list, a second boot from the kept flash about 40 s to the home screen, with no question. No kernel fault or reset in
several boots, each with key presses through folders and applications.

    python3 eka1/tools/ngage_phone.py --model nokia5500 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokia5500 --flash FILE start   # a session (no EKA1 catches or object lists)

The factory flash `eka1/rm86/core/nor.img` (git-ignored) is made once: `python3 -I eka1/tools/rm86_nor.py OUT CORE.fpsx
VARIANT.fpsx ...`. A phone is two files: `NAME.flash` and `NAME.flash.retu` (what the power chip's backup battery keeps).

Not there: camera, infrared, Bluetooth, memory card, FM radio, sound output (the DSP is a stand-in: playback runs in time but
goes nowhere), network and SIM, power key, vibration, motion sensor.

## The machine

One ARM926 on Nokia's RAPGSM ("thunder") runs both Symbian and the modem software ISASW, as a partner OS inside the same
kernel (`sisa.ext`): there is no second CPU to emulate and no modem reply table. No datasheet: `src/qemu-ngage/hw/arm/nokia5500.c`
is modelled from the code and describes each block with its evidence.

| Physical | What |
|---|---|
| 0x00000000, 0x04000000 | two 32 MB Samsung NOR chips; C: and the modem's storage (PMM) are written back to the flash file |
| 0x08000000 / 0x10000000 | SRAM / 64 MB SDRAM |
| 0x20022200 | LCD port, 208x208, MIPI DCS commands, pixels by DMA |
| 0x20030700 | CBUS: device 1 Retu (clock, ADC, SIM timer), device 2 a second power chip |
| 0x20031cd4..0x20031dc8 | GPIO; the keypad matrix is 0x20031cf4..0x20031da0, line 0xc8 |
| 0x20032200, 0x20032300 | I2C: FM radio (ISASW), camera (`campdd`) |
| 0x20040100 | timers; 0x20040280 software interrupts and the DSP doorbells; 0x20040780 DMA |
| 0x20100000 | trace port: `RM86_XTI=FILE`, decoded by `tools/cmt/xti.py` |
| 0x40000000 | interrupt controller |

ISASW code runs at flash offset + 0x63100000. It is a close relative of the N95's modem software, so
`docs/research/n95-cmt-emulation.md`, `n95-cmt-mdi-protocol.md` and `tools/cmt/*.map` apply almost word for word.

## Stalls, in order (the later ones)

| Symptom | Cause |
|---|---|
| reset 0x18 | the DSP's "I am here" (0xDA) sent 1 ms after the configuration: too early; 20 to 400 ms work [V] |
| white screen, modem state 8 (self-test failed) | the self-tests look for signals that come back over wires on the board (GPIO, MBUS) |
| reset 7 ("spinning task") | ISASW waits for ever for the FM radio on I2C: 0x10 and 0x11 must answer |
| reset 0x16 (a freed block freed again) | the DSP self-test E6/03 was not answered: gone with the reply [V run; the path from one to the other was not traced] |
| MmfAudioServer dies, aamdaif.dll 0xf84b8922 | F3/33 at offset 12 is a status, 0 = OK; the N95's reply has 2 there |
| MmfAudioServer dies, address 0x4000 into a buffer | the audio buffer (F3/31) must be a multiple of the stream's 5 ms unit (0x780): 0x3c00 |
| `FAULT: ISIMultiplexer` | "played" (F3/35) answered at once: the audio server span. Half a ring (20 ms) is played first |
| screen black for a moment every few seconds | the driver checks the panel's status (DCS 09) against its own settings and sets the panel up again when they differ; it read 0 [V code, V run: gone with the real status] |
| keys dead and clock wrong after some idle time (seen on the E50, same `power.dll`) | the tick more than one tick overdue, and 0x20040100 at 32768 instead of 8192 Hz: [E50](../nokia-e50-rm170/bring-up.md) "Stalls"; not run on the 5500 since |
| time and date asked at each boot | Retu registers 5 and 6 are kept by the backup battery; ISASW stores a fingerprint of them |

## Keys

`ekeyb.dll`: key = (sense line - 5) * 5 + drive line, scan codes at 0xf8153cd5 [V]. Host keys as the N70's (Enter select,
F1/F2 softkeys, F5 Menu, F6 Edit, F3/F4 or Esc send/end, arrows, F7 `*`, F8 `#`). Four keys are known by scan code only
(volume, music, voice... [doubt] which is which): F9 = A3, F10 = B6, F11 = B5, F12 = A2.

## Open doubts

- [doubt] The clock runs on over a restart, but shows the chip's own time (host UTC) in the chosen city's zone, dated from
  2006-09-01, not the time typed at the first boot. The phone was always stopped by ending QEMU, never by its own power-off,
  which is probably when the offset is stored.
- The idle phone uses about half a host core: the idle loop polls the interrupt controller ([E50](../nokia-e50-rm170/bring-up.md)) [V on the E50].
- [I] Battery and temperature readings, Retu's type and status words: the N95's values.

# Nokia 9000 / 9000i Communicator bring-up

The PDA side of the Nokia 9000 (RAE-1N) and 9000i (RAE-1Ni) Communicator: GEOS 3.0 on an x86 "E3G" chip (a 386
core with a 386EX-like expanded I/O map). Not Symbian: the board is in `src/qemu-ngage` because it shares the
build and the EKA1 tooling's habits. It runs on `-M nokia9000` (`src/qemu-ngage/hw/i386/nokia9000.c`), built
into `build/qemu-ngage/build-i386/qemu-system-i386` by `scripts/build-qemu-ngage.sh`. The phone (CMT) side is a
separate MCU on a serial link and is not emulated.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred, **[doubt]** open.

## State (2026-12-04)

9000 "gp1048da" image: the BIOS, TrueFFS, ROM-DOS and GEOS boot. On a blank phone the board first triggers the
service factory format (H-n9k-format). Then the start-up wizard runs (Home country, Date, Time, User data, Start)
and the **Telephone** application opens ("No contacts", Enter number / Recent calls / Settings). The keyboard
works: typing, arrows with auto-repeat, and the command buttons F1–F4. The status pane shows "PHONE OFF" and an
empty battery.

9000i "l663spa" image (Spanish): the same board and boot. It formats the blank flash and reaches the Spanish
start-up wizard ("País propio"). Its display runs at 2 bits a pixel (below). It needs E3G revision 2 or more
(below), else printing and infrared stop in "Error interno". Both phones print over IR to
`eka1/tools/ngage_irsend.py --printer` (Notes > Print > Start; the 9000i needs a printer picked under Impresoras
first) [V: 2026-12-04, the 9000 sends PCL, the 9000i PostScript for an HP LaserJet 5MP].

```sh
scripts/build-qemu-ngage.sh                    # also builds build/qemu-ngage/build-i386/qemu-system-i386
python3 eka1/tools/ngage_phone.py --model nokia9000 [--phone NAME] [--fresh]     # or nokia9000i
python3 eka1/tools/ngage_sess.py -s NAME --model nokia9000 --flash FILE start      # no crash catches (x86)
build/qemu-ngage/build-i386/qemu-system-i386 -M nokia9000,flash=PHONE.flash \
    -bios "../roms/9000-9110/9000 - gp1048da"
build/qemu-ngage/build-i386/qemu-system-i386 -M nokia9000,flash=PHONE.flash \
    -bios "../roms/9000-9110/9000i - l663spa"
```

The tools take the dumps from `../roms/9000-9110/` (`eka1/tools/ngage_run.py` MODELS).
- Window keys: the host QWERTY; F1–F4 are the command buttons; F5–F12, Page Up/Down and Insert reach the
  unidentified keys.
- The session's gdb commands (regs, objects, stack) are ARM/EKA1 only.

`flash=FILE` is the phone's own 6 MB file (the CS0, UCS and CS1 chips). It is made from the 4 MB `-bios` dump on
first use, and the user data is kept in it. Hacks: [../../hacks.md](../../hacks.md) "Nokia 9000".

## Boot chain [V]

1. General Software Embedded BIOS (10/30/96) at the top of the UCS chip (the reset jump at its end).
2. M-Systems TrueFFS-BIOS 3.2.21 ("Nokia (Eval Board) Socket Services"). It mounts the CS1 chip as drive A:. Its
   MTD only accepts the ID 0x0089 / 0x66A0 (28F016SV).
3. Datalight ROM-DOS from a ROM disk: FAT12 with 128-byte sectors at UCS chip offset 0x100000 (0x3F00000), drive B:.
4. `AUTOEXEC.BAT`:
   - With 069 + 002 + 033 held it runs `TF.BAT`, which asks for 011 and then runs `TFOK.BAT`
     (`TFORMAT.COM 1 /Y`, then reboot).
   - Otherwise it starts GEOS with `b:\geoworks\loader.exe`.

## Memory map [V]

| Address | What |
|---|---|
| 0x0000000 | DRAM 2 MB; A0600–AFFFF the LCD buffer |
| 0x0200000 | DRAM roll-over: the DRAM under B0000–FFFFF |
| 0x3A00000 | CS1 flash (28F016SV, 2 MB): TrueFFS A:, blank on a new phone, not in the dump |
| 0x3C00000 | CS0 flash: GEOS (dump bytes 0–2 MB) |
| 0x3E00000 | UCS flash: BIOS, GEOS, ROM disk (dump bytes 2–4 MB) |
| 0xFC000000 | mirror of the 64 MB A25:0 space (the reset fetch) |

The chip-select unit is at F400 + 8n (386EX layout: ADL, ADH, MSKL with bit 0 = enable, MSKH).
- Set 0 is the UCS chip and matches every address after reset.
- Set 1 is CS0, set 2 is CS1.
- Set 4 maps the UCS chip at C0000–FFFFF (XIP).

Four EMS windows: B0000 / B4000 / B8000 / BC000, page registers FC18 / FC1A / FC1C / FC1E = physical address >> 14.

## Expanded I/O (F000–FFFF)

| Port | Meaning |
|---|---|
| F400–F43F | chip selects [V] |
| F822 low nibble | E3G revision: we return 3 for both phones. Below [V: what reads it; doubt: the real values] |
| F863 bit 2 | test-mode pin, high = normal. Low makes AUTOEXEC run DOSTEST [V] |
| F873 bits 6/7 | input pins. With both low GEOS stops at "Internal error"; we read 0xC0 [V: the error; I: the pins' meaning] |
| F900 / F901 | CRTC index / data; R12:R13 = start address 0x600 [V] |
| F902 | LCD bytes a line: 0x140 (9000), 0xA0 (9000i) [V] |
| F906 bit 6 | LCD panel on [V] |
| F906 bits 1:0 | LCD depth: 2 = 4 bpp (9000), 1 = 2 bpp (9000i) [V] |
| F910–F924 | grey dither patterns [I] |
| FC18–FC1F | EMS page registers [V] |
| FC30 / FC32 / FC34 / FC36 / FC38 | keyboard matrix, below |
| FCA2–FCAE | power manager: FCA2 watchdog kick (0xD429), FCA6/A8/AA wake masks, FCAC wake reason, FCAE 0x80 = sleep [I] |
| 0x92 | A20 and reset (port 92) [V] |

Standard PC parts: an i8259 pair, an i8254 PIT, an MC146818 RTC and two ISA UARTs (COM1, COM2).
- COM2 (IRQ3) is the CMT link [I: GEOS's driver at DA5F:00C3]. The board gives it no backend: the phone side
  stays silent (PHONE OFF), and nothing in printing needs it [V].

The CMT link's framing, read from GEOS (the receive loop at d819:0031) [V: code; I: the meaning of the types]:
- A frame is `[len] [h0] [h1] [len data bytes] [xor of all the bytes before]`.
- h0 below 40h is a frame type; 40h + t acknowledges type t, with h1 = the sequence number; 80h + t is type t
  asking for an ACK.
- The PDA sends types 1–5 (as 81h…), the CMT types 6–10. The PDA takes ACK 46h with the sequence.
- Type 6 goes to the response mailboxes (b5b4:0c61), types 7–9 to a callback (via c128:05bc), type 10 is link
  control.
- Data looks like `[group] [id] [len] …`, e.g. `0b c5 03`, `0b d6 05 00 00` [I].


## E3G revision and machine type

GEOS's kernel makes its machine type from the revision in F822h's low nibble [V: 9000i ROM 0x1FBE72]. SysGetConfig
(c128:9dec) returns it in DH (AL = the config flags, DL = 3, the processor):

| Revision | Machine type |
|---|---|
| 0, 1 | 0Ch (0Dh while F873h bit 7 is low) |
| 2 | 0Eh |
| 3 and up | 10h |

What depends on it in the 9000i [V: code]:
- **The serial / IR port's power.** Opening a serial port (the driver at dba7:077c, DI = 14h) powers the device on
  through the power driver (d956:0533), which calls the hardware library e4d6:00da. For device 4 (SIO0, the IrLAP
  port) e4d6:0109 asks SysGetConfig and accepts only 0Eh or 10h. Otherwise it calls c128:01d1, the fatal "Error
  interno… quite la batería". With revision 0 this stopped Print (and every IR use) on the 9000i. The 9000's
  driver does not ask, so the 9000 runs with 0.
- **The baud divisor.** The serial driver (ROM 0x2dc425) doubles its divisor on 0Eh, unless the ini key
  `[serial] doublespeed` says otherwise. The BIOS's baud constants also differ for revision 2 (ROM 0x2ff635 /
  0x13bb0d). So revision 2 means a UART clock twice as fast [I].

The board returns revision 3 for both phones: it passes the 9000i's power check and keeps revision 0's clock
paths, and the 9000 boots and prints with it as with 0 [V: 2026-12-04]. QEMU's 16550
ignores the divisor, so 2 would also work today. Which one a real 9000i has: [doubt].

Tracing tip: code in the EMS windows (B0000–BFFFF) is remapped all the time, so a static disassembly of a Bxxx
segment shows the wrong module. Dump the memory at the breakpoint itself. Fixed code at C0000–FFFFF is at ROM offset
linear + 0x200000.

## Keyboard [V]

The matrix:
- FC30 = columns, active low. FC32 = the columns' output enable.
- FC34 = 10 rows, low = pressed. The bits above them read 1.
- Service tools name a key "0CR" (column, row).

The interrupt is IRQ1. GEOS's IRQ1 handler E2A6:012E scans `FC30 = ~(1 << column)`. It takes the scan code from
`table[column * 10 + highest pressed row bit]`; the table is at DS:036F, 0x3FAB1AF in the ROM.

FC38 sets the mode:
- **BF:** waiting for a key. A key in an enabled row (FC36) raises IRQ1.
- **F5:** after a key-down, GEOS installs a rescan routine as the IRQ1 handler (E2A6:02C1, via E341:04E3 →
  C109:A059 with AX = 1).
  - The rescan routine counts the ticks for key repeat.
  - It puts BF back once every row reads idle.
  - The tick's rate is not known; the board uses 16 ms [I].

Scan codes are PC/XT codes; GEOS's own PC layout table (0x3FAAEC4) turns them into characters. F1–F4 are the four
command buttons, top to bottom: F1 is the wizard's OK [V]. The other function and navigation codes (F5–F12,
0x49 / 0x51 / 0x52 / 0x59) have not been identified one by one [I].

## LCD [V]

640 × 200 from A0600, 4 or 2 bits a pixel by F906 bits 1:0, with F902 bytes a line. The board draws it only while
F906 bit 6 is set.
- 4 bpp (the 9000): 320 bytes a line. The low nibble is the left pixel; 15 is black.
- 2 bpp (the 9000i): 160 bytes a line, read as 16-bit words. The odd byte holds the word's left four pixels, the
  lowest bits of each byte first; 3 is black. Only this order draws both the text and the borders sharp.

## Infrared

SIO0 (3F8h) is RS-232 or the infrared port: F3F8h bit 0 [I: the BIOS's IR service writes F3F8h |= 05h to send and
|= 03h to receive, and clears F866h bit 4 (the transceiver's power [I]) meanwhile]. GEOS puts IrLAP on its port 4
(`[irlap] port = 4`) [V: ROM]. The board's IR port (`nokia9_irport.c`) sends SIO0's bytes over the IR link while
bit 0 is set (`ngage_irlink.c`: `-M nokia9000,irda=udp:…`, else the 2nd `-serial`; the CMT's SIO1 has no backend).

```sh
python3 eka1/tools/ngage_phone.py --model nokia9000 --phone ir-1 --irda a     # the other phone: --irda b
python3 eka1/tools/ngage_irsend.py --printer                                   # an IR printer for the phone
```

GEOS opens the port only when a job starts. On the 9000i that needs the revision above, else the power driver
stops it in "Error interno" before F3F8h is ever written.

## Debug switches

| Env | Effect |
|---|---|
| `N9000_LCD=1` | draw the frame buffer even while the panel is off |
| `N9000_KBDLOG=1` | log every key-matrix state change and IRQ1 level to the `-D` log |

Unmodelled addresses and ports go to a logging catch-all ("n9000:" lines, `-d unimp`). It logs the first 16
accesses per address, and reads return the last value written.

## Open doubts

- [doubt] The real E3G revisions (F822): the 9000 runs with any, the 9000i needs 2 or more; both get 3. And the
  meaning of the F873 pins.
- [doubt] FC10–FC16: purpose unknown (kept as plain registers).
- [doubt] The rate of the keyboard rescan tick (16 ms chosen).
- [doubt] The CMT link: the messages (framing above), the PHONE OFF state, the battery level (shown empty).
- [doubt] F3F8h's bits (IR mode, direction) and F866h bit 4 (inferred from the BIOS's IR service).

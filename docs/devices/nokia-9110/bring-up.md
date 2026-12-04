# Nokia 9110 / 9110i Communicator bring-up

The PDA side of the Nokia 9110 (RAE-2) and 9110i (RAE-2i) Communicator: GEOS 3.0 on an AMD Élan SC450 (a 486 core
with the ÉlanSC400 family's system logic). Not Symbian: the board is in `src/qemu-ngage` like the 9000
([../nokia-9000/bring-up.md](../nokia-9000/bring-up.md)). It runs on `-M nokia9110`
(`src/qemu-ngage/hw/i386/nokia9110.c`) in `build/qemu-ngage/build-i386/qemu-system-i386`. The phone (CMT) side is
not emulated.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred, **[doubt]** open.

## State (2026-12-04)

9110 "uk608" image: the BIOS, Embedded DOS 6-XL, AUTOEXEC and GEOS boot to the start-up wizard ("Home country"),
16 greys, the clock running.
- A new phone first gets the service format (H-n9110-format). It reaches the wizard ~40 s after power-on.
- Keys work in GEOS: the wizard's list, digits and F1 = OK [V]. They need VBB (the CMT's power, CSC A7h bit 4) to
  read 1, IRQ1 as one edge per byte, and the host-key remap in `e9_key_event`.
- 9110i "uk704": the same, to the wizard.
- **"Internal error" after the format: fixed [V: runs].** GEOS's CMT driver (DA4C:06EC) finds the phone side off,
  asks for power (PWRONx pulse) and then polls the power state only for 3 × 2 ticks before FatalError 0Dh ("Internal
  error. Remove the battery to reboot."; GEOS then carries on). The state comes from the power library (segment
  D994): a 5 s timer (D994:0906) reads VBB (A7h bit 4) and a charger bit and sends change notifications (D994:0168,
  bit 2 = CMT on, bit 3 = off) to callbacks; the CMT driver's (DC62:0000) sets its flag [4Eh]. With VBB 64 ms after
  PWRONx the poll lost on every fresh 9110i boot; VBB now follows in 5 ms.
- **The CMT link (open).** The phone side talks to GEOS over COM2 at 115200 baud: `1E dst src type len16 payload
  [pad] xor_even xor_odd`, GEOS = 28h, CMT = 00h; the payload ends with "frames to come" and a sequence byte (40h | n);
  type 83h carries messages `id_hi id_lo inner_len data…` [I]. Without ACKs GEOS sends each frame 7 times. The
  receive dispatcher is DA4C:1024: type 7Fh from 00h = ACK (payload: acked type, seq), else seq bit 6 must be set,
  bit 7 clear = ACK wanted; it handles types 84h, 0Ah, 82h, 83h, F3h, F4h (reassembly of 83h/84h at DA4C:16C0).
  - The stand-in (`nokia9110_cmt.c`) ACKs every frame [I: the ACK format; not yet seen accepted, GEOS had sent no
    frame by 100 s of a fresh boot].
  - After the wizard's last OK, "Unable to start the application "Phone": The application is already open" and an
    empty screen followed; gone with the 5 ms VBB [V: the owner, 2026-12-04; I: the Phone application waited on the
    same "CMT on" state].

```sh
python3 eka1/tools/ngage_phone.py --model nokia9110 [--phone NAME] [--fresh]     # or nokia9110i
build/qemu-ngage/build-i386/qemu-system-i386 -M nokia9110,flash=PHONE.flash -bios "../roms/9000-9110/9110 - uk608.bin"
```

`flash=FILE` is the phone's own 6 MB file (the ROM1, ROM0 and RFD chips), made from the 4 MB dump on first use.

## Boot chain [V]

1. General Software Embedded BIOS 4.0 (01/13/00) at ROM0 chip offset F0000 (dump 0x2F0000). The reset vector is at
   the top of the chip (dump 0x3FFFF0).
2. Embedded DOS 6-XL from ROM disks: MAINDISK (dump 0x300000, drive D:) and LANGDISK (dump 0, drive C:,
   `SPLASH.PKG`, `SCXIP\LOADER.EXE`). B: is the RFD flash disk (ROMCS2). `COMSPEC=D:\TINYCMD.COM`.
3. `AUTOEXEC.BAT`:
   - `pre 0` shows the splash.
   - `kbd 069 023 033 pre 1` asks whether to format; F1 runs `nokiafmt b`.
   - Then it sets up `B:\NOKIA` and runs `C:\SCXIP\LOADER.EXE` (GEOS).
   - On a blank B: GEOS stops with "cannot load geos.geo (or cannot find geos.ini)".
   - `:REBOOT` is `pre 5`, which switches off through APM. The BIOS then reads port EFh, a soft reset.

## Memory [V]

Parallel 64 MB spaces: DRAM (2 MB), ROM0 (XIP1, dump 2–4 MB), ROM1 (XIP2, dump 0–2 MB), ROM2 (RFD, 2 MB).
- At reset, F0000–FFFFF and 3FF0000–3FFFFFF go to ROM0.
- CSC 21h: C/D/E/F segments to ROM0, or to their DRAM shadow (bit 5). Bit 3 turns off the boot vector.
- MMS A (B0000, CSC 32h/33h) and B (100000, 34h/35h). GEOS banks its XIP code through window A.
- **MMS C–F on the SC450 are a CSC bank, not the SC400's PC Card registers:**
  - CSC 2Bh[1:0] selects the window.
  - 2Ch / 2Eh = start / stop SA19:12.
  - 2Dh bit 7 = on.
  - 36h/37h = offset in 4 KB pages, added modulo 64 MB.
  - Devices in 31h.
  - [I: window F BE000 + 3942h pages = 3A00000, the RFD; 2Fh is 0, meaning unknown.]
- Frame buffer: DRAM at gfx 4Dh:4Fh[1:0] (B0000). Its 16 KB pages appear at B8000 when 4Fh[6] is set.

## Keyboard [V]

The matrix:
- C7h = 8 columns (0 = driven low). C8h/C9h = rows 0–13, low = pressed. C9h[6] = ROW14/SUS_RES (the lid).
- Service names are "0 column row": TINYCMD's `kbd 069 023 033` drives columns 6, 2, 3.

The BIOS's NMI handler (F000:B4F0) does the scanning:
- A key press raises an NMI (91h[4], NMI selected by 98h[3]). The handler scans and starts the keyboard timer
  (C6h = 4, 91h[5]).
- On the timer NMI it debounces (a key must be down in two scans) and converts the key with the table at
  F000:B4F2: `code = table[row * 8 + column]`, PC set 1, bit 7 = an E0 key; row 9 = Shift.
- It queues the code, posts it through C3h (port 60h + IRQ1), and sends the next one on the output-buffer-read NMI.
- NMI_DONE is 9Dh[1].

Host keys are taken by their PC scan code (`e9_matrix`). Hold a key for at least ~30 ms.

## LCD [V]

640 × 200, linear flat-mapped mode (CSC DDh[1]). Depth is set by DEh[5:4]: the BIOS uses 1 bpp, GEOS 4 bpp. The most
significant bits hold the left pixel. Grey remap 44h–4Bh when 43h[0] is set; DEh[3] inverts. The board draws while
DDh[2] and gfx 50h[7] are set (`N9110_LCD=1` draws regardless). The greys are drawn in the 9000's green-grey
(a look, not measured).

## Other

| Port / register | Meaning |
|---|---|
| 200h–206h | an ADC [I]: 201h status, 203h/204h samples; 206h an LCD contrast value from them [I] |
| EFh (read) | soft reset: the CPU restarts, CSC kept, 21h[3] cleared [V] |
| CSC E5h[0] | termination latch busy: reads 0 [V] |
| CSC 72h | pin states: bit 4 SUS_RES = lid [I] |

## Infrared

UART1 (3F8h) is RS-232 or the infrared port: CSC EAh bit 0 (SELDEVICE) picks IrDA, bit 1 = 0 slow-speed SIR [V:
register manual]. GEOS's serial driver writes EAh = 01h / 21h for its port 4 (COM3), where `[irlap] port = 4` puts
IrLAP [V: ROM]. In IrDA mode the board's IR port (`nokia9_irport.c`) sends UART1's bytes, the raw SIR stream, over
the same link as the ARM phones (`ngage_irlink.c`: `-M nokia9110,irda=udp:…`, else the 2nd `-serial`); otherwise
they go to the 1st `-serial`. High-speed mode (1.152 Mbit/s, DMA) is not modelled: GEOS does not use it [I].

```sh
python3 eka1/tools/ngage_phone.py --model nokia9110 --phone ir-1 --irda a     # the other phone: --irda b
python3 eka1/tools/ngage_irsend.py --printer --out prints/                       # or a printer on end b
```

PC link (`ngage_irsend.py --protocol rfsd`, System > Infrared activation > Activate; the phone is IrLAP primary):
- The script ends each session by closing the IrCOMM LSAP and asking the link down (RD on the phone's poll, UA to its
  DISC) [V: run, 2026-12-05]. Before, it left silently: the phone polled the dead link (RR every 0.5 s) until its
  40 s link-disconnect threshold, ignored a new script meanwhile, and Cancel hung on the same wait (regression test
  `RfsdExitLeavesPhonePolling`).
- [doubt] After a session the phone stays on "Connecting over IR..." and never discovers again; it answers our XID
  but offers no IrCOMM in its IAS, so the PC cannot connect either. Each session needs Cancel, then Activate
  [V: runs]. Unknown whether a real 9110 does the same, or whether PC Suite ends the session with a command we
  do not send.
- [doubt] Cancel takes 40-60 s even with no link left ("Cancelling operation..."); no CMT frame goes out meanwhile.

An item's Transfer via IR works phone to phone [V: the owner, 2026-12-04]. Printing to `ngage_irsend.py --printer`:
GEOS's PostScript driver gives a .ps (rendered with Ghostscript), its PCL driver 300 dpi monochrome raster (.pcl,
rendered to .png).

## Debug switches

| Env | Effect |
|---|---|
| `N9110_LCD=1` | draw the frame buffer even while the panel is off |
| `N9110_KBDLOG=1` | log host keys and port 60h/64h traffic to the `-D` log |
| `N9110_KEYS=069,023,033` | hold keys ("0CR") from power-on for 8 s |

## Open doubts

- [doubt] The CMT link's message set: the frames GEOS sends and the replies it needs (above); whether the ACK
  format is right; the real VBB delay after PWRONx.
- [doubt] CSC 2Fh (MMS C–F high bits?), the 200h ADC, the lid polarity.

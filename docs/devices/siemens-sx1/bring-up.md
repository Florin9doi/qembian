# Siemens SX1 bring-up

Firmware: SX1 SW **15** (core ROM 07.10.2004), International variant (UK English, German, Italian), from the Siemens
service tool `SX1_International-uk-de-it_15_0001_service.exe`. Series 60 1.2, Symbian 6.1, EKA1, on a TI OMAP310
(ARM925T) with a TI Calypso modem behind a GSM 07.10 mux on UART2. Runs on `-M siemens-sx1`, a board of its own
(`src/qemu-ngage/hw/arm/siemens_sx1*.c`) on QEMU's OMAP310.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred.

## State (2026-11-30)

Boots to the **S60 home screen in English** (Radio / Video soft keys, the date in the status pane) with no faults:
start-up screen, the time and date queries on a first boot, home. The keypad (with the two direct keys on F6/F7) and
the main menu work; Messages opens. C: is kept (`flash=`), and so is the clock: a time or date set on the phone comes
back at the next boot (H-sx1-clock), and the second boot asks for nothing.
Window and debug session:

```sh
python3 eka1/tools/ngage_phone.py --model sx1 [--phone NAME] [--fresh]
python3 eka1/tools/ngage_sess.py -s NAME --model sx1 [--flash FILE] start --catch pabt,dabt,fatal
```

Hacks: [../../hacks.md](../../hacks.md) "Siemens SX1". Tests: `python3 tests/sx1_board_test.py` (QEMU patches, board
set-up, the reply table; a 40 s boot when `eka1/sx1/flash.rom` and the QEMU build exist) and `tests/sx1_modem_test.c`
(mux FCS, reply-table lines, the clock request and reply; build line in the file).

## Files (git-ignored)

| What | Where |
|---|---|
| flash files | Update tools `SX1_International-uk-de-it_{06,07,15}_0001_update.exe`, service tools `SX1_International-uk-de-it_15_0001_service.exe` |
| extraction (`python3 -I eka1/tools/sx1_extract.py ../roms/SX1/SX1_International-uk-de-it_15_0001_service.exe eka1/sx1`, then `python3 -I eka1/tools/rom_manifest.py eka1/sx1`) | `eka1/sx1/`: `files/` (the tool's files as stored), `flash.rom` (the 32 MB NOR, the board's `-bios`), `ROM.bin` (the 16 MB ROM as the kernel sees it), `manifest.json`, `files.json`, `output/` |
| owner's phone | `build/ngage/phones/sx1.flash` (+ `sx1.flash.clock`) |

## Update and service tools [V]

A Win32 program ("SX1 UpdateTool V. 2.04") whose overlay (after the last PE section) holds a file table and the files:
record 0 (0x2E4 bytes) +0x04 magic 0xABCDABCD, +0x24 "ep55k1", +0xD8 file count; records 1..n (0x2E4 bytes) +0x000
name, +0x19A type, +0x2B0 offset from the overlay, +0x2B4 size. In the service tools the whole overlay (table and
files) is XORed with the tool itself: overlay byte n with exe[n % overlay offset]; decoded, the core and ROLF equal
the same build's update files byte for byte.

| Type | File | Flash |
|---|---|---|
| O_IMG | `07102004-K1_core.img`: a 0x100-byte "EPOCARM ROM" header + the ROM (base 0x50000000) | 0x0000000, 15 MB |
| O_VARIANT | `*_z2.plf`: VARI_image, the ROM's last MB (languages, its root directory) | 0x0F00000 |
| O_IBOOT (service) | `ibootcore_1_8.plf`: TI iBoot, 12 sections (.intvecs, .boot, .text ...; .data is RAM) | 0x1000000 |
| O_ROLF | `*_rolf.plf`: ROLF_image | 0x10A0000 (flasher address 0x040A0000) |
| O_LFFS (service) | `K1_cdriv_cd_new_fsy.plf`: LFFS_image, a factory C: | 0x1420000, 0x3E0000 bytes |
| E_BIN | `SX1_15.xbz`: the Calypso modem firmware ("Siemens Mobile Phones Signature File") | not in this flash |

.plf: magic `01 10 97 00`, +0x04 u16 section count, sections from 0x40, each a 0x80-byte header (+0x00 name, +0x24
size, +0x28 flasher address) and its bytes; one trailing byte. Flasher addresses 0x04xxxxxx are the NOR's upper 16 MB
(0x04000000 -> 0x01000000) [V: where ROLF sits in the dump].

Against the dump, a service-tool flash differs only in the variant, ROLF and C:, in block 0 bytes 0x40..0xAB (boot
state words the bootstrap writes on the first boot after flashing), one byte placing iBoot's .symstring, and 6 bytes at
0x1060000. The update tools have no iBoot or C:.

## Hardware as the firmware uses it

| Piece | What | How it was found |
|---|---|---|
| SoC | OMAP310 (ARM925T), SDRAM 32 MB at 0x10000000 [I: size] | bootstrap memory set-up |
| flash | Intel CFI, 16-bit, 32 MB, 128 KB blocks; IDs 0x89/0x880D [I]; read-while-write (the kernel reads a block's protection register while running XIP from the chip); 64-byte write buffer (medflash.pdd's buffer) [V]; upper 16 MB also at CS1 (the international LFFS driver mounts ROLF / C: at 0x040A0000; the Russian one at 0x010A0000) [V] | prefetch abort after Read ID; LFFS stalls |
| modem | UART2, OMAP UART mode (EFR in configuration mode B), GSM 07.10 basic mode via emux_k1.csy: AMUX::1NN = DLCI NN | euart2.pdd, emux_k1.csy |
| keypad | MPUIO matrix, 7 scan steps x 5 rows; step 0 = the direct keys 0xAA / 0xAB [V: ekeyp] (voice / camera [I]) | ekeyp.dll |
| display | OMAP LCDC, 176x220, 16 bpp; videodriver.dll enables LCD_EN for one frame per update (the panel keeps the image) | videodriver.dll |
| I2C | chips at 0x60 and 0x32 (power: epower.dll) [I: parts] | epower.dll's traffic |
| RTC | OMAP RTC (the kernel sets it to 2004 at boot); the phone's clock comes from the modem (09 03) | DsyReqHandler.dll |
| GPIO | GPIO 4 must be high after reset (the bootstrap waits for it) [I: meaning] | bootstrap loop |

## Modem protocol [V]

| DLCI | User | Content |
|---|---|---|
| 0 | emux | mux control |
| 1-3 | PHONETSY.TSY / Atelier | AT commands (+ Siemens `^S...`) |
| 4 | DsyReqHandler.dll | DSY IPC: 6-byte header type, group, function, status, len16 LE, then data. Phone request 0, modem reply 1 [I], modem indication 2, phone reply 3 (status 0x30); replies taken with status 0x30 or 0xFF |
| 5 | SiemensK1DSY.dsy | indications from the modem (the phone acks them with type 3) |
| 6 | SoundDevice.mda | audio requests; an empty reply `{1, group, func, 0, 0, 0}` is taken |

Frames: FCS over address, control and length (UIH too). Reply layouts come from DsyReqHandler's parser for each
request (addresses in `src/qemu-ngage/sx1-ipc-replies.txt`). Known requests: 09 03 the modem clock (7 u16 LE: s, min,
h, day, month 1.., year, day of week), 09 09 set it (the same + 1 byte), 09 02 a bool read at start-up (1 = the DSY
never reads 09 03 and Startup asks the time at every boot) [I meaning], 03 06 / indication 03 00 SIM state (7 = ready
for Startup), 06 00 a bool sent when Settings opens. The kernel's crash path sends 02 0F with the dead process's name.

## What it took (in boot order)

| Stall | Cause | Fix |
|---|---|---|
| bootstrap waits | GPIO 4 low | raised after reset |
| bootstrap takes the flash-mode path | 32-bit MPUIO reads returned 0 (every key held) | patch 0032 |
| prefetch abort at 0x51000000 | no read-while-write | flash partitions |
| first boot after flashing: data abort | an unaligned status LDR at 0x42 with SCTLR.A set, MMU off | patch 0042 (H-sx1-align) |
| epower.dll waits | OMAP I2C never set XUDF | patch 0033; logging I2C chips |
| kernel seconds loop | RTC read back stale after the kernel set it (year 2104) | patch 0034 |
| emux recursion (stack overflow) | UART TX completions lost: the kernel's dispatcher reads IIR first; no EFR bank | patch 0036, FCS over the length byte |
| DSY reads garbage time | empty 09 03 | the clock reply |
| Starter panic -1, PhEng 9 | NOR writes overwrote data (KErrCorrupt in CommDB) | patches 0037-0039, 0041 |
| start-up screen stays | DSY start-up conditions | 09 02 / 09 06 replies, indications on DLCI 5, SIM state again later |
| blank display | LCD_EN on for one frame | patch 0040 |
| C32exe dies | a bare OK to `AT+CRSM=178` | `+CRSM: 106,130` for every other SIM file |
| DevSound -IpcCom 2 (Settings) | no SoundDevice replies | empty OK on DLCI 6 |
| CbsServer panic -1 (3x per boot) | EF SST (6F38) "not found": its broadcast subsession open failed | an SST with CBMI (H-sx1-sim) |
| international flash: LFFS polls for ever | ROLF / C: at CS1 | the CS1 alias |
| time query at every boot | 09 02 = 1 | 09 02 = 0, the modem clock kept (H-sx1-clock) |

## Open

- PHONETSY reads SIM files 6F45, 6F46, 6F16, 6F42, 6FC6 and gets "not found"; no network registration indications
  beyond the AT answers; no sound (DLCI 6 is answered empty), no camera, no MMC.
- Not identified: the I2C chips, the real meaning of most group 09 values, whether the NOR is one chip or two.
- `tests/ngage-boot-check.py` not run for the other OMAP1 boards since patches 0034, 0037, 0038 (not opt-in).

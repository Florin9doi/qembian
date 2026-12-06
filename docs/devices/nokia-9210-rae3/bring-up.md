# Nokia 9210 Communicator (RAE-3) bring-up

Firmware V 4.13 (`RAE33004.130` + a language file `RAE33004.13x`, December 2001). Series 80 1st edition, **Symbian
6.0** (the only Symbian OS version with no phone here before it), EKA1, TI925T core on a Nokia ASIC with no public
datasheet. The board is modelled from the phone's own code, as the P910i's was.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred.

## State (2026-11-20)

**The Series 80 Desk** on `-M nokia9210` (`src/qemu-ngage/hw/arm/nokia9210.c`), from the phone's own unmodified ROM:
first boot ~95 s to the first-boot wizard (Home city, Time and date, My contact card, "Startup completed"), then the
Desk; a second boot from the kept DataFlash (C:) goes straight to the Desk in under a minute. The inner 640x200
screen, the QWERTY keyboard, the command buttons and the application keys work: Desk, Telephone (its directory,
"No contacts"), Messaging (Inbox, Outbox, Drafts, Sent), Internet, a note typed on the Desk. Evidence:
`build/evidence/rae3/01-home-city.png` .. `09-note-typed.png`.

Not modelled: the cellular side's radio (cmt.ext runs on this CPU; its DSP is a boot-handshake stand-in, no network,
no SIM), sound, the cover display and keypad (phone side), the memory card (the door reads open: no card),
the serial port, the RTC: the kernel keeps time in RAM only and starts every cold boot at its own default
(01/01 10:10); the board gives it the host's UTC time instead (H-rae3-rtc, 2026-11-29: the Desk clock and Control panel
> Date and time show the host's date, the time with the Home city's offset). The phone's own source, cmt.ext's CCONT
RTC, is not modelled.

    python3 eka1/tools/ngage_phone.py --model nokia9210 --phone NAME [--fresh]   # the window (C: kept in build/ngage/phones/NAME.flash)
    python3 eka1/tools/ngage_sess.py -s NAME --model nokia9210 --catch pabt,dabt,undef --flash FILE start   # a debug session

Keys: the QWERTY as typed (letters, digits, Enter, Backspace, Space, Esc, Tab, arrows, Shift, Ctrl, Alt = Chr,
CapsLock, comma, full stop, slash); **F1-F4 the command buttons beside the screen (F1 = the top one, OK)**; F9 Menu,
F10 Help; F5 Desk, F6 Telephone, F7 Messaging, F8 Internet, F11, F12, Insert, Delete the other application keys.
Scripts: hold keys >= 300 ms (`mon 'sendkey e 400'`): QEMU's default 100 ms press is lost between two keyboard
scans about half of the time.

Prepare the image once (git-ignored):

    mkdir -p eka1/rae3_rom && (cd eka1/rae3_rom && unzip /path/to/Rae3_mcu_v4.13.zip)
    python3 -I eka1/tools/rae3_extract.py eka1/rae3_rom/RAE33004.130 eka1/rae3/core/ROM.bin --lang eka1/rae3_rom/RAE33004.13X
    python3 -I eka1/tools/rom_manifest.py eka1/rae3/core
    python3 -I eka1/tools/port_exports.py eka1/rae3/core/ROM.bin eka1/rae3/core/files.json eka1/rae3/core/analysis/user-exports.tsv

## Files (git-ignored) and their SHA-256

| What | Where | SHA-256 |
|---|---|---|
| owner's archive | `Rae3_mcu_v4.13.zip` (the main file, 21 language files, Phoenix .ini/.pp/.gen/.wug/.trc) | `cc3cbfb06d87e34a51552029878ff8c00f6f9ad4a91a14a038bbaa2d7513d4fe` |
| core ROM (VA 0x50000000, 0xBD0000 bytes, 684 files) + the PPM behind it (0x10200 bytes, "MPPV 04.13") | `eka1/rae3/core/ROM.bin` (0xBE0200 bytes; + `files.json`, `output/rom/manifest.json`, `analysis/user-exports.tsv`) | built by `rae3_extract.py` |
| factory C: (DataFlash, 8192 x 528 bytes) | `eka1/rae3/core/DataFlash.bin` | `rae3_extract.py --lang` |
| Ghidra inputs and decompilations | `build/evidence/ghidra-rae3/` (`ekern.c`, `Medata.c`, `epbus.c`, `ecust.c`, `ekeyb.c`, cmt.ext windows) | |
| screenshots | `build/evidence/rae3/` | |

Ghidra: the MCP (port 8089) was down during this bring-up; everything went through headless Ghidra,
`tools/ghidra/rawdec.sh BIN BASE OUT.c [arm|thumb] [ENTRY...]` (`LISTING=1` also writes the disassembly listing).

## Step 1: the container and the ROM [V]

The files are the DCT3-era Phoenix container ("DCTL", "LINDA ALGORITHM", the 0xA2 header of `eka1_extract.py`) with a
record type of its own (`eka1/tools/rae3_extract.py`, test `eka1/test_rae3_extract.py`):

| Record | Layout | Content |
|---|---|---|
| 0x19 | type, u24 sector, u16 device (1 or 8), u24 word address, checksum, u24 size, header checksum | two 8-bit lanes: even bytes chip A, odd bytes chip B; the word address is the chip offset |
| 0x14 | type, u32 bus address, checksum, u24 size, header checksum | plain bytes |

The EKA1 core ROM is chip A of device 1 (ROM 0..4 MB), chip B of device 1 (4..8 MB), then device 8 chip A from offset
0x24DE00 (ROM 0x800000) continued by the 0x14 records at bus 0x02000000 + X (ROM 0x800000 + X from 0x9D0100). Read as
one stream the data looked like Thumb with its opcode bytes in two lanes; one lane alone had the ROM header (base
0x50000000, size 0xBD0000, root 0x5089AAAC). Mapping device 8 from its offset 0 left 26 files blank; the right offset
came from Calicovw.app's image header. The PPM (product profile "MPPV 04.13": the cellular side's texts and
character tables) sits right behind the ROM's size at bus 0x023D0000 (ROM 0xBD0000..0xBE0200); until 2026-12-06 the
extractor cut it off and the board showed erased flash there.

The language file is more than a language: chip A of device 8 below 0x130000 is the language's version of ROM text
areas (not needed for the English core), and **chip B of device 8 plus its bus records 0x08000000 + X is the factory
C: drive**: a raw AT45DB321 DataFlash image (0x420000 bytes = 8192 pages x 528; the main file holds chip B
0x24DE00..0x41DF00, the language file the rest), an EPOC FAT12 volume of 8118 sectors in 512-byte pages whose 16 spare
bytes carry Medata.pdd's tags (logical sector, ..., free pages tagged with their own number) [V: every sector present,
the phone mounts it]. It holds the applications the ROM lacks: File manager (Office), Clock/World time, Help, RealPlayer,
Internet settings, the factory Desk (wallpaper, "Start here!", Nokia.com, Internet startup), contacts and settings.
The board copies `DataFlash.bin` into a new phone's C: (with only chip B and not the bus records, the media driver
found sectors missing and erased the chip). Word, Sheet, Calculator, Presentation, Fax, Recorder, Video were
installed on the factory memory card (their install records say `D:\System\Apps\...` / `!:`; `All_memory_card_data.sis`):
that card's contents are not in the flash files.

The factory reset (lindastart.dll, both phones, 2026-12-06 [V Ghidra]): during the boot splash, key code 6 / scan 'F'
with modifiers exactly 0x2005A1 (left Ctrl + left Shift) asks "About to format the device"; OK runs only
RFormat on C: (0x50647028 on the 9210), nothing is written back. Ctrl+Shift+I deletes the INI files listed in
Lindastart.rsc; a third combination (code 0x13, 'S', modifiers 0x28A1) is not traced. Neither ROM holds a packed C:
image: System/Data/ldata.dat is only fill ("VTR-LTM-" / "JPK-LTM-" repeated), and the only compressed files are the
9210i's Java archives. After a reset the factory applications came back from the sales-package CD
(`All_Nokia_9210_data.SIS` in the factory C:'s install records). Whether our keyboard path delivers the exact
modifier mask during the splash is [doubt]: one key event reached the compare in a run; its values were not read.

Modules: EKern, EUser, EpBus (peripheral bus: the memory card), HAL, EFile, ECust (the variant), Medata.pdd
("Media.SFlash": C:), medcrm.pdd ("Media.MmcF"), enos.ldd/PHONET/isimsg/phonetsy (the cellular link), **cmt.ext
(2.3 MB: the cellular software runs on this CPU as a kernel extension)**, EKeyb/Ekdata, ScDv, FbServ, EwSrv, Desk,
Telephone, Messaging ... The kernel names its interrupts: 57 sources, "Fiq..." (controller 0x05006000) and "Irq..."
(0x05005000), the same sources in the same order (Timer0-4, DMA0-3, LidClosed/Open, MediaLid, IrDA, Media, SerialFlash,
Ctsi, Acc, KeyPress/Depress, Battery, FlashCopy, LcdMatch, Dtr, FlashProtect, MpuGenIo6, Gpt32k, Gpt32kWb).

Kernel words (code match against the N-Gage's 6.1 kernel): current thread **0x80007214** (32 users agree), containers
**0x80000264** (11 agree); a DThread's saved SP is at **+0x160** (+0x158 on 6.1 and later) [V].

## Stalls

| # | Stall | Evidence | Fix |
|---|---|---|---|
| 1 | the ROM is not a plain stream | two byte lanes; the upper part on device 8 at 0x24DE00 and bus 0x02000000 [V above] | `eka1/tools/rae3_extract.py` |
| 2 | (board) CPU, memory map | the bootstrap's CPU table accepts Main ID 0x54009250 & 0xFF00FFF0 (TI925T) [V 0x50000A50]; flash at 0, ROM banks {0, 0x01000000, 0x02000000} [V 0x50000DD0], EMIF at 0x04000000, peripherals at 0x05000000 (kernel VA 0x58000000 = PA + 0x53000000) | `-M nokia9210`, a logging catch-all with "ready" and self-clearing bit tables |
| 3 | the bootstrap blinks its error LED (0x05007000 writes, for ever) | its flash probe (copied to and run at 0x05011000): strb 0x90 / ldr / strb 0xFF per chip select; bank 0 = **0x88640089** ends the probe, else every chip select must answer 0x88960089 [V 0x50000B30..B6C] | Intel ID mode in the flash model; bank 0 = device 0x8864 |
| 4 | the bootstrap's bank test on chip select 2 | it reads the bank between instruction words with known patterns: with no chip the floating data bus returns the last fetched instruction [V listing 0x500006F0] | (first a floating-bus region; then stall 6 put a chip there) |
| 5 | the bootstrap's stack and RAM size | stack at 0x03FFFFF0, size probe at 0x03800000 [V log] | 16 MB at 0x03000000 |
| 6 | prefetch abort at 0x50C00000 (past the ROM) | the kernel maps ROM VA 0x50BCF000 to PA 0x023CF000 [V gva2gpa]: the upper ROM is at 0x02000000 + offset | ROM 0x800000.. behind chip selects 1 and 2 |
| 7 | the kernel waits for timer 3 | timers at 0x05007000 + 0x20 n (+0x04 run, +0x08 expired, +0x10 count, +0x18 reload), a clock/power block at 0x05002000, two 64-source interrupt controllers (+0x08 enable, +0x0C disable, +0x10 pending, +0x14 pending index + 1) [V accessors] | timers (13 MHz [I]) and controllers in the board |
| 8 | cmt.ext polls 0x05003000 bit 11 | after a clock enable at 0x05002004 [V 0x50A8F4A8] | ready bit |
| 9 | cmt.ext polls 0x050121B4 | a byte serial interface to the power/control ASIC (+0xB0 out, +0x1B0 in, status bits 1/2) [V 0x50A1DEF2]; it was inside my guessed SRAM | ready bits; the "SRAM" is 4 KB at 0x05011000 |
| 10 | data abort writing VA 0x5A050000 (pmmwrite.dll) | the cellular side's permanent memory (PMM) is Intel flash at the top of chip select 2 (VA 0x5A040000 = 0x023F0000, continuing past 4 MB) [V gva2gpa] | chip select 2 = 8 MB, Intel program / block erase / suspend / status in the flash model |
| 11 | pmmwrite.dll suspends its erase for ever | it suspends while 0x05006010 / 0x05005010 show anything pending, and the model returned raw levels (a never-enabled source) [V 0x500BA4B4] | +0x10 / +0x30 = pending & enabled |
| 12 | cmt.ext waits for API+0xFE | **the DSP boot**: 127 blocks of 512 halfwords to the DSP's API RAM (0x05011000 + 0x200), an alternating handshake on API+0x100 / API+0xFE, then API+0x002 != 0xFFFF [V 0x50A1EF9E..F06A] | H-rae3-dsp: the API RAM answers each handshake |
| 13 | cmt.ext polls 0x0501203C, then an interrupt storm | the **CTSI** timing block: +0x40/+0x44 counter, +0x48/+0x4C compare, +0x20 raw status, +0x24 interrupt status (write 1 clears) masked by +0x2C, +0x3C a sync byte; the handler loops while +0x24 & ~+0x2C [V 0x50A1D9DE] | CTSI model, source 33 = +0x24 & ~+0x2C |
| 14 | cmt.ext waits for 0x05012060 bit 7 | a conversion start/busy bit (an ADC [I]) [V 0x50A1F59E] | self-clearing bit |
| 15 | EFile starts, C: mount stops | **C: is an Atmel AT45DB321-class DataFlash** (528-byte pages) on a byte serial controller at 0x0500B000 (+0x0C select, +0x04 transmit, +0x08 receive, +0x10 busy, +0x14 data there), page data by **DMA** (4 channels at 0x05009000: +0x14 source, +0x20 destination as 24-bit bus addresses, +0x2C bytes - 1, +0x08 start); commands 0x52/0x53/0x55/0x60/0x61/0x84/0x87/0x83/0x86/0x50/0x57; the bootstrap reads its status once after 0x57 and wants (status & 0x38) == 0x30 [V Medata.pdd, kernel 0x5000130C] | `nokia9210_dataflash.h` + controller + DMA in the board (test `tests/nokia9210_dataflash_test.c`); the driver scans all 8192 spare areas and initialises its 63-page reserve |
| 16 | the kernel's start-up waits on source 55, later only 56 is enabled | the 32 kHz timer (0x05016000) drives "Gpt32k" (55) and "Gpt32kWb" (56) [V intc in runs] | both |
| 17 | every kernel timer stops after one tick | the tick handler writes the next period to +0x14 and clears +0x08 [V 0x500038F4]; the model kept +0x14 as plain storage | +0x14 = the next period (reloads at 0, restarts a stopped timer) |
| 18 | the file server waits in TBusLocalDrive::Caps of the memory-card drive | EUser reconnects a not-ready drive with an asynchronous kernel call; the card stack (EpBus.dll: host at 0x0500A000, status +0x18, interrupts MediaCmdIdle/DataIdle/Response/LidOpen/LidClosed) waits for a card-door state [V EpBus 0x5005EDF8, intc]; with the door closed it powered the absent card up, timed out, and still never completed the reconnect | the lids as levels: the Communicator lid open (source 10), **the card door open (11: no card)**; DataIdle/CmdIdle high, a response timeout for any command: **28 processes, EwSrv, EikSrvs, Desk, Telephone ...** |
| 19 | the inner screen | the LCD is in the 0x04000000 block: +0x20 frame start 0x03000000, frame data at +0x20 from it, 640 x 200 EColor4K (0000RRRRGGGGBBBB) [V ECust + the bootstrap; docs/research/rae3-display.md] | a QEMU console: **the first-boot Home city dialog** |
| 20 | keys | EKeyb.dll: a 10 x 10 matrix at 0x05013000 (+0x20 column drive, +0x04 rows active low), source 39 = any key down, scan codes table[c * 10 + r] at 0x508A17F1 [V docs/research/rae3-keys.md] | `nokia9210_keys.h`: the wizard (F1 = OK) and **the Desk**; a second boot from the kept DataFlash goes straight to the Desk |

## IrDA (2026-11-27)

**Beams both ways** with `eka1/tools/ngage_irsend.py` [V run]. Euart2.pdd (COMM::1) drives a SIR UART at 0x0500C000,
with interrupts "IrqIrRx" / "IrqIrTx" = sources 13 / 14 (`nokia9210_ir.h`, H-rae3-ir; evidence
[../../research/rae3-irda.md](../../research/rae3-irda.md)). The link is the same as the 6600's (`--irda a|b|udp:...`,
`ngage_irlink.c`):

    python3 eka1/tools/ngage_phone.py --model nokia9210 --phone NAME --irda a
    # receive: Menu (F9), Tools, Receive via infrared;  then on the host:
    python3 eka1/tools/ngage_irsend.py FILE...          # lands as "Remote device: FILE" on the Desk
    # send: Calendar (F12), an entry, Menu, File, Send, Via infrared;  on the host first:
    python3 eka1/tools/ngage_irsend.py --out DIR        # gets cal.vcs

The 9210 names itself "EPOC" (in Unicode). Tests: `tests/nokia9210_ir_test.c`, `tests/nokia9210_board_test.py` Rae3Irda.

## Next

1. The cellular side: cmt.ext runs the GSM stack on this CPU against a DSP stand-in; no SIM, no network. Its SIM
   interface, the DSP's per-frame protocol and the CTSI frame interrupts are the next layer (the phone application
   opens, "No contacts").
2. The cover display and keypad (phone side), sound, a kept PMM and CCONT (so a time set by hand survives a
   power-off; H-rae3-ccont).

## Memory card (2026-12-06)

`-M nokia9210,mmc=CARD.img` (`ngage_phone.py --model nokia9210 --mmc CARD.img`; an image from
`eka1/tools/ngage_card.py`, 1 MB .. 1 GB): the card is the drive after C: in File manager (its volume label), read and
written [V run: a folder listed, then deleted on the host image]. `src/qemu-ngage/hw/arm/nokia9210_mmc.h`: the host
at 0x0500A000 is the N-Gage UPP's (docs/research/ngage-mmc-controller.md) at another address, as EpBus.dll drives it
[V decompile 0x5005DB7C..0x5005F074]: go +04 (`type|1`; data blocks 0x14/0x20 first, 0x18/0x24 middle, 0x1C/0x28 last
with CMD12), +08 block length, +1C command, +20 argument / response (the last R2 word is bits 31:1: EpBus stores
`word * 2 + 1`), +24 FIFO moved by the DMA engine at 0x05009000 (bus address 0x0080A024), +18 status (bit 3 / 2 busy,
8 response, 6 timeout); sources 29 response, 30 / 28 command / data idle. EpBus's two kernel timers (+0x818 the
power-up delay, +0x82C) run its session from their callbacks. The card door is a monitored cover: 11 MediaLidOpen /
12 MediaLidClosed; closed when there is a card (`mmc=` / `--mmc`), else open.

H-rae3-timer-reload: the card's power-up queues its delay from a timer callback, and the kernel's timer queue then
re-arms timer 1 by loading the count alone (0x50003EF0: remaining + delta, no run write). The board used to clear a
one-shot's mode when it ran out, so that load was lost and every kernel timer stopped (the UI froze; it looked like
"the boot stops with the card door closed"). A one-shot now keeps its mode at 0 and a count load restarts it [V run;
the hardware's own behaviour inferred]. Test: `tests/nokia9210_board_test.py` Rae3TimerReload.
The 9210i (same host and driver) reads its card too [V run: the card's folders in Control panel, Default folder]; it
needed H-rae3-dma-ram-high (its buffers sit above 8 MB of RAM, and the DMA's 24-bit bus address read as a
peripheral). [doubt] the 0x10/0x20 direction bit of a data go (the model takes the direction from the command); card
removal while running is not modelled.
4. IrDA phone to phone: 9210 to an emulated 6600 stops at "Connecting…" (docs/research/rae3-irda.md "Phone to phone").
3. The language part of the .13x files (chip A of device 8 below 0x130000) is not loaded; the core ROM's English is
   used. Its factory C: is (DataFlash.bin, above); the factory memory card's apps (Word, Sheet, Calculator ...) are not
   in the flash files (their .sis files from the sales CD can go on a card image).

## Nokia 9210i (RAE-5, firmware 6.00) on `-M nokia9210i`

State (2026-11-26): **the Series 80 Desk**, from the phone's own unmodified ROM, on the 9210's board with three
differences. First boot ~2 min to the Home city wizard (the phone formats its blank C: itself: EPOC FAT12,
15360 sectors), F1 through the wizard to the Desk; a second boot from the kept C: goes straight to the Desk (with
no "Time and date" query since 2026-11-29: its cmt.ext sets the time from the CCONT clock model and a
base the board makes the host's UTC midnight, H-rae3-ccont / H-rae5-rtc-base; before, it showed its factory
1984 date and asked at every boot). Evidence: `build/evidence/rae5/01-home-city.png`,
`02-desk.png`, `03-second-boot-desk.png`.

Its PPM ("MPPV 06.00", bus 0x017D0000 = image 0xFD0000..0xFE0800) is in `ROM.bin` and mapped (bank 1) [V 2026-12-06].
Its flash files hold no C: image (no device-8 records): the DiskOnChip's factory contents (File manager, Clock, the
Office apps ...) are not in them, so a new 9210i formats a blank C:. Checked 2026-12-06 [V]: `ROM.bin` (= the image
with RAE53006.00A) has no FAT volume, no File manager (no "Fileman" in any encoding) and no Clock/World time (Timew);
the Desk's wallpaper is the same as the 9210's: home.RSC names `C:\Documents\Photo gallery\Nokia.jpg`, a factory-C:
file (the ROM's only JPEG is System/Data/welcome.jpg).

    python3 -I eka1/tools/rae3_extract.py eka1/rae5_rom/RAE53006.000 eka1/rae5/core/ROM.bin --rae5 eka1/rae5_rom/RAE53006.00A
    python3 eka1/tools/ngage_phone.py --model nokia9210i --phone NAME [--fresh]   # C: in build/ngage/phones/NAME.flash

| # | Stall | Evidence | Fix |
|---|---|---|---|
| i1 | the bootstrap's chip select 2 test | CS2 is a device, not ROM: an address-line test, then byte 0x02002000 must read 0x30 after 0xA5 twice to +4 [V 0x50000C8C] | no flash on CS2; 0x30 as a ready value (the DiskOnChip Millennium's chip ID) |
| i2 | prefetch abort at 0x51000000 (the CPU in a forward slide from 0x50DC4C46) | cmt.ext unlocks its PMM (0x60 + 0xD0 + 0xFF on each 8 KB block of bank 1 0x7F0000..0x7FE000) **while running from bank 1** [V 0x50DC3AEC]; with one command mode per chip, every fetch after 0xD0 read status 0x0080 (Thumb `lsls`, a NOP sled). On the 9210 the PMM is on chip select 2 | H-rae3-rww: per-partition (512 KB [I]) command modes; 8 KB parameter blocks in the chip's top 64 KB. Test `Rae5PmmUnlockRunsFromSameBank` |
| i3 | white screen; EFile's C: mount stops on the DiskOnChip | C: is a **DiskOnChip Millennium** behind **TrueFFS 4.x linked into Medata.pdd** ("Media.DiskOnChip", ARM). Its wrapper object (0x5008CBEC..0x5008D6F8: init 0x5008CC54, read 0x5008CC9C, write 0x5008CEAC, format 0x5008D10C) calls one dispatcher, **flCall(ctx, func, IOreq) at 0x5008C730**, which runs the DOC init 0x5008CA84 on first use; func 4 mount, 0x12 info (irData word 0 = sectors), 5 read, 6 write, 8 delete, 3 defragment, 0x10 format, 1 dismount, 0x13 after each; 0x37 = not mounted [V listing] | H-rae5-doc: `doc_standin_rae5.S` over flCall, block device at 0x0503F000 (VA 0x5803F000), C: in `flash=FILE`. Tests `Rae5DocStandin` |

Decompilation: `build/evidence/ghidra-rae5/Medata.c` (+ `.lst`). The DataFlash controller of the 9210 is still
instantiated but unused (the 9210i's Medata.pdd never touches 0x0500B000).

## Apps from the sales CD (2026-12-06)

The apps that are not in the flash files (Word, Sheet, Calculator ... from the 9210's factory card; File manager,
Clock, the Office apps ... from the 9210i's factory C:) install from the sales CD's .sis files on a card image (`--mmc`, "Memory
card" above). The ROM comes first: the 9210's from "Prepare the image once" (State), the 9210i's from its
`rae3_extract.py --rae5` line (9210i section). Card images and their folders go in `build/ngage/cards/` (git-ignored).

**9210** (`All_Nokia_9210_data.SIS`, `All_memory_card_data.SIS`): File manager is in the ROM, so both go on the card.

    mkdir -p build/ngage/cards/9210 && cp All_Nokia_9210_data.SIS All_memory_card_data.SIS build/ngage/cards/9210/
    python3 eka1/tools/ngage_card.py --mb 32 --label MMC_9210 build/ngage/cards/9210.img build/ngage/cards/9210/
    python3 eka1/tools/ngage_phone.py --model nokia9210 --phone NAME --mmc build/ngage/cards/9210.img

Office, File manager, MMC_9210: open `All_Nokia_9210_data.SIS` and install it to C:, then `All_memory_card_data.SIS`
to D: (the card).

**9210i** (`File_Manager.SIS`, `all_nokia_9210i_data_ap.SIS`): File manager is a factory-C: app, so a new 9210i has
nothing to open the card with; File manager comes first, over infrared (`--irda a`, "IrDA" above).

    mkdir -p build/ngage/cards/9210i && cp all_nokia_9210i_data_ap.SIS build/ngage/cards/9210i/
    python3 eka1/tools/ngage_card.py --mb 32 --label MMC_9210i build/ngage/cards/9210i.img build/ngage/cards/9210i/
    python3 eka1/tools/ngage_phone.py --model nokia9210i --phone NAME --mmc build/ngage/cards/9210i.img --irda a
    # on the phone: Menu (F9), Tools, Receive via infrared;  then on the host:
    python3 eka1/tools/ngage_irsend.py File_Manager.SIS      # on the phone: Install

Office, File manager, MMC_9210i: open `all_nokia_9210i_data_ap.SIS` and install it to C:.

### 9210i: boots with the CD apps sometimes wait 60 s on the welcome screen (2026-12-06)

After `all_nokia_9210i_data_ap.SIS` and File manager are on C:, about 1 boot in 3 shows the welcome picture for ~73 s
instead of ~10 s, then shows **Telephone**, not the Desk [V: 5+6+6+6 boots of copies of a user phone's C:, with and
without a card; the 9210i's C: is a plain FAT image, edited with mtools]. Findings:
- Bimodal: 10-11 s or 73 s, nothing between; the CPU is idle during the wait (PC in the idle path, as on a fresh phone)
  [V]. The 60 s is the welcome screen giving up, not slow work.
- In a stalled boot the Desk (`home.app`) is never started, and neither is `MediaServerStub` (the Desk's client starts
  it): the process lists of a fast and a stalled boot at 25 s differ only by Desk, MediaServer, welcomescreen [V].
- A factory 9210i past the Startup wizard: 8/8 fast. The user's C: without the 19 CD app folders in `\System\apps`:
  8/8 fast; without either half of them: 8/8 fast each. Without the recognizers, the Fax/Sync MTMs, `audiostream.mda`
  or the two TTF fonts: still stalls [V]. So no single file causes it: the number of apps does.
- [inferred] A start-up race: the code that starts the Desk (EikInit/lindastart, by UID 0x100007B8 [V: the UID is in
  `EikInit.dll`'s table]) looks the app up while AppArc is still scanning the apps on C:, and with ~20 more apps the
  scan is not finished in time; the welcome screen then waits for the Desk's signal until its 60 s timeout.
- Workaround [V]: the Desk key (F5) on the welcome screen starts the Desk at once.
- [doubt] whether a real 9210i does the same (its C: is slower, but so is its CPU), and which call fails: not traced.

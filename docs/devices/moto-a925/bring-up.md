# Motorola A920 / A925 and A1000 ("Paragon") bring-up

UIQ 2 phones on Symbian 7.0 (EKA1) with a TI OMAP1510. They run on one board in the ngage QEMU:

- `-M motoa925` covers the A920 and the A925. Both use the same firmware and the same hardware.
- `-M motoa1000` is the A1000: the same board, with its own memory map and model data (`ParModel` in `moto_paragon.c`).

The phones' own ROMs run unmodified. Every stand-in has a row in [docs/hacks.md](../../hacks.md) under "Motorola A920 / A925 / A1000".

| | A920 / A925 | A1000 |
|---|---|---|
| Firmware | 21.58.01 (`A920 21.58.01.7z`, the newest in the owner's folder) | 54.08.00 (`REL_54.08.00_A1000_U_34.30.03P_SE5056AE8W8_001_1FF.shx`) |
| UIQ | 2.0 | 2.1 |
| CS0 (NOR) | 16 MB: boot loader, C:, ROLF | 32 MB: boot loader, the EKA1 core |
| CS1 (NOR) | 32 MB: the core at 0x04020000 | C: and ROLF |
| iRomBase | 0x50020000 | 0x50020000 |
| PCAP2 SPI | McBSP3 0xFFFB7000 | McBSP1 0xFFFB1800 |

## Status (2026-12-22)

- **Both phones** boot to the UIQ first-boot language picker (about 45 processes). The pen works on both.
- **Both phones** go through the whole first-boot wizard: language, the restart it asks for, touch calibration, time & date. On the A1000 you tap "Restart"; the A925 goes on to calibration by itself.
- **After the wizard, both phones reach the UIQ home screen**, about 80 s after a start (stalls 8 to 10).
- **Keys work on both phones** (table below), with the A1000's slide switch (key lock) and the A925's lock (Shortcut, then Game B).
- **Not done:**
  - The headset's send / end button (ekeyp's `microphone_sendend.cpp`, ARMIO 7 on the A1000).
  - Sound.
  - The DSP program: only the start handshake, RMS replies and what the start-up clip needs are answered; no video is decoded.
  - The BP's real answers to most IPC requests.
  - GPRS data: `ATD*99#` gets OK, not CONNECT.

## Running

```
python3 -I eka1/tools/moto_shx.py FILE.shx eka1/a1000        # ROM.bin + flash.img (64 MB: CS0 then CS1)
python3 eka1/tools/ngage_phone.py --model motoa1000            # window; the mouse is the pen
python3 eka1/tools/ngage_sess.py -s NAME --model motoa1000 --flash FILE start   # debug session
```

- Without `--flash`, every start is a factory-fresh phone. On a fresh phone the language picker shows after about 70 s.
- The screen is 208x320.
- Wizard tap points, for scripted runs (both phones):
  - English (58,130)
  - Next / Done / Continue / Restart, all at about (175,302)
  - calibration (19,288), (187,288), (188,29)
  - time & date Done (179,284)

## Keys

ekeyp.dll scans the OMAP MPUIO matrix, 5 rows. Scan code = table [row][column]: A925 0x516bdfe4 (7 columns), A1000 0x51b46ac4 for board revision 0x12 (6 columns; revisions 0x10 and 0x11 have other tables). The names are the user manuals'.

| Key | Scan code | A925 (row, column) | A1000 (row, column) | Host key |
|---|---|---|---|---|
| Up / Down / Left / Right | A8 / A9 / AA / AB | 0,0 / 0,1 / 1,0 / 1,1 | 1,0 / 0,0 / 3,0 / 2,0, each with 4,0 | arrows |
| Select | AC | 1,5 (also 2,6) | 4,0 | Enter |
| Game A / Game B | C0 / C1 | 2,2 / 3,3 | 0,5 / 2,4 | F1 / F2 |
| Send | C4 | 4,4 | 1,1 | F3 |
| End | C5 | the power key, short press | 0,1 | F4 |
| Speakerphone | AE | 0,3 | 0,3 | F5 |
| Voice (A925), Camera (A1000) | AF | 1,4 | 1,3 | F6 |
| Triangle ("3") | B4 | 0,5 | 2,2 | F7 |
| Shortcut | B5 | 2,5 | none | F8 |
| Volume up / down | A2 / A3 | 1,2 / 3,2 | 1,5 / 3,4 | Page Up / Page Down |
| Slide switch | B0 | none | ARMIO 0 and GPIO 2, low = on | F9 (on while held) |
| Power | 18 and 04 after 1 s | PCAP ONOFF | PCAP ONOFF | F12 |

- **The A1000's joystick** closes the centre contact with every direction. ekeyp passes a direction on only while AC is closed too, and takes AC alone for 20 ms as Select (0x51b445d8).
- **The A1000 locked by itself** ("Release slide switch to unlock the handset"). EikSrvUi.dll asks HAL attribute 0x5f at start; Dhal.ldd answers it from GPIO 2 (low = slide on), which is the slide switch of older board revisions. The board left that line low. It now has the slide switch's level, like ARMIO 0 (H-par-slide).

## Stalls, in the order they came

1. **The boot loader.** It is not run (H-par-ipl-skip). The CPU starts at the core, with the clocks the loader would have left (H-par-ipl-state).
2. **PCAP2 on McBSP SPI.** QEMU's McBSP has no SPI slave, so the board has its own port (H-par-spi).
   - The PCAP model is in `moto_paragon_pcap.c`.
   - Its interrupt line is ARMIO input 3.
3. **The BP over USB.** The BP is an OHCI device at 0xFFFBA000. Its DMA goes through the local-bus MMU (H-par-lbmmu). Then:
   - a 27.010 mux per interface (`moto_paragon_bp.c`);
   - binary IPC on the ipc interface;
   - AT on channel 1 (H-par-bp).
   - BP_READY is ARMIO input 4, high.
4. **The DSP (A1000; also the A925 since 2026-12-21).** ehwaomap.PDD starts the DSP through DSP/BIOS Bridge 1.17 and waits for the program to clear its sync word. The PDD's own fault watchdog (ECust) killed the kernel at about 25 s.
   - `moto_paragon_dsp.c` models the DSP's memory, its MMU and mailbox 1, and what the program does first (H-par-dsp):
     - it clears the sync word;
     - it marks both message areas empty and every buffer free;
     - it answers each RMS command on channel 1 with "success" and a node address;
     - it echoes each message (AudPolSlv's SendDSPMsg waits for the same cmd back).
   - Shared-memory offsets (the PDD's constants):
     - control block: SHM+0x10;
     - input channel buffer: SHM+0x2A8;
     - output channel buffer: SHM+0x100CC;
     - message areas: SHM+0x1FEF0 (DSP→ARM) and SHM+0x1FF78 (ARM→DSP).
5. **A1000 kernel fault in maccserverexe at about 43 s.** maccadi.dll used the carkit object that maccserver had not created. The cause is the board-revision byte of the factory record, which the flash files lack (0xFF):
   - maccserver compares it unsigned (0xFF ≥ 0x12: no carkit object);
   - maccadi compares it signed (−1 < 0x12: uses it).

   The board writes revision 0x12 into SDRAM's copy of CS0 (H-par-hwcfg).
6. **A1000 blank screen.** videodriver.dll switches the display on only from its GPIO handler, when GPIO 8 reads high.
   - That handler runs only on GPIO 8's rising-edge interrupt.
   - The GPIO block's own reset clears inputs set at board reset.
   - So the board waits until the driver unmasks GPIO 8, then raises it once (H-par-display).
7. **Touch.** Exyin reads PCAP ADC channel 5 as X and channel 3 as Y, and turns raw values into screen coordinates with six 16.16 coefficients (super page +0x194..+0x1A8). The board inverts the ROM's defaults to turn a click into raw values (H-par-touch).
   - Calibrating on the phone works and stays consistent.
   - Each phone has its own defaults (`ParModel.cal`). The A925's have no cross terms; with the A1000's, taps near the bottom of the A925's screen landed about 10 pixels too high.
8. **The splash after the wizard: how it ends.** QStart.exe kills the splash on power event 8 (PowerOnComplete). mpowerserver sends that only when every client that must answer has acknowledged event 2 (RfOn).
   - uuudserver.exe is such a client. It takes RfOn through 6 stages, and in each one its own two clients, startup.app and phone.app, must report back.
   - To see who is missing: in uuudserver, catch the "client done" function (A1000 0x511b5390, A925 0x50f03060); r1 is the client's session.
9. **startup.app hung, then crashed, in the start-up clip.** Two DSP answers were wrong (H-par-dsp):
   - The node-exit command 0x80000000 was echoed; ehwaomap.PDD waits for 0x40000000, so the clip never closed.
   - The video node's 2 ("play") was echoed, but mp4videodecoderserver.gc reads no answer to it. The stale echo was then read as the answer to 4 ("stop"): error 3, the client closed its session, startup.app used it again, and the KERN-EXEC 0 took the kernel down.
10. **phone.app and `AT+CLCK="..",2`.** A lock query needs a `+CLCK:` line; on a bare OK phone.app asks for ever. "PN" held up the RfOn stage; "P2" ended in the panic "GetLockInfo() ... didn't get PinLockStatus" on the A925 some minutes after the home screen. Every facility now answers 0 (H-par-bp).
11. **The A1000's UI froze on the first volume key.** maudiopolicyserver had sent its node "2 0 0" at the end of the boot and waited for the echo, which stall 9's rule for the video node's 2 had taken away. EikSrvs then waited in that server. The audio policy node (the sender of commands 0x60..0x7f) is now always answered (H-par-dsp).

## Open doubts

- [inferred] The A1000's slide switch drives both ARMIO 0 and GPIO 2 on board revision 0x12: ekeyp reads the first, Dhal.ldd the second.
- [doubt] Which of the audio node's answers (frames played, the delayed "decode complete") the A925's clip needs; they were not tested apart from the fix in stall 9.
- [doubt] What GPIO 8 is on the board: a sensor, the flip, the side switch?
- [inferred] The A925's Exyin uses the A1000's formula and offsets. Its words were read at the same super-page address, and taps land right.
- [inferred] All AT answers are 27.007 forms with test values (MCC 001). PowerMan GetStatus (21/1) and GetClock (22/3), and Accessory 40/0, are answered with no data, although they expect data.
- [inferred] Board revision 0x12 / tag 0x50 is the newest the bootstrap knows. The other 14 bytes of the record are left 0xFF.

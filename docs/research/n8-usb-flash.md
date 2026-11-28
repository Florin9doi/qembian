# N8 (RM-596) USB flash: the emulator bench and the evidence

The N8 flash route, as Phoenix does it, is the boot ROM -> Nokia's secondary boot ("2nd") -> Nokia's flash algorithm
-> a bulk session. The owner's flasher implements it: `nokia_flash n8` (~/work/nokia_flash). **The protocol, message by
message, is documented once, in `nokia_flash/docs/n8.md`.** This file is the qembian side:
- how the emulator runs the route;
- the evidence behind each step;
- the findings that are about the phone's programs rather than the PC protocol.

[V] = seen in code, a capture or a run, [I] = inferred.

Status (2026-11-26):
- nokia_flash flashed the owner's real N8 (Reborn CFW, from normal mode) and the phone booted it.
- The same binary, run on the emulator, flashes 011.012 byte-exact, and the result boots its loader chain
  (tests/n8_usbflash_test.py).

## Why this route

The N8's update ROM (SOS*UPDAPP) is an over-the-air package installer with no USB device driver
(docs/research/n8-cmt-emulation.md 5d), so no PC talks to it. The PC route is the chip's boot ROM over USB. [V:
Phoenix's ta_adl2_impl "Connection successfully opened to Boot ROM", "Loading secondary boot code"; the NLoader's
"SUSD: USB boot request"]

## Evidence

- A USBPcap capture of Phoenix flashing the owner's N8 (stock 111.040.1511 core, rofs2, rofs3, uda and ENO; normal-mode
  start). It is in build/evidence/n8-phoenix/, git-ignored. It holds the phone's IMEI and files, so it is never
  committed or quoted. `tools/cmt/fg_from_capture.py` rebuilds Phoenix's two .fg files from it (round trips checked;
  test FgFromCapture).
- Phoenix's decompiled ta_adl2_impl.dll and Infinity Best's exe (the owner's nokia-phoenix tree).
- Ghidra on the 2nd (build/n8-usbflash/2nd_30000300.bin) and on Phoenix's algorithm image
  (build/n8-usbflash/alg_phx_10005000.bin). The Ghidra plugin is HTTP endpoints on localhost:8089, e.g.
  `curl 'localhost:8089/decompile_function?program=alg_phx_10005000.bin&address=0x10016078'`.

## The .fg files [V]

`.fg` layout:
- byte 0 = B0 (2nd) / B1 (algorithm), BE32 header length, BE32 count, TLVs from offset 9;
- then the 2nd's image, or the algorithm's frames.

Each file carries records for every root key:
- the 2nd: tag 0xE4 KEYS and 0xE5 SILO certificate;
- the algorithm: 0x27 PASUBTOC and ALG header frames.

The owner's N8 has root key hash `916f7521...`. For it the chain verifies with tools/cmt/bb5sign.py's rules: KEYS
(self-signed), SILO (header signature, image hash), ALG (key 2, header signature, image hash).

**Phoenix's build and Infinity Best's 2012 build differ.** Both are BB5_flash_algos-next, XSR 1.7.1p1_b133.
- Phoenix's: 2nd 8140 bytes different; algorithm PASUBTOC 0x2278 bytes (Best's 0x4480).
- On the real N8, Best's algorithm never answered; the phone reset after about 57 s.
- Phoenix's answered after 0.5-1 s. Both run on the emulator, so the difference is in what the real secure side or
  hardware accepts [I].

Only Phoenix's files are used now (N8USB_FG_DIR=build/evidence/n8-phoenix/fg for the tests).

## The boot ROM stand-in (map "usbrom": src/qemu-syborg/hw/arm/syborg_cmt_usbrom.h, tools/cmt/n8usbrom.S)

The ROM is in no file. A guest program serves its entry table, and the work is done in C. USB is carried as endpoint-0
control transfers on a socket (no controller model): u16 LE length + setup + OUT data / u16 length + status + IN data.

| ROM entry (Thumb) | role |
|---|---|
| 0xfffd1209 | security service: r0 = 16-byte service id (u16 at +0xe = function). Function 6 = verify and start an image (the 2nd's start command 3A/FB, FUN_30001720) |
| 0xfffd120b | virtual to physical [V: the algorithm's DMA and secure-call clients] |
| 0xfffd120d | function service (ADA, ISASW) |
| 0xfffd120f | usb_init(callback) |
| 0xfffd1211 | usb_poll: callback(event, descriptor) per control-transfer step: 1 setup, 3 buffer, 4 max length, 2 done |
| 0xfffd1213 | close the ROM's USB (the algorithm, before bulk mode: wait, 0x1213(0x0c), wait) [I: role] |
| 0xfffd1215 | usb_send(buffer, length, 0) |

What the stand-in decides [I unless marked]:
- **0x56:** answers in the real phone's frame layout (chip 19210203 1104), without the public id.
- **0x57:** starts the TOC entry "ULO". A 2nd sent without Phoenix's media bytes panics, as on the real phone [V].
- **With otp-rkh:** it checks KEYS and SILO, and function 6 checks the algorithm.
- **Image start:** images start with the MMU and caches off, r0-r3 = the caller's stack words.
- **INs:** NAKed until the program has data (offered with wValue 1 first). Bug fixed: delivering at once re-ran frames.
- **Secure calls:** the algorithm's SMCs answer OK (QEMU patch 0014; PA_SWD 0x0b, 0x15, 0x1f at start-up). On the real
  phone they evidently pass with Phoenix's build.
- **Bulk mode** (protocol 0x0100):
  - The algorithm closes the ROM's USB and opens its own USB stack (media 3, FUN_10016078 in Phoenix's build), which
    drives the RAPU USB controller. That controller is not modelled.
  - At the algorithm's start (function 6) that open is patched, if the code bytes match Phoenix's build, into a stub
    that hands out a media handle whose read/write are host hooks. The caller spins on a status byte; 0 = done
    (default callback 0x1001395f) [V].
  - The PC's bulk OUT/IN ride the same socket as pseudo setup packets 0x22/0xA2.
  - Everything above the media is the algorithm's own: framing, acks, router, flash.
  - Its answers matched the real phone's byte for byte (ack, PHONE_INFO header, STATUS) [V].

Also needed on the probe:
- QEMU patch 0013 (arm1176 VBAR);
- the OneNAND model ready at power-up;
- the L2 cache way operations finishing at once (n8-hw.map).

## What the algorithm does with the flash [V: runs against its code]

- 'P' and data frames get no answer of their own; STATUS ('R') answers `C2 {15 ..}` (idle and fine) or `C2 {16 ..}`
  (error: code, address).
- 'P' 3C {00 03 00} (the dead-phone format): erase every good block, then BML-format with the algorithm's own default
  table. Phoenix doesn't use it; it sends the core's table with 'd' (0x64) instead.
- Starting the algorithm already writes the NAND: it unlocks every block and keeps an erase log ("ERLSIG") at block
  4010.
- .fpsx files are frame streams: 'T' data (device 3 = NAND, byte address, length, XOR16 check) and ']' per-key records.
  The algorithm writes them one to one to the NAND byte addresses.

## Bench tools and tests

```
tools/cmt/build-n8usbrom.sh
python3 tools/cmt/probe.py --cpu arm1176 --boot map --map tools/cmt/n8-usbboot.map --usb /tmp/n8usb.sock \
    --rkh 916f75217f32081248b15c38dfc8e81b --secs 0 --out build/n8-usbflash/probe [--onenand-image IMG --onenand-save OUT]
python3 tools/cmt/n8usb.py /tmp/n8usb.sock boot          # or: flash FILES (control transfers), check, image, judge
```

- `n8usb.py image` builds a bench phone: build/n8-cmt/onenand.img with its BML pools rewritten for a core file's table.
- `n8usb.py check` compares a saved OneNAND with the files.
- `n8usb.py judge` boots the probe's loader chain from an image ("starts" = NLoader and SOS started).
- 111.040's NLoader stops after "Enable MMU" on the probe, so the boot judge uses 011.012 [I: an emulation gap].
- `n8usb.py flash` is the control-transfer route (protocol 0x0000). It works on the emulator, but Phoenix doesn't use it.

tests/n8_usbflash_test.py:
- `Files`, `FpsxFrames`, `FgFromCapture`: offline;
- `Boot` (N8USB_BOOT=1): ROM, 2nd and algorithm on the emulator;
- `Flash` (N8USB_FLASH=1): n8usb.py's control-transfer flash;
- `OwnersFlasherN8` and `Judge` (N8USB_FLASH=1): the owner's nokia_flash binary: boot only, a whole flash judged,
  refusals.

Run them with `N8USB_FG_DIR=build/evidence/n8-phoenix/fg`.

## Findings worth keeping

- **Plugging USB in powers a switched-off N8 up.** The boot ROM looks for a PC for a few seconds, then boots on
  (charging screen, PID 0x0301). Start the PC side first.
- **Partition tables:** core is blocks 10..347 in all three of 111.040 stock, Delight 6.7 and Reborn. They differ after
  that:

  | Firmware | ROFS blocks | FAT starts at block |
  |---|---|---|
  | stock | 1520 | 1872 |
  | Delight | 1744 | 2096 |
  | Reborn | 1224 | 1576 |

  The flash sends the core's table ('d'), so the phone takes the new one; the UDA image fills the FAT area.
- **Reborn vs stock 111.040:** every signed boot record and core data block is identical. Only SOS+ROFS1, the TOC frame
  and the partition table differ.
- **After the flash's RESTART the phone is in test mode** (MTC state 4) until set normal (nokia_flash does it).

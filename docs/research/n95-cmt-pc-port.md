# A PC on the emulated N95's USB PhoNet: the modem's PC port

Goal: test a BB5 flasher / service tool (the owner's `nokia_flash`, `~/work/nokia_flash`)
against the emulated N95 8GB instead of a real phone. The tool's ISI/PhoNet protocol code talks to the phone's
own modem firmware (MCUSW on the n95-cmt machine, docs/research/n95-cmt-emulation.md); only USB itself is missing.
Started 2026-11-25. [V] = seen in code or a run, [I] = inferred.

## Plan and status

| Step | What | Status |
|------|------|--------|
| 1 | PC port: PhoNet device 0x10 on a unix socket, the flasher's `qemu` transport | **done** 2026-11-25 |
| 2 | Normal mode (USB PID 0x0070): `nokia_flash info`, replay of the RM-320 capture's normal-mode part | **done** 2026-11-25 |
| 3 | Reboot to flash mode: 6F/01 phone info, the UPS upload, REBOOT (0x21/04 00), NOLO -> UPDAPP | **done** 2026-11-25, see "Step 3" |
| 4 | Modem-side flash cycle: UPDAPP erases/programs our NOR; bytes vs the `.fpsx`/C0R image; the modem boots again | **done** 2026-11-25, see "Step 4" |
| 5 | Signature checks (owner, 2026-11-25): the security stand-in verifies what a real phone verifies, except the root signature | **done** 2026-11-26 (modem side; the agent's PA calls not modelled), see "Signatures" |
| 6 | A fake APE update server that checks the application-side images block by block | **done** 2026-11-26, see "Step 6" |
| 7 | Interrupted-flash scenarios (owner's request 2026-11-25): simulate a pulled cable / dead battery after step N, then judge recoverability | **done** 2026-11-26, see "Step 7" |

What this cannot test: USB (libusb, enumeration, PID changes), the application CPU's flash mode (OMAP2420 boot
ROM, X-LOADER, the APE update server, OneNAND: our board boots our own kernel), and signatures (our boot-ROM and
secure-call stand-ins approve everything; a pass here says "right bytes, right place, right order", not "a real
phone accepts them").

## How it works

On a real N95 the PC is PhoNet device 0x10 behind the application CPU's USB media. Symbian's PhoNet router passes
its messages to the modem over SSI unchanged (sender device 0x10), and sends the modem's answers to device 0x10
back to USB [I: the standard BB5 routing; the capture's frames are addressed to device 0x00].

```
nokia_flash --(qemu transport)--> <session>/pc.sock --> n95-cmt "pcport" --> SSI peer --> modem (MCUSW)
                                                                          <-- answers whose receiver device is 0x10
Symbian (syborg-modem link) ----> <session>/cmt.sock --> SSI peer --> modem      (unchanged)
```

- Map line `pcport CHARDEV` (src/qemu-syborg/hw/arm/syborg_cmtprobe.c, after the `ssi` line); `tools/cmt/probe.py
  --pc SOCKET` adds it with a server socket; `sydb start --modem real` passes `--pc <session>/pc.sock` for
  devices whose modem map has the SSI peer (the N95 8GB).
- Wire format, both ways: u16 little-endian length + the USB PhoNet frame exactly as on USB: `1b RDEV SDEV RES
  LEN_HI LEN_LO ROBJ SOBJ TID MSGID ...` (0x1b = PN_MEDIA_USB, length big-endian).
- The modem's SSI messages carry the length little-endian [V: our media activate `06 00`, the modem's answers],
  so the port swaps bytes 4/5 both ways; byte 0 is the SOS media (0x1b) towards the modem, 0x1b towards the PC.
- Modem -> PC: every SSI message whose receiver device (byte 1) is 0x10 goes to the PC socket instead of the
  phone. Dropped (and logged) while no PC is connected.
- PC -> modem: frames with byte 0 != 0x1b, under 10 bytes or with a wrong length field are dropped and logged
  (`PC port: bad frame dropped`); the stream stays in step.
- **Held until the modem is ready** (H-cmt-pc-port-hold): PC messages that arrive before the modem answered the
  SOS media activate are held and released in order then. Bug that made it: in a modem-alone run a PC message
  sent at 0 s reached the modem before its SOS proxy registered and was dropped there (the modem drops everything
  until then, n95-cmt-emulation.md 1). On a real phone the PC's USB PhoNet comes up only after Symbian booted.
- Logs (`<session>/modem/access.log`): `ISI PC->CMT held|queued`, `ISI PC->CMT` (delivered), `ISI CMT->PC`,
  `SSI ... PC port: ...` (connect, disconnect with in/out/dropped counts). They are not `APE->CMT` lines, so
  `tools/cmt/isirecord.py` does not count the PC's messages as the phone's (bug fixed with the tests: the
  delivered line said APE->CMT).
- The modem learns that device 0x10 is behind the SSI media from the PC's first message (router FUN_f011c75e
  learns the sender device of every incoming message) [V for the phone's 0x6c, I for 0x10; the answers come
  back, so it works].

## Using it

```
export SYBORG_DEVICE=nokia-n95-8gb-rm320
python3 tools/sydb/sydb.py --session build/sydb-pcport start --seed build/seeds/nokia-n95-8gb-rm320 --modem real
# the flasher (its qemu transport: ~/work/nokia_flash/src/transport/qemu.zig)
NOKIA_FLASH_QEMU=$PWD/build/sydb-pcport/pc.sock ~/work/nokia_flash/zig-out/bin/nokia_flash info -v
# raw frames
python3 tools/cmt/pcport.py send build/sydb-pcport/pc.sock 1b0010d100050001000300
# replay a capture's normal-mode requests and compare the answers with the real phone's
python3 tools/cmt/pcport.py replay build/sydb-pcport/pc.sock ~/work/nokia_flash/test/capture_packets.jsonl
python3 tools/sydb/sydb.py --session build/sydb-pcport stop
```

Never on the owner's instances: an isolated `--session` (or `tools/instance.py create ... --ephemeral`).
Without the phone: `python3 tools/cmt/probe.py --secs 0 --device nokia-n95-8gb-rm320 --pc SOCK --out DIR` runs
the modem alone; its MTC answers the PC (about 2 s), the version server (D1) did not answer in a short try [V].

`pcport.py replay` sends the PC's frames ("out") of a capture in the nokia_flash jsonl format and gives each
request a verdict: same (byte-identical), same-msg (same resource and message id, other content), differ,
missing, extra, ok-quiet. It stops before the first flash (ADL) frame (resources 0x6f/0x21/0x23); `--all`,
`--from`, `--to` go further.

## Results (2026-11-25, N95 8GB RM-320, modem V 06wk41v64.20, isolated session from the seed, --modem real)

`nokia_flash info` through the qemu transport [V]:
```
Device: Nokia VID=0x0421 PID=0x0070 (Normal (PC Suite))
Transport: qemu
MCU:     V 06wk41v64.20
Date:    01-10-09
Model:   RM-320
Serial:  0
Type:    0x02
Short:   msg=0x15 len=6 status=0x01761200
```
`FW:` (subblock 0x69) is missing and `Serial:` is "0": see the same-msg list below.

Replay of the RM-320 capture's normal-mode part (`test/capture_packets.jsonl`, frames 225-339, 52 requests):
**27 same, 22 same-msg, 0 missing, 0 differ, 1 extra, 2 ok-quiet** (a second run right after boot: 25/24, the
two MTC state queries answered state 0x11 instead of 0x12 that early). The phone stays at its Offline idle screen
throughout. What differs, and why:

| Request | Real phone | Emulated | Cause |
|---------|------------|----------|-------|
| D1/03 version, 15/13 MTC state, 15/02, 15/F0, 08/35, 6D/F0, 1B/07 (most) | answer | **byte-identical** | the same modem firmware |
| 1B/07 subblock 0x69 (SW version "35.0.001"), 0x6B (product/variant string) | present | status 01 (not found) | per-phone/product data the flash files do not carry (erased PMM, H-cmt-pmm-stub) [I] |
| 1B/0B serial (0x4D), product code (0x4E) | phone's values | "0" / empty | per-phone production data, erased PMM [I] |
| 1B/00 IMEI (0x41) | phone's IMEI | the emulator's test IMEI | per-phone data [V] |
| 08/31 (security server list) | 0x4C-byte list | short answer `39 00 32 00 00` | [I] security/PA data (H-cmt-pa-stub) |
| E0/11 | no answer in the capture | `f0 14` (not reachable) | resource 0xE0 lives on the application side or nowhere [I]; the RM-159 capture got the same `f0` |

The first flash frames (`--all --from 341 --to 348`): ADL 6F/00, 23/42 and 6F/02 answered byte-identically;
6F/01 got no answer at first. Fixed in step 3 (below): now 3 same, 1 same-msg.

The RM-159 capture (`test/rm159_phase1.jsonl`, the first N95, another model) gives 3 same / 71 same-msg: only for
comparison, its replies carry RM-159 versions.

## Step 3: towards flash mode (2026-11-25)

### 6F/01 (ADL phone info): two bugs, both fixed [V]

The modem's ADL server (MCUSW `adl_serv.c`, PhoNet object 0x37; dispatcher FUN_f019c588, message table at RAM
0xd80040f0, filled at run time) handles 6F/01 in FUN_f019c834. It does not answer at once: it asks three servers
and answers 6F/21 when all replied:
- `1B/0B` (PN_PHONE_INFO, product code subblock 0x4E), on the modem;
- `62/07` with `00 00 00 00 08 02` (PN_EPOC_INFO version read: SW version 0x69, 0x6A/0x9B) and `62/0B` with `3C`
  (APE chip info: 0x9C chip id, 0x9D flash chips, 0x9E ASIC id 16 bytes, 0xA0 root key hash 20 bytes); 0x62 is
  served on the application side by **EInfoServer** (ISC channel 11).

1. **The modem could not reach 0x62.** The router sends a request for a resource that is not its own by the name
   service table (PN_NAMESERVICE 0xDB); without an entry it drops it silently. EInfoServer declares 0x62 in its ISC
   open, but our ISC stand-in only logged that list. Now the stand-in passes the list to the host (TX kind 7,
   `serve`) and syborg-modem, in link mode, sends `PNS_NAME_ADD_REQ` {name = resource, device 0x6C, object = the
   channel} (and `PNS_NAME_REMOVE_REQ` when the object goes). EInfoServer opens before the modem's name service runs
   and that first add was lost, so every served resource is registered again on MTC_STATE_INFO_IND (H-link-names).
   Registered on the N95: 0x62 (EInfoServer, object 0x0B), 0x5A (NokiaTSY, 0x07), 0x80 (object 0x24).
2. **EInfoServer died (USER 23)** building the 62/0C answer: its `einfoflashtypeplugin.dll` (0x808aa672) asks the
   Custom driver for flash chip entries (control 1024 {index, TDes8}) until KErrArgument, appending a 12-byte
   0x9D subblock per entry; our stand-in answered 0 for every index, so 255 entries overflowed the descriptor.
   Now the Custom stand-in returns the profile's entries (`[[standins]] custom config.flash`, N95: one entry
   `ec 00 40 00 00 00 00 00` = Samsung 0xEC, device 0x40, as in the RM-320 capture) and KErrArgument after them.

Result: 6F/01 answered with 6F/21 (0xB2 bytes; the real phone 0xCE). The flash-chip record is byte-identical to
the capture. Still missing, all per-phone or APE-security data: the 0x9C chip id (the real phone: "24200022",
OMAP2420; Custom control 512, a TDes8 of 9, answered nothing), 0x9E APE ASIC id and 0xA0 APE root key hash (not
asked by EInfoServer from our stand-ins yet), the SW version (62/07 answered with status 01: EInfoServer finds no
version), the product code, the IMEI and the PAPUB hash.

**The modem's own NOR is not what we guessed** [V from the capture, I for the part]: in the same answer the real
phone reports its CMT flash as `01 2c 7e 69 21` where ours says `89 88 09 00 00` (probe.py's guessed Intel 0x89 /
0x8809). Manufacturer 0x01 is AMD/Spansion; Spansion MirrorBit parts give a three-word id 0x7E/xx/xx [I]. Step 4
must use the real id (UPDAPP picks its write method by the chip id).

### The CMT update server upload and the reboot into the update agent (2026-11-25) [V]

- **Upload** (capture frames 347-572: 6F/02 init, 112 x 6F/03 of 0x780 bytes): all answers byte-identical to the
  real phone. MCUSW's ADL server (6F/02 FUN_f019c84c, 6F/03 FUN_f019c962) writes the image into the **UPDAPP
  partition** (NOR 0xE0000, 0x3FC00 bytes; MCUSW virtual 0xEFE00000) and leaves the first halfword of the BB5
  header erased until the last block; then it asks its security server to check the image (08/3C with the
  partition name, answer 08/3D) and completes the header.
- **READY_FOR_REBOOT** (6F/09, FUN_f019cc66; answer 29 00 00, identical): writes the **SUSD** area (TOC entry
  "SUSD", NOR 0x11FC00, 1 KB): `"XTOF"`, version 0x00010005, boot flag 0xFFFC at +8, update type 0 at +0xC.
- **NOLO's choice** (FUN_080a2e42 -> FUN_080a31a0): SUSD present and "XTOF" -> boot mode = (popcount of the boot
  flag) bit 1 ? 1 (update) : 0; SUSD present without XTOF -> 3 (normal); no SUSD -> 2. Mode 1 -> startup reason
  0x01000400 (bits 24-27) -> "Starting Update Agent..." -> TOC image "UPDAPP" copied to SDRAM 0x08200000 and run.
  The boot flag is a bit counter in NOR (bits cleared one by one, no erase needed) [I for the later states].
- **Reset**: a warm reset of the modem machine (QMP system_reset; NOR and SDRAM keep their contents) after
  READY: NOLO prints startup reason 0x01000400, starts UPDAPP, and the agent reports "Update Agent Version 2.43.1",
  "NORMAL USB FLASHING/FOTA UPDATE DETECTED", the SUSD fields, erases the free SW block (NOR 0x120000-0x1BFFFF: the
  modem side keeps **two software banks** and switches the TOC, see "Interrupted flashing") and enters its
  installer loop, reading SSI. Its security calls fail (ErrorHandler 0x030a/0x0309 in
  ua_flashing_hw_control_sec_api.c: our boot-ROM/PA stand-ins; step 5).
- **Fixed with it**: the SSI peer kept "link up" across the reset, so the agent's SSI set-up got no wake test
  (`ssi_reset`, test `tests/pcport_test.py` ModemWarmReset). After the fix the link comes up again and the agent
  logs every message it receives ("UA: New SSI message arrived", full PhoNet header; it rejects our media control
  0xD7: "Resource ID not recognised").

### Flash mode, end to end on the modem side (2026-11-25) [V]

The whole normal-mode part of the RM-320 capture now runs as on the phone, and the update agent answers the
flasher in flash mode:
- **Application side's ADL server (0x21)**: a host-side fake in syborg-modem's link mode (`sybmodem_ape_adl`, object
  0x8E as on the phone). The PC's 0x21 frames go from the n95-cmt PC port straight to the phone's link (the
  application side is the PC's router; `pcport_ape_resource`), answers to device 0x10 straight back to the PC.
  Upload (init + 820 blocks), READY: all 821 answers byte-identical to the capture. The image is not kept (size
  and CRC-32 only, logged at REBOOT). H-ape-adl-fake.
- **REBOOT 21/04 00**: syborg-modem sends the link control message `FE 01` (the n95-cmt machine warm-resets the
  modem), pauses the phone (the application CPU would run its own update server: not emulated) and from then on
  passes nothing between Symbian and the modem.
- **Warm reset**: the SSI peer starts over (`ssi_reset`; the phone's queued messages are dropped, the PC's kept),
  the interrupt controller too (`intc_reset`; bug: MCUSW's lines stayed enabled), and in flash mode the peer skips
  the SOS media activate (the agent has no SOS media; bug: the PC's frames waited behind `media_active` forever)
  and gives the PC's messages media byte 0x00 (H-cmt-flash-media; with 0x1B the agent answers over the modem's
  own USB: "Message sent via USB").
- **Result** (phase-2 capture frames 2346-2363): 6F/00 -> `20 00 80`, 6F/80 protocol id, 6F/86 hash table
  (`87 00 ff`), 6F/01 memory info: **byte-identical**; 6F/84 (certificate / ASIC id / root key hash) answered
  `85 01 00` (failed): the agent reads them through security calls our boot-ROM/PA stand-ins fail
  (ErrorHandler 0x030a) - step 5. The 0x21 frames of flash mode (the application side's update server) are not
  answered: step 6.
- Tests: `tests/pcport_test.py` FlashModeEntry (capture upload -> warm reset -> agent answers 6F/00 and 6F/80 as
  the phone), ModemWarmReset; `tests/modem_unit_test.py` (the fake 0x21 server, REBOOT).

Open: 6F/84 (step 5), the application side's flash mode (step 6), the rest of phase 2 on the modem side (erase,
program into the free SW bank, FLASH_END, REBOOT 02 = post-flash; step 4).

### FBUS (serial) flashing: what could be tested [I]

The serial route (test points, the owner's RP2040 plan in n958gb-flash/STATUS.md) talks to the **modem ASIC's
boot ROM** (RAP3G: 0x55 sync -> 0xA2, ASIC id, 2nd-boot upload `RAP3Gv3_2nd.fg`, then the algorithm
`RAP3Gv3_algo.fg`, then the same ADL protocol), not to OMAP or NOLO. NOLO shows the hand-off: a non-zero boot source
in 0x20040400 bits 20-23 prints "Boot source", "ADL -> Test Mode". The ROM is not in the flash files, so its part
(sync, id, upload, checksum, jump) would be a stand-in written from the owner's notes (Infinity Best RE, WSODFix);
everything after it is Nokia's code from the JAF folder running on our n95-cmt machine, writing our NOR. Needs: a
UART (FBUS) model on the modem board with a chardev, the ROM serial-boot stand-in, a serial transport in the flasher.

## Step 4: the modem side of a whole flash (2026-11-25) [V]

Run: the modem alone (`probe.py --secs 0 --pc --link`, a silent phone on the link), the UPS upload + READY from
capture_packets, the phone's warm-reset request, then **every 6F frame of capture_phase2** (`pcport.py replay ...
--all --res 6f`; the 0x21 frames are the application side, step 6). Test: `tests/pcport_test.py` ModemFlashCycle.
- **Answers**: 217 of 219 requests byte-identical to the real phone (erase 6F/42 -> 62, 44 x BLOCK_ADDR 6F/4C -> 6C,
  162 x DATA 6F/4B -> 6B, FLASH_END 6F/09 -> `29 00 00`); 6F/84 `85 01 00` (security stand-ins, step 5); REBOOT
  6F/04 02 has no answer, as on the phone. The whole phase takes ~8 s.
- **Fixed for it**: the SSI/PC-port message cap (SSI_MAXMSG 4096 -> 65535; DATA blocks are up to 40974 bytes on 6F,
  65014 on 0x21: "frame too long", the stream out of step after ~8 blocks); the modem link to syborg-modem takes
  MODEM_LINK_MAX (65535) messages while the guest FIFO keeps MODEM_MAX_MSG 2048 (its vmstate, and so every saved
  snapshot, unchanged); the agent's reset request (H-cmt-reset-request); the boot ROM's choice of bank
  (H-cmt-tocboot).
- **What the agent does** (its own trace, `tools/cmt/xti.py` on access.log.stream): at start "Current TOC 3, SWBlk
  1 at 0xc0080000, SWBlk 2 at 0xc0120000", erases the free bank 0x120000-0x1BFFFF. ERASE_AREA 0x80000-0x7CF385
  logs "Erasing 0xc00a0000 ..." over the whole range but **translates bank-1 addresses into the free bank**
  (ResolveAddress): bank 1 stays intact; the SWBL/root-TOC block is skipped ("SWBLK or RTOC erase ignored"). DATA:
  root TOC "update ignored", the SWBL TOC goes to 0xc0120000 ("Size of switch block 0x000a0000": bank 2 = bank 1 +
  0xA0000), NOLO/KEYS/PRIMAPP/PASUBTOC/UPDAPP/SUSD into bank 2, PAPUBKEYS (address 0 in the file) at 0x16F000,
  DSP0/MCUSW/VECTORS (0x200000-0x8806C0, **not banked**) in place. FLASH_END = ADL_READY_FOR_REBOOT_PHONE_REQ:
  FinalizeSwBlockAreas copies SUSD into bank 2, erases bank 1's sub-TOC (0x80000: the switch) and the old bank,
  "Boot source set to reboot to Test mode, BSE_BOOT_SOURCE 0x0a", "Boot flag changed to boot to normal mode".
  REBOOT 02 -> `hw_reset_generate(4)`.
- **NOR** (QMP pmemsave of the 16 MB, compared with the regions the capture programs): all 41 regions byte-exact at
  their place (bank-1 addresses + 0xA0000, the rest in place); 0x80000 erased.
- **After the reboot**: the boot ROM stand-in starts NOLO from bank 2 (0x140400): "Boot source: 10, ADL -> Test
  Mode", "Sub-TOC 1 invalid, Sub-TOC 2 OK", "TOC location: 00120000", authenticates and starts the new MCUSW (BSE,
  self-tests, MTC). A cold boot of the flashed NOR does the same.
- **Interrupted** (cut after frame 2500: erased, NOLO written to bank 2, DSP0 half written, no FLASH_END; cold boot
  of that NOR): the stand-in takes bank 1 (its sub-TOC and NOLO intact), NOLO "Sub-TOC 1 OK", SUSD boot flag still
  "update" -> "Starting Update Agent" -> the agent runs: **USB reflash possible**. Test:
  ModemFlashCycle.test_interrupted_flash_still_boots_the_update_agent.
- **Verdict for the modem side**: the update can be interrupted anywhere before FinalizeSwBlockAreas without losing
  the update agent; the dangerous span is that call itself (a few NOR operations). DSP0/MCUSW are rewritten in place,
  so an interrupted phone does not boot normally, but it comes back up in the update agent. The RM-320's brick
  therefore most likely comes from the **application side** (X-LOADER/PRIMAPP, OneNAND: step 6) [I].
- Not covered: the NOR part (ours: Intel 0x89/0x8809; the real one: Spansion 01/7E [V from the capture], whose
  write method the agent picks by id); signatures (step 5); the application side (step 6).
- **The NOR part, tried 2026-11-26 and left as it is**: NOLO's part table (NOLO 0x080A4214, 14 bytes an entry:
  manufacturer, device, size in MB, timing, driver type) lists 36 Intel, ST, Spansion and Samsung parts; the RM-320's
  `01 2c 7e` is Spansion device 0x2C7E, 16 MB, driver type 4 [V]. QEMU's AMD-command-set flash (pflash_cfi02, ids
  0001/227E/222C/2201) gave "NOR Flash 0 not found": NOLO reads the ids with a routine it copies to internal RAM
  (0x3000072A, not in the Ghidra program) and composes the device word its own way; after that come Spansion's
  configuration-register commands ("Set NOR flash 0 to synchronous mode") and its sector map. That is a part model of
  its own, while the Intel model already gives byte-identical answers, regions and signature checks; so the write
  method (Intel vs AMD commands, sector sizes) is the one thing the bench does not test on the modem side [I].

## Step 6: the application side of a whole flash (2026-11-26) [V unless marked]

`python3 tools/cmt/flashbench.py run SESSION` on a `--modem real` session from the seed replays both captures, both
processors (H-ape-update-server). Test: tests/flashbench_test.py (`FLASHBENCH_BOOT=1`).
- **Answers**: normal mode as before (963 same, 25 same-msg: the per-phone answers of step 2); phase 2 **3322 of 3324
  byte-identical** (every 6F and 0x21 answer), the other two are the REBOOTs (no answer, as on the phone).
- **The application side's protocol** (update server, object 0): 80 protocol id; 84 {count, types 1, 3} -> APE
  RKH `ba8710a7...` (the profile's `ape_root_key_hash`, one of the C0R's two APE variants) + PAPUB ID (same root list
  as the modem); 86 hash table; 10 = the **partition table** (`06 14 00 00 id attr start length`: 3 SOS core
  0xA40000+48 MB, 4 ROFS 0x3A40000+53 MB, 8 FAT 0x6F40000+137 MB, 9 FAT 0xF880000+1.6 MB); 01 memory info; 08
  prepare; 42 erase (byte addresses, end inclusive: 10 ranges up to 0xF87FFFF); 4C BLOCK_ADDR {device 1, length,
  address, name}; 4B DATA (512 bytes ... 65000); 09 FLASH_END; 04 02 REBOOT. Regions: 422 unnamed (absolute, 0x200 to
  0x5C7F000), 210 named SOS-USER (relative to partition 8 [I: by name]); 2454 DATA blocks, every region complete.
- **Model**: `<session>/ape-flash.img` (256 MB) + journal `ape-flash.img.log` (erases, regions, notes: partition
  table, FLASH_END with counts, REBOOT): all 632 regions byte-identical to what the capture programs
  (`flashbench.py check-ape`).
- **Application-side chain** (`bb5sign.py verify-ape`): APE KEYS at 0x800 and 0xE000 (RKH and self-signature), X-LOADER
  at 0x2000 and its spare at 0xDA00, SOS+XZIP 0x260000, PAPUBKEYS 0x27F000, SOS+UPDAPP 0x4C0000, SOS+ROFS 0x3A40000,
  ROFX 0x5140000 (from the variant file): all verify, same rules and key layout as the modem's; SOS+CORE's header
  has no image range (+0x20 = 0): header signature only [I how its image is hashed].
- **REBOOT 02**: the modem resets itself (its agent) and boots bank 2 (checked); the phone side restarts and runs
  again, from our own ROM (the model is not what it boots). After the flash the phone asks for date and time: the
  flash erased the modem's PMM area (the stand-in records that kept its time valid, H-cmt-time-kept); a real phone
  after a full flash does the same [I].
- Fixed with it: SOS-USER regions written at absolute 0; the 0x42 erase sub-block bounds (12 bytes, not 14: the
  capture's erases were ignored); 0x21 frames after REBOOT 00 unanswered.

## Interrupted flashing (owner's request, 2026-11-25)

The owner's RM-320 was bricked by a flash that wrote data but did not finish (no proper FLASH_END + REBOOT before
the phone restarted). In `nokia_flash/src/commands/flash.zig` (both the committed f16f6a5 and the working tree)
every failure between the first erase and step 11 (`FLASH_END` 0x09/02 00, `REBOOT` 0x04/02 00) returns at once:
a failed erase prints FAILED and returns, any send/receive error propagates through `try`. The FLASH_END answers
are not checked either (it prints "OK" whatever comes back), and a partial `sendSubRegions` count does not stop the
run. So a broken run can leave the phone with erased or half-written partitions and no FLASH_END, or end with
FLASH_END + REBOOT over incomplete images. Neither is recorded anywhere in the tool's docs or history.

What this bench can catch once step 4 works (modem side; the application side needs step 6):
- **Kill at each step**: run the flasher against an isolated session, stop it after N frames (a `--stop-after`
  in pcport replay, or killing the flasher), power-cycle the modem machine on the same NOR image, and record
  what NOLO/MCUSW do: boots, falls back to the update server, or dies. One test per stop point.
- **Invariant checks in the flasher** (tests in the flasher's repo against a fake or the emulator): every exit
  after the first erase must go through a "finish" path; FLASH_END answers must be checked; a partial region
  count must stop the run before FLASH_END.
- **The same for the N8**: its modem side (ISASW, docs/research/n8-cmt-emulation.md) has a NOR/OneNAND model too;
  the bench carries over once its update server runs. The N8's application side (OneNAND, its own loader) is a
  separate board project, as for the N95.

### Judging "will it still boot / still flash over USB" without a full board (2026-11-25)

The emulator will not model the whole phone, so the verdict is not "boot the real board and watch". It rests on
the boot chain instead: what runs from where before USB flash mode is available [I: BB5 design as documented in the
owner's notes and docs/research/n95-cmt-emulation.md; to be checked per partition]:
- The boot ROM is in the chip and never written: the ROM's serial/FBUS boot (the service-box route) always remains.
- Modem side: ROM -> NOLO (NOR) -> MCUSW or the update server. Here this part is **run for real**: after a
  simulated interruption the n95-cmt machine boots NOLO from the same NOR image file, so whether NOLO still starts,
  authenticates, and can still take an update is observed, not guessed (with the step-5 stand-in, authentication
  also fails on a half-written image as on the phone).
- Application side: ROM -> X-LOADER/PRIMAPP (the loader that offers USB flash mode) -> SOS. Not emulated; judged
  statically: after the interruption, are the loader partitions untouched, or completely written and matching
  their signed hashes? Untouched or complete = USB-recoverable; erased or partial = only the ROM's serial route
  (a box), which is what happened to the owner's RM-320 [I].
- So each stop point yields: modem side observed (boots / USB update possible / dead), application side computed
  from the partition map and the write log. The order Phoenix writes things (erase all, then program, CMT before
  APE) decides which stop points are dangerous; the table of dangerous windows is the result, and the flasher's
  job is to keep them short and never reboot inside one.

### Step 7: the table of stop points (2026-11-26) [V modem column, I application column]

`python3 tools/cmt/flashbench.py interrupt SESSION --out DIR [--points ...]`: one whole flash (both captures, both
processors) on a fresh `--modem real` session whose application flash model first holds the firmware the phone had
before (the same release [I]); after each stop frame the state a power cut leaves is saved: the modem NOR (QMP) and
the application side judged at once (each loader copy and SOS image intact / erased / partial, the chain); then every
NOR is **cold-booted on the modem machine** and what it does is recorded. Tests: tests/flashbench_test.py
InterruptedFlash (`FLASHBENCH_BOOT=1`). RM-320 captures:

| cut after frame | modem (cold boot, observed) | application side (judged) | loaders p/s | core / rofs |
|---|---|---|---|---|
| 400 | bank 1: normal (MCUSW runs) | boots | intact / intact | intact / intact |
| 1000 | bank 1: normal (MCUSW runs) | boots | intact / intact | intact / intact |
| 2216 | bank 1: update agent (USB reflash possible) | boots | intact / intact | intact / intact |
| 2219 | bank 1: normal (MCUSW runs) | boots | intact / intact | intact / intact |
| 2366 | bank 1: normal (MCUSW runs) | boots | intact / intact | intact / intact |
| 2390 | bank 1: update agent (USB reflash possible) | boots | intact / intact | intact / intact |
| 2405 | bank 1: update agent (USB reflash possible) | boots | intact / intact | intact / intact |
| 2500 | bank 1: update agent (USB reflash possible) | boots | intact / intact | intact / intact |
| 2799 | bank 1: update agent (USB reflash possible) | boots | intact / intact | intact / intact |
| 2804 | bank 1: update agent (USB reflash possible) | boots | erased / intact | intact / intact |
| 2822 | bank 1: update agent (USB reflash possible) | no loader: only the boot ROM's serial route (a box) | erased / erased | erased / erased |
| 2829 | bank 1: update agent (USB reflash possible) | no loader: only the boot ROM's serial route (a box) | partial / erased | erased / erased |
| 2849 | bank 1: update agent (USB reflash possible) | loader only: USB flash mode reachable [I] | intact / partial | erased / erased |
| 2869 | bank 1: update agent (USB reflash possible) | loader only: USB flash mode reachable [I] | intact / intact | erased / erased |
| 3500 | bank 1: update agent (USB reflash possible) | loader only: USB flash mode reachable [I] | intact / intact | partial / erased |
| 6000 | bank 1: update agent (USB reflash possible) | loader only: USB flash mode reachable [I] | intact / intact | intact / partial |
| 8000 | bank 1: update agent (USB reflash possible) | boots | intact / intact | intact / intact |
| 8990 | bank 1: update agent (USB reflash possible) | boots | intact / intact | intact / intact |
| 8996 | bank 2: normal (MCUSW runs) | boots | intact / intact | intact / intact |
| 8998 | bank 2: normal (MCUSW runs) | boots | intact / intact | intact / intact |
| 9000 | bank 2: normal (MCUSW runs) | boots | intact / intact | intact / intact |

- Frames: <= 2219 normal mode (update-server uploads 347..2214, READY 2215/2217, REBOOT 21/04 00 2219); phase 2:
  queries to 2375, modem erases 2376..2390, modem programming 2391..2799, application erases 2803..2822, loader
  areas 2823..2867 (primary copy 0x200..0xB000 first, spare 0xD800..0xEA00), SOS core 2979..5183, ROFS 5189..6891,
  user data 6899..8989, FLASH_END 8995 (modem) / 8997 (application), REBOOT 8999 / 9000.
- **The modem side never dies**: until its FLASH_END the old bank stays bootable and NOLO starts the update agent
  (boot flag still "update") -> USB reflash; after it the new bank boots. Two cuts boot plain MCUSW instead of the
  agent (2219, 2366: after the reboot into the agent, before its PREPARE 6F/08) [I: the agent's start resets the
  boot flag and PREPARE sets it again]; nothing is erased then, so this is harmless.
- **The application side has one dangerous window**: Phoenix erases all application areas first (2803..2822,
  including **both loader copies**: the primary at 2803, the spare at 2805) and only then programs. A cut between
  about frames 2805 and 2848 leaves no loader: only the OMAP boot ROM's serial route (a service box) can bring it
  back [I: that the loader is what offers USB flash mode]. From 2849 (the primary copy rewritten) the loader is there
  and the images behind it may be erased or partial (no Symbian, USB flash mode reachable). Over USB the window is
  about 45 small messages, well under a second.
- **A cut after all data but without FLASH_END + REBOOT** (8990, the owner's RM-320 case): both sides are recoverable
  over USB in the emulator. So the RM-320 brick needs something the capture's order does not show: a run that
  stopped inside the loader window, a flasher that wrote in another order, or a failure that is not a cut [I]. The
  bench checks the owner's flasher's own order and error handling (below).
- **The owner's flasher on the bench** (`nokia_flash flash ups_cmt.bin ups_ape.bin --c0r --v13 --fpsx` with
  `NOKIA_FLASH_QEMU`): phases 1-3 complete in ~45 s, every application region byte-identical to the capture, the
  modem boots its new bank with the signatures checked, factory set done (test OwnersFlasher). Bug found on the way:
  its first post-flash message came while the modem reset and was dropped (now held until the modem's SOS media is
  up, H-cmt-pc-port-hold).
- **Faults** (syborg-modem `apefault=N`, e.g. `SYDB_QEMU_EXTRA="-global syborg-modem.apefault=N"`: the application
  server refuses its Nth DATA block, status 0x01): the flasher logs "continuing as Phoenix does" and goes on to
  FLASH_END + REBOOT. Block 1500 (ROFS): "Flash complete!" (exit 0) with ROFS partly written: the phone will not
  start Symbian, the loader is there. Block 2 (the new X-LOADER header): the primary loader copy is partial and the
  phone survives on the spare copy; the flasher still says "The flash itself is complete". Whether the real update
  server refuses FLASH_END after a failed block is [I] (ours answers OK and notes it in the journal). The owner's
  call (2026-11-26): keep Phoenix's behaviour, and the flasher prints an alert on stderr at the end ("*** ALERT: N
  answer(s) during flashing carried a warning status ...", with the first one) [V: block 1500 run].
  The factory set that got no answer in some of these runs was a bench race, fixed: the flasher's first post-flash
  query went out right behind REBOOT 02 and reached the agent before its reset (a phone's USB is gone then); PC
  messages after a REBOOT are now held until the reset (H-cmt-pc-port-hold; pcport_test
  PostFlashQueryLostBeforeReset).

## Signatures (step 5, 2026-11-26) [V unless marked]

The whole modem-side chain of the RM-320 files verifies offline (`tools/cmt/bb5sign.py`), and the boot ROM
stand-in checks it at every boot (map `otp-rkh`, H-cmt-tocboot). All signatures: RSA-1024, e = 3, PKCS#1 v1.5 with
SHA-1, the signature big-endian, moduli little-endian.

| Link | What is signed / hashed | By |
|------|-------------------------|----|
| OTP root key hash (RKH, 16 bytes) | SHA-1 of KEYS key 0 (KEYS[4:140]: exponent, length word, modulus), first 16 bytes | fused in the chip |
| KEYS (sub-TOC partition, 0x580 bytes) | everything before its signature (0x444) | KEYS key 0 (self) |
| BB5 header (NOLO, UPDAPP, DSP0, MCUSW; magic 0x809795a3) | header[0:+0x18] (0x168); signature at +0x350 | KEYS key [+0x04] (2) |
| BB5 image | SHA-1 of [entry +0x1c, last +0x20 + 1) = header +0x24 | (the signed header) |
| PAPUBKEYS ("UPAP", "RAP Certificate 96 v1") | everything before the signature (0x48 + 144 x count) | KEYS key 1 |
| PA programs in PASUBTOC | 13 signatures, ranges not worked out | KEYS key 1 |

- KEYS key 0 is in no other place than KEYS and its hash is the RKH: the boot ROM trusts it by the fused hash [I
  that the ROM holds nothing more]. The RKH is the value a phone reports as "root key hash" (6F/84 type 0); the
  PAPUB ID (type 2, `9c5ea53a...`) is the SHA-1 of PAPUBKEYS' root list, the "fused root hash" found first
  (2026-11-25): it is the PAs' root, not the boot chain's.
- **The C0R carries 4 variants of every signed modem partition** (one per root key; descriptor bytes 0-15 = that
  key's RKH: `38f3...`, `caee...` = RM-320 production, `f2d7...`, `9a28...`) and 2 of each application-side one
  (descriptor byte 32 = the ASIC: 0 CMT, 1 APE). A flasher programs the variant whose RKH the phone reports;
  `tools/cmt/nor.py` now does the same from the profile (`[modem_cpu] root_key_hash`) and writes KEYS and
  PAPUBKEYS too. Bug fixed with it: it mixed variants (the first of each) and left KEYS out, so no chain verified.
  The RKH-built NOR is byte-identical to what the RM-320 flash wrote, in every signed part.
- **Boot**: tocboot takes a bank only when KEYS -> RKH, KEYS' self-signature and NOLO verify; NOLO's ROM call 0x14
  (UPDAPP, MCUSW) and MCUSW's secure-gate call 0x14 (DSP0) verify with that bank's KEYS. A changed bit in MCUSW:
  NOLO prints "Image authentication failed" and stops; in NOLO: the bank is not bootable (with no other bank: a
  dead modem). Tests: tests/cmt_probe_test.py Bb5Chain (synthetic test keys), BootRomChecks (the C checks on the
  same synthetic NOR), NorFromC0r.
- **6F/84** (ADL_LDR_GET_MS_INFO2): answered by the board, byte-identical to the capture (H-cmt-ms-info). The
  agent builds it from protected applications (PA_ESN command 0x11, PA_CCC 0x15 and 1 through the secure gate) on
  per-phone data; running real PAs means emulating the chip's secure mode and inventing per-phone data, so it was
  not done. The owner's flasher needs this answer (it picks variants by the RKH in it, and checks the status).
- Not modelled: the update agent's own security calls while flashing (secure gate functions 0x0a, 0x0f, 0x12 =
  run a PA from PASUBTOC (~250 times per flash), 0x13, 0x17, 0x18, 0x1a, 0x1d: all answered 0; the flash still
  goes through byte-identically). So a corrupted image is not refused by the agent while flashing [I whether the
  real agent would]; it is refused at the next boot. VECTORS (0x880000) has another header layout, not checked.
  The application side's chain (its own RKH, X-LOADER/PRIMAPP/SOS headers): step 6.

## Try before a real phone (2026-11-26)

`tools/cmt/flashbench.py try SESSION --out DIR --cmd 'flasher args' [--cmd 'PID=0x0105 flasher args' ...]` runs
the owner's flasher commands on a fresh linked phone (RM-320 seed, its real modem firmware, the application flash as
the RM-320 files leave it), then judges both processors as after a power cycle: the modem NOR cold-booted (normal /
update agent / no bootable bank) and the application side's loaders and images; it also lists the NOR bytes that
changed. Meant for every new command before it meets a real phone.

First finding [V]: `nand-read` (ADL NAND_DUMP) sent prepare-for-flashing (6F/... prepare) first. The update agent
then clears bits of its SUSD boot flag (NOR 0x11fc08: f0 -> c0), and after a power cycle the modem starts the update
agent again instead of MCUSW: the phone shows flash mode and looks bricked, though a whole flash (ending with
FLASH_END) recovers it. `--noflash` alone leaves the flag alone (normal boot after a power cycle). NAND_DUMP itself got
no answer from the emulated update agent. nokia_flash now sends prepare only with `nand-read --prepare`. Whether the
owner's second N95 was lost this way is not known (the owner does not remember the command).


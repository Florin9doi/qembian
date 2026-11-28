# Running the Nokia N8's own modem software in QEMU (RAPUYAMA, ISASW): state and log

Goal (owner, 2026-11-24): as for the N95 (docs/research/n95-cmt-emulation.md), run the N8's (RM-596, 011.012)
own modem firmware on an emulated CPU next to the phone, offline and without a SIM first, to get real ISI
answers and, in the long run, drop the modem stand-ins. [V] = seen in the code or a run, [I] = inferred.

## 1. The big finding: the N8 has no separate modem CPU

On the N95, the modem (RAP3G) is a CPU of its own with its own NOR flash, NOLO loader and firmware (MCUSW).
On the N8, RAPUYAMA is one chip with **one ARM1176** (680 MHz) [V]:

- The boot chain (boot ROM -> **ADA** "RAMSET SW" in SRAM -> **RAP3NAND** "nloader_92_201034" in SDRAM) runs on
  that ARM. RAP3NAND loads every image from the OneNAND, authenticates them and **jumps into the Symbian core**
  ("Start SOS at 108FF000 (->10900000)") on the same CPU [V: probe run]. Its "SMP start" hook is a stub (-99).
- The modem software **SOS*ISASW** (ISA software, tag CMCU0) is loaded by RAP3NAND to SDRAM 0x10480000 and runs
  as a **partner OS** under Symbian on the same core: karap.dll (`base_rapu\assp\rapu\partneros\
  DSpecialMemoryBlock.cpp`, the "SOS-ISASW" block), the N8 bootstrap (authenticates ISASW with boot-ROM function
  0x14), sisa_wrapper.dll (the glue: DSisaExtension, "CMT down"), isaaccessextension.dll (ISI to/from it).
- ISASW talks to Symbian through two function tables: Symbian's **sos_dispatcher** (31 slots: interrupt bind,
  linear-to-physical, ISI send, idle, cache operations, reset, power) and ISASW's **isa_dispatcher** (run the
  scheduler, interrupt enter/leave, ISI receive, sleep checks): docs/research/n8-sos-dispatcher.md.
- The DSP (SOS*DSP0, loaded to 0x10200000, started by LDSP) is a separate core [V: "DSP code started", "No
  response from DSP"].

So "another CPU" for the N8 means: **we give ISASW a CPU of its own** (the n95-cmt probe machine, ARM1176) and
play its host (Symbian's partner-OS support) there, instead of running it inside our EKA2 kernel. The phone side
stays as it is and talks to it over the same link as the N95's (syborg-modem link mode) once the ISI bridge is
in (section 6).

## 2. Flash and images [V]

The core .fpsx (`roms/RM-596/011.012/RM-596_011.012_79.92_prd.core.fpsx`) is the OneNAND's logical image:
partitions at their locations, block 10 (0x140000) holds the SWBL TOC (SWBL, ADA, KEYS, R&D, PRIMAPP, RAP3NAND,
SOS*DSP0, LDSP, SOS*ISASW, SOS+CORE, SOS+ROFS1, with load addresses), the root TOC at 0x40000.
`SOS*` partitions are raw deflate after the record (ISASW: 1 KB record, stream from +0x400; the cores: from
+0x3d0). Inflated: ISASW 4 092 568 bytes (code from +0xc00, VA of inflated offset 0 = 0xc6300400, entry =
record +0x148's 0x1000 = VA 0xc6301000), DSP0 2 150 200 bytes. Strings: "Nokia N8-00 RM-596", `hal_i2c_rapu.c`,
296 source names; mostly Thumb.

`tools/cmt/n8img.py` lays the .fpsx out as `build/n8-cmt/onenand.img` (512 MB) + `.spare`, adds an empty BML
format (`tools/cmt/bml.py`, section 4) and writes ADA.part / RAP3NAND.part.

## 3. The boot chain on the probe (n8-cmt.map): ADA -> RAP3NAND -> "Start SOS" [V]

`python3 tools/cmt/probe.py --cpu arm1176 --boot map --map tools/cmt/n8-cmt.map --entry 0x300003d0 --secs 60`
(about 45 s wall to the jump). NOLO's log, decoded from the trace port (`tools/cmt/xti.py`):

```
loader_sdram_init / CS0 : 256 MB (Row: 14, Col: 10) / DDR 256 MB (32bit) configured (172800 kHz)
RAMSET SW : (Sep 18 2010) / MuxOneNAND (CS0) configured (57600 kHz) / Reading TOC from block 10
NLoader copied to SDRAM / HW : RAPUYAMAv1.10 PA / Gazoo : v2.0 / CBUS : 4723 kHz / init IC2_2 controller done
SW : nloader_92_201034 (Sep 18 2010 14:18:38) / Startup Reason: 00004404 / Set Gazoo VCore (1425000 uV)
Set MCU/DSP speed: 680228 kHz/263314 kHz / Enable MMU / SWBL1 selected / Startup mode : Normal
Build TOC in SDRAM / Check pageable part for : SOS+CORE / Copy images to SDRAM (SOS+CORE, PRIMAPP, PASUBTOC,
PAPUBKEYS, GENIO_INIT, NPC, CCC, HWC, SOS*DSP0 (inflated), LDSP, SOS*ISASW (inflated)) / Authenticate PMM Loader
Read PMM data (Partition : 10) / STL Open error / Disable MMU / Coma initialization PASS / LDSP loaded by Nloader
DSP code started / No response from DSP / Genio authentication OK / HW configuration in SDRAM (0x1ffff000)
Total bootup time 936 msec / Start SOS at 108FF000 (->10900000)
```

hw_conf records the loader leaves (0x1ffff000): SDRAM 256 MB at 0x10000000, OneNAND 512 MB (ids ec/50/31), TOC
0x101ff000, PDRAM 16 kB at 0x30000000, non-MCU area 384 kB at 0x100e0000, MDI buffer 764 kB at 0x10140000, ROM
jump table 0xfffd1200, startup reason.

Stops passed (each fixed in the map or the machine; regression tests in tests/n8_cmt_test.py):

| # | Stop | Fix |
|---|------|-----|
| 1 | RAP3NAND linked where? scatter-load UNDEF at 0x10010580 | record at 0x10010000, entry +0x3d0 (record +0x148) |
| 2 | stack 0 before the loader sets its own | map `sp` (what the earlier stage leaves) |
| 3 | 0x205007fc / 0x20500730 self-clearing bits | `val ... 0` |
| 4 | "Unknown ASIC type" / "HW / SW version mismatch (1.0 <-> 1.1)" | chip id 0x1107 (type 7 = "UYAMA", v1.1: what the loader accepts) |
| 5 | "No EM ASIC" | CBUS device 1 reg 0 = 0x0c20 (Gazoo v2.0) |
| 6 | PLLs 0x2003260c/262c/264c lock bit 4 | `orbits` |
| 7 | I2C bus 2 (0x20032500) | the N95 I2C model |
| 8 | "BSI out of range" -> power off | CBUS dev 2 reg 2 bit 0x800, dev 1 reg 0x16 bit 0x400 |
| 9 | "Vbat : 0" -> power off | Gazoo ADC channels (Retu model) |
| 10 | loader maps 1 MB of SDRAM only (size from ADA's block at 0x30003e80) | run ADA first (the real earlier stage) |
| 11 | SDRAM controller 0x09000000 | `orbits 0x09000014 1`, `loop` for the +0x60/+0x64 handshake |
| 12 | ADA's TOC block from the boot ROM's boot info (0x300003e0, magic 0x5342) | `pokev` of block 10 (boot-ROM stand-in) |
| 13 | boot-ROM service at 0xfffd120d (form: r1 -> {fn, a1, a2}, 0x1f = authenticate) | `bootrom` stand-in, window from 0xfffd0000 |
| 14 | OneNAND not modelled in QEMU 11 | `onenand` model (syborg_cmt_onenand.h, own code; QEMU 9's removed onenand.c read for semantics) |
| 15 | "BML Open error: 801A0000" (no BML format in flash files) | empty XSR BML format in the reservoir (bml.py): pools ULOCKPCH / LOCKPCHD, sector units, spare markers at offset 2 |
| 16 | OneNAND Cache Read 0x0e / 0x0c: pipeline (address = page to prefetch, previous page delivered) and DataRAM ping-pong starting at the named buffer | onenand model; before: "Zlib error : -3" |
| 17 | hash of the pageable core: one control write for the whole message | sham streaming mode (unit-tested against hashlib) |
| 18 | 32 kHz counter at 0x20033350 still: elapsed 0, the loader skipped its jump, fell into address 4 | `counter` |
| 19 | the bootstrap's ISASW authentication at 0xfffd1209 (N95 form, function 0x14) | second `bootrom` entry (stub placement for entries 4 bytes apart) |

## 4. BML (Samsung XSR) on-flash format, as RAP3NAND reads it [V]

Device record (0x10007dbc): +0x1c 4096 blocks, +0x1e 86 reservoir blocks, +0x22 256 sectors/block, +0x24 64
pages, +0x28 reservoir start 4010, +0x2e spare offset 2. All BML metadata addresses are 512-byte sectors.
A "valid unit" = two identical sectors, spare bytes OFF+3 and OFF+0x13 = 0xfe, bytes 6 and 0x16 nonzero
(FUN_1001cb94). Pool control blocks: "ULOCKPCH" found scanning up from reservoir start + 2, "LOCKPCHD" scanning
down from the last block (FUN_1001cdac/cc76: sector 0 = header {sig, u16 age, u16 alternate block, u32 0, u32
0}; one of sectors 14/10/6 valid); block-map slots from sector 4, 4 sectors each (signatures 0xfcfe/0xfdfe/
0xfefe/0xfafe, age, (bad, reservoir index) pairs to 0xffff 0xffff; FUN_1001cf1c); the locked pool's sector 2 =
partition information (FUN_1001d144; content as XSRPARTI [I], not checked by this loader). A real phone's
format (bad blocks, real PI) is [I]; ours maps logical = physical.

## 5. ISASW on its own CPU (n8-isasw.map): the partner-OS host

`tools/cmt/n8snap.sh` stops the boot chain at RAP3NAND's jump and saves SDRAM/SRAM (build/n8-cmt/snap/).
`tools/cmt/n8-isasw.map` loads that snapshot and the host program (`tools/cmt/n8host.S`, assembled by
`tools/cmt/build-n8host.sh`, at 0x1fd00000), which the machine's `start` line drives:

1. HOST_INIT (C in syborg_cmtprobe.c): the host page table (VA 0xc6000000 -> PA 0x20000000 peripherals,
   0xc6070000 -> 0xfffd0000 the boot ROM, 0xc6300000 -> 0x10480000 the image, 0xc6800000 -> 0x10980000 data and
   stacks, 0xc6f00000 -> 0x40100000 the trace port, physical flat), the sos_dispatcher table (31 stubs in the
   boot-ROM window, each logged), hw_conf record 0x0b {sos table, where ISASW writes its isa_dispatcher pointer}
   and the map's `hwconf` records (0x1a: the SBIF RAM drive, "rampage").
2. MMU on, high vectors (the host's table), then ISASW's entry (VA 0xc6301000) with r2 = hw_conf: its
   bse_pre_init_novirtual runs, it binds interrupts (0xf6 OS timer, 0x20/0x21 its "fiqueue" software
   interrupts, later 0x99/0xd3 I2C), and **returns to the host** [V].
3. The host loop: `isa_dispatcher[+8]` (run the ISA scheduler) until it returns 0 (idle task 0x30 reached, sos
   0x10 called), `isa_dispatcher[+0x20]` (idle processing), WFI. Interrupts: `isa_dispatcher[+0]`, the handler
   ISASW bound to the line (HOST_IRQ), `isa_dispatcher[+4]`.

ISASW's own trace then shows MTC's start-up:

```
MTC:SU:main() / mon_init() / MTC_Prod_MandatoryInit() / os_init() / Exit main()
MTC:SU:Resume MTC_HI_TASK / MTC_WD_TASK / PMM_FILE2_TASK / MTC_CTRL_TASK
MTC CTRL: task - BEGINS / message handler - BEGINS / ... OS_TASK_INIT / mtc_cmt_mode_active_check() == 0
MTC:SU:mon_pmm_dependent_init() / adc_init() / Lower MTC_CTRL_TASK's priority below MTC_WD_TASK()
MTC:SU:mtc_sisa_idle_loop()
MTC:ASIC WD reset is about to happen. MTC_HI_TASK is not responsible!      <- where it stands
```

Stops passed on the host side:

| Stop | Fix |
|------|-----|
| 1 MB sections cannot map VA 0xc6300000 -> PA 0x10480000 (ran 0xffffffff) | 4 KB pages; a coarse table inherits an earlier section |
| hw semaphores taken at start | `hwsem ... free` (the host frees them) |
| counter at +0x0c | 38.4 MHz (ISASW's microsecond delay: n * 38.4 ticks); 32 kHz made each 1 ms delay take 1.2 s |
| CLREX undefined | `--cpu arm1176` (ARMv6K) |
| sbif_ramdrive.c:456 "rampage_config != 0" -> reset 0x0d | hw_conf record 0x1a (2 MB at 0x1e000000) |
| I2C 0x20032200/0x20032300 reset waits | the N95 I2C model |
| no OS tick | OS timer 0x20033600, line 0xf6: the N95 one-shot layout, 40.96 kHz (os_timer.c passes ms * 5000, counts v * 8192 / 10^6) |
| interrupt storm (the timer line never dropped) | the timer's ack at +0xa0 (bit 2) |
| "fiqueue" software interrupts | `swirq 0x20040280 0x12` (+4 set, +8 clear, line 0x12 + bit) |
| ISASW's trace in RAM | trace port at VA 0xc6f00000 + channel * 0x1000 -> the captured stream; the host stack moved below it |
| ROM calls slid through zeroed peripheral space | VA 0xc6070000 -> the boot ROM (ISASW calls 0xc607120d = 0xfffd120d, function 0x1f) |
| one scheduler pass, then sleep, starved its tasks | loop on isa[+8] until 0 |
| "MTC:ASIC WD reset is about to happen": the WD task's check timer came late | the counter at 0x20033350 at 163.84 kHz in ISASW's view (ticks / 32.768 / 5 = ms) |

**Where it stands (2026-11-25 morning):** ISASW runs on its own CPU without resets: MTC's start-up ends in
its event loop (`mtc_sisa_idle_loop`) and MTC_WD_TASK keeps kicking the power chip's watchdog (CBUS dev 1 reg
0x17 = 0x20), for as long as the run lasts (30 s tried). It waits for work: no phone link and no DSP yet
(section 6).

The last stop, for the record: "MTC:ASIC WD reset is about to happen" 2 s after start (the HI task's
MTC_WD_HI_ASIC_TIMER, object 0x107, event 0x1c8). MTC_WD_TASK got its start event 0xb1 and armed its 800 ms check
timer 0x106, but the check never ran: os_timer.c multiplexes its software timers on one hardware entry and
measures elapsed time with the free-running counter at 0x20033350 as ticks / 32.768 / 5 ms (FUN_c63c12fc). At
the loader's 32.768 kHz it measured 208 ms per 1.04 s pass, so the 800 ms timer needed several passes and the
2 s HI timer (on a hardware entry of its own) expired first. The counter is 163.84 kHz in ISASW's view (4 x the
OS timer's 40.96 kHz); catches on the timer list (FUN_c63c1332, FUN_c63c0d8e) showed it.

Time: the probe runs with `-icount shift=2,sleep=off`; once ISASW idles (WFI), QEMU warps virtual time to the
next timer, so an 8 s run covers hours of modem time. For a linked run with the phone, `--icount
shift=2,sleep=on` (virtual time follows the host clock while idle) [I: to try].

### 5b. MTC start-up to the server groups (2026-11-25, second night) [V]

The phone's first messages reached ISASW (isa_dispatcher +0x34 allocates the block, +0x30 = FUN_c6353072 takes it:
media control to the SOS media task 0x30, the rest to the router side) but nothing came back. The reason was not
the bridge: MTC's start-up had stopped after resuming four tasks (MTC_HI, MTC_WD, PMM_FILE2, MTC_CTRL), so no server
task existed. The task table (0xc681ab24, 0x18 bytes per task, state byte at +0xd: 5 suspended, 3 waiting, 4
ready, 1 running; saved SP at +8) and the waiting task's stack gave each stop in turn:

| Stop | Cause | Fix |
|---|---|---|
| MTC_CTRL waits in em_boot_primary_init | the charger read (I2C bus 3 = 0x20032500, device 0x6b = TI bq2415x, register 3) never completed: the bus's line is 0xd3 (bus 2: 0x99), the map had 0x8a | map lines from the sos 0x00 binds |
| the same read spins | ISASW's hal_i2c is an OMAP3 FIFO driver: STT must clear once the start is out (repeated-start read polls CON), BUFSTAT +0x40 must give the byte count, the last short chunk is RDR/XDR (0x2000/0x4000) not RRDY/XRDY, the RDR handler acknowledges before it reads | I2C model (N95 behaviour unchanged: no FIFO threshold = 1) |
| probe of a second charger at 0x6a hangs | on NACK the driver retries once and acknowledges the old ARDY right after: NACK + ARDY raised at once were eaten | NACK 20 us after STT |
| em_hal_cha_usb.c delay never ends | hal_timer.c's microsecond timer 0x20040180 (38.4 MHz, line 0x24) not declared | `oneshot 0x20040180 38400000 0x24` |
| "assertion failed: hal_timer.c, 867 func_to_call" | a cancelled I2C timeout fired: ISASW masks lines at the RAPU controller 0x20060000 (+0x0c enable / +0x10 disable by number), the host's controller sat at a private address | `intc 0x20060000` |
| OS timer stops after one tick | ISASW's OS locks with +0x88 and ends with +0x90 = 0, and leaves a lock held over its idle | `intc ... nolock` |
| SELFTEST_FAIL (st_sim_clk_loop_test: HW_ST_NO_SIGNAL) | board loop 0x200319d4 bit 16 -> 0x20033508 bit 5 while Gazoo reg 0x0e bit 13 | `setclr` + `loop` (the N95's way) |
| MTC chooses CHARGING | the loader reported start-up reason 0x4404 (USB charger): ADC channel 0x13 (VBUS) was 0x200 | `retuadc 19 0x40`, new snapshot: reason 0x400 |

| CORE_HI_TASK spins at 0xc6361920 | three module reset/ready handshakes (0x2002434c, 0x20024034, 0x20024464 bit 0) seeding the random pool | `orbits` |
| "Device 0x7c synchronization failed" (reset 24) | the fake DSP's first boot interrupt (0x17, raised at reset) was cleared by ISASW's MDI start-up | `dsp running` repeats it every 10 ms until doorbell bit 4 |
| the same, after the handshake | N8 mailboxes are at 0x30003ce0 (M2D) / 0x30003df0 (D2M) (pointers at 0xc682326c / 0xc6823270) | `dsp m2d= d2m=` |
| "assertion failed: hal_mdi.c, 2570" | the N8's long-message D2M entry: flags 0x16 (bit 4 required), word 0 = the buffer's DSP address, buffer = that address big-endian + the frame | `dsp fmt=n8` |
| "MCU MDI ERROR! func: hal_mdi_send_deallocated_blocks" | the MCU returns buffers three per M2D entry (flags 0x19 sub 2) by the 4-byte tag; equal tags = error | the tag is the buffer's address |

Now: "mtc_startup_reason = 0x1 ('MTC_NORMAL')", the DSP is accepted ("PNS Dev Connected 0x7c", MTC sends it
DSP_PRODUCT_INFO_IND, the GENIO configuration, RF control), every start-up group runs (BASIC_SERVERS_1..3 ..
NORMAL_UI, MTC_DEFAULT: "start up groups - ENDS / GROUP_OK"), MTC reaches state 0x0A and broadcasts
MTC_STATE_INFO_IND, which leaves through sos 0x14 to the phone: `ISI CMT->APE res=15 tid=00 id=c0 ... 15 ff 00 15 06
00 00 1e 00 c0 0a 0c`. No reset for the 15 s tried (the remaining log line: "MTC:SU: Problems in NAND writings, set
NAND sync ready to enable resets", the PMM/NAND side that Symbian serves on the phone).

Two corrections to earlier readings: FUN_c63bf172 / FUN_c63bf526 are wait / signal on a semaphore-like object
(0x21, 0x25, 0x26 are objects, not tasks: FUN_c636152e's "resume 0x21" was a mutex around the random-pool
update); SOS media control comes as `02 .. 6c d7 ... <id> 15` (byte 0 = 2, not the SOS media byte), so the host
sends the activate with `isisend raw`.

### 5c. The linked phone (2026-11-26) [V]

`sydb start --modem real` on the N8: about 80 phone requests are answered by ISASW itself. Fixes on the way:
`isihold` (phone messages wait for MTC_STATE_INFO_IND; before it the router answered f0 14), the boot-ROM stand-in
answers ISASW's PA_SL3 lock-info call (PN_SECURITY 08 68 byte 10 = 1; without it NOKIATSY failed and start-up
shut down, state 117), the fake DSP answers the phone's F3 30/32/34/36/.. as the stand-in does. The phone shows
its start-up animation and holds at system state 104; then the phone runs its start-up self-tests over ISI:

- `35 02 {01}` (results) -> ISASW: `35 03 {00 02 | 01 04 0f 04 | 01 04 0c 00}`: test 0x0f result 4 (timeout).
- `35 00 {02}` (run) -> `35 01 {02 00}` (busy), and later ISASW asserts `st_data.c, 1145` and resets itself
  (the probe then ends and the phone's session with it).

Test 0x0f is the DSP part of the self-test server (st_forward_dsp_tests, FUN_c63e3804): ISASW sends the DSP
`E6 03 {00 01}` (inline, object 0x1b) and wants message 0x82 back (`dspreply 0xe6 0x03 0x82 0000` works: "DSP
continue"), then `EB 02 {00 01}` (results get) and wants id 1/3/5/7/9 with [10] status and [11] sub-block count
(st_store_dsp_results FUN_c63e19a6 records them). Tried: id 3 status 1 -> the phone gets `35 03 {01 00}` (status 1;
NokiaDSY accepts 0, 10, 11); id 1 or 9 (status 0/1/2, with or without a sub-block) -> no answer to the phone at
all. Open: the reply that completes the DSP tests with status 0. Other research: docs/research/n8-dsp-replies.md
(0B 5E's 0x55 is ISI fill, not a failure), docs/research/n8-em-current.md (EM's current measurement needs no
hardware in state 0x0A).

## 5d. Flashing: update mode (2026-11-26) [V unless marked]

For a flasher test bench like the N95's (docs/research/n95-cmt-pc-port.md). The N8 has no separate update server
upload into a modem NOR: its update agent is part of the core flash file.
- SWBL TOC (block 10): `SUSD1` at OneNAND 0xC0000 and `SUSD2` at 0x100000 (0x40000 each, erased in the flash files),
  `SOS*UPDAPP` at 0x200000 (deflate after the 1 KB record, 3 058 688 bytes inflated).
- NLoader reads SUSD like the N95's NOLO: with `XTOF`, version 0x00010005, boot flag 0xFFFC at 0xC0000 (the N95's
  layout) it prints "SUSD found at 000C0000, status : 1", "Startup mode : Update", builds a TOC with SOS*UPDAPP,
  PRIMAPP, PASUBTOC, PAPUBKEYS, GENIO_INIT, NPC/CCC/HWC, LDSP, inflates **SOS*UPDAPP to 0x108FF000** and jumps there
  ("Start SOS at 108FF000") [V: probe run with a patched copy of onenand.img]. Other loader strings: "USB -> Update
  Mode", "FOTA -> Update Mode", "Update Agent not found -> Normal mode", "SUSD: USB boot request".
- **SOS*UPDAPP is a Symbian ROM of its own** for RAPUYAMA (TRomHeader at +0xC00 of the inflated image, base
  0x80000000, 3 MB; `tools/romimg.py` lists it): on the probe board it faults at once (no RAPUYAMA platform model).
  It is a **FOTA/FOTI package installer, not a PC flash server** [V, 2026-11-26]: ESTARTCOREOS.TXT says "FOTA/FOTI";
  its one program, `update_installer.exe` ("delta_update_installer"), reads `c:\private\102072c4\update.req` and
  `c:\Data\firmware_update.swupd` from the phone's own FAT (C: = MEDUSII, drive 6), writes the flash through
  raw_memory_driver/memory_map, shows "Updating..." and saves `update.resp` and two state files. The ROM has no
  USB device controller driver (no usbc LDD/PDD; the mass-storage classes in msfs.fsy and usbhostms* cannot run
  without one). So a PC cannot talk to this ROM; NSU/Ovi Suite put a delta package on the phone in normal mode
  and the phone installs it alone [I: how the request and SUSD are written from normal mode]. Without a signed
  .swupd package (none in the owner's files) the installer can only report "Request file ... does not exists".
- **The PC's flash route for the N8 is the RAPUYAMA boot ROM** [I from Phoenix's code, no capture]: Phoenix's
  ta_adl2_impl/cmnmultiflasherfn ("Connection successfully opened to Boot ROM", "Loading secondary boot code",
  "ALIVE message received. Secondary boot started", "ApeAlgorithm"/"CmtAlgorithm", then the ADL flash commands;
  "Boot rom was not detected. Trying to connect to UA..."), NLoader's "SUSD: USB boot request" (normal mode ->
  boot ROM USB), and Nokia's BB5 flash algorithms in the owner's ~/Documents/nokia_tool/Flash: `RAPUv11/v21_2nd.fg`
  (built from `2nd_media_usb_rapx_rom.c`: the secondary boot uses the boot ROM's own USB routines) and
  `RAPUv11/v21_XSR17_alg.fg` (its own USB device driver and XSR 1.6/1.7 OneNAND). Which RAPU revision the N8 is
  and Phoenix's exact boot-ROM protocol are not known yet.
- What a bench needs (revised 2026-11-26): not the update ROM (no PC talks to it). The PC route is the n8-cmt
  probe board (OneNAND model and boot-ROM stand-in exist) with a boot-ROM USB download stand-in (the PC's 2nd boot
  in, the ROM's USB routines that the 2nd boot calls), the 2nd boot and the flash algorithm running natively,
  a USB device controller model (or a stand-in at the algorithm's USB driver) carrying the PC's frames, and the
  boot-ROM/2nd-boot protocol from Phoenix's decompiled DLLs. Built 2026-11-26, and the owner's nokia_flash flashed a
  real N8 the same day: docs/research/n8-usb-flash.md. Up to bulk mode both programs use the ROM's USB routines; in
  bulk mode a stand-in replaces the algorithm's own USB driver. With no capture, the checks would be the bench's own levels: the answers
  consistent with the agent's code, the OneNAND contents against the flash files, the BB5 chains (the N95's scheme:
  KEYS at 0x142A00 with RKH `916f7521...` and its self-signature, ADA and RAP3NAND verify with tools/cmt/bb5sign.py
  [V]; the compressed SOS* images pass the header signature, their image hash is not over the stored bytes [I: over
  the inflated image]), and the boot after the flash (ADA -> NLoader -> authenticate -> Start SOS).

## 5e. Home screen on the real modem (2026-11-27) [V unless marked]

`sydb start --modem real` on the N8 now reaches the Offline home screen. The start-up self-tests' DSP part no
longer stops it (the phone runs its runtime tests, `35 00 {02}` -> `35 01 {00 00}`). Two stops on the way:

| Stop | Cause | Fix |
|---|---|---|
| "Lock code:" query at start | the phone checks the factory code itself (PN_SECURITY `08 07 {06 "12345"}`); srvsec verifies it through the security PA (boot-ROM call fn 0x1f, PA command 0x17: in+8 = UTF-16 code, in+0x28 = length; out[0] = 1 OK, 0x55 blocked, else wrong, five wrong ones block it). The stand-in gave status 0: `08 09 {06}` | PA command 0x17 accepts 12345 (H-cmt-n8-pa-code) |
| "Battery low. Activate power saving mode?", 1 bar | the loader's BSI (ADC channel 3, hw_conf record 0x1e) calibrated to 0x1bb, below the normal range 0x1c4..0x577 (em_boot FUN_c6320ac6): battery type 0xff, em_batmon4 parameter error 0x10 (state at 0xc6812f68), "force to low" | channel 3 = 0x280, new snapshot: PN_EM `17 0B` sub-block 16 = `07 07` (H-cmt-n8-bsi) |

Still open: **a headset icon**. ISASW's accessory server (acc_av.c, state at 0xc680701c: +8 = the u32 that 1C 37/39
carry) starts at 1 (= nothing, the only value the phone's saaccessoryservice parser FUN_80d7f254 takes as "no
accessory") and its detector then always picks a type: at its query step it reads CBUS dev 2 reg 2 bit 0x80
(FUN_c6307614 query 0x67; 0 -> type 8 -> state 8, 1 -> type 1 -> state 0x10 / [10] 0x80), and the phone itself asks
for mode 0x10 (`1C 3C {80 01 00000010 01 ..}`). Both show the headset icon. Other inputs it reads: a line level at
0x2003380c bit 7 (query 0x62, control 0x20033804 bits 0x20/0x10; a constant 1 there makes the runtime self-test power
the modem off, a level that follows bit 0x20 does not), an ADC measurement via FUN_c6305116(7, 0xf) (< 600 =
something plugged; not one of the raw channels 4..11). Which combination is "jack empty" is [I]: not found yet.

## 5f. The Belle FP2 phones: 701 and 808 on their own modem software (2026-11-27) [V unless marked]

Both core flash files carry a RAPUYAMA chain like the N8's (ADA, KEYS, RAP3NAND, SOS*DSP0, SOS*ISASW, the same TOC
layout), so the N8's maps run them with the phone's own images: `tools/cmt/n8img.py --device ID --out build/cmt-ID`,
`tools/cmt/n8snap.sh build/cmt-ID belle-cmt.map` (the boot chain to "Start SOS"), `tools/cmt/n8pmm.sh build/cmt-ID
701-isasw.map` (or 808-isasw.map: the PMM drive with the stored time, 5g), then `--map-dir
build/n8-cmt=build/cmt-ID` (probe.py: the map's file paths into that directory, files it lacks stay, e.g. the
shared host program). `sydb start --modem real` works on both ([modem_cpu] in their profiles: `701-isasw.map`,
`808-isasw.map`).

| Stop | Cause | Fix |
|---|---|---|
| ADA: "PA command: not modelled", no NLoader | the 701/808 ADA's authenticate call (fn 0x1f) has a non-zero 5th word: taken for the PA form | PA form = six words ending in 2 (syborg_cmtprobe.c) |
| NLoader: "HW / SW version mismatch (1.1 <-> 2.1)" | built for RAPUYAMA v2.1 | NLoader sees 0x2107: map `valpc` (a read value by PC range) |
| ADA stalls at 0x2040005x with 0x2107 | for a v2.x chip ADA enters the TrustZone secure world (SMC into the boot ROM) | ADA keeps seeing 0x1107 (valpc only for NLoader's 0x10010000..0x10100000) |
| ISASW data abort at once (dfar 0x75657571) | the Belle ISASW is linked at VA 0xc6200400 (entry 0xc6201000), not 0xc6300400; its partner-OS block is one contiguous range 0xc6200000.. = 0x10480000.. | belle-isasw.map page table (isasw-common.map: the rest, shared with n8-isasw.map) |
| ISASW: undefined instruction 0xc628d8d8 | its boot-ROM calls go through the secure monitor (SMC #0) for every chip: the gate wrapper packs them as the N8's does | the one call into the gate redirected to the stand-in's non-secure entry 0xc607120d (`pokev`, per build: 701 0xc628dada, 808 0xc6290a1a) |
| assertion st_data.c 3621 / 1191, power off | the Belle ISASW runs background self-tests at start; the DSP part (E6 03, then EB 00 run / EB 02 results) went unanswered | `dspreply 0xe6 0x03 0x82`, `0xeb 0x00 0x01 0000`, `0xeb 0x02 0x03 0000` (status 0 [I]) |

Result: the **701** (its Delight 1.1 variant; the stock 113.010.1506 fails on a fresh boot with the fake modem too:
alfredserver KERN-EXEC 3) and the **808** (seed) reach their Offline home screens linked to their own ISASW
(start-up state 110), battery full, no headset icon on the 701. Open: **the 808 asks for the date and time at every
start**: ISASW answers the RTC read (19 0A) with time status 2 (invalid) and date 0, as the N8's and the 701's do
(they do not ask). Fixed in 5g. Tests: tests/n8_cmt_test.py BelleBootChain, Isasw701, Isasw808.

## 5g. Modem time kept: the 808's date query (2026-11-27) [V unless marked]

The N95's "Modem time kept" (docs/research/n95-cmt-emulation.md 10) ported. The time appl of the RAPUYAMA ISASW is
the N95's (hal_rtc_if.c, time_*.c; 808 addresses, Ghidra `/isasw808_c6200000.bin`, base 0xc6200000):

- start-up FUN_c622d86e keeps the stored time only when the power chip's "RTC kept" marker holds (Gazoo reg 5
  bits [5:0] = 0x3d, FUN_c622f1c6; the fingerprint FUN_c622f074 = 0x1a5e0 equals PMM group 8 index 8), the RTC read
  works (FUN_c622f120: reg 3 bits [15:8] < 0xff, reg 3 / reg 4 stable over two reads; Gazoo has Retu's RTC layout),
  PMM group 8 index 1 and 2 are equal and FUN_c622afaa (the alarm lists) passes; else it resets the time
  (FUN_c622ed40: type 2);
- the RTC read reply (FUN_c622e026): status 1 when the record's type (+0xc) is 3, 4 or 5, else 2; RTC lost -> 2.
  Group 8 (descriptor 0xc65a92e8, callback FUN_c622b2aa): index 1 / 2 = 16 bytes {base, elapsed, 0x0064003f,
  type} (the N95's are 12 bytes, index 0 / 1), index 8 = {fingerprint, Gazoo reg 6 low byte}. No backup-battery check
  on this path (the N95 needed Retu ADC 12) [V: valid with the marker and the records alone].
- The PMM lives on the SBIF RAM drive (hw_conf 0x1a, ours 2 MB at 0x1e000000): on the phone the loader's PMM Loader
  (SOS+PMML: "Read PMM data (Partition : 10)", "PMM Partition copied to SDRAM", hw_conf "NAND Flash PMM") fills it
  from NAND partition 10 (STL); here it is empty and ISASW formats it at every start (pmm_file2 directory at the
  drive's start: 16-byte entries {u16 group, u16 index, u16 size, u8, u8 kind}, kind 0xd1 inline data at +8, kinds
  0x11/0x21/0x41 +8 ffffff01, +0xc the data's drive offset), with the time at type 2.

Fix (H-cmt-n8-time): `tools/cmt/n8pmm.sh DIR ISAMAP` runs ISASW once, saves the drive it formatted and sets the
time records to the N95's stand-in {0x6b021aa0, 0, 0x0064003f, 3} (`tools/cmt/pmmram.py`, also `list` / `set`);
isasw-common.map loads it (`loadopt`: only if that phone's file exists) and sets the marker (`cbusreg 1 0x05
0x007d`) and the RTC (`retortc`). [V: records alone or marker alone: status 2; both: 1.] ISI 19 0B now ends `04 04
01 00` on the N8, 701 and 808; the linked 808 boots to its Offline home screen without the date query. The clock it
shows is the session's RTC (the same with --modem table); the date bytes of 19 0B stay 0 [I: meaning].

Seen on the way, not from this change: the fresh 701 Delight starts Restart.exe about 60 s after idle (with time
status 2 as well), the phone asks MTC for a reset (15 06 {07}) and the modem powers off, which ends a sydb session.

### 5h. The PMM drive kept across power cycles; switched off as a session state (2026-11-27)

The drive is now the phone's own: the map line `keep 0x1e000000 0x200000 modem-pmm.bin SEED` (probe.py `keeps`)
loads `<state>/modem-pmm.bin` when it exists, else the n8pmm.sh file (the seed), and with `--state DIR` (sydb
passes the session's drives directory) the probe saves the drive back when the modem powers off and when it is
stopped. Linked, the modem's QEMU runs with `-action shutdown=pause` and is started (`-S`, then `cont`) once the
probe's own QMP monitor (`pwr.sock`) listens; on QEMU's SHUTDOWN event the probe saves the drive, writes
`<out>/power.txt` (`off`, `reset` = the partner-OS host's reset generate, now a shutdown with cause guest-reset,
or `stop`) and ends the machine, so the phone sees its link close.

Finding: the 808's drive saved as ISASW leaves it at its power off breaks the next start. ISASW's self-test server
answers the phone's SELFTEST status request (35 00 {02 00}) with an empty message and calls reset generate with 13
about 11 s into the boot. A drive copied when ISASW takes the phone's MTC_POWER_OFF_REQ (15 03), or one saved at the
reset, starts cleanly [V: each one booted linked, same phone drives]. Between them group 0xd9 index 0 (32 bytes,
hash-like, the same value after two different power offs) and the sectors of group 0x0b index 4 change. So the probe
saves the copy the board takes at MTC_POWER_OFF_REQ (map `keepsync`, H-cmt-pmm-sync) [I: on the phone Symbian's PMM
handler stops syncing as Symbian shuts down]. Verified on the 808: switch off -> `power.off`, drive kept "as at the
phone's power off request"; `sydb power on` -> idle in 32 s, 19 0B time status 1, 35 00 answered (35 01 {00 00}).

The phone side (tools/sydb/daemon.py, docs/sydb.md "Power"): a switch-off keeps the session, `sydb power on`
restarts the modem machine and resets the phone; a modem reset request is a power cycle. Bug fixed on the way: the
restarted probe died when the "power on" request thread ended (PR_SET_PDEATHSIG is per thread); modems are now
started from one long-lived thread (tests/sydb_power_test.py).


## 6. Still to do for "real modem answers the phone"

1. (done) The watchdog stop above; (done) MTC start-up to the server groups (5b).
2. The DSP: ISASW will need MDI answers like the N95's (fake DSP on the PDRAM mailboxes 0x30000000; the loader's
   LDSP "No response from DSP"). The N95's `dsp` model is the starting point.
3. The ISI bridge: ISA -> phone is sos slot 0x14 (logged as "HOST ISI to Symbian"); phone -> ISA is
   isa_dispatcher[+0x1c] (or +0x14, the PhoNet router receive), called by the host with the message in ISA
   memory. Then syborg-modem link mode on the phone (as for the N95) carries both directions.
4. The SBIF RAM drive (rampage) and PMM: on the phone Symbian fills them from its file system; empty here.
5. With-SIM, network: out of scope for now (owner).

## 7. Files

- Maps: `tools/cmt/n8-hw.map` (hardware shared by both), `n8-cmt.map` (boot chain), `n8-isasw.map` (host).
- Tools: `tools/cmt/n8img.py` (images), `bml.py` (BML format), `n8snap.sh` (snapshot), `n8pmm.sh` + `pmmram.py`
  (the PMM drive with the stored time, 5g), `n8host.S` +
  `build-n8host.sh` (host program), `probe.py --cpu arm1176 --boot map`, `xti.py` (trace).
- Machine additions (syborg_cmtprobe.c): `load`, `sp`, `onenand` (syborg_cmt_onenand.h), `section`, `start`,
  `hwconf`, `swirq`, `hwsem ... free`, `oneshot ... ACK MASK`, `include` (probe.py), boot-ROM window from
  0xfffd0000 with stubs 4 bytes apart, the RAPU ROM service form, the partner-OS host (HOST_INIT/IRQ/FAULT,
  31 sos stubs), sham streaming mode.
- Ghidra (owner's project, folder /n8cmt): `isasw_c6300400.bin` (ISASW), `RAP3NAND.img` (base 0x100103d0),
  `ADA.part` (base 0x30000000). Headless decompiles in build/n8-cmt/*.c.
- The agent's API study: docs/research/n8-sos-dispatcher.md.
- Tests: tests/n8_cmt_test.py (fast; `N8CMT_SLOW=1` for the boot chain and the host run), tests/cmt_probe_test.py
  ShamModel (streaming).

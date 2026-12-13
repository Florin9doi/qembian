# Nokia 6708 bring-up

Firmware: BenQ build **KONB2A133014**, the newest of the four sets held (KONB1A111111, KONB2A117011, KONB2A117012,
KONB2A133014; the newest by build number and file dates, its .img of 2006-09-01). The 6708 is BenQ's P30/P31 platform
sold by Nokia: **UIQ 2.1 on Symbian 7.0, EKA1** [V: TRomHeader iRomBase 0x50000000, kernel data 0x80000000; P30 names
in the ROM: CameraP30.pdd, VibratorP30.pdd, P30SchedulePowerServer.exe], on a **TI OMAP1610-class** application CPU
[V: the bootstrap writes UART3 at 0xFFFB9800, pin configuration 0xFFFE1000, DPLL1 0xFFFECF00; EHWAOMAP.PDD] and a
separate modem CPU ("M32": the .M32 / .mot files; QG2.TSY over Muxcomm.csy [I: AT over a 07.10 mux, as the SX1]).
Runs on `-M nokia6708`, a board of its own (`src/qemu-ngage/hw/arm/nokia6708.c`) on QEMU's OMAP1510 made a 1610 by
patches 0021-0027 and the 6630's `nokia6630_soc.c` (GP timers, GPIO, 32 kHz watchdog).

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred, **[doubt]** open.

## State (2026-12-14)

Boots the phone's own kernel to its start-up: EFile mounts the LFFS (C:), the window server, FbServ, QStart, the splash
(the NOKIA logo on the 208x320 screen), EikSrvs, the system agent, settingsvr, the shutdown server and QMasterReset
run; a fresh C: asks for the language (keys: Up / Down / Enter). After it the phone powers its modem CPU on, opens
the 07.10 mux on UART1 and QG2.TSY runs its AT start-up against the board's modem peer (network selection, SIM locks,
SIM files, audio, SMS set-up), and the phone reaches its **home screen** (the Phone application: operator "qembian",
profile "General", signal and battery bars) about 3 minutes after power-on [V: screenshot, session boot] and stays up
(stall 10). Every key is known ("Keys"): the dialer, the launcher, Calendar, Contacts and the Power menu work from the
keypad, and the **touch screen** works (H-6708-touch): taps open applications and menus where they land (Messaging
from the home screen's icon bar, its Message menu) [V session, 2026-12-14]. No sound yet.

```sh
python3 eka1/tools/ngage_phone.py --model nokia6708 [--phone NAME] [--fresh]      # window (the mouse is the pen)
python3 eka1/tools/ngage_sess.py -s NAME --model nokia6708 [--flash FILE] start --catch fatal
```

Hacks: [../../hacks.md](../../hacks.md) "Nokia 6708". Tests: `python3 tests/nokia6708_board_test.py` (flash builder,
QEMU patches, board set-up, the host unit tests `tests/n6708_modem_test.c`, `n6708_i2c_test.c`, `n6708_tsc_test.c`; with
`eka1/n6708/flash.img` and the QEMU build, three boots: the splash (25 s), the keypad (80 s), the modem link and the network selection (~200 s)).

## Files (git-ignored)

| What | Where |
|---|---|
| flash files (one set: `KONB2A133014.*`) | `eka1/n6708_rom/` (copied from the owner's folder "nokia 6708") |
| board inputs: `python3 -I eka1/tools/n6708_flash.py eka1/n6708_rom eka1/n6708`, then `python3 -I eka1/tools/rom_manifest.py eka1/n6708` | `eka1/n6708/`: `ROM.bin` (the core, 31 375 360 bytes), `flash.img` (64 MB NOR), `files.json`, `output/rom/manifest.json` |

| File | Contents |
|---|---|
| `.img` | the EKA1 core ROM, TRomHeader at 0 (base 0x50000000, iRomSize 0x1E00000), + a 5-byte trailer [V] |
| `.cb1`, `.cb2` | 16 MB each + a 5-byte trailer: LFFS blocks (128 KB) 0..127 and 128..255, block numbers in the record headers [V]; the user data area (C:) |
| `.ipl` (29 KB), `.bin` (375 KB) | boot loaders (ARM code) [I]; not run (H-6708-ipl-skip) |
| `.M32` (3 MB), `.mot` (S-records) | the modem CPU's firmware ("BENQ" in its trailer) [I]; not used |
| `.run` | a second 2 MB EKA1 ROM (base 0x50000000) [V header]; a service / flasher image [I] |

## Hardware as the firmware uses it

| Block | Evidence | Board |
|---|---|---|
| memory | bootstrap table 0x50000628 [V]: ROM phys 0x00100000 + 0x1F00000 -> 0x50000000; SDRAM 0x10000000, 32 MB; I/O 0xFFF00000 (1 MB, the kernel's 0x58000000 window); 0xE1008000 / 0xE1011000 (DSP side [I]) | flash at CS0, 32 MB RAM |
| NOR flash | medlffs.pdd: Intel commands 0x60/0xD0 unlock, 0xE8 buffered write, 0x70 status, 0x98 CFI (49 bytes), 0x90 ID read as bytes; accepts device codes 0x880B..0x8810 (Intel L18 family) [V 0x50553bc8]; LFFS at 0x04000000 (CS1), mapped 32 MB [V run] | one 64 MB CFI01 device, upper half aliased at CS1 |
| flash timing | medlffs times every program with the MPU watchdog timer (0xFFFEC800 as a timer, CNTL 0x182) and its interrupt, bound by name "Lv1_WatchDog" (level-1 line 27 [V name table 0x504b8640]); erases poll on a tick timer [I] | QEMU's omap_wd_timer |
| display | OMAP LCD controller 0xFFFEC000: timing0 PPL 208, timing1 LPP 320 [V run] | QEMU's omap_lcdc (patch 0046) |
| interrupts | the kernel's name table (0x504b8640..: `{kernel-data slot, "Lv1_..."/"Lv2_..."}`) names every level-1 and level-2 line | QEMU's 1610 IH (patch 0021) |
| I2C | ei2c.dll ("THelenI2C") drives a byte-register master at 0xFFFB3800 through EKern's helpers (0x504B499C..0x504B4A38): +0x00 slave, +0x04 sub-address, +0x08 TX, +0x0C RX, +0x10 command (bit 2 START/busy, bit 3 read, bit 5 IRQ enable), +0x14 count - 1, +0x18/+0x1C clock, +0x24 activity (bit 2 busy, bits 1/0 errors); interrupt Lv2_I2C (IH2 line 4) [V code]. Not the OMAP1510's 16-bit I2C | the board's model (`nokia6708_i2c.c`, H-6708-i2c) |
| touch screen | a TSC2301 on Microwire chip select 0, driven by exyin.dll through euwire.dll: 16-bit command words (bit 15 read, bits 14:11 page, 10:5 register), one data word per write [V traffic, exyin 0x5057209C / 0x50572120]. Start-up table 0x5057418C: reset 0xBB00, reference 0x18, configuration 0xFFFE, ADC 0x87F6 (the chip runs the X/Y scan while the pen is down). /DAV = "Gpio_Bit2" of the 1510 GPIO block (0xFFFCE000), falling edge [V bind 0x50573730]; on DAV exyin reads X/Y (page 0, 2 words); a timer reads the ADC register and takes exactly 0x47F6 as pen up (0x505725B4); a port scan every few seconds stops the scan (0x63F6), reads X/Y, converts AUX1 (0x23F6), reads register 7 and restores 0x87F6. Raw -> screen: `(w0 x + w2 y + w4) >> 22`, `(w1 x + w3 y + w5) >> 22` with the six words at super page 0x40000994 (physical 0x10400994) [V 0x505721A0, gva2gpa] | the board's TSC2301 (`nokia6708_tsc.c`, H-6708-touch) |
| crash reports | on a kernel fault BenQ's handler writes "Dump info to ram OK ... Password:" on UART3 [V run] | UART3 = third `-serial` |

Kernel addresses ([V] unless marked): Kern::Fault 0x504C9B1C (the P910i's routine recompiled: push {r4-r6,lr}; cmp
reason, #0x10000000), category "PLAT" faults via 0x504C9954; current thread 0x800034D0, object containers 0x8000042C
(literal voting from the P910i, 41 and 14 agree); the DFC queue head 0x80003A24. ekern has 615 exports (the P910i's
546): not the P910i's kernel build.

## Stalls

| # | Symptom | Cause | Fix |
|---|---|---|---|
| 1 | spin at 0x00100330 | the bootstrap waits for DPLL1 LOCK before reprogramming it; QEMU resets it unlocked (the skipped IPL locks it) | H-6708-ipl-state |
| 2 | "Dump info to ram OK" on UART3: Kern::Fault PLAT 19 in the Supervisor | medlffs failed to start (-5), its clean-up unbound a never-bound interrupt (id 0xFF) | stall 3 |
| 3 | medlffs: KErrNotSupported | first: nothing at CS1 (the LFFS lives there); then the device code read as bytes came back 0x0D0D (QEMU gave the low byte for both lanes) | H-6708-flash, patch 0045 (regression test `medlffs_id_read_0d0d`) |
| 4 | idle after the window server started, screen black | the display is the OMAP LCD controller, which the 1610 path had dropped | patch 0046: the splash shows |
| 5 | start-up runs QStart's **second** list (QMasterReset first) | the start-up reason (C:\system\data\startupreasonprovider.ini, QStartupReasonProvider.dll) says master reset [I: a factory C: asks for one]; QMasterReset deletes the C: files of QMasterResetHandler.RSC and should then call CQStartupReasonHandler::RebootL | (expected on a first boot) |
| 6 | everything idle, the splash stays; QStart waits for "MasterResetApp", settingsvr waits in an RFs call, the shutdown server on settingsvr | the kernel's DFC queue (0x80003A24) never drains: the Supervisor sits in poweric.dll -> ei2c.dll, whose I2C byte loop calls the kernel delay 0x504B925C 100 times; that delay read-modify-writes ARM_IDLECT1, and QEMU kept SETARM_IDLE (bit 11) set from the idle loop's last write, so every delay halted the CPU until the next interrupt, with the kernel locked (0x800003D8 = 1) and DFCs held back | patch 0047 + H-6708-idle (regression test `setarm_idle_rmw_halts`): the first-boot language list shows |
| 7 | after the language choice `M32Failure.jpg` (a phone's back slid off, on, the power key: "the modem CPU failed") | M32POWERONP30.DLL pulses the modem's power key (GPIO 9) and waits for MPUIO input 2 ("Armio_Bit2"); nothing raised it. Then: Ecmux's second write never left UART1 (its driver wants the OMAP UART's level THR interrupt); then QG2.TSY waited for 30 bytes from the modem on each channel | H-6708-m32 (regression `m32_failure_no_ready_line`), H-6708-uart1 (`uart1_thr_edge_write_stall`), the modem peer H-6708-modem (`modem_answers_while_off`, `tsy_first_read_30_bytes`) |
| 8 | the splash stays after QG2.TSY's start-up (last: `AT$GLED=1,1,3000;+COPS=0`), CPU idle; QStart waits on `TELE_1_SEM` (count -1) in about half the boots | Tele.app starts in phases (counter at its object +0x18; phase 2 signals `TELE_1_SEM`, 0x509D1B44). Phase 1 -> 3 comes from 0x509D1C10, after a state change (0x50A3B39C) starts an etelqext request (0x51D89CE4, IPC 0x232B to QG2.TSY) whose completion arrives through an observer callback (0x50A84681 -> 0x50A3B9C0). In the stalled boots that completion never came; once (with breakpoints) QG2.TSY completed a request with a null handle instead: ETel's fault "Etel Fault" 11 (0x5027AC1A), shown by the phone's crash screen as "Cat:PLAT Rsn:5b" [V: stacks, trace]. [inferred] a race between QG2.TSY and our ~1 ms answers | modem answers after 20 ms (`N6708_REPLY_MS`, H-6708-modem): 3 boots of 3 past `TELE_1_SEM` (before: 2 of 4) [inferred: few runs]; after `+COPS=0` the modem reports `+CREG: 1,"0001","0001"` (not needed for this step: boots with and without it pass) |
| 9 | QStart waits on `EikPhase2` (count -1); `QEikStartPhase2.exe` (0x5072E550) is blocked in `REikAppUiSession::Connect` (EikSrvc 0x50624090: a synchronous CreateSession to "EikAppUiServer", 0x506240B0) in every boot looked at (5). The Eikon UI server thread is in LSBMULTIPANE.DLL, the status bar pane (EikSrvs.exe 0x50623DC5 -> LSBMULTIPANE 0x50783643 -> 0x50783770 `User::WaitForRequest`), on an etelmm request it sent itself (IPC 3017 = 0xBC9, 40-byte reply, `RTelSubSessionBase::Get` at 0x5028E328, from 0x5078376A) that never reached QG2.TSY [V: trace] | QG2.TSY's network selection never finished. Its state machine (0x51DB5F98, state at +0x24, events: 1 = a final result, 0 = an expected line, -33 = its timer) sends `AT$GLED=1,1,3000;+COPS=0` (state 5), pauses 60 ms (state 6), sends a **bare CR** (state 7: the empty literal 0x51DBF704 through 0x51D8BB00, `"%S\r"`) and wants a result within 5 s; then (state 8) an expected line within 5 s (the `+CREG` report matched), a 60 ms pause (state 9) and completion. A time-out is accepted only in states 6 and 9; anywhere else the request completes with -33 (0x51DB5FB6). The modem peer dropped empty lines, so state 7 always timed out [V: trace of states and events, all 6 session logs show the CR `07 ef 0d 05` unanswered]. The time-out path is also where QG2.TSY completed a null handle in boots slowed by breakpoints (Etel Fault 11, "Cat:PLAT Rsn:5b"; stack: timer 0x51D92B70 -> 0x51DB5FBE -> 0x51D8BE90 -> 0x51DB452C -> ReqCompleted 0x51DB4776 with handle 0) [V: two boots]. ETel's flow control (phone object: counter +0x3C, blocked list +0x40, active list +0x4C; GeneralReq 0x5027AA0A) was not the blocker (count 0) [V] | modem peer: a bare CR is a command line, answered OK [I] (regression `bare_cr_unanswered`); chained lines answered part by part, `+COPS?` in the `+COPS=3,<f>` format, `+CLCK="SC",2` -> `+CLCK: 0` (`cops_chain_unanswered`: the next stop was the 3-format operator query): the home screen shows |
| 10 | about 240 s after power-on (after the first key press in that boot) a kernel fault 0x10000009 in the NULL thread, a data abort at ei2c.dll 0x5056EBC4 | ei2c queues requests while a transfer runs (+0x40 = 1) in a fixed pool of 28-byte entries (0x5056F50C) and writes to the entry without a NULL check; the queued transfers wait for Lv2_I2C, which never came: QEMU's OMAP1510 I2C takes 16-bit accesses only, so ei2c's byte accesses read 0 (the polled transfers at start-up looked done) and nothing raised the interrupt; the pool ran out [V: crash dump, code]. No I2C access was ever logged in any 6708 boot | the board's I2C master (H-6708-i2c; regression `i2c_queue_pool_null`, unit test `tests/n6708_i2c_test.c`): past 300 s, the power IC polled every ~2 s |

| 11 | the touch screen never answers (no stall of the boot: the phone runs, taps do nothing) | exyin's port scan starts an AUX1 conversion and waits for /DAV; with no TSC2301 on the Microwire (catch-all) it never fell and exyin stayed in state 14 for good, the pen path with it [V trace of exyin's entry points] | the board's TSC2301 (H-6708-touch; regression `port_scan_aux_no_dav`, unit test `tests/n6708_tsc_test.c`) |

## Modem

The modem CPU ("M32", its own firmware in `.M32` / `.mot`, not run) is modelled from the board
(`nokia6708_modem.c`, `nokia6708_mux.c`; every line and frame logged as `n6708-at` / `n6708-mux` with `-d unimp`).

| Step | The phone [V: runs, code] | The board |
|---|---|---|
| power | M32POWERONP30.DLL (0x505895B0): a power-chip request, GPIO 9 (1510 GPIO 0xFFFCE000) output high for 0x7530 kernel delays, low; waits for MPUIO input 2 ("Armio_Bit2") | MPUIO input 2 high 50 ms after the pulse, modem on (H-6708-m32) |
| probe | Ecmux.dll (CMUXUart, 0x51DC808C): the precomposed frames `7e 07 ef "AT\r" 05 7e`, a 1-byte read with a timeout; an answer means "running": `AT$POWEROFF` in a frame | off, the modem answers nothing |
| start | Ecmux 0x51DC84AC / 0x51DC87A4: plain `AT`, `ATE0Q0V1`, a 1-byte read, `AT$ERTS=1`, a 6-byte read, `AT+CMUX=1,0,5,512` (07.10 advanced option, N1 512) | `\r\nOK\r\n` each (echo off) |
| mux | SABM DLCI 0 and 1 (later 2, 3), an MSC for each data channel | UA; the modem's own MSC (signals 0x8D); MSC responses |
| TSY | QG2.TSY opens MUXCOMM::1..3, reads 30 bytes from each first (C32 ordinal 27, no terminator), then the AT start-up: DLCI 1 `AT+CGMI/CGMM/CGMR/CGSN`, `AT+CRC=1;+CREG=2;+CUSD=1;+CGREG=1;%CGAATT=0,1;%BAND=1,15`, `+CMEE/+CSSN/+CSCS="HEX"`, `+CREG?`, `%CPRI=1`, `%SATC=...`, `+CFUN=1`, `+CPIN?`, `$GLED`, `+COPS=0`; DLCI 2 `ATE0Q0V1;%CPI=2;+CMEE=1`; DLCI 3 `ATE0Q0V1;+CMEE=1` | 30 bytes (5 x OK) first; answers from `n6708_at[]` (`+CPIN: READY`, `+CREG: 0,1`, ...), OK otherwise |
| network | after `+COPS=0`'s OK a bare CR (stall 9), then `AT+COPS?`, `AT+COPS=3,2;+COPS?;+COPS=3,1;+COPS?;+COPS=3,0;+COPS?`, `+CLCK="SC"/"PN"/"PS"/"PU"/"PP"/"PC",2`, `+CIMI`, `+CSQ`, `+CRSM=192/176,...` (EFs 28435, 28436, 28439, 28440, 28486), `+CGREG?`, `+CPBS="EN"`, `+CPBS?`, `+CPBR=1,0`, `$CSQ=1,10`, `+CACM?;+CAMM?;+CPUC?;+CAOC`, `+CAOC=2`, `$AU...` audio, `+CNMI=2,2,0,1`, `+CSCB=0;+CNMI=,,0`, `+CPMS?` [V: run] | OK to the CR [I]; `+COPS: 0,<f>,"qembian"` / `"00101"`; `+CLCK: 0` for every facility; `+CREG: 2,1,"0001","0001"`, `+CGREG: 1,0`, `+CGATT?` OK only; `+CPBS: "EN",2,2` and `+CPBR` 112 / 911; `+CRSM`: EF_SPN (6F46) "qembian", the CPHS files (6F13, 6F14, 6F17, 6F18) 94 04, so QG2.TSY reads no further; `+CPMS: "SM",0,20,...`; `+CACM/+CAMM/+CAOC: "000000"`, `+CPUC: "",""` [I values, V: QG2.TSY takes them, no further queries] |

The AT dialect is TI Calypso's (`%CPI`, `%SATC`, `%BAND`, `%CPRI`) with BenQ's `$` commands (`$ERTS`, `$POWEROFF`,
`$GLED`, `$AU...` audio). Same mux as the Siemens SX1 (`siemens_sx1_modem.c`), which uses the basic option.

## Keys

ekeyb.dll (0x5055AD60) scans the MPUIO matrix: 4 columns (KBC bits 0-3, drive table 0x5055BC9C), 5 rows (KBR bits
0-4, low = pressed); scan code = table 0x5055BC30 [row * 4 + column] [V]. Its interrupt is id 33 (IH2 line 1,
"Lv2_Keyboard", QEMU's OMAP_INT_KEYBOARD) [V]; the ISR (0x5055AE8C) masks it and queues a DFC (0x5055B044) that
scans, so keys only work when DFCs run (stall 6). The power key is outside the matrix: MPUIO input 1
("Armio_Bit1", high while pressed, both edges; 0x5055B8C0) sends scan code A4 [V]. Ekdata.dll's one conversion
table (0x504B29D8, scan-code blocks at 0x504B288C) gives the key codes [V]. Effects seen on the home screen, the
launcher and the dialer (2026-12-14) [V], host keys (H-6708-keymap):

| Row \ col | 0 | 1 | 2 | 3 |
|---|---|---|---|---|
| 0 | B4 App0: the Phone key (idle screen <-> dialer) (F6) | A7 Device3: the launcher (F5) | A5 Device1: side up (list up; the Sounds volume dialog) (PgUp) | A6 Device2: side down (PgDn) |
| 1 | 08 Home: **1** (outside the dialer: the launcher) | A8 Device4: **2**, four-way up (Up) | 0A PageUp: **3** | C4 EKeyYes: Send (the call list) (F3) |
| 2 | AA Device6: **4**, four-way left (Left) | AC Device8: **5**, confirm (Enter) | AB Device7: **6**, four-way right (Right) | B7 App3: Contacts (F8) |
| 3 | 09 End: **7** | A9 Device5: **8**, four-way down (Down) | 0B PageDown: **9** | B6 App2: Calendar (F7) |
| 4 | 85 `*`: **\*** | B9 App5: **0** | 7F `#`: **#** (F10) | B5 App1: no effect seen [doubt] (F9) |
| MPUIO 1 | A4 Device0: power (the Power menu: power off, profiles) (F12) | | | |

Digits are the host digits. Ekdata also maps C5 (EKeyNo), 0C (Insert), 80-84 (`[ ] - = /`), 94 (Menu), 95
(BacklightOn), A4 and B8, which no matrix position sends.

## Open doubts

- [doubt] What B5 (EKeyApplication1) does; nothing seen on the home screen, the launcher or the dialer.
- [inferred] Every I2C slave acknowledges and reads 0 (the power IC 0x48's reg 01, 0x32's seven registers): what
  the phone got before the I2C model too; real values (battery, charger) are open.

- [inferred] SETARM_IDLE is a one-shot action bit on the chip (the kernel's own delay loop read-modify-writes
  ARM_IDLECT1, which would idle real hardware too if the bit stayed set).
- [doubt] What the modem really sends first on a new channel (QG2.TSY only needs 30 bytes); what its answers to
  `$ERTS`, `%CPRI`, `%SATC`, `$GLED` are; whether MPUIO input 2 is a level ("running") or a pulse.
- [verified] "Etel Fault" 11 (QG2.TSY completes a request whose handle is 0) comes from the network selection's
  time-out path (stall 9), seen in two boots slowed by logging catches; why the handle is 0 there (an internal
  request with no client [I]) is open. Gone with the bare CR answered.
- [doubt] In 1 of 3 runs of `tests/nokia6708_board_test.py` (2026-12-14) two boot tests failed: in the modem-link
  boot the phone restarted after the language keys (the bootstrap ran again) and never powered the modem. The boot
  tests press keys after fixed sleeps (80 s), so a slow host may hit an earlier screen [I]; not reproduced.
- [inferred] A real modem answers a bare CR with OK (QG2.TSY waits 5 s for a result and fails the request
  without one, so the real modem must answer something); what it really sends is [doubt].
- [doubt] A kernel fault "...r 2301 problem" from euwire.dll (the µWire driver; "Bind Armio1 for 2301 problem")
  seen once at 193 s, when the language list had not shown, before the TSC2301 was modelled; not seen again.
- [inferred] The TSC2301's AUX1 (0x800), BAT1/BAT2 (0xA00) and TEMP (0x400) results: mid-scale guesses; what exyin's
  port scan feeds (battery, temperature) is open. A conversion takes 10 ms (the rate taps are sampled at).
- [doubt] Page 0 register 0x0C, written 0 by exyin at start-up and after every port scan: not in the TSC210x map.
- [inferred] /DAV rises when page 0 is read (the family's behaviour); exyin reads X/Y on every DAV, so it never matters.
- [doubt] Messaging leaves a "Reading SIM card" box (empty after a while) on screen: the SIM message store over AT
  (`+CPMS` / `+CMGL` answers) is the likely cause [I], not checked.
- [doubt] Whether the flash is one part or two (CS0 / CS1), and the parts; the .ipl/.bin placement in the boot area.
- [doubt] Whether the MPU watchdog timer needs a load value from the IPL: medlffs never writes LOAD_TIMER, so each
  program waits the reset count (0xFFFF), about 150 ms at QEMU's armwdt_ck [I]; writes go at ~24 per second.
- [inferred] 32 MB of RAM: the bootstrap table's RAM entry; the phone may have more.

## Next

1. Stall 8's race: was it stall 9's time-out (the etelqext request 0x232B may be the network selection)? Not seen in
   the 5 session boots and 4 test-suite runs since stall 9's fix (the 20 ms delay still on); `N6708_REPLY_MS=1` would tell whether the delay can go.
2. The power IC (I2C 0x48): what its reg 01 is (battery level, charger) and answers with real values.
3. Sound: the TSC2301's page 2 (the audio codec, written by the sound driver at start-up) and its I2S / DMA path.
4. The 1610 LCD DMA channel, if the 1510 path shows wrong frames once the UI draws.
5. Messaging's "Reading SIM card" box (the SIM SMS store over AT).

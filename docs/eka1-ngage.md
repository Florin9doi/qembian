# N-Gage QD (EKA1) on the `ngage` board: start here

The original Nokia N-Gage QD firmware (RH-29 V 04.10, Symbian 6.1, EKA1 kernel, Series 60
1.x) boots unmodified on our own QEMU board `ngage`, as `-M ngageqd` (`--model ngageqd`, the tools' default). The
first N-Gage (NEM-4 V 4.03, the same kernel generation) is `-M ngage` (`--model ngage`):
[devices/nokia-ngage-nem4/bring-up.md](devices/nokia-ngage-nem4/bring-up.md). Every phone's firmware has its own folders,
the QD's `eka1/rh29_rom/` (flash files) and `eka1/rh29/` (extraction), the NEM-4's `eka1/nem4_rom/` and `eka1/nem4/`, ...
([../eka1/README.md](../eka1/README.md)). Until 2026-12-03 `-M ngage` was the QD, with its files straight in `eka1/`:
`python3 eka1/tools/ngage_migrate.py --apply` moves an older checkout's files and phones (below, "The phone's files").
This page covers:
- the state of the work;
- how to run the phone;
- how the pieces fit;
- how to debug;
- what to do next.

The same board also runs the **Nokia 7650** (NHL-2NA, Symbian 6.1) as `-M nokia7650`
([devices/nokia-7650-nhl2/bring-up.md](devices/nokia-7650-nhl2/bring-up.md)) and the **Nokia 6600** (NHL-10, Symbian 7.0s) as `-M nokia6600`: per-phone
values are an `NgageModel` in `ngage.c`; the tools take `--model nokia6600`. Its notes:
[devices/nokia-6600-nhl10/bring-up.md](devices/nokia-6600-nhl10/bring-up.md). Run
`python3 tests/ngage-boot-check.py [--model ngageqd|ngage|nokia6600]` after every board change.
The EKA1 tree also holds boards of their own: the **Nokia 9500 Communicator** (`-M nokia9500`, QEMU's
OMAP1510: [devices/nokia-9500-ra2/bring-up.md](devices/nokia-9500-ra2/bring-up.md)), the **Nokia 7710** (`-M nokia7710`,
the same board, S90 Desk: [devices/nokia-7710-rm12/bring-up.md](devices/nokia-7710-rm12/bring-up.md)), the **Sony Ericsson P800**
(`-M p800`, the P910i's board, UIQ 2.0 home screen: [devices/se-p800/bring-up.md](devices/se-p800/bring-up.md)), the **Sony Ericsson P900**
(`-M p900`, the P910i's board, UIQ 2.1 home screen: [devices/se-p900/bring-up.md](devices/se-p900/bring-up.md)) and the **Sony Ericsson
P910i** (`-M p910i`, a PNX4000 board modelled from the phone's code, UIQ 2.1 home screen:
[devices/se-p910i/bring-up.md](devices/se-p910i/bring-up.md)). All eight phones (+ the 3230, `-M nokia3230`: [devices/nokia-3230-rm51/bring-up.md](devices/nokia-3230-rm51/bring-up.md), the 7610 and 6670, `-M nokia7610` / `nokia6670`: [devices/nokia-7610-rh51/bring-up.md](devices/nokia-7610-rh51/bring-up.md), the 6260, `-M nokia6260`: [devices/nokia-6260-rm25/bring-up.md](devices/nokia-6260-rm25/bring-up.md), and the 6630, `-M nokia6630`, S60 FP2 on an OMAP1610: [devices/nokia-6630-rm1/bring-up.md](devices/nokia-6630-rm1/bring-up.md), and the N70, `-M nokian70`, S60 FP3 on the 6630's board: [devices/nokia-n70-rm84/bring-up.md](devices/nokia-n70-rm84/bring-up.md) (its relinked sibling the N72, `-M nokian72`: [devices/nokia-n72-rm180/bring-up.md](devices/nokia-n72-rm180/bring-up.md)), and the 9210 Communicator, `-M nokia9210`, Symbian 6.0 on its own board: [devices/nokia-9210-rae3/bring-up.md](devices/nokia-9210-rae3/bring-up.md)): `docs/device-matrix.md` 2.2b.
Not Symbian but in the same tree and tools: the **Nokia 9000 / 9000i Communicator** (GEOS 3.0 on an x86 PDA side),
`-M nokia9000` in `build/qemu-ngage/build-i386/qemu-system-i386` (the same build script), `--model nokia9000` /
`nokia9000i` in `ngage_phone.py`, `ngage_wall.py` and `ngage_sess.py` (no crash catches):
[devices/nokia-9000/bring-up.md](devices/nokia-9000/bring-up.md).
The **Nokia 9110 / 9110i** (GEOS on an AMD Élan SC450) likewise: `-M nokia9110`, `--model nokia9110` / `nokia9110i`
(boots to the start-up wizard; keys not yet taken by GEOS): [devices/nokia-9110/bring-up.md](devices/nokia-9110/bring-up.md).
The **Nokia 770** Internet Tablet (Maemo Linux on the 6630's SoC): `-M nokia770`, `--model nokia770_2006` / `nokia770_2005`
(home screen, touch, sound): [devices/nokia-770/bring-up.md](devices/nokia-770/bring-up.md).
The **Nokia N800** (Maemo Linux on an OMAP2420): `-M nokian800`, `--model nokian800_2006` / `nokian800_2007` /
`nokian800_2008`: [devices/nokia-n800/bring-up.md](devices/nokia-n800/bring-up.md). The **Nokia N810** on the same board:
`-M nokian810`, `--model nokian810_2007` / `nokian810_2008`: [devices/nokia-n810/bring-up.md](devices/nokia-n810/bring-up.md).

Related documents:

| Document | Contents |
|---|---|
| [eka1-ngage-questions.md](eka1-ngage-questions.md) | the question log (Q1-Q56): every stall, its evidence and its answer, marked [V]/[I] |
| [hacks.md](hacks.md), section "N-Gage QD" | every workaround and guess in the board |
| [../eka1/README.md](../eka1/README.md) | the firmware files, extraction and analysis tools |
| [research/eka1-ngage-feasibility.md](research/eka1-ngage-feasibility.md) | the first feasibility study |

## State (2026-11-11)

- **Boot.** Bootstrap → EKA1 kernel → EFile/EStart → window server → Starter's normal
  start-up list (40+ processes) → Startup (self-test, SIM and security checks) → the idle
  screen (N-GAGE QD wallpaper, softkeys "Contacts" and "Game").
- **Boot time.** About 7 s to the home screen once the phone's flash is kept. The first boot
  formats C: and restores factory settings: about 40 s to the logo, 95 s to the UI.
- **Keys.** The keypad (ekeyb's 6x5 matrix) answers the first-boot time and date queries.
- **Cellular side (NOS).** It doesn't run: its code is scrambled. A stand-in stub and a
  reply table answer what Symbian asks of it: product data, the RTC hand-over, ISI over
  PhoNet (self-test, SIM, security, network "searching", audio, SMS).
- **Idle (2026-11-12).** The CPU sleeps at idle (H-ngage-idle): 0.4% of a host core on the idle
  screen, ~18% during a Crash Nitro Kart race (was 100% always, Q56).
- **Display.** The board shows the window server's screen chunk (H-ngage-fb); lcd.ldd's own
  transfers (probably DMA) aren't modelled.

- **Memory card (2026-11-12).** The MMC controller and the DMA engine it uses are modelled
  (`ngage_mmc.c`): a card image (`eka1/tools/ngage_card.py OUT.img GAME_DIR`, MBR + FAT16) is
  identified, mounted and read (multi-block reads, the phone scans the game's files). Run:
  `python3 eka1/tools/ngage_phone.py --mmc build/ngage/games/snakes-card.img` (or
  `ngage_sess.py start --mmc IMG`).
  **All nine DCT4 phones with a slot (2026-12-24):** 3650, 3660, N-Gage, QD, 6600, 3230, 6260, 6670, 7610 show the
  card in their Memory card application and write "Backup phone memory" to it (`E:\Backup\Backup.arc`; `fsck.fat`
  passes afterwards); the QD and 7610 also restored from it. Until then no write reached the card (the write go
  words are one phase step above the read ones, `ngage_mmc_go.h`), which the 6670 and 7610 showed as "memory card
  corrupted". The drivers write single blocks (CMD24) only in these runs, so CMD25 is still untried.
  The Nokia 6630, 6680, N70, N72 and N90 take the same images and option (another controller, read and written:
  docs/devices/nokia-6630-rm1/bring-up.md "Memory card").

- **Bluetooth (2026-11-12).** The BT module (LPRF on CBus device 5) is a minimal HCI controller
  (`ngage_lprf.c`, H-ngage-bt): the phone's stack starts, Bluetooth is "off" by the phone's own
  setting, RHostResolver::GetHostName works. Needs H-ngage-selftest-stop (an ISI message that
  ends SelfTestServer so BTTestServer frees btldd's only channel). docs/research/ngage-bluetooth.md.
- **Games.** Snakes (card) starts and plays (menu, single-player level). Crash Nitro Kart (3D,
  software-rendered) runs unchanged: menus, Arcade > Quick Race, a race on screen at >= 21 frames/s
  (screendump-limited; ~18% of a host core since H-ngage-idle), the kart drives (key 5 accelerates). No sound.

Not working or not modelled yet: see "Next" below.

## First boot is slow (expected): a blank or white screen for minutes

A factory-fresh phone (no flash file yet, or `--fresh`) formats C: before anything is drawn, so the screen stays
blank or white for a long time. **That is not a hang.** It happens once: the phone's flash file
(`build/ngage/phones/NAME.flash`, `--flash`) keeps C:, and later boots are fast.

| Phone | First boot (blank/white screen, then) | Later boots | Why |
|---|---|---|---|
| N-Gage QD | ~40 s to the logo, ~95 s to the UI | ~7 s | EStart formats C: |
| Nokia 6600 | ~60 s format, then the time query | ~20 s | EStart formats C: |
| Nokia 7610 / 6670 | **~3 min** white screen, then the time query | ~30 s to the time query | as the 3230 |
| Nokia 6260 | **~155 s** white screen, then the time query | not timed | as the 3230 |
| Nokia 3230 | **~150 s** white screen, then the NOKIA splash | ~30 s to the time query | C: is formatted **twice**: EStart, then the restore-factory-settings script (`FORMAT C:` in RfsServer), ~0.7 s per 64 KB sector |
| Nokia 6630 | **~50-60 s** logo / white screen, then the home-city list (was ~2 min until 2026-12-23) | ~35 s to the home-city list if the city was never chosen; after that: open, stall 26 | mednand formats the NAND's user area (C:); its bring-up.md "Boot time" |
| Nokia N70 / N72 / N90 | **~45-50 s** NOKIA logo (C: formatted), then the city list (was ~2 min until 2026-12-23) | ~35 s to the city list if the city was never chosen | as the 6630 |
| Nokia 9210 | ~95 s to the Home city query (the DataFlash driver scans all 8192 pages and writes its reserve table) | under a minute, straight to the Desk | |
| Nokia 7710 / 9500 | a few seconds (the C: image is ready-made) | same | |

The Nokia 9500, 7710, 6630, 6680, N70, N72, N90, 770, N800 and N810 run their own DSP program on `src/c55x` (each bring-up.md "Sound" or "DSP").
`--dsp stub` starts them without it, as before 2026-12-24, for comparisons: the Symbian phones are then silent, the tablets play only PCM.
`tests/ngage-boot-check.py` makes a missing kept flash by itself with such a first boot, and keeps it in `build/ngage/phones/`.

How to tell it is formatting, without disturbing the phone: `ngage_sess.py -s SESSION status` shows `hit: null` and a
growing uptime. `objects` (it pauses briefly) shows only EKern, EFile, EStart (3 processes) until the format ends. For
proof, a one-shot run with `-- -trace 'pflash_*'` (ngage_run.py) shows the sector erases advancing. Look at it again only
after the times above. The time and date queries then come at every boot (no RTC hand-over yet).

## Running it

One-time set-up:
1. The flash files in `eka1/rh29_rom/` and the extraction into `eka1/rh29/` (`eka1/README.md`: steps 1-3).
2. `scripts/build-qemu-ngage.sh`: builds the board into its own QEMU 11.1.3 tree
   (`build/qemu-ngage/`). It applies `patches/qemu-ngage/*`; the shared Syborg QEMU is not
   touched.
3. After changing the stub, `src/qemu-ngage/nos-standin/build.sh` (it regenerates
   `ngage_nos_stub.h`; then rebuild QEMU).

The phone in a window (one command; it ends the phone when the window closes):

```sh
python3 eka1/tools/ngage_phone.py            # --phone NAME, --fresh, --scale 3, --keep
```

- **The phone's files.** `build/ngage/phones/NAME.flash` holds the phone's own flash: C: and
  its settings, the 64 KB blocks that differ from the firmware. `--fresh` deletes it. NAME defaults to the model
  (`ngageqd.flash` for the QD). The file names its model and the board refuses another model's file
  (`flash=X belongs to -M ...`). Files saved before 2026-12-03 carry no model: every machine still reads them, except
  `-M ngage`, which was the QD then. `eka1/tools/ngage_flash.py show FILE` / `tag FILE MODEL` reads or sets the model.
- **Keys.**

  | Host key | Phone key |
  |---|---|
  | F1 / F2 | left / right softkey |
  | F3 / F4 | call (green) / end (red) |
  | F5 | menu |
  | arrows, Enter | navigation, select |
  | 0-9, `*`, `#` (F10) | keypad |
  | Backspace | C |
  | Left Shift | edit |
  | F12 | power (not modelled) |

  The buttons under the screen do the same.

## Infrared (Nokia 6600)

How to use it, step by step: [devices/nokia-6600-nhl10/infrared.md](devices/nokia-6600-nhl10/infrared.md).

The 6600's IrDA UART is QEMU's 2nd serial port (`ngage_sir.c`, hack H-nhl10-sir, evidence
[research/6600-irda.md](research/6600-irda.md)). The phone's IrDA stack frames everything itself, so the port carries the
raw SIR byte stream, and two emulated phones joined by one link beam to each other:

```sh
python3 eka1/tools/ngage_phone.py --model nokia6600 --phone ir-1 --irda a
python3 eka1/tools/ngage_phone.py --model nokia6600 --phone ir-2 --irda b
```

`a` and `b` are the two ends of a local UDP link (ports 7470/7471). On one phone: Menu, Connect., Infrared (it
listens for about two minutes). On the other: an item's Options, Send, Via infrared (e.g. a Calendar entry; the
Gallery has no files on a fresh phone). The item arrives in the receiver's Messaging Inbox as "Infrared device".
The IR link is UDP: `a`, `b` or `udp:HOST:PORT@[LHOST]:LPORT` is the board's own non-blocking socket
(`-M ...,irda=`, `ngage_irlink.c`), and `ngage_sess.py start --irda` takes the same values. An empty LHOST is the loopback
(127.0.0.1; give `0.0.0.0` or an address to beam between machines), and the board drops datagrams from any host but
HOST. (It replaced QEMU's udp
chardev, which froze the whole phone once its peer exited.) Fallback, not the usual path: a `tcp:...` value or a host
serial port such as `/dev/ttyUSB0` (a real IR dongle; its baud follows the phone's) goes on the 2nd serial port. Without
`--irda`, a session writes what the phone transmits to `serial2`.
The 6260 beams the same way (`--model nokia6260`); the 7650, 3650/3660 and 3230 have the port on, not tried yet (`NgageModel.irda`).
The **9210** (`--model nokia9210`, its own UART: `nokia9210_ir.h`) beams to and from `ngage_irsend.py`: Menu, Tools,
Receive via infrared / an entry's File, Send, Via infrared ([devices/nokia-9210-rae3/bring-up.md](devices/nokia-9210-rae3/bring-up.md) "IrDA").
The **9500** (`--model nokia9500`, OMAP UART3 in SIR mode: `nokia9500_ir.h`) beams to and from `ngage_irsend.py` too:
Chr + Right turns infrared on; send from a Calendar entry's File, Send, Via infrared
([devices/nokia-9500-ra2/bring-up.md](devices/nokia-9500-ra2/bring-up.md) "IrDA"). UDP links only on this board.
The link code (the UDP socket) is shared: `ngage_irlink.c`.

## How it fits together

| Piece | Where | Notes |
|---|---|---|
| Board | `src/qemu-ngage/hw/arm/ngage.c` | memory map, flash chips (CFI01, read-while-write patch), interrupt controller (4 banks, bank 3 = FIQ), 6 timers, CBUS/UEM, LCD interface and console, kernel debug port → serial, catch-all logging of unmodelled pages, persistent flash (`flash=`) |
| NOS stand-in | `src/qemu-ngage/nos-standin/nos_standin.S` | copied over the NOS entry; registers the variant interfaces as trap objects; each call goes to the board's NOS device (0x0C1F0000); also the RTC hand-over and the ISI delivery DFC |
| ISI / PhoNet | `src/qemu-ngage/hw/arm/ngage_isi.c` | decodes NOSDRIVER sends; answers from `src/qemu-ngage/isi-replies.txt` (`reply RES REQ RESP BYTES`, `len=`, `echo`, `ind UNIT OBJ ...`) |
| Keypad | `src/qemu-ngage/hw/arm/ngage_keys.c` | the matrix ekeyb scans; QEMU input → matrix |
| Machine options | `-M ngageqd,ppm=DIR,isi=FILE,flash=FILE,mmc=FILE,irda=udp:HOST:PORT@[LHOST]:LPORT` (every machine of the board; `mmc=` also `-M nokia6630`, `nokia6680`, `nokian70`, `nokian72`, `nokian90`) | `irda=`: the IR link on the board's own UDP socket (models with IrDA; also `-M nokia9210`, `-M nokia9500`) |

Environment knobs (experiments):

| Variable | Effect |
|---|---|
| `NGAGE_VERBOSE=1` | log every interrupt-controller, timer, CBUS and NOS access (slow) |
| `NGAGE_STARTCODE=N` | start-up code (default 1 = normal, -1 = off; Q51) |
| `NGAGE_ITEM12=N` | NOS product data item 12, the SW start-up reason (Q44) |
| `NGAGE_POWERON=N` | UEM power-on reason register (Q51) |
| `NGAGE_RTC=...` | QEMU `-rtc` value the launchers pass (default `base=localtime`): the phones' clock (H-uem-rtc; the N70, N72 and N90 get it as UTC over ISI, H-rm84-rtc), e.g. `base=2005-06-15T15:20:00` |
| `RAE3_NO_RTC=1` | 9210 / 9210i: keep the ROM's own clock defaults, the kernel's 01/01 10:10 and the 9210i cmt.ext's 1984-04-01 (H-rae3-rtc, H-rae5-rtc-base) |
| `RAE3_LOGALL=1` | 9210 / 9210i: log every catch-all access, not only the first 16 per word (except the 0x05002000 clock block, written on every idle pass) |

## Debugging

### Use a session, not repeated boots

`eka1/tools/ngage_sess.py` keeps one QEMU per session (`build/ngage/sess-NAME/`) and talks
to it over the gdb protocol, the HMP monitor and QMP:

```sh
S="python3 eka1/tools/ngage_sess.py -s dbg"
$S start [--flash FILE] [--catch 'fatal,pabt,dabt,VA=LABEL?EXPR,VA=~LABEL']
$S wait 200        # until a catch freezes the machine: registers, current thread, named stack
$S x VA N | regs | objects | stack PROC::THREAD | shot out.png | mon 'HMP command'
$S break VA | cont | pause | dump DIR | stop
python3 eka1/tools/ngage_sess.py dumpx build/ngage/sess-dbg/crash-1 VA N   # offline, no QEMU
```

- **Catches.**
  - Default: `fatal` (the kernel fault routine 0x5031e340), `pabt` and `dabt` (vectors
    0x0C/0x10).
  - `VA=LABEL?r1!=0`: freeze only when the condition holds.
    `m(VA)` reads a word: `5002ce60=cr?(m(r2)&0xfffffff)==1` stops on a one-byte RComm::Write (6708).
  - `VA=~LABEL`: log time, registers, thread and the descriptor at r1 to `trace.log`, then go
    on. Use it for timelines such as process creation (EUser `RProcess::Create`
    0x503B3514). Each hit costs about 1 s, so keep it off hot paths.
  - A crash catch also writes `crash-N/` (SDRAM and state) for offline reads.
- **Useful catch addresses.**

  | Address | What |
  |---|---|
  | 0x503af660 | User::Panic |
  | 0x503b2f90 | RThread::Panic (r2 = reason; `?r2==11` for ViewSrv timeouts) |
  | 0x503b2f38 | RThread::Kill (filter with `?r1!=0`: EFile kills its helpers with 0) |
  | 0x50960e0c | Starter's list selection (r1, r2 = keys) |
  | 0x50bba6f8 | Startup's SetState (r1) |

- **The ISI picture.** Every channel send is logged
  (`grep -a ngage-isi build/ngage/sess-*/qemu.log`). Requests without a reply are marked
  UNANSWERED: check those first when something waits.
- **Logs.** `qemu.log` (board), `serial` (the kernel's debug port: RDebug output) and
  `trace.log` (logging catches). `qemu.log` is buffered, so its tail lags.
- **The phone window** uses session `phone-NAME`; any `ngage_sess` command can join it with
  `-s phone-NAME`.

### Who is blocked on whom

1. Freeze or `pause` the machine. Find the thread in `objects`.
2. Its saved SP is at DThread+0x158 (a run address).
3. In the moving model a process that isn't running has its stack chunk at its home address:
   `home = chunk base + (sp - 0x00400000)`.
4. Print the frames from there up; the deeper words in a stack scan are stale. Example
   (q88): Phone → GSMCUS `ReadSimAlsLine` → ETel `Get` → phonetsy waits for ISI `09 31`.
5. The usual chain on this phone: app → synchronous ETel/custom API call → phonetsy → an ISI
   request with a missing or wrong reply.

### Answering an ISI request

- Find the parser of the response in the client:
  - phonetsy's per-resource switches;
  - Nokia.dsy's receive virtual;
  - SoundDevice.mda.
- Take the accepted message id, the status byte, the sub-block count and the **minimum frame
  length** from it.
- isimsg reads with `Mid(offset, len)`: a reply shorter than the parser reads panics the
  client with USER 21.
- Unsolicited indications to an object that didn't subscribe panic phonet (`ECS panic` -5).
  The DSY takes SIM and security indications without a subscription.
- Mark every reply [V] (the shape from the parser) or [I] (the chosen values) in the table.

### Reading the firmware

```sh
OD=~/gcc-builds/gcc-14.2.0/bin/arm-none-symbianelf-objdump
$OD -D -b binary -m arm [-M force-thumb] --adjust-vma=0x50000000 \
    --start-address=VA --stop-address=VA2 eka1/rh29/output/rom/ROM.bin
```

- **Module layout.** `eka1/rh29/output/rom/manifest.json` gives each module's address and size;
  user exports are named in `eka1/rh29/analysis/user-exports.tsv`. Kernel exports are ordinals in
  `eka1/analysis/kernel-api-map.tsv`; names only where `ekern_evidence.tsv` proves them.
- **Imports.** An import stub is `ldr ip,[pc]; ldr pc,[ip]` plus the export table slot; map
  the slot's address back through the kernel-api-map.
- **GCC 2.9 vtables start with two zero words.** Method N is at +8+4·N from the vtable
  pointer: calling "+0x18" once ran the wrong method.
- ROM code (XIP) sits at the same address in every process, so one hardware breakpoint
  covers all of them.
- Thread and process names are 16-bit descriptors. The current thread is at
  `[0x80006740]`; the object containers are at 0x80000398 (processes) and 0x8000039c
  (threads).
- Kernel-side names from the 6.1 SDK may be one ordinal off in "range" rows of
  `ekern-align.tsv`: confirm by code before use.

### Research agents

- For a static question ("what does X need back"), a research agent with a narrow brief
  works well:
  - name the client, the request bytes and the observed state;
  - ask for the parser, the accepted reply bytes, the minimum length and [V]/[I] marks;
  - budget about 30 tool calls and no emulator (CLAUDE.md).
- Check its answer live with a catch before relying on it.

### Performance traps

- **Device accesses in the middle of a translated block are expensive.** QEMU 11 recompiles
  the block and longjmps for each one. Keep hot guest paths in RAM; the NOS idle hook is
  answered by the stub from RAM (Q56).
- **Don't log hot paths.** `ngage_pc()` unwinds the guest state, and logging every access
  cost most of the host time (28 MB of log a minute). The board logs the first 32 accesses
  per register; `NGAGE_VERBOSE` brings back the rest.
- **Measure boot time by screen changes**, not with logging catches: QMP screendump every
  second, hash the image.

## Next

1. **Games.** Snakes runs (2026-11-12). Its abort at 0xFFE503E4 was the game's BTGetName error
   path (null object) after GetHostName returned -44: fixed by the Bluetooth module. Next: more
   games and their own needs. Do not answer SIM `09 23 {25}`: "not available" stopped start-up.
2. **Game cards (MMC).** Done for plain FAT cards, read and written (above). A dump of a real game card next. Some N-Gage cards are
   copy-protected.
3. **Time at boot.** The RTC hand-over passes the RTC's own unset time, so every boot asks
   for the time. Pass the host time in request 1 (Q49).
4. **Power key.** UEM (CBUS dev 1 reg 0x1F bit 1, UEM interrupt 6).
5. **First-boot speed.** The C: format takes about 30 s, spent in the kernel and the NOS
   stub (medint's slot 6 calls).
6. **The LCD.** lcd.ldd's own transfers (DMA), so H-ngage-fb can go (Q47).
7. **Audio.** Bluetooth and emon work (H-ngage-bt). BT multiplayer needs a radio link (two
   boards, or the host's Bluetooth).
8. **Device model (P5).** `models/nokia-ngage-rh29`, sydb support, a smoke test.
9. **The real NOS.** Descrambling it is the owner's decision (Q20). It would replace most of
   the stand-in.

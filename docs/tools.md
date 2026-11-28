# qembian debugging tools

Quick reference for people and agents. All tools run on the host from the project root.

**Live phone first:** [sydb](sydb.md) (`tools/sydb/sydb.py`, MCP `mcp__sydb__*`) is the bridge to a
running phone: apps, files, processes, UI keys/screenshots, keyguard, P&S, IPC strace, persistent
gdb with symbols. Use it instead of ad-hoc QEMU/gdb runs; the tools below are for scripted boot
experiments, ROM work and offline analysis.

The N-Gage (EKA1) board has its own tools (`eka1/tools/ngage_phone.py`, `ngage_sess.py`,
`ngage_run.py`): see [eka1-ngage.md](eka1-ngage.md).

## Build containers: `scripts/in-container.sh`

```
scripts/fetch.sh                                   # pinned inputs (sources.lock) into external/, downloads/
scripts/in-container.sh CMD                        # legacy image: Symbian host tools, kernel, baseport, stand-ins
CONTAINER=modern scripts/in-container.sh CMD       # modern image: QEMU deps, GCC 14 symbianelf, elf2e32_next, Python
scripts/build-qemu-modern.sh --container           # QEMU in the modern image -> build/qemu-modern-ct/
SYBORG_QEMU=container scripts/run-modern.sh ROM    # run that QEMU (automatic when there is no host build)
S60SDK=/path/Epoc32 CONTAINER=modern scripts/in-container.sh src/sygl/build.sh   # guest code, SDK mounted ro
```
Podman by default, `ENGINE=docker` for Docker. Images build themselves on first use
(`container/Containerfile`, `container/Containerfile.modern`; the modern one compiles the GCC 14
toolchain once, about 10-20 min). Nothing proprietary goes into an image: the S60 SDK and firmware
are mounted at run time. Details: `docs/adding-a-device.md` §8.

## Source patches and line endings: `tools/patch_eol.py`

```
tools/patch_eol.py lint [--fix]       # each hunk line has its target's ending (pinned source); --fix rewrites
tools/patch_eol.py apply              # every patch set, in setup order, on clean pinned sources
tools/patch_eol.py epocroot [--fix]   # patched files in build/epocroot still have the pinned endings
```
Many Symbian sources are CR LF, and the patches under `patches/` and `personalities/*/patches` must
keep each file's own endings (`*.patch -text`). When an epocroot file gets rewritten with LF, diffs made
from it come out LF and fail on a fresh checkout ("different line endings"; 0003/0013, then
0019-0028). `scripts/setup-epocroot.sh` runs `lint --fix` before applying and `epocroot --fix` after;
commit any patch it rewrites. Test: `tests/baseport_patches_crlf_test.py`.

## Boot, observe, summarise: `tools/syb_run.py`

```
tools/syb_run.py --secs 30 --shot 5 --shot 15            # compose (IPC trace on), boot, report
tools/syb_run.py --trace 0x80000000 --secs 20            # quiet/fast trace mask
tools/syb_run.py --no-compose --key 20:ret --type 25:abc # reuse ROM, send keys/text at times
tools/syb_run.py --no-compose --keep-drives build/runs/D  # reuse C:/E:/RTC offset across runs
```
Writes `build/runs/<label>/` with `serial.log` (seconds-prefixed lines), `shot-*.png`,
`report.txt`. The report (`tools/syb_report.py LOG [--full] [--ipc-errors]`, works on any serial
log) lists: processes, exits/panics/kills, SYBHACK and faults, caught kernel exceptions per thread,
startup properties, stub driver activity, unanswered ISI requests, and **IPC requests still pending
at the end**: "likely blocked" = the client issued nothing after that request (a synchronous wait);
the rest are grouped async notifications. Use it first for any "UI does not advance" problem.

## Addresses and symbols: `tools/syb_sym.py`

```
tools/syb_sym.py addr 803a86dd 80012d04       # module+offset, export/function, thunk, literal
tools/syb_sym.py sym 'RTimer::At'              # exports by (demangled) name
tools/syb_sym.py callers 'CMdaAudioPlayerUtility::NewFilePlayerL' --sites
tools/syb_sym.py str LightPdd --refs           # strings and the code that references them
tools/syb_sym.py read 8091cb30 8 | lit 8091f780
tools/syb_sym.py fn SALightsService.01.dll 8091ca36   # one decompiled function (Ghidra on demand)
tools/syb_sym.py mod HWRMServer.exe
```
Index per firmware in `<build dir>/symindex.json` (`tools/device.py paths symindex`; `$SYBORG_DEVICE`; rebuilt when `core.json`
changes; `reindex` to force), export names from the `.dso` ordinals of the profile's `firmware.sdk_lib`
(EUSER-style ordinals are append-only, so a name is the nearest export *below*: an internal function
shows as `Export+offset`). Addresses below the firmware's user window resolve to **our** kernel-side
files (`ours.json`, `hybrid-manifest.txt`) with function names from the device's `_<baseport>_ekern.exe.sym`.
RAM-loaded ROFS code is not indexed (see `tools/e32load.py`).


## Import ordinals, whole firmware: `tools/import_index.py`

Ordinals are per platform and **not** in thunk-address order (the 808's `gcerenderstage.dll` imports
`surfacemanager` ordinals 12,14,13,2,3,4 in that block order), and a `.dso` from the wrong SDK silently
gives either no name or the wrong one. This tool builds one table per device so nothing is guessed:

```
tools/import_index.py build [--scope all|xip|rofs] [--limit N]   # -> <build dir>/imports.json
tools/import_index.py dll surfacemanager --ordinal 2            # what ordinal 2 of a DLL is, and who uses it
tools/import_index.py dll wsgraphicdrawer --grep Stage          # name search inside one DLL's exports
tools/import_index.py module gcerenderstage.dll                 # thunk address, dll, ordinal, name
tools/import_index.py at gcerenderstage.dll 0xcc                # what one thunk imports
tools/import_index.py unresolved [--dll NAME]                   # every ordinal no SDK could name
tools/import_index.py stats
```

Covers every XIP module in `core.json` (thunks resolved through the target module's export table) and every
E32 image in ROFS1-3, found by its header, not its extension (import block: dll, ordinal, code offset; the
offset is the thunk's `ldr` for both) - 4701 modules / 836k imports for the 808 in ~10 s; a path in two ROM
layers marks the lower copy `shadowed_by` the loaded one. Names come from the profile's `firmware.sdk_lib`; ordinals the SDK does not know stay `null`
and are listed by `unresolved` - `wsgraphicdrawer.dll` alone has 60 of them, which is exactly the set that
has to be recovered from ROM bodies (`docs/research/gcerenderstage-808.md`). The JSON is a cache in the
device's build dir (`tools/device.py paths imports`, ~30 MB) and is rebuilt incrementally (size + CRC32 per
module). Tests: `tests/import_index_test.py`, `tests/e32load_test.py`.


## Research registry: `tools/registry.py`

The operational store for "understanding Symbian, preserving its contracts, selectively replacing or
rebuilding components". Components, per-firmware binaries, typed edges, source candidates, contracts, claims
and bounded tasks — not a per-binary progress score. The model is written down in
[registry/README.md](registry/README.md); the seed content is `docs/registry/*.toml` (seed only — the SQLite
database is canonical afterwards).

```
tools/registry.py seed                     # docs/registry/*.toml -> build/registry/registry.sqlite3 (idempotent)
tools/registry.py seed --migrate           # explicit rewrite of curated columns (never operational state)
tools/registry.py ingest                   # imports.json + resolved device profile + repo artifacts (idempotent)
tools/registry.py export                   # registry.json + registry.md + snapshot.html + a SQLite backup
tools/registry.py backup --out FILE        # / restore --from FILE [--to PATH]
tools/registry.py search qt --strategy undecided
tools/registry.py context gce-render-stage # compact briefing: binaries, edges, contracts, claims, open question
tools/registry.py tasks --ready            # bounded, unblocked tasks with acceptance criteria
tools/registry.py claim-task TASK --agent me --lease 1h
tools/registry.py submit TASK --statement ... --evidence doc=... --confidence verified
tools/registry.py complete TASK --evidence build/runs/x/serial.log
```

Mutations need the lease token `claim-task` prints (`--token`). Agents use the same functions through the MCP
server `registry` (`tools/registry_mcp.py`, in `.mcp.json`): `registry_context`, `registry_tasks`,
`registry_claim_task`, `registry_submit`, `registry_record_test`, `registry_complete`, `imports_module`,
`imports_dll`.

`snapshot.html` is a portable read-only page (no network): device status, contracts that block the next
capability, bounded tasks, known/disputed claims, and the component table by strategy. Tests:
`tests/registry_test.py`.

## ECom plugins, whole firmware: `tools/ecom_index.py`

```
tools/ecom_index.py build [--device ID]     # -> <build dir>/ecom.json from Private/10009d8f/ecom-*.spi
tools/ecom_index.py iface 0x10285A29        # every implementation of an interface (here: WSERV render stages)
tools/ecom_index.py dll gcerenderstage      # what a plugin DLL implements
tools/ecom_index.py impl 0x20031CBA
```

Parses the SPI files (the ROM's pre-built ECom registry) with their resource files (SCSU-compressed text):
1380 plugins / 1773 implementations on the 808 in 0.3 s, no parse errors; `registry.py ingest` turns them
into `ecom-plugin` edges. Tests: `tests/ecom_index_test.py`.

## Named IPC servers, whole firmware: `tools/ipc_index.py`

```
tools/ipc_index.py build [--device ID]     # -> <build dir>/ipc.json (needs imports.json)
tools/ipc_index.py server '!Windowserver'  # who starts it (EwSrv.exe) and who connects (Ws32.dll); a part of a name works
tools/ipc_index.py module hwrmserver.exe   # what one module serves / connects to
tools/ipc_index.py stats                   # counts, and the servers nobody was seen starting
```

Scans every module (XIP code, decompressed ROFS images) for `!Name` wide literals (protected server names;
TLitC16 or bare) and sorts the holders by their euser imports: `CServer2::StartL` = the provider, `CreateSession`
= a client (a server EXE that names another server is that one's client; a shadowed ROM copy never provides).
808: 153 servers, 143 with a provider, in 18 s. `registry.py ingest` turns them into `ipc-client-server` edges
(`registry.py context KEY` shows "serves" / "client of"; MCP tools `ipc_server`, `ipc_module`). Limits: names
built at run time or handed over by RootServer (ESock, C32) are not seen. Tests: `tests/ipc_index_test.py`.

## ROM blobs: `tools/blob_glue.py`

Glue for code placed at a fixed ROM address (src/gcebe; sygl has its own generator):
`imports --list FILE --asm OUT.S --header OUT.h` turns `<macro> <module> <mangled name | ordinal>`
lines into veneers to the device's ROM exports; `rebind --elf BLOB.elf --out PATCHES.txt
MODULE:ORD=SYMBOL[@IMPORTER]` rewrites the XIP import thunks that target an export so they call the
blob instead (romcompose `--patches` lines).

## Runtime probes: `tools/syb_gdb.py`

```
tools/syb_gdb.py leaves --modules HWRMServer,SALights --max 10   # who leaves, with which error
tools/syb_gdb.py brk 'User::Leave(int)' --print '$r0' --stack --max 3
tools/syb_gdb.py brk 0x838f1340 --when-thread HWRM --print 'TheScheduler.iCurrentThread->iPriority'
tools/syb_gdb.py leaves --err -14 --key 60:f5 --key 140:right   # QMP keys (wall clock) during a probe
tools/syb_gdb.py sample --at 12 --n 5      # mode, current thread, symbolised PC/LR/stack chain
tools/syb_gdb.py thread --at 15
```
Each probe first prints `PROBE <loc> at <addr> <symbol>`; when nothing fires, the tail of gdb's own
output (`build/runs/gdb-<cmd>.gdb.txt`) is shown instead of silence. At a kernel-mode stop inside an
exec call the user call site is printed (`user pc <module+off> (9.2 exec S0a ChannelRequest)`), so a
kernel panic such as `KERN-EXEC 0` names its caller: `brk 'K::PanicCurrentThread(int)' --when-thread X`
(bad-handle panics go there directly, not through `K::PanicKernExec`).
`--keep-drives DIR` boots with the drives and RTC offset of a `syb_run.py --keep-drives DIR` run
(for probes that need a phone past its first boot).
Boots the ROM as it is (the device's `hybrid.img`, `tools/device.py paths rom`) with the gdbstub, loads the kernel's DWARF
(`_syborg_ekern.exe.sym` at code 0x80003000, data 0xc8000000), so kernel expressions work; names
the current thread from `TheScheduler`; kills stray QEMUs first. Output also in
`build/runs/gdb-<cmd>.log`. Hardware breakpoints have no practical limit under TCG.

## Device profiles: `tools/device.py`

```
tools/device.py list | firmwares | registry [RM-xxx]      # devices; models with their firmwares; type codes
tools/device.py show|check|paths [ID] | get [ID] KEY | file [ID] NAME   # merged profile, one value, a profile file
tools/device.py firmware-add MODEL RM-xxx/<version> [--rofs2 ID] [--rofs3 ID]   # another firmware of a model
tools/device.py build [ID] [--variant V] [--kernel] [--trace MASK] [--out IMG]  # compose the ROM
```
ID: a model (`nokia-n8-rm596`, its default firmware), `MODEL@FW`, a firmware's own id
(`nokia-n8-rm596-v13`), else `$SYBORG_DEVICE`, the instance's device (`$SYBORG_INSTANCE`), or
`models/registry.toml` `default`. `paths` prints the build dir (`dir`, `build/roms/<id>/<firmware key>/`)
and the store/cache dirs; scripts take every path from it. Schema: docs/devices.md.

## Firmware identification: `tools/fw/identify.py`, `tools/fw/layout.py`

```
tools/fw/identify.py roms/RM-596/011.012      # or flash files, or a .zip/.rar/.7z; --json
tools/fw/layout.py FILE...                             # what each flash file holds (no extraction)
```
```
tools/fw/store.py import FILES|DIR|ARCHIVE [--label L] [--move]   # into roms/<RM>/<version>[~label]/
tools/fw/store.py list | show RM-596/011.012 | path ID | reindex
```
The ROM store (devices.md 7.2, 2026-11-10): `roms/<type code>/<version>/` with the original
files, package metadata in `package/`, a generated `rom.toml` (identity, products, every file's role,
pack id, partitions, sha256) and `roms/index.toml`. A label separates firmwares of one version with
other files (custom firmware: `RM-596/111.040.1511~delight-6.7`). Archives stay where they are.

`identify.py` says what flash files are, from the files (devices.md 7.1): the `.vpl`
(type code, version, products), else `sw.txt`/`langsw.txt` read from ROFS1/ROFS2 in memory, else the
file name; language/customer/UDA files join the core they came with. It prints the registry row
(`models/registry.toml`) and the profiles whose `[firmware.identity]` equals it. `layout.py` is the
partition reader `inventory.py` extracts by (core, ROFS1, language and customer ROFS, paging), so a
profile declares no layout. Not yet read: FIASCO tag 0x30 (E71 RM-346 files). Sony Ericsson packages
(no FIASCO): `tools/fw/semc.py` below.

## Sony Ericsson firmware: `tools/fw/semc.py`

```
tools/fw/semc.py identify DIR|FILES [--json]          # what each file is: core/rofs/rofx/rolf/fat/babe/srec/emma ...
tools/fw/semc.py extract roms/SE-P1i/R6E30 -o build/firmware/SE-P1i/R6E30
```
Reads the UIQ phones' flash files (P1i: plain EKA2 XIP + ROFS/ROFx + FAT; P910i: EKA1 XIP, ROLF = drive A:,
FAT behind small headers, modem S-records), writes every layer, the merged Z: and `manifest.json`.
`identify.py` and `store.py import` use it for SE packages (type code `SE-<product>`, version = PDA
revision). Formats and per-phone contents: [semc-firmware.md](semc-firmware.md).

## Firmware facts: `tools/fw/probe.py`

```
tools/fw/probe.py --device ID header              # memory model, kernel limit, lowest user-side file, fixed processes
tools/fw/probe.py --device ID stubs --vs n95-8gb  # EUSER SWI stub shape and ordered sequence vs a known device
tools/fw/probe.py --device ID exec-sizes --vs n95-8gb   # slow exec handlers whose copy-in sizes differ
tools/fw/probe.py --device ID rofs | display | estart | files REGEX | cat PATH
```
Reads the device's build dir (`tools/device.py paths dir`) as written by `tools/fw/inventory.py`; prints only. Keypad matrices and
the display driver's caps size still need a disassembler (`tools/xipdis.py`).

## Modem (ISI): `tools/isi.py`, `platform/isi/names.txt`, `models/<id>/isi-replies.txt`

```
tools/isi.py name 09 1d                 # PN_SIM/SIM_IMSI_REQ_READ_IMSI
tools/isi.py log build/runs/X/serial.log [--all]   # unanswered requests, or every message decoded
```
`platform/isi/names.txt` holds the resource/message names of the BB5 modem (with evidence tags),
shared by every BB5 device; each device's `isi-replies.txt` (profile `[modem].replies`) is its canned
reply table, layered on the family's shared table (`modem.replies = ["platform/isi/replies-bb5.txt",
"isi-replies.txt"]`; the later file wins per (resource, request)). The modem is QEMU's `syborg-modem`
device (`src/qemu-syborg/hw/arm/syborg_modem.c`, 2026-11-10; since 2026-11-12 a thin QEMU host around the
modem core `syborg_modem_core.c`, which the hosted EKA2 board runs too: `src/hosted/variant/hmodem.cpp`): `tools/device.py qemu-args` writes
`<build dir>/gen/isi-replies.tab` (an instance's own `isi-replies.tab`, its `[overrides]` may change the modem) from them at every launch, so a reply change needs only a
restart, no ROM rebuild. Unsolicited messages a phone waits for: `[modem].indications` (sent once per
subscribing channel).
Adding a simple modem answer = one `reply RES REQ RESP bytes...` line in the device file. Replies that
depend on the request (echoes, IMEI, light, MTC state, RAPIDO DSP timing, power off) are in
`syborg_modem_core.c`; per-device values come from the board config (`[modem].imei`, `power_off_delay_s`,
`sim_service_status`, `indications`). The guest keeps only the ISC/ISA channel driver
(`src/standins/_shared/iscpeer.inl`: IscApi controls, receive parking, delivery), which forwards to the
device's port (0xc0019000, IRQ 15; port 1 at 0xc001b000, IRQ 16; mapped by patches/qemu-baseport/0023). Each channel object (several clients
may open one channel number) has a handle; the port register holds handle << 8 | channel number, and
the modem keeps replies, subscriptions and indications per object.
The `ISCPEER:` serial log lines keep their format (`tools/isi.py log`).

## Phones: device instances (`tools/instance.py`)

The user's phones are device instances, `build/instances/<name>/` (instance.toml + drives, snapshots,
logs; docs/sydb.md "Which phone"): `tools/instance.py list|show|create|clone|rename|delete|set|check|
primary|adopt`. `python3 tools/sydb/sydb.py phone NAME` opens one. `$SYBORG_INSTANCE` (set by sydb)
makes `tools/device.py` load the instance's device with its `[overrides]`.

## Hosted EKA2: `tools/hosted/htest.py`, `tools/hosted/phone.py`

The EPL kernel as a Linux process in a QEMU aarch64 test VM (design: src/hosted/README.md; docs/hosted-eka2/). `htest.py [tests]` builds
and runs the hosted tests (`--rom DEVICE` for the phone-ROM ones, `--env NAME=VALUE`, numbers in hex:
`PROBE_MS=4e20` is 20 s); docs/hosted-eka2/tests.md lists them. `python3 tools/hosted/phone.py` boots the
N95 user side on it and shows the screen live in a window (ivshmem shared memory,
build/hosted/htest/phone.shm; serial log build/hosted/htest/phone.log); keys as in the sydb phone window
(arrows, Enter = OK, F5/F7 = soft keys, digits); Ctrl+T shows the VM's Linux `top` beside the phone (each Symbian
thread is a named Linux thread of the one process "symbian"); closing the window stops the VM.

## GL probe: `tools/glprobe/glcap.py`, `glserver --replay`, `src/n95apps/glplay`

An app's GPU work recorded with every byte the host read from its memory, then played again without the app:
- Record: start QEMU (sydb) or the hosted phone with `SYBORG_GL_JOURNAL=FILE SYBORG_GL_JOURNAL_PAYLOADS=1` (2: also
  window-surface pixels; `SYBORG_GL_JOURNAL_LIMIT_MB`, default 2048). A sydb session journals to
  `<session>/gpu-history.bin` already; add the PAYLOADS variable to its environment. ~20 MB/s for re3.
- `glcap.py stat|frames JOURNAL`: owners, calls, swaps, bytes per frame.
- `glserver ... --replay JOURNAL [--replay-fps OWNER]`: host-only replay (no phone): the host's share of a frame.
- `glcap.py cut JOURNAL OUT.glp [--frames N --end K | --full]`: a probe file; `src/n95apps/glplay/build.sh` builds
  the player. On a phone: `glplay.exe` in `C:\sys\bin`, the file as `C:` or `E:\data\glplay\probe.glp`
  (optional `args.txt`: `loops N`, `norotate`); the boot hook starts it after the home screen; results as `GLPLAY:`
  lines in the serial / phone log and `result.txt`. A `--full` file is streamed (fps every 60 frames). Large files:
  a disk with room (a whole recording is 1-2 GB).
- Plan and results: docs/hosted-eka2/gl-speedup-plan.md.

## Interactive runs: `scripts/run-gui.sh`

`INSTANCE=NAME scripts/run-gui.sh` (default: the primary instance of `$SYBORG_DEVICE` / the default
device) runs an instance in QEMU's own window with the serial log and a QMP socket in
`build/runs/gui-<time>/` (link `gui-last`), so a hang can be analysed afterwards
(`tools/syb_report.py build/runs/gui-last/serial.log`). It uses the instance's drives and ROM
(`DRIVE_C=`, `DRIVE_E=`, `ROM=`, `RTC_OFFSET=` override them). The tools (`syb_run`, `syb_gdb`) start
QEMU as `-name sybtool` and kill only those, never an interactive session.

## Phone drives: `scripts/drive.sh`

An instance keeps C: (`drives/nvmemory.img`) and E: (`drives/nvmemory2.img`, the memory card) across
runs; the phone formats them on first boot. With the phone off:
```
INSTANCE=n95 scripts/drive.sh put e myapp.sisx /   # then boot, File manager -> Memory card -> open it
INSTANCE=n95 scripts/drive.sh ls c /data
INSTANCE=n95 scripts/drive.sh get e /Images/x.jpg .
```
(`sydb --instance NAME drive ...` does the same.) Needs `mtools`. Scripted runs (`syb_run`, `syb_gdb`)
use fresh per-run drives unless given `--keep-drives DIR`.

Clock: the phone's time is host time plus the offset in `drives/rtc-offset`, which QEMU rewrites
whenever the date/time is changed on the phone (survives restarts; delete the file to return to
host time). `-rtc base=...` on the QEMU command line shifts the host base.

## Device smoke test

`tests/device-smoke.sh [DEVICE-ID] [--soft] [--keep]` boots a device headless in a throw-away
instance (`smoke`, ephemeral, made anew each run; from the seed drives `build/seeds/<id>`) and checks: idle within 1.5x the profile's
a budget from `--budget S` / `SMOKE_BUDGET` (default 90 s: a property of the host, not of the phone), screen not black, Multimedia brings Carousel to the front without a
panic on the chosen GL backend, Switch off ends the session. Run it after every platform change
(docs/devices.md); ~40 s.

## Older helpers still useful

- `tools/qmp.py SOCK screendump|type|key|hmp ...` (QMP client), `scripts/run-modern.sh` (plain run).
- `tools/ghidra/decompile.sh NAME` (headless Ghidra, output `<build dir>/ghidra/NAME.c`); `VTABLES="0x... 0x..."` walks
  those vtables first (`VtableFuncs.java`), for the virtual methods nothing calls directly (the haptics packetizer: 38 -> 78 functions).
- `tools/xipdis.py` (objdump with import names), `tools/research/xip_importers.py`.
- `tools/personality/kabi.py` (our kernel's driver-facing vtables vs the N95's 9.2 ekern, slot by slot;
  `--func NAME` disassembles an export from both).
- `tools/rofs.py`, `tools/e32load.py` (ROFS files, RAM-loaded images to ELF).
- `scripts/measure-boot.sh --qemu modern` (milestone timings, `build/logs/boot-times.tsv`).

## Native test apps: `src/n95apps/`

`src/n95apps/dsbtest/build.sh` builds `build/n95apps/dsbtest.exe` on the host (GCC 14 symbianelf +
elf2e32_next, S60 3rd FP1 SDK headers and 9.2 `.dso` only) and its menu registration
`dsbtest_reg.rsc` (rcomp in the container, see the build log of 2026-11-06). Install with QEMU off:
```
DRIVE_C=... scripts/drive.sh put c build/n95apps/dsbtest.exe /sys/bin
DRIVE_C=... scripts/drive.sh put c build/n95apps/obj-dsbtest/dsbtest_reg.rsc /private/10003a3f/import/apps
```
It appears in Menu → Applications. It measures `CDirectScreenBitmap` EndUpdate pacing and prints
`DSBTEST:` lines (fast counter, NTickCount, fps) to the serial log. No C++ EH runtime: it opens a
trap level with `User::MarkCleanupStack()` so cleanup-stack pushes work, but a leave panics.

### `tools/cmt/isirecord.py`: the real modem's answers vs the fake modem's

`python3 tools/cmt/isirecord.py LOG... [--md OUT] [--emit]` reads the access logs of `--modem real` sessions
(`<session>/modem/access.log`), pairs each phone request with the real modem firmware's answers, replays every
distinct request through the fake modem core in table mode (the device's table and board config) and reports
same / differs / missing; `--emit` proposes `reply` lines for constant answers. Serial-number answers are never
written. Findings and decisions: docs/research/n95-cmt-recorded-isi.md; tests: tests/isirecord_test.py.

### `tools/cmt/pcport.py`: a PC on the emulated N95's USB PhoNet

`python3 tools/cmt/pcport.py send SOCKET HEX...` sends USB PhoNet frames (`1b 00 10 RES ...`, the PC is device
0x10) to the modem firmware of a `--modem real` session (`<session>/pc.sock`) and prints the answers;
`replay SOCKET CAPTURE.jsonl [--all --from F --to F --json OUT]` replays a USB capture's PC requests (nokia_flash
jsonl format) and compares each answer with the real phone's (same / same-msg / differ / missing / extra).
The owner's flasher has a matching transport (`NOKIA_FLASH_QEMU=SOCKET`). Docs: docs/research/n95-cmt-pc-port.md;
tests: tests/pcport_test.py.

### `tools/cmt/bb5sign.py`: the N95 modem's signature chain, offline

`python3 tools/cmt/bb5sign.py verify NOR.img [--device ID | --rkh HEX]` checks every software bank of a modem NOR
image as the boot chain does: KEYS against the OTP root key hash (the profile's `[modem_cpu] root_key_hash`),
KEYS' self-signature, the NOLO/UPDAPP/DSP0/MCUSW headers and image hashes, PAPUBKEYS (prints the PAPUB ID); exit 0
when a bank is bootable. Use it on a NOR dumped after a (virtual) flash, or on what a flasher would write. The board
checks the same rules at boot (map `otp-rkh`). Docs: docs/research/n95-cmt-pc-port.md "Step 5"; tests:
tests/cmt_probe_test.py (Bb5Chain, BootRomChecks, NorFromC0r).

### `tools/cmt/n8usb.py`: the PC side of the N8's USB flash route

`python3 tools/cmt/n8usb.py SOCK boot` drives the emulated N8 boot ROM (`probe.py --cpu arm1176 --boot map --map
tools/cmt/n8-usbboot.map --usb SOCK --rkh HEX --secs 0`; build the ROM program first with
`tools/cmt/build-n8usbrom.sh`): ROM handshake, the secondary boot composed for the phone's root key hash, its ALIVE and
queries, the flash algorithm loaded and started. Needs Nokia's RAPUv11 .fg files:
- `--fg-dir`, or N8USB_FG_DIR;
- Phoenix's copies, rebuilt from the owner's capture: build/evidence/n8-phoenix/fg, made by
  `tools/cmt/fg_from_capture.py CAPTURE TEMPLATE_DIR OUT`;
- the default ~/Documents/nokia_tool/Flash is Infinity Best's 2012 copy, which a real N8 does not run.

The module also parses .fg files (`frames`, `second_image`, `alg_frames`) and has `flash` (control-transfer route),
`check`, `image` and `judge`. The ROM logs "USBROM ..." lines in the probe's access.log. The real flasher is the
owner's `nokia_flash n8` (bulk mode, as Phoenix). Docs: docs/research/n8-usb-flash.md; tests:
tests/n8_usbflash_test.py.

### `tools/cmt/flashbench.py`: a whole flash against a `--modem real` session

`python3 tools/cmt/flashbench.py run SESSION [--stop-after FRAME]` replays the RM-320 USB captures (normal mode,
then phase 2, both processors) against `<session>/pc.sock`, stopping after FRAME if given (a pulled cable);
`check-ape SESSION/ape-flash.img` compares the application flash model with every region of the capture;
`regions CAPTURE [--res 21|6f]` lists them. Application-side chain: `tools/cmt/bb5sign.py verify-ape IMG --device
ID [--extra 0x5140000]`. Docs: docs/research/n95-cmt-pc-port.md "Step 6"/"Step 7"; tests: tests/flashbench_test.py
(`FLASHBENCH_BOOT=1` for the whole flash on a booted phone).

### `src/n95apps/isiprobe`: ISI messages to the modem, from the phone

`src/n95apps/isiprobe/build.sh` builds `build/n95apps/isiprobe.exe` (All-TCB; on a real phone it needs a
self-signing patch such as OnePatch4All). It opens ISC channel 60 through IscApi.dll (imported by ordinal
from `iscapi.def`, checked by tests/isiprobe_test.py), sends the hex ISI messages in `E:\isiprobe\in.txt`
(else `C:\isiprobe\in.txt`; lines `ch N`, `wait MS`, `# ...`, length bytes 0000 = filled in) and writes
`S`/`R`/`T` lines to `out.txt` next to it. For reading a real modem's answers (per-phone data blocks:
docs/research/n95-cmt-memory-read.md); on an emulated phone:
`sydb push in.txt 'C:\isiprobe\in.txt'; sydb push build/n95apps/isiprobe.exe 'C:\sys\bin\isiprobe.exe';
sydb run 'C:\sys\bin\isiprobe.exe' --wait 15; sydb pull 'C:\isiprobe\out.txt' out.txt`.

### `src/n95apps/wgprobe`: window-group probe

`src/n95apps/wgprobe/build.sh` builds `build/n95apps/wgprobe.exe` (no window group of its own).
Its `wgprobe_reg.rsc` is dsbtest's with UID3 and name patched (UID checksum recomputed; rcomp not
needed). Install like dsbtest, launch from Menu → Applications; it prints `WGPROBE: focus <id>
<name>` and the full window-group order (front first, ordinal priority, name = status|UID|caption)
every time focus or order changes, polled every 0.5 s for 10 minutes.

UI as data: `sydb ui` / `tools/sydb/uidump.py` (the focused app's control tree, list/menu items and
selection, softkeys, editor text, drawn text, icons; `ui select`/`ui wait` for scripted UI flows; MCP
`ui_tree`): [ui-automation.md](ui-automation.md).

See also [sydb.md](sydb.md): the dev/debug bridge (session daemon + phone agent + CLI + MCP).

## Performance sampling

- `tools/pcsample_hmp.py SESSION SECONDS`: guest PC samples through QEMU's monitor (no gdb stop),
  attributed to ROM files and RAM-loaded code; flags the idle loop. Host side: `perf record -p
  <qemu_pid>`. Method and findings: docs/perf.md.

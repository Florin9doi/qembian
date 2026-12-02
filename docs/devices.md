# Devices: the declarative device model

How qembian grows from one hand-built virtual N95 8GB into a platform where any S60 phone is
added by writing a profile directory, without a QEMU fork or rebuild per phone. Written 2026-11-06
from the state of the repository (commit 44c48d2). [V] = checked in the code or docs named,
[I] = inferred or proposed. The
flow for a new phone is in [adding-a-device.md](adding-a-device.md).

## 0. Status (2026-11-07)

Implemented: profiles + `tools/device.py` (check, show, get, paths,
qemu-args, identify, build, gen keymap-header / key-aliases / qemu-keymap / standins-*), firmware
identity, `tools/fw/inventory.py`, `src/standins/` composed from `[[standins]]`, `personalities/sym92`
with `tools/personality/check.py` (driver ABI + exec numbering), key translation in QEMU, RAM size and
device id from the board, stand-in settings from the board (`[modem]` imei, power-off delay), GL per
device (`src/sygl`, `models/<id>/gl`), ISI names shared / replies layered (family + device),
families (`platform/families/`), stand-in protocol variants from `[[standins]] config`, device docs and hacks
under `docs/devices/<id>/` and `models/<id>/hacks.md`, a phone window generated from `keymap.toml`.
Personality selection at run time (4.3) is done (registry numbers in the ROM header). Not yet: the LCD HAL from fb registers (`lcd_n95` is still a
profile-chosen build). Section 1 describes the state *before* the refactor, kept for the record.

## 1. Before the refactor: where the N95 was hard-wired

| Layer | Before (2026-11-06 morning) | Device-specific bits buried in it |
|---|---|---|
| QEMU board `src/qemu-syborg/hw/arm/` (one binary, `scripts/build-qemu-modern.sh`) | all devices always present; options via `-global` (fb width/height/refresh-rate/blank-dim, gl backend, rtc offset-file, pointer input), `-cpu`, `-m`, `-drive if=mtd`, `-device loader` for ROFS [V] | machine class defaults (`arm1136-r2`, 168 MB) and the description string say "N95" [V `syborg.c`]; nothing else |
| Run scripts `scripts/run-modern.sh`, `run-gui.sh`, `tools/sydb/daemon.py` | compose the QEMU command line | `build/n95/*` paths, `syborg-n95.dtb`, 168M memory backend, drive sizes 64M/1G, audio/gl defaults [V] |
| Guest baseport `patches/qemu-baseport/` (16 patches on `external/oss.FCL.sf.adapt.Qemu`) | built by `scripts/build-syborg.sh` | keyboard table (0005/0012/0014/0015/0016), LCD modes and pitch (0001/0003/0013), RAM size in the bootstrap (0010), CPU (0011), tick/fast counter (0008/0009), RTC hook (0007), nvmem instance (0006) [V] |
| Kernel `patches/kernelhwsrv/` (9 patches) | `scripts/build-kernel.sh` | 9.2 exec personality (0001/0005, tables from `personalities/sym92/exec.map`), 9.2 driver ABI (0008/0009), N95 critical-thread policy (0003/0006), debug traces (0002/0004/0007) [V] |
| Stand-ins `src/standins/` | `scripts/build-standins.sh` copies the tree into the baseport and writes an oby fragment | 15 drivers listed in `bld.inf`; `isi/isi-db.txt` (names + canned replies) → generated `isireplies.h`; stateful modem in `stubs/iscpeer.inl`; `lcd/lcd_n95.mmp` macros [V] |
| ROM composition `tools/romcompose.py`, `rom/hybrid/` | `scripts/hybrid-boot.sh` / `compose-exp.sh` | `code-patches.txt` (module + offset, resolved per firmware: tools/fw/patches.py), `ESTARTCOMP.TXT`, blob address `0x80320000`, `--exec92`, trace mask [V] |
| GL `src/sygl/` | `build.sh` → `sygl.bin` + `rom/hybrid/gles-patches.txt` via `tools/gen-gles-glue.py` | ordinals of this ROM's `libgles_cm.dll`, `n95imports.txt`, identity strings in `gl.c`/`egl.c`, `SYGL_BASE` [V] |
| Firmware pipeline `scripts/n95-inventory.sh`, `tools/fiasco.py`, `rom_unpage.py`, `romimg.py`, `swi_map.py`, `xip_imports.py` | outputs to `build/n95/` | `N95_FW_DIR`, `RM-320_*.C0R` globs, SDK paths [V] |
| sydb `tools/sydb/` | daemon, CLI, MCP, phone window | `IDLE_RE`, key aliases, `HOST_KEYS`, phone-window buttons, ROM defaults (`hybrid.img`, `hybrid-exp.img`), `build/n95` drives [V] |
| Docs | `docs/n95-*.md`, `hacks.md` | all N95 |

Two facts shape the design:
- **The guest already learns the display from device registers, not from the DTB.** The fb driver
  reads `FB_WIDTH`/`FB_HEIGHT` from the QEMU device [V `baseport/syborg/fb/syborg_fb.cpp:220`];
  `tools/dtb_set.py` only mirrors the size into the DTB the platform device serves. So "runtime
  config through QEMU properties, read by the guest from registers" is the existing pattern.
- **The user side is byte-identical firmware.** Everything that carries an address (byte patches,
  GL entry patches, import tables, symbol index) is per firmware version, not per model.

## 2. Profile format: TOML, one directory per phone model

A device profile is a phone model, `models/<model>/model.toml` (the phone), with one of its firmware
overlays, `models/<model>/firmware/<fw>/firmware.toml` (that firmware: files, identity, addresses,
release-specific overrides), merged by the rules below, plus small data files next to them (device
model v2, `models/README.md`). Format choice: **TOML**. Below, "the profile" is the merged result
(`tools/device.py show ID`). Device ids: a model (`nokia-n8-rm596`: its `[firmware] default`),
`<model>@<fw>`, or the `[device] id` a firmware overlay keeps from before v2 (`nokia-n8-rm596-v13` =
`nokia-n8-rm596@013.016`). A device instance (the user's phone, `tools/instance.py`, docs/sydb.md)
runs one device and may lay run-time `[overrides]` over it. Another firmware of a model:
`tools/fw/store.py import ...`, then `tools/device.py firmware-add MODEL RM-xxx/<version> [--rofs2 ID]
[--rofs3 ID]` writes its overlay (exact file names, identity from the store) and `MODEL@<version>` is a
device id like any other (`device.py build`, `sydb`, `SYBORG_DEVICE`); `device.py firmwares` lists them.
- Python 3.11 reads it from the standard library (`tomllib`), so the `python3 -I` tools gain no
  dependency; every consumer (bash through `tools/device.py`, Python, QEMU via a generated file) is
  covered.
- Comments are needed: every value cites the file it came from and its evidence tag. JSON has none.
- Hex literals (`0x80320000`) and no implicit typing (YAML's `no` → false, `0x` strings, indentation
  errors) matter for a file LLM agents will edit.
- Arrays of tables (`[[standins]]`, `[[board.drives]]`, `[[keys]]`) map naturally to "one record
  per driver/drive/key", which is most of a profile.

Directory layout of a model:

```
models/nokia-n95-8gb-rm320/
  model.toml           the phone (schema below; [firmware] default names the firmware a bare id loads)
  firmware/35.0.001/   firmware.toml: [firmware] version/obtain/store, [[firmware.files]] globs,
                       [firmware.identity], addresses; files of that firmware only (composition/ ...)
  keymap.toml          physical keys -> EStdKey -> host keys -> skin placement
  skin.toml            optional phone-window geometry (falls back to a generic S60 layout)
  isi-replies.txt      canned fake-modem replies for this firmware (names stay platform-wide)
  code-patches.txt     byte patches on this ROM (romcompose --patches format, originals verified)
  ESTARTCOMP.TXT       drive map (CR LF)
  gl/                  libgles_cm.ordinals, n95imports.txt, generated gles-patches.txt
  README.md            status, levels reached, open items, device-specific hacks
```

Inheritance: `extends = "<id>"`. Tables deep-merge, scalars and plain arrays in the child replace
the parent's, arrays of tables merge by `name` (child entries with the same `name` replace; a
`remove = ["name", ...]` list under the table drops parent entries; in a plain table it drops the
parent's keys of those names). The RM-321 example in
`models/nokia-n95-8gb-rm321/` sets `hardware.wlan = false`, its own firmware globs and its own
address-bearing files, and inherits the rest. Variants of a *ROM* for the same device (today the
audio experiment ROM) are `[rom.variants.<name>]`, not separate devices.

**Families.** `family = "<name>"` at the top of a profile merges `platform/families/<name>.toml`
*under* it (same merge rules as `extends`; a device value always wins; a profile that `extends`
another takes the family through its parent). Today one family, `bb5-s60` (N95 8GB, N73, 5730, N79, 5800, N8):
board machine/timing/audio/flash window, input translation, kernel set-up, the fake-modem scenario
(`[modem]` knobs, the replies list) and the S60 P&S keys. Shared fake-modem replies are layered the
same way: `modem.replies` is a list, `["platform/isi/replies-bb5.txt", "isi-replies.txt"]`; a later
file replaces the same (resource, request) of an earlier one, so a device file holds only what is
its own.

Rules for families (for people and agents adding devices):
- A family holds a value only when it is a fact of the family (BB5 ISI modem, S60 keys) or of how
  we run every member (board, kernel set-up). Values that merely *happen* to be equal on the
  members so far stay in the device profiles, even when every profile repeats them: screen size,
  display modes, `[hardware]`, firmware files, drives, stand-in lists, milestones that name a
  firmware's own log line.
- Do not grow a family "to save lines". A new value goes into the device first; it moves into the
  family only when it is shared for a reason that will hold for the next member too.
- When a new member differs from a family value, take the value **out** of the family into every
  member's profile (or drop it) in the same change. Overriding it in one device and keeping it in
  the family "as the base" makes the family claim something false. Families shrink as they grow.
- Same for `platform/isi/replies-bb5.txt`: a reply a new member answers differently leaves the
  shared file for the device files.

### 2.1 Schema, field by field

`schema = 1` at the top; the loader refuses unknown schema numbers and unknown top-level tables.
`family` (optional, see Families above) and `extends` are the other top-level keys.

**`[device]`** identity. `id` (= directory name), `vendor`, `model`, `type_code` (Nokia RM-xxx),
`aliases` (what `sydb --device-id` also accepts), `market`, `notes`, `extends`.

**`[platform]`** `os` (`symbian`), `os_version` (`9.1`…`9.4`, `3`, `belle`), `ui` (`s60-3.0`,
`s60-3.1`, `s60-3.2`, `s60-5.0`, `s60-5.2`…), `personality` (directory under `personalities/`, §4),
`soc`, `cellular` (`bb5`, `rapido`…: which fake-modem family).

**`[firmware]`** `version`, `container` (`fiasco-bb5`, later others), `store` (the ROM store id when
it is not the unlabelled `<type code>/<version>`), `obtain` (free
text: where a user gets their own copy; never a download link to proprietary bytes), `sdk_lib`
(the firmware platform SDK's `armv5/lib`, `~` allowed: `tools/syb_sym.py` names exports from its
`.dso` ordinals, which differ per platform; `$S60_SDK_LIB` overrides, default S60 3rd FP1), `[[files]]`
with `role` (`core`, `rofx`, `rofs2`, `rofs3`, `uda`…), `glob`, `optional`: which files form the
firmware. Where the images are inside each file is read from the file (`tools/fw/layout.py`, since
2026-11-10: core partition and its compression, ROFS1 in its own partition or after a compressed core,
the language and customer ROFS by record name or ROFS magic, paging from the ROM header), never
declared; a `uda` entry also has `drive` (the letter it is written to, `C`): section 2.4. `[firmware.rom]`: `base`, `kernel_data`, `memory_model`, `paged`,
`user_window_start` (lowest address the user side occupies after our kernel side; the composer
checks the overlap, the GL blob goes below it).

**`[board]`** everything turned into QEMU arguments at run time. `machine` (always `syborg`),
`cpu` (QEMU model: `arm1136-r2` for OMAP2420-era phones, `arm926` for the N73, `arm1176` for
ARMv6K phones such as the N8, with `kernel.baseport = "syborgfx"` (flexible memory model)), `ram_mb`, `ram_mb_real`. Sub-tables:
- `display`: `width`, `height` (UI size), `native_orientation`, `line_pitch`, `panel_rows`,
  `caps_words` (board config `d_display.*`), `touch`; `refresh_hz` / `blank_dim_percent` only when
  measured on the phone (tool defaults 60 / 25);
  `touch` (true: `-global syborg-pointer.input=on`, the `exyin` stand-in, the cursor in QEMU's window,
  mouse = finger in `sydb phone`);
  `caps_words` (size in words of the caps block the phone's DisplayDriver client reads: 28 on the
  N95, 27 on the 5730), `panel_rows`. `caps_words`, `native_orientation`, `line_pitch` and
  `panel_rows` reach the `d_display` stand-in through the board config (`disp_*` keys);
  `twips = [w, h]`: the phone's HAL DisplayX/YTwips at rotation 0 (from a real phone, e.g. ngprobe), sent as
  `lcd.twips_w/_h` to our LCD HAL (src/standins/lcd, baseport patch 0029) and on to the composition backend's
  display control; without it HAL reports the Syborg default 9638x7370.
- `timing`: `fast_counter_hz`, `nanokernel_tick_us`, `rtc`.
- `audio`: `device`, `host_default`, `dsp` (which stand-in feeds the device).
- `gl`: `device`, `backend` default. The software path (`backend` off, `sydb --gl soft`) is for S60 3rd/5th
  ROMs only; GPU-first ROMs (Symbian^3 and later) need the host GPU and are not supported without it (docs/sydb.md).
- `flash`: `base`, `size_mb` (the window, -global syborg-platform.flash-mb, board config flash_mb for
  medrofs, romcompose --flash-mb; 256 on the N8), `content` (what the loader puts there).
- `[[drives]]`: `letter`, `local_drive`, `kind` (`iram`, `nvmem`, `nvmem2`, `composite`, later
  `mmc`), `image`, `size`, `removable`, `flags` (ESTART flags; the tool can generate ESTARTCOMP
  from these later). Several `composite` drives (5730: Z: on local drives 9, 10, 11) mean one
  ROFS image per drive: `device.py build` passes `--rofs-drives` and the flash image gets a
  version 2 header (§2.3).
- `input`: `keymap` file, `translation` (`qemu`: QEMU translates mapped keys, the guest set-1 table is the fallback; `guest`: set-1 table only).

**`[hardware]`** presence flags: `wlan`, `bluetooth`, `camera`, `fm_radio`, `gps`,
`accelerometer`, `slides`, `leds`, `memory_card`, `mass_memory_gb`, `tv_out`, `dsp`, `gpu`. Read by
the skin (which buttons/toggles to show), by `adding-a-device` checklists (which levels apply), and
by stand-in selection hints. They do not change the emulation by themselves.

**`[kernel]`** guest build: `baseport`, `variant`, `trace_mask`, `secondary` (file server the ROM
boots), `critical_thread_policy` (`spare` = H-critical-exit, `strict`), `user_memory_guards`,
`patchsets` (named directories under `patches/kernelhwsrv/`, §4.2), `place` (`below-user-side`,
the default: our kernel side goes into the gap below the firmware's user side; `after-firmware`:
it does not fit there, so it goes after the firmware image and the obey file is padded),
`[kernel.lcd]` (`target`: the LCD HAL build; its macros live in the build's mmp file).

**`[[standins]]`** kernel-side stand-ins composed into the ROM, in obey order: `name` (directory
under `src/standins/` and its .mmp), `file` (ROM base name and the mmp's target, default `name`: lets an
LDD and a PDD share one, as `accelerometer.ldd` / `accelerometer.pdd`), `kind` (`ldd`, `pdd`, `extension` (built as .pdd), `kext` (kernel extension
built as .dll, e.g. the `exyin` digitiser), `kext-ldd` (an LDD that is also a boot-time extension, e.g.
the surface manager), `lcd`), `family` (`common`,
`nokia-bb5`, `nokia-omap2`, …), `role` (one line), `options` (MACRO= pairs for the mmp, e.g. ISC
channel base), `config` (table: the protocol variant this phone's clients speak, e.g.
`config = { bridge = "omap1710" }` for the N73's DSP bridge, `{ api = 1 }` for its Custom LDD).
`config` keys reach the stand-in at run time as `<name>.<key>` in the board config
(`BoardConfig("ehwa.bridge")`, `src/standins/_shared/boardconfig.h`), so one stand-in binary
serves every variant and never guesses the variant from the arguments it sees.
`kernel.omit_baseport` lists Syborg baseport files to leave out of this device's kernel side (touch
phones: `epointer.dll`, the mouse driver, so the `exyin` digitiser owns the pointer device).
`kernel.missing_drivers` lists the firmware's kernel-side files that have no stand-in (documented
gaps, read by `tools/fw/inventory.py`'s `kernel-drivers.txt` and the status report; a file our own EPL build
replaces under the same name, e.g. `elocd.ldd`, is tagged `ours (EPL build)` from the ROM manifest and does
not belong in the list; a blank tag is an undeclared omission).

**`[modem]`** `kind` (`isi-fake-peer`), `names` (platform-wide resource/message names),
`replies` (one file or a list of layers, later ones win per (resource, request); device-relative
unless the path has a `/`; one shared BB5 table, see below), `indications` (unsolicited
messages sent once on each channel that subscribes to them: `[{ res = 0x09, msg = 0xEF, data =
"05 06", channel = 35, after = "09 C0" }]`: optional `channel` = only that ISC channel, optional
`after` = sent after the reply to that request instead of at subscription; the 5730's SIM_IND,
docs/devices/nokia-5730-rm465/sim-state.md; board config `modem.ind`), `sim_service_status`
(`SIM_STATUS_RESP` status per service, default 06 = no SIM; board config `modem.simst`), `imei`
(`modem.imei`), `power_off_delay_s` (`modem.power_off_ms`). Other modem state (battery bars, charger,
RTC, lock) is in the shared reply table; add a knob together with the code that reads it.

**`[board.audio]`** `dsp`: the DSP model the stand-ins run (`rapido`: aamdaifdriver plus the ISC peer's
F3 replies; `ehwa` for the TI DSP bridge), `ring_units` (RAPIDO: DSP ring per stream, default 16, board
config `audio.ring_units`).

**`[rom]`** `code_patches` (files), `files` (rom path ← local), `manifest`, `[[rom.rofs_patches]]`
(same-length text edits of files inside a ROFS image, applied to a copy in `<build dir>/gen/`:
`image`, `path`, `old`, `new`, `encoding` (default utf-16le, CenRep .txt), `hack`),
`[[rom.rofs_replace]]` (a whole file replaced by one of ours, any size: `image`, `path`, `built` (under
the build dir) or `local` (a profile file: firmware overlay, else model directory), `hack`; appended to the copy, entry repointed;
or `built_tree` (a folder under the build dir) and `hack` alone: every file under it replaces the ROFS file at the same
path, case ignored, in each image that has it, a file no image has being an error),
`[[rom.rofs_add]]` (a file added to a ROFS image: `image`, `path`, `repo` (the file, from the repository root), `make` (the script that builds it, run when it is missing or older than its folder), `hack` (an omitted hack leaves it out, as for patches); tools/rofs.py `add_files` writes a new directory region; a file under a core-ROM name shadows the XIP original, as the composite Z: looks in ROFS images first: the 808's HWRM plug-ins, H-hwrm-hostbridge),
`blobs` (`[{ at, built, hack }]`: code built into the build dir placed at `at` in the ROM's free gap by romcompose
`--blob`, overlaps refused; left out with its hack in `omit_patches`),
`[[rom.recovered]]` (a recovered firmware module swapped in for the XIP original: `module`, `at` (its code's place in the free gap), `src` (src/recovered/<src>), `hack`; also a variant's `recovered` list; built by tools/recovered/build.py, docs/recovered.md),
`omit_files` (`[{ path, hack }]`: a firmware file left out of the core ROM directory by romcompose `--omit`, its bytes
unreachable; a path the ROM lacks is an error; kept when its hack is omitted; the 808's radio server, H-fmradio-none),
`[[rom.file_edits]]` (one line inserted into a text file of the core ROM: `path`, `after` (the line
it follows), `insert`, `hack`; generated from the firmware's own copy into `<build dir>/gen/`),
`[rom.variants.<n>]` with `omit_patches` (hack ids from the patch file comments) / `add_patches`.

**`[gl]`** `impl` (`sygl` or `none`), `target_dll`, `ordinals`, `imports`, `blob_addr`,
`entry_patches`, `surface_model`, `present`, `vsync_request`, `cmd_controls`, `[gl.identity]`
strings read from the device's own driver DLLs. `[gl.host]`: host GPU settings (§3.1).

**`[composition]`** (Symbian^3 GCE): `impl` (`gcebe`: our composition backend blob, src/gcebe),
`blob_addr` (where the blob sits in the ROM: freed kernel-side space), `imports` (ROM exports it calls,
resolved against the firmware's symbol index), `patches` (generated: the rebind of gce.dll's import),
`rebind` (`module:ordinal=symbol@importer`), `rotations` (the screen rotations the display control
reports, bits 0..3 = 0/90/180/270; default 0xf; a real Belle FP2 phone reports 0x1). Read by tools/device.py build and
src/gcebe/build.sh.

**`[milestones]`** `idle`: the serial-log pattern sydb waits for (the firmware's own start-up line).
No timing expectations: boot time depends on the host (the smoke test takes `--budget`). **`[props]`** P&S keys tools read.
**`[skin]`** `layout`, `orientation_key`; `turn` = what the window's *Turn view* does: `"ccw"` (default; the
picture turns anticlockwise, the N8's games), `"cw"` (clockwise: 5800/5230, whose games draw landscape with the
top to the right), `"none"` (no button: QWERTY sliders get landscape from the slide); `[skin.slides.<kind>]` =
what opening a slide of `[hardware] slides` does (`label`, `landscape`, `group` = keymap group shown while open,
`open`/`close` = host keys tapped), over the defaults in `tools/sydb/phone.py` `SLIDE_DEFAULTS` (`keypad`, `media`:
the N95's F14/F13 layout switch; `qwerty`: landscape, keys from the profile; `lid`: a communicator lid, starts open,
open = F13 / EKeyDeviceA = the inner display, closed = F14 / EKeyDeviceB = the cover display; the window switches QEMU's active panel
(`/machine/fb active-panel`) and follows its size: the E90, whose cover is `[board.display] screen1 = "WxH"`;
`flip`: a keypad flip over part of the screen, read by the phone as a switch: `switch` = the QEMU syborg-sensor
`switches` bit set while closed (a stand-in publishes it), `closed_view = [x, y, w, h]` = the part of the panel the
flip leaves visible, `closed_group` = the key group shown while closed (the flip's keys): the P990i). **`[status]`** `level`, `updated`, `open`, `smoke_skip` (smoke-test checks not brought up on this phone, check -> reason: `switch-off`), `switch_off` (how the smoke test switches off: default Power then OK on the menu's first item; `"hold"` = Power held 3 s, the phone's own long press: the 808).

### 2.2 `keymap.toml`

`[[keys]]`: `key` (our name, used by `sydb key`), `label`, `scancode` (EStdKey name from
`platform/symbian/stdkeys.toml`, the e32keys.h numbering), `host` (QEMU qcodes), `set1` (PC set-1
code the guest table is indexed by while translation is in the guest), `group`/`row`/`col` (skin),
`long_press`, `evidence`. `[[switches]]`: slides and the like, each position with its own scan
code (or, later, a stand-in event). One file feeds five consumers (§3.4).

### 2.3 ROFS images in the flash window

`romcompose.py --rofs` writes `<rom>.rofs`, loaded at the board's flash window
(`board.flash.base`, 128 MB), which `medrofs` serves as local drives. First 4 KB page = header,
images from +0x1000:
- version 1 (one composite drive, N95/N73): `{ "SYBROFS\0", TUint32 size }`, ROFS1 at 0 and each
  ROFx at the previous image's `iMaxImageSize`, as on the phone's flash; one local drive (8).
- version 2 (`--rofs-drives 9,10,11`, 5730): `{ "SYBROFS\0", size, 2, count, count x { local drive,
  offset, size } }`, each image 4 KB-aligned on its own drive.

### 2.4 User data layer (UDA)

After the ROM layers (core with ROFS1, ROFS2 language, ROFS3 customer) the flasher writes the user data
area: a FAT drive with the factory content, on every phone we have the C: drive. Seen in our firmware:
N95 8GB 160 MB FAT16 with 1039 files (N-Gage installer, Welcome, Setting Wizard, Starter's start.dat,
app registrations, a welcome video); N79 75 MB; 5800 86 MB, nearly empty; N8 255 MB FAT32 with 50-118
MB of content (wallpapers, Ovi maps cities, communities pictures, ...); N8 Delight 6.7 234 MB, empty
(only formatted). `udaerase` files have no data (an erase order). `APE_ONLY_ENO` in some N8 packages is
a separate small production-test ROM, not user data.

- Format (`tools/fw/uda.py`): a FIASCO container whose data chunks are pieces of the drive, written
  sparse (boot sector, FATs, used clusters); the FAT boot sector is at the lowest flash location; the
  drive's size is the file system's. `uda.py info FPSX` lists it, `uda.py image FPSX OUT` builds it.
- Profile: `[[firmware.files]] role = "uda", glob, drive = "C", optional = true`. The N8 base profile
  declares `RM-596_*_U01.01_*.uda.fpsx`, so every N8 variant takes the U01 file of its own folder.
- Extraction: `tools/fw/inventory.py` writes `uda-<drive>.img` (sparse) into the firmware cache, linked
  into the build dir; `--uda-only` does only this step for a device inventoried before. The flash
  files' hashes are in the ROM store's `rom.toml`.
- Use: a new session drive is a copy of it (`tools/device.py drive-image [ID] --kind nvmem --out F`;
  `scripts/run-modern.sh` and `sydb start` call it), so the guest sees the phone's real C: (size and
  content) instead of a blank drive the phone formats itself. `sydb start` makes it before the first
  boot, so `--fresh` gets the agent on the first boot too. Existing drives and seeds are not touched.
- Optional, on by default: `SYBORG_UDA=0` or `sydb start|phone --no-uda` start blank drives of the
  profile's `size`, as before; `NVMEM_SIZE`/`NVMEM2_SIZE` force a blank drive of that size.
- **Drive files**: `[[board.drive_files]] letter, path, file` copies a file from the model directory onto a
  new drive made from the user data image (mtools; `tools/device.py add_drive_files`), for things a phone
  of the model needs on that drive beyond its factory content. N95: `C:\Private\10205054\runtimefeatures.txt`
  (`109 0`: WLAN off, docs/hacks.md H-n95-wlan-off). `sydb start` also adds a declared file that an existing
  drive lacks (drives made before the file was declared); a file already on the drive is never replaced.
- **Seed resets**: `[[board.seed_resets]] letter, path` removes a file our first boot persisted on a seed drive
  (`build/seeds/<id>`) from copies of that seed, so the firmware's default applies again (mtools;
  `tools/device.py seed_reset`, `seed-reset [ID] --dir SEED` for a seed directory). The hosted bundle
  (tools/hosted/device-bundle.py) applies them to its seed. 808: clockserver's `persists/101f8876.cre` (automatic time
  left off: our clock plug-in never ran on the Pixel, docs/hostbridge/clock.md "Bug 2026-12-01").

## 3. Layering: one QEMU binary, per-device guest builds

```
                 runtime (profile -> arguments, no rebuild)          build-time
host   QEMU 11.1.3 + syborg board (all devices, platform-wide)  ....  once per repo
       -cpu, -m, -global syborg-*.*, -drive, -device loader,
       keymap file, DTB, audio/gl backend, drives, RTC file
guest  composed ROM = kernel side (ours) + user side (firmware)  ....  per device:
         kernel: one build per personality/memory model (§4)            kernel-side ROM (oby from profile)
         baseport: generic + LCD/keyboard tables from the profile        composed ROM, GL blob, DTB,
         stand-ins: the profile's [[standins]] list                      byte patches, symbol index
tools  sydb / syb_run / isi.py / syb_sym read the profile          ....  nothing
```

### 3.1 Runtime (host, from the profile)

`tools/device.py qemu-args <id> [--session DIR] [--gl soft] [--audio X]` prints the QEMU argument
list; `run-modern.sh --device <id>` and the sydb daemon use it. Covered today by existing
properties [V]: `-cpu board.cpu`, `-m board.ram_mb` (+ the memory backend size the daemon adds),
`syborg-fb.width/height/refresh-rate/blank-dim`, `syborg-gl.backend`, `syborg-rtc.offset-file`,
`syborg-pointer.input`, `-drive if=mtd` per `nvmem` drive, `-global syborg-platform.flash-file` for `board.flash`
(the board reads the ROFS images into its flash window; QEMU's generic loader caps a raw image at the RAM
size, and Delight's ROFS set is 208 MB),
`-audiodev`. Added by the refactor [I]: `syborg-keyboard.keymap=FILE` (§3.4),
`syborg-platform.device-id=STRING` and `syborg-platform.ram-mb` (§3.3), `-dtb` generated from the
profile instead of patched from the baseport's DTS.

Host GPU settings: `[gl.host]` in the profile (per device, never in a family: they are host
policy, not facts about the phone) -> `-global syborg-gl.<key>=<value>`; validated by
`tools/device.py` (`GL_HOST_KEYS`). All of them can also be changed while the phone runs:
`sydb gl set msaa=4 filter=linear compose=guest [--save]` (`--save` keeps them in the session's
`gl.json`, applied as `-global` at the next start), `sydb gl` shows them and the device's statistics.
The device sits at QOM path `/machine/gl` (`qom-get` / `qom-set`). Design and what is planned:
docs/gpu-host-review.md section 3.

| key | values | default | effect |
|---|---|---|---|
| `msaa` | 0, 2, 4, 8, 16 | 8 | OpenVG anti-aliasing samples; existing surfaces are rebuilt with their pixels at their next use |
| `filter` | auto, nearest, linear | auto | image sampling in fills and composition (auto: the VG image quality decides) |
| `compose` | host, guest | host | host: frames presented and composed on the GPU; guest: the device refuses both and the guest copies (eglos read-back, gcebe CPU composition): a fallback for debugging |

Which board devices exist is also runtime: all of them are instantiated (unmapped ones read as
zero, as on 0.9.1 [V `syborg.c`]), and a device the profile does not use is simply left
unconfigured (`syborg-gl.backend=off`, no second `-drive`). No machine variants are needed; a phone
with a touch screen sets `syborg-pointer.input=on`.

### 3.2 Build-time, platform-wide

QEMU with the board (`scripts/build-qemu-modern.sh`, `patches/qemu-modern/` are CPU-model fixes,
not device-specific [V]), the host tools, the kernel per personality (§4), the generic baseport.

### 3.3 Build-time, per device (guest only)

`tools/device.py build <id>` = today's `hybrid-boot.sh --compose-only` generalised:
1. Baseport build with the profile's LCD macros and keyboard table (until §3.4/§3.3 make them
   runtime) → `<build dir>/kernel-side.img` (the oby fragment generated from `[[standins]]`
   replaces the `grep bld.inf` loop in `build-standins.sh`).
2. Stand-ins: `src/standins/<name>` for each entry, with `options` as MACROs. (The fake modem's
   reply table is not built in: `qemu-args` writes `gen/isi-replies.tab` from `platform/isi/names.txt`
   and the `modem.replies` layers at every launch for QEMU's `syborg-modem`.)
   Build layout (devices.md 7.2, 2026-11-10): the firmware's flash files are in the ROM store
   (`roms/<RM>/<version>[~label]/`, `tools/fw/store.py`), what `inventory.py` extracts from them is in
   `build/firmware/<RM>/<version>/<language>+<customer>/` (shared by every profile on that firmware),
   the profile's build dir, `build/roms/<id>/<firmware key>/` (`tools/device.py paths dir`), holds
   the composed ROM, DTB and generated files, with the extraction items linked in. Scripts never
   spell the path: they ask `tools/device.py paths`. A profile finds its firmware
   by `[firmware.identity].sw` (or `[firmware] store = "RM-596/111.040.1511~delight-6.7"` for custom
   builds) and its globs (`tools/device.py paths` prints `firmware_key`, `store`, `cache`, `rom_dir`).
   Every build output is per device and firmware (`kernel-side.img`, `gen/`, `hybrid*.img`), so
   building one phone never overwrites another's.
3. GL blob and entry patches if `gl.impl = "sygl"` (addresses from this device's symbol index).
4. Compose: `romcompose.py --ours … --n95 core-flat.img --secondary … --exec-personality sym92
   --trace … --file … --rofs … --patches … --blob …`, all from the profile.
5. DTB from the profile.

**How the guest learns the hardware.** Three channels, in order of preference:
1. **Device registers** (already the pattern): fb size → width/height; keyboard mode/keymap
   presence (§3.4); platform device `DEVICE_ID`, `RAM_MB` [I] so the bootstrap's `KHwRamSizeMb`
   (patch 0010) can become a register read and one bootstrap serves every RAM size.
2. **The DTB served by the platform device** (+0x1000 window [V `syborg.c`]) for structured data:
   display HAL modes/bpp/pitch/native orientation (replacing the `lcd_n95` macros, so one `lcd.dll`
   serves all), drive layout, the device id string. The baseport ships libfdt
   (`svpplatform/libfdt`) [V], so reading it is cheap.
3. **HAL**: user-side HAL values the firmware's own `hal.dll` reports (fast counter, tick) are
   fixed by the firmware; the board must match them (`board.timing`), which is why they are
   compiled into the baseport today and should stay declared in the profile as a *check*, not a
   knob.

What stays a per-device guest rebuild even after the refactor: the stand-in set, the composed ROM,
the GL blob, byte patches. What never needs a rebuild: QEMU, host tools, the kernel (once
personalities are runtime-selected, §4.3).

### 3.4 Keyboard: where translation should live

Today: host key → QEMU qcode → `qemu_input_map_linux_to_atset1` set-1 code → FIFO [V
`syborg_input.c:66`] → guest `EKEYB` compiled table (`syborg_keyboard.h`, patched five times) →
EStdKey → the firmware's own `EKData.dll` → WSERV. The table is the only device-specific thing in
the chain, and it lives in the one place that needs a guest rebuild.

Proposal [I]: translate in QEMU, keep the guest driver a passthrough.
- `syborg-keyboard` gains `keymap=FILE` (lines `qcode  estdkey-number`, generated by
  `tools/device.py gen keymap <id>`) and a `MODE` register bit "Symbian scan codes". With a keymap
  loaded the FIFO carries `EStdKey | 0x80 on release` (the N95 keypad driver's own model: one
  down/one up, no autorepeat, already enforced in `syborg_input.c` [V]). Keys with no mapping are
  dropped and logged (`LOG_UNIMP`).
- Guest `EKEYB`: if `MODE` says Symbian codes, pass the code through; else the old set-1 table (so
  old ROMs and the PDK text-shell fixture keep working). One generic keyboard driver for all phones.
- Slides, camera half-press and other switches are just more EStdKey codes in the same map until a
  device needs a real slide stand-in (then the map entry names the stand-in event instead).
- The same `keymap.toml` generates sydb's key aliases, the phone window's buttons and host keys,
  the controls doc table, and (while translation is still in the guest) the EKEYB table header.
  Step 5 of the plan does the generation; step 7 moves translation.

## 4. Kernel ABI strategy: personalities

A **personality** is everything our newer EPL kernel must present to an older user side and to
drivers built for the older kernel. Today's `sym92` personality is spread over `personalities/sym92/`
(exec map, generator), kernel patches 0001/0005 (tables + shims), 0008/0009 (driver ABI, memory
guards), `tools/personality/kabi.py` (vtable check) and `scodeseg.cpp` loader-struct sizes [V hacks.md].

```
personalities/sym92/
  personality.toml     os_version, memory model, which shims, loader struct deltas, guard policy
  exec.map             9.2 exec numbering -> our handlers (today personalities/sym92/exec.map)
  kabi.toml            driver_abi ("9.2" or "symbian3": the kernel driver ABI the phones' own drivers were
                       built for; tools/device.py build compiles the device's baseport kernel and every
                       kernel-side binary with it via baseport/<bp>/kabi.mmh, kernelhwsrv patch 0028; devices
                       sharing a baseport must agree) + driver-facing classes to compare + known slot deltas
  patches/             kernel patches that implement it (today 0001, 0005, 0008, 0009)
  README.md            evidence: how the map was derived (swi_map + EKA2L1 cross-check), status
```

Generated per firmware, never hand-written: `<build dir>/abi/{euser-swi.json,
swi-vs-ours.txt, kabi-report.txt}` from the device's own `EUser.dll` and `ekern.exe`
(`tools/fw/inventory.py` does the first two [V]; `tools/personality/check.py` the third). A device declares
`platform.personality = "sym92"` and the tools **verify** its firmware against that personality:
unknown SWI numbers and vtable deltas are listed; if they are non-empty the device either adds a
`[personality.overrides]` table (extra map lines, extra class deltas) or a new personality is forked
from the nearest one.

### 4.1 Versions, what is known [I unless marked]

| User side | Personality | Expected work |
|---|---|---|
| Symbian 9.1 (S60 3rd: N73, N80, N93, E60/E61) | `sym91` | same mechanism as 9.2; exec numbering differs by a handful of entries (9.1→9.2 added calls at the end and a few in the middle: derive with `swi_map.py`); loader structures older (`TProcessCreateInfo` smaller again); no `RTimer::AtUTC`. Driver ABI: DObject/DLogicalChannel layouts as 9.2 [I]. |
| Symbian 9.2 (S60 3rd FP1: N95, N95 8GB, N82, N81, E90, 6120) | `sym92` | done [V]; six unmapped calls remain logging stubs (hacks.md) |
| Symbian 9.3 (S60 3rd FP2: N96, N85, N86, N79, E52, E55, E66, E71, E72, E75, 5320, 6220) | `sym93` | exec table grew (new calls for `RProperty`/`RMessage2` variants, the 9.3 `User::FastCounter` family unchanged); demand paging in the firmware ROM is the norm (rom_unpage handles it); kernel ABI: Symbian 9.3 added `DLogicalChannel::SendMsg` and `DObject::RequestUserHandle` variants later than 9.2, so `kabi` deltas likely shrink. Many of these phones have a **touch-less** but **OMAP2430/RAPIDO** platform: new stand-in families (`nokia-rapido`), different DSP bridge, same BB5 ISI modem. |
| Symbian 9.4 (S60 5th: N97, 5800, 5530, X6) | `sym94` | closest to the EPL kernel's native table (EPL is the Symbian^3/^4 line); touch (`syborg-pointer.input=on`, pointer stand-in may need pressure/multi-touch flags); the N97 has a slide + QWERTY keypad (keymap only), accelerometer and a RAPIDO/OMAP2430 platform like 9.3 devices. ROM is paged with the flexible memory model on some S^3 builds, but 9.4 N97 still uses the multiple model [I]. |
| Symbian^3 / Anna (N8, C7, E7, X7) | `sym3` | user side matches the EPL kernel generation: the native exec table may work with no map (verify with `swi_map`). Nokia's kernels use the **flexible memory model** and data paging [I]; our build is the multiple model, so the personality would need an FMM kernel build (the EPL source has it) — one more kernel build, not a new mechanism. Drivers: kabi against the N8's ekern. Platform: OMAP3630 (ARMv7, Cortex-A8: `-cpu cortex-a8`, our A8 build path still exists [V]), SGX GPU (sygl again, strings differ), ISI modem on a newer BB5 generation. |
| Belle, Belle FP1/FP2/Refresh (2011–2012, 808 PureView) | `belle` | newer than any EPL drop: Nokia closed the source in 2011 and shipped kernels after that. Expect a few exec calls beyond our table (handled like 9.2's unmapped ones: log and `KErrNotSupported`), and kabi deltas. [I; nothing measured] |

Devices named by the owner: N95 8GB (9.2, done), original N95 RM-159 (9.2, same family: mostly
a new firmware inventory, 160 MB ROM window differs, no mass memory), N86 (9.3), N97 (9.4, touch),
E72 and E52 (9.3). "N83" is not a Nokia model I know; if N82 or N93 is meant, those are 9.2 and 9.1.

### 4.2 Kernel patch sets

Split `patches/kernelhwsrv/` by what the patch is for, and let the profile name them:
- `platform/`: debug and tooling (0002 traces, 0004 startup props, 0007 SYBCODE code-segment
  trace) — always applied.
- `personalities/sym92/patches/`: 0001 exec92, 0005 TimerAt92, 0008 kabi92, 0009 no user memory
  guards.
- `policy/`: 0003/0006 spare critical threads — a kernel config flag in the ROM header (like the
  personality bit) selected by `kernel.critical_thread_policy`, so one kernel serves strict and
  lenient devices.

### 4.3 Runtime selection

Today the ROM header's kernel config bit 29 turns the 9.2 tables on [V `sexecpers.cpp`]. Proposal:
compile every personality's tables into the kernel (they are small: 265 entries each) and put a
personality *number* in the ROM header config word (bits 29–31, 0 = native) set by `romcompose
--exec-personality NAME`. Then one kernel build per memory model covers all devices; per-process
selection (hacks.md "personality is global") is a later refinement if our own user binaries are
mixed in.

## 5. Repository layout after the refactor

```
models/<id>/                  phone models and their firmware overlays (§2); models/registry.toml:
                              known type codes and `default` (the device of a bare command)
personalities/<name>/         exec map, kabi spec, patches, README (§4)
platform/                     shared data: symbian/stdkeys.toml (EStdKey numbers), isi/names.txt,
                              isi/replies-bb5.txt (shared fake-modem replies),
                              families/<family>.toml (values a phone family shares, §2)
patches/qemu-modern/          CPU-model fixes (platform-wide)
patches/qemu-baseport/        generic baseport changes; device values come from the profile
patches/kernelhwsrv/platform/ , policy/  (personality patches live in personalities/)
src/qemu-syborg/              the board (one binary)
src/standins/<name>/          kernel-side stand-ins, one per driver; README with family + evidence
                              (today src/standins/*, medrofs, mednvmem2, lcd)
src/sygl/                     GLES/EGL implementation (today src/sygl); device inputs in models/<id>/gl
src/apps/                     guest test apps and the sydb agent (today src/n95apps)
tools/device.py               profile loader/validator; subcommands: check, show, qemu-args, build, gen, new
tools/fw/                     firmware pipeline: inventory.py (per device), probe.py (header, EUSER
                              stubs, exec sizes, ROFS, wsini/ESTART); fiasco.py etc. in tools/
tools/personality/            swi_map.py, exec align/gen, kabi.py (generalised kabi92)
tools/instance.py             device instances (the user's phones; docs/sydb.md)
tools/sydb/, syb_*.py, isi.py, syb_sym.py   device: $SYBORG_DEVICE / the instance / registry default
roms/<RM>/<version>[~label]/  the ROM store: the user's flash files + rom.toml (git-ignored, tools/fw/store.py)
build/firmware/<RM>/<ver>/<packs>/   what inventory.py extracts: core-flat.img, core.json, rofs*.img,
                              symindex.json, abi/, kernel-drivers.txt (shared by the profiles on it)
build/roms/<id>/<fw key>/     the device's build dir: those items linked in, kernel-side.img, gen/,
                              hybrid*.img(.rofs), syborg-device.dtb
build/instances/<name>/       device instances: instance.toml, drives/, snapshots, logs
docs/devices/<id>/            long-form device notes (today docs/n95-*.md), hacks per device
docs/hacks.md                 platform-wide hacks only
```

Naming: device ids `<vendor>-<model>-<typecode>`; stand-in directories keep the driver's ROM
name (`d_display`, `nokiaiscdriver`) because that is what the firmware loads by name; families
`common`, `nokia-bb5`, `nokia-omap2`, `nokia-rapido`, `nokia-omap3`; personalities `sym<version>`;
hack ids `H-<area>-<name>` (unchanged) with the device id as a prefix when device-specific
(`n95-H-splash-behind`).

## 6. How tools consume a profile

| Tool | Reads | Produces / does |
|---|---|---|
| `tools/device.py check ID` | profile + inheritance | schema validation, file existence, EStdKey names, address ranges inside the ROM, evidence-tag census |
| `device.py show ID [--json]` | resolved profile | the merged profile (what every other tool sees) |
| `device.py qemu-args ID` | `[board]`, `[gl]`, drives | QEMU command line fragment (`run-modern.sh --device`, sydb daemon) |
| `device.py build ID [--variant audio-exp]` | `[kernel]`, `[[standins]]`, `[modem]`, `[rom]`, `[gl]` | oby fragment, LCD/keyboard headers, sygl, composed ROM, DTB into the build dir |
| `device.py gen keymap|controls-doc|skin ID` | `keymap.toml` | QEMU keymap file, EKEYB header, sydb aliases, docs table |
| `device.py new ID --from BASE` | a base profile | scaffold with `extends`, empty status, TODO markers |
| `tools/fw/inventory.py --device ID` | `[firmware]`, the ROM store entry | `build/firmware/<key>/{core-flat.img, core.json, rofs*.img, abi/}` (linked into the build dir), sha256 check against the store, kernel-side driver list (input for `[[standins]]`) |
| `tools/personality/check.py --device ID` | `[platform].personality`, `abi/` | unknown SWIs, vtable deltas, suggested overrides |
| `sydb --instance NAME start` | the instance's device + `[overrides]`: `[board]`, `[milestones]`, `[props]`, `keymap.toml` | session with the right ROM/drives/args; waits for `milestones.idle`; key aliases |
| `sydb phone` | `keymap.toml`, `skin.toml`, `[hardware]` | buttons, slides, toggles shown only for hardware the phone has |
| `syb_run.py`, `syb_gdb.py`, `syb_report.py` | milestones, stand-in log prefixes, ISI names | reports per device |
| `isi.py` | `platform/isi/names.txt` + device replies | decoding and the generated header |
| `syb_sym.py` | `<build dir>/symindex.json` | symbols of this device's ROM |

The profile is the only input a new contributor's agent edits; tools fail loudly (`device.py
check`) rather than booting a half-configured phone.

Fake modem replies: one table for every BB5 phone, `platform/isi/replies-bb5.txt` (the union of what
each phone needed; a reply to a request a firmware never sends is inert). `models/<id>/isi-replies.txt`
is only for a true conflict (the same resource and request needing other bytes on that phone);
`tools/isi.py lint` reports device replies that repeat or override the shared table.

## 7. Firmware: identity, ROM store, emulation data, instances

Condensed from the device model v2 design (2026-11-08, migrated 2026-11-10); this is what was built.

### 7.1 Identity, read from the files

A firmware is identified by `(type_code, sw_version, rofs2_id, rofs3_id)`, written
`RM-596/111.040.1511/02.01+C14.01` (core/language/customer); `RM-320/35.0.001` when there is no language or
customer pack. Sources, in order of trust:

| Fact | Source |
|---|---|
| type code, software version, product code, file roles and ids | the package's `.vpl` (`VariantPackingList`: `TypeDesignator`, `SwVersion`, `FileList/File` with `FileType` Mcu = core, Ppm = ROFS2/ROFS3, Content = UDA) |
| software version, date, type code (without a `.vpl`) | `Z:\Resource\Versions\sw.txt` in ROFS1; `langsw.txt` in ROFS2 (`tools/device.py` `firmware_facts`); `sw.txt` wins when they disagree |
| container kind and partitions | FIASCO (`B2`) records: partition names (`SOS+CORE`, `SOS*CORE`, `SOS+ROFS1..3`, `SOS_ROFX`), tag 0x2E = UDA (`tools/fiasco.py`); the header names only the kind of file (CMT/APE, OMAP ALG), never the version |
| file name | last resort, for display and pre-sorting (`confidence = "name"`) |

The flash-file layout is read from the files, never declared in a profile (`tools/fw/layout.py`: the core
compressed or not, every ROFS/ROFx image found by record name, then by magic and size). Hashes of every input
and extracted image are recorded for verification only; nothing in a model refers to them. `tools/fw/identify.py`
reports a package (`.vpl` first, then the containers, then `sw.txt`, then the name) and picks the model from
`models/registry.toml` (one model per type code; a known code without a profile is stored and reported).

### 7.2 ROM store and build cache

```
roms/<type code>/<version>/          the ROM store (git-ignored): original files with their original names,
  rom.toml                           generated manifest: files, roles, ids, sha256, partitions, version facts
  package/                           .vpl, .dcp and other package files, kept, not read again
build/firmware/<RM>/<version>/<combo>/   extracted images: core-flat.img, core.json, rofs*.img, symindex.json,
                                         abi/, kernel-drivers.txt, uda-c.img (tools/fw/inventory.py)
build/roms/<id>/<firmware key>/          composed ROM, device tree, generated patches (tools/device.py paths)
```

`tools/fw/store.py import DIR|ARCHIVE` identifies and copies; an archive is extracted and left where it is.
A firmware as built is one combination (core + one ROFS2 + one ROFS3, + UDA when the model wants it), chosen in
the firmware overlay (`firmware-add --rofs2/--rofs3`) and extracted on first use.

### 7.3 Firmware-specific emulation data, keyed to survive versions

| Item | How it stays valid across versions |
|---|---|
| byte patches (`code-patches.txt`) | `module+offset` with the original bytes, resolved per firmware from `core.json` (`tools/fw/patches.py`); a mismatch stops the build, nothing is applied by guess |
| GL and composition glue (`gles-patches`, `gcebe-patches`) | generated per firmware from names (`tools/gen-gles-glue.py`, `tools/blob_glue.py`) |
| `user_window_start` | from the firmware's ROM header (`inventory.py` prints it for the overlay) |
| ROFS edits (`rofs_patches`, `rofs_replace`, `file_edits`) | by path, the old text verified |
| ISI replies, ESTARTCOMP, keymaps | per model and family, not per firmware |

### 7.4 Device instances

An instance is one virtual phone, like a VM: a name, a model, a firmware, its own drives, settings and
optional overrides. Directory `build/instances/<name>/` (`$QEMBIAN_HOME/instances`), which is also its sydb
session directory (drives, snapshots, catches, logs). `instance.toml`: `model`, `firmware` (the model's
overlay name), `rom_variant`, `primary`, `ephemeral`, `[settings]` (gl, audio, scale, modem) and
`[overrides]` (run-time tables only: board, gl.host, modem, `[[overrides.standins]]` config; anything that
would change the composed ROM is refused). Instances of the same (model, firmware, variant) share one composed
ROM. Tool: `tools/instance.py` (create, clone, rename, delete, set, adopt); `sydb phone NAME` opens one, a bare
`SYBORG_DEVICE=ID sydb` the device's primary instance. Drives are made at the first boot from the UDA image
(section 2.4) plus the profile's drive files.

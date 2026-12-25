# Device coverage matrix

How we test qembian across S60 3rd Edition and later without booting every firmware of every phone:
the axes an emulator like ours is sensitive to, a rule for how many firmware versions a device needs,
the state of the devices done so far, the devices still needed, and how this file stays current.

Facts from the repository (profiles, bring-up notes, `roms/`) are stated as they are. Facts about
phones we have not touched come from general Symbian knowledge; anything uncertain is marked
[unverified]. Firmware version numbers of such phones are indicative; take the real list from the
flash-file archive when the device is added (`tools/device.py identify DIR` reads `sw.txt`).

Related: `docs/devices.md` (profile schema), `docs/adding-a-device.md` (flow and the L0..L6 levels),
`docs/roadmap.md` (queue), `models/README.md`.

## 1. Selection system

### 1.1 Axes

An axis is a property whose value changes which of our code runs. Each value must be covered by at
least one (device, firmware) pair in the test set. Values in the same row are ordered by era.

| Axis | Values | Why it matters to us |
|---|---|---|
| Platform release (user side) | S60 3rd (9.1), 3rd FP1 (9.2), 3rd FP2 (9.3), 5th (9.4), Symbian^3 PR1.0/1.1/1.2, Anna, Belle, Belle Refresh, Belle FP1, Belle FP2 | exec personality (`personalities/sym91`, `sym92`, `sym94`, `symbian3`), start-up machinery (Starter on 9.1-9.3, SSM from 9.4), window server render stages (ScreenPlay from ^3), Qt and the new home screen from Belle, which stand-ins and ISI replies are asked for |
| Kernel memory model | moving (ARMv5), multiple (ARMv6), flexible (^3 and later) | a separate kernel build each (`baseport = syborgmv` / `syborg` / `syborgfx`), ROM base and fixed-process layout, user-accessible chunk rules (the MDAIF window on the N8) |
| CPU core | ARM926EJ-S, ARM1136 r0, ARM1176 (ARMv6K), Cortex-A8 (non-Nokia only) | QEMU `-cpu`, cache-type registers (qemu-modern patches 0003/0004), TPIDRURW use by EUSER on ARMv6K, alignment checking, VFP |
| SoC / adaptation family | TI OMAP1710, TI OMAP2420, Nokia RAPIDO (RAP3G) ARM11, RAPIDO + Broadcom VideoCore (^3), [unverified] Freescale MXC300-30 (E71/6120c class) | the whole kernel-side driver set we replace: modem link (`iscdriver`+`ssi` on OMAP1710, `nokiaiscdriver`+`xbus` on OMAP2420, `nokiaiscdriver`+`sisadriver` on RAPIDO, `isaaccessldd` on ^3), DSP (OMAP `ehwa`/dspbridge vs RAPIDO `aamdaif`), display driver, NAND layout, DVFS |
| Modem protocol | BB5 ISI over ISC (all Nokia S60 3rd+ in this list); non-Nokia modems | `platform/isi/replies-bb5.txt` is shared; a non-BB5 device needs a new fake peer |
| Display | 240x320 portrait (QVGA), 320x240 native landscape (E-series), 352x416 (N80/E70, 9.1), 800x352 + 240x320 dual (E90), 360x640 nHD portrait, 640x360 nHD native landscape (N97, E7), 640x480 VGA (E6) | `board.display` geometry, wsini rotation, LCD HAL build, screen modes, two screens for the E90 |
| Input | ITU-T keypad; keypad + QWERTY slide; QWERTY bar; NaviScroll ring / optical navi key; resistive single touch; capacitive multitouch; touch + QWERTY | keymap tables, `exyin` digitiser stand-in (resistive), Synaptics-behind-exyin (capacitive), slide-state keys, extra pointer devices |
| Graphics stack | software only; PowerVR MBX GLES 1.1 (OMAP2420); Broadcom VideoCore OpenVG/GLES (BCM2727 on ^3, BCM2763 on 603/700/701/808); ScreenPlay composition without a GPU [unverified: Nokia 500] | `gl.impl = sygl` entry-point patches (N95), `H-khr` libEGL/libOpenVG + `H-gcebe` composition on the host GPU (N8), nothing (RAPIDO 9.3/9.4) |
| Audio adaptation | OMAP DSP bridge (ehwa), RAPIDO shared-memory DSP (aamdaif ring), ^3 audio server over RAPIDO | the only axis where we still model two different real devices; 5800/N8 are silent by design today |
| Storage | NAND ROFS only; + mass memory (N95 8GB, N8 eMMC); + SD card; user-area FAT image (N73) | flash window size, local drive map, ESTARTCOMP, first-boot formatting |
| Nokia-specific servers | Starter + SysAp (9.1-9.3), SSM/sysstatemgr (9.4+), startup.exe state machine (^3), alf/hitchcock (N95 Carousel), alf + compositor (^3), haptics (hwrmhaptics on ^3), NFC (700/701/808), MobileCrash | each one has asked for a stand-in or an ISI reply so far |
| RAM size | 64 MB (N73, 6120c), 128 MB (N95, 5800, N97), 256 MB (N8), 512 MB (808) | `board.ram_mb`, low-memory behaviour of the N97/N73 class, unpaged core size |

Axes we deliberately do not test for: camera resolution, radio bands, colour variants, language
packs (ROFS2) and customer variants (ROFS3): one language/variant combination per firmware version.

### 1.2 Firmware versions per device

The user side changes with the platform release, not with every service pack, so:

| Rule | When | Versions to keep and boot |
|---|---|---|
| first + last | the device stayed on one platform release all its life (every S60 3rd and 5th phone) | the launch firmware and the last firmware. The first shows the launch-era servers (and is what most archived phones run); the last has every fix and is what a collector's phone usually has. Mid-life versions only when a bug depends on it |
| every platform release | the device got platform upgrades (Symbian^3 phones: PR1.0 -> PR1.1 -> PR1.2 -> Anna -> Belle -> Belle Refresh; 603/700/701/808: Belle -> FP1 -> FP2) | one firmware per release the phone shipped or received; the point release within a platform does not matter (PR1.1 vs PR1.2 counts as one when time is short) |
| main only | the device adds one axis value already covered elsewhere at the other versions, or a planned device whose lineage overlaps a reference device (701, C5, 808) | the last firmware of its series; add the launch firmware only if the device was the launch device of that platform release (808 for Belle FP1) |
| variant: optional | a type-code variant with the same user side (RM-321 China N95 8GB; N73 ME) | boot once, lowest priority; a variant counts only if it drops or adds hardware (WLAN) |

Reference devices (N95 8GB, N8) get the full treatment; everything else gets the cheapest rule that
still covers an uncovered axis value. The aim is about 30 ROM boots in total for the whole platform
range, roughly one afternoon of `tests/device-smoke.sh` runs when every profile is at L1.

### 1.3 What "tested" means per ROM

A ROM counts as covered when `tests/device-smoke.sh ID` is green (L1: idle reached within
the smoke budget, screenshot not black, no restart loop, second boot on the same drives). L2
(menu, text entry, an app round trip) is the target for the reference devices and for one device per
platform release. Higher levels (L3 telephony offline, L4 audio, L5 GL) are tracked per device in
`[status].level`, not per ROM.

## 2. Devices worked on

### 2.0 Current status (2026-11-18)

The tables in 2.1-2.3 below record the first bring-ups (2026-11-08 to 11-10) and are kept for their
details; this table is the current state. "Idle" = the home screen after start-up; features are on
`-audiodev`/host GPU defaults; SIM = the virtual SIM of the fake modem (`[sim] present = true` in an
instance's `[overrides.sim]`).

| Phone (profile) | Platform | Boots to | Graphics | Sound | Virtual SIM, network | Notes |
|---|---|---|---|---|---|---|
| N95 8GB (`nokia-n95-8gb-rm320`) | S60 3rd FP1 | idle, apps, Carousel | GLES 1.1 on the host GPU (sygl) | jingle, WAV/AAC, MP3 decoded on the host, key tones; no ROM audio patches | SIM, registration, SMS (S60 3rd "pp-routing" variant); settings message received but not stored yet; also on its own modem firmware (`--modem real`: Offline idle without a SIM, docs/research/n95-cmt-emulation.md) | reference device |
| N95 (`nokia-n95-rm159`) | S60 3rd FP1 | idle (bring-up notes) | sygl | ehwa path as the N95 8GB, not re-checked since the sound device | - | |
| N73, N73 ME (`nokia-n73-rm132`, `-rm133`) | S60 3rd | idle, menu | software | DSP bridge (untested since the sound device) | - | moving memory model |
| E61 (`nokia-e61-rm89`) | S60 3rd | active standby (Offline) after the first-boot city/date queries (2026-11-18) | software | - | - | the N73's platform; its own replies: res 0x54/0x0D status 00 and the WLAN MAC (PN_PHONE_INFO 0x23), without which start-up hung at the Nokia logo (docs/devices/nokia-e61-rm89/bring-up.md) |
| 5230 (`nokia-5230-rm588`) | S60 5th | first-boot region query (2026-11-13) | software | start-up tone path live | - | the 5800's sibling: same exec table, wsini, drive map; no WLAN, MMC card driver |
| P1i (`se-p1i`) | UIQ 3.0 | home screen (Today, launcher) after the first-boot language and power-mode screens, in Flight mode (2026-11-17) | software (PowerVR stubbed) | silent (EXT_SOUND_DRV buffer, no output) | minimal SIM in the fake CCPU (one SIM application, no PIN), no network | first non-Nokia: `sym91r`, fake CCPU (OPA calls, callbacks), HALKE, bridgedrv, LCDCTRL, DSP/sound/video stand-ins; open work: Bluetooth controller (no btdrv.ldd: the BT stack never starts, c32's port handler panics !PortHandler 4 at first boot, docs/roadmap.md); `python3 tools/sydb/sydb.py phone p1i --fresh` (docs/devices/se-p1i/bring-up.md) |
| P990i (`se-p990i`) | UIQ 3.0 | home screen (standby, Flight mode) after Language, Power menu, Setup wizard (2026-11-17) | software (PowerVR stubbed, as the P1i) | silent (as the P1i) | minimal SIM (the P1i's fake CCPU), no network | the P1i's platform and stand-ins, plus: the keypad flip as a switch (pen UI 240x320 open / softkey UI 240x256 closed, H-p990i-flip), keys from its own EKData table (5-way, jog, flip digits = numeric keypad codes, keylock 0xB1), threadpriority + camera load stand-ins; open: the softkey keys, the camera, Bluetooth (!PortHandler 4); `python3 tools/sydb/sydb.py phone p990i --fresh` (docs/devices/se-p990i/bring-up.md) |
| 5730, N79 (`nokia-5730-rm465`, `nokia-n79-rm348`) | S60 3rd FP2 | idle, menu | software | silent (RAPIDO stream format not declared) | - | |
| 5800 (`nokia-5800-rm356`) | S60 5th | idle, menu, touch | software | silent (format not declared) | - | |
| C6-00 (`nokia-c6-00-rm612`) | S60 5th | idle, menu, touch | software | silent (format not declared) | - | |
| N8 011.012 / 013.016 / 025.007 (`nokia-n8-rm596`, `-v13`, `-v25`) | Symbian^3, Anna | idle, apps | EGL/OpenVG/GLES on the host GPU, host composition | start-up tone, WAV/MP3 (RAPIDO ring on the host), key tones; no start-up tone patch | SIM, 3G registration, packet data, settings SMS stored | |
| N8 Belle Refresh: stock, Delight 6.7, Reborn (`nokia-n8-rm596-v111`, `-delight`, `-reborn`) | Belle Refresh | idle, apps, browser | as above | as above | as above; browser over mobile data | Delight is the daily-driver firmware |
| E6-00 (`nokia-e6-00-rm609`) | Belle Refresh | home screen with widgets after the first-boot wizard (2026-11-17) | as the N8 (host GL/VG, host composition) | - | - | 640x480 landscape, touch + QWERTY; the N8 Belle profile (docs/devices/nokia-e6-00-rm609/bring-up.md) |
| 701 (`nokia-701-rm774`) | Belle FP2 | idle | as the N8 | start-up tone and playback | SIM (PN_UICC), data, settings SMS stored | |
| 808 PureView (`nokia-808-rm807`) | Belle FP2 | idle, Settings | as the N8 | start-up tone and playback | SIM (PN_UICC), data, settings SMS (held until the phone enables reception) | NFC server answered with "not available" |
| E90 Communicator (`nokia-e90-ra6`) | S60 3rd FP1 | idle (Offline) on the inner display 800x352; the lid switches to the cover display 240x320 = HAL screen 1, its own panel in QEMU (2026-11-17) | GLES 1.1 on the host GPU (sygl; glprobe1 full screen) | - | - | personality sym92l91 (as N81/E71), lid = EKeyDeviceA/B + QEMU active panel (H-e90-two-panels; closing the lid during boot: white screen); QWERTY letters typed (5730 map, E90 matrix not read) (docs/devices/nokia-e90-ra6/bring-up.md) |
| 6720 classic (`nokia-6720-rm424`) | S60 3rd FP2 | home screen after the first-boot region/date/time and Phone setup queries (2026-11-17) | software | as the E52 | - | its Hal.dll declares 2 screens (TV-out): patched to 1 (H-6720-one-screen); before, the window server died on the empty second screen and the phone stayed black (docs/devices/nokia-6720-rm424/bring-up.md) |
| E52, E72, E5-00, N86, N97, N81 8GB, E71 | 3rd FP2 / 5th / FP1 | first-boot wizard or earlier (see `models/registry.toml`) | - | - | - | profile drafts |
| N-Gage QD (RH-29, `-M ngageqd`, EKA1) | S60 1.x / Symbian 6.1 | idle, Menu, games from an MMC card image as E: (`-M ngageqd,mmc=`): Snakes plays, Crash Nitro Kart races (software 3D, >= 21 frames/s) | framebuffer (screen chunk) | - | stand-in NOS + ISI table; Bluetooth module minimal (stack starts, off) | the first EKA1 board; ~0.4 % host CPU at idle (docs/eka1-ngage.md) |
| N-Gage (NEM-4 V 4.03, `-M ngage`, the `ngage` board, EKA1) | S60 1.x / Symbian 6.1 | home screen (kept flash: first-boot Time query in ~2 min) | framebuffer (screen chunk) | - | stand-in NOS + ISI table | the QD's model at its own addresses (docs/devices/nokia-ngage-nem4/bring-up.md) |
| 7650 (NHL-2NA, `-M nokia7650`, the `ngage` board, EKA1) | S60 1.0 / Symbian 6.1 | home screen after the first-boot time and date queries (2026-11-18); keypad and joystick; camera with a board test pattern (viewfinder, capture to JPEG) and the keypad slide (2026-11-26) | framebuffer (screen chunk, 12 bpp) | - | stand-in NOS (N-Gage replies) | docs/devices/nokia-7650-nhl2/bring-up.md |
| 7610 / 6670 (RH-51 / RH-67 V 4.20, `-M nokia7610` / `nokia6670`, the `ngage` board, EKA1) | S60 2nd FP1 / Symbian 7.0s | home screen and Menu (joystick navigation) after the first-boot time and date queries (2026-11-26) | framebuffer (screen chunk, RGB565) | silent (the 3230's DevSound replies) | stand-in NOS over ISA_IF (the 3230's); no network | the 3230's ekern 0x22000 lower; docs/devices/nokia-7610-rh51/bring-up.md |
| 6260 (RM-25 V 5.0536, `-M nokia6260`, the `ngage` board, EKA1) | S60 2nd FP1 / Symbian 7.0s | home screen and Menu after the first-boot time and date queries; keypad (its own 6x6 grid, line 5 on GPIO bit 19) and joystick (2026-11-26) | framebuffer (screen chunk, RGB565) | silent (the 3230's DevSound replies) | stand-in NOS over ISA_IF (the 3230's); no network | the 3230's ekern 0x4000 higher; docs/devices/nokia-6260-rm25/bring-up.md |
| 3230 (RM-51 V 05.07, `-M nokia3230`, the `ngage` board, EKA1) | S60 2nd FP1 / Symbian 7.0s | home screen and Menu (joystick navigation) after the first-boot time and date queries (2026-11-19); camera with a board test pattern (viewfinder, capture to JPEG, video without sound; 2026-12-24) | framebuffer (screen chunk, RGB565) | DevSound's 0xE8 protocol answered, silent | stand-in NOS over ISA_IF (the 6600's, parameterised); no network | AMD/Samsung NOR on QEMU's CFI02; docs/devices/nokia-3230-rm51/bring-up.md |
| 6630 (RM-1 V 6.03.40, `-M nokia6630`, QEMU's OMAP1510 made a 1610, EKA1) | S60 2nd FP2 / Symbian 8.0a | home screen and Menu grid after the first-boot home city, time and date queries; keypad and joystick (2026-11-19); a second boot from a kept NAND faults (open); memory card (`mmc=`) as E:, read and written (2026-12-24) | SoSSI smart panel 176x208 + the 1610 LCD DMA | the phone's own DSP program (`src/c55x`), ring tones, recorded video with sound | SSI link (xbus.ldd word protocol) to the ISI peer; no network | the first Symbian 8 / FP2 phone and the first BB5 flash file on EKA1; NAND + TOC model, no secure environment, no DRM (docs/devices/nokia-6630-rm1/bring-up.md, how-it-was-done.md) |
| 6680 (RM-36 V 5.04.40, `-M nokia6680`, the 6630's board, EKA1) | S60 2nd FP2 / Symbian 8.0a | home screen and Menu grid after the first-boot home city, time and date queries, ~8 min first boot (2026-11-26); second boot from a kept NAND not yet checked; memory card (`mmc=`) as E:, read and written (2026-12-24) | the 6630's SoSSI panel 176x208 | as the 6630, ring tones play | the 6630's SSI link and ISI table; no network | the variant ROFx was built against another core: its core references are rebased when the NAND is built (H-rm36-rofx-rebase); no secure environment, no DRM (docs/devices/nokia-6680-rm36/bring-up.md) |
| 6681 (RM-57 V 7.11.00, `-M nokia6681`, the 6680's board, EKA1, no core patches) | S60 2nd FP2 / Symbian 8.0a | home screen and Menu grid after the first-boot queries; second boot from the kept flash (2026-12-25) | as the 6680 | the phone's own DSP program; not checked | as the 6680 | docs/devices/nokia-6681-rm57/bring-up.md |
| N70 (RM-84 V 5.1003.3, `-M nokian70`, the 6630's board, OMAP1710 reported as such, EKA1) | S60 2nd FP3 / Symbian 8.1a | Active Standby home screen and Menu grid (folders open) after the first-boot city, time and date queries, ~5 min first boot; keypad and joystick (2026-11-20); second boot from a kept NAND not yet checked; memory card (`mmc=`) as E:, read and written (2026-12-24) | the 6630's SoSSI panel 176x208 | as the 6630, ring tones play | ISC (IscIsiMultiplexer) over the 6630's SSI link: configuration + channel-open control messages answered; no network | the last Symbian flavour without a phone; ISC instead of ISA_IF; 64 MB RAM bank; no secure environment, no DRM, no memory card (docs/devices/nokia-n70-rm84/bring-up.md, how-it-was-done.md) |
| N72 (RM-180 V 5.0819.4, `-M nokian72`, the 6630's board, OMAP1710, EKA1) | S60 2nd FP3 / Symbian 8.1a | Active Standby home screen and Menu grid (folders open) after the first-boot city, time and date queries, ~2 min first boot; keypad and joystick; a second boot from the kept NAND reaches the home screen (2026-11-26); memory card (`mmc=`) as E:, read and written (2026-12-24) | the N70's SoSSI panel 176x208 | as the 6630, ring tones play | the N70's ISC over the SSI link; no network | the N70 relinked: the same kernel code and drivers, the patches moved; no secure environment, no DRM (docs/devices/nokia-n72-rm180/bring-up.md) |
| N90 (RM-42 V 5.0607.7, `-M nokian90`, the 6630's board, OMAP1710, EKA1) | S60 2nd FP3 / Symbian 8.1a | Active Standby home screen and Menu grid after the first-boot city, time and date queries (2026-11-26); the N70's keys; second boot from a kept NAND not yet checked; memory card (`mmc=`) as E:, read and written (2026-12-24) | 352x416 behind a display controller on SoSSI (RGB565 units / 24-bit unit pairs); cover panel on SPI driven, not shown | as the 6630, ring tones play | the N70's ISC over the SSI link; no network | the OMAP1710 SPI (panel ID, DCS set-up, the cover's frame by DMA); no secure environment, no DRM (docs/devices/nokia-n90-rm42/bring-up.md) |
| E60 (RM-49 V 3.0633.09.04, `-M nokiae60`, the E61i's board; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot queries; second boot from the kept flash (2026-12-24) | 352x416 behind a controller on SoSSI, as the N90 | as the E61i; not checked | as the E61i | no infrared, Bluetooth, memory card (docs/devices/nokia-e60-rm49/bring-up.md) |
| N80 (RM-92 V 5.0719.0.2, `-M nokian80`, the E61i's board; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot queries; second boot from the kept flash (2026-12-25) | 352x416 behind a controller on SoSSI, as the N90 | as the E61i; not checked | as the E61i | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-n80-rm92/bring-up.md) |
| N92 (RM-100 V 5.0748.2.0.4, `-M nokian92`, the E61i's board; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot queries; second boot from the kept flash (2026-12-25) | 240x320 behind a controller on SoSSI; 128x36 cover display | as the E61i; not checked | as the E61i | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-n92-rm100/bring-up.md) |
| N73 Music Edition (RM-133 V 4.0839.42.2.1, `-M nokian73`, the E61i's board; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot queries; second boot from the kept flash (2026-12-25) | 240x320 DCS panel on SoSSI | as the E61i; not checked | as the E61i | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-n73-rm133/bring-up.md) |
| N75 (RM-128 V 20.1.172, `-M nokian75`, the E61i's board; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline), Menu and applications after the first-boot queries; second boot from the kept flash (2026-12-25) | two DCS panels on SoSSI: 240x320 and the 128x160 cover | as the E61i; not checked | as the E61i | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-n75-rm128/bring-up.md) |
| N71 (RM-67 V 4.0642.1.05, `-M nokian71`, the E61i's board; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot queries; second boot from the kept flash (2026-12-25) | 240x320 DCS panel on SoSSI; 98x70 cover display | as the E61i; not checked | as the E61i | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-n71-rm67/bring-up.md) |
| N91 8GB (RM-43 V 3.10.023, `-M nokian91`, the E61i's board; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot queries; second boot from the kept flash (2026-12-25) | 176x208 DCS panel on SoSSI, as the 6630; 8 GB hard disk (E:) | as the E61i; not checked | as the E61i | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-n91-rm43/bring-up.md) |
| E70 (RM-10 V 3.0633.09.04, `-M nokiae70`, the E61i's board; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot queries; second boot from the kept flash (2026-12-25) | 352x416 behind a controller on SoSSI, as the N90 and E60; fold-out keyboard | as the E61i; not checked | as the E61i | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-e70-rm10/bring-up.md) |
| E61 (RM-89 V 3.0633.09.04, `-M nokiae61`, the E61i's board; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot queries; second boot from the kept flash (2026-12-25) | 320x240 DCS panel on SoSSI; QWERTY | as the E61i; not checked | as the E61i | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-e61-rm89/own-kernel-board.md) |
| E65 (RM-208 V 4.0633.74.00, `-M nokiae65`, the E61i's board; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot queries; second boot from the kept flash (2026-12-25) | 240x320 DCS panel on SoSSI | as the E61i; not checked | as the E61i | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-e65-rm208/bring-up.md) |
| N77 (RM-194 V 3.0820.21.0.1, `-M nokian77`, the E61i's board; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot queries; second boot from the kept flash (2026-12-25) | 240x320 behind the N92's controller | as the E61i; not checked | as the E61i | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-n77-rm194/bring-up.md) |
| E61i (RM-227 V 03.06, `-M nokiae61i`, the N70's board, OMAP1710; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot city, time and date queries; QWERTY; second boot from the kept flash (2026-12-24) | 320x240 DCS panel on SoSSI | the phone's own DSP program (`src/c55x`); sound not checked | the N70's ISC over the SSI link, no SIM, no network; Wi-Fi chip starts, no radio | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-e61i-rm227/bring-up.md) |
| 5500 Sport (RM-86 V 04.60, `-M nokia5500`, its own board, Nokia RAPGSM; Nokia's own **EKA2** kernel, flash unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot city, time and date queries; keypad; second boot from the kept flash (2026-12-24) | 208x208 DCS panel | silent (DSP stand-in) | the phone's own modem software runs (partner OS on the same CPU); no SIM, no network | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-5500-rm86/bring-up.md) |
| E50 (RM-170 V 07.36, `-M nokiae50`, the 5500's board; Nokia's own **EKA2** kernel, flash unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot city, time and date queries; keypad; second boot from the kept flash (2026-12-24) | 240x320 DCS panel | silent (DSP stand-in) | the phone's own modem software runs (partner OS on the same CPU); no SIM, no network | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-e50-rm170/bring-up.md) |
| 3250 (RM-38 V 04.60, `-M nokia3250`, the 5500's board; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot queries; second boot from the kept flash (2026-12-25) | 176x208, older serial port | silent (DSP stand-in) | as the 5500 | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-3250-rm38/bring-up.md) |
| E62 (RM-88 V 18.06.17, `-M nokiae62`, the 5500's board; Nokia's own **EKA2** kernel, firmware unmodified) | S60 3rd / Symbian 9.1 | Home screen (Offline) and Menu grid after the first-boot queries; second boot from the kept flash (2026-12-25) | 320x240 DCS panel; QWERTY | silent (DSP stand-in) | as the 5500 | no camera, infrared, Bluetooth, memory card (docs/devices/nokia-e62-rm88/bring-up.md) |
| 9210 Communicator (RAE-3 V 4.13, `-M nokia9210`, its own board modelled from its code, EKA1) | Series 80 1st / Symbian 6.0 | the S80 Desk after the first-boot wizard (Home city, Time and date, My contact card); Telephone, Messaging, Internet open; QWERTY, command buttons, application keys; second boot from the kept C: straight to the Desk (2026-11-20) | the 640x200 inner screen, EColor4K frame buffer in RAM | silent | the GSM stack (cmt.ext) runs on the Symbian CPU against a DSP boot stand-in; no SIM, no network | the first Symbian (6.0) phone; C: on an AT45-class DataFlash with DMA; no memory card (door open) (docs/devices/nokia-9210-rae3/bring-up.md, how-it-was-done.md) |
| 6600 (NHL-10, `-M nokia6600`, the `ngage` board, EKA1) | S60 2nd / Symbian 7.0s | home screen after the first-boot time and date queries (2026-11-18); keypad and joystick; camera with a board test pattern (viewfinder, capture to JPEG) and the keypad slide (2026-11-26) | framebuffer (screen chunk, RGB565) | - | stand-in NOS over ISA_IF; SIM ready, no network | docs/devices/nokia-6600-nhl10/bring-up.md |
| 9500 Communicator (RA-2, `-M nokia9500`, QEMU's OMAP1510, EKA1) | S80 2nd / Symbian 7.0s | both screens: the cover idle screen (wallpaper, clock, indicators) and the inner 640x200 S80 UI; lock code, first-start wizard (language, time/date, contact card), Desk running (2026-11-18); camera on the cover with a board test pattern (viewfinder, capture to JPEG, video without sound) (2026-12-24) | OMAP LCD controller (inner, console 0) + the cover panel on Microwire (console 1) | the phone's own DSP program (`src/c55x`), sound plays, no microphone | XBUS link to a modem peer, ISI table (SIM, lock code, language list) | the lid is a real switch on the keyboard controller (I2C); QWERTY, command buttons and cover keypad (docs/devices/nokia-9500-ra2/bring-up.md) |
| 7710 (RM-12 V4.10.0, `-M nokia7710`, the 9500's OMAP1510 board, EKA1) | Series 90 / Symbian 7.0s | the S90 Desk after the first-boot touch calibration and Setup wizard (2026-11-18); touch (mouse = pen) and the 5-way and hardware keys | OMAP LCD controller, 640x320 | as the 9500, ring tone plays | XBUS link, ISI table seeded from the 9500's; no network | the only S90 phone; the 9500's board with a per-phone description; C: kept per phone (`flash=`); camera (test pattern): photos and video (docs/devices/nokia-7710-rm12/bring-up.md, how-it-was-done.md) |
| P800 (SE-P800 R2D02, `-M p800`, the P910i's board, EKA1) | UIQ 2.0 / Symbian 7.0 | the UIQ home screen (Applications launcher) after the set up wizard and the start-up Power menu; settings kept across boots (2026-11-19) | the P910i's video RAM path, 12-bit RGB444 | silent | the P910i's OSE peer with the P800's reply numbers | the first UIQ phone; same SoC as the P910i, NOR + LFFS instead of DiskOnChip (docs/devices/se-p800/bring-up.md, how-it-was-done.md) |
| P900 (SE-P900 R5B02, `-M p900`, the P910i's board, EKA1) | UIQ 2.1 / Symbian 7.0 | the UIQ home screen (Applications launcher) after the Language dialog, set up wizard and the start-up Power menu; C: kept across boots (2026-11-27) | the P910i's video RAM path, RGB565; the P800's late DMA completion | silent | the P910i's OSE peer and reply table | the P910i's DiskOnChip with the stand-in at the P900's addresses, 16 MB RAM (docs/devices/se-p900/bring-up.md) |
| P910i (SE-P910i R5B01, `-M p910i`, its own PNX4000 board, EKA1) | UIQ 2.1 / Symbian 7.0 | the UIQ home screen (Applications launcher) after the Language dialog, set up wizard (calibration, flip keyboard, location, time) and the start-up Power menu (2026-11-18) | the video RAM (208x320 RGB565) behind the panel chip and LCD FIFO | silent (I2C codec writes complete, no PCM) | OSE peer on the GSM link with a reply table: StartSignal, SIM present (empty SIM files), emergency numbers, battery 100 %; no network | first non-Nokia EKA1 phone and first board without a datasheet; touch and keypad panels, jog dial, flip as GPIO pins; "Disk corrupt D:" (Memory Stick) at each boot (docs/devices/se-p910i/bring-up.md, how-it-was-done.md) |

Values from `models/<id>/device.toml` unless noted ([bring-up] = the device's notes under
`docs/devices/<id>/`, [roms] = directory names under `roms/`). "-" = not known or not applicable.

### 2.1 Identity and platform

| Model | Type | Profile id | Platform | OS | Personality | CPU / SoC | Memory model, kernel build | RAM |
|---|---|---|---|---|---|---|---|---|
| N73 | RM-132 | nokia-n73-rm132 | S60 3rd | 9.1 | sym91 | ARM926EJ-S / TI OMAP1710 | moving, unpaged, `syborgmv` | 64 MB [unverified] |
| N95 8GB | RM-320 | nokia-n95-8gb-rm320 | S60 3rd FP1 | 9.2 | sym92 | ARM1136 r0p2 / TI OMAP2420 | multiple, demand-paged core flattened, `syborg` | 128 MB (board 168 MB) |
| N95 8GB (China) | RM-321 | nokia-n95-8gb-rm321 | S60 3rd FP1 | 9.2 | sym92 | as RM-320 | as RM-320 | 128 MB |
| 5730 XpressMusic | RM-465 | nokia-5730-rm465 | S60 3rd FP2 | 9.3 | sym92 (9.3 = 9.2 tables) | ARM1136 / RAPIDO (RAP3NAND) | multiple, paged, `syborg` | 128 MB (board 172 MB) |
| N79 | RM-348 | nokia-n79-rm348 | S60 3rd FP2 | 9.3 | sym92 | ARM1136 / RAPIDO | multiple, paged, `syborg` | 128 MB |
| 5800 XpressMusic | RM-356 | nokia-5800-rm356 | S60 5th | 9.4 | sym94 | ARM1136 / RAPIDO | multiple, paged, `syborg` | 128 MB |
| C6-00 | RM-612 | nokia-c6-00-rm612 | S60 5th | 9.4 | sym94 | ARM1136 / RAPIDO | multiple, paged, `syborg` | 128 MB |
| N8 | RM-596 | nokia-n8-rm596 | Symbian^3 PR1.0 | ^3 | symbian3 (our numbering + MutexWait92) | ARM1176 (ARMv6K) / RAPIDO + Broadcom BCM2727 | flexible, paged, `syborgfx` (profile key `memory_model` still says "multiple": see 4.3) | 256 MB (board 172 MB) |
| N8 (013.016 Russia) | RM-596 | nokia-n8-rm596-v13 | Symbian^3 PR1.1 | ^3 | symbian3 | as above | as above | 256 MB |

### 2.2 Display, input, graphics

| Profile id | Display (UI size, native panel) | Input | Graphics path in the emulator | Audio path |
|---|---|---|---|---|
| nokia-n73-rm132 | 240x320, portrait | ITU-T keypad | `gl.impl = none` (no GPU) | OMAP DSP bridge stand-in (H-dspbridge) |
| nokia-n95-8gb-rm320 | 240x320 UI on a native-landscape panel (wsini rotation 270, H-lcd-native-landscape) | keypad, dual slide (media keys), landscape switch | PowerVR MBX GLES 1.1 replaced: `gl.impl = sygl`, 175 entry-point patches on the ROM's `libgles_cm.dll`, syborg-gl device, host GPU backend (`--gl soft` fallback) | OMAP DSP bridge stand-in, syborg-audio (PCM/tones/MP3/AAC) |
| nokia-n95-8gb-rm321 | as RM-320 | as RM-320 | as RM-320 (patch addresses to be regenerated) | as RM-320 |
| nokia-5730-rm465 | 240x320, portrait; 320x240 on the slide states | keypad + QWERTY slide | none | RAPIDO aamdaif stand-in, silent |
| nokia-n79-rm348 | 240x320, portrait | keypad + NaviScroll ring (no stand-in) | none | RAPIDO, silent |
| nokia-5800-rm356 | 360x640 UI on a native-landscape panel (rotation 270) | resistive single touch (`exyin` stand-in on the Syborg pointer, `rotate = 270`), few keys | none | RAPIDO, silent; start-up tone patched out (H-startuptone-none) |
| nokia-c6-00-rm612 | 360x640 UI on a native-landscape panel (rotation 270) | resistive single touch (`exyin`, `rotate = 270`), slide-out QWERTY (not mapped yet) | none | RAPIDO, as the 5800 |
| nokia-n8-rm596 (+v13) | 360x640, portrait panel, Color16MAP | capacitive multitouch (Synaptics behind exyin; single touch in the stand-in), 3 keys | VideoCore replaced: our libEGL/libOpenVG (H-khr) + gcebe composition (H-gcebe), frames composed and presented on the host GPU (`[gl.host]`: msaa 8, compose host); `gl.impl = none` (no sygl patches) | RAPIDO ring model (virtual DSP clock), silent; tone patched out |

### 2.2a Hosted EKA2 (the kernel as a Linux process; `docs/hosted-eka2/`)

| Profile id | Hosted state (2026-11-28) | How to run | Open |
|---|---|---|---|
| nokia-n95-8gb-rm320 | home screen, keypad, screensaver (panel rotation, partial mode, VSYNC); start-up as fast as on the QEMU board | `tools/hosted/phone.py` | GL apps (the host GL server works, not wired by default); sound |
| nokia-808-rm807 | home screen with its widgets, multitouch, keys, apps, sound; composition and GLES on the host GPU (no-wait draws, H-gl-guest-arrays); settings persist; NFC chip stand-in (Bounce Boing Battle); re3 (GTA III) 30-60 fps on the Pixel 3a; the big-clock screensaver as a lit band on OLED hosts (H-idle-band); seed past the first-boot wizard | PC: `tools/hosted/phone.py --rom nokia-808-rm807 --gl`; a phone: `docs/symbian-on-your-linux-phone.md` | N8 Delight hosted start-up stall (parked); fault 630 under heavy XTRACE |
| others | not tried hosted | - | - |

On a real device (Pixel 3a, postmarketOS; the 808 boots into Symbian as the phone's system, KMS on its panel):
`docs/symbian-on-your-linux-phone.md` [verified on the Pixel 3a only].

### 2.2b EKA1 phones (their own kernel, `src/qemu-ngage/`, `eka1/`)

Symbian 6.1-7.0s phones run on the EKA1 kernel, which our EKA2 kernel cannot stand in for (docs/uiq.md). They
run their own, unmodified kernel on a QEMU board per SoC, outside the device model (no `models/` profile, no
sydb): `eka1/tools/ngage_phone.py --model M` is the window, `eka1/tools/ngage_sess.py` the debugger, and
`tests/ngage-boot-check.py` checks the shared board code.

| Phone | Board | Storage | Modem side | Display | State (2026-11-18) |
|---|---|---|---|---|---|
| N-Gage QD (RH-29) | `ngageqd` (the `ngage` board, DCT4 UPP: interrupt controller, timers, CBUS/UEM, MMC + DMA, Bluetooth LPRF) | NOR flash, kept per phone | NOS stand-in + ISI table | screen chunk | home screen, games from a card |
| N-Gage (NEM-4) | `ngage` (the QD's model at the NEM-4's addresses, three flash chips) | NOR flash, kept per phone | NOS stand-in + ISI table | screen chunk | home screen (docs/devices/nokia-ngage-nem4/bring-up.md) |
| 7650 (NHL-2NA) | `nokia7650` (ngage variant) | NOR | NOS stand-in (N-Gage replies) | screen chunk 12 bpp | home screen, keypad, camera (test pattern) |
| 3230 (RM-51) | `nokia3230` (ngage variant) | NOR (AMD command set, CFI02) | NOS stand-in over ISA_IF | screen chunk RGB565 | home screen, Menu, camera (test pattern) |
| 7610 (RH-51) / 6670 (RH-67) | `nokia7610` / `nokia6670` (ngage variant) | NOR (AMD command set, CFI02) | NOS stand-in over ISA_IF | screen chunk RGB565 | home screen, Menu |
| 6260 (RM-25) | `nokia6260` (ngage variant) | NOR (AMD command set, CFI02) | NOS stand-in over ISA_IF | screen chunk RGB565 | home screen, Menu |
| 6630 (RM-1) | `nokia6630` (QEMU OMAP310/1510 + 1610 patches 0021-0027, `nokia6630_soc.c`) | NAND (controller + Samsung chip model, TOC, ROFS/ROFx on NAND) | SSI peer + ISI table | SoSSI panel + LCD DMA | home screen, Menu |
| 6680 (RM-36) | `nokia6680` (the 6630's board) | NAND as the 6630 (ROFx rebased onto the core) | SSI peer + ISI table | SoSSI panel + LCD DMA | home screen, Menu |
| 6681 (RM-57) | `nokia6681` (the 6680's board) | as the 6680 | SSI peer + ISI table | SoSSI panel + LCD DMA | home screen, Menu, second boot |
| N70 (RM-84) | `nokian70` (the 6630's board, OMAP1710 IDs, 128 MB) | NAND as the 6630 (C: at 0x2600000) | ISC over the SSI peer + ISI table | SoSSI panel + LCD DMA | home screen, Menu |
| N72 (RM-180) | `nokian72` (the N70's settings, 128 MB) | NAND as the N70 | ISC over the SSI peer + ISI table | SoSSI panel + LCD DMA | home screen, Menu, second boot |
| N90 (RM-42) | `nokian90` (the 6630's board, OMAP1710 IDs + SPI, 128 MB) | NAND as the N70 | ISC over the SSI peer + ISI table | 352x416 controller on SoSSI + LCD DMA; cover on SPI | home screen, Menu |
| E60 (RM-49) | `nokiae60` (the E61i's board) | NAND with large pages, Samsung XSR | ISC over the SSI peer + ISI table | 352x416 SoSSI controller + LCD DMA | home screen, Menu, second boot |
| N80 (RM-92) | `nokian80` (the E61i's board) | NAND with small pages, Samsung XSR | ISC over the SSI peer + ISI table | 352x416 on SoSSI + LCD DMA | home screen, Menu, second boot |
| N92 (RM-100) | `nokian92` (the E61i's board) | NAND with small pages, Samsung XSR | ISC over the SSI peer + ISI table | 240x320 on SoSSI + LCD DMA | home screen, Menu, second boot |
| N73 Music Edition (RM-133) | `nokian73` (the E61i's board) | NAND with small pages, Samsung XSR | ISC over the SSI peer + ISI table | 240x320 on SoSSI + LCD DMA | home screen, Menu, second boot |
| N75 (RM-128) | `nokian75` (the E61i's board) | NAND with small pages, Samsung XSR | ISC over the SSI peer + ISI table | 240x320 and 128x160 cover, both on SoSSI + LCD DMA | home screen, Menu, second boot |
| N71 (RM-67) | `nokian71` (the E61i's board) | NAND with small pages, Samsung XSR | ISC over the SSI peer + ISI table | 240x320 on SoSSI + LCD DMA | home screen, Menu, second boot |
| N91 8GB (RM-43) | `nokian91` (the E61i's board) | NAND with small pages, Samsung XSR | ISC over the SSI peer + ISI table | 176x208 on SoSSI + LCD DMA | home screen, Menu, second boot |
| E70 (RM-10) | `nokiae70` (the E61i's board) | NAND with large pages, Samsung XSR | ISC over the SSI peer + ISI table | 352x416 on SoSSI + LCD DMA | home screen, Menu, second boot |
| E61 (RM-89) | `nokiae61` (the E61i's board) | NAND with large pages, Samsung XSR | ISC over the SSI peer + ISI table | 320x240 on SoSSI + LCD DMA | home screen, Menu, second boot |
| E65 (RM-208) | `nokiae65` (the E61i's board) | NAND with small pages, Samsung XSR | ISC over the SSI peer + ISI table | 240x320 on SoSSI + LCD DMA | home screen, Menu, second boot |
| N77 (RM-194) | `nokian77` (the E61i's board) | NAND with small pages, Samsung XSR | ISC over the SSI peer + ISI table | 240x320 on SoSSI + LCD DMA | home screen, Menu, second boot |
| E61i (RM-227) | `nokiae61i` (the N70's board, OMAP1710, 64 MB) | NAND, Samsung XSR (BML / STL) | ISC over the SSI peer + ISI table | 320x240 SoSSI panel + LCD DMA | home screen, Menu, second boot |
| 5500 (RM-86) | `nokia5500` (RAPGSM, modelled from code, 64 MB) | two NOR chips, one image file | none: ISASW runs on the same CPU; DSP stand-in over MDI | 208x208 DCS panel, DMA | home screen, Menu |
| E50 (RM-170) | `nokiae50` (the 5500's board) | NOR + MuxOneNAND (Samsung XSR), one image file | as the 5500 | 240x320 DCS panel, DMA | home screen, Menu, second boot |
| 3250 (RM-38) | `nokia3250` (the 5500's board) | two NOR chips, one image file | as the 5500 | 176x208, older serial port, DMA | home screen, Menu, second boot |
| E62 (RM-88) | `nokiae62` (the 5500's board) | NOR + MuxOneNAND (Samsung XSR), one image file | as the 5500 | 320x240 DCS panel, DMA; keyboard on I2C | home screen, Menu, second boot |
| 9210 (RAE-3) | `nokia9210` (TI925T + a Nokia ASIC modelled from its code: two interrupt controllers, timers, CTSI, DMA, DataFlash controller, LCD, keyboard matrix) | Intel NOR (ROM, cellular PMM) + DataFlash C:, kept | GSM stack runs in-kernel (cmt.ext), DSP boot stand-in | 640x200 frame buffer | Desk, apps |
| 6600 (NHL-10) | `nokia6600` (ngage variant) | NOR | NOS stand-in over ISA_IF | screen chunk RGB565 | home screen, keypad; "boots, not much more" |
| 9500 (RA-2) | `nokia9500` (QEMU OMAP310/1510 + patches 0003-0017) | DiskOnChip: TrueFFS API stand-in | XBUS peer + ISI table | inner LCD + cover panel (two consoles) | both screens, wizard, Desk |
| 7710 (RM-12) | `nokia7710` (the 9500's board + patch 0019) | DiskOnChip: the 9500's TrueFFS API stand-in; C: kept | XBUS peer + ISI table | OMAP LCD 640x320 | S90 Desk, touch, keys |
| P800 (R2D02) | `p800` (the P910i's board) | NOR with LFFS: our StrataFlash model under the phone's medint.pdd | OSE peer + reply table | video RAM, RGB444 | UIQ home screen |
| P900 (R5B02) | `p900` (the P910i's board) | DiskOnChip: the P910i's TrueFFS dispatcher stand-in; C: kept | OSE peer + reply table | video RAM, RGB565 | UIQ home screen |
| P910i (R5B01) | `p910i` (PNX4000 from the phone's code) | DiskOnChip: TrueFFS dispatcher stand-in; NOR (Z:, ROLF A:) | OSE peer + reply table | video RAM | UIQ home screen |
| 6708 (BenQ KONB2A133014, UIQ 2.1) | `nokia6708` (the 6630's OMAP1610 path, `nokia6708.c`) | Intel NOR: core at 1 MB, LFFS C: at CS1 under the phone's medlffs.pdd; kept | board peer on UART1: AT + 07.10 advanced-option mux (`nokia6708_modem.c`), modem CPU power modelled | OMAP LCD controller 208x320 (patch 0046) | home screen (Phone application), all keys (dialer, launcher, Calendar, Contacts, Power menu), touch screen (TSC2301), I2C master modelled (2026-12-14, docs/devices/nokia-6708/bring-up.md) |
| Motorola A920 / A925 (21.58.01, UIQ 2.0) and A1000 (54.08.00, UIQ 2.1) | `motoa925` / `motoa1000` (QEMU's OMAP1510, one board, `moto_paragon*.c`) | NOR: the phone's own flash file (C: kept) | BP stand-in over OHCI USB: 27.010 mux, binary IPC + AT tables (`moto_paragon_bp.c`); DSP start-up stand-in | OMAP LCD controller 208x320 | touch; the first-boot wizard, then the home screen on both; all keys, A1000 slide lock on F9 (2026-12-22, docs/devices/moto-a925/bring-up.md) |
| Nokia 770 (SU-18, Maemo Linux: OS 2006 3.2006.49-2, OS 2005 3.2005.51-13) | `nokia770` (the 6630's OMAP16xx path, `nokia770*.c`) | NAND image from the flash file; kept | none; WLAN and Bluetooth not modelled | Epson HWA742 800x480 | home screen on both versions, touch screen, keys, sound, video (OS 2005), memory card, reboot and power off (2026-12-20, docs/devices/nokia-770/bring-up.md) |
| Nokia N800 (RX-34, Maemo Linux: 2.2006.51-6, 4.2007.38-2, DIABLO 5.2008.43-7) | `nokian800` (OMAP2420, QEMU's former n800 brought forward, `nokian800*.c`) | OneNAND image from the flash file; kept | none; WLAN and Bluetooth not modelled | Epson S1D13745 800x480 | 2006 and 2008: home screen, touch screen, keys, sound (MP3 tried on 2008), power off; memory cards tried on 2008; 2007 not run by us (2026-12-20, docs/devices/nokia-n800/bring-up.md) |
| Nokia N810 (RX-44, Maemo Linux: 1.2007.42-18, DIABLO 5.2008.43-7) | `nokian810` (the N800's board, `nokian800*.c`) | OneNAND image from the flash file; kept | none; WLAN, Bluetooth and GPS not modelled | Epson S1D13745 800x480 | both: home screen, touch screen, keyboard, slide, lock switch, sound, memory cards, power off (2026-12-20, docs/devices/nokia-n810/bring-up.md) |

Method notes for the next one: docs/eka1-ngage.md (tools), docs/devices/se-p910i/how-it-was-done.md (a board
without a datasheet, the OSE protocol, traps).

### 2.3 Firmware, level, boot time, status

| Profile id | Firmware held [roms] | Tested | Level (`[status]`) | Boot to idle | Key hacks / stand-ins | Open / next |
|---|---|---|---|---|---|---|
| nokia-n73-rm132 | 3.0717.1.4.1 (RM-132); 4.0839.42.2.1 (RM-133 N73 ME: nokia-n73-rm133, L1, English) | 3.0717.1.4.1 | L1: home screen, menu, Calendar | ~48 s first boot after the city/time/date queries  | moving-model ARM926 kernel (`syborgmv`, kernelhwsrv patch 0011, qemu-modern 0003 cache type), sym91 personality, SOS*CORE deflate reader, `iscdriver`+`ssi`+`xbus` modem link, `ehwa`/`ehwaomap` DSP, H-lightdrv | seeded drives for the smoke test; FaxModem.exe KERN-EXEC 3; RES_94 and PN_PHONE_INFO 0x15 unanswered. Rule: first + last -> obtain the launch firmware (2.06xx/3.06xx [unverified]) or treat 3.0717 as "first" and boot the N73 ME 4.0839 as "last" |
| nokia-n95-8gb-rm320 | 35.0.001 | 35.0.001 | L5-gl: idle, UI usable, telephony offline, GL on host; audio partial; no connectivity | ~26 s to Active Standby (first boot asks region/date/time) | H-cpu-arm1136, H-ram-168, TimerAt92 shim, H-dspbridge, H-dvfs, H-gles-* (blob, trampolines, present, window-fixed, identity, host), H-lcd-native-landscape, H-keysound-nommf, H-startuptone-nommf, H-secenv-cert, H-splash-behind, H-mednvmem2, H-light | keyguard emergency-number check (CALL 0x28), game audio rate, Carousel landscape under strict EGL, camera, slide/accelerometer stand-ins, networking. Rule: first + last -> the launch firmware (10.0.021 [unverified]) is missing; 35.0.001 is the last or second-to-last (35.0.002 [unverified]) |
| nokia-n95-8gb-rm321 | none | - | L0-none | - | inherits RM-320; needs regenerated code/GL patches | obtain RM-321 flash files; optional (variant rule) |
| nokia-5730-rm465 | 101.48.128 | 101.48.128 | L1: home screen and menu | 20.3 s seeded  | `nokiaiscdriver`+`sisadriver` modem link, `aamdaifdriver`, SEC_STATE/SIM_IND/lock-info replies, three start-up waits in a row | sydb agent on 9.3 start-up (sysstart/SSM list), audio, apps not tried. Rule: first + last -> 101.48.128 may be the only public version (200.12.87 [unverified]) |
| nokia-n79-rm348 | 10.046, 11.049, 30.019 | 30.019 | L1: home screen and menu | 15.3 s seeded  | 5730 profile copied; SEC_STATE_RESP length (3 bytes); keypad matrix from keypad_exp.dll; NaviScroll declared missing | boot 10.046 (first) to complete first + last; sydb agent; audio; apps |
| nokia-5800-rm356 | 11.0.008, 20.0.012, 31.0.101 | 31.0.101 | L1: home screen, menu, touch | 8.6-9 s seeded  | sym94 personality (S45 inserted, SEE..SF2), `exyin` digitiser stand-in (10 ms sampling, rotate 270), H-startuptone-none ROFS2 CenRep patch, 1 MB MDAIF buffer, F3 0x34 "all taken" | touch latency in the dialler, home-screen shortcut row, flicker in `sydb phone`, proximity sensor, sydb agent on 9.4, audio. Rule: first + last -> boot 11.0.008; the last public version (60.0.003 [unverified]) is not held |
| nokia-c6-00-rm612 | 42.0.004 | 42.0.004 | L1: home screen, menu, touch, agent (2026-11-29) | 18.3 s seeded | profile = the 5800's (same personality, drives, display); MEDMMC instead of MEDSD | QWERTY keymap, power menu, `sydb ui` killed startup.exe during the first-boot region list (models/nokia-c6-00-rm612/README.md) |
| nokia-n8-rm596 | 011.012 (Europe), 013.016 (Russia), 111.040.1511 (Belle Refresh, no profile yet) | 011.012 | L1 (2026-11-08): home screen, first-boot wizard, clock and Photos open, some apps hang | start-up done at ~23-30 s | `syborgfx` kernel (flexible + ARM1176), `isaaccessldd` modem link, H-khr, H-gcebe, surfacemanagerdriver, usbaudiodriver, RAPIDO ring with virtual DSP clock, H-fmradio-nosession, H-haptics-fail, H-bt-ondemand, H-startuptone-none, RI patches 0005/0006, kernel without alignment checking | haptics 1C 9E, FeedbackPlayerThread -33, radioadaptationserver, 09 13 SIM; audio to host. Next ROMs: Anna 022.014/025.007 (obtain), Belle 111.030 (obtain) and the held Belle Refresh 111.040.1511 |
| nokia-n8-rm596-v13 | 013.016 | 013.016 | as above (L0-pending stale) | start-up done at 23.2 s | only addresses changed (EDISP user window, fmradioaudiocontrol -0x4390, gcebe imports) | same as 011.012 |

Firmware held without a profile (`roms/`): E52 RM-469 022.009, E72 RM-530 091.003, E5-00 RM-632
101.003, 701 RM-774 113.010.1506, N8 111.040.1511, N73 ME RM-133 4.0839.42.2.1. These are the
cheapest next steps in section 3.

### 2.4 Axis coverage today

| Axis | Covered | Not covered |
|---|---|---|
| Platform release | 3rd (9.1), FP1 (9.2), FP2 (9.3), 5th (9.4), ^3 PR1.0, ^3 PR1.1, Anna, Belle Refresh, Belle FP2; UIQ 3.0 (P1i, P990i); EKA1: S60 1.x / 6.1 (N-Gage QD, 7650), S60 2nd / 7.0s (6600), S80 2nd / 7.0s (9500), UIQ 2.1 / 7.0 (P910i, P900), UIQ 2.0 / 7.0 (P800), S80 1st / 6.0 (9210), S60 2nd FP1 / 7.0s (3230), FP2 / 8.0a (6630), FP3 / 8.1a (N70), S90 / 7.0s (7710) | ^3 PR1.2, Belle, Belle FP1; UIQ 3.1/3.3; EKA1: none (Symbian 6.0 = S80 1st since the 9210, 2026-11-20) |
| Memory model | moving, multiple, flexible | - |
| CPU | ARM926, ARM1136, ARM1176 | Cortex-A8 (non-Nokia S60 only; optional) |
| SoC family | OMAP1710, OMAP2420, RAPIDO, RAPIDO + BCM2727, BCM2763 (701, 808), PNX4008 (P1i/P990i, our kernel); EKA1 boards: DCT4 UPP (N-Gage QD, 7650, 6600), OMAP1510 (9500, 7710, QEMU's model), OMAP1610 (6630) and OMAP1710 (N70) on QEMU's 1510 + patches, PNX4000 (P910i, modelled from its code) | [unverified] Freescale (E71/6120c class) |
| Display | 240x320 portrait, 360x640 portrait panel, 360x640 on a landscape panel | 320x240 native landscape, 352x416, 640x360 native landscape with QWERTY, 640x480, dual screen |
| Input | keypad, keypad + QWERTY slide, resistive touch, capacitive touch | QWERTY bar, optical navi key, NaviScroll (declared, no stand-in), touch + QWERTY, 5th-edition capacitive (X6) |
| Graphics | software, PowerVR MBX via sygl, VideoCore via khr/gcebe (incl. BCM2763 and Belle's Qt/QML home screen) | - |
| Modem protocol | BB5 ISI over ISC (every Nokia S60 3rd+), OPA over CAIF (fake CCPU: P1i, P990i), ISI over XBUS (9500), ISI behind a NOS stand-in (DCT4: N-Gage QD, 7650, 6600), Ericsson OSE signals (P910i) | real network anywhere (all modems are tables) |
| Audio | OMAP DSP bridge (plays, MP3/AAC decoded on the host), RAPIDO ring on the host (N8, 701, 808) | RAPIDO stream formats of the 9.3/9.4 phones (5730, N79, 5800, N97: silent until measured and declared) |
| RAM | 64 (N73), 128, 256, 512 (701, 808) | - |

### 2.5 Per-phone and feature notes (the README's status text until 2026-11-22)

The README now has a one-table summary; its former per-phone and feature paragraphs are kept here as written.

Tested device (the reference) and the phones that work today (2026-11-18; details per phone in
`docs/device-matrix.md` section 2.0):

- **Nokia N95 8GB** (RM-320, Symbian 9.2, S60 3rd Edition FP1): start-up, home screen, menus,
  built-in and installed applications, OpenGL ES on the host GPU, sound (start-up jingle, WAV, AAC,
  MP3, key tones), a virtual SIM with SMS.
- **Nokia N8** (RM-596): Symbian^3 011.012 and 013.016, Anna 025.007, Belle Refresh 111.040.1511
  (stock and the Delight and Reborn custom firmwares): home screen, applications, OpenVG/EGL/GLES and
  composition on the host GPU, sound, a virtual SIM with 3G registration, mobile data (the browser
  loads pages through the host network) and an operator settings SMS.
- **Nokia 701** (RM-774) and **Nokia 808 PureView** (RM-807), Belle FP2: as the N8 (SIM through
  the UICC protocol, mobile data, settings SMS, sound).
- Nokia N73 (RM-132, 9.1), 5730 XpressMusic (RM-465, 9.3), N79 (RM-348, 9.3) and 5800 XpressMusic
  (RM-356, 9.4, touch): home screen and menu; first bring-up steps, mainly to exercise the kernel
  compatibility layer.
- Nokia E90 Communicator (RA-6, 9.2): home screen on the inner display (800x352); closing the lid switches to
  the cover display (240x320, its own panel in QEMU). GLES on the host GPU.
- Nokia 6720 classic (RM-424, 9.3), E61 (RM-89, 9.1) and E6-00 (RM-609, Belle Refresh, 640x480 touch + QWERTY):
  home screen after the first-boot queries.
- Profile drafts that reach the first-boot wizard or less: E52, E72, E5-00, N86, N97, N81 8GB,
  E71 (`models/registry.toml`).
- **EKA1 phones (Symbian 6.1-7.0s).** These run their own, unmodified kernel on a QEMU board per chip
  (`src/qemu-ngage/`, tools in `eka1/tools/`; one command each: `python3 eka1/tools/ngage_phone.py --model M`;
  overview in `docs/device-matrix.md` 2.2b):
  - **N-Gage QD** (RH-29, Symbian 6.1, `--model ngageqd`): home screen, menu, games from a memory card image as E:
    (`eka1/tools/ngage_card.py`): Snakes plays, Crash Nitro Kart races (`docs/eka1-ngage.md`).
  - **N-Gage** (NEM-4 V 4.03, the first N-Gage, `--model ngage`): home screen
    (`docs/devices/nokia-ngage-nem4/bring-up.md`).
  - **Nokia 7650** (NHL-2NA, Symbian 6.1, the first S60 phone, `--model nokia7650`) and **Nokia 6600** (NHL-10,
    Symbian 7.0s, `--model nokia6600`): start-up, first-boot time/date queries, home screen, keypad and joystick.
  - **Nokia 9500 Communicator** (RA-2, S80 2nd / Symbian 7.0s, `--model nokia9500`, on QEMU's OMAP1510 model):
    both screens (the cover's idle screen, the inner 640x200 S80 UI), the lid as a real switch, QWERTY and
    command buttons, lock code and first-start wizard; sound and video recording (`docs/devices/nokia-9500-ra2/bring-up.md`).
  - **Nokia 3230** (RM-51, S60 2nd Edition FP1 / Symbian 7.0s, `--model nokia3230`, the `ngage` board): the S60 home
    screen and Menu, keys and joystick, no sound or network (`docs/devices/nokia-3230-rm51/bring-up.md`).
  - **Nokia 7610** (RH-51) and **Nokia 6670** (RH-67), V 4.20, one core image (S60 2nd Edition FP1 / Symbian 7.0s,
    `--model nokia7610` / `nokia6670`, the `ngage` board): the S60 home screen and Menu, keys and joystick, no sound,
    network or camera (`docs/devices/nokia-7610-rh51/bring-up.md`).
  - **Nokia 6260** (RM-25, V 5.0536, S60 2nd Edition FP1 / Symbian 7.0s, `--model nokia6260`, the `ngage` board): the
    S60 home screen and Menu, keys and joystick, no sound, network or camera (`docs/devices/nokia-6260-rm25/bring-up.md`).
  - **Nokia 6630** (RM-1, S60 2nd Edition FP2 / Symbian 8.0a, the first Symbian 8 phone, `--model nokia6630`, QEMU's
    OMAP1510 made an OMAP1610): the S60 home screen and Menu grid, keypad and joystick, ring tones, no network or DRM
    (`docs/devices/nokia-6630-rm1/bring-up.md`, `how-it-was-done.md`).
  - **Nokia N70** (RM-84, S60 2nd Edition FP3 / Symbian 8.1a, `--model nokian70`, the 6630's board reporting an
    OMAP1710): the Active Standby home screen and the Menu grid, keypad and joystick, ring tones, no network or DRM
    (`docs/devices/nokia-n70-rm84/bring-up.md`, `how-it-was-done.md`).
  - **Nokia N72** (RM-180, S60 2nd Edition FP3 / Symbian 8.1a, `--model nokian72`, the N70 relinked): the Active
    Standby home screen and the Menu grid, keypad and joystick, a second boot from a kept NAND; ring tones; no network or
    DRM (`docs/devices/nokia-n72-rm180/bring-up.md`).
  - **Nokia N90** (RM-42, S60 2nd Edition FP3 / Symbian 8.1a, `--model nokian90`, the N70's platform with a
    352x416 display behind a controller and an SPI cover panel): the Active Standby home screen and the Menu grid;
    ring tones, no network or DRM (`docs/devices/nokia-n90-rm42/bring-up.md`).
  - **Nokia 5500 Sport** (RM-86, S60 3rd Edition / Symbian 9.1, `--model nokia5500`): not EKA1, but here because it is a
    low-level board too: the phone's own EKA2 kernel, drivers and modem software, unmodified, on a model of its RAPGSM
    chip. Home screen and Menu, keypad, kept flash; no sound, SIM, camera (`docs/devices/nokia-5500-rm86/bring-up.md`).
  - **Nokia E50** (RM-170, S60 3rd Edition / Symbian 9.1, `--model nokiae50`): the 5500's board and modem software with a
    240x320 panel and a OneNAND (`docs/devices/nokia-e50-rm170/bring-up.md`).
  - **Nokia E60** (RM-49, S60 3rd Edition / Symbian 9.1, `--model nokiae60`): the E61i's board and software with a 352x416
    display, a numeric keypad and a large-page NAND (`docs/devices/nokia-e60-rm49/bring-up.md`).
  - **Nokia N80, N92, N73, N71, N91, E70** (S60 3rd Edition / Symbian 9.1, `--model nokian80 nokian92 nokian73 nokian71 nokian91 nokiae70`):
    the E61i's board with each phone's display, keypad, NAND layout and contacts (`docs/devices/nokia-<id>/bring-up.md`).
  - **Nokia E61, E65, N77** (S60 3rd Edition, `--model nokiae61 nokiae65 nokian77`): the same board again; **3250, E62**
    (`--model nokia3250 nokiae62`): the 5500's; **6681** (S60 2nd Edition, EKA1, `--model nokia6681`): the 6680's.
  - **Nokia E61i** (RM-227, S60 3rd Edition / Symbian 9.1, `--model nokiae61i`): the phone's own EKA2 kernel and drivers,
    unmodified, on the N70's OMAP1710 board with an ISI peer for the modem. Home screen and Menu, QWERTY; no SIM, camera, radio
    (`docs/devices/nokia-e61i-rm227/bring-up.md`).
  - **Nokia 9210 Communicator** (RAE-3, Series 80 1st edition / **Symbian 6.0**, `--model nokia9210`, a board
    modelled from the phone's code): the first-boot wizard and the S80 Desk on the 640x200 screen, QWERTY, command
    buttons and application keys (Telephone, Messaging, Internet), C: on its DataFlash kept across boots; no network
    (`docs/devices/nokia-9210-rae3/bring-up.md`, `how-it-was-done.md`).
  - **Nokia 7710** (RM-12, the only Series 90 phone, Symbian 7.0s, `--model nokia7710`, the 9500's OMAP1510 board):
    the S90 Desk after the first-boot touch calibration and Setup wizard; the mouse is the pen, the 5-way and
    hardware keys, C: kept per phone; sound; camera with a test pattern (`docs/devices/nokia-7710-rm12/bring-up.md`, `how-it-was-done.md`).
  - **Sony Ericsson P800** (UIQ 2.0 / Symbian 7.0, the first UIQ phone, `--model p800`, the P910i's board): the
    UIQ home screen after the set up wizard; the pen, settings kept across boots (`docs/devices/se-p800/bring-up.md`).
  - **Sony Ericsson P900** (UIQ 2.1 / Symbian 7.0, `--model p900`, the P910i's board): the UIQ home screen after
    the Language dialog and set up wizard; the pen, C: kept across boots (`docs/devices/se-p900/bring-up.md`).
  - **Sony Ericsson P910i** (UIQ 2.1 / Symbian 7.0, `--model p910i`, a Philips PNX4000 board modelled from the
    phone's own code: no datasheet exists): the UIQ home screen after the set up wizard and the Power menu; the
    mouse is the pen, the flip is a switch, a fake GSM side (Ericsson OSE protocol) with a SIM and a full battery,
    no network or sound (`docs/devices/se-p910i/bring-up.md`, `how-it-was-done.md`).

**3D graphics.** OpenGL ES 1.1/2.0, OpenVG and EGL are forwarded to the host GPU (the N95's GLES
library is replaced; on Symbian^3/Belle the phone's own libraries talk to our host implementation).
It renders the applications we tried; correctness elsewhere is not guaranteed. `sydb start --gl
soft|host` selects the software renderer or the host GPU.

**Audio.** One QEMU sound device (`syborg-snd`) plays every stream the phone's own audio stack
produces: the DSP bridge streams of the N95 (MP3/AAC are decoded on the host with FFmpeg) and the
RAPIDO DSP rings of the N8, 701 and 808. Key tones, which BB5 phones make in the cellular modem, are
generated by the fake modem. By default a session records the sound to a WAV file; `sydb start
--audio host` plays it through PipeWire, `AUDIO=pa`, `alsa` or `sdl` selects another QEMU audio
driver.

**Network.** A phone instance with `[overrides.sim] present = true` gets a virtual SIM: network
registration, packet data bridged to the host network (QEMU user networking) and incoming SMS.
`sydb sms-provision` (or the "Operator settings (SMS)" button of `sydb phone`) sends the operator's
settings message that creates the Internet access point. The N8 can also use an Ethernet device on
the host network (`docs/devices/nokia-n8-rm596/ethernet.md`).

**Hosted EKA2 (experimental, 2026-11-13).** A second way to run a phone: the EKA2 kernel as a
32-bit ARM Linux process, with the phone's ROM code running natively instead of under CPU emulation
(`src/hosted/README.md`, `docs/hosted-eka2/`). Today it runs inside a QEMU aarch64 virtual machine;
the target is a phone or board whose CPU still executes 32-bit ARM code (a Pixel 3a: first-run guide in
`docs/hosted-eka2/pixel-3a.md`, bundle tool `tools/hosted/device-bundle.py`). The N95 8GB and the Nokia 808
PureView (Belle FP2) boot to their home screens this way: `python3 tools/hosted/phone.py` (N95) or
`python3 tools/hosted/phone.py --rom nokia-808-rm807 --gl` (808: composition on the host GPU, the mouse as
the touchscreen, the phone's keys as buttons). Ctrl+T shows the Linux side (the whole phone is one Linux
process, each Symbian thread a Linux thread), Ctrl+P writes a who-waits-on-whom diagnosis to the log.
Offline only; no sound output. UI timing: `tools/hosted/uibench.py`; profiling and tracing on Ctrl+P
(per-thread CPU, thread switches, GL round trips, IPC latency: `docs/hosted-eka2/roadmap.md`). The 808's home
screen widgets load (GL requests wait like a GPU, swaps are paced to vsync, phone threads pinned to one CPU).

**Display panel (2026-11-13).** The N95-family phones (N95, N95 8GB, 5800, 5230, N97, E52, E72, E5-00, 5730,
N79) now show only what the window server posts, as their real display driver: no half-drawn redraws
(regions blinking black). OpenVG `vgGetMatrix` is answered in the guest (bit-exact with the host).

**Sony Ericsson P1i (UIQ 3.0, first non-Nokia phone, in progress).** Boots to its home screen (Today view, launcher)
in Flight mode on a host-side fake CCPU (the communications processor link: OPA calls, CCPU->app callbacks, a
minimal SIM without network), with stand-ins for its LCD controller, DSP, sound and video drivers. One command:
`python3 tools/sydb/sydb.py phone p1i --fresh` (`docs/devices/se-p1i/bring-up.md`).

**Sony Ericsson P990i (UIQ 3.0, in progress).** The P1i's platform: boots to its home screen in Flight mode. Its
keypad flip is modelled as the phone reads it (a switch: pen UI on 240x320 when open, softkey UI on the top
240x256 when closed). `python3 tools/sydb/sydb.py phone p990i --fresh` (`docs/devices/se-p990i/bring-up.md`).

**The N95 8GB on its own modem firmware (2026-11-22).** Instead of the fake modem's reply tables, the phone's
real modem software (the loader and MCUSW from its flash files) runs on an emulated modem CPU (QEMU machine
`n95-cmt`: interrupt controller, timers, power chip, SSI link, a minimal DSP) linked to the phone. It boots to the
Offline idle screen without a SIM; apps, the profile list and Switch off work. One command:
`python3 tools/sydb/sydb.py phone NAME --modem real` (or the instance setting `settings.modem = real`). The
modem's traffic is logged, and `tools/cmt/isirecord.py` compares its answers with the fake modem's, which is how
the fake modem's tables are corrected (`docs/research/n95-cmt-emulation.md`, `docs/research/n95-cmt-recorded-isi.md`).

**UI as data (2026-11-20).** `sydb ui` gives the foreground app's screen as data (title, softkeys, list and menu
items, the selection, the control tree), like Android's uiautomator; `ui select TEXT` and `ui wait TEXT` drive
it (`docs/ui-automation.md`).

## 3. Recommended targets

Ordered by value per effort. "Easy" = an existing family profile copied and the addresses
regenerated (one or two boots of fixes, as the N79 and 5800 were); "medium" = a new display geometry,
input device or firmware generation on a known SoC; "hard" = a new kernel-side adaptation (modem link,
DSP, display driver) or a non-BB5 modem. Firmware versions marked [unverified] are from memory.

| # | Device (type) | Adds to the matrix | Firmware to use | Difficulty | Notes |
|---|---|---|---|---|---|
| 1 | N8 (RM-596), Anna | Anna release: new browser, split-screen text entry, portrait QWERTY, Qt 4.7 preinstalled; same kernel and adaptation | 022.014 (Anna PR2.0) or 025.007 (the last Anna) [unverified]; one of them suffices | easy: `nokia-n8-rm596-v13` showed that a new N8 firmware costs only addresses | obtain the flash files |
| 2 | N8 (RM-596), Belle and Belle Refresh | Belle: new home screen (widgets, Qt/QML), pull-down status menu, new system apps; Refresh: the last ^3 generation. Possibly the first ROM where composition load matters | 111.030.0609 (Belle) [unverified], 111.040.1511 (Belle Refresh, held) | easy to medium: if Belle Refresh boots, plain Belle may be skipped (every platform release rule, point release does not count) | the owner's intent: every ^3 generation on the N8 |
| 3 | 701 (RM-774) | Belle FP2 as a shipped generation; BCM2763 VideoCore (second generation); 1 GHz ARM11; 3.5" IPS 360x640 capacitive; NFC; 512 MB RAM [unverified] | 113.010.1506 (Belle FP2, held, last); optionally 111.030 (Belle launch) if the N8 Belle boot fails for a reason specific to the 701 | medium: N8 profile, new ROM addresses, new VideoCore driver names (vchi/dispman for BCM2763: the khr/gcebe path should not care), NFC stack to be told "no chip" | "main only" rule; the 603 and 700 add nothing |
| 4 | E72 (RM-530) | 320x240 native-landscape QVGA E-series; QWERTY bar; optical navi key; S60 3rd FP2 on a late 600 MHz RAPIDO; E-series start-up (Mail for Exchange, encryption, device lock) | 091.003 (held; the last or close to it [unverified]); the launch 021.024 [unverified] only if a landscape-specific bug needs the older window server | easy to medium: 5730 profile, display `native_orientation = landscape` at rotation 0, a keymap for the full keyboard, the optical key as a pointer-free navi device | prefer over E52: the E52 (022.009 held) is a 240x320 keypad phone, i.e. the N79 again with more MHz |
| 5 | 808 PureView (RM-807) | Belle FP1 as a launch platform; 1.3 GHz ARM11; 512 MB RAM; BCM2763; 4" nHD ClearBlack AMOLED; the last Symbian phone; largest unpaged core | the launch Belle FP1 (112.020.x [unverified]) and 113.010.1506 (Belle FP2, last) | medium: as the 701 plus `board.ram_mb` 512+, camera stand-in irrelevant for L1/L2 | obtain both; the camera app will fail without the 41 MP adaptation, acceptable |
| 6 | N97 (RM-505) | S60 5th on a 640x360 native-landscape panel with a QWERTY slide and a slide state; 128 MB low-memory behaviour (the N97 is the stress test for RAM); first-generation 5th firmware | 10.0.012 (launch) [unverified] and 22.2.110 (last, 2011) [unverified] | easy to medium: 5800 profile, landscape panel, slide keys, keyboard matrix | the N97 mini (RM-555) adds nothing |
| 7 | X6 (RM-559) | the only S60 5th phone with a capacitive screen (Synaptics path on 9.4) | 20.0.005 (launch) and 40.0.002 (last) [unverified] | easy: 5800 profile with the N8's touch stand-in configuration | if time is short, boot only the last |
| 8 | C5-00 (RM-645) | the last-generation S60 3rd FP2 candybar (2010-2011 firmware era on 9.3); 600 MHz RAPIDO; small 2.2" 240x320; cheap and very common | 071.005 (last) [unverified]; the launch 031.022 [unverified] optional | easy: N79 profile | Which C5: C5-00 (S60 3rd FP2, keypad) is the one that fits the 701/808 "main ROM" set, because 9.4 is already covered by the 5800 and will be by the N97/X6. C5-03 (RM-697, S60 5th, 3.2" resistive, 600 MHz) is "easy, adds only a later 5th-edition firmware generation (12.0 -> 23.0)" and can wait. The C5-00 5MP (RM-745) is a hardware refresh with its own 09x firmware; skip |
| 9 | E7 (RM-626) | Symbian^3 with a 4" 640x360 native-landscape panel, capacitive touch plus QWERTY slide (touch + keyboard on ^3), HDMI | the ^3 launch version (PR1.1 class, 013.x/014.x [unverified]) is optional since the N8 covers ^3; use Belle Refresh 111.040.1511 [unverified for the E7] as main | medium: N8 profile, landscape panel, slide and keyboard | the C7 and C6-01 (same chipset, portrait panels) add nothing |
| 10 | E6 (RM-609) | 640x480 VGA touch screen (the only one), portrait QWERTY bar + capacitive touch, Anna as the launch platform (021.x) | 021.014 [unverified] (Anna launch) and 111.140.0058 (Belle Refresh for the E6) [unverified] | medium: N8 profile, VGA geometry (new wsini modes, Avkon VGA layouts), keyboard | covers "Anna launch device" if the N8 Anna boot is enough for the release itself, the E6 can be main-only (last) |
| 11 | E71 (RM-346) | S60 3rd FP1 on a non-OMAP SoC [unverified: Freescale MXC300-30, 369 MHz ARM11]; 320x240 landscape QWERTY bar on 9.2; the E-series FP1 user side | 100.07.76 (launch) and 510.21.009 (last) [unverified] | unknown until `device.py identify` lists the kernel-side drivers: easy if it is RAPIDO-like (nokiaiscdriver + sisadriver names), hard if a third modem-link/DSP driver set appears | this is the one axis question only a firmware answers; do the identify step before committing to it |
| 12 | 6120 classic (RM-243) | the cheapest, most common FP1 phone: 2.0" 240x320, 64 MB RAM, same SoC question as the E71 | 3.70 (launch) and 7.10 (last) [unverified] | same as the E71; take only one of E71/6120c unless the drivers differ | 64 MB on 9.2 is a RAM stress point the N73 covers only on 9.1 |
| 13 | N93 (RM-153) or N80 (RM-92) | Symbian 9.1 on ARM1136/OMAP2420, i.e. the multiple memory model with the sym91 personality (today sym91 exists only for the moving model); N93 adds PowerVR MBX GLES on 9.1, N80 adds the 352x416 resolution | last firmware of each (N93 20.0.058, N80 5.0719.0.2 [unverified]) | medium: N95 profile + sym91; sygl patches for a 9.1 `libgles_cm.dll` | one of the two is enough; N93 if GL on 9.1 matters, N80 if the odd resolution does |
| 14 | E90 Communicator (RM-42) | dual display (800x352 internal, 240x320 cover), full QWERTY, S60 3rd FP1 on OMAP2420 | 400.34.93 (last) [unverified] | hard for the display: a second screen number in WSERV and the display stand-in; the rest is the N95 | optional; the only way to test two screens |
| 15 | E5-00 (RM-632) | late FP2 (2010) QWERTY bar, 256 MB RAM? [unverified], 101.003 held | 101.003 (held) | easy once the E72 runs | fill-in: boot because it is already on disk, not because it adds an axis value |
| 16 | Nokia 500 (RM-750) | Anna -> Belle on a 1 GHz ARM11 reportedly without a GPU [unverified]: ScreenPlay composition in software, i.e. the N8 path with gcebe only | 111.020 (Belle) [unverified] | medium if the GPU claim holds | optional; verify the graphics adaptation from the firmware (no vchi/vcdriver = software) before spending time |
| 17 | Samsung i8910 Omnia HD | S60 5th on TI OMAP3430 Cortex-A8 with PowerVR SGX530; non-Nokia modem; 3.7" 360x640 capacitive | last firmware [unverified] | hard: new container, new modem front end (no ISI), new kernel-side driver set, Cortex-A8 kernel build | the only way to cover Cortex-A8 and SGX under S60; out of scope until a non-Nokia modem is wanted |

Devices considered and dropped: N82 and N95 classic (OMAP2420 FP1: the N95 8GB again), N85/N86 (FP2
on an ARM11 [unverified SoC]: covered by N79/5730 unless the SoC differs), 5230/5530/5235 (5800
again), C6-00 (5th + QWERTY slide: the N97 covers it with less RAM), C7/C6-01/X7 (N8 chipset with
other screens), 603/700 (701 chipset with smaller screens), E52/E55 (N79-class FP2 keypad with more
MHz; E52 022.009 is on disk and can be booted as a fill-in like the E5-00), N96 and 6220 classic
(FP2 keypad phones; the N96's SoC [unverified] would be the only reason), E61/E61i/3250 (9.1
landscape QWERTY / keypad on OMAP1710: the N73 covers 9.1 moving model; the E61 would add 320x240 on 9.1 only).

### 3.1 Resulting test set

With the targets above the set is about 32 ROM boots:

| Platform release | ROMs |
|---|---|
| S60 3rd (9.1) | N73 3.0717 (held) + N73 launch or N73 ME 4.0839 (held); N93/N80 last |
| 3rd FP1 (9.2) | N95 8GB launch (obtain) + 35.0.001 (held); E71 first + last; 6120c last (if its SoC differs); E90 last (optional) |
| 3rd FP2 (9.3) | 5730 101.48.128 (held); N79 10.046 + 30.019 (held); E72 091.003 (held); C5-00 last; E52/E5-00 (held, fill-in) |
| 5th (9.4) | 5800 11.0.008 + 31.0.101 (held); N97 first + last; X6 last |
| Symbian^3 PR1.x | N8 011.012 + 013.016 (held); E7 main |
| Anna | N8 022.014 or 025.007; E6 launch or last |
| Belle, Belle Refresh | N8 111.030 (optional) + 111.040.1511 (held); E6 Refresh (optional) |
| Belle FP1 | 808 launch |
| Belle FP2 | 701 113.010.1506 (held); 808 113.010.1506 |

Order of work: 1-3 (N8 Anna/Belle, 701: the ^3 lineage the owner asked for first), then 4 and 15
(E72, E5-00: on disk, FP2 landscape QWERTY), 5 (808), 6-7 (N97, X6), 8 (C5-00), 9-10 (E7, E6),
11-12 (E71 or 6120c after the identify step), 13 (N93/N80), 14 (E90), 16-17 optional.

## 4. Maintenance

### 4.1 Source of each field

| Field | Source | How |
|---|---|---|
| model, type code, profile id, aliases, market | `device.toml` `[device]` | `tools/device.py get ID device.model` etc. |
| platform release, OS version, personality, SoC | `[platform]` `ui`, `os_version`, `personality`, `soc` | automatic |
| CPU, RAM, kernel build | `[board] cpu`, `ram_mb_real`, `[kernel] baseport` | automatic |
| memory model, paging | `[firmware.rom] memory_model`, `paged` | automatic (see 4.3 for the N8 drift) |
| display | `[board.display] width`, `height`, `native_orientation`, `touch`, `bpp` | automatic |
| input | `[board.display] touch`, `[hardware] slides`, `keymap.toml` (keyboard matrix size), stand-in names `exyin`/`naviscroll` | automatic, derived: `touch` + `slides` + the presence of `exyin` give the input class |
| graphics path | `[gl] impl`, `[board.gl] backend`, `[gl.host]`, stand-in names (`surfacemanagerdriver`), hack ids `H-khr`/`H-gcebe` in comments | automatic for `impl`/`backend`; the ^3 path (khr/gcebe) is recognisable from the stand-in list |
| audio path | `[board.audio] dsp`, stand-ins `ehwa`/`aamdaifdriver` | automatic |
| firmware version profiled | `[firmware] version` | automatic |
| firmware versions held | `roms/<TYPE>_<Model>/<version>/` directory names (and `roms/_archives/` file names) | automatic: match `<TYPE>` to `device.type_code`; the archive list shows versions not yet unpacked |
| firmware versions tested, level, open items, date | `[status] level`, `updated`, `open` | automatic, but `level` is hand-maintained and drifts (N8); the smoke test could write `[status] smoke = { version, date, result }` |
| boot time | measured only (`expected_idle_s` was removed from the profiles 2026-11-08: boot time depends on the host) | the budget is automatic; the measured value lives only in a comment and in the bring-up notes: make it a key (`measured_idle_s`, written by `tests/device-smoke.sh`) |
| key hacks and stand-ins | `[[standins]] name`, `H-` ids in profile comments, `docs/hacks.md` | stand-in names automatic; hack ids need a key (`[status] hacks = [...]`) or a scan of the comments |
| first/last firmware of the model, platform lineage, rule applied | nowhere yet | hand-written: proposed `[matrix]` table in the profile (4.2) |
| why the device is in the set (axis values) | nowhere | derived from the automatic fields against an axis list (4.2) |
| recommended targets (section 3) | this file | hand-written |

### 4.2 Proposed generator: `tools/device.py matrix`

Design only; nothing implemented.

- `tools/device.py matrix [ID ...] [--md | --json] [--roms DIR]` prints sections 2.1-2.3 from the
  profiles and the `roms/` tree. `--md` writes the tables between the markers
  `<!-- matrix:auto -->` and `<!-- matrix:end -->` of this file; everything outside them stays as
  written. Per-device rows use the automatic fields of 4.1; a variant (`extends`) is one row that
  names its base.
- `tools/device.py matrix --coverage` prints section 2.4: for each axis in a small static list
  (`platform/matrix-axes.toml`: axis name, the ordered value list, the profile key or derivation
  that yields a device's value), the values covered by at least one profile at L1 or better, and
  the values with no device, so a newly added profile shows what it bought.
- New optional profile table, hand-written:

      [matrix]
      role = "reference"              # reference | axis | fill-in | variant
      rule = "every-release"          # first-last | every-release | main | optional
      lineage = { first = "011.012", last = "111.040.1511" }    # the model's public firmware range
      releases = { "symbian3-pr1.0" = "011.012", "symbian3-pr1.1" = "013.016", anna = "025.007", belle = "111.030.0609", "belle-refresh" = "111.040.1511" }
      tested = ["011.012"]            # versions with a green smoke test; written by tests/device-smoke.sh

  From `lineage`/`releases` and the `roms/` tree the generator lists what the rule still requires
  ("missing for first-last: 10.0.021"), which is the to-do list of section 3.1 kept automatically.
- `tests/device-smoke.sh` appends the result to `[matrix] tested` and writes
  `[milestones] measured_idle_s` (or a sidecar `build/roms/<id>/<fw>/smoke.toml` if the profile should
  stay free of generated values; the generator reads either).
- `tools/device.py status ID` is named in `docs/adding-a-device.md` section 6 but is not in the
  current subcommand list (`list check show paths qemu-args get build identify gen`); `matrix` would
  subsume it.

### 4.3 Drift the generator would have caught today

- (fixed 2026-11-08) `nokia-n8-rm596` `[status]` and `expected_idle_s`: status set to L1, the key removed from all profiles.
- (fixed 2026-11-08: now "flexible") `nokia-n8-rm596` `[firmware.rom] memory_model = "multiple"` while `[kernel] baseport = "syborgfx"`
  and the bring-up notes say flexible (same ROM base and kernel data address, told apart by the DLL
  data at 0x7f000000). Either the key is stale or it does not mean what the matrix needs; the
  generator should take the memory model from the kernel build name until this is settled.
- Held firmware without a profile (E52, E72, E5-00, 701, N8 Belle Refresh, N73 ME) is invisible to
  `device.py list`; matching `roms/` type codes against profiles lists them.
- The N95 8GB and the 5800 are tested at one version only although the first + last rule applies and
  the 5800's launch-era 11.0.008 is on disk.

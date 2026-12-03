# The 808 (Belle FP2) hosted on a Nokia N9: feasibility and first steps (2026-12-01)

Question (owner): the N9 (RM-696) has a semi-locked bootloader with an "open mode"; can it run our own Linux
kernel, and then the 808 ROM hosted on it, as we do on the Pixel 3a (`docs/hosted-eka2/pixel-3a-native-plan.md`)?
Old kernel or a new one; drivers; steps. First boot = busybox + ssh, probes, then decide.

Tags: [verified] = read in code/files here or in a source listed below; [inferred] = best guess, reason given;
[doubt] = open, to check on the phone. Research only: nothing was flashed, no phone was touched.
wiki.maemo.org has been dead for years (owner); its N9 pages (Flashing_N9, Ubiboot, Open mode) survive only on
the Wayback Machine, which our fetch tool may not read (refused 2026-12-01), and leste.maemo.org timed out. The
flashing commands below come from the 0xFFFF source (`~/work/0xFFFF`) and search excerpts; archived copies
saved by the owner go to `build/n9-pages/`.

## 1. Verdict

- **Yes, we can boot our own kernel, and it should be a new mainline kernel, not Harmattan's 2.6.32.**
  NOLO (the N9's second-stage loader) loads a kernel over USB into RAM and boots it without flashing
  (0xFFFF knows RM-696 in NOLO mode, USB 0421:0105, and sends `NOLO_BOOT` with our command line
  [verified: `~/work/0xFFFF/src/usb-device.c:51`, `src/nolo.c:558`]). An unsigned kernel boots; the phone then
  runs in **open mode**: Aegis (Harmattan's integrity/DRM framework) has no keys [inferred: community reports of
  open-mode kernels, Ubiboot, NITdroid, Sailfish/Nemo/pmOS ports all booting unsigned kernels]. For us that
  costs nothing: we do not use Harmattan.
- Mainline has the board: `omap3-n9.dts` / `omap3-n950-n9.dtsi` [verified: in Debian's 6.1 tree], the modem
  driver (`drivers/hsi/clients/nokia-modem.c`, "add n950 and n9 support", Sebastian Reichel) [verified: LKML].
- **The hosted kernel needs one real port step for the N9: the address map.** The N9 is 32-bit only
  (Cortex-A8, ARMv7-A). A 32-bit ARM Linux kernel gives user space at most `0x00000000-0xBF000000` (kernel at
  `0xC0000000`, modules just below) [inferred: ARM `VMSPLIT_3G`, no 4G/4G split on ARM32]. On the Pixel the
  32-bit process runs under arm64 with almost the whole 4 GB (`TASK_SIZE_32`, `docs/hosted-eka2/README.md`).
  Our kernel puts its own pieces above 3 GB: I/O window `0xC6000000` (`variant/hboard.cpp:16`, `hptr.cpp`,
  `hkeyb.cpp`, `hmodem.cpp`, `hgl.cpp`, `hhostbridge.cpp`), kernel data `0xC8000000`, kernel image
  `0xD0000000` (`nkern/linux/hprof.cpp:49`), the `0xC0000000` boundary checks (`memmodel/linux/mquery.cpp:12`,
  `mkernel.cpp:45`) [verified: grep]. All of these are **our** code, so they can move into a hole below
  `0xBF000000`; the phone's ROM (linked at `0x80000000`) stays. [doubt] which hole: dump the live map of the
  808 hosted (ROM end, DLL data, shared chunks) before choosing; and whether any 808 ROM kernel-side code or
  the ROM header assumes `0xC8000000`.
- **The N9 has a Nokia ISI modem on SSI (phonet).** The 808's TSY speaks ISI. On the Pixel real cellular needs
  an ISI<->QMI stand-in (`pixel-3a-native-plan.md` "later"); on the N9 it could be an ISI pass-through to a
  real ISI modem [inferred: mainline nokia-modem + ssi_protocol give a phonet netdev; ofono's isimodem drives
  the N950/N9 modem, CBS needs a workaround]. [doubt] how far the N9 modem's ISI server versions differ from
  the 808's (both Nokia, 2011-2012). This is the strongest reason to prefer the N9 over another Linux phone.
- **The screen fits the 808 almost exactly:** N9 panel 480x854; 360x640 x 4/3 = 480x853.3 [verified: arithmetic,
  public spec]. With the run-time layout scaler (P6 option B, `docs/research/808-resolution-experiments.md`)
  set to 4/3 and Wsini at 480x853 (or 480x854) the 808 UI should fill the panel sharply [inferred].
- **The weak point is the GPU.** SGX530, GLES 2.0 only; no Mesa driver. Mainline needs the out-of-tree
  openpvrsgx kernel driver + TI's non-free user-space blobs (Maemo Leste runs it on the N900 with "some
  issues") [verified: letux/Leste lists]. Plan B: software GL (Mesa llvmpipe/softpipe) on one 1 GHz A8 core
  [inferred: probably too slow for ALF transitions, acceptable for a first boot]. [doubt] whether our GL server
  (`src/hosted/glserver`, QEMU's `syborg_gl.c` + `src/syvg` OpenVG RI) uses anything beyond GLES 2.0 on the host.
- **CPU:** one Cortex-A8 at 1 GHz vs the 808's ARM11 at 1.3 GHz. The A8 is superscalar (~2.0 vs ~1.25
  DMIPS/MHz) [inferred: Arm figures], so ROM code runs about as fast as on a real 808, minus the hosted
  overheads (exec trampolines, futex hand-overs; on one core a hand-over is a plain context switch). ARMv6
  code (the 808 is an ARM11) runs natively on ARMv7: `ldrex/strex`, unaligned access, VFP (A8 has VFPv3+NEON);
  `swp` is still implemented on the uniprocessor A8 [inferred]; the kernel's `SWP_EMULATE` covers it if not.

## 2. Hardware (what our image must drive)

| Part | What | Mainline driver | State |
|---|---|---|---|
| SoC | TI OMAP3630, 1x Cortex-A8 1 GHz, SGX530 | omap2plus | [verified: specs] |
| RAM / storage | 1 GB; 16 or 64 GB eMMC | omap_hsmmc | [verified: specs]; partition layout [doubt]: probe |
| Display | 3.9" AMOLED 480x854, DSI | omapdrm + panel | [doubt]: pmOS commit adds panel support; older Leste note said a patch was missing |
| Touch | capacitive | [doubt] Atmel mXT or Synaptics: probe `i2c` / Harmattan dmesg | |
| GPU | SGX530 | openpvrsgx (out of tree) + TI blobs | [verified: not in mainline] |
| Modem | Nokia ISI modem over SSI | `nokia-modem`, `ssi_protocol`, `cmt_speech` (voice) | [verified: in mainline]; on N9 calls [doubt] |
| Wi-Fi / BT | TI WL1271 (wl12xx) | wlcore/wl12xx | [inferred: N950 page] |
| USB | MUSB OTG | gadget: ECM/RNDIS for ssh | [inferred] |
| Battery/charger | [inferred] bq27xxx fuel gauge, bq2415x charger (N900 family) | power_supply | [doubt]: no charging driver = the battery drains while we experiment |
| Audio | TWL5031 codec [inferred] | [doubt] | |

Reported mainline/pmOS state (secondary source, mid-2025): Wi-Fi, touchscreen, USB networking work; 3D partial;
modem, audio, camera untested; "boot problems persist" [inferred: Grokipedia summary, not the pmOS wiki,
which blocks bots]. An LKML thread reports 4.13+ kernels refusing to boot on one N950 [verified: title only].

## 3. Boot chain and tools

```
 Boot ROM -> X-Loader/NOLO (Nokia-signed, stays untouched)
   NOLO, USB plugged at power-on + host flasher waiting -> flashing mode (0421:0105)
     a) load kernel + initrd into RAM, boot with our cmdline   (nothing written: the safe experiment)
     b) flash a kernel partition (open-mode kernel, Ubiboot, or ours)
   cold-flash mode (0421:0106): recovery when NOLO itself is broken [verified: 0xFFFF usb-device.c:52]
```

Tools: Nokia `flasher-3.12` (closed, x86 Linux) and the open **0xFFFF** (already cloned at `~/work/0xFFFF`,
RM-696 supported in NOLO, cold-flash and disk modes [verified]).

```
# RAM boot, no flashing (0xFFFF man page pattern [verified]; on the N9 itself [doubt] until tried)
0xFFFF -m kernel:zImage-dtb -m initfs:initramfs.cpio.gz -l -b "console=ttyO2 rdinit=/init ..."
# same with Nokia's flasher [inferred: MOSLO-era instructions]
flasher -k zImage-dtb -n initramfs.cpio.gz -l -b
```

From the archived maemo pages (owner's copies in `~/ghidra_12.1.4/n9/`, Wayback 2021 snapshots of
wiki.maemo.org Flashing_N9 and Ubiboot) [verified: read 2026-12-01]:
- **RAM boot exists and is the documented Nemo route:** `sudo flasher -k usr/share/moslo/zImage-moslo -n
  usr/share/moslo/initrd-moslo -l -b`; "Make sure your device is turned off and plug it to your computer via the
  USB cable" after the flasher says it is waiting. [doubt] MOSLO was a Nokia/Nemo build: whether NOLO RAM-boots a
  kernel *we* build without open mode is the first thing S1 tests (flashed unsigned kernels are accepted: open mode).
- Use flasher 3.12; "Do not use Flasher 3.5 - it isn't compatible with the N9/N950". 0xFFFF speaks the same NOLO
  protocol [verified: source].
- Open mode = flashing the open-mode kernel right after a full flash: `sudo flasher -a <main.bin> -k
  zImage_2.6.32.54-openmode_l2fix --flash-only=kernel -f -R`; a "warranty warning" shows at boot.
- Restore to stock: `flasher -f -F main.bin` (keeps user data) or `flasher -f -F main.bin` then
  `flasher -f -F main.bin -F emmc.bin --flash-only=mmc` (factory state). **Downgrades are blocked** (version string
  incl. variant code compared). The official firmware source and the mirrors named there are gone (2018 note);
  file names look like `DFL61_HARMATTAN_40.2012.21-3_PR_LEGACY_001-OEM1-958_ARM.bin` (PR1.3 main) and
  `DFL61_HARMATTAN_40.2012.13-7.ALPS_EMMC_ALPS.bin` (content). [doubt] where to get them today.
- Ubiboot = a 2.6.32 kernel + menu flashed in the kernel slot; it boots kernels stored in `/boot` and
  `MyDocs/boot/ubiboot.conf`, has a USB maintenance mode (telnet/ssh, partitions exported); known issue: no
  charging while in its console. Not needed for milestone 1.
- Device seen in normal Harmattan with the cable in: USB 0421:0518 = mass storage ("RAW disk mode" in 0xFFFF);
  NOLO flashing mode is 0421:0105 [verified: owner's 0xFFFF -I run, 2026-12-01].

Entering NOLO (2026-12-01): the owner's phone, powered off with 0xFFFF waiting, came up only as 0421:0518 (Harmattan
mass storage), twice; 0xFFFF polls every 50 ms (`usb-device.c`), so a 0105 window would have been caught [inferred].
Documented working route (dt.iki.fi "Resurrect a Nokia N9") [verified: page text]: `modprobe -r cdc_phonet`,
`flasher -i` (flasher **3.12**), phone **on**, plug in, choose "Sync and connect" on the phone; the flasher sends an
"ADL reboot" and the phone restarts into NOLO ("Found device RM-696, hardware revision 1507 NOLO version 2.3.6").
0xFFFF lists 0421:051a (Sync mode, ADL) as unknown protocol and cannot send that reboot [verified: source]. Flasher
3.12.1 for Linux: `flasher_3.12.1_amd64.deb` (66,232 bytes) at coderus.openrepos.net/flasher/ (AUR flasher-harmattan
pulls it from there). Firmware archive: archive.org item `RM696`; md5 of PR1.3 main
`53fcefc0033875661c19160e16999b3e` (`DFL61_HARMATTAN_40.2012.21-3_PR_LEGACY_001-OEM1-958_ARM.bin`) and content
`37883898bd9140fa3e909c5385d3f0ca` (`DFL61_HARMATTAN_40.2012.13-7.NOMAPS_EMMC_NOMAPS.bin`) [verified: n9-config
instructions; files not checked].

**Owner's phone in NOLO, 2026-12-01** [verified: `build/n9/flasher-identify.txt`]: with `cdc_phonet` blacklisted
(`/etc/modprobe.d/n9-no-phonet.conf`; it grabs the phonet interface in Sync mode and in NOLO: "Error claiming USB
interface: Device or resource busy"), phone on in "Sync and connect", `flasher -i` (3.12.1, unpacked to
`build/n9/flasher/root/usr/bin/flasher`) sent the ADL reboot and NOLO answered: **RM-696, hardware revision 1603,
NOLO 2.3.6, sw-release `DFL61_HARMATTAN_40.2012.21-3_PR_003`** (variant 003 = China firmware). The owner's main image
is `..._PR_LEGACY_001-...`: [doubt] whether NOLO's downgrade check allows 003 -> LEGACY_001 at the same version
(string compare "PR_0.." < "PR_L.." suggests yes [inferred]) and the CMT note on the Flashing_N9 page (003 images
had newer modem firmware). Only matters for a restore; RAM boots do not touch it.

Kernel image: `zImage` with `omap3-n9.dtb` appended (`CONFIG_ARM_APPENDED_DTB`) [inferred: NOLO predates DT and
passes ATAGs only]. Multi-OS later: **Ubiboot** (a kernel + initramfs flashed in the kernel slot, menu, then
kexec into the chosen kernel) [inferred: maemo wiki excerpts] or our own flashed kernel.

## 4. Owner's decisions (2026-12-01)

- **Linux-hosted only.** No native EKA2 on the N9 (no time or tokens for EKA2 drivers).
- **Milestone 1 = the 808 to its UI with GPU acceleration and touch from the first boot.** Not in milestone 1:
  cellular, Wi-Fi, audio, sensors and the like (the fake modem and stand-ins stay, as on the Pixel).
- **No UI scaling yet:** the 808 renders at 360x640 and the GL server stretches it to the panel.

### Screen: stretch 4/3 on the GPU

360x640 and 480x854 have the same aspect ratio (1.778 vs 1.779) [verified: arithmetic], so a full-screen quad
scaled 4/3 (bilinear; 853 rows, one spare) fills the panel without borders. Cost: one textured quad per frame,
the same as the Pixel's 3x quad (`syborg_gl_present.h`) with another factor and linear filtering [inferred:
blur is mild at 4/3]. A 1:1 centred image (60/107 px borders) is the alternative; too small to hold keys.

### Keys (owner's decision 2026-12-01)

The N9 has Power and a volume rocker only, and the screen has no spare rows. No swipe gestures (owner: Belle FP2
has edge-pulled UI of its own). Mapping, through the GL server's buttons file as on the Pixel
(`src/hosted/glserver/buttons.h`, `[[buttons]]` in `platform/hosts/nokia-n9.toml`):

| N9 key | 808 key |
|---|---|
| Power short / held 0.7 s | lock key / power menu (`key = "power"`, as `google-sargo.toml`) |
| Volume up | Menu |
| Volume down | End (red) |

No volume control and no Call key in milestone 1. [doubt] the evdev device names and codes of the N9's keys (S1 probe).

### GPU: the SGX530 path

- Kernel side: the out-of-tree **openpvrsgx** driver (Letux/Maemo Leste, OMAP3630 build) on a mainline kernel;
  it has to be on the kernel we boot from S1 on [verified: not in mainline].
- User side: TI's non-free SGX libraries (EGL, GLES 2.0) for the same driver version [verified: Letux note,
  "microkernel and libraries remain non-free"]. No GBM: the GL server needs a second presenter beside `--kms`,
  EGL on the framebuffer (fbdev/"flip" window system) or whatever window system those libraries offer on DRM
  [doubt: which, on the Leste/Letux build].
- Our GL server on GLES 2.0: config choice already falls back to ES2 (`glserver.c:729`, `syborg_gl.c:399`)
  [verified]. ES3-only calls: `glRenderbufferStorageMultisample`/`glBlitFramebuffer` (only for MSAA surfaces,
  gated by `s->samples`), the PBO read-back (`syborg_gl.c:2159`, the shm frame path, not used by KMS)
  [verified: read]. [doubt] a full audit of ES3 calls and extensions (`GL_OES_packed_depth_stencil`, BGRA,
  NPOT) on SGX530.
- Source of truth for a working combination: Maemo Leste's N900 (SGX530, same family) packages [inferred].

## 5. Plan (milestone 1)

| Step | Work | Risk to the phone | Exit check |
|---|---|---|---|
| **S0 facts + backup under stock Harmattan** | developer mode, ssh over USB; root ([doubt]: `devel-su` without open mode); `/proc/cpuinfo`, `dmesg`, `/sys/bus/i2c/devices/*/name` (touch, display); partitions; eMMC backup to the big disk; the **stock firmware images** for a full reflash [doubt: where they still exist] | none | probe report, backup, reflash images |
| **S1 RAM-boot mainline + busybox + ssh** | mainline 6.x (the version openpvrsgx supports), `omap2plus_defconfig` + N9 bits + openpvrsgx; appended DTB; initramfs: busybox, dropbear, USB gadget ECM; 0xFFFF `-l -b` | none (RAM only) [inferred] | ssh over USB; N9 probe script: display (omapdrm/omapfb, 480x854), touch event node, Power/volume nodes, `pvrsrvkm` loaded |
| **S2 GPU proof** | TI SGX libraries in the rootfs; a GLES2 triangle + timed swaps on the panel (kmscube-like test of our own) | none | vsync-paced swaps on the panel; the frame rate measured |
| **S3 hosted on ARM32** | move the hosted kernel's I/O, data and image below `0xBF000000` (section 1); armhf builds of kn_efile and glserver; glserver's SGX presenter + 4/3 stretch; ARM32 checks (`swp`, alignment, seccomp) | none | the 808 home screen on the panel, GL-composed |
| **S4 touch + keys** | evdev touch (2 points); Power = lock/power menu, Vol+ = Menu, Vol- = End via `[[buttons]]`; `platform/hosts/nokia-n9.toml` | none | taps, Menu, End, lock work: **milestone 1** |
| later | flash the kernel so it boots without the PC; charging; then the phone services (ISI modem pass-through, audio, Wi-Fi) | flashing the kernel slot | |

## 6. Warnings

- Keep the battery charged and NOLO untouched; RAM boots cannot brick, flashing the kernel slot is recoverable
  from NOLO, a broken NOLO needs cold flash [inferred].
- A mainline kernel without the charger driver does not charge [doubt]; watch the battery in S1.
- Open mode is reported to need a full reflash for Aegis to regenerate keys if we return to Harmattan [inferred:
  forum excerpts]; the S0 images cover that.
- No firmware bytes, dumps or screenshots in git (project rule): keep them in `build/evidence` / the big disk.

## Open doubts

- [doubt] Hole below `0xBF000000` for the hosted kernel's I/O, data and image; any ROM-side assumption of `0xC8000000`.
- [doubt] N9 modem ISI server versions vs the 808's (S0b).
- [doubt] GL server: full audit of GLES 3 calls and extensions against the SGX530 (section 4).
- [verified 2026-12-02] EGL window system: GBM on omapdrm (Mesa pvr DRI), with TI's ti335x stack + drmname-shim (progress log).
- [doubt] Whether the SGX driver handles highmem pages (mem=736M keeps it off; kernel.config).
- [doubt] Whether patch 0002 (the ARM32 full cache flush) is needed for correct pictures, or only correct by reading.
- [doubt] Why the GL server died in glBindTexture last night on Leste's GLES: likely the same rev 1.2.1 code; recheck on TI's.
- [doubt] Which mainline version openpvrsgx supports today for OMAP3630.
- [doubt] Touch controller and charger chips; mainline display state on the N9 (S0/S1 probes).
- [doubt] Root under stock Harmattan without open mode.
- [doubt] Where the stock RM-696 firmware images can still be had.
- [inferred] NOLO boots unsigned kernels from RAM (`-l -b`) on the N9 as on the N900; first tried in S1.

## Sources

- 0xFFFF source: `~/work/0xFFFF/src/usb-device.c`, `src/nolo.c`, `src/device.c`
- 0xFFFF man page: https://manpages.ubuntu.com/manpages/focal/en/man1/0xFFFF.1.html
- Ubiboot (excerpts; site refused connections 2026-12-01): https://wiki.maemo.org/Ubiboot
- Flashing N9 (same): https://wiki.maemo.org/Flashing_N9
- WebKit N9 setup (Aegis, open mode): https://trac.webkit.org/wiki/SettingUpDevelopmentEnvironmentForN9?version=31
- Maemo Leste N9: https://leste.maemo.org/Nokia_N9
- Mainline DT: https://sources.debian.org/src/linux/6.1.148-1/arch/arm/boot/dts/omap3-n9.dts
- N950/N9 modem patches: https://lore.kernel.org/lkml/20160121123037.GA25193@earth/T/
- nokia-modem driver: https://sources.debian.org/src/linux/4.9.25-1/drivers/hsi/clients/nokia-modem.c
- N900 modem speech (cmt_speech): https://lkml.iu.edu/hypermail/linux/kernel/1503.0/00281.html
- pmOS N9 basic support commit: https://ayakael.net/forge/pmaports/commit/2cc6ae4a9db273ff8f4303a415089e16dc4e645f
- SGX on OMAP3 (openpvrsgx): https://www.github.com/openpvrsgx-devgroup/linux_openpvrsgx
- PowerVR thread: https://lkml.iu.edu/1908.1/06444.html
- N950 4.13 boot failure: https://lkml.indiana.edu/1710.3/02151.html
- Specs: https://m.gsmarena.com/nokia_n9-3398.php , https://m.anandtech.com/print/4461/nokia-n9-n950-officially-announced-meego-running-atop-omap-3630
- Secondary status summary: https://grokipedia.com/page/Nokia_N9 ; multi-boot: https://lpcwiki.miraheze.org/wiki/Nokia_N9

## Progress log

- 2026-12-01: owner's N9 reached NOLO through flasher 3.12 (Sync and connect + ADL reboot, `cdc_phonet`
  blacklisted): RM-696 hw 1603, NOLO 2.3.6, PR1.3 variant 003. 0xFFFF also reads it in NOLO mode.
- 2026-12-01: S1 kernel built: openpvrsgx `pvrsrvkm-7.3` (mainline 7.3 + SGX), clang 23 `LLVM=1`,
  `tools/hosted/n9/build-kernel.sh` -> `build/n9/out/zImage-n9` (7.5 MB: zImage + omap3-n9-qembian.dtb appended,
  initramfs with busybox, `tools/hosted/n9/init`, `probe.sh`, `pvrsrvkm_omap3630_sgx530_125.ko`). DT:
  `platform/hosts/nokia-n9/omap3-n9-qembian.dts` (display + touch on top of mainline omap3-n9.dts); options:
  `platform/hosts/nokia-n9/kernel.config`. SGX DDK 1.14 does not build on 7.3 (`in_irq`), so DDK 1.17.4948957;
  its user space is TI's `omap5-sgx-ddk-um-linux` (AM335x = SGX530 rev 125 like the OMAP3630), glibc armhf
  [doubt: which branch matches openpvrsgx's 1.17 ABI; the "mesa" branch offers GBM/KMS]. Not booted yet.
- 2026-12-02: the full kernel's "reset after ~50 s" is not a crash: built-in omapdrm blocks the boot ~32 s (panel
  never completes a frame), so init starts too late and a watchdog left running by NOLO resets the phone [inferred:
  the safe kernel with the same drivers as modules lives; omapdrm probe "returned 0 after 32209472 usecs"].
  Safe kernel (display/panel/touch/GPU as modules, `n9-load NAME` over telnet, `tools/hosted/n9/n9sh.py`,
  `n9log.py`) boots in 3.3 s and stays up. **Touch works** after fixing the reset GPIO to active low (maXTouch fw
  V1.6.AB, 853x479, event2); volume keys event0 (TWL keypad), Power event1. **Display:** the panel answers DCS
  (revision fe.91.96) with the N9 lane order <2 3 4 5 0 1>; the N950 order fails BTA [verified]; but no frame
  completes ("Framedone not received", commit timeouts) [doubt: TE line/te-gpios name, HS clock, or the panel's own
  init sequence; next: read Harmattan's GPL kernel (dfl61, panel-nokia-dsi / pyrenees) for the panel setup].
  Autonomous loop: udev rule `/etc/udev/rules.d/99-n9-qembian.rules` (user access to 0421, static 172.16.9.2 on the
  gadget, NM unmanaged), `tools/hosted/n9/ramboot.sh` as user reboots our kernel over telnet and loads the next.
  Next: display modules loaded by init in the full kernel (no boot block), then the panel fix.
- 2026-12-02: **display works** (owner saw the framebuffer console): two omapdrm fixes in
  `platform/hosts/nokia-n9/patches/0001-omapdrm-n9-dsi-command-mode.patch`: (1) the OMAP3 DSI FIFO-bug thresholds
  (`FEAT_OMAP3_DSI_FIFO_BUG`, old omapdss) were never applied (`manual_update` always false): now used when an OMAP3
  DSI output is enabled -> "Framedone received", probe 1.5 s instead of 32 s; (2) modeset-before-planes for manually
  updated outputs on OMAP3 (2017 N9 patch 0005, may not be needed after (1) [doubt]). Backlight starts at 0: set
  `/sys/class/backlight/4804fc00.encoder.0/brightness` to 255. Open: partial updates tear (TE GPIO 62 not used:
  himalaya entry has te_support=false; Nokia's board file: use_ext_te, ext_te_gpio 62, partial area 854 rows,
  rotate 1), fbdev "vblank wait timed out" warnings (command mode has no vblank). Full kernel now boots end to end
  (display 3.4 s, init 7 s, pvr DRM loaded); ramoops survives `reboot -f`. GPU user space: TI
  `omap5-sgx-ddk-um-linux` branch `1.17.4948957/mesa/glibc-2.35` has `targetfs/ti343x_linux` (OMAP3) libraries for
  TI's Mesa fork (pvr DRI), glibc 2.35, libdrm 2.4.110 [next: a RAM-only glibc rootfs + that Mesa].
- 2026-12-02 night: **GPU works**: openpvrsgx DDK 1.17 kernel module + Maemo Leste's SGX Mesa (`22.3.6+sgx2`,
  `sgx-ddk-um-ti343x`) with TI's ti335x `libsrv_init`/`pvrsrvctl` (the SGX530 here is core rev 1.2.5; Leste's microkernel
  is for 1.2.1: "Incompatible HW core rev (10205) and SW core rev (10201)"), `MESA_LOADER_DRIVER_OVERRIDE=pvr`:
  eglinfo GBM platform "EGL driver name: pvr", OpenGL ES. kmscube's legacy mode set fails (it passes
  DRM_FORMAT_MOD_INVALID to AddFB2) [not ours]; our GL server uses AddFB2 without modifiers.
- 2026-12-02 night: **the 808 builds and boots for an ARM32 host**: htest.py --host-arm32 (kernel side at 0x90000000,
  image 0xA0000000, ARMv7-A, divide helpers); in the PC's VM it reaches CherryWatchdog 104 (home screen) like the
  normal build. ROM variant n9 (Nokia N9 / RM-696 in the version files). Bundle + storage image ready
  (tools/hosted/n9/bundle.py, mkimage.sh -> build/n9/n9q.ext4, 2 GB, deploy.py -> MyDocs/.qembian/q.ext4).
  Charger (bq24150a) and fuel gauge (bq27200) in the DT and kernel: not yet tried on the phone.
- 2026-12-02 ~01:10-02:10: **charging solved**: the bq24153 is held off (CD pin) by the TWL5031 battery charger
  controller's watchdog unless something kicks it (Nokia's bme did); `tools/hosted/n9/charge.sh` (init starts it) kicks
  it (TWL i2c-0 0x4a reg 0xAA bit 1) and sets up the bq24153 every 5 s, as github.com/smatkovi/n950-battery-rescue
  does on the N950 [verified: +365 mA, 24 %]. The gauge is a bq27521 (0x0c mV, 0x0e mA, 0x0a 0.1 K). CMA raised to
  128 MB (scanout buffers). Storage image deployed (MyDocs/.qembian/q.ext4, mounted by init at /mnt/q).
- **GL server on the SGX530**: selftest on the panel at 4.1 fps (each frame ~3 SGX bridge calls of 45-110 ms) [doubt:
  why; CPU at NOLO's 600 MHz, no cpufreq]. **The 808 boots on the N9** (kn_efile native on the Cortex-A8; needed
  HOSTED_NO_GENERIC_TIMER: the A8 has no CNTVCT, first run died SIGILL). The GL server then dies in PowerVR's
  glBindTexture inside vg_fill (OpenVG image fill; core + tools/hosted/n9/corebt.py): bound texture on unit 0 is
  another one after a GL_INVALID_OPERATION; not the surfaceless context (--dummy-surface tried), not the adopt
  order, not the ramp unit [doubt: a texture deleted while bound, or the INVALID_OPERATION's source]. With
  SYVG_HOST=0 (OpenVG on the CPU) the phone reset itself a few minutes in and, with nothing catching NOLO, booted
  Harmattan [doubt: hang/watchdog or panic]. Since then tools/hosted/n9/nolo-catcher.sh runs on the PC: NOLO or
  Sync-and-connect -> our kernel, so a reset never strands the phone again.
- 2026-12-02 10:40-12:40: **the SGX renders correctly** (owner saw the test pattern "clean and moving"; 28.5 fps with a
  per-frame texture upload, 0 lockups, scan-out read back by tools/hosted/n9/scangrab.c). The story:
  - The 808 booted to state 104 (homescreen.exe, CherryWatchdog) on the GPU after two GL server fixes (SURF2TEX swapped a
    never-bound texture name into a framebuffer: GL_INVALID_OPERATION on PowerVR; start.sh started the phone before the
    GL server was up: software rendering, alf died), but the panel was black and the screenshot garbage.
  - The SGX "locked up" every 240 ms (HW recovery, MMU fault at the same GPU address): that was the 4 fps. With a test
    pattern without the per-frame upload: 25 fps, no lockups; with it: lockups.
  - The panel showed one line: scangrab showed the GL server's key strip squeezed into rows 3-4 and nothing else; an FBO
    read back was garbage with key-strip remnants. Every render target was written with a wrong layout.
  - Cause: **Leste's `sgx-ddk-um-ti343x` GLES is built for SGX core rev 1.2.1, the N9's SGX530 is rev 1.2.5** [inferred
    from the fix: nothing else changed]. TI's ti335x user space (branch `ti-img-sgx/kirkstone/1.17.4948957` of
    git.ti.com/graphics/omap5-sgx-ddk-um-linux: AM335x, SGX530 rev 1.2.5, with TI's own Mesa) renders right, given:
    `drmname-shim.c` (LD_PRELOAD): its libdbm makes a display device only for a DRM driver named "tilcdc" (err 19
    otherwise), so omapdrm answers "tilcdc"; its buffers come from `/dev/dma_heap/system` (kernel: DMABUF_HEAPS), sent
    to the CMA heap (`default_cma_region`) so the OMAP3 display can scan them out (no DMM: contiguous only).
  - Also found on the way: openpvrsgx made the full CPU cache flush a no-op on every ARM kernel >= 4.2 (meant for
    arm64): patch 0002. Mixing TI's GLES with Leste's DRI glue fails ("Invalid drawable", EGL_BAD_MATCH).
  - Dead ends kept out: a read-back present path (glReadPixels into dumb buffers; garbage for the same reason), no
    highmem (mem=736M, still set, [doubt] above), Mesa llvmpipe (owner: never software GL on the N9).
  - Bundle start.sh runs the GL server on TI's stack (`GLENV`); mkimage.sh puts it at /opt/ti335x with the shim.
  Next: the 808 on the SGX (it died or hung after the boot and home screens appeared on llvmpipe; owner: boot problems
  after the GPU works, which it now does).
- 2026-12-02 13:00-17:00: **the 808 on the SGX at 1 GHz: lit, touch right, but ~1 fps**. Speed work, by measurement:
  - kernel: CPU 1 GHz (cpufreq-dt built in, the OPP1G allowed although the speed-bin fuse is clear), a boot-time rng-seed
    (getrandom blocked ~170 s), BPF JIT on (the hosted seccomp filter was interpreted on every syscall), the way in
    protected from the OOM killer and the 808 + GL server in a memory-capped cgroup (the phone hung out of memory once
    with mem=736M; that cap is gone again).
  - hosted kernel (ARM32): user data mapped without exec, granted per page on a fetch (ARMv7 Linux flushes the whole
    I-cache for each executable PTE; every process switch remaps static data) — no felt change, kept.
  - GL server: per-row layer uploads on GLES 2 -> one call (no felt change: the layers were GPU surfaces);
    **--window-bound**: PowerVR waited ~250 ms in eglMakeCurrent onto the window every frame (composition 250 -> 5 ms);
    still slow: **6,252 host context switches took 63.9 s of 70 s of GL requests during boot** (~10 ms each: PowerVR
    syncs on eglMakeCurrent between contexts). Our design gives every 808 GLES context its own host context and switches
    between it and the device (OpenVG) context per command batch. Next: one host context, the 808's contexts' state
    saved/restored by the GL server.
  - Tools: perf in its own chroot on the storage image (/mnt/q/perfroot), scangrab, kstacksample, SYBORG_GL_STATS now
    times present / MakeCurrent and counts render-target changes, clears, draws and eglMakeCurrent; PHONEENV in start.sh.
  - [doubt] the 15 ms GL requests seen by the phone (GLSTAT) are all context switches: recheck after the one-context change.
- 2026-12-02 17:00-19:00: **GL server speed, found by tools, not by hand**: tools/hosted/n9/n9poke.c drives the phone
  (pointer/key rings, presents per step); the GL journal of a real boot + swipes (SYBORG_GL_JOURNAL) replayed standalone
  on the N9 (glserver --replay) reproduces the slowness with no phone at all; SYBORG_GL_STATS prints host time per
  command type (replay too), SYBORG_GL_SKIP_OP=N drops one command type, SYBORG_GL_FINISH_EACH=1 puts the GPU's time in.
  Fixed: the device context was released after every kick and taken again (QEMU's main loop): 2 x ~10 ms PowerVR sync
  per kick, gone (syborg_gl_keep_current in the GL server; 6,654 -> 5 context changes per boot); the OpenVG paint
  uber-shader (PowerVR ran every branch per pixel; the stencil pass ran it too): variants per kind / colour transform /
  blend + a colourless stencil program, replay 2 -> 4.4 frames/s (tests/glserver_vg_variants_test.py: pixel-equal to
  the generic one). Kept, no measured effect on the N9: stencil/depth discarded at OpenVG pass ends, a ring of vertex
  buffers for streamed draws, no spin waits on a one-CPU host.
  Open: the swap still waits ~200 ms per frame on the GPU (LinuxEventObjectWait; not the 100 ms event timeout: a 10 ms
  one changed nothing; not per-draw syncs: glFinish after every command leaves it at the swap) while the fills alone
  are cheap. [doubt] what the SGX does at the swap: parameter-buffer overflow (partial renders), the window's buffers
  (CMA dma-heap via drmname-shim) or TI's flush behaviour (powervr.ini FlushBehaviour/DisableDeferredTask untried).
- 2026-12-02 19:00: convex OpenVG contours (one chained convex outline) are drawn with the paint directly, no stencil
  pass (tests/glserver_vg_variants_test.py: rect, 64-edge circles both ways, star, pixel-equal; a mutation check of the
  fan is caught). Replay 4.5 fps: no measurable change; flags sweep (--window-bound, --fit, --flip-wait) all 4.4-4.9;
  powervr.ini FlushBehaviour 0/1/2, DisableDeferredTask: no change. SGX at 195 MHz: **slower** (3.4 fps), reverted:
  the per-frame wait scales with the GPU clock [inferred: a wait counted in SGX cycles, a microkernel or driver poll],
  next thing to look at (SGX microkernel timer/APM settings in sysutils_linux.c, SGXOSTimer, the EDM/kick path).
- 2026-12-02 19:00-20:00 (an outside review's plan: measure the waits, not guess): kernel-module diagnosis (patch 0004,
  `echo 1 > /sys/module/pvrsrvkm_omap3630_sgx530_125/parameters/qdiag`: every 2 s event waits woken/timed out, TA
  kicks / last-in-scene / transfers, SGX power down/up, OSSleepms callers; qdiag >= 2 dumps the outstanding sync
  objects at a timed-out wait). Found, replaying the journal:
  - one 100 ms event-wait timeout per frame; with a 10 ms timeout ~12 per frame and the same frame rate: what the frame
    waits for is really incomplete for ~100 ms (no missed wake-up). Outstanding then: one render's write (sync 378),
    the frame's write (339) and a texture read (341), unchanged across consecutive timeouts.
  - no panel needed: without KMS/GBM 5.2 frames/s; skipping the fills 16.8. Kicks are normal: ~12 TA kicks and ~3 full
    renders per frame, so each render takes ~30-60 ms; even the 28 fps test pattern spends ~17 ms per render pass.
  - the SGX powered down and up once per frame (active-power latency 2 ms, sysconfig-am3.h): now 1 s (patch 0003,
    kept: no needless power cycles), no frame-rate change.
  - no effect: glFlush at render-target switches, edge simplification of over-tessellated paths (reverted), SGX at
    195 MHz (slower, reverted), powervr.ini hints.
  [doubt] why a render pass costs 15-60 ms on this SGX530 with TI's AM335x microkernel/user space: next, the SGX HWPerf
  timestamps (TA/3D start/end per kick, SGX_HW_PERF) or PVRTune; a reference point would be the same GLES2 test under
  Harmattan's own driver on this N9 (owner's phone, Harmattan untouched).
- 2026-12-02 20:15: **the SGX's own timeline (HWPerf, patch 0004, qdiag=10)**, panel-less replay, per 2 s: ~136 3D
  passes taking **1.84 s (92% busy)**, avg 13.5 ms, max ~27 ms; TA ~37 ms; partial renders (SPM) 0; transfers ~36 ms;
  idle between renders ~0.17 s (unit: 256 SGX clocks; SGXConvertTimeStamp gives clocks/16 without EUR_CR_TIMER).
  So the GPU is pixel-bound, ~17 Mpixels/s with our shaders [inferred], and an 808 frame costs ~13 full-surface-sized
  3D passes. No sync, timer, parameter-buffer or power problem left. Next (GL server architecture): compose straight
  into the panel's window (no intermediate 360x640 pass), damage-only recomposition, no clear-only passes.
- 2026-12-02 21:00: render passes by target (SYBORG_GL_STATS, replay): per frame ~2.75 full-surface passes on 360x640
  app surfaces (~1 draw + ~1 clear each), the composition pass and the panel's. **--compose-direct**: the layers go
  straight into the panel's window (one full-screen pass instead of composition + scaled copy): 4.5 -> 5.1 frames/s on
  the replay, the last frame read back equal (mean difference 0.4, 0.1% of pixels > 24 at layer edges: filtering).
  Next: fewer full-surface passes per frame (damage-limited composition; clears that let the GPU skip tile loads;
  the app surfaces' clear + one image draw per frame).

- 2026-12-02, boot dots stepping back (owner: "frames go out of order, old ones replayed"): the phone's start.sh still
  had `--flip-wait`, and the panel (DSI command mode) sometimes took over 100 ms to finish a flip. The flip queue took
  such a flip as done: it released the buffer still on the panel, the next 91 flips failed EBUSY (frames dropped) and
  the late events completed the wrong buffers. Fixed in the queue (now `src/hosted/glserver/kms_flipq.h`): a slow flip
  stays pending, an EBUSY frame stays queued, only a flip without an event for 1 s is forced, a stray event changes
  nothing (`tests/kms_flipq_test.py`, fake kernel; the old logic fails it). start.sh redeployed from bundle.py
  (queued flips, `--compose-direct`). [doubt] that this was all of the step-backs: the owner saw none on the
  `--flip-wait` boot (slow, one lost flip, 91 EBUSY) but many on the faster queued boots before; the fixed queued boot
  is not judged yet.
- 2026-12-02, `--present-swap` (N9 only, off by default): the surface's texture becomes the scan-out image instead of a
  copy. On the journal replay restores fell 162 -> 3 once a full-surface image fill with a surface-sized scissor counts
  as a whole overwrite (ALF sets one), but fps only 5.2 -> 5.3: the old present copy was a cheap transfer blit. The
  frame budget is ~170 ms of GPU wait per frame (eglSwapBuffers), far above five full-screen passes; next a raw
  SGX fill-rate probe to tell the SGX/kernel from our shaders.
- 2026-12-02, the SGX is not slow, our paint shader was: `tools/hosted/n9/fillprobe.c` (plain GLES 2, none of our
  code; a pixel read ends each test, glFinish does not wait on this driver) on 360x640 targets: a plain textured quad
  blended 155 Mpx/s, a whole pass (bind, clear, quad) 230 Mpx/s; our OpenVG image paint 9.6 Mpx/s, the canvas copy as
  we ran it 8.5 Mpx/s (27 ms per pass). Cause, by elimination in the probe: a branch on a uniform (`uMode`) alone took
  a varying-read shader from 155 to 24 Mpx/s (evaluated per pixel); the per-pixel matrix, divide and `discard` the
  rest. Now the paint variants take the mode (image mode, pattern tiling, gradient spread) as a constant, an affine
  paint's coordinate as a varying from the vertex shader, and no bounds test when the fill's box maps inside the image
  (`tests/glserver_vg_variants_test.py`, 214 fills against the generic shader; `SYBORG_GL_VG_NO_FASTP=1` the old
  way). Journal replay, panel-less: 5.2 -> 12.1 frames/s. The composition/copy shader branched on the layer format
  and RGB out the same way: one program per (format, RGB out) now (`cp_use`, `tests/glserver_cp_variants_test.py`,
  `SYBORG_GL_CP_GENERIC=1` the old one): 12.7 -> 14.6 frames/s (the panel-less replay also reads every frame back).
  [doubt] clear-only passes measured 80 ms each in the probe (round 2): not understood; our frames have few.
- 2026-12-02 night: **decision roadmap** `docs/research/n9-speed-roadmap.md` (numbered steps with if/else rules,
  from an outside review checked against our code; the question and answer in build/n9/chatgpt-*.md, not committed).
  Two findings from the code: the GL server sleeps to its 60 Hz grid after a frame's swap in its only thread, and
  the guest's `GlLock` (d_display.cpp) is held across every synchronous GL request, so all GL clients queue behind a
  swap or that sleep [verified in code; its share of the frame not measured yet].
  - **Dynamic tick** (nkhost.cpp, tests `nk_ticktimer`; all 36 hosted tests pass): the h-tick thread sleeps until
    the next tick with work. On the N9: h-tick 10.5% -> 2.2% of the CPU while scrolling, ~980 of ~1045 ticks a
    second counted without running. Bug found on the way: ticks counted while one thread ran were charged to the
    next thread's timeslice (round robin 6 turns instead of 26; regression in nk_ticktimer).
  - **Step 0** (uibench, dynamic tick, warm runs): 7.9 / 9.1 / 9.5 fps, mean 8.8 (a cold first menu open after a
    reboot: 4.2, excluded). `--idle` (10 s on the menu grid): CPU busy 10-12% = B; scrolling 69% busy, so the CPU per
    frame C = (69 - 11) / 8.8 ~ 66 ms. B < 15%: step 6 (CPU attribution) stays before step 8. Idle background: GOOM's
    async thread 3.9%, h-tick 1.5%, nfcserver 2.1% [doubt: why nfcserver polls].
  - **Step 1** (`--vsync-hz 0`): 8.9 / 8.9 / 9.8 fps, mean 9.2: +0.4, inside the 1.0 fps rule -> step 2. The owner
    judged the phone "a way better" by eye with the dynamic tick + unpaced swaps [doubt: smoother frame spacing that
    the fps mean does not show; step 2's per-frame intervals will tell]. The phone keeps `--vsync-hz 0` for now;
    the bundle default is unchanged.
  - **Step 2** (trace: kn_efile SCHEDTRACE/GLTRACE rings + glserver `SYBORG_GL_TRACE` ring, one dump trigger
    phone.shm 0x80, `tools/hosted/n9/frametrace.py`): 71 scroll frames, median 81 ms: RUN_GUEST 40.7, RUN_SRV 10.4,
    W_GPU (server in eglSwapBuffers, CPU idle) 18.7, W_HOP (request open, nobody working) 8.4, W_GUEST 0; W_LOCK
    (beside) 7.7 [inferred from the rings]. The 808 never waits for its own timers while scrolling: guest pacing is
    out. GL round trips per frame: alfredserver 9.1 (38.6 ms), the surface update server 3.0 (32.8 ms), goom 5.6.
    Traced runs 7.9 / 8.8 / 7.6 (mean 8.1) vs untraced 8.8-9.2 [doubt: 8-12% below, at the rule's 10% edge; the
    rings cost ~1% by count].
  - **Step 4a** (glserver SIGUSR2: no layer draws, no OpenVG fills, protocol/replies/swaps kept; `uibench --skipdraw`,
    interleaved): 18.9 / 18.6 / 17.4 fps (mean 18.3) against 9.3 / 9.8 / 9.4 (mean 9.5). **The GPU's drawing halves
    the frame rate**: rule "4a >= 16" -> the GPU wait is in the chain; W_LOCK 7.7 < 10 ms -> step 9 (fewer/cheaper
    GPU passes) before step 5 (overlap). With drawing off the CPU is 79-83% busy: the CPU limit comes right after.
  - **Outside review (GPT "Astra", 2026-12-02)** of the GL layer, verified in code. Besides the renderer costs (next
    steps), two correctness bugs, both fixed with regression tests:
    - The flip queue took a flip with no event for 1 s as done and released the shown buffer (the N9's command-mode
      panel can be that slow); a late event of an old flip could also complete a newer one. Now each flip carries its
      number as the event's data, and a flip with no event in 1 s is finished by a blocking `drmModeSetCrtc` onto
      the same buffer (`kms_resync`); events with a stale number are ignored (`tests/kms_flipq_test.c`: a 1.5 s flip,
      with and without a queued frame).
    - `vg_fill` took any 4-edge SRC image fill whose box held the surface as a whole overwrite and skipped the copy
      back after a swapping present (`--present-swap`): a diamond, or an image smaller than the surface, left old
      pixels showing the swapped-in texture. Now the edges must be the surface's rectangle and the image must cover
      every pixel centre (`tests/glserver_full_overwrite_test.py`: fails on the old code by 18 and 48 pixels; the
      covering rectangle still needs no copy back). The live server prints `SYBORG_GL_STATS` at its end too.
  - **Measurement switches and a release build** (owner: "are the measurement things zero cost?"; they were not:
    two clock reads per command, ~2 us each on the N9, and getenv debug hooks on hot paths). `SYGL_DIAG` (default 1)
    wraps the statistics, counts, per-command timing, event trace, drawing skips and debug hooks in syborg_gl.c and
    glserver.c as `if (SYGL_DIAG && ...)`; `-DSYGL_DIAG=0` compiles them out. The N9 bundle uses the release build
    (`tools/hosted/n9/build-glserver.sh`; `DIAG=1` -> `build/n9/glserver-diag/` for measuring); a release server
    ignores SIGUSR2 and says so when asked for a trace. `tests/glserver_release_build_test.py` (no diagnostic code in
    the release binary, same drawing); the pixel tests pass on both builds. New for the measurement step:
    SIGUSR2 modes from `SYBORG_GL_DIAG_FILE` (all, compose, fills, sblend, off; `uibench.py --skipdraw=MODE`, which
    stops when the server does not switch) and `SYBORG_GL_COUNTS=1` (per frame: layers, pixels, opaque layers drawn
    with blending, layers hidden under a later opaque one, shader-blend copies by mode and bytes, uploads;
    `tests/glserver_diag_modes_test.py`). [doubt] the release build's gain on the N9 is not measured yet.
  - **Measurement step (2026-12-03, menu-grid scroll, uibench means of 3):** release build (SYGL_DIAG=0) 9.8 / 10.4 /
    10.2 = 10.1 fps against the measurement build 9.1 / 8.1 / 8.7 = 8.6: the server's CPU per frame 14 vs 17 ms (two
    clock reads per command were ~3 ms a frame) [inferred: two boots, boot-to-boot spread not measured]. One run
    discarded (57% idle, the taps did not act: not a slow run). Skip modes on the measurement build, interleaved, 3
    rounds: nothing skipped 9.5 / 9.6 / 9.3; shader-blend fills 8.3 / 10.4 / 8.8; composition draws 10.4 / 10.3 / 10.7;
    OpenVG fills 13.5 / 13.8 / 12.6; all 19.4 / 19.2 / 20.3. Counts per frame: one composition layer (230400 px, never
    opaque, nothing hidden), no shader-blend copies; ~12 OpenVG fills, all image paints, convex (one pass), scissored,
    0.57 Mpx, 0.75 of them the whole-surface canvas copy; ~3 render-target changes. The outside review's composition
    fixes (opaque layers unblended, hidden layers culled) and the shader-blend copy limit do not apply to this scroll.
    The fills cost ~30 ms per frame (7.7 ms of it server CPU) for ~4 ms worth of pixels at the SGX's measured rate:
    a per-fill cost, not a per-pixel one [doubt: which; next: the SGX HWPerf timeline against the server trace].
    SYBORG_GL_FINISH_EACH (glFinish after every command) did not lower the frame rate (10.1 / 8.4 / 9.1): CPU and
    GPU work already alternate. The window's eglSwapBuffers takes ~27 ms per frame with the GPU idle on entry except
    the composition's own draw; `--selftest` through the same present path on the panel runs 54 fps (18.5 ms a frame,
    flips on time): the panel and flip queue are not the limit.
  - **Which calls end the SGX's passes (2026-12-03, replay of `boot.cap` on the panel, diagnostic build):** the
    journal runs 20.9 fps with 12.1 3D passes per present (20.1 ms GPU), 26 TA kicks; the same journal on the PC
    makes ~3.6 render-target visits per frame. Switches on the diagnostic build (`SYBORG_GL_X_*`, measurement only):
    OpenVG fills off 32.0 fps / 8.0 passes; composition draws off 29.6 fps but still 12.1 passes; no rebind of the
    bound framebuffer (X_SAMEFB) TA kicks 26 -> 18.4, passes 12.1; colour paint for images, no texture parameters,
    no cover draw, no clears: all 12.0-12.1; no cover draw and no stencil discard 8.5. New: `tools/hosted/n9/kickcount.c`
    (`build-kickcount.sh`), an LD_PRELOAD ioctl counter of the PowerVR bridge calls (openpvrsgx is a DRM driver: the
    call is the bridge ID's low byte in the ioctl's argument), and `SYBORG_GL_X_KICKLOG=1`, which charges each bridge
    call to the GL call that made it (`gls_kn`: bind, clear, draw, buffer data, discard, texture copy and upload; the
    rest: eglSwapBuffers, syncs, texture definitions) and prints totals (`KICKTOT`). Bridge numbers (TI 1.17 user
    space, pvr_bridge.h / sgx_bridge.h preprocessed with the module's defines) [verified]: 90 SGX_DOKICK, 100
    SGX_SUBMITTRANSFER, 73 EVENT_OBJECT_WAIT (a CPU wait for the GPU), 7/8 ALLOC/FREE_DEVICEMEM, 12
    MHANDLE_TO_MMAP_DATA, 26 RELEASE_MMAP_DATA. Over the journal (1428 framebuffer binds, 939 draws):
    glBindFramebuffer 952 kicks; glDrawArrays 1078 kicks + 158 transfers; eglSwapBuffers and the rest 369 kicks +
    1855 waits; clears, buffer uploads and discards none. Findings: (1) every glBindFramebuffer kicks, even a rebind of
    the framebuffer already bound (seven fills in a row on one surface: one kick each) [verified]; (2) a fill's draws
    kick too, 1-7 per fill [doubt: why: TA buffer limits, a texture still being rendered, stencil state?]; (3) the
    boot's image renders make a surface, fill it, turn it into a texture and free it (commands 1/11/12/2): ~30 device
    allocations per surface and 2-7 CPU waits per free; (4) the composition's eglSwapBuffers waits 5-11 times per
    frame. Firmware reverse engineering would not change this: the passes are split by TI's user-space driver (the
    kicks are its ioctls); the kernel module only forwards them.
  - **The redundant framebuffer binds and what the SGX really spends (2026-12-03):** fix 07eb3365 (no
    glBindFramebuffer of the framebuffer already bound; `tests/glserver_fb_rebind_test.py`) on the menu-grid scroll,
    release builds, two boots each interleaved, warm runs: before 10.4 / 9.6 / 8.8 / 8.7 = 9.4 fps, after 11.6 / 10.5 /
    10.3 / 11.5 = 11.0 fps (+1.6). Kicks per frame 28 -> 12; the rest moved to the fills' draws (one TA kick per image
    fill), which do not end scenes. New measurement tools: `kickcount.c` now also counts the kicks that end a scene
    (bLastInScene in SGX_DOKICK's input, offsets from the 1.17 headers, the input size checked) and
    `tools/hosted/n9/hwperf.c` (`build-hwperf.sh`) reads the SGX's HWPerf events from user space through TI's
    libsrv_um (no kernel module change; the kernel's qdiag reader off), one line per event with its render target data
    (RTDATA); `tools/hosted/n9/hwperf_report.py` groups them into renders per target. Findings [verified]:
    (1) qdiag's "12 3D passes per present" was 3.1 renders per present, each reported as ~4 back-to-back 3D runs; the
    3.1 matches the kicks that end a scene; (2) per present on the boot replay: the composition into the window 10.3 ms,
    the app surface 6.2 ms, another surface 2.8 ms; on the live scroll the composition 10.4 ms and the app surface
    8.9 ms per frame (the app surface has ~36 image fills in busy frames); (3) composition variants on the replay
    (ms per composition render): as now 10.35; no stretch (no --fit, 1:1) 7.0 (replay 20.7 -> 23.2 fps); no blending
    8.4; nearest filtering 10.35; an ordinary uploaded texture instead of the layer's 10.35; a 16-bit (RGB565) window
    10.4 (RG16 framebuffers confirmed in debugfs): not texture layout, not filtering, not memory traffic of the
    window; (4) `tools/hosted/n9/targetprobe.c` (clear + one stretched textured quad, each frame finished, GPU time
    from HWPerf): window 480x864 5.1 ms, FBO 480x864 4.4 ms, a GBM scan-out buffer imported as an FBO
    (EGL_EXT_image_dma_buf_import works on TI's 1.17 EGL) 4.2 ms, FBO 360x640 2.75 ms. A render of a whole target has
    a floor of ~2.75 ms (360x640) / ~4.5 ms (480x864) however little is drawn; more quads in the same render are cheap
    (fillprobe: 540 Mpx/s for 20 layers in one pass); fillprobe's earlier "pass 230 Mpx/s" alternated two fully
    cleared FBOs without a scene end and is not a render's cost [inferred: the driver dropped the cleared scenes].
    The window surface is not slower than an FBO. [doubt] the composition's 10.4 ms against the probe's 5.1 ms:
    blending explains 2 ms, the rest is open (the layer texture is a render target written in the same frame?).
  - **The SGX ran at the wrong clock: a Linux clock-driver bug (2026-12-03, patch 0006).** Raising the SGX clock
    looked slower (2026-12-02: "195 MHz", 3.9 vs 5.1 fps; again today with a run-time parent switch, sgxclk.ko) while
    HWPerf showed the 3D runs 2x faster. `hwperf.c` now prints HWT lines (the host clock next to the newest entry's
    clock field): the field counts SGX clocks/16 at the real clock, and at "195.2 MHz" it ticked at 96 MHz. The
    register CM_CLKSEL_SGX (0x48004b40) held 4 where the clock tree said index 5; every odd index lost bit 0 (1->0,
    3->2, 5->4, 7->6); written by hand (devmem) the odd values stay. Cause [verified, mainline has the same code]:
    `of_ti_composite_mux_clk_setup()` (drivers/clk/ti/mux.c) zero-allocates the mux and never sets `latch`, so it is
    0 instead of -EINVAL, and `ti_clk_mux_set_parent()` ends with `ti_clk_latch(reg, 0)`: set and clear bit 0. Every
    TI composite mux (OMAP2/3/4/5 DT clocks) changed to an odd parent index is affected [inferred: SGX checked only].
    Fix: patch 0006 (latch from ti,latch-bit, else -EINVAL), `tests/n9_clk_mux_latch_test.py`; the N9 device tree
    now asks for sgx_fck from core_d2_ck (195.2 MHz). Real clocks by raw value [verified, counter against host time]:
    0 130.1, 1 97.6, 2 65.1, 3 96.0, 4 96.0, 5 CORE/2 (~195), 6 260.2, 7 156.1 MHz. The 808 boot replay (release
    server, --fit, two runs each): 130 MHz 21.1, 195 MHz 26.2 (+24%), 260 MHz 29.9 presents/s (+42%). targetprobe
    (window, ms per frame): 8.3 / 7.2 / 6.8. 260 MHz is above the SGX530's rating [inferred: 200 MHz, DM3730 data
    sheet from memory]: the owner's call. [verified] booted (kernel #82, 03:09): register 5, the GPU module
    probes, `tools/hosted/n9/sgxclock.sh check` gives "linux 195200000 from core_d2_ck, reg 5, real 195.2 MHz ok";
    the replay 25.4 / 26.3 presents/s. (`sgxclock.sh` restores the register it found; the kernel turns HWPerf on
    only with the SGX awake, so the script draws a few frames with qdiag=10 first.) The CPU is not held low either
    (owner's question): `tools/hosted/n9/cpuclk.c`, a chain of dependent ADDs against the wall clock, 994-998 MHz,
    cpufreq 1000 MHz (governor performance; DPLL1 19.2 MHz x 625 / 12, M2 1). Tools: `sgxclock.sh` (check / per parent / per raw value), `tools/hosted/n9/sgxclk/` (a GPL module
    that sets sgx_fck's parent at run time and prints the mux set-up). Corrections: (a) the ms figures in the two
    entries above used 12500 units per ms; at the real 130.1 MHz it is 8133, so they are 1.54x too small (composition
    ~15.9 ms, app surface ~13.7 ms per frame on the live scroll; targetprobe window 7.8 ms); `hwperf_report.py`
    now takes the rate from HWT lines or --mhz. (b) TI's `SGXReadHWPerfCB` reports a 200 MHz clock: the driver's
    SYS_SGX_CLOCK_SPEED constant, not the hardware's. Also checked today and ruled out: CPU memory bandwidth
    (`tools/hosted/n9/membw.c`: normal), the client's sleeps (strace: only the probe's own pauses; the GPU waits are
    EventObjectWait), DSS overlay planes (`planeprobe.c`: both VID planes accept a 360x640 XRGB8888 buffer scaled to
    480x864; on the panel [verified 2026-12-03, owner: the 8 bars fill the whole screen with the white border, no
    console through them]: the DSS scales a 360x640 XRGB8888 buffer to the panel on vid1, above the primary plane,
    in DSI command mode).
  - **Live scroll after the clock fix: the CPU side is the cap (2026-12-03).** Menu-grid scroll at 195 MHz 11.3 /
    11.6 fps (130 MHz: 11.0): the GPU clock hardly moves the live phone, while the replay (no guest) went 21 -> 26.
    CPU user 31-45%, sys 38-43%, idle 12-31%; "62-70% of the run a Symbian thread waits on the GL server, 2.6-3.7 ms
    per request" (171 requests/s, 75 blocked). The GL server's main thread over the same 5 s (`kickcount.c` with
    KICKCOUNT_PROFILE=1, an LD_PRELOAD wait profile: thread CPU, bridge ioctls by number, poll, futex on its bell):
    CPU 0.86-1.05 s, bridge calls 0.17 s (the GPU wait, EVENT_OBJECT_WAIT, not among the top four), poll 2-10 ms,
    asleep on its bell (no request) 3.5-3.8 s. Both sides mostly wait for each other [inferred: the time goes to
    hand-overs between the requester, the GL server, h-glhelper, h-irq and the hosted scheduler on one core, and to
    other Symbian threads running while the requester is blocked; not separated yet]. `GLSPINUS=0` (no spin
    before blocking; the 1 ms default was tuned on the Pixel's 8 cores): 9.3 fps, no gain (as roadmap step 8a's
    earlier note). A design for the one-core hand-over and wait scheme is being drafted (Fable, owner's
    instruction) [doubt: open until measured].
  - **Where the live scroll's kernel time goes (2026-12-03, `tools/hosted/n9/ksample.c`, `uibench.py --ksample`):**
    no perf on the phone and no syscall tracepoints (CONFIG_FTRACE_SYSCALLS off), so a system-wide CPU-clock
    sampler on perf_event_open (1 kHz, kernel call chains against /proc/kallsyms, the user r7 = the syscall number,
    named from syscall.tbl), started by uibench.sh over the measured run only. Scroll at 8.9-11.4 fps, kernel 44%
    of all samples [verified, runs ks3/ks4]: futex 13.8% (hand-overs; in every thread: homescreen, EwSrv,
    alfredser, glserver, h-glhelper, symbian, h-irq, h-tick), mmap2 7.1% (the DLL static-data remaps on process
    switches, mutils.cpp DoProcessSwitch: homescreen 2.5%, EwSrv 2.4%, nfcserver 1.2%), clock_gettime 4.1% (a
    syscall on the A8: alfredser 1.7%, goom 0.9%, !SURFACE_ 0.8%, the GL requesters [inferred: the request spin reads
    the clock every 16 rounds, hgl.cpp]), process_vm_readv 3.5% (alfredser 2.5%: hgl.cpp SelfCopy/prefetch copies
    of the guest's own memory through a syscall), openat/execve/fork ~5% (the harness's telnet polls and a periodic
    dmesg [doubt: who runs dmesg]). Every syscall takes the traced slow path (__sys_trace_return in 30% of the
    chains; __seccomp_filter in the leaves): the hosted kernel's seccomp filter [inferred]. The ARM kernel's chains
    stop at __sys_trace_return, hence the r7 attribution. Guest user time ~40% (~39 ms per frame) is itself above a
    30 fps budget [inferred: the 808 UI's own work plus hosted user-mode code, not split yet].
  - **The GL server in the real-time class (2026-12-03).** Fable's plan step 1, measured before coding with a run-time
    switch (`tools/hosted/n9/rtprio.c`; busybox chrt fails "Function not implemented"): the GL server plus the
    hosted kernel's event threads (h-irq, h-tick, h-glhelper, symbian) at SCHED_FIFO: 3.8 / 4.5 fps, h-irq 57-66%
    of the CPU in sched_yield [verified by ksample]: the hosted kernel's locks spin with sched_yield (nkhost.cpp heap
    lock, hsnd/hptr/hkeyb/hmodem Acquire, hgl.cpp ServeLock), and a FIFO thread's yield never lets the preempted
    normal-class holder run. The GL server alone at FIFO: 12.1 / 12.7 fps (baseline 8.9-11.6 over 7 runs), blocked
    GL requests 65-75/s -> 13-14/s, time waiting on the GL server 62-70% -> 47-49%, the server's run-queue wait 20% ->
    0. Made a setting: glserver `--rt-priority N` (refused unless the kernel's RT throttling is on, which this kernel
    had off: runtime = period), the host profile's `[glserver] rt_priority = 10`, start.sh turns throttling on
    (950000 of 1000000 us); tests `glserver_rt_priority_test.py`, `n9_start_sh_test.py`. Deployed (glserver-rel3,
    start.sh patched to the template): 10.0 (first run after boot) / 13.3 / 12.5 fps. Next for the kernel's own
    threads: futex-based locks instead of the yield spins (then FIFO for h-irq etc. is possible), Fable's step 2.
  - **Where the server waits for the GPU, and the present thread (2026-12-03).** The server spent ~35% of its time in
    the SGX bridge's EVENT_OBJECT_WAIT. Attribution in two steps:
    - Boot replay (GPU-bound): gdb at PVRSRVEventObjectWait with a stack scan, then breakpoints on
      libGLESv2_PVR_MESA's render-surface flush (file 0x16c54; Thumb, so `set arm force-mode thumb`; Ghidra loads the
      library at 0x10000: Ghidra address = file address + 0x10000). The flush's flag 4 means "wait for the GPU". It is
      set by the framebuffer destroy (flag 5 = kick and wait: an FBO whose render is still queued is drawn, waited for,
      then freed). glFramebufferTexture2D, glTexImage2D, glRenderbufferStorage and glCopyTex* on a texture with a
      queued render take the same path. eglSwapBuffers' flush also sets it: pvr_dri asks for the wait [verified: Ghidra
      FUN_0001ba04 adds 4 when its last argument is set, from libpvr_dri_support]. In the replay, 84 of 86
      glDeleteFramebuffers came from surf_free (the guest freeing surfaces).
    - Deferring those deletes by two presents: 26.4 -> 26.5 presents/s on the replay, 15.4 -> 15.2 fps live. No gain:
      a render that was never kicked is still kicked and waited for when deleted later. Reverted.
    - Live scroll, per-call-site counters (diag build: new tags teximg / fbtex / rbstore / deltex / delfb, KICKTOT
      printed every 300 presents with SYBORG_GL_X_KICKLOG): over ~600 presents, eglSwapBuffers 3082 waits for 12.6 s,
      about 21 ms per frame. Draws: 27 ms in total. Deletes, attachments and texture definitions: none. gdb attached
      to the live server stalls the phone (the server is SCHED_FIFO): use the counters. A gdb killed with breakpoints
      inserted kills the server (`tools/hosted/n9` live scripts now end with SIGINT and detach).
    - The roadmap's gate (step 4a) again after the clock fix and FIFO: no drawing 22.5 / 22.5 fps against 14.6 / 14.9
      fps with drawing. The GPU wait is in the chain.
    - Why the swap waits: there are no fences on the panel's buffers on this kernel [inferred]. Without the wait, a
      half-drawn buffer could reach the panel, so the wait stays; it moves off the server's thread instead.
      `glserver --present-thread`: the composition onto the window is drawn into one of two window-sized frame
      textures on the server's thread (its own 16x16 dummy surface, never the window) and flushed, not waited for. A
      present thread with a context shared with the server's has the window bound for good. It draws the texture 1:1,
      draws the key strip, swaps and page-flips (the flip queue K under a lock shared with the main loop). The
      server's thread waits only for a frame texture still being presented (one frame of lead).
    - Cost: one more full-screen pass for the GPU. Replay (GPU-bound) 25.8 -> 23.2 presents/s.
    - Live menu scroll, warm runs: **15.1 / 15.5 / 15.5 -> 19.1 / 19.2 / 19.4 fps**, single scroll steps 25-27 fps.
      Soak: 20.0 / 19.6 / 18.8, no errors.
    - Correctness (`tools/hosted/n9/ptcheck.sh`, `tests/n9_present_thread_test.py` with N9_LIVE=1): every present, a
      clean exit, the panel's last frame unshifted and equal to the old path's up to filtering (mean 0.57 of 765, 0.06%
      of the pixels over 64: the 1.333x bilinear scale into a texture rounds differently from the window on edges)
      [inferred: rounding; no row, column or pixel shift].
    - The host profile's `[glserver] present_thread = true` puts `--present-thread` into start.sh (`GLSURF=--window-bound`
      goes back).
    - Next: the CPU per frame (~44 ms with drawing off, the 22.5 fps ceiling): Fable's step 2 (fewer hops per request)
      and the guest's kernel time (futex, WSD remaps, clock reads).
  - **One mapping per process switch for large DLL data (2026-12-03, roadmap step 8b).** Kernel time by system call
    on the menu scroll (`tools/hosted/n9/ksample`, by the user r7): futex 14%, mmap2 9%, process_vm_readv 5%. The
    mmap2 calls were the switch of large DLL data (16 KB and more): one memory file per DLL per process, mapped at the
    DLL's address on each switch, 1260 maps/s for 1447 switches/s. `WSDSTAT` over 25 s: libc 7612 maps, libEGL 7611,
    libpthread 2608, libm, then small DLLs copied (sgresource 10137 copies of 2 KB). Now such data is placed in a WSD
    window (0x7c000000, 32 MB, the top of the DLL data region) and each process keeps all of its own in one sparse
    file; a switch maps the incoming process's file over the window once (`mutils.cpp` `WsdWinMap`, docs/hacks.md).
    - Maps 1273 -> 725/s (homescreen and the window server, both with libc, still alternate: one map each way). Kernel
      mmap2 time per frame -17% (faults on the touched pages included [inferred: ksample files a fault under the r7
      the thread held, so the faults after a map count as mmap2]).
    - Menu scroll, warm runs, both kernels built from the same tree: **19.1 fps (8 runs: 17.4-20.3) -> 20.1 fps (8
      runs: 19.0-20.9)**. At the roadmap's keep line (> 1.0 fps); kept, also for fewer files (one per process, not
      one per DLL per process).
    - ROM DLL data stays copied: ~9 KB a switch on the 808, cheaper to copy than one more map (~100 us here).
    - Tests: kn_efile "WSD window" (one map for all of a process's window DLLs, none when it is already in place;
      only the window owner's data counts as live for IPC). The test VM's kernel had no madvise
      (CONFIG_ADVISE_SYSCALLS off); since the 2026-12-02 review a failed discard stops the 32-bit kernel (exit 70), so
      the 808 tests stopped at the first decommit. On in `src/hosted/linux/hosted.config` (every real host has it).
  - **The GL channel's copies without a system call (2026-12-03, roadmap 8c).** Every read or write of the requester's
    memory by the GL channel (a kick's descriptor and commands, the server's callbacks and write log; `hgl.cpp`
    SelfCopy) was process_vm_readv on our own process plus getpid: 5.2% of the CPU on the menu scroll (alfredserver
    4.2%). Now `LxCpuSafeCopy` (`nkern/linux/arm/lxprobe.cpp`): a leaf copy routine whose faults the SIGSEGV/SIGBUS
    handler resumes at a return of KErrBadDescriptor, as Linux's copy_from_user with its exception table. The arm64
    build keeps process_vm_readv behind the same name [doubt: whether its translator's signal hook allows the same].
    - Kernel time in process_vm_readv 5.2% -> 0; mean of 8 warm runs: sys 43% -> 37%, idle 14% -> 21%; **20.1 ->
      19.8 fps** (one run 16.1; the others 19.7-21.0): no fps effect, the scroll is not CPU-bound at this point.
      Kept for the CPU (the roadmap's rule: not for speed).
    - Tests: nk_fault "safe copy" (alignments, lengths, bad source/destination, part-way faults); kn_gl now runs
      LxInit first (it had no fault handlers; the refused kick at address 4 killed it).
  - **Where the scroll stands (2026-12-03, after the two changes above).** Paired runs on the measurement GL server:
    no drawing 28.2 / 26.8 / 26.8 fps, drawing 21.2 / 19.5 / 20.2 fps, CPU idle ~19% in both (one no-draw run 0%).
    So drawing still costs ~12 ms a frame, and without it ~37 ms of CPU and hand-overs remain [inferred: neither the
    GPU nor the CPU alone sets 20 fps; the chain of request hand-overs between guest, kernel threads and server is the
    open question, Fable's step 2]. No single change in sight gives a large step. Paused here by the owner.
  - **The frame timeline, ready to run (2026-12-03).** The owner's point: totals (fps, CPU %, syscall shares) cannot
    say where a frame that is short of both CPU and GPU waits. The step-2 trace (2026-12-02, at 9 fps) already did
    this, but nothing since used it, and the present thread moved the swap off the thread it watched. Brought up to
    date: the GL server's ring has the present thread's jobs and swaps and the server's slot waits (two writers:
    atomic index); `frametrace.py` has W_SLOT / W_PT, the SGX's runs from HWPerf mapped to CLOCK_MONOTONIC through the
    HWT lines (rate from the first and last read, offset from the smallest lag [inferred: the method's error is that
    lag, ~0.4 ms]) and a Perfetto timeline; `frametl.py` does the restart with tracing, a warm-up, the traced scroll,
    the dump, the pull and the analysis in one command per step. Tests: `n9_frametrace_test.py` (present-thread case
    with a wrapping GPU counter), `n9_frametl_test.py`. Not run on the phone yet [doubt: HWPerf enabled by a Menu
    open/close with qdiag=10, as sgxclock.sh does with targetprobe; the rings' capacity (SCHED 16384, GLREQ 4096)
    against the time from the scroll's end to the dump].
    Correction: the SGX clock is 195.2 MHz since patch 0006 (this log above), not the 130 MHz in hwperf_report.py's
    docstring; frametl records sgx_fck and CM_CLKSEL_SGX with each run.

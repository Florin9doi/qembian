# The 808 (Belle FP2) on the Pixel 3a, full screen and smooth: roadmap (2026-11-27)

Goal (owner): the stock Nokia 808 ROM on the Pixel 3a (google-sargo) as the phone's own system, at the
panel's resolution, with the GPU doing EGL/GLES/VG so the UI does not lag. The postmarketOS + phosh run with
the shared-memory screen (`pixel-3a.md`) works but is slow and small. This document collects what we have,
explains the lag, answers "native resolution" and "Linux base or native EKA2", and gives the phases.

Tags: [verified] = read in code/files or measured; [inferred] = reasoning, not checked.

## 1. What exists (inventory)

| What | Where | State |
|---|---|---|
| Hosted EKA2: our EPL kernel as one 32-bit ARM Linux process, the ROM code runs natively | `src/hosted/`, `docs/hosted-eka2/` | N95 + 808 to home screen and apps in the aarch64 test VM [verified] |
| 808 GPU path hosted: guest EGL/GLES/VG forwarded to a GL server process (QEMU's `syborg_gl.c` on Mesa) | `src/hosted/glserver/`, `src/hosted/variant/hgl.cpp`, channel `syborg_glchan.h` v3 | works; swap paced at 60 Hz by a timer [verified] |
| Pixel bundle + first-run guide (pmOS, phosh, `run.sh view` Qt window) | `tools/hosted/device-bundle.py`, `docs/hosted-eka2/pixel-3a.md` | owner ran it (pmOS edge phosh image in `pixel_3a_boot/`, bundle `q808.tar`); "slow" [owner] |
| Speed work on hosted: pacing, process-switch remaps, vgGetMatrix shadow, HPIN | `roadmap.md` "QEMU vs hosted", "Home page 2" | 808 hosted only 7-15% slower than QEMU under TCG [verified] |
| Future designs: tickless, one host thread, per-process, SMP, JIT/AOT | `future.md` | not implemented |
| NeoSymbian: native AArch64 ILP32 EKA2 on the Pixel 3a **XL (bonito)** | `~/work/neosymbian-{kernel,docs}`, our review `docs/research/neosymbian-review.md` | see section 4 |

## 2. Why the phosh run lags

Every composed frame of the 808 takes this path today [verified: `glserver.c` `publish_frame`, `phone.py`]:

```
alf/compositor (guest) -> hgl request -> glserver (Mesa) renders the window surface
  -> glReadPixels of the whole frame (GPU->CPU, pipeline stall)
  -> memcmp + memcpy into the channel file (shm)
  -> phone.py (Python, PyQt6) polls every 8 ms, copies, scales to the window in software
  -> phosh/Wayland composites the Qt window (another GPU pass) -> panel
touch: panel -> Wayland -> Qt mouse emulation -> key/pointer ring in shm -> hosted board polls it
eglSwapBuffers answered by a 60 Hz timer, not by the panel's vblank
```

Five copies or hops per frame, two polling stages, a Python process on the frame path, a full desktop
compositor competing for the GPU, and pacing that is not locked to the panel. Each adds latency and drops
frames; the phone side itself was not the measured bottleneck under TCG (section "QEMU vs hosted" in
`roadmap.md`). Not yet measured on the Pixel: how much is the phone (Symbian CPU work) and how much the
display path (Phase 0 separates them).

## 3. Resolution: what the ROM says

- The screen size is set by **`z:\system\data\Wsini.ini`** (808, ROFS) [verified]:
  `SCR_WIDTH1 360 / SCR_HEIGHT1 640`, landscape `640x360`, `S60_SCR_STYLE_NAME1 QHDTOUCH` (S60's name for
  nHD 360x640), plus the LCD driver's reported size (our board's, from the device profile).
- The UI geometry is **not** computed from the size: Avkon reads it from the **scalable layout pack**, a CDL
  instance DLL compiled per screen style: `sys/bin/10283389.dll` (1.67 MB, the biggest layout data in the
  ROM) with `resource/Cdl/10283389_cdl_detail.rsc` [verified: files; inferred: that it holds only the
  QHDTOUCH portrait/landscape variants]. Nokia never shipped Belle above 360x640 (the E6's 640x480 used its
  own pack) [inferred].
- So changing two numbers gives a 1080-wide screen with a 360x640 layout in its corner or a wrong-variant
  layout, not a sharp big UI. Bitmaps (`.mbm`), the skin, ALF/HS widget XML, Qt Quick components and
  Java/Flash content also carry pixel sizes [inferred]. Vector parts (SVG-T icons in `.mif`, TrueType fonts)
  would scale.
- **Pixel 3a panel: 1080x2220. 3 x 360 = 1080 exactly, 3 x 640 = 1920**, leaving 300 rows [verified: arithmetic].

Options:

| | What | Look | Effort | Risk |
|---|---|---|---|---|
| A (do first) | Run 360x640, scale **3x on the GPU** at present time (one textured quad into the scanout buffer); the spare 300 rows hold drawn 808 keys (Call, Menu, End) and a status/debug strip | integer scale: sharp, every Symbian pixel = 3x3 panel pixels; the UI is ~25% larger physically than on the 808 (5.6" vs 4.0") | part of Phase 1 | none |
| B (spike done 2026-11-27: works at 3x) | 1080x1920 screen + the stock layout scaled x3 at run time: Wsini and board size, 36 LayoutPack sizes, a 78-byte scaler at the exit of Avkon's layout decoder, FBSERV pile 512 MB (`tools/res808/gen.py res30 3 0`; docs/research/808-resolution-experiments.md "Recipe") | Avkon chrome, menus, lists, popups, editors, landscape at 1080x1920 with sharp SVG icons and text [verified]; unscaled: virtual keyboard height, home-screen widget fonts, screensaver; bitmaps upscaled; third-party apps unchecked | VKB + widget fonts: days; app sweep: weeks | apps with hard-coded pixels, RTL mirroring dropped by the hook |
| C | Super-sampling on the host (VG/GL drawn at 3x) | helps only vector VG content; the 808 draws most Avkon windows in software and uploads them (`roadmap.md`, "drawer") | weeks | little gain |

Recommendation: A now (it is what "native" looks like on a 3x-nHD panel), B as a measured spike after the
phone is smooth.

## 4. Linux base or native EKA2?

| | Linux base (hosted EKA2 on the phone's mainline Linux) | Native EKA2 (NeoSymbian-style kernel on the hardware) |
|---|---|---|
| GPU (the goal) | **Mesa freedreno** for the Adreno 615: GLES 3.x, EGL on GBM, our GL server already runs on Mesa [inferred: a615 upstream; check on device in P0] | **none**: NeoSymbian draws in software into ABL's framebuffer; their GPU stage (U4) is a "stretch": an Adreno + GMU + SMMU kernel driver and a GLES/VG user driver written from scratch |
| Display | DRM/KMS: atomic page flips, vblank events, planes | ABL's framebuffer, no flip, no vsync, tearing (their smooth-ui item 9) |
| Touch/keys | evdev (rmi4, PMIC keys) | their polled I2C touch, PMIC keys |
| Device | sargo (our phone) supported by pmOS mainline | NeoSymbian targets **bonito (3a XL)**: other panel; sargo would need its own variant |
| ROM compatibility | ours: personalities, exec maps, stand-ins, the 808 already boots hosted [verified] | their kernel is 64-bit ILP32 with their own ABI; the 808's Belle personality (kabi, exec map, memory-model expectations) would have to be ported onto it |
| Audio, power, Wi-Fi, suspend | Linux drivers (audio on sargo mainline only partial [inferred from Debian/Leste notes]) | each a new native driver (they have audio and calls, Wi-Fi in progress) |
| Overhead | exec calls, interrupts and thread switches pay host costs (futex hand-overs ~10 us under TCG; natively a few us [inferred]) | none: real page-table switches, real interrupts |
| Time to a smooth 808 | weeks | a year or more, mostly the GPU |

**Decision: Linux base.** Not pmOS-the-desktop: Linux as firmware. One kernel, a minimal init, our phone
process and the GL server, nothing else on the screen. Native EKA2 stays out of the plan; revisit only if a
measured hosted overhead (exec, switch, IPC) caps the frame rate after Phase 4 and cannot be removed, and then
the cheaper step is future.md section 3/4 (one host thread, per-process), not a new kernel. From NeoSymbian
we take references only (`neosymbian-review.md`): the 256-entry raw-event queue, SWP/LDRD fix-ups, the SMP
backend shape.

## 5. Target architecture

```
 Pixel 3a, mainline Linux (pmOS sdm670 kernel), no desktop, no Android
 ┌──────────────────────────────────────────────────────────────────────────────────────┐
 │ init (src/hosted/init) ── starts glserver, then kn_efile; restarts on crash; usb ssh  │
 │                                                                                      │
 │ kn_efile: 32-bit process = the whole 808 (ROM native on the A75)                     │
 │   hboard: touch + keys from evdev (epoll, no polling) ──► hptr / keyboard IRQs       │
 │           sound ──► ALSA, battery ◄── power_supply, lights ──► DRM backlight/DPMS    │
 │   hgl ── channel (shm ring, batched calls) ──┐                                       │
 │                                              ▼                                       │
 │ glserver (64-bit): syborg_gl on Mesa freedreno, EGL on GBM                           │
 │   composed window surface ── 3x scale quad (+ key strip) ──► GBM bo ──► KMS atomic   │
 │   flip; the flip's vblank event answers the guest's eglSwapBuffers                   │
 └──────────────────────────────────────────────────────────────────────────────────────┘
 no glReadPixels, no shm frame copy, no Python, no compositor on the frame path
```

## 6. Phases

| Phase | Work | Exit check | Estimate |
|---|---|---|---|
| **P0 probe the phone** | `tools/hosted/pixel-probe.sh` on the phone (read-only, busybox sh, no dependencies; section 9): kernel + config, DRM card/connector/modes, GPU driver + firmware files, Mesa GBM/EGL/GLES libraries, input devices, partitions and boot setup | the report file; the list of what our image must carry | 1 hour (owner runs it) |
| **P1 direct KMS presenter** (done 2026-11-27) | `glserver --kms`: EGL on GBM, the composed surface's FBO drawn as a 3x quad into a scanout bo, atomic commit, page-flip event = vsync for the guest's swap (replaces the 60 Hz timer); the 300-row strip with the 808's keys; the N95/software framebuffer as a texture upload. Run under pmOS with UI `console` (no phosh) | 808 home screen full width on the panel, vsync-paced | 1-2 weeks |
| **P2 input straight from evdev** | hboard reads `/dev/input` (touch with up to 2 points: Belle pinch; Power = lock key, Vol+/- = volume keys; key strip taps = Call/Menu/End); coordinates / 3; epoll-driven IRQs, no shm ring. Take the 256-entry raw-event queue if exyin overflows show | taps, swipes and the hardware keys work | 3-5 days |
| **P3 the appliance image** | Our own boot: pmOS sdm670 kernel + a small rootfs (our init, kn_efile, glserver, Mesa + a615 firmware, dropbear over USB network); the seed drives on userdata; `sydb` hosted session over USB; flash/restore script; factory image documented as the way back | power on -> 808 boot animation without any Linux UI; ssh + sydb log/keys/screenshot work over USB | 1 week |
| **P4 speed** | Only once the 808 boots into Symbian on the phone (P1-P3); measured there, in this order: (a) why the 808 software-renders Avkon windows and uploads a full-screen image per frame while the N8 line draws offscreen (open lead: `huirenderpluginvg` + `eglwindow.dll` REglWindowBase ordinals, `roadmap.md`); (b) GL channel: queue non-returning calls, one wake per flush/query; (c) slow `ChunkBase` exec (80k/s from fbscli) fast path; (d) pin nanothreads to an A75 core, helpers to A55, governor; (e) tickless idle and one-host-thread scheduler (future.md 2-3) only if hand-overs show in the device profile | 60 fps home swipe and list scroll, Menu open < 100 ms, drawer pull >= 30 fps, on the device | 2-4 weeks |
| **P5 the phone's services on Linux** | sound (hsnd -> ALSA; sargo mainline audio is partial), battery/charging (power_supply), backlight + screen off (HWRM lights -> DRM, DPMS), vibration, RTC, screen-off idle (s2idle), Wi-Fi owned by Linux with a virtual bearer into Symbian (TUN) | a day of use: charge, sound, screen off/on, browser over Wi-Fi | 1 week each, in the owner's order |
| **P6 higher resolution (option B)** | only if the resolution experiments (docs/research/808-resolution-experiments.md) are promising: decode the layout pack, generate a 2x/3x pack, matching Wsini and LCD size | Menu, home, Settings, Messaging laid out right at 720x1280 or 1080x1920 | 2-6 weeks |
| later | real cellular (Belle's TSY speaks ISI; the Pixel's modem speaks QMI: an ISI<->QMI stand-in), camera | separate plan | months |

Order (owner, 2026-11-27): first boot into Symbian, then performance. P0 -> P1 -> P2 -> P3 give a full-screen, vsync-paced 808 that boots straight into Symbian, in about
3-4 weeks. P4 makes it smooth; its first item may be the biggest single win.

## 7. Open questions and risks

- Does freedreno run GLES 3 + surfaceless/GBM EGL on the owner's sargo kernel, and does KMS on sargo give
  vblank events on the DSI command-mode panel? (P0) [inferred yes]
- Phone-side CPU per frame natively: under TCG the drawer cost ~150 ms CPU per frame; native A75 should be
  well over 10x faster [inferred], which may still be tight for 60 fps until P4(a).
- Aftermarket panels break touch on mainline [verified: earlier note in `roadmap.md` P6].
- Seeds and firmware stay off any public place (bundle rules in `pixel-3a.md`).

## Sources

- postmarketOS, Google Pixel 3a (google-sargo): https://wiki.postmarketos.org/wiki/Google_Pixel_3a_(google-sargo)
- Debian on the Pixel 3a (audio workarounds): https://wiki.debian.org/InstallingDebianOn/Google/Pixel3a
- Maemo Leste, Pixel 3a (audio, modem notes): https://leste.maemo.org/Google_Pixel_3a
- NeoSymbian docs (local clone): `~/work/neosymbian-docs/driver-support.md`, `smooth-ui.md`, `roadmap.md`

## 8. Working on the device without the owner (remote access): LATER, not now

Owner's decision 2026-11-27: the phone is driven by hand for now. Kept for when unattended work is wanted.

The phone runs pmOS, so the access route is **ssh over the USB network** (pmOS default: phone 172.16.42.1,
PC 172.16.42.2). `adb` is not part of it: pmOS has no adbd and ssh does more. **fastboot** covers
everything below Linux.

What an agent can then do with nobody at the phone:

| Action | How | Persistent? |
|---|---|---|
| run, copy, logs, kill, install packages | `ssh`/`scp` (`tools/hosted/pixel.py`, to write in P0) | - |
| reboot | `ssh ... doas reboot` | no |
| into the bootloader | `ssh ... doas reboot bootloader` [inferred: the sdm670 kernel's PMIC reboot-mode; checked in setup step 6] | no |
| try a kernel/initramfs | `fastboot boot boot.img` (RAM only; the next reboot is the installed system again) | no |
| install our image (P3) | `fastboot flash boot` / rootfs to userdata | **yes**: the owner allows it once, then it is routine |
| scripted touch and keys | `/dev/uinput` on the phone (a virtual touchscreen with the panel's axes) | - |
| screenshots | from our GL server (P1 on) or `grim` under phosh | - |
| back to stock Android | the factory image's `flash-all.sh` over fastboot | yes, owner's decision |

Never touched by agents: bootloader, radio/modem, persist, vendor partitions, `fastboot flashing lock`.

What stays manual: a kernel that hangs before USB comes up (hold Power ~20 s, the phone boots the installed
system; a `fastboot boot` test cannot outlive that), anything at the bootloader screen by buttons, and judging
smoothness by eye or with a slow-motion video. The cable stays in (the phone charges and the USB network stays up).

### One-time setup (owner, ~10 minutes)

1. Cable to the PC; check the PC sees the phone's USB network: `ip -br addr | grep 172.16.42`, `ping 172.16.42.1`.
2. On the phone (terminal or first ssh with password): sshd on at boot: `doas apk add openssh-server && doas rc-update add sshd default`.
3. From the PC: `ssh-copy-id USER@172.16.42.1` (the account made in `pmbootstrap init`).
4. Passwordless root for that user: pmOS uses doas: `echo 'permit nopass USER' | doas tee /etc/doas.d/agent.conf`
   (doas.conf permissions 0400/0600 as doas wants).
5. No suspend while the cable is in: phosh settings, Power -> Automatic suspend off and screen blank off
   (or `gsettings set org.gnome.desktop.session idle-delay 0` as the user; suspend drops the USB network).
6. Prove the loop from the PC: `ssh USER@172.16.42.1 doas reboot bootloader`, then `fastboot devices` (as your user,
   no sudo: the udev rules from android-tools), then `fastboot reboot`, then ssh again after ~30 s.
7. Tell the agent the user name. The agent's shell is sandboxed: allow `ssh`, `scp` and `fastboot` for it
   (the permission prompts on first use, or an allowlist in `.claude/settings.json`).

## 9. P0 in detail: the probe

Purpose: only what building the boot-into-Symbian image needs. No speed, latency or boot-time work before the
808 boots into Symbian on the phone (that comes with P4, on the real thing). The earlier pmOS run already showed
the phone process itself works on this kernel (32-bit EL0, fixed mappings, seccomp, Mesa build).

Run on the phone (any terminal, or ssh), copy `tools/hosted/pixel-probe.sh` there first:
```
sh pixel-probe.sh          # as the normal user: everything except the kernel log lines
doas sh pixel-probe.sh     # as root: also the display/GPU/touch lines of the kernel log
```
It writes `pixel-probe-report.txt` and changes nothing. Dependencies: none beyond pmOS's busybox shell.

What each part decides:
| Section | Decides |
|---|---|
| kernel, config, modules | whether pmOS's kernel can be reused as-is for our image (DRM_MSM, DSI panel, RMI4 touch, PMIC keys, COMPAT, initrd, firmware loader) and which modules the initramfs must load |
| display | the DRM card and connector names and the 1080x2220 mode the GL server opens (P1) |
| GPU firmware + Mesa | which firmware files and Mesa/GBM/EGL/GLES libraries go into the image |
| input | the event nodes for touch, Power and volume (P2) |
| storage and boot | where the image goes (boot slot, userdata for the drives) and what init pmOS uses today |

## Progress log (append here; newest last)

Every session working on any phase of this plan adds a dated line: what was done, the result, the commit or
the doc with the details. Keep the phase table above current (mark a phase started/done in its row).

- 2026-11-27: plan written (inventory, lag diagnosis, resolution facts, Linux-base decision, phases P0-P6).
- 2026-11-27: P0/P6 resolution experiment handed to a separate session (808 at 1.5x = 540x960, then layout
  constant patching); its record goes to `docs/research/808-resolution-experiments.md`, screenshots to
  `./screenshots/` (owner's review, never committed).
- 2026-11-27: added section 8 (unattended access: ssh over USB + fastboot, owner's one-time setup, what stays
  manual) and section 9 (P0 measurements in detail). Waiting for the owner's setup (section 8 steps 1-7).
- 2026-11-27: owner: no remote work and no perf now; first boot into Symbian, perf after. P0 is now the
  read-only probe `tools/hosted/pixel-probe.sh` (section 9); remote access (section 8) parked.
- 2026-11-27: P6 resolution experiment 1+2 (docs/research/808-resolution-experiments.md): the 808 at 540x960
  (Wsini + board size only) panics akncapserver CdlEng 7 (no layout pack of that size); patching the 36 LayoutPack
  `size` words (10283389.dll, 10285d7b.dll) to 540x960/960x540 boots it to the home screen with the stock
  360x640 layout in the top-left corner, in every view tried and in landscape. Selection solved; scaling next.
- 2026-11-27: P6 experiment 3: an 84-byte x1.5 scaler at the exit of Avkon's layout decoder (both
  `MirrorValues` helpers of AknLayout2scalable.dll redirected) turns the 808 at 540x960 into a real 1.5x Belle
  UI (status pane, CBA, menu, lists, popups, editor, VKB, landscape; sharp SVG icons and text). Unscaled: the
  home-screen widget content and the screensaver clock (own pixel sizes). Option B is much cheaper than the
  2-6 weeks estimated: no layout compiler, the factor is a constant in the scaler. Details:
  docs/research/808-resolution-experiments.md.
- 2026-11-27: **P0 done** (report: build/pixel/pixel-probe-report.txt, not committed). Phone: pmOS edge ("Nura"),
  kernel 7.2.3-sdm670, **systemd**, greetd starts phosh; rootfs = image on userdata (/dev/loop0p2, 41 GB free);
  3.6 GB RAM; COMPAT=y, SECCOMP_FILTER=y, no /proc/sys/abi/swp (not needed by the 808).
  Display: card0 `msm_dpu`, connector **DSI-1, 1080x2220**, Samsung s6e3fa7 command-mode panel, backlight
  `ae94000.dsi.0` (0..1023). GPU: Adreno 615 up (`5000000.gpu` devfreq; render node renderD128 on the same msm
  device), firmware present (a630_sqe, a630_gmu, sdm670/sargo/a615_zap); Mesa 26.2.6 with msm_dri (freedreno),
  libgbm, libEGL, libGLESv2. Input: touch `Synaptics S3706B` (RMI4) event4, Power `pm8941_pwrkey` event0,
  Vol- `pm8941_resin` event1, Vol+ `gpio-keys` event2, haptics `drv2624` event3 (force feedback).
  Verdict: the pmOS kernel and rootfs carry everything; **no custom image needed for "boots into Symbian"**: a
  systemd unit that replaces greetd (P3 becomes small). Next: P1 (`glserver --kms`), developed on the PC first.
  The old bundle is still on the phone (~/nokia-808-rm807).
- 2026-11-27: **ground set on the phone** (owner: root use is fine). `user` has passwordless sudo
  (/etc/sudoers.d/90-qembian); packages: kmscube mesa-utils libdrm-tests evtest strace gdb rsync make file (gcc,
  g++, mesa-dev, libdrm-dev, libepoxy-dev, glib-dev, perf, python3, py3-qt6 were there). Suspend/sleep targets
  masked. `tools/hosted/pixel/install.sh` installed: /opt/qembian/current -> ~/nokia-808-rm807 (the old bundle),
  qembian.service (Conflicts=greetd; installed, NOT enabled), `qembian-mode symbian|phosh|status`.
  Checks: eglinfo GBM and surfaceless = FD615, OpenGL ES 3.2 (Mesa 26.2.6); **kmscube with greetd stopped:
  59.9 fps page flips** (vsync-paced on the command-mode panel; KMS planes: 5, the primary at 1080x2220).
  Kernel log: the GPU's firmware loads only at ~17 s (not in the initramfs: the first try at 1.9 s fails), DSI PLL
  "lock failed" twice at probe (harmless: the panel works). Traps: greetd has Restart=always (a killed greetd or
  phosh comes back in 1 s and takes the panel: stop/disable it, as qembian-mode does); kmscube over ssh exits at
  once ("user interrupted") when stdin is at EOF: feed it `sleep N |` with N about the run length.
- 2026-11-27: **P1 working: the 808 on the panel.** `glserver --kms` (EGL on GBM, the composed screen drawn
  3x = 1080x1920 at the top, nearest filtering, page flip after each composed frame, one flip pending at most;
  `syborg_gl_present.h` + tests/gl_present_layout_test.py); `--selftest 300` on the phone: 59.7 fps, 300 flips,
  0 lost events. The 808 under `qembian.service` (`KMS=1`) reaches CherryWatchdog's state 104 (home screen) in
  about a minute, no restarts; kn_efile ~16% CPU, glserver ~1% at idle. Not yet seen by the owner on the panel.
  Fixed on the way: build-syvg.sh passed -m64 on arm64 (tests/build_syvg_flags_test.py); the hosted kernel did
  not build since 2026-11-22 (memmove undeclared in the hosted libc headers; tests/hosted_modem_core_build_test.py).
  Trap: a process started from an ssh login dies with the login's scope even with setsid: run the phone as the
  service (`qembian-mode symbian`), never from an ssh session. The phone is now in Symbian mode (greetd off);
  `sudo qembian-mode phosh` gives phosh back. No touch or keys yet: P2.
- 2026-11-27: P6 3x recipe: the 808 at **1080x1920** with the run-time x3 layout scaler boots to a correct 3x Belle UI
  (home, menu, settings, popups, messaging, landscape); needs FBSERV's large-bitmap pile raised (64 MB by a TInt
  overflow on 512 MB RAM -> 512 MB) or apps die -4. Open: virtual keyboard height (~360 px, unscaled), widget fonts.
  Overlays generated by tools/res808/gen.py; recipe in docs/research/808-resolution-experiments.md "Recipe".
- 2026-11-28: **touch, buttons and the key strip; the 3x build on the phone.** The GL server reads the touchscreen
  and the buttons (KMS mode only) and writes the board's rings: touch in the picture -> the guest pixel under the
  finger at any scale and guest size (`sygl_touch`, brute-force tested for 360x640, 540x960, 1080x1920, 640x360,
  1080x2220); touch in the 300 rows below -> Call/Menu/End keys drawn there (a held key lighter; sliding off
  releases); dragging out of the picture slides along its edge; SYN_DROPPED resyncs (no stuck press); presses and
  releases are never dropped. Strip off (`STRIP=0`) or no free rows: those rows are ignored, the picture mapping is
  unchanged. Buttons: Vol +/- = volume, Power tap = lock, Power held = power menu; logind ignores the power key
  (install.sh). The phone now runs `nokia-808-res30` (the other session's 3x build, 1080x1920 at 1x + the strip;
  ~/qembian/808x3, home screen in 26 s); the 1x build stays in ~/qembian/808 (`install.sh` with that path switches
  back). Not fixed here (the resolution session's): widget fonts, keyboard height. Seen in this run, not chased:
  SosPmmHandler panic -5, mc_useragent KERN-EXEC 0. Waiting for the owner's hands-on check of touch and keys.
- 2026-11-28: P6 3x: virtual keyboard fixed (QML keyboard qmltouchinput.dll: KeypadContainer px heights x3, DLL
  rebuilt by gen.py); Avkon font metrics table x3 (all Avkon/logical fonts); GPU budget 1152 MB in the overlay (Pixel
  session's GOOM evidence). Open: keyboard key labels (Qt), widget fonts (one Xuikon function, needs a trampoline).
- 2026-11-28: system-wide scaling question answered (docs/research/808-resolution-experiments.md, last section): no
  native density-independent scaling in Symbian; near-universal via one hook per toolkit (Avkon done, Qt view
  transform, Xuikon font function), GPU upscaling for the rest; hybrid is the ceiling. Deferred.
- 2026-11-28: **performance investigation (owner: "works like shit"; check the software-rendering downgrade first,
  then where CPU and GPU time go).** Tools added: `tools/hosted/pixel/uiload.py` (repeatable swipes/Menu/scroll
  through the board's rings, presents and flips per step, `--shots DIR` screenshots), the GL server's presents/flips
  counters and on-demand screenshot in phone.shm (0xC0..0xD0), host time per VG/EGL function in the
  `SYBORG_GL_STATS` lines (`host ms by function`). Findings, in order:
  1. **System RAM: the hosted kernel gave every phone 128 MB** (the 808 has 512): at 3x FbsLargeChunk commits
     failed, alf "scan error = -4", apps killed -4. Fixed: `ram_mb` from the profile (548), tests/hosted_ram_size_test.py.
  2. **Software-rendering downgrade (docs/devices/nokia-808-rm807/frame-uploads.md)**: GOOM reads free graphics
     memory from our EGL profiling reply; at 3x with the 1x budget (128 MB) idle used 81-82 MB, peak 111 MB, while
     goomconfig.xml's low/good thresholds are 3,637/10,000 KB: a few apps away from EAlfEnableLowMemoryState and
     ALF's software path. Fixed by the resolution session (f30be82: budget x factor^2 = 1152 MB at 3x). Checked on
     the phone: idle uploads 0.0 Mpx per 5 s, eglCreatePbufferFromClientBuffer in use (the GPU path).
  3. **OpenVG uploads on the CPU, per pixel**: vgImageSubData 5.9-6.2 s of GL-server time per 5 s (2-10 Mpx):
     Image::blit's float path for any format pair but equal ones. Fixed: src/syvg/patches/0016-blit-fast-formats.patch
     (same float steps, no per-pixel objects; bit-exact for 229 format pairs, tests/vg_blit_fast_test.py): 6.3 Mpx
     now 290 ms; GL server CPU over the same workload 16.65 s -> 9.7 s.
  4. **The remaining limit is the hosted GL transport, not rendering** (GLSTAT=1, during the workload): the GL
     server busy 36-71% of wall time, of it 58-322 ms/s waiting for guest-memory callbacks, 68-449 callbacks/s at
     ~0.5-0.7 ms each, 230-490 requests/s each a synchronous round trip through polled shared memory; Symbian's own
     threads use a few % of a core. Top host functions per 5 s: vgAppendPathData 0.2-1.1 s, eglChooseConfig
     0.2-1.1 s (~20-30 ms a call), vgClearImage up to 0.77 s (CPU clears of 2 Mpx images), eglCreatePbuffer-
     FromClientBuffer 0.2-0.56 s, vgDrawPath 0.15-0.3 s, vgGetPixels up to 0.22 s. Frames: 0-23 per workload step.
  Proposed next (in this order, each measured with uiload + GLSTAT): (a) futex waits/wakes instead of
  spin+nanosleep polling on both sides of the channel, and the GL server + h-glhelper on the big cores; (b) guest
  memory read by the GL server directly (process_vm_readv / shared memfd mappings) instead of callbacks, where
  the address space is stable for the request; (c) asynchronous VG/EGL calls (no reply needed) queued and
  flushed at swaps/queries; (d) the hot functions: cache eglChooseConfig, vgClearImage as a host clear, path data
  without per-call reads. A workload trap fixed on the way: uiload's "press lock when nothing changes" locked a
  slow but unlocked phone (the script now never presses lock).
- 2026-11-28 (night, unattended): implementing docs/hosted-eka2/gl-transport-design.md (Fable design) with
  `tools/hosted/pixel/pixelbench.py run LABEL` after each step (fresh boot, uiload 2 rounds, build/pixel/bench/).
  base1: 29 presents; step 1 (attribute lists in one read, outputs not read first): 63; steps 3a+4 (GL server on a
  big core, /dev/cpu_dma_latency 50 us while requests come, big cluster `performance`, clears packed once): **233**
  (list scroll 24-32 frames per 1.4 s step). **Owner, on the phone: "this last version suddenly became way better"**
  (commit 96ce44e). The run-to-run spread is large (step 4 alone measured 43): judge single steps by "host ms by
  function", totals over several runs.
- 2026-11-28 (night, unattended, Fable design implemented): **29 -> 595 frames over the workload** (list scroll ~40 fps,
  home swipe ~34 fps). Report with the per-step table, the causes and the switches: `pixel-3a-night-2026-11-28.md`.
  Found: ~1 boot in 3 resets once (akncapserver start-up race, the service recovers; analysis in the report).
- 2026-11-28 (day): the owner chose **option 1: the stock 808 (360x640) at an integer 3x with 4x MSAA** over the
  res15/res30 builds (patched binaries) and over an "internal resolution" in the GL server (Belle's UI text and icons
  are CPU-drawn bitmaps: only vector layers would gain). The 3x nearest scale is the present blit the panel needs
  anyway (sygl_place, kms): no extra cost. MSAA: the GL server turns it off only when the guest is shown 1:1
  (`--screen WxH --msaa-at-1x 0`, H-pixel-msaa), so res30 stays at 0 and the stock 808 keeps 4x.
  `pixelbench run stock3x-msaa4` against the night's res30 `final`, frames shown (page flips) per second:
  home swipe 31/48 (res30 22/26), Menu 37 (35), list scroll 58/60 (34/42) = the panel's 60 Hz; 855 flips over the
  workload (583). Drives persist since (`/var/lib/qembian/<device>`, NVPERSIST).
- 2026-11-29: P6 Qt Quick at native density (H-808-res-qml, QEMU res30 + res15): QDeclarativeView roots laid out at the
  808's 360x640 and drawn xK through a QGraphicsView transform, components' `screen` at the 808's dpi; Car mode and
  Share match the stock 808 drawn at 3x with sharp text; keyboard keeps its number patch; Gallery (OpenGL booster
  view) not covered; home-screen widget px scaling tried and left off (slots doubled). Details:
  docs/research/808-resolution-experiments.md "QML at native density". Not tried on the Pixel yet.

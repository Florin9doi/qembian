# Pixel 3a, night of 2026-11-28: making the 808 smooth (report)

The 808 (Belle FP2, the 3x build `nokia-808-res30`: 1080x1920 on the 1080x2220 panel) runs as the Pixel 3a's system
(`qembian.service`, KMS). Overnight, unattended: the design (`gl-transport-design.md`, Fable) implemented step by
step, each step measured on the phone with the same workload. All commits are local (`git log --oneline 24cfde4..`).

## Result

`tools/hosted/pixel/pixelbench.py run LABEL`: a fresh boot, `uiload.py` 2 rounds (home swipes, Menu, list scroll up
and down, End), frames presented per step (counted at the GL server's page flips).

| run | frames over the workload | list scroll (frames per 1.4 s step) | home swipe (per 1.1 s) | what changed |
|---|---|---|---|---|
| base1 | 29 | 0-6 | 0-3 | start of the night (RAM fix, OpenVG blit fix already in) |
| step1 | 63 | 1-7 | 1-12 | attribute lists in one read; VG outputs not read first |
| step3a | 233 | 24-32 | 5-17 | GL server on a big core, shallow idle (`/dev/cpu_dma_latency`), `performance` governor; clears packed once |
| step4c | 200 | 23-30 | 1-12 | no read-back for whole-image writes; live-target clears on the GPU |
| bells1 | 235 | 27-33 | 1-14 | futex bells instead of polling (`h-glhelper` CPU 4.4 -> 1.6 s) |
| msaa0 | 361 | 27-37 | 3-32 | no MSAA at 3x (2x: 297, 4x: 235) |
| direct1 | 388 | 32-40 | 2-36 | the GL server reads guest memory directly (callbacks 184/s -> 5/s) |
| texsub4 | 382 | 34-41 | 2-35 | vgImageSubData straight into textures (uploads 455 -> 119 Mpx) |
| pace2 | 488 | 49-56 | 4-36 | swaps answered at once unless the previous vblank is pending |
| adopt1 | 513 | 48-58 | 6-37 | image render targets without copies (ADOPT / hand-back); queued flips |
| bigbuf1 | 570 | 51-61 | 9-38 | big call buffers reused (no page faults per upload) |
| calloc1 | 607 | 52-62 | 7-40 | RI images from calloc |
| **final** | **595** | **47-60** (~40 fps) | **9-38** (~34 fps) | the committed tree, statistics off |

Run-to-run spread is about +-15% (the home screen's own state differs per boot): judge one step by the GL server's
"host ms by function", totals over several runs. Owner, on the phone after steps 3a+4: "suddenly became way better".

## What was wrong, in order of the gain

1. **Wake-ups on the phone's CPUs**: the GL server and the Symbian side hand requests back and forth hundreds of times
   a second; each wake fell into CPU 7's deep idle state (2.4 ms to leave) and ran at `schedutil`'s low clock (short
   bursts never raise it). Fixed: shallow idle while requests come, `performance` on the big cluster in Symbian mode
   (`qembian-mode`), the GL server on CPU 6 next to the nanothreads on 7. Frames x3.7.
2. **The transport**: both sides polled (spin, 20 us sleeps), every read of guest memory not prefetched was a round
   trip through `h-glhelper` and an interrupt chain (0.5-0.7 ms each, up to 450/s). Fixed: futex bells
   (`syborg_glchan.h` FEAT/BELL words), direct reads with `process_vm_readv` validated by an address-space seqlock
   written in `MM::DoProcessSwitch`. Callback wait 185 -> 2-6 ms per second.
3. **4x MSAA at 1080x1920**: four samples for every surface, a third of the frame rate, for edges a 441 ppi panel does
   not show. The Pixel's KMS mode runs without MSAA (`H-pixel-msaa`, the bundle's `run.sh`; profiles keep
   4x for QEMU and the PC, changed the morning after).
4. **Swap pacing in the server's only thread**: every swap slept to the next 60 Hz tick, so alf could not start its
   next frame and nobody else could use the GPU. Now: double-buffered behaviour on the panel's own vblank.
5. **Copies of images**: per pixel float conversions in the OpenVG reference implementation (blit, clear), whole-image
   read-backs before writes that overwrite everything, a CPU image + whole-image upload for every `vgImageSubData`,
   a full-size copy into and out of every image render target (~18 a second from alf), 8 MB `memset`s for new images,
   fresh pages per upload buffer. Each fixed bit-exact or with a device test (below).
6. **Callbacks for tiny reads**: `eglChooseConfig` read its attribute list 4 bytes per round trip (20-30 ms a call);
   VG getters read their output buffers first.

Not the cause (measured): the software-rendering downgrade (GOOM): GPU memory 120-150 of 1152 MB, idle uploads 0.

## Changes (commits 78192ef .. f8d8a27)

- `src/hosted/glserver/glserver.c`: KMS presenter, input (touch/keys/strip), bells, direct reads, CPU placement,
  `/dev/cpu_dma_latency`, queued swaps on the vblank, queued page flips, screenshot and counters in phone.shm.
- `src/qemu-syborg/hw/arm/syborg_gl.c` (+ proto): `SYGL_TEX_SUB`, `SYGL_SURF_ADOPT` + SURF2TEX hand-back, host ms per
  VG/EGL function and upload/read-back counters under `SYBORG_GL_STATS` (QEMU gets the new commands too).
- `src/syvg/`: `attribs()` in pieces, `GuestBuf` OutNoRead and big-buffer slots, `khrHostImageSubData`,
  `khrHostImageClear`, pristine images, `RowFast`; RI patches 0016-0022.
- `src/hosted/`: bells and the address-space seqlock (hgl.cpp, mutils.cpp), RAM from the profile.
- Tools: `tools/hosted/pixel/{pixelbench.py,uiload.py,bootloop.sh}`, `qembian-mode` (governor).
- Tests (all pass): `glserver_test.py` (attributes, getters, TEX_SUB, ADOPT/hand-back), `glserver_bells_test.py`,
  `glserver_direct_test.py`, `vg_blit_fast_test.py`, `vg_clear_fast_test.py`, `vg_sync_skip_test.py`,
  `hosted_ram_size_test.py`, `gl_touch_map_test.py`, `gl_present_layout_test.py`.

## Known issue found tonight: ~1 boot in 3 resets once (start-up race)

`tools/hosted/pixel/bootloop.sh 6` on the phone: 2-3 of 6 boots end with "the modem resets the phone" at 17-24 s; the
service restarts and the next boot reaches the home screen (a boot then takes ~45 s instead of ~20).
- Chain (`XTRACE_THREAD=akncapserver`): `akncapserver.exe` attaches to an EwSrv property (`10003b20/2002c35a`), its
  next `SessionCreate` returns -1 (the server is not registered yet), it leaves with -1 and exits; its server name stays
  registered (our "system-critical thread exited; not faulting" hack), every restart of akncapserver and `apsexe` fails
  with -11, and sysstatemgr resets the phone.
- Not caused by: the bells/direct reads (off: 2/6), RAM (128 MB: 3/6), the 3x ROM (stock 1x: 2/6), swap pacing
  (`--swap-wait`: 2/6), the governor (`schedutil`: 3/6). Most likely start-up timing changed by the faster GL.
- Next: name the server it connects to (a probe on SessionCreate's name descriptor in akncapserver) and see which
  EwSrv start-up step registers it; then either an EwSrv-ordering fix on our side or a ROM-side wait.

## How to use and switch

- The phone boots into Symbian (`qembian-mode status`). Phosh back: `sudo qembian-mode phosh` (restores `schedutil`).
- Measure: `python3 tools/hosted/pixel/pixelbench.py run LABEL` (PC; ssh key `~/.ssh/pixel3a`); add the statistics with a
  systemd drop-in `/etc/systemd/system/qembian.service.d/stats.conf`:
  `Environment=SYBORG_GL_STATS=1`, `Environment=GLSTAT=1`, `Environment="HOSTED_ENV=GLSTAT=1"` (removed for now).
- Switches for comparisons: GL server `--swap-wait`, `--flip-wait`, `--no-strip`, `--cpu N|-2`; env `GLDIRECT=0`,
  `GLSERVER_NO_BELLS=1`, `SYVG_TEXSUB=0`; kernel `GLFUTEX=0`, `GLSPINUS=<hex us>`.

## Left (by measured cost)

- `vgImageSubData` 2.9-3.5 s per workload: alf uploads window bitmaps (sRGB_565 / A_8) every frame, ~14 Mpx/s at 3x;
  now one conversion + the driver's copy. Next: textures in the source format (RGB565, alpha) so no conversion.
- The GPU: at its top clock ~70% of the workload. A GPU profile (freedreno counters) would say whether VG stencil fills,
  composition or blits dominate.
- `vgDrawPath` 0.6 s: tessellation of every curve into 256 segments (design step 7).
- `tests/syvg/run.sh` does not link since 2026-11-10 (the library needs the GL device's glue): not from tonight.

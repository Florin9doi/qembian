# qembian on Android

> **Abandoned proof of concept** (2026-12). It still builds and runs, but the work moved to the native app in
> `android-hosted/` (no QEMU: the 808's code runs natively or translated, `docs/hosted-eka2/android/`).

A phone (first the Nokia 808 PureView) full screen on an Android phone: QEMU with our syborg board runs
inside the app (`libqemu-syborg.so`), draws straight into the app's window (syborg-gl `present=window` on
its GL thread: no frame copies), and gets touches, the front key strip (Call, Menu, End, drawn after the
808's own strip), the volume keys and a floating button (side keys, Exit). Plan and decisions:
`docs/research/android-port.md`.

Everything Android-specific is in this directory, so the release export can leave it out with one
exclude (`android/`). Outside it there are only generic hooks: syborg-gl's `present` property and its
Android EGL display (`#ifdef __ANDROID__`), and builds without FFmpeg (`SYBORG_NO_FFMPEG`).

## Build and install (PC, phone on USB with USB debugging)

```
android/native/build.sh                       # QEMU + board for arm64 (NDK r28c from ~/Android/Sdk)
(cd android && ./gradlew assembleDebug)       # the app
adb install -r android/app/build/outputs/apk/debug/app-debug.apk
python3 android/tools/make_bundle.py nokia-808-rm807   # the phone's ROM, drives, QEMU arguments
android/tools/push_bundle.sh nokia-808-rm807           # into the app's own storage (about 10 s over USB 3)
```
Then start "qembian" on the phone, unlocked and in front: the first start copies the C: drive (a few
seconds) and boots. `adb logcat -s qembian` shows QEMU's output; the phone's serial log is
`adb shell run-as org.qembian.phone cat files/devices/nokia-808-rm807/serial.log`.

Drives (C:, E:) live in `files/devices/DEVICE_ID/` and survive app and bundle updates. For a factory-fresh phone:
`adb shell run-as org.qembian.phone rm -rf files/devices/nokia-808-rm807` (the next start copies the seed again).

## State of the build (2026-11-28, evening)

Built from the tree of 2026-11-28 (APK + `libqemu-syborg.so` + the 808 bundle in `build/android/bundles/`):
- The GL work of the Pixel 3a night (docs/hosted-eka2/pixel-3a-night-2026-11-28.md) is in: everything in the
  OpenVG library and `syborg_gl.c` (blit/clear fast paths, no read-back for whole-image writes, vgImageSubData straight
  into textures, image render targets without copies, attribute lists in one read, reused call buffers). On Android
  OpenVG runs on the vCPU thread, so this is emulated-phone time saved. Not in (hosted-only): the GL channel's bells
  and direct reads, CPU pinning, the governor.
- MSAA stays 4x (`syborg-gl.msaa=4` in the bundle): the stock 360x640 808, scaled up to the panel.
- The 808 ROM has the NFC chip stand-in (docs/hacks.md H-nfc-pn544): Bounce Boing Battle and other NFC clients start.
- Multitouch (2026-11-28): the app sends every finger with its own number (`Native.touch(finger, x, y, state)`,
  state 1 down / 0 up / 2 cancelled; a finger keeps its number until it lifts), the JNI calls the touch device
  directly (`syborg_pointer_touch`, hw/arm/syborg_input.c: per-finger press state and move merging), and the
  808's exyin reports 2 pointers to the window server (docs/hacks.md H-touch-mt). Before, only the first finger
  of a gesture was followed. The device test: `tests/syborg_pointer_mt_test.py`.
- Also in (shared with the hosted Pixel build): the guest GL library's no-wait draws, inline uniforms, location
  cache, and no exec calls per GL/VG call (docs/hosted-eka2/gl-speedup-plan.md, Status). On Android these save
  emulated-CPU time (every exec call is an emulated kernel entry): the GL probe in QEMU on the PC went from 50-85 to
  145-333 fps.
- Not measured on Android yet. What to compare with the 2026-11-13 build (the plan's checklist,
  docs/research/android-port.md section 5): boot time to the home screen (`101f8766/41 = 110` in serial.log), home
  swipes and list scrolling by eye, `top -H` of the app (vCPU vs GL worker). The app passes no environment to QEMU,
  so `SYBORG_GL_STATS` (per-function GL times) is not available on the phone yet.

Build traps found 2026-11-28 (`tests/android_build_sync_test.py` keeps them closed): `native/build.sh` must copy every
`src/qemu-syborg` file the desktop build copies (`scripts/build-qemu-modern.sh`): `ui/avrec.c` (QEMU's meson build
needs it after patch 0010; there is no ffmpeg to spawn on a phone, so recording does nothing) and the generated
`hw/arm/syborg*.inc`.

## Layout

| Path | What |
|---|---|
| `native/build.sh` | glib, pixman (static), libsyvg, QEMU 11.1.3 + board, relinked as a shared library |
| `native/syborg_android.c` | JNI: start QEMU on a thread, stderr to logcat, touch/keys/exit as main-loop bottom halves, the window |
| `native/gen_epoxy_shim.py` | `<epoxy/*.h>` for the NDK: core GL from libGLESv1_CM/v3, extensions through eglGetProcAddress |
| `native/patches/` | patches for the Android QEMU tree only |
| `app/` | Kotlin, one Activity (`MainActivity`), the key strip (`KeyStrip`), the JNI bindings (`Native`) |
| `tools/make_bundle.py` | a device bundle from the device model (`tools/device.py`): files + `qemu-args.txt` + `bundle.json` |
| `tools/push_bundle.sh` | the bundle into the app's storage |

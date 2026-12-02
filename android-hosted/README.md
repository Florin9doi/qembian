# qembian hosted: the Nokia 808 as an Android app, no QEMU (project android-app)

The 808 (Belle FP2) on our hosted-arm64 kernel and translator, run by an ordinary unrooted app. Plan and milestones:
`docs/hosted-eka2/android/plan.md`; shortcuts: `docs/hosted-eka2/android/hacks.md`. Not to be confused with
`android/` (the QEMU-on-Android app, `org.qembian.phone`); both install side by side.

## How it works

- One APK for Android 10+ (API 29) on arm64-v8a and armeabi-v7a. Two phone programs (Engine.kt): **native ARM32**
  (`libsymbian32.so`, the 32-bit `kn_efile`; the CPU runs the 808's code itself; the default where the kernel runs
  AArch32, and the only engine on 32-bit-only phones) and **translated** (`libsymbian.so`, the a64 `kn_efile`:
  nucleus + ILP32 kernel image + translator; arm64-only CPUs, or the "Translate" checkbox, shown disabled where only
  one engine runs). Both in `lib/arm64-v8a/` (the 32-bit one also in `lib/armeabi-v7a/`), extracted at install (`extractNativeLibs`, legacy packaging, never stripped) and started from
  `nativeLibraryDir` by `libhostedjni.so` (vfork + execve, probe pipe on fd 3, signals reset, own process group).
- The screen: `libhostedgl.so` is the board's GL server (`src/hosted/glserver/glserver.c` + QEMU's `syborg_gl.c`) as a
  thread of the app. The phone attaches through the channel file (`GLCHAN`); the server composes on the phone's GPU
  and presents into a SurfaceView, fitted on the GPU with the aspect kept (system bars hidden; Details shows the
  checks). Touch: each finger (up to 8) goes to the phone's pointer ring in the `PHONE` file, mapped with the server's
  own fit, so it lands on the guest pixel under it.
- The firmware is never in the APK: `tools/hosted/android/firmware_pack.py` packs your composed 808 ROM, ROFS, reply
  table and drive seeds (sparse: ~460 MB), pushes them to `/sdcard/Android/data/org.qembian.hosted/files/import/`, and
  the app imports them into its own storage and writes `nk_rom.args` with its paths (`ROM_ARGS`).
- Before booting, the app checks the phone and tells what is wrong in plain words (`Checks.kt`): CPU (arm64-v8a, or armeabi-v7a
  on a 64-bit kernel; not through a native bridge), memory page size (4 KB only), Android version (10+), Linux version
  (4.17+ for the translator, 3.17+ for native ARM32),
  the phone program (extracted, executable, arm64 PIE, kernel image present), firmware (missing / to import /
  damaged), path lengths, free storage, memory, battery saver, notifications. Then it runs the phone program's own
  start check (`libsymbian.so --preflight`: page size, address space, shared memory, threads, signals, generated code;
  `src/hosted/nucleus/nu_probe.c`; on 32-bit-only phones `libsymbian32.so --preflight`, `src/hosted/rt/arm/preflight32.c`) and shows each step; a refusal or a signal (SIGSYS = blocked system call) is
  explained with what to do.
- Boot: a foreground service starts the phone program; Details shows the probe lines (`PROBE 7 wserv`), the serial
  log's tail; a report per run, the serial logs and `gl.log` are in `/sdcard/Android/data/org.qembian.hosted/files/run/`.

## Build, install, run (PC, phone on USB)

```
tools/hosted/android/gl_deps.sh       # once: the Android glib, syvg and epoxy shim the GL server links against
python3 tools/hosted/htest.py --arch arm --rom nokia-808-rm807 --build-only kn_efile   # the native ARM32 program
tools/hosted/android/m1.sh build      # the a64 kn_efile + the release APK (+ JVM unit tests)
tools/hosted/android/m1.sh install    # adb install -r --user current (owner profile only: a plain install also lands in Samsung Dual Messenger)
tools/hosted/android/m1.sh push       # the firmware pack (python3 tools/hosted/android/firmware_pack.py --push)
tools/hosted/android/m1.sh import     # or tap "Import firmware"
tools/hosted/android/m1.sh boot       # boots once the checks and the start check pass
tools/hosted/android/m1.sh pull       # serial logs and reports to build/android-hosted/device/
```

Tests: `(cd android-hosted && ./gradlew testDebugUnitTest)` (checks, probe parser, QSPARSE, ELF checks),
`tests/android_hosted_app_test.py` (app in step with the nucleus, APK layout), `tests/android_probe_test.py`,
`tests/android_firmware_pack_test.py`, `tests/nu_check_test.py`, `tests/android_seccomp_audit_test.py`,
`tests/glserver_android_test.py` (the GL server builds for Android, the APK's libhostedgl.so resolves).

## APK with the firmware inside (optional, private tests only)
Normal builds never contain firmware: you push and import your own pack. For an all-in-one test package on another
phone:

    tools/hosted/android/bundle_apk.sh [--rebuild]   # -> build/android-hosted/qembian-808-rom.apk (~500 MB)

This builds the firmware pack (firmware_pack.py) and `assembleRelease -PbundleRom=../build/android-hosted/pack`, so the
pack ends up uncompressed in the APK's assets (`assets/<rom>/`). Then it rebuilds the plain APK, so the firmware never
stays in a normal build. On first start the app imports the pack itself (Firmware.kt AssetSource), and an app update
carrying another pack replaces the installed one. A pushed pack still takes precedence. The phone programs are the
ones already built unless you pass `--rebuild`. The APK carries proprietary firmware: share it privately, and never
commit or publish it. The anti-aliasing setting (OpenVG MSAA: off, 2x, 4x; default off, because of the Adreno corners
in android/hacks.md) is on the start screen and takes effect when the app restarts.

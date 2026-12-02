# android-app: shortcuts, guesses and things worth knowing

Every shortcut of project android-app goes here (plan.md is the contract). Each entry: what, why, how to undo, with
[verified] / [inferred] / [doubt] where it applies.

## M0 (2026-12-02)

- **Two Android apps in the tree.** `android/` is the existing QEMU-on-Android app (`org.qembian.phone`, the "QEMU
  solution" M5 compares against), so this project's app is a separate Gradle project, `android-hosted/`
  (`org.qembian.hosted`). The plan said `android/`; both must install side by side on the same phone for M5.
- **`NUCLEUS_FAKE_PAGESZ=N`** (nucleus.c): a test hook that replaces the auxv page size, so the 16 KB refusal path is
  tested end to end under qemu-aarch64 (tests/nu_check_test.py), which has no page-size option. It can only make the
  check refuse: 4096 is ignored, so it never lets a 16 KB kernel through. Undo: remove with its tests.
- **`ROM_ARGS=PATH`** (src/hosted/tests/romload.h): the phone's arguments file from another place than
  `/t/nk_rom.args`. The Pixel's run.sh links `/t`, `/rom`, `/seed` as root; an app cannot, so its nk_rom.args names
  the app's own paths. Paths stay below 120 characters (romload.h buffers) [inferred: /data/user/0/org.qembian.hosted/files/ is 39 characters; the app checks the length].
- **The probe's generated code is hand-made** (nu_probe.c step 6): a few instructions written, stored, relocated and
  chained with the translator's own I-cache flush and chaining store, not real translator output. [inferred] enough to
  tell W^X / I-cache / cross-thread problems from translator bugs; the translator itself runs in the boot (XLAT: lines).
- **Probe test ranges** (nucleus.c): 0x3e000000 (memfd, 8 KB) and 0x3e100000 (fault page) in the user window, PROT_NONE
  again afterwards, before the image is loaded. [inferred] nothing maps there that early (the local window is mapped
  on demand later).
- **Exit codes**: nucleus refusals exit `100 + NU_CHECK_*` (nu_check.h), other nucleus deaths 127, the test program's
  "no ROM" 77. The app maps them to messages (Checks.kt), the PC tool too (tools/hosted/android/probe.py).
- **renameat -> renameat2** in nu_store.c and hmodem.cpp: Android 14+ allows renameat to apps only through
  SECCOMP_ALLOWLIST_APP (seccomp-audit.md). Not a shortcut: a fix; listed because the ARM32 build changed with it.
- [verified] **memfd PROT_EXEC under untrusted_app SELinux**: allowed; probe step 3 mapped it RWX in both views on the
  S23 (Android 17, 2026-12-02, m1-report.md).
- [known, not ours; fixed in 3c26eaa8] kn_efile's `DThread::Context` check failed in the htest a64 VM with and without the probe (1 of 40
  user threads with sp/pc 0): the open doubt in `../arm64/hacks.md` ("exec entry does not save the user registers").

## M1 (2026-12-02, S23 Ultra)

- **The phone program is spawned with vfork + execve** (hostedjni.c), not posix_spawn: bionic's posix_spawn child
  exits 127 without saying why when a file action or the exec fails. An error pipe reports {stage, errno}; the child
  resets signals with the raw rt_sigaction syscall (ART's libsigchain wraps sigaction) and clears the mask before
  exec (ART blocks SIGQUIT/SIGUSR1). Regression: tests/android_hosted_app_test.py `test_spawn_says_why`.
- **Logs are created 0660** so `adb pull` can read them (the app's external files dir; 0600 files are unreadable to
  the shell user). `m1.sh pull` copies file by file.
- **Restart after a start-up reset** (Phone.kt): exit 3 (hmodem.cpp: sysstatemgr asked for a reset) restarts the boot
  up to 3 times, as the Pixel's qembian.service does. Not for the start check, not after Stop. Undo when the reset is
  gone. [inferred] in M1 every headless boot resets (M3 brings the GL server) (alfredserver dies without a GL server); m1-report.md.
- **adb's boot action boots from the start check's end** (`Phone.afterCheck`), not from the screen's refresh.
- **Android 17 (API 37) is newer than targetSdk 36**: the app warns ("newer than the newest tested") and runs; every
  probe step passed on it.
- **mmap_min_addr is unreadable to apps** (EACCES): the nucleus's 0x10000 fallback is used, and was right on the S23
  [verified]; a kernel with a higher minimum would refuse at `reserve` with a message.

## Engines: native ARM32 by default, the translator where the CPU cannot (2026-12-02)

- **Two phone programs in one APK**: `lib/arm64-v8a/libsymbian.so` (a64 kn_efile + translator) and
  `lib/arm64-v8a/libsymbian32.so` (the 32-bit kn_efile, `htest.py --arch arm`). The ELF32 file sits in the arm64
  directory because Android extracts only the app's own ABI directory; it is exec'd, never loaded, so the installer
  does not check it [verified: S23 installed and ran it]. Engine.kt picks one; android_hosted_app_test checks both.
- **Native ARM32 is the default** wherever the kernel runs 32-bit code (owner 2026-12-02): `Build.SUPPORTED_32_BIT_ABIS`
  and `/sys/devices/system/cpu/aarch32_el0` (readable by apps [verified]). The S23 Ultra runs AArch32 on 5 of 8 cores
  (A510 0-2, A710 5-6; not the A715 3-4 or the X3 7): the kernel keeps the 32-bit process on them, and HPIN is the
  fastest of them (cpu 6). The translator (fastest cores, a code store of 35-71 MB, more power [inferred]) is a checkbox
  on the start screen, shown only where native ARM32 runs; arm64-only phones always translate.
- **Fallback**: a native boot that dies before its kernel runs (spawn refused, SIGILL, SIGSYS: no `PROBE 7 boot`) boots
  translated at once and the app remembers it for the installed version (prefs `engine`); by hand (adb `--es engine
  native32`) it is tried again. Tests: EngineTest `fallBackOnlyWhenTheKernelNeverRan`, `failedNativeIsRemembered`.
- [inferred] **The start check is the a64 nucleus's where it runs**: on a phone with arm64 it covers the sandbox, memory
  and generated code for both engines, not 32-bit exec (the fallback covers that). A 32-bit-only phone runs the 32-bit
  program's own check (next section).
- [doubt] **The seccomp audit covers the a64 program only**: the app's filter has a separate arm (compat) list. The
  native boot on the S23 ran 69 s with no SIGSYS, but the 32-bit program's calls are not audited yet.
- [doubt] **Native and translated end headless boots differently**: translated, sysstatemgr goes to state 117 and asks
  for a reset (exit 3); native, it goes to 116, sends MTC 0x38 and waits (no reset, the process stays). Both start the
  same 55 processes in the same time (DRMHELPERSERVER 3365 ms native on an A710, 3459 ms translated warm on the X3).
  Look again with the display (M3).
- [doubt] **Which engine is faster** is not measured: the boot timeline is not CPU-bound. Measure with tools/gl_bench.py
  (UI) once M3 shows frames, both engines, same phone.
- SWP emulation (`/proc/sys/abi/swp`) cannot be set by an app and is off by default; the 808 needs none
  [verified: ../pixel-3a.md]. Other firmwares with SWP in EUSER would need the 32-bit program to emulate it itself.

## The screen: the GL server in the app (2026-12-02)

- **The GL server is a thread of the app** (`libhostedgl.so`: hostedgl.c includes glserver.c with `main` renamed),
  not a process: an ANativeWindow cannot leave the app process (plan.md "the renderer stays in the parent"). It runs
  `present=window` (QEMU's Android path in syborg_gl.c): the screen fitted to the SurfaceView on the GPU, aspect kept,
  centred. Started once per app process, `syborg_gl_reset` + the board's channel words cleared before each new phone
  (`glserver_android_reset`). Window hand-over and reset are posted by the app and done on the server's own loop
  (GL thread); `setWindow(null)` waits until the server let the old window go (surfaceDestroyed contract).
- **Bells and direct reads work in an app** [verified S23]: the shared futexes on the channel file, and
  `process_vm_readv` from the app into its child (the board's nonce check passed: "direct guest reads on").
- **GL settings travel with the firmware pack** (manifest `gl`: gl-identity.txt and egl-configs.txt from the device
  profile, --gpu-memory-mb, --msaa, the screen size); the app writes gl.args / gl.screen at import. A pack from
  before has no screen: the app boots without one and says so (re-push, re-import).
- **The epoxy shim maps `epoxy_glX` to `glX`** (android/native/gen_epoxy_shim.py): syborg_gl.c's GPU statistics call
  libepoxy's own names; the shim only mapped extension functions before. Applies to the QEMU app too.
- **glserver.c**: `--no-strip` / `--touch-transform` only with GLSERVER_KMS (they set variables of the KMS part;
  every build without gbm/libdrm failed). Regression: tests/glserver_android_test.py `test_host_without_kms`.
- **Full screen**: the title bar is hidden for good (edge to edge since targetSdk 35: it covered the window's top
  rows); the system bars hide while the phone's screen shows (a swipe brings them back for a moment); the details view
  is padded by the bars' insets.
- **Touch** is written by the app into the `PHONE` file's pointer ring (no input thread in the server: Android delivers
  MotionEvents to the view), each Android pointer in a ring slot 0-7, mapped with the server's own `sygl_place` /
  `sygl_touch`. A finger that lands on the black bars is ignored. [verified: Photos opened from a tap on the S23]
- [doubt] **No picture without GL composition**: present=window has no read-back, so a screen the phone draws in its
  frame buffer only (none seen on the 808 so far) would stay black. The board's copy is in the PHONE file (header +
  pixels at 0x1000): the server could present it when no GL frame came (phone.py does that).
- [doubt] **The keys**: none yet (Call, End, Menu, volume, camera, power). Android's volume keys and a key strip are
  next.
- [doubt] **glserver.c's Android hunks are not committed yet** (2026-12-02): they sit in the working tree beside
  another session's uncommitted panel work (GLCHAN_W_PANEL*, `--panel`, touch_mt.h, syborg_glchan.h), which they use,
  and HEAD's glserver.c does not build on its own (two option parsers). Commit them with or after that work: the
  `#ifdef __ANDROID__` block before main(), present=window after realize, the AndStop/and_poll lines at the top of
  the request loop, and the GLSERVER_KMS guard around --no-strip..--touch-transform.

## Keys and the floating menu (2026-12-02)
- The 808 lock screen takes no touch, so the app needs the hardware keys. The manifest has `"keys"`
  (firmware_pack.py keys_list, from `models/nokia-808-rm807/keymap.toml` via tools/device.py), and the import writes keys.json.
  `Gl.key(scan, down)` (hostedgl.c) writes the PHONE file's key ring, the same ring as tools/hosted/phone.py push_key.
- The screen has a strip of front keys (KeyStrip.kt, Call, Menu and End by `col`) and a draggable floating "≡"
  button, as in the QEMU app. Its menu lists the side keys (Lock first), "Power (hold)", Details, Restart and Stop.
  A key press from the menu is down, then up after 150 ms; a Power hold lasts 1500 ms. These are fixed lengths, not taps
  of real length [inferred: enough for the 808's key repeat and long-press thresholds; [doubt] the long-press threshold of
  the switch-off menu is not checked].
- While the screen shows, Android's volume keys are the 808's volume keys, and Back is eaten (a stray edge swipe left
  the phone; Details is in the menu).
- With the GL server showing the screen, the environment has NOMIRROR=1 (no frame buffer copy into the PHONE file).
- Install: `adb install -r --user current`. A plain adb install on Samsung also installs into Dual Messenger's user 95
  (two icons). The old copy was removed with `pm uninstall --user 95 org.qembian.hosted`.
- Not tested: the floating menu with a real tap on the S23. The screen showed Samsung's screenshot toolbar while I
  tested and took the tap [doubt].

## Square skin-frame corners in the app: MSAA off (2026-12-02, owner's dialer photo)
- In the app (native ARM32 on the S23, Adreno 740), every rounded skin frame (the dialer's keys, the number field,
  the green call button) was drawn with square corners and dark speckles, and the number field had a dashed vertical
  line. The same dialer in desktop QEMU (Mesa radeonsi, GLES 3.2, 4x MSAA) has clean corners.
- Fix (9a5ac23c): Gl.kt starts the GL server with `--msaa 0` after the profile's arguments, so OpenVG surfaces are
  not multisampled. The owner confirmed it on the S23 ("looks nice now") [verified]. The cost: OpenVG edges are
  not anti-aliased (slightly jaggier than a real 808).
- [doubt] Why 4x MSAA OpenVG surfaces lose the frame pieces' transparency on Adreno 740 but not on Mesa (the resolve,
  the MS buffer's first fill, or the stencil-and-cover with samples, in syborg_gl.c). Once that is found, the app
  can turn anti-aliasing back on. Whether the Pixel 3a's Adreno 615 shows the same is not checked.
- Ruled out before the fix, by reading the code: Android's window blending, VFP/NEON clobbered by DivertHook (the
  32-bit kernel is soft-float), a stale Android syvg build, surface formats.

## One APK for Android 10+, arm64 and armv7 (2026-12-02)
- minSdk 29. The ABIs are arm64-v8a (libsymbian.so for the translator, libsymbian32.so) and armeabi-v7a (libsymbian32.so).
  Both have libhostedgl.so and libhostedjni.so. The deps are built per ABI at API 29 in
  build/android-hosted/deps/<abi> (gl_deps.sh, with ANDROID_ABI/ANDROID_API/ANDROID_OUT/ANDROID_NO_PIXMAN for
  android/native/build.sh). The QEMU app's build/android stays at arm64 and API 30.
- A 32-bit-only phone (no SUPPORTED_64_BIT_ABIS) runs native ARM32 only. The translator is never chosen and nothing
  falls back to it; its checkbox stays on screen, disabled with the reason (as on a 64-bit-only CPU, where it is on and
  disabled). The start check is the 32-bit program's own: `kn_efile --preflight` (src/hosted/rt/hrt.c ->
  src/hosted/rt/arm/preflight32.c, before any constructor). It checks page size; the fixed regions of the layout
  (user window, RAM code, DLL data, trampolines, ROM, 0xC0000000-0xD0000000) mapped with NOREPLACE and given back;
  memfd with two views; a thread, a futex, a signal; generated code run; ROM_ARGS and its paths. It uses the nucleus's
  probe format and refusal codes (exit 100 + NAMES index). Verified by hand on the S23 (all ok; a bad ROM_ARGS gives
  exit 107 "image"). [inferred] The extents of the user window and ROM regions are generous guesses.
- A true 32-bit Linux kernel (`os.arch` "armv7l"; an arm64 kernel reports "aarch64" or "armv8l", seen on the S23) is
  refused by Checks.cpu. Its user space ends below 0xC0000000, and the 32-bit program is linked at 0xD0000000, so
  exec fails before any check. [inferred] It would need the N9-style build (HOSTED_KSIDE_BASE 0x90000000, ROM variant
  n9).
- Kernels older than 4.17 (common on Android 10) ignore MAP_FIXED_NOREPLACE and take the address as a hint.
  src/hosted/rt/arm/hrt_cpu.c hmmap turns "mapped elsewhere" into -EEXIST and unmaps it, which is what 4.17+ does.
  So native ARM32 needs only memfd_create (3.17), and the translator still needs 4.17. [doubt] Not run on a kernel
  older than 4.17 yet.
- Android 10 has no WindowInsets.Type or insetsController: there the app uses the old inset fields and
  SYSTEM_UI_FLAG_* full screen.

## Turned 808 screen on a friend's phone (2026-12-02)
- The screenshot showed the 808's menu drawn turned 90 degrees with its bottom cut off, under a portrait Android UI.
  This is the "landscape stuck" of docs/hostbridge/sensors.md: the stock camera stack has no hardware and dies in
  its start-up window after switching the window server to landscape [inferred: the friend opened Camera; not asked].
  The hosted board has no accelerometer model (the sensor registers are plain memory, a zero vector), so nothing
  turns it back.
- Fix: the app's packs are built from the ROM variant camera-hostbridge (our camera plug-in: an error screen
  instead of a crash; verified in QEMU, docs/hostbridge/sensors.md) by m1.sh push and bundle_apk.sh. The activity
  is locked to portrait. [doubt] A phone already stuck needs a restart of the 808 (Restart in the menu).

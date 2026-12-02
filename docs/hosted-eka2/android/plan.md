# Symbian on Android without QEMU: plan (project `android-app`)

The Nokia 808 (Belle FP2) as an ordinary, unrooted Android app. It is built on the hosted-arm64 design
(`docs/hosted-eka2/arm64/architecture.md`): our EKA2 kernel runs natively as AArch64 code with 32-bit pointers, loaded
below 4 GB by a 64-bit nucleus, and the phone's ARM32/Thumb user side goes through our own translator. Short name:
**native hosted kernel with ARM32/Thumb dynamic binary translation**. No QEMU, no KVM, no root, no AArch32 hardware.

Sources: the assessment `docs/hosted-eka2/arm64/android.md` (2026-12-02) and an outside review of it (ChatGPT,
2026-12-02, pasted by the owner), merged here. Each claim is marked [verified] (checked in our code or measured),
[inferred] (a best guess, with the reason) or [doubt] (to check).

## Goal and first milestone

**M1 (the central claim):** on a stock Samsung S23 Ultra (owner's phone, unrooted), a release-target APK, with **no
adb settings changes**, boots the 808 headless to WSERV twice: once with an empty translation store (cold) and once from
the store (warm). Both are reported with host page size, timings and the `XLAT:` counters.

Until M1 passes, no Kotlin services, audio, telephony or polish.

## Facts settled by checking our tree (2026-12-02)

- [verified] `kn_efile` (nucleus + kernel image) is a **static PIE with no `PT_INTERP`**: `readelf -lW` shows two
  `PT_LOAD`s at offset 0 (RX, align 64 KB) and RW, entry 0x914c. Linux places it wherever it chooses (PIE: high), so
  no fixed-address loader and no leftover glibc interpreter path.
- [verified] The nucleus reserves `[mmap_min_addr, 4 GB)` with `MAP_FIXED_NOREPLACE` and **checks the returned
  address** (`nucleus.c` "the reservation": `r != m->lo` -> `nu_die`). If `/proc/sys/vm/mmap_min_addr` cannot be read
  (an app's SELinux may deny it), it falls back to 0x10000, above Android's usual 32768 [inferred].
- [verified] **4 KB pages are hard-wired**: `NU_PAGE 4096` (nucleus.c), `page_shift = 12` (nu_xlat.c), and the
  memory model commits, guards and protects 4 KB pages (lxwin32/mlocal). On a 16 KB-page kernel, one host page holds
  four guest pages, so guard pages, per-page rights and the translator's write-protect for code that changes break.
  **Scope: 4 KB-page hosts only** for now. The nucleus must check `AT_PAGESZ` at start and stop with a clear message
  (task `android-pagesize-guard`). The S23 Ultra's stock kernel uses 4 KB pages [inferred: 16 KB is a developer option
  on a few Pixels with Android 15+; check it in M1's report].
- [verified: design, jit-abi.md] **The user/kernel boundary while guest code runs.** Translated code never uses a guest
  address as a host address. Every data access is `[x8, wA, uxtw]`, with x8 the guest view's base, a 4 GB-aligned
  mirror of user memory only. Everything at and above 0xC0000000 (kernel data, the kernel image) is **not mapped in that
  view at all**, so a guest pointer into the kernel faults whatever another thread is doing in the nucleus or the
  kernel; no permission flipping is involved. The kernel's own accesses use the real low addresses. Guest branches go
  through the translator's lookup, never to a raw address. [inferred] C helpers (`xh_*`) reach guest memory the same
  way: the new session confirms it in `src/hosted/xlat/helpers`. With `NUCLEUS_NOMIRROR=1` (no view) the emitter falls
  back to software checks.
- [verified] The kernel's raw Linux calls (signal actions, alternate signal stacks, signal frames, `clone`, futex,
  affinity) are the same Linux arm64 ABI on Android as on postmarketOS. The kernel image is ILP32, so pointer-carrying
  structures were laid out by hand in P0.1 (`arm64/p0-facts.md`). What Android can change is **which calls and flags
  the app filter allows**, not the layouts. M1's probe exercises each path (below).
- [verified: Pixel 3a, 2026-12-02] A second boot loads 131k translated blocks from the store in 1.2 s. That measures
  cache loading only, not a steady-state speed-up or power: **no speed claim against QEMU until measured** (task
  `android-vs-qemu`).

## Open questions, with the test that answers each

| Question | Test |
|---|---|
| Does the app seccomp filter allow every call and flag we use? The filter is generated from bionic's `SYSCALLS.TXT` **plus** `SECCOMP_ALLOWLIST_APP.TXT` **minus** `SECCOMP_BLOCKLIST_APP.TXT` (AOSP). | Static audit: our list (`grep` of src/hosted rt, nucleus, nkern, kernel, memmodel: ~40 calls) against those three files at the S23's Android version. Dynamic: M1's probe. |
| Is the low 4 GB free after `execve` from an app process? | M1 probe: `/proc/self/maps` at `_start`, before the reservation. |
| JIT under the app's SELinux domain: AOSP grants app domains `execmem` (`system/sepolicy/private/app.te`). But a successful RWX `mmap` proves only the allocation. | M1 probe: translate a block, **load a stored block, relocate it, patch a chain, flush the I-cache, run it on another thread**. |
| The phantom process killer: Android tracks forked native children and trims them by the parent's importance; a foreground service is a lifecycle aid, **not an exemption**. | M2: screen off, background, recovery after the child dies, each a separate milestone. No developer settings in the success criteria. |
| Signals: delivery, `sigreturn`, alternate stacks, the kernel's diversions and interrupts. | M1 probe and the boot itself. |

## Architecture of the app

- **The parent:** the Android app process (Kotlin + a small NDK library). It owns the activity, `SurfaceView`, input,
  the foreground service, the Android APIs, and (later) Telecom.
- **The child:** the phone, `libsymbian.so`, which is today's a64 `kn_efile` (nucleus + kernel image + trailer). It is
  shipped in `lib/arm64-v8a/`, extracted at install (`extractNativeLibs=true`, `useLegacyPackaging`), and started with
  `execve` from `ApplicationInfo.nativeLibraryDir`. Since Android 10, executing files from the app's writable home is
  blocked; the native library directory is allowed [inferred: Termux uses this]. **Verify on the installed APK** that
  the file was extracted and is executable.
- **Channels** (as on the Pixel; `GLCHAN`, `PHONE` shm, host bridge socket) between parent and child: shared memory
  (memfd or ashmem passed over a unix socket) and unix sockets in the app's private directory. Milestone reports go over
  an **inherited pipe**.
- **The renderer stays in the parent.** The GL server's KMS output is replaced by EGL/GLES on the `SurfaceView`'s
  `ANativeWindow`. Android's EGL libraries never enter the nucleus's address space. Early lifecycle test: destroy and
  recreate the surface while Symbian keeps running. The cross-process `AHardwareBuffer` variant is deferred until a
  measurement asks for it.
- **The store, drives and ROM** live in the app's files directory: `XLAT_STORE` with `XLAT_STORE_MB`
  (`arm64/store-budget.md`), C:/E: as on the Pixel (`PERSIST`), the ROM and ROFS images. The firmware is never in the
  APK: the user imports their own 808 images.
- **Host page size:** 4 KB only (above).

## Telephony: real calls without root

[inferred, from the Android API] An app the user picks as the **default dialer** (`RoleManager.ROLE_DIALER`) gets an
`InCallService` for real cellular calls, while Android owns the modem and the voice audio path. The bridge translates
dial, answer, hang-up and call-state events between Android Telecom and our simulated Symbian telephony back end (the
fake modem's ISI replies, `platform/isi/`, the hostbridge modem service). The user sees **the Belle dialer ring for a
real incoming call and answer it**. SMS goes through `SmsManager` with the SMS role or permission. This replaces "real
modem needs root" in `arm64/android.md`. It comes after M1–M3.

## Root

Root is **not** on this project's path. UID 0 stays subject to SELinux. Stopping SurfaceFlinger does not mean the stock
display and GPU stack can run our postmarketOS KMS GL server unchanged: that would be a separate device port. Direct
KMS and modem ownership are out of scope.

## Milestones

| M | What | Done when |
|---|---|---|
| M0 | Guard rails in our tree | the nucleus refuses non-4 KB pages with a message; the seccomp audit is written up; the probe mode exists in `kn_efile` (milestone lines on a pipe fd) |
| M1 | Headless boot in the app | S23 Ultra, stock, release-target APK, no adb settings: the probe passes, the 808 reaches WSERV cold and warm; report with page size, `/proc/self/maps` excerpt, `XLAT:` lines, timings |
| M2 | Lifecycle | screen off, background, the child dies and is restarted, surface destroyed/recreated (once M3 exists): each tested on its own |
| M3 | One frame, one tap | the home screen on the `SurfaceView`, a tap reaches the phone |
| M4 | Host services | keys, audio (AAudio), battery, network (sockets; `VpnService` if packet data needs a TUN), vibration, notifications |
| M5 | Speed vs QEMU | the owner's QEMU-on-Android solution vs this one: same phone, same ROM, same end point (WSERV, home screen, an app start); cold and warm separately; frames from `tools/gl_bench.py`'s UI workload |
| M6 | Telephony | default dialer + `InCallService` bridge to the Symbian side; SMS |

## M1 probe: what the child reports (one line per step on the pipe)

1. `_start` reached; `AT_PAGESZ`; `getauxval(AT_HWCAP)`-equivalent from the auxv; uid; whether `/proc/sys/vm/mmap_min_addr`
   was readable.
2. `/proc/self/maps` before the reservation (lines below 4 GB), then the reservation's result and the guest view's base.
3. memfd created and mapped twice (the guest view).
4. A raw `clone` thread with the scheduler's flags runs; futex wait/wake; affinity set.
5. A signal delivered and returned (SIGSEGV from a guarded page, `sigreturn`; the kernel's interrupt signal to another
   thread).
6. The translator: one block translated and run; one block stored, loaded, relocated, chained, I-cache flushed, run on
   another thread.
7. Then the normal boot; the parent records the child's exit status or signal.

This tells a loader failure, a blocked call (SIGSYS), an address collision and a translator crash apart without any
graphics.

## Where things go

- `android/` (new, repo root): the Gradle project (app module, Kotlin + NDK), built with the SDK at
  `$ANDROID_HOME` (`~/Android/Sdk`: platforms 33–36, build-tools 36.1.0, NDK 28.x, Java 17). Its build copies the a64
  `kn_efile` from `tools/hosted/htest.py --arch a64 --rom nokia-808-rm807 --build-only kn_efile` into
  `lib/arm64-v8a/libsymbian.so`.
- `docs/hosted-eka2/android/`: this plan, the progress log, `hacks.md` (every shortcut), the M1 report.
- Tests: host-side ones in `tests/` (APK layout, the probe's line parser, the seccomp audit tool), on-device runs as
  reports.

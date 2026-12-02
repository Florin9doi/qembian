# Symbian on Android without QEMU

**Possible.** No root needed for a working phone in an app.

> Updated 2026-12-02 after an outside review: the project plan is now `docs/hosted-eka2/android/plan.md`, and it
> supersedes this page where they differ. Corrections: 4 KB-page hosts only for now (the memory model works in 4 KB
> pages; a 16 KB kernel breaks guard pages and per-page rights); the app filter is bionic's `SYSCALLS.TXT` plus an
> allowlist minus a blocklist, so the claim below needs the audit planned there; real calls are possible **without
> root** through Android Telecom (default dialer + `InCallService`); root is off the path (UID 0 stays under SELinux,
> and our KMS server on a stock display stack would be a separate port); a foreground service is not an exemption from
> the phantom process killer; no speed claim against QEMU until measured.

This page is a reasoned assessment (2026-12-02), not a tested port. Nothing has run on Android yet. Each claim is
marked [verified] (checked in our code or measured), [inferred] (public Android behaviour I am confident of, not tested
here) or [doubt] (to check first).

## Why it works: what our process needs from Linux

The hosted-arm64 design (`architecture.md`) needs no special kernel feature. It runs as one ordinary 64-bit Linux
process.

- **Direct system calls.** The nucleus and kernel make raw `svc #0` system calls, with no libc. Android allows this:
  the kernel does not care where a system call comes from, and runtimes that bypass bionic (Go, Rust's raw syscalls,
  Termux tools) do it every day. [inferred]
- **Which system calls.** The arm64 build uses about 40 [verified: grep of src/hosted rt, nucleus, nkern, kernel,
  memmodel]: mmap/munmap/mprotect/madvise, memfd_create, futex, clone, rt_sigaction/sigprocmask/sigaltstack/tgkill,
  openat/read/write/pread64/pwrite64/getdents64/newfstatat/renameat/unlinkat/utimensat, ftruncate/fallocate,
  clock_gettime, nanosleep, sched_yield/sched_setaffinity, prctl(PR_SET_NAME), sockets, prlimit64. All of them are in
  bionic's own list, which is what Android's app seccomp filter allows. [inferred] The `seccomp`/`PR_SET_NO_NEW_PRIVS`
  calls are in the 32-bit build only (rt/arm), not needed here. [verified]
- **No ILP32 kernel ABI.** The kernel's code is AArch64 with 32-bit pointers, but every system call goes through the
  nucleus with 64-bit arguments, so Android's kernel needs nothing it lacks (Android kernels have no ILP32 ABI).
  [verified: design]
- **No 32-bit CPU mode.** Guest ARM32/Thumb code is translated, never run natively. That matters because new phones
  have dropped AArch32 at EL0: Tensor G3 and later Pixels, recent Snapdragons. The 32-bit hosted build (what your
  Pixel ran before) cannot run there; this one can. [inferred, public hardware facts]
- **JIT memory.** The code cache is anonymous read-write-execute memory. Android apps may do this (ART's own JIT,
  Chrome, WebView): SELinux `execmem` is allowed for `untrusted_app`. [inferred] [doubt] if a future Android tightens
  this, map the cache twice (one writable view, one executable view of one memfd) instead.
- **Guest memory is never executed** (the translator reads it), so the memfd needs no execute right. [verified:
  design]

## The real hurdles (none is a blocker)

1. **The low 4 GB inside an app process is taken.** A 64-bit app process forked from zygote already has ART's Java
   heap (compressed references) and the boot image mapped below 4 GB, at addresses that collide with ours
   (0x70000000 RAM code, 0x80000000 ROM). [inferred] The fix: the app starts the phone as a **separate executable**.
   `execve` gives a fresh address space where the nucleus can reserve the low 4 GB as it does on Linux. The app
   seccomp filter and the app's SELinux domain carry over to the child; as above, they allow what we need.
2. **Where the executable may live.** Since Android 10 (target SDK 29+), an app may not exec files from its writable
   data directory. It may exec from its native library directory: ship `kn_efile` as `libsymbian.so` in the APK with
   `extractNativeLibs=true` (Termux does this). [inferred]
3. **The phantom process killer** (Android 12+) can kill an app's child processes that use a lot of CPU in the
   background. [inferred] Fixes: a foreground service while the phone runs; on 12L+ the developer option "Disable
   child process restrictions"; or `adb shell settings put global settings_enable_monitor_phantom_procs false`.
   [doubt] check what a long background session on Android 14/15 does.
4. **No display device.** An app cannot open DRM/KMS (our Pixel GL server drives the panel directly). The GL server
   becomes the app's renderer: EGL/GLES on an `ANativeWindow` (SurfaceView). The phone process keeps its shared-memory
   GL channel to it, as today. A variant keeps the GL server in the child, rendering into `AHardwareBuffer`s that are
   passed to the app over a unix socket and shown with `ASurfaceControl`. [inferred]
5. **Host services move into the app.** Touch and keys come from the view, sound from AAudio, sensors from
   `ASensorManager`, and battery, network state, vibration and notifications from the Android APIs. The host bridge
   (Python on postmarketOS) becomes Kotlin/NDK code speaking the same socket protocol. Packet data: plain app sockets,
   or `VpnService` for a TUN (an app cannot open `/dev/net/tun` itself). [inferred]
6. **The cellular modem.** An ordinary app cannot talk to the modem, but it does not need to: as the default dialer it
   gets real calls through Android Telecom (`InCallService`), with Android owning the modem and the voice audio, and
   the bridge maps them onto the Symbian telephony side (plan.md, M6). [inferred]

ChatGPT's "seccomp hurdles and privileged calls" is right in general. Apps cannot mount, use KVM, open DRM, open TUN
directly, use raw sockets, set real-time priorities, or ptrace other processes. The core of this design uses none of
these.

## Is root enough? Yes, and it removes the hurdles

A process started from a root shell (Magisk `su`) is not a zygote child. It has no app seccomp filter, no phantom
killer, and an SELinux domain of your choosing. [inferred] With root:

- exec from anywhere; no foreground-service dance;
- the postmarketOS layout inside Android: stop SurfaceFlinger (`stop`), take DRM master, and run our existing KMS GL
  server unchanged; Android's UI is gone while the phone runs;
- the real modem: QMI/RIL sockets or the vendor's radio HAL, for real calls and SMS (vendor-specific, real work);
- TUN, real-time priorities, `perf`.

Root is not needed for "Symbian as an Android app". It is needed for "Symbian is the phone".

## Better than QEMU on Android?

**Performance: yes, by a wide margin** [inferred; no QEMU-on-Android measurement of ours]:

- Android gives apps **no KVM**. `/dev/kvm` is not accessible, and the Android Virtualization Framework is for
  privileged/system apps. So QEMU in an app is TCG: every guest instruction translated, every memory access through
  QEMU's software MMU, the whole Symbian kernel and every device emulated.
- Here the kernel is **native** (no emulation at all). User code is translated with the **host MMU doing the user/kernel
  check** (no software MMU). Blocks are chained and **kept on disk** between runs: the second boot loads 131k blocks
  in 1.2 s instead of translating them [verified: Pixel 3a, `XLAT:` lines]. Idle is idle: interrupts are host timers
  and signals, with no emulated timer ticking.
- [doubt] How much faster, and whether it uses less power, is unmeasured: the 1.2 s store load measures cache loading,
  not steady-state speed. Plan M5 measures it against QEMU on the same phone.
- The Pixel 3a runs the 808 to Wserv in ~10 s this way [verified]. A test worth doing: the same 808 on QEMU TCG on the
  same phone.

**OS integration: yes, structurally better:**

- Symbian threads are real Linux threads: Android's scheduler, CPU frequency and battery statistics see the real load.
- The phone's drives are ordinary files in app storage (backup, sharing, direct access by the app).
- Memory is shared, not one big guest RAM block: the low-memory killer sees what is really used.
- Host services are direct API calls from the bridge (AAudio, sensors, camera through Camera2/NDK, notifications,
  clipboard, contacts), not emulated devices with drivers on both sides.

**Where QEMU stays ahead:**

- It runs any firmware with no per-phone kernel work. This design needs our kernel, memory model and stand-ins for
  each phone family; 808 only today.
- Isolation: a QEMU guest cannot touch the host process. Here a translator bug is a crash of the phone process (still
  inside the app sandbox).
- Your QEMU Android solution already exists. This one needs the Android shell (renderer, input, audio, bridge) written.

## First steps if we do it

1. A minimal APK whose service execs `libsymbian.so` = today's a64 `kn_efile` in test mode. This checks every
   [inferred] above in one go: the seccomp filter, the low-4 GB reservation after exec, RWX code memory, memfd, signals.
   `adb shell` is not a substitute: shell processes are not under the app filter.
2. Renderer: the GL server's KMS output replaced by an `ANativeWindow`, plus touch from the view.
3. Bridge: audio (AAudio), battery, network; the rest as needed.
4. Measure against QEMU TCG on the same phone.

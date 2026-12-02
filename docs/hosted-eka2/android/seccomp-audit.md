# Seccomp audit: the hosted-arm64 phone against Android's app filter (android-app M0)

Every Android app process runs under a seccomp filter installed by the zygote, and a program the app `execve`s
inherits it. A call outside the filter is answered with **SIGSYS** (the child dies; the app shows "a system call is
blocked by the app sandbox"). This page checks every system call our a64 `kn_efile` (nucleus + kernel image +
translator) makes against that filter. Tool: `tools/hosted/android/seccomp_audit.py`, test
`tests/android_seccomp_audit_test.py`.

## How Android builds the filter [verified: bionic `libc/tools/genseccomp.py`, `libc/Android.bp`]

The app filter (`arm64_app_policy.cpp`) is generated from **five** lists in `bionic/libc` (the plan named three; the two
`COMMON` lists count too):

    allowed = (SYSCALLS.TXT - SECCOMP_BLOCKLIST_COMMON - SECCOMP_BLOCKLIST_APP)
              | SECCOMP_ALLOWLIST_COMMON | SECCOMP_ALLOWLIST_APP

(`merge_names`: an allowlist entry wins over a blocklist entry.) The BPF program compares the **system call number
only**; arguments and flags are not filtered (only the `app_zygote` filter checks setresuid/setresgid ids). So flags
matter for the kernel version and SELinux, not for seccomp: they are in the second table below.

The lists were fetched for `android-13.0.0_r1`, `android-14.0.0_r1`, `android-15.0.0_r1`, `android-16.0.0_r1` and
`main` (2026-12-02) and reduced to `tools/hosted/android/aosp-app-allowlist.json` (allowed names per tag, the arm64
numbers from bionic's `asm-generic/unistd.h`), so the audit and its test run offline. Refresh:
`seccomp_audit.py --fetch && seccomp_audit.py --snapshot`. The S23 Ultra's version is read from the phone in M1
(`ro.build.version.release`); every tag above gives the same result.

## How our calls are found

1. **Sources**: every `SYS_<name>` / `NU_SYS_<name>` used (not just declared) in the files the a64 phone is built from
   (`A64_SOURCES` in the tool: nucleus, rt + rt/a64, nkern/linux + a64, kernel/linux + a64, memmodel/linux, guest/xlat,
   variant, the translator's decode/ir/helpers/a64/unit/rt, kn_efile.cpp, romload.h, the modem core), plus raw numbers
   (`hsys(N, ...)`, `mov x8, #N` in `.S`).
2. **Binaries**: every `svc #0` in the built nucleus (LP64) and kernel image (ILP32, `obj/kn_efile.img`) with the
   constant moved into x8 before it in the same function. This catches calls the source scan cannot name:
   `nu_store.c` has its own enum (`S_getdents64`, `S_newfstatat`, `S_utimensat`), and `setitimer` (103) appears in the
   image only.
3. One `svc` site has no constant before it in listing order and was read by hand [verified, objdump 2026-12-02]:
   `nu_main`'s mmap of the guest view (x8 = 222 left by the reservation's mmap). A loop that sets x8 below its `svc`
   (the scheduler's `Park`, futex) resolves through the function's only constant. **A new unresolved site fails the
   audit** until it is read and added to `HAND_CHECKED`.

## Result (2026-12-02, tree at e4ff5273 + M0)

**48 distinct calls, all allowed for arm64 apps on Android 13, 14, 15, 16 and main.** No call is blocked; no call
outside `SYSCALLS.TXT` is needed except `clone`, `futex`, `gettid`, `rt_sigreturn` (in `SECCOMP_ALLOWLIST_COMMON`)
Our build used `renameat` too, which Android 14+ keeps for apps only as a compatibility entry in
`SECCOMP_ALLOWLIST_APP` (bionic itself moved to `renameat2`): `nu_store.c` and `hmodem.cpp` now call `renameat2` (flags 0,
Linux 3.15+), and the test fails if any call of ours is compat-only (`app_compat` in the snapshot).

| nr | call | allowed (android-15.0.0_r1) | where (sources) | svc sites (binaries) |
|---|---|---|---|---|
| 29 | `ioctl` | yes | variant/hhw.cpp, variant/hmodem.cpp | 3 |
| 35 | `unlinkat` | yes | nucleus/nu_probe.c | 3 |
| 46 | `ftruncate` | yes | nucleus/nucleus.c, rt/a64/hrt_cpu.h | 5 |
| 47 | `fallocate` | yes | nucleus/nucleus.c, rt/a64/hrt_cpu.h | 4 |
| 56 | `openat` | yes | memmodel/linux/mphys.cpp, nucleus/nu_probe.c, nucleus/nu_store.c, nucleus/nu_xlat.c, nucleus/nucleus.c, tests/kn_efile.cpp, tests/romload.h, variant/hboard.cpp, variant/hdisplay.cpp, variant/hgl.cpp, variant/hhw.cpp, variant/hlight.cpp, variant/hmodem.cpp | 30 |
| 57 | `close` | yes | memmodel/linux/mlocal.cpp, memmodel/linux/mphys.cpp, memmodel/linux/mprocess.cpp, memmodel/linux/mutils.cpp, nucleus/nu_probe.c, nucleus/nu_store.c, nucleus/nu_xlat.c, nucleus/nucleus.c, tests/kn_efile.cpp, tests/romload.h, variant/hboard.cpp, variant/hdisplay.cpp, variant/hgl.cpp, variant/hhostbridge.cpp, variant/hhw.cpp, variant/hlight.cpp, variant/hmodem.cpp | 42 |
| 61 | `getdents64` | yes | - | 2 |
| 62 | `lseek` | yes | nucleus/nu_xlat.c, nucleus/nucleus.c, rt/a64/hrt_cpu.h | 8 |
| 63 | `read` | yes | nucleus/nu_probe.c, nucleus/nu_store.c, nucleus/nucleus.c, tests/kn_efile.cpp, tests/romload.h, variant/hhw.cpp, variant/hlight.cpp, variant/hmodem.cpp | 14 |
| 64 | `write` | yes | nucleus/nu_probe.c, nucleus/nu_store.c, nucleus/nu_xlat.c, nucleus/nucleus.c, rt/hrt.c, tests/kn_efile.cpp, variant/hboard.cpp, variant/hhw.cpp, variant/hlight.cpp, variant/hmodem.cpp | 23 |
| 67 | `pread64` | yes | nucleus/nu_probe.c, nucleus/nu_xlat.c, nucleus/nucleus.c, rt/a64/hrt_cpu.h | 9 |
| 68 | `pwrite64` | yes | nucleus/nu_probe.c, nucleus/nucleus.c, rt/a64/hrt_cpu.h | 5 |
| 79 | `newfstatat` | yes | - | 1 |
| 88 | `utimensat` | yes | - | 1 |
| 93 | `exit` | yes | nkern/linux/lxhost.cpp, nucleus/start-a64.S, rt/a64/start.S | 3 |
| 94 | `exit_group` | yes | nucleus/nucleus.c, rt/hrt.c | 6 |
| 98 | `futex` | yes | nucleus/nu_probe.c, rt/hrt.h | 41 |
| 101 | `nanosleep` | yes | rt/hrt.c | 1 |
| 103 | `setitimer` | yes | - | 1 |
| 113 | `clock_gettime` | yes | rt/hrt.c, variant/hgl.cpp, variant/hmodem.cpp, variant/hptr.cpp, variant/hvariant.cpp | 15 |
| 122 | `sched_setaffinity` | yes | nucleus/nu_probe.c, rt/a64/hrt_cpu.h | 5 |
| 123 | `sched_getaffinity` | yes | nucleus/nu_probe.c, rt/a64/hrt_cpu.c | 2 |
| 124 | `sched_yield` | yes | memmodel/linux/lxwin32.cpp, nkern/linux/lxhost.cpp, nkern/linux/nkhost.cpp, nucleus/nucleus.c, variant/hgl.cpp, variant/hhostbridge.cpp, variant/hkeyb.cpp, variant/hmodem.cpp, variant/hptr.cpp, variant/hsnd.cpp | 30 |
| 131 | `tgkill` | yes | nkern/linux/lxhost.cpp, nucleus/nu_probe.c | 3 |
| 132 | `sigaltstack` | yes | nucleus/nu_probe.c, rt/a64/hrt_cpu.c | 5 |
| 134 | `rt_sigaction` | yes | nucleus/nu_probe.c, rt/a64/hrt_cpu.c | 5 |
| 135 | `rt_sigprocmask` | yes | memmodel/linux/lxwin32.cpp, nucleus/nucleus.c, rt/hrt.c | 11 |
| 139 | `rt_sigreturn` | yes | nucleus/start-a64.S, rt/a64/start.S | 2 |
| 160 | `uname` | yes | nucleus/nucleus.c | 1 |
| 167 | `prctl` | yes | kernel/linux/kthreadname.cpp, nkern/linux/nkhost.cpp, tests/kn_efile.cpp, variant/hboard.cpp, variant/hdisplay.cpp, variant/hgl.cpp, variant/hhostbridge.cpp, variant/hhw.cpp, variant/hmodem.cpp, variant/hsnd.cpp | 15 |
| 172 | `getpid` | yes | nucleus/nu_probe.c, rt/hrt.h | 7 |
| 178 | `gettid` | yes | nucleus/nu_probe.c, rt/hrt.h | 4 |
| 198 | `socket` | yes | variant/hhostbridge.cpp | 1 |
| 203 | `connect` | yes | variant/hhostbridge.cpp | 1 |
| 206 | `sendto` | yes | variant/hhostbridge.cpp | 1 |
| 207 | `recvfrom` | yes | variant/hhostbridge.cpp | 1 |
| 208 | `setsockopt` | yes | variant/hhostbridge.cpp | 1 |
| 210 | `shutdown` | yes | variant/hhostbridge.cpp | 2 |
| 215 | `munmap` | yes | nucleus/nu_probe.c, nucleus/nu_xlat.c | 6 |
| 220 | `clone` | yes | nucleus/start-a64.S, rt/a64/hrt_cpu.h, rt/a64/start.S | 2 |
| 221 | `execve` | yes | rt/a64/hrt_cpu.c | 1 |
| 222 | `mmap` | yes | nucleus/nu_probe.c, nucleus/nu_store.c, nucleus/nu_xlat.c, nucleus/nucleus.c | 21 |
| 226 | `mprotect` | yes | nkern/linux/lxhost.cpp, nucleus/nu_probe.c, nucleus/nucleus.c, tests/romload.h | 7 |
| 233 | `madvise` | yes | nucleus/nu_probe.c, nucleus/nucleus.c | 2 |
| 260 | `wait4` | yes | rt/hrt.c | 1 |
| 270 | `process_vm_readv` | yes | variant/hgl.cpp | 1 |
| 276 | `renameat2` | yes | variant/hmodem.cpp | 2 |
| 279 | `memfd_create` | yes | nucleus/nu_probe.c, nucleus/nucleus.c, rt/hrt.h | 6 |

| flag / feature | used in | needs | checked by |
|---|---|---|---|
| mmap MAP_FIXED_NOREPLACE (0x100000) | memmodel/linux/lxwin32.cpp, memmodel/linux/mcodeseg.cpp, memmodel/linux/mlocal.cpp, nucleus/nu.h, nucleus/nu_probe.c, nucleus/nu_sys.h, nucleus/nucleus.c, rt/hrt.h, tests/romload.h, variant/hboard.cpp | Linux 4.17+; older kernels ignore the flag and treat the address as a hint | the nucleus compares the returned address (reservation, image segments): probe step 2 |
| memfd_create MFD_CLOEXEC, ftruncate to 3 GB, mmap MAP_SHARED of it with PROT_EXEC | nucleus/nu_check.c, nucleus/nu_check.h, nucleus/nu_probe.c, nucleus/nu_sys.h, nucleus/nucleus.c, rt/a64/hrt_cpu.h, rt/hrt.h | Linux 3.17+; SELinux: execute on the app's tmpfs file (memfd) [verified: allowed, S23 Android 17, m1-report.md] | probe step 3 maps the user memfd RWX in both views |
| fallocate FALLOC_FL_PUNCH_HOLE \| KEEP_SIZE on the memfd | nucleus/nu_sys.h, nucleus/nucleus.c, rt/a64/hrt_cpu.h | shmem hole punching (Linux 3.5+) | probe step 3 (unmap punches the test range) |
| anonymous mmap/mprotect with PROT_EXEC (code cache, kernel image, ROM) | kernel/linux/memmodel.h, memmodel/linux/lxwin32.cpp, memmodel/linux/mcodeseg.cpp, nucleus/nu_probe.c, nucleus/nu_sys.h, nucleus/nu_xlat.c, nucleus/nucleus.c, rt/hrt.h, tests/romload.h | SELinux execmem: AOSP grants it to app domains [inferred: system/sepolicy app.te] | probe step 6 |
| clone VM\|FS\|FILES\|SIGHAND\|THREAD\|SYSVSEM\|SETTLS\|PARENT_SETTID\|CHILD_CLEARTID (raw, no libc) | rt/hrt.c | clone is in SECCOMP_ALLOWLIST_COMMON; flags are not filtered | probe step 4 |
| futex FUTEX_WAIT/FUTEX_WAKE, shared (0/1) and private (128/129: the scheduler's Park), with timeouts | nucleus/nu_probe.c, rt/hrt.h | none (ops are not filtered) | probe step 4 (shared); the boot (private) |
| rt_sigaction SA_SIGINFO\|SA_RESTORER\|SA_ONSTACK (own restorer), sigaltstack, tgkill SIGUSR2 | nkern/linux/lxhost.cpp, nucleus/nu_probe.c, nucleus/start-a64.S, rt/a64/hrt_cpu.c, rt/a64/hrt_cpu.h, rt/hrt.h | none | probe step 5 |
| prctl PR_SET_NAME (15, thread names), PR_SET_PTRACER (0x59616d61, hgl.cpp: lets the GL server read this process) | kernel/linux/kthreadname.cpp, nkern/linux/nkhost.cpp, rt/a64/hrt_cpu.h, tests/kn_efile.cpp, variant/hboard.cpp, variant/hdisplay.cpp, variant/hgl.cpp, variant/hhostbridge.cpp, variant/hhw.cpp, variant/hmodem.cpp, variant/hsnd.cpp | prctl is allowed and options are not filtered; PR_SET_PTRACER fails with EINVAL without Yama, and the result is ignored [inferred] | the boot |
| process_vm_readv on its own pid (hgl.cpp: the GL channel) | rt/a64/hrt_cpu.h, variant/hgl.cpp | allowed by the filter; on the own process no ptrace access check is needed [inferred] | only with GLCHAN (M3) |
| open /dev/net/tun + ioctl TUNSETIFF (hmodem.cpp, packet data) | variant/hmodem.cpp | SELinux denies tun_device to untrusted apps [inferred]; only with HOST_NET_*, which the app does not set | not used in M1; M4 uses VpnService |
| socket/connect AF_UNIX (host bridge) | rt/a64/hrt_cpu.h, variant/hhostbridge.cpp | allowed; paths in the app's files dir | M4 |
| execve (hexecve, rt/a64) | rt/a64/hrt_cpu.c, rt/a64/hrt_cpu.h | allowed; exec of app data files is refused by SELinux (W^X, targetSdk 29+): the native library dir only | not used by the phone |

## What the filter does not decide

- **SELinux** (`untrusted_app` domains): `execmem` for anonymous RWX memory is granted to app domains [inferred:
  AOSP `system/sepolicy/private/app.te`]; executable **shared** mappings of the user memfd need `execute` on the app's
  tmpfs files [verified: probe step 3 mapped the memfd RWX in both views on the S23, Android 17, 2026-12-02; a refusal
  would be reported as `memfd fail code=execmem`]. Executing files from the app's data directory is refused for targetSdk 29+ (W^X): the
  phone is shipped as `lib/arm64-v8a/libsymbian.so` and run from `nativeLibraryDir`.
- **Kernel version**: `MAP_FIXED_NOREPLACE` needs Linux 4.17; an older kernel treats the address as a hint, and the
  nucleus refuses the start if the reservation is not where it asked (`reserve`). memfd: 3.17. Every S23 kernel is 5.15
  [inferred: Snapdragon 8 Gen 2 ships GKI 5.15].
- **Page size**: 4 KB only; the nucleus checks `AT_PAGESZ` first (`nu_check.c`, exit 101 `pagesize`).
- The probe (`src/hosted/nucleus/nu_probe.c`) exercises the flags of the table on the phone before the boot (M1).

## Open doubts

- [doubt] The 32-bit phone program (native ARM32 engine, android/hacks.md "Engines") runs under the filter's arm
  (compat) list, which this audit does not cover yet. Its first boot on the S23 ran 69 s without SIGSYS.

- [verified] memfd `PROT_EXEC` shared mappings under `untrusted_app` SELinux: allowed (M1 probe step 3, S23 Android 17).
- [inferred] The filter at the phone's exact build equals the tag's lists: Samsung could add to the filter; a SIGSYS in
  M1 would show it (the parent sees signal 31). None on the S23 (Samsung's Android 17 build): the boot ran to the
  start-up reset with no SIGSYS.

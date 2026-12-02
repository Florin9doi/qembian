# M1 report: the hosted 808 reaches WSERV in an Android app (S23 Ultra, 2026-12-02)

M1 (plan.md): the 808 boots headless from the app `org.qembian.hosted` (`android-hosted/`), cold store then warm, to
the window server, on a stock phone with no adb or developer setting changed. **Done**: WSERV cold at 2782 ms, warm
at 2054 / 2178 / 2908 / 2718 ms (kernel time from the phone program's start). Every boot then ends with the start-up
reset (below); that is for M3 (display), not M1's criterion.

## The phone

| fact | value |
|---|---|
| model | samsung SM-S918B (dm3q), Snapdragon 8 Gen 2, 8 CPUs |
| Android | 17 (API 37), build CP2A.260605.016.S918BXXUAGZIF: newer than the app's targetSdk 36 (the app warns, as designed) |
| kernel | 5.15.197-android13-8 (GKI) |
| page size | 4096 (`AT_PAGESZ`, probe step 1; `sysconf` in the app) |
| ABIs | arm64-v8a, armeabi-v7a, armeabi |
| hwcap / hwcap2 | 0xefbfffff / 0x26181 |
| settings | stock: no adb setting, developer option or phantom-process setting changed. USB debugging was already on for adb install. |

## How it ran

- The app installed by `adb install` (`tools/hosted/android/m1.sh install`); `libsymbian.so` (the a64 kn_efile with the
  kernel image appended, 10 MB) is extracted to `nativeLibraryDir` and executable [verified: the app's lib check].
- The firmware was pushed as QSPARSE packs (464 MB: hybrid.img, ROFS, nvmemory, nvmemory2) to the app's external
  import dir and imported by the app into `files/fw/nokia-808-rm807/` (`firmware_pack.py --push`, action `import`).
- The phone program is started by the app with vfork + execve from `nativeLibraryDir` (hostedjni.c), as a foreground
  service for the boot. Environment: as the Pixel's run.sh, with app paths (Phone.kt `environment`).

## Probe (start check, the phone program on the phone)

Every step passed, on every run:

```
PROBE 1 start ok pagesz=4096 hwcap=0xefbfffff hwcap2=0x26181 uid=10501 release=5.15.197-android13-8-... machine=aarch64 min_addr_unreadable=13
PROBE 1 host ok
PROBE 2 maps info lines=6 below_4g=0
PROBE 2 reserve ok lo=0x10000 view=0x7600000000
PROBE 3 memfd ok addr=0x3e000000 view=0x763e000000
PROBE 4 thread ok / affinity ok cpu=0 / futex ok
PROBE 5 fault-signal ok addr=0x3e100000 / thread-signal ok
PROBE 6 jit-run ok / unit-store ok via=store / jit-chain ok
PROBE 7 image ok lo=0xd0000000 hi=0xd0a4d000 entry=0xd00ae29c
PROBE 7 preflight ok
```

- **Below 4 GB**: `/proc/self/maps` had 6 lines at the start and none below 4 GB (`below_4g=0`): the reservation of
  [0x10000, 4 GB) is free in an app process [verified].
- **mmap_min_addr** is not readable by an app (`/proc/sys/vm/mmap_min_addr`: EACCES, 13); the nucleus's 0x10000
  fallback was right (the reservation started there) [verified].
- **memfd mapped RWX in two views** under `untrusted_app` SELinux: works (step 3) [verified]: the seccomp audit's doubt
  is closed.
- **Generated code** (anonymous RWX, a unit stored in the store dir, relocated, chained, run on another thread): works
  (step 6) [verified]. No SIGSYS anywhere: the seccomp audit's 48 calls hold on Samsung's Android 17 build too.
- The start check takes 3 ms in the phone program (app time to "preflight ok").

## Boots

| run | store | WSERV (kernel ms) | WSERV (app ms after spawn) | end |
|---|---|---|---|---|
| serial-20261202-145204 | cold (no units) | 2782 | 2790 | reset (exit 3) after ~12 s |
| serial-20261202-145845 | warm | 2054 | 2061 | reset after 8 s |
| serial-20261202-145853 | warm (restart 1) | 2178 | 2193 | reset |
| serial-20261202-145907 | warm (restart 2) | 2908 | – | reset |
| serial-20261202-145921 | warm (restart 3) | 2718 | – | reset; no more restarts |

Processes started in the cold boot (probe `process` lines): 56, from ekern at 130 ms through EwSrv at 2782 ms to the
DRM servers at ~5.8 s.

### XLAT lines

Cold (10 s):
```
XLAT: 10026 ms run: 125140 translations (2257 KB guest -> 21835 KB host, x9.67), 869 ms translating (8%), max 6972 us
XLAT: units: 0 loads (0 KB, 71 ms), 125140 misses, 4296 no identity, 0 rejected; 125140 appended (36859 KB), 567 files
XLAT: store: 35 MB of 1024 MB budget; 0 units evicted (0 MB), 0 appends refused (0 KB); 567 boot units, 0 protected, 1 scans
XLAT: speed round 3: 395444 exec calls continued in translated code, 48997 call-trace blocks, 0 csel; 0 refused blocks lifted smaller
XLAT: 1 guest faults, 0 stops; cache 35125 KB used (high 35125 KB), 125140 live blocks, 0 full, 0 flushes
```
Warm (restart 1, 10 s):
```
XLAT: 10001 ms run: 90 translations (2530 KB guest -> 14 KB host, x0.00), 1 ms translating (0%), max 74 us
XLAT: units: 123028 loads (21490 KB, 533 ms), 90 misses, 4296 no identity, 0 rejected; 90 appended (24 KB), 567 files
XLAT: store: 71 MB of 1024 MB budget; 0 units evicted (0 MB), 0 appends refused (0 KB); 567 boot units, 0 protected, 1 scans
XLAT: 1 guest faults, 0 stops; cache 34581 KB used (high 34581 KB), 123118 live blocks, 0 full, 0 flushes
```

- The warm store serves almost every block (123028 loads, 90 misses). WSERV is not much earlier warm than cold
  (2.0–2.9 s against 2.8 s): translation was only 869 ms (8%) of the cold run, and the units' load takes 533 ms.
- [doubt] The store was 71 MB after the second warm run, twice the cold run's 35 MB: the first warm run (reset at 8 s,
  before its first XLAT print) seems to have appended its units again instead of loading them. Check whether a boot
  that ends by `hexit(3)` before the store's index is written leaves the next boot cold.

## The start-up reset (exit 3)

Every boot here ends in `HOSTED: the modem resets the phone` (`hmodem.cpp` `HostPower`, exit 3) 8–14 s after the
start: alfredserver dies (`EwSrv.exe::alfredserver Killed -5`), akncapserver's `SessionCreate` gets -1 and it exits,
then akncapserver and apsexe restart with -11 until sysstatemgr asks for a reset. It is the chain of the Pixel's
"1 boot in 3 resets" (`../pixel-3a-night-2026-11-28.md`), but here it happens every time.
- [inferred] It happens every time here because M1 is headless: no GL server, so alfredserver (the ALF/HUI server
  in EwSrv) dies with -5 on every boot, and the server akncapserver connects to is never registered. On the Pixel
  the GL server is there and only the timing race remains. M3 (frame and tap) will tell.
- The app says it in words ("the phone reset itself during start-up") and restarts the boot up to 3 times, as the
  Pixel's `qembian.service` (`Restart=on-failure`) does; Stop prevents a restart.

## Native ARM32 in the app (after M1, same day)

The S23 runs AArch32 code on 5 of its 8 cores (`aarch32_el0` = 0-2,5-6: A510 and A710; the A715s and the X3 are
64-bit only). The 32-bit kn_efile, shipped as `libsymbian32.so` and exec'd the same way, booted to WSERV in 2343 ms
pinned to an A710 (cpu 6), with no sandbox kill: `serial-20261202-150729`. It is now the app's default engine
(android/hacks.md "Engines"). Start-up timeline (kernel ms):

| process | translated cold (X3) | translated warm (X3) | native ARM32 (A710) |
|---|---|---|---|
| sysstatemgr | 1192 | 1275 | 1698 |
| EwSrv (WSERV) | 2782 | 2054 | 2343 |
| DRMHELPERSERVER | 5767 | 3459 | 3365 |

## Bugs found on the phone (fixed, with regression tests)

- bionic's `posix_spawn` child exits 127 without saying why when a file action or `execve` fails: the first start
  check ended "exit 127" with no log. The app now spawns with vfork + execve and an error pipe that reports the stage
  and errno (hostedjni.c; messages in `Phone.spawnError`).
- ART's libsigchain intercepted the child's `sigaction` calls (it logged "Setting SIGSEGV to SIG_DFL" with a
  backtrace from the vfork child): the child resets signals with the raw `rt_sigaction` syscall.
- Logs created 0600 could not be read by `adb pull`: created 0660 now; `m1.sh pull` copies file by file and skips
  unreadable ones.
- The adb `boot` action waited for the screen's 500 ms refresh to boot after the start check, and never booted:
  `Phone.afterCheck` boots from the check's own end.
- Exit 3 was shown as "exit code 3": now `reset` (Probe.kt, probe.py; test `test_reset_exit_code` keeps both in step
  with hmodem.cpp).

## Next

- M2 (lifecycle: phantom process killer, foreground service) and M3 (the GL server in the app), which should also end the headless reset [inferred].
- The store's double append after a reset (doubt above).
- Measure a full-length boot once the reset is gone (home screen time, cold and warm).

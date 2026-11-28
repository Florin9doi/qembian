# capask: unprivileged IPC reachability probe (N95 / Symbian 9.2)

`capask.exe` is built with **no capabilities** (`--capability=none`), a fresh UID3
`0xE0001DBC`, against the S60 3rd FP1 (Symbian 9.2) headers and `euser` import
ordinals.  It connects to a list of stock servers and logs the result through
`RDebug` as `CAPASK:` lines on the serial log.

## Build

```sh
fuzz/capask/build.sh          # -> fuzz/out/capask.exe + fuzz/obj-capask/capask.elf
fuzz/capask/build.sh --dump   # also dump the E32 header/capabilities
```

Toolchain used (same as `src/n95apps/dsbtest` and `wgprobe`):

* `$HOME/gcc-builds/gcc-14.2.0/bin/arm-none-symbianelf-*`
* `$HOME/work/elf2e32_next/elf2e32_next_release`
* `$HOME/work/S60_3rd_FP1/Epoc32` (headers, `release/armv5/lib/*.dso`)

To build with user-grantable capabilities (for comparison):

```sh
CAPS=NetworkServices,ReadUserData,WriteUserData fuzz/capask/build.sh
```

To make an unsigned SIS for a physical phone:

```sh
fuzz/capask/make-sis.sh       # -> fuzz/out/capask.sis
```

The Linux `makesis` from `gnupoc-package` is used.  `makesis -c` (built-in
self-signed certificate) **segfaults** in that build, so the SIS is unsigned;
sign it with the SDK's `signsis`/`makekeys` before installing on a real N95.

## Run in the QEMU N95 session

```sh
tools/sydb/sydb.py start
tools/sydb/sydb.py rerun fuzz/out/capask.exe --wait 30
tools/sydb/sydb.py log --grep CAPASK
```

`rerun` (not `push` + `run`) is important: the kernel caches the code segment of a
same-named EXE; `rerun` stamps a new module version.

## One-opcode mode (new)

The app also accepts a command line, so a single `!ABServer` opcode/shape can be
run per process.  This is required because a wrong `TIpcArgs` shape panics
`sbengine.exe` and poisons every later call in the same process.

```sh
# one !ABServer opcode, one argument shape
tools/sydb/sydb.py rerun fuzz/out/capask.exe ab 2 0 --wait 20
tools/sydb/sydb.py rerun fuzz/out/capask.exe ab 10 0 --wait 20

# one generic service opcode: NAME MAJOR MINOR BUILD FN SHAPE
tools/sydb/sydb.py rerun fuzz/out/capask.exe svc '!ecomserver' 1 0 0 0 0 --wait 20

# connect only
tools/sydb/sydb.py rerun fuzz/out/capask.exe connect '!CentralRepository' 1 0 0 --wait 20

# safe default matrix
tools/sydb/sydb.py rerun fuzz/out/capask.exe all --wait 30
```

Shape numbers understood by the probe:

| shape | arguments |
|---|---|
| 0 | none |
| 1 | one integer |
| 2 | two integers |
| 3 | four integers |
| 4 | one 8-bit descriptor |
| 5 | two 8-bit descriptors |
| 6 | descriptor, integer |
| 7 | integer, descriptor |
| 8 | one 16-bit descriptor |
| 9 | integer, two 8-bit descriptors |
| 10 | integer, two 8-bit descriptors, integer |
| 11 | descriptor, descriptor, handle (old, wrong reading of `0x124`) |
| 12 | three 8-bit descriptors (correct reading of `abclient` `0x124`) |

`shape 11` was the old, wrong reading; it panics `sbengine`.  Use `shape 12` for
`abclient` op0/3/4/5.

## What it probes

The probe starts the server EXEs that the S60 boot does not start in this image
(`EComServer.exe`, `centralrepositorysrv.exe`, `sisregistryserver.exe`,
`sislauncherserver.exe`, `EikSrvs.exe`, `installserver.exe`, `sbengine.exe`), then:

* `!ABServer` with no arguments; if the session opens it calls the known-safe
  no-argument opcodes 2, 9 and 10.
* `!SBEServer`, `!InstallServer`, `!FileServer`, `!SisRegistryServer`,
  `!CentralRepository`, `!ecomserver`, `!FeatMgrServer`, `!HWRMServer`,
  `!SisLauncherServer`, `BackupSrv`, `!Loader`, `StarterServer` with opcode 0
  (never assume a successful connect means the opcode is allowed).
* It retries the version-sensitive servers with `TVersion(1,0,0)`.

## Observed on the stock RM-320 image (QEMU, 2026-11-09)

No-cap `capask` (`SID 0xE0001DBC`) results:

| server | connect 0.0.0 | connect 1.0.0 | opcode result |
|---|---|---|---|
| `!ABServer` | **0** | - | fn 0 (shape12) = **0**, fn 2 = **0**, fn 3/4/5 = -3, fn 6 = **0**, fn 7 = **0**, fn 8 = -20, fn 9 = -1, fn 10 = **0** |
| `!ecomserver` | -5 | **0** | not probed |
| `!CentralRepository` | -5 | **0** | not probed |
| `!InstallServer` | -1 | -46 | denied: `TrustedUI` |
| `!SBEServer` | -1 / -46 | -46 | denied |
| `!FileServer` | 0 | - | fn 0/1 = -46, fn 2 = -38 |
| `!FeatMgrServer` | 0 | - | fn 0 = -38, fn 1 = -16 |
| `!HWRMServer` | 0 | - | fn 0 = 0, fn 1 = -11 |
| `!Loader` | 0 | - | fn 0 = -5, fn 1 = -38 |
| `StarterServer` | 0 | - | fn 0 = -1, fn 1 = 0 |
| `!SisRegistryServer` | -1 / -34 | -1 | not started / wrong name |
| `!SisLauncherServer` | -1 | -1 | not started / wrong name |
| `BackupSrv` | -1 | - | not started / wrong name |

Key point: **`!ABServer` is reachable and accepts opcodes 0, 2, 6, 7 and 10 from
a process with no capabilities.**  `op0` writes two 4-byte values into its
output descriptors; `op3/4/5` currently return `KErrCancel` with empty inputs.  `installserver`'s custom check (`TrustedUI` or SID
`0x10202d56`) is enforced before any opcode, matching the static analysis.

### Argument shapes are a prerequisite

`!ABServer` is not an ordinary request/response server: a wrong `TIpcArgs` shape
is detected by the kernel process-isolation check and **panics `sbengine.exe`**:

```
*PlatSec* ERROR - Process Isolation check failed - ... sent to Server !ABServer ...
Server attempted to use RMessagePtr2::Read/Write on a non descriptor message argument
Thread sbengine.exe::sbengine Panic KERN-EXEC 46
```

After that, every later opcode returns `-15` (`KErrNotReady`) because the server is
dead.  The probe therefore keeps only the verified no-argument opcodes enabled by
default.  The opcode shapes are visible in `abclient.dll` (internal opcodes 0..10,
e.g. op0/3/4/5 = three 8-bit descriptors, op1 = one 8-bit descriptor,
op7 = integer + descriptor, op9/10 = no arguments); use those if extending the
probe.

## Useful next steps

1. Call `!ABServer` op2/op10 from a **capability-limited** app and diff against a
   user-capable build; map their semantics in `sbengine` (`CABServer` proxy at
   `0x8223c8xx` / `CABServerSession`).
2. Call the remaining opcodes with the exact `abclient` shapes one per run using
   `ab FN SHAPE` (a wrong shape kills the server, so isolate each probe).
3. Try the same connect/opcode matrix on the physical N95 as the oracle; the QEMU
   kernel is an adapted kernel, so a kernel-side difference is possible.

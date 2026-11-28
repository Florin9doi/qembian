# `!ABServer` / `sbengine.exe` notes (N95 RM-320, Symbian 9.2)

Status: working notes from the no-capability `capask` probe and Ghidra 12.
Claims are marked **[verified]** (observed in the ROM image / probe) or
**[inferred]** (best current interpretation; verify before relying on it).

## What `TVersion` means

`CreateSession(server, TVersion(major, minor, build), ...)` is an **API-version
handshake**, not a capability check.

- The client sends a requested version.
- The server's `DoConnect` compares it with `User::QueryVersionSupported()`.
- A mismatch returns `KErrNotSupported` (`-5`).
- A successful connect means only "the session is allowed"; each opcode can still
  be checked by `CPolicyServer` or by the server itself.

Observed: `!ecomserver` and `!CentralRepository` reject `0.0.0` and accept
`1.0.0`; `!ABServer` accepts `1.0.0` (and also accepted `0.0.0` in the probe).
For all further work use the version the stock client uses: `TVersion(1,0,0)`.

`!ABServer`'s `CABServer::DoConnect` at `0x8223c946` **[verified]**:

```c
TVersion server(1,0,0);
if (!User::QueryVersionSupported(server, clientVersion))
    User::Leave(KErrNotSupported);       // -5
TUid sid = RMessagePtr2::SecureId();
CABServerSession* s = create_session_by_sid(this->sessions, sid);
```

So the `-5` seen for ECom/CR was an interface-version mismatch, not a missing
capability.

## Ghidra: what to disassemble

For the server side, disassemble **`sbengine.exe`**, not `abclient.dll`.

- Firmware path: `z:\sys\bin\sbengine.exe`
- SID: `0x10202d56`
- Extracted ELF already in this workspace:
  `tmp/n95api/sbengine.elf` (produced by `tools/xip2elf.py`)
- The ELF has the real virtual addresses; load it as **ARM little-endian**
  (mixed ARM/Thumb) in Ghidra 12.  The server image starts at VA `0x82236708`.
- Ghidra 12 headless:
  `~/ghidra_12.1.4/support/analyzeHeadless`

`abclient.dll` is the **client protocol** reference (the opcode/argument shapes),
not the server implementation.  Load it separately if you need the exact
`TIpcArgs` layouts.

Related binaries for the other reachable services:

- `EComServer.exe` — `!ecomserver`
- `centralrepositorysrv.exe` — `!CentralRepository`
- `installserver.exe` — `!InstallServer` (blocked by `TrustedUI`)

## Addresses in `sbengine.elf`

All are VAs in the extracted ELF.

| VA | What | Evidence |
|---|---|---|
| `0x8223c946` | `CABServer::DoConnect`; checks `TVersion(1,0,0)`, creates per-SID session | **[verified]** decompiled |
| `0x8223d646` | session creation/lookup by SID from `DoConnect` | **[verified]** decompiled |
| `0x8223c896` | session/proxy helper; called from `0x82238d20`, `0x82238e8a`, `0x82238f50` | **[verified]** call graph |
| `0x8223c8ba` | helper called from `0x8223959e`, `0x82239702`, `0x8223989c` | **[verified]** call graph |
| `0x8223c8f2` | helper called from `0x8223b864` | **[verified]** call graph |
| `0x8223c900` | helper called from `0x82239c9c`, `0x82239e3c` | **[verified]** call graph |
| `0x8223c934` | helper called from `0x82239bac` | **[verified]** call graph |
| `0x82245a6c` | `CABServer` vtable; entry `0x82245a88` points to `DoConnect` | **[verified]** |
| `0x822446e8` | UTF-16 service name `!ABServer` | **[verified]** |
| `0x822446fc` | `!ABServer` policy: `iOnConnect=0xfd` (always pass), ranges `[0,11]`, elements `[0xfd,0xfe]` | **[verified]** |
| `0x82244748` | UTF-16 service name `!SBEServer` | **[verified]** |
| `0x82244760` | `!SBEServer` policy: connect `0x00`, ranges `[0,21]`, elements `[0x00,0xfe]` (capability-checked) | **[verified]** |
| `0x8223a1e8` | empty command descriptor used when `sbengine` starts a helper process | **[verified]** data |
| `0x82239dd6` | helper that starts a process by SID (`RProcess::Create`) | **[inferred]** |

The policy at `0x822446fc` is the reason a zero-cap client can connect to
`!ABServer` and call opcodes `0..10`; `0x82244760` is the secure `!SBEServer`
path and is denied (`-46`).

## Architectural hypothesis (inferred)

`CABServer` may be a **proxy** in front of a privileged helper:

- `FUN_82239dd6` starts a process by SID (`RProcess::Create`) with an empty
  command line; that looks like starting the real backup engine under the same
  SID `0x10202d56`.
- `!SBEServer` (policy `0x82244760`) is the capability-checked server; only a
  process with the right SID/capabilities can talk to it.
- The helpers at `0x8223c8xx` are then the server-side proxy's **client calls**
  to the privileged helper, not the dispatch itself.

If this is right, the attack surface is the **forwarding/marshalling layer**:
can a zero-cap client make `CABServer` pass a path/archive/registration request
to the privileged helper without validating it?  That is why the next Ghidra
work should follow `0x8223d646` (per-SID session) and the callers of
`0x8223c896`/`0x8223c8ba`/`0x8223c8f2`/`0x8223c900`/`0x8223c934`.

## Client opcode map (`abclient.dll`, inferred)

These are the internal function numbers used by the stock Active Backup client.
`0x124` decodes as **three 8-bit descriptors**, not two descriptors plus a
handle.  With that correction, `op0` is accepted by the server and does not
panic.

| fn | `abclient` function | args (from client) | probe result with no caps |
|---|---|---|---|
| 0 | `0x82235e10` | 3 x descriptor8 | **0**; writes 4-byte values into args 1 and 2 |
| 1 | `0x82235e52` | 1 x descriptor8 | **-18** (`KErrNotReady`) with an empty descriptor |
| 2 | `0x82235e88` | none | **0** |
| 3 | `0x82235d94` | 3 x descriptor8 | **-3** (`KErrCancel`) with empty descriptors |
| 4 | `0x82235db2` | 3 x descriptor8 | **-3** |
| 5 | `0x82235dd8` | 3 x descriptor8 | **-3** |
| 6 | `0x82235dfa` | none | **0** |
| 7 | `0x82235cc8` | integer + descriptor8 | **0** |
| 8 | `0x82235d6e` | no descriptor args (flags 0) | **-20** (`KErrCorrupt`) |
| 9 | `0x82235ea0` | none | **-1** (`KErrNotFound`) |
| 10 | `0x82235d0a` | none | **0**; normally follows op7 and reads the result |

Client exports `abclient_ord1..12` wrap these internal functions.  The server
dispatch is in the `CABServerSession` methods, not in `abclient`.

## Probe results (stock RM-320 image in QEMU)

No-cap `capask` (`SID 0xE0001DBC`):

- `!ABServer` connect: `0`
- `!ABServer` fn 2, no args: `0`
- `!ABServer` fn 10, no args: `0`
- `!ABServer` fn 9, no args: `-1`
- `!ecomserver` connect: `-5` at `0.0.0`, `0` at `1.0.0`
- `!CentralRepository` connect: `-5` at `0.0.0`, `0` at `1.0.0`
- `!InstallServer` connect: `-46` (`TrustedUI`)

A wrong argument shape does not return an error; the kernel's process-isolation
check kills the server:

```
*PlatSec* ERROR - Process Isolation check failed - ... sent to Server !ABServer ...
Server attempted to use RMessagePtr2::Read/Write on a non descriptor message argument
Thread sbengine.exe::sbengine Panic KERN-EXEC 46
```

After that all later calls return `-15` (`KErrNotReady`).  Therefore: one opcode
and one shape per process/run.

## Next experiments

1. Map `!ABServer` op2/op10 semantics in `CABServerSession`; they already work
   without capabilities.
2. Feed op1/op3/op4/op5 valid, non-empty descriptors (the current empty inputs
   only give `KErrNotReady`/`KErrCancel`).  Look for any opcode that accepts a
   **path, backup archive, file handle, or registration XML**.
3. Reverse the session object around `0x8223d646` and the dispatch helpers at
   `0x8223c8xx`; look for `RFile`/`RFs`, archive extraction, and path checks.
4. Probe `!ecomserver` plugin instantiation and `!CentralRepository` reads/writes
   with `TVersion(1,0,0)`.
5. Capability-diff the same opcode with no caps vs `AllFiles`/`ProtServ` to find
   operations that touch privileged paths without a check.
6. Keep F32 path normalization/TOCTOU as the fallback, not the first target.

## Ghidra MCP pass (Ghidra 12)

MCP endpoint: `http://127.0.0.1:8089` (health at `/mcp/health`).

Loaded program:

- `sbengine.elf`
- language `ARM:LE:32:v5t`
- image base `0x82236708`
- 1006 functions, 7 memory blocks, 6 overlay spaces

Useful new functions found through the MCP (all are VAs in `sbengine.elf`):

| VA | Current interpretation |
|---|---|
| `0x8223abaa` | backup-operation state machine; states `0, 1, 2, 4, 8, 0x10`; uses `CBaBackupSessionWrapper::NotifyBackupOperationL`, `CloseAll`, `RestartAll`, and `RProperty` UID `0x101f75b6`, keys `0x102047b7` / `0x10202792` |
| `0x8223baf4` | restart/cleanup path; walks a `CDesC16ArrayFlat`, calls `FUN_82239dd6` (start helper by SID), then `FUN_82239ec0` |
| `0x8223d13e` | chunked descriptor transfer; loops over a descriptor in `0x1000`-byte chunks and calls `FUN_8223d0ac` / `cf7e` / `cffe` / `d04a` for helper operations `4` / `5` / `6` |
| `0x8223d0ac` | state `3`; writes 3 message args, then reads client arg3 |
| `0x8223cf7e` | state `5`; writes 2 message args, then reads client arg3 |
| `0x8223cffe` | state `4`; writes 2 message args |
| `0x8223d04a` | state `0xb` (11); writes 3 message args |
| `0x8223ce2c` | state `1`; writes 3 message args |
| `0x8223cd08` | state `7`; writes 3 message args |
| `0x8223ccbc` | state `8`; writes 2 message args |
| `0x8223cb74` | state `10`; writes 2 message args |
| `0x8223cbbe` | writes one 10-byte structure to client arg0 |
| `0x8223c8ba` | `FUN_8223d6b2` (session by SID) + `FUN_8223d13e` (chunked forwarding) |
| `0x8223c8f2` | `FUN_8223d6b2` + `FUN_8223cbbe` |
| `0x8223c900` | returns session state `2`, `3` or `6` from `FUN_8223d29e` / `FUN_8223d29a` |
| `0x8223c934` | `FUN_8223d6b2` + `FUN_8223cb74` |
| `0x8223d3fa` | writes a state descriptor and two 4-byte values to client args 0/1/2 |
| `0x8223db90` | serialises an `RArray` into `[count][12-byte records...]` and writes it to client arg0 |
| `0x8223dc60` | reads client arg0 as a descriptor, copies it, completes the message |

The `+0x50` field of the session object tracks the reply/operation state; the
`state N` writers above set it before writing the response.  The external
`!ABServer` `ServiceL` switch is identified below.

The `0x8223d13e` loop is the first concrete path that **chunks attacker-sized
descriptors** into the privileged helper.  It is the highest-value function to
trace next: find its callers, and determine whether the chunk length and the
destination descriptor are checked against the helper's expectations.

## `CABServerSession::ServiceL` (found, walked from assembly)

`CABServerSession` is a `CSession2`.  Its vtable is at **`0x82245448`**;
the service slot points to **`0x8223d454`**:

```asm
8223d454  push {r0,r1,r4,r5,r6,r7,lr}
8223d45c  ldr  r0,[sp,#0x10]     ; r1 at entry = const RMessage2&
8223d45e  ldr  r6,[r0,#4]        ; RMessage2::iFunction
8223d460  mov  r3,r6
8223d462  blx  __ARM_switch8
8223d466  ; byte-offset switch table
```

The switch value is not the raw opcode: the table entry actually used is
**`opcode + 1`** (`iFunction` includes the +1).  That is why probe `fn 0`
reaches `0x8223d474`, not raw table entry 0.

Actual mapping, walked from the targets and checked against the probe:

| opcode | target | code path |
|---|---|---|
| 0 | `0x8223d474` | `d3fa`: writes three client args: session `+0x3c`, 4-byte `+0x60`, 4-byte `+0x64` |
| 1 | `0x8223d47e` | `d3d2`: calls `bdc0`, writes one 4-byte value to arg0; empty input gives `-18` |
| 2 | `0x8223d488` | checks `+0x68`; if zero calls `d37e`, which sets `+0x70` and initializes state |
| 3/4/5 | `0x8223d49e` | `ca38` + `39bcc` + `39cda` + `ca00`: backup state-machine start/stop path; empty input gives `-3` |
| 6 | `0x8223d52c` | if `+0x68 == 0`, stores `arg0` into session `+0x4c`; returns `0` |
| 7 | `0x8223d53a` | `d348`: compares `arg0` with session `+0x50`; if equal writes session `+0x58` to client arg1 |
| 8 | `0x8223d54c` | `d32a`: compares `arg2` with session `+0x50`; if equal stores `arg1` into `+0x54`; otherwise `-20` |
| 9 | `0x8223d55c` | `d2b2`: cancel; completes `-3` if a request is pending, otherwise returns `-1` |
| 10 | `0x8223d58e` | returns session `+0x6c`; normally `0` |

So the externally visible API is now clear:

- 0 = read state/status (three outputs)
- 1 = query with one 4-byte output
- 2 = initialize/start helper state
- 3/4/5 = backup operation state transitions
- 6 = set a session field from an integer
- 7 = compare integer + read session string/state
- 8 = compare two integers + set session value
- 9 = cancel
- 10 = read result/state

The interesting primitive is **opcode 6** (arbitrary integer into `+0x4c`) and
**opcode 8** (arbitrary integer into `+0x54` after matching `+0x50`), plus the
op3/4/5 state machine.  None of them takes a path yet; path/archive handling is
below this layer in `d13e` / the helper session.

`__ARM_switch8` is in `DRTRVCT2_2.dll` at `0x8039a7f8`:

```asm
ldrb ip,[lr,#-1]
cmp  r3,ip
ldrbcc r3,[lr,r3]
ldrbcs r3,[lr,ip]
add  ip,lr,r3,lsl #1
bx   ip
```

Raw table at `0x8223d466`, max `0xec`; target = table + offset*2.

Renamed in the live Ghidra program:

- `FUN_8223c946` -> `CABServerDoConnect`
- `FUN_8223d646` -> `CABServerCreateSessionBySid`
- `FUN_8223d454` -> `CABServerSessionServiceL`

## The real file-operation surface: backup-registration XML

The promising file path is **not** in `CABServerSession::ServiceL`; it is in the
`CSBESession` / `CDataOwner` registration loader.  This is still the best target,
but it is reached by the **secure** `!SBEServer`, not by the open `!ABServer`.

**[verified]** `FUN_8223b1d0` scans `\private\` for SID directories and, in each
directory, for `backup_registration*.xml`:

- `0x822445ac` = UTF-16 `\private\`
- `0x8224458c` = UTF-16 `*`
- `0x822445c4` = UTF-16 `backup_registration*.xml`
- `0x8223ae7a` does the two `TFindFile::FindWildByDir` passes.
- `0x8223ade8` parses the SID directory name as hex.
- `0x8223a902` creates a per-SID registration object; `0x82237d86` appends the
  full XML path to its `+0x1c` `CDesC16ArrayFlat`.
- `0x82237dde` walks that array and calls `0x82237dbe` on each path; the latter
  invokes `Xml::ParseL` with handler `0x8223a71e` (the `CDataOwner`
  `MContentHandler`).

So **any ordinary app can write its own `\private\<SID>\backup_registration.xml`**
(no capability needed for its own private directory).  `sbengine` later reads
that file with its own `RFs` and `AllFiles` privilege.

**[verified]** The XML handler accepts a drive-absolute path in
`<public_backup><include_file .../></public_backup>`:

- `0x8223a71e` is `CDataOwner::StartElementL`; it compares local names:
  `public_backup` (`0x822442d8`), `passive_backup` (`0x822442c4`),
  `active_backup` (`0x82244374`), `restore` (`0x82244388`),
  `include_file` (`0x822442ec`), `include_directory` (`0x82244300`),
  `backup_registration` (`0x82244324`), etc.
- `<public_backup>` sets mode `+0x330 = 2` and calls `0x8223a2d2`.
- `0x8223a5e0` handles `include_file`/`include_directory` and appends the
  resulting path to the data-owner path array.
- In mode `+0x330 == 2` it does `FindC(path, ":")` (`0x82244210`) and, if a
  colon is present, **appends the path unchanged** (`0x8223a66a`-`0x8223a68c`).
  There is no `..`/private/system path check at this layer.
- In mode `+0x330 == 1` it requires the path to contain the base path
  `+0x32c`, or prepends that base for relative paths.

A minimal registration XML shaped like this therefore adds
`c:\sys\bin\ssl.dll` to the data owner’s include list:

```xml
<?xml version="1.0"?>
<backup_registration>
  <public_backup>
    <include_file>c:\sys\bin\ssl.dll</include_file>
  </public_backup>
</backup_registration>
```

(Attribute vs element text still needs one probe; `0x8223a5e0` reads the first
XML attribute value, so a real registration normally uses
`<include_file name="..."/>`.)

**[verified]** `!SBEServer` opcode mapping (raw Thumb table at `0x8223e0fa`):
op 0/2 -> `0x8223dfc4`/`0x8223dfc4` via `0x8223b286` (load per-SID
`\private\<SID>\backup_registration*.xml` and enumerate data owners);
op 18 -> `0x8223d9a0` -> `0x8223b4f8` (registration from a client descriptor);
op 14 -> `0x8223da42` -> `0x8223b8ae` (restore stream).
A pushed capped test EXE with `NetworkControl+ReadDeviceData+WriteDeviceData`
connects (`0`), while the same EXE with no caps gets `-46` **[verified]**.  An
unsigned SIS requesting those capabilities is still refused by the installer
(`-10254`), so this is not yet a self-signed path.

**[verified]** The restore stream writer is below the registration layer:

- `0x8223e7cc` opens a temp file, creates directories, renames and writes via
  `backuprestore_ord4`; destination path is at `param_1+0x30`.
- `0x8223eaba` reads a 4-byte length from the restore stream, allocates an
  `HBufC` from `+0xd4`, fills it with the path bytes, then calls `0x8223e7cc`.
- `0x8223ed02` dispatches stream type 0/1 to `0x8223eaba` or `0x8223ec3e`.
- Reachability: `CSBESession::ServiceL` (`0x8223e0ec` switch) -> `0x8223da42` ->
  `0x8223b8ae` -> `0x8223ed02` -> `0x8223eaba` -> `0x8223e7cc`.

**Current blocker / boundary [verified]:** the registration loaders
`0x8223b286` and `0x8223baf4` are called from `CSBESession` paths
(`0x8223dfee`, `0x8223d99a`), and `!SBEServer` is denied to a no-cap client
(`-46`; policy `0x82244760` requires `NetworkControl` + `ReadDeviceData` +
`WriteDeviceData`; the old `DiskAdmin` reading was wrong).
`!ABServer` only reaches `CABSession` op0..10; op3/4/5 call `39bcc` for
state/children, not `b1d0`/`b286`/`baf4`, so it does **not** load XML.

Consequence: the registration XML lets an app **name an absolute source path**
(`include_file`), but that is not by itself an arbitrary restore destination.
The restore writer `0x8223e7cc` puts an explicit path policy in front of the
write:

| destination path | action |
|---|---|
| contains `backup_registration.xml` | `backuprestore_ord4` |
| matches `?:\sys\*` | `backuprestore_ord4` |
| matches `?:\resource\*` | `backuprestore_ord4` |
| matches `*\import\*` | `backuprestore_ord4` |
| matches `?:\private\*` | `MkDirAll` + `RFile::Rename` in `sbengine` |
| anything else | no write |

`backuprestore_ord4` is `RRestoreSession::RestoreFileL(RFile&, TDesC&)` from
`backuprestore.h`: it transfers the temp `RFile` to the **software-install
server** (`uiss_ord3`).  So `c:\sys\bin\ssl.dll` does not go through a direct
write in `sbengine`; it goes through InstallServer's restore path, which is
where signature/package validation lives.

So the normal model **is** X -> X: `include_file` names a file to back up and
the same path is the restore target.  The only loophole confirmed so far is
that `public_backup` accepts an absolute source path, not that the restore
destination is freely client-chosen.  A real exploit would need to control the
restore stream/archive and get InstallServer to accept a system-file restore;
that is not demonstrated.

It is also **not yet a no-capability primitive through `!ABServer`**.  The next
question is whether any open service or helper can be made to load the
`CDataOwner` registry, or whether the `!SBEServer` policy/SID check can be
reached indirectly through a started backup helper.

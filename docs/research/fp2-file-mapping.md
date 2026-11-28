# Belle / Belle FP2 file mapping (RFileMap): the unmapped exec calls (2026-11-26)

`tools/personality/check.py` lists FP2 (sym102) exec calls with no implementation: Sd8 and S10f..S115
(Belle sym101: S10e..S114). They are not missing pieces of an existing API; see below.

## S11, S12, Sd8 (FP2): unreachable [V]

- S11, S12: FP2 EUser has no stub for them (the `svc 0x10` and `svc 0x13` stubs are adjacent; Belle EUser has
  stubs for every number). Only EUser issues exec calls, so no user code can reach them.
- Sd8: one stub (`euser.dll+0x2e78`, where Belle had ThreadGetHeap / ThreadAsProcess), with no BL/BLX caller
  and no pointer to it anywhere in the core image. Dead code.
Kept `!invalid` (logged, KErrNotSupported). `check.py` still names Sd8 because a stub exists.

## S10f..S115 (FP2) = EUser ords 2547..2553: the file server's memory-mapped files [V]

Only `efile.exe` imports them. Its client is a Belle-only `efsrv` subsession, which is Qt's Symbian `RFileMap`
(names from Qt's public API, used as naming references only):

| efsrv ord | what [V from code] |
|---|---|
| 425 | Open(RFile&, TInt64 offset, TInt size, mode, ...): duplicates the RFs, subsession opcode 0x93, 24-byte request (offset64, size, flags 0x40000 \| 0x200 if mode bit 0, mode); the server writes 4 bytes = the base address |
| 426 | Open(RFs&, name, ...): opcode 0x92, same request |
| 427 | Close (CloseSubSession 0x1c) |
| 428 | Base(): the address the server returned |
| 429 / 430 | Flush (opcode 0x94, async / sync) |
| 431 | PageSizeInBytes (UserHal) |

Users on the 808 (import index): `QtCore.dll` (425-428, 430, 431), `sqlite3.dll` (425, 427, 428).

efile's open path (`efile+0x79de` in the 701 Delight ROM) maps only if all hold, else returns KErrNotSupported
(-5) **without any exec call**:
1. the file's local drive caps have `iDriveAtt & KDriveAttPageable` (0x100);
2. `TBusLocalDrive::QueryDevice(2, 4-byte buf)` succeeds (2 is not in the EPL `TQueryDevice`: [I] the drive's
   paging device id).
Then:
- ord 2552 (S10f) with that id -> a per-file kernel object (handle kept in the file's CFileCB extension +0x48);
  ord 2550 (S112) closes it.
- the file's block map (`CFileCB::BlockMap` entries, collected into one buffer) plus a request {offset64,
  file size64, length rounded to the page size, mode, client process handle, the first SBlockMapInfo, map
  buffer, its size} -> ord 2549 (S113) -> a mapping handle (efile keeps it) and the base address in the
  client process (written to the client). ord 2547 (S114) removes the mapping on close.
- ord 2551 (S111) [I] "pages written through the mapping": 1 -> efile sets the archive bit and flushes.
- ord 2553 (S110) [I] a file range changed through a normal write: the mapping must drop those pages.
- ord 2548 (S115): no caller found.
So the kernel side is demand paging of a file's blocks through the drive's paging device, with write-back:
the code-paging machinery (block map + DPagingDevice), made writable and visible in a client process.

## On qembian today [V]

Our drives (stand-in media: `nvmem`, `nvmem2`, `iram`) report no `KDriveAttPageable`, so efile returns
KErrNotSupported to `RFileMap::Open` and never reaches these exec calls (no `EXEC92: unmapped` line in any
session log). A self-consistent "no file mapping on this drive" state.

Open: whether a real FP2 phone maps files on C: / E: (pageable eMMC drives) [I: likely, since the 701 and 808
page code from eMMC]. Probe: `RFileMap::Open` on C: and E: and the drive caps, on the tester's 603. If it maps
there, matching it needs (a) a paging device on our media stand-ins (KDriveAttPageable, QueryDevice 2, paging
reads and writes) and (b) a file-mapping memory manager in our flexible-model kernel behind these seven calls.

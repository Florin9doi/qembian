# Running N-Gage 2.0 games on qembian — findings (2026-11-24)

Context: the N-Gage 2.0 compatibility app (`~/work/ngage-installer-symbian3`,
git@github.com:yeatse/ngage-installer-symbian3.git) runs Nokia's N-Gage 2.0 runtime + games
natively on Symbian^3 phones. We run those phones on qembian (our EKA2 kernel in QEMU). This
documents (a) the posting/display performance fix and (b) a deep investigation into why the game
"ONE" (`~/Downloads/One.n-gage`) would not install on fresh phone instances, and what does work.

## 1. The posting (display) performance fix  [built, installed, NOT runtime-verified]

Branch `perf/double-buffer-posting` in the ngage repo (local only, 2 commits), `native/posting/main.cc`:

- **Root cause of ~20 fps on real 680 MHz hardware** (dynamic trace on a running phone): the compat
  app's Display Posting DLL did a **full-frame software 565→XRGB8888 conversion every frame** into a
  **single-buffered** compositor surface (`GCEBE: surface … buffers 1`). Invisible on a fast desktop
  host; CPU/bandwidth-bound on a real phone. Plus a transparent (alpha-0) overlay layer composited each
  frame. (See `docs/posting-performance.md` on the branch.)
- **Fix**: create the GCE surface in the game's own pixel format (565→`RGB_565`, x888→`XRGB_8888`),
  hand the game the mapped surface buffer so it renders straight into it (**zero copy**, no per-pixel
  reencoding), and **double-buffer** with `RSurfaceUpdateSession::NotifyWhenAvailable` (ordinal 2,
  from `external/oss.FCL.sf.os.graphics/.../surfaceupdate/eabi/surfaceupdateclientU.def`) pacing so the
  game renders the next frame while the compositor scans out the current one. XRGB fallback + the DSA
  path untouched.
- **Build**: `docs/build.md` flow, SDK 0.3.0 (symbian-platform, clang 23). v1.0.6 == build base
  `62fe751`; our only delta is the posting DLL. Output `ngage-installer-symbian3.sis` (unsigned).
  It compiles clean; installed on n8-br.
- **Status**: NOT yet runtime-verified, because no N-Gage game will launch on our fresh instances
  (section 2). Runtime check still owed: `GCEBE: surface … buffers 2` + native format + no shearing,
  plus a frame-rate/commit-rate measurement.

## 2. Why "ONE" would not install on a fresh instance — fully traced

### 2a. The `.n-gage` is two SIS packages, both UID 2000AFBF
`One.n-gage` is a MIME multipart (`boundary="KBoundary"`): `<RetailerInfo>` XML, `<Metadata>` SIS
(~71 KB) and `<Game>` SIS (~13.5 MB). **Both have UID 0x2000AFBF.** SIS `InstallType` (last-but-one
byte of SISInfo, kind 14):
- Metadata: **0 = Installation** (the base: shell, My Games icons → `c:\private\20007B38\import\*`).
- Game: **2 = PartialUpgrade** (the real game: `ONE.exe`+DLLs → `!:\sys\bin\`, `core/expansion/
  martial/weapon.12p`, `ONE.EXEv`, `startup.12p.ngdat` → `!:\private\2000AFBF\`; `Arena/*`, `as.dat`
  → `c:\private\2000AFBF\`). `!:` = the drive the user picks.

The N-Gage installer installs Metadata (base) then Game (the PU on top). Hooked
(`hooked.n-gage`) has the identical structure, so it is not a workaround.

### 2b. The actual install error (KIPC trace, `--trace 0x80800800`)
On a clean instance the Game PU over the freshly-installed Metadata base fails:
```
installserver → NgiInstaller::!UISS  r:-11   (KErrAlreadyExists)
```
with a preceding **"question Incompatible"** dialog. Installing the two SIS manually by
`sydb sis install` reproduces it exactly: Metadata → `result 0`; Game → `result -11` (as a PU) or
`-10256` (`KErrSISWouldOverwriteFile`, when patched to Augmentation). So the **PartialUpgrade is
rejected as incompatible with / overwriting the base** on our instances. The Metadata and Game
overlap on the `import\*` icon files, which a valid PU would eclipse but ours is not allowed to.

### 2c. A misdiagnosis to avoid repeating
In the first (`0x80C00000`, KLOCDRV+KFAIL) trace I read a `r:-14` as `KErrDiskFull` and enlarged C:.
**`-14` is `KErrInUse`; `KErrDiskFull` is `-26`.** Enlarging C: did not fix the install (confirmed
with 206 MB free). `models/nokia-n8-rm596/model.toml` C: was changed 64M→256M on that wrong basis —
it is a reasonable headroom bump (64M left only ~4.5 MB free once the CFW filled it) but is NOT the
install fix; revert if undesired. The migration method (extract C: tree, mformat a bigger image,
copy back, swap `nvmemory.img`) works and the phone keeps the data (no reformat).

### 2d. The launcher catalog is a second, independent gate
Even with the game fully installed at the OS level, the N-Gage launcher (`playserver.exe`) decides
play-vs-install from its **own** catalog `C:\private\20003B85\gamepurchase.db` (`installationStatus`),
**not** the SWI SIS registry. A `sydb`/standalone install does not touch that DB, so the launcher
still offers "install" and loops back into the -11. The DB is a Symbian DBMS; editing the status
blind is risky and was not completed.

## 3. What DOES work — reverse-engineered standalone install
- Extracted all 72 files from the Game SIS (correct field kinds from the yeatse build code:
  SISFileDescription=24, SISInstallBlock=28, SISData=30→DataUnit=31→FileData=32→SISCompressed=3,
  `<IQ algo,len>`+data; description tail is 28 bytes `<IIQQI operation,options,ulen,ulen,index>`).
  Script: scratch `ex3.py`/`ex4.py`.
- **Patched the Game SIS `InstallType` 2→0 (standalone)**, recomputing only the controller checksum
  and keeping the original data + data-checksum bytes. It then installs with **`result 0`** via
  `sydb sis install`, placing every file + a full 6801-byte SIS-registry entry listing `ONE.exe`.
  So ONE is genuinely OS-installable on a clean instance this way.
- Placing the extracted files + restoring a full `sisregistry/2000afbf` also yields a correct OS
  install, and `gamepurchase.db` restore makes ONE appear in My Games — but see 2d (launcher still
  wants to install).

## 4. The open question — n8-delight's special state
ONE installed and ran on the owner's **n8-delight** instance first try (same ROM, same packages), but
the Metadata+Game-PU install is "Incompatible" on fresh clones. The difference is instance state, not
the file. Leading hypotheses (unconfirmed): a pre-existing compatible base/older ONE on n8-delight so
the PU could apply; the N-Gage app installed there via the phone UI (full first-run) vs our silent
`sydb sis install`; or the install drive. Resolving this is the cleanest route to a launch-able game
(the app's own install would set `gamepurchase.db` correctly).

## 5. Paths to a runtime posting-fix test (pick one)
1. **Reproduce n8-delight's working state** (needs the owner's answer on §4) and install ONE through
   the N-Gage app, then launch and check the posting path.
2. **Trim the overlapping `import\*` files out of the Game SIS** so the PartialUpgrade no longer
   conflicts with the Metadata base, rebuild the `.n-gage`, install via the app (sets the catalog),
   launch. (SIS edit: remove those SISFileDescriptions + their data blobs + fix indices.)
3. **Set `gamepurchase.db.installationStatus` = installed** for ONE after the standalone OS install
   (needs the N-Gage DBMS schema / the "installed" enum value).

Any N-Gage game exercises the same posting DLL, so the test is game-agnostic once one launches.

## 6. Dead end: "allow unsigned" policy (owner, 2026-11-25)
`AllowUnsigned = true` in `swipolicy.ini` (what the 808 profile does, H-808-allow-unsigned) does **not**
disable signature checking. An unsigned package may only get the user-grantable capabilities, and the
N-Gage compat app is All-TCB (`tools/build.py`: `capabilities=0xffffe`; touch service AllFiles+SwEvent).
So the stock-based 808 (and 701) refuse it no matter how the policy is set. Don't spend time on this route.
It works only on ROMs whose install server is already patched (the N8 CFWs), or by placing the installed
files on C: directly.

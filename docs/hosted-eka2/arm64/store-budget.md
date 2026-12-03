# The translation store's disk budget

The translator saves what it translates in the store (`XLAT_STORE`): one unit file per code module. Before 2026-12-02
the store only grew. It now has a size limit, removes units nobody uses, and keeps the units every boot needs. Code:
`src/hosted/nucleus/nu_store.{h,c}` (policy and file handling), the kernel's per-module ROM identities in
`src/hosted/memmodel/linux/mquery.cpp`. Tests: `tests/nu_store_test.py` (policy, trimming, the boot set; the code under
qemu-aarch64 against a temporary store), `tests/xlat_store_test.py` (the tool), kn_efile's code-identity checks.

## Settings

| Variable | Default | Meaning |
|---|---|---|
| `XLAT_STORE` | none | the store directory (no store = nothing saved) |
| `XLAT_STORE_MB` | 1024 | the limit in MB, decimal; `0` = no limit |
| `XLAT_STORE_BOOT_S` | 90 | the boot window in seconds: units opened in it form this boot's set |

## The rule

- **When:** at start-up (before the phone boots) and whenever an append would take the store over the limit. Either
  way the store is cut to 9/10 of the limit, so the next cut is far off (one directory scan per crossing).
- **What never goes:** a unit this run has opened. The translator keeps its mapping and its index entries.
- **What goes first:** units that none of the last 3 boots used. Least recently used first (a unit's mtime is its last
  use: a run sets it when it opens the unit, and every append moves it); among equal times the bigger first.
- **What goes last:** the boot set's units, in the same order, only when nothing else is left to delete.
- **When nothing can go:** the append is refused (`ENOSPC`). The translator stops writing that unit for the run and
  the store takes nothing more this run; nothing is damaged. Counted as `appends refused` (and as the unit's write
  error in the `units:` line).
- Only `*.xu` files count and are ever deleted; anything else in the directory is left alone.

## The boot set

`boot-set.txt` in the store, one line per unit: `<mask, 2 hex digits> <unit file name>`. Bit 0 is the last boot, bit 1
the one before, up to 8 boots. A run writes it once its boot window is over (a temporary file, then a rename): every
mask shifted by one, this boot's units get bit 0, lines whose mask became 0 are dropped. A unit is protected while one
of the last 3 boots used it. This matches what you asked for: core modules count by use, not by where they live, so
FM radio or Qt in the ROM goes like an app if boots don't touch it.

## One unit per ROM module

The core ROM used to be one unit (56 MB on the Pixel after a day). Now the kernel gives every ROM image its own
identity: its code range from the ROM directory (1684 images in the 808's ROM; the code follows each image's header),
and an id mixed from the ROM's checksum and time with the image's code address and size. ROM bytes outside every
image's code (headers, data files) keep the whole-ROM identity. RAM-loaded modules (ROFS, C:, E:) were one unit each
already.

## Size of the translator's tables

The Pixel's store had 1024 files after a day, exactly the translator's limit on units per run, and the index was full
(49,528 records not indexed): modules after the 1024th were never saved. The nucleus now asks for 8192 units and 2M
index entries (32 MB of RAM at most).

## Watching it

- Phone log, every 60 s: `XLAT: store: <MB> of <budget> MB budget; <n> units evicted (<MB>), <n> appends refused (<KB>);
  <n> boot units, <n> protected, <n> scans`.
- `tools/xlat/xlat_store.py order DIR [--budget MB] [--top N]`: the units in deletion order, with size, hours since
  last use and boot mask; with `--budget`, the units a start-up trim would delete get a `-`.

## Measured (Pixel 3a, 2026-12-02, test boots beside the phone, a 20 MB limit on purpose)

| Run | Loaded | Appended | Evicted | Refused | Boot set |
|---|---|---|---|---|---|
| 1 (empty store) | 0 | 77,822 blocks, 23 MB | 0 (everything in use) | 190 appends | 220 units written |
| 2 | 61,829 blocks | 7 MB | 262 units | 295 | 221 units, 220 protected |
| 3 | 62,282 blocks | 7 MB | 248 units | 294 | 220 units, 221 protected |

The store stayed at the limit in every run. One test boot writes ~23 MB at module granularity.

## Open doubts

- [doubt] Once full, a run takes nothing more until it ends, even if a later scan could free room (the "full" flag is
  sticky, to keep scans to one per run). A long session after a full start saves nothing new; check whether that matters
  with the real limit (1024 MB).
- [doubt] More than 32,768 × 7/8 unit names opened in one run: further units count as unused and could be deleted while
  open (their mappings stay valid, later appends go to a deleted file). Far above the 8192-unit table.
- [inferred] A ROM image's code starts right after its `TRomImageHeader` (rombuild's layout): an image where it does not
  is not split out and stays in the whole-ROM unit (counted nowhere yet).
- [inferred] Call traces no longer inline a callee from another ROM module when the store is on (a block's callee must
  be in its own unit, as for RAM modules already). Compare `call-trace blocks` with the store on and off.
- [doubt] mtime as "last use" assumes nothing else touches the files: a backup tool that copies the store without
  keeping times makes every unit look new (the next trims would then go by size order only within one second).
- [inferred] Default 1024 MB: the boot plus a day of apps was 166 MB with the 1024-unit cap; Qt-sized modules at ~9x
  code expansion need room. Change it with `XLAT_STORE_MB`.

## One writer per store (review 2026-12-02, finding 6)

Two processes on one store directory raced. `write_run` checks a unit's size when it opens its write handle, so an
append by the other process made its predicted record offsets wrong. A cut tail truncated a file the other had mapped.
Now the first process takes an exclusive `flock` on `<store>/writer.lock` for its life (the kernel drops it at exit,
crash included). A process that cannot get it runs without the store: it translates everything and touches no file.
The lock file is no unit (only `*.xu` count). Test: tests/nu_store_test.py `test_regression_one_writer_per_store`.
[inferred] one phone process per store is the only real use (the Pixel's service, the Android app's private dir); a
second one (a test run against the live store) is the case this guards.

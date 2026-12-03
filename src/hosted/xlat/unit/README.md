# unit: translation units, the persistent translation cache (`xu_`, hosted-arm64 P4)

Plan: `docs/hosted-eka2/arm64/plan.md` 6 (units, keys, store), 5.5 (lifetime), 5.7 (code that changes), 5.8 (rules).
This is the run-time half of P4: blocks the JIT translates from code with an identity are stored, and a later run (or
the same run, after the code was dropped) loads them instead of translating. AOT units (`symxlat`, compose-time ROM
units, whole-module translation) come later and will reuse this format's records.

| file | what |
|---|---|
| `xu.h` | public header: parameters, records, `xu_unit` / `xu_find` / `xu_append` / `xu_flush`, names, checksum |
| `xu_unit.c` | unit table, in-memory index, write buffer, file format, all store calls |
| tests | `tests/xlat_unit_test.py` (through the rt harness, `rt/tests/xr_harness.c`; libc store over a temp dir), P4b: `tests/xlat_unit_reloc_test.py` (relocatable units, open-file budget, names), `tests/xlat_store_test.py` (the store tool) |

Includes (plan 5.8: backend -> unit -> rt): `<stdint.h>`, `xu.h`, `xl_host.h` (the host interface: the store
functions), `xb_a64.h` (the record's fault and site types, the back end's `relocate` hook). rt includes `xu.h`.
Builds with the nucleus's flags; no libc symbol (tests/xlat_rt_test.py Build). **The nucleus build must compile
`unit/*.c` too** (tools/hosted/htest.py `xmods` gains `'unit'`).

## Contract (with rt and the host)

- `xl_host` (rt/xl_host.h), all optional (any zero: persistence off): `code_identity(user, addr, &id)` -> 0 / -1;
  `store_open(user, name, XL_STORE_READ | XL_STORE_WRITE [| XL_STORE_TRUNC])`, `store_size`, `store_read`,
  `store_append` (one write; anything but `len` is a failure), `store_close`, optional `store_map` (read-only mapping
  of the file as it is; never unmapped). All called with the machine lock held.
- `xl_code_id` (40 bytes, the kernel's `xg_code_id` has the same layout): base, size, kind (`XL_CODE_ROM` 1,
  `XL_CODE_RAM` 2), flags (`XL_CODE_RELOCATABLE` 1, set for kind 2), 128-bit id, data_base, data_size. A fixed module's
  identity changes whenever its bytes or load address change; a relocatable one's (P4b) is its **file's** (name, UIDs,
  version, section sizes) and does not depend on where the loader put it. A block is stored only if `[pc, gend)` lies
  inside `[base, base + size)`.
- `xr_config` (rt/xr.h): `persist` (nonzero = on when the host gives the functions), `unit_index_bits` (0 = 19),
  `unit_max_files` (units known in a run; 0 = 1024), `unit_buffer_bytes` (0 = 256 KB), `unit_build_id` (0 = none),
  `unit_open_max` (P4b: store handles open at once; 0 = 64).

## What is stored, what is loaded

- **Stored** (`rt/xr_rt.c` `fill`): a normal translation (not one-shot, not self-checking), inside its module, from
  host pages in state **code-ro** only (the guest cannot write them: ROM, loaded code segments). Code on pages the guest
  may write (watched or volatile: generated code, self-modifying code, a module mapped writable) is never stored
  (plan 5.7). The record holds the code as emitted, before any link: link sites point at their stubs, inline caches
  are empty, and the one address-dependent sequence (an inline cache's miss path computes its region's jump table with
  `adrp` + `add`) is rewritten to its canonical form `movz x2, #0; nop` (`xb_backend.relocate(.., 0)`). Nothing else in
  emitted code depends on where it is (helpers, stubs, exits through x28; branches inside a block pc-relative), so a
  unit is the same bytes whatever the cache layout (tested: byte-identical units from two different layouts).
- **Loaded** (`rt/xr_rt.c` `place`), on a lookup miss, before translating: the identity of the pc's module, its unit
  (opened and indexed on first use), each candidate record for the key (`xu_find`: format checks) then rt's checks:
  the record's emitter options, the guest pages readable, the guest bytes equal to memory now; room in the cache (the
  same flush / region-retire path as a translation); the pages watched as for a translation (a volatile page: never
  loaded) and the bytes compared again after the protection; code copied, every site relocated to the region's jump
  table (`relocate` refuses a site whose code is not what the back end emits there), registered exactly as a
  translated block (fault table, sites, page chains, jump table, epochs), I-cache flushed. A failed candidate is
  counted (`unit_rejects`) and the next one tried; none left: translate (and store the result).
- Correctness never depends on the cache: the bytes are compared, the identity only finds the file. A module whose
  identity changes gets another file; one whose identity stays but whose bytes changed gets its stale records refused
  and new ones appended (both kept; each run loads the one that matches).

## Relocatable units (P4b, 2026-12-02)

A RAM-loaded module (Symbian's loader puts EXEs and DLLs from ROFS/C:/E: wherever the memory model has room) is a
relocatable unit: identity `XL_CODE_RELOCATABLE`, keyed by its file identity alone, found wherever it is loaded.
- Keys: a relocatable unit's index keys and records' key / guest end are **offsets from the module's code base**
  (| Thumb); a fixed unit's (ROM) stay guest addresses.
- Records hold the code as emitted for the bases they were made at (`rbase`, `rdbase` in the record head) plus the list
  of relocations (`xb_reloc`: host offset, form MOVW/WORD, kind CODE/DATA): the back end emitted every module-relative
  address in a fixed form (`XB_OPT_RELOC`, a64/README.md "P4b"). The fault entries' guest pcs and the sites' keys are
  absolute at `rbase` too. Loading at another base adds the difference to all of them (rt `place`); at the same base
  nothing is patched. One unit holds records made at different bases (each moved from its own).
- Literal folding is off for relocatable units (`XU_RELOC_EOPTS`: `XB_OPT_LITERAL` cleared, `XB_OPT_RELOC` set):
  literal pool words are relocated by the guest's loader (a code address, a data address, another module's address or
  a plain number: the unit cannot tell), so the loads stay and read memory at run time; ROM units keep folding.
- The guest-bytes check: with no folding a block's checked range is exactly its instruction bytes, which are position
  independent (ARM/Thumb branches, `adr`, literal addresses are pc-relative). [inferred] a block whose bytes include a
  loader-relocated word (a trace that lifted a literal pool as instructions) is refused at another base by the same
  check (a miss, never a wrong load).
- Records of a relocatable unit carry its options word with `XB_OPT_RELOC` (another configuration never matches); a
  delta that is not a multiple of 4 is refused (Thumb's `Align(pc, 4)` would change; no real loader does that).
- DATA kind: carried by the format, moved by `data_base - rdbase`; [inferred] nothing emits it today (only folding could).

## Sharing translated code between processes (future risk, owner's question 2026-12-03)

**Today nothing is duplicated:** every Symbian process runs in one Linux process with one code cache, so a DLL's blocks
(Qt, the S60 UI libraries) exist once in RAM whichever apps call them.

**The risk: one Linux process per Symbian process (`docs/hosted-eka2/future.md` section 4) duplicates them.** `place`
(rt/xr_rt.c) *copies* a record into the process's private cache and then patches it: sites relocated to that region's
jump table, P4b relocations, and at run time chaining (`XB_OPT_CHAIN`) rewrites `b` instructions in place. Every
process would hold its own dirty anonymous copy of every hot DLL block. The unit file sits once in the page cache, but
the executable copies do not share it. [doubt] how much this would be: measure the cache's bytes per module with
several apps open before the process split.

Rosetta 2 style sharing (its AOT files mapped read-only, shared through the page cache [inferred: Apple's public
description]) would need, for us:
- unit code mapped `PROT_EXEC`, `MAP_SHARED`/read-only straight from the file (or one memfd per unit shared by all
  processes), never copied;
- no writes into those pages: everything per process (jump table, chain targets, inline-cache entries, relocated
  module bases of P4b units loaded at different addresses in different processes) reached through a per-process table
  from a register (exits already go through x28), so linked exits become `ldr` + `br` instead of a patched `b`;
- [inferred] cost: chained direct branches are one of our speed steps; a likely mix is shared pages for the bulk and
  private re-chained copies of the hottest blocks;
- relocatable units then need the same module base in every process, or position-independent module addressing in
  emitted code (P4b today writes the base into the copy).
Decide this together with the process split, not after it.

**Compression of units (owner's question 2026-12-03): not now; prefer file-system compression if ever.**
- Size: one test boot writes ~23 MB; the store budget (`XLAT_STORE_MB`, default 1024) caps it
  (docs/hosted-eka2/arm64/store-budget.md). [inferred] code compresses ~2-3x with LZ4/zstd: tens of MB saved on a
  phone with tens of GB of flash.
- Load speed: [inferred] LZ4 decompresses a few hundred bytes per block in well under the ~3.5 us a load costs now
  (Numbers below), so speed is not the issue either way.
- The real cost: compression inside our format means decompressing into anonymous memory, which rules out the shared
  mapping above for good. Transparent file-system compression (f2fs on Android, APFS on Apple hosts) keeps it: the page
  cache holds the decompressed pages and an mmap still shares them. [doubt] whether Rosetta's cache files use APFS
  compression; [doubt] which file system the Pixel's postmarketOS root uses (f2fs compression is per file
  (`chattr +c`), ext4 has none).
- If storage ever matters (a small-flash host): a configurable per-record LZ4 flag in the format, off by default and off
  for any unit we map shared.

## File names (P4b)

`<id[0] 16 hex><id[1] 16 hex>-<base 8 hex | rel>-v<format 2 hex>-o<unit options 8 hex>-c<code version 8 hex>-b<build id
16 hex>-h<back end name hash 8 hex>.xu` (97 bytes at most; `rel` = a relocatable unit). Every part of the configuration
is spelled out: two configurations never share a name. Bug fixed (2026-12-02, 538 bad files on the Pixel after
switching XLAT_OPTS): the old 8-hex tag mixed the unit options in shifted left by 48, so the lazy bit (31) fell off and
`XR_OPT_LAZY` on and off shared every name (each run emptied the other's files as foreign);
`tests/xlat_unit_reloc_test.py test_regression_switch_sets_never_share_a_unit_name`. Older files (format 1-2,
`<id>-<base>-<tag>.xu`) are never opened; `tools/xlat/xlat_store.py` lists and prunes a store by tag.

## Open files (P4b)

At most `open_max` store handles are open (`xr_config.unit_open_max`, 0 = 64): an LRU list of the units holding one
(read or append); opening one more closes the least recently used unit's handles (never the one being used). A closed
unit keeps its index entries, size and mapping (`store_map` mappings outlive the handle) and opens its file again when
it reads a record beyond the mapping or appends (`unit_reopens`, `unit_handle_closes`). Replaces the nucleus's raised
open-file limit [hack] (778 unit files open in one 808 session).

## File format (version 4, little-endian)

Header, 80 bytes: magic `XLU\0`, version, header size (80), tag, build id (u64), back end name hash, emitter options,
base (0 for a relocatable unit), size, kind, flags, id[0], id[1], data size (relocatable; else 0), 4 reserved (0),
checksum of bytes 0-71 (u64). Every field must match or the file is foreign/damaged: counted (`unit_bad_files`),
emptied (`XL_STORE_TRUNC`) and written again from the next append.

Record (8-aligned, self-delimiting): head of 48 bytes: magic `XUR1`, total length, key (pc | Thumb, or the offset |
Thumb), guest end, code bytes, nfaults | nsites << 16, emitter options, meta (instruction bytes / 2 | the inlined
callee's bytes / 2 << 8 | literal window << 16, what rt needs to emit the block again; with `XR_OPT_LAZY` nfaults is 0
and the options word has bit 31), nrelocs, rbase, rdbase, the inlined callee's key (pc | Thumb in the key's space; 0
and length 0: none; speed round 3, `XB_OPT_CTRACE`); the guest bytes padded to 4 (the main range's, then the callee's); the host code; the fault table (`xb_fault_entry`, 16 bytes each); the
sites (`xb_exit_site`, 16 bytes each); the relocations (`xb_reloc`, 8 bytes each); padding to 8; a 64-bit checksum of
everything before it (`xu_checksum`: each 8-byte word through a multiply / xor-shift step; a change of one word always
changes the sum). Checks on use: magic, length, key, checksum, emitter options (the unit's, `XB_OPT_RELOC` for a
relocatable one), guest size <= 256, code size 4-aligned and non-zero, fault offsets inside the code and in order, site
offsets inside the code and aligned, site kinds, relocations in order, not overlapping, inside the code, known forms and
kinds; a fixed unit's records have none and were made at its base. Version 1 -> 2: the meta word (speed round 2); 2 ->
3: P4b; 3 -> 4: the inlined callee (speed round 3; rt stores such a block only when the callee is inside the same
module and on a code-ro page, and checks its bytes, page and module bounds again at load).

Writing: records go into the write buffer (runs of one unit's records) and are appended when the buffer is full,
at `xr_unit_flush` and at `xr_machine_fini`; one `store_append` per run. The first append to a new or emptied file
writes the header; a file that ended unaligned (a crash) gets zero padding to 8 first. Every appended record is indexed
at once (a block dropped and needed again in the same run is loaded from the buffer: the buffer is flushed first).

Reading: when a unit is first used its file is scanned (through the mapping, or 96 KB reads) and every record header
indexed (key -> unit, offset, length); a header that makes no sense starts a resync (8-byte steps to the next record
magic); a record whose end is not followed by another record (a cut-off remains overlapped by later appends) is
indexed only if its checksum holds. Records are fully checked only when used.

Cut tails (2026-12-02): when the scan ends before the end of the file (the last record cut by a crash, or bytes no
record claims), the unit remembers where its last good record ends; with the host's optional `store_cut` (the nucleus:
ftruncate) the run's first write to that unit shortens the file there, so the new records follow the good ones and the
remains are not skipped and counted again every run (the Pixel counted 158 at every boot). Counter `unit_cut_tails`
(the "XLAT: relocatable units" line). A unit that is never written again keeps its tail (counted again at each run:
harmless). Without `store_cut` the old behaviour holds (later records follow the remains). Tests
`tests/xlat_unit_test.py Persist.test_regression_cut_tail_is_cut_not_counted_every_run`, `test_cut_tail_of_header_only_bytes`.

## Numbers (2026-12-01, qemu-aarch64 on the PC: relative only)

`XU_REPORT=1 python3 tests/xlat_unit_test.py Persist.test_numbers`: a program of 1,502 distinct blocks (add, load,
store, branch each): run 1 translates 1,502 blocks in 13.5 ms (9.0 us each), unit 312 KB (360 KB with every P3b
switch: link stubs and inline caches); run 2 translates 0 and loads 1,502 in 5.3 ms (3.5 us each, opening and indexing
the unit included): the load costs ~40% of a translation here. [doubt] the ratio on the Pixel 3a; measured there with
the counters `translate_ticks` vs `unit_load_ticks`.

P4b (`XU_REPORT=1 python3 tests/xlat_unit_reloc_test.py Relocatable.test_numbers`, the same program): a load at another
base 3.7-4.0 us per block (2-3 relocations each) vs 3.6-3.8 us at the base it was made at vs 9.6 us to translate.

Tests (`tests/xlat_unit_test.py`, 20 tests, ~10 s): second run 0 translations for the plain configuration and each P3b
switch set; read path without mapping; ROM and RAM modules in separate units, guest faults exact from loaded blocks;
a new identity -> a new unit; same identity, changed bytes -> rejected, retranslated, both versions kept; other emitter
options / build ids ignored, a forged unit refused by its header and rewritten; a cut, a flipped code byte, a flipped
header, a garbled file; forged records with valid checksums (a wrong jump-table sequence, a fault entry beyond the
code, other emitter options); writable module pages, SMC, volatile and kernel-written code never stored; a loaded
block whose page is then written (write fault, drop, retry); stops, IMB, unload/reload through inline caches, page
chain collisions, cache full and region retire (also with a parked thread) with loaded blocks; relocation to other
cache offsets and reproducible units; a block needed again in the same run; one-file table, the smallest buffer, a
4096-entry index; an unwritable store; persistence off = no identity calls.

## Open doubts

- [inferred] only code-ro pages are stored: on the phone ROM and RAM-loaded code segments are guest read-only (plan
  5.7, P0.6). [doubt] if the hosted memory model maps a loaded code segment guest-writable, its code is never stored:
  check `unit_appends` vs `translations` on the Pixel.
- [doubt] differs from plan 6: these units are append-only logs of JIT blocks, written in place (not immutable files
  written to a temporary name and renamed), in one flat directory (not `<translator id>/<isa>/<hh>/`), with no side
  file and no eviction inside the translator (P4b: `tools/xlat/xlat_store.py prune` removes whole units by tag or
  age). [verified] 2026-12-02: the host (the nucleus, `nucleus/nu_store.c`) keeps the store under a disk budget and
  deletes whole unused units by last use and boot set (docs/hosted-eka2/arm64/store-budget.md); the translator sees a
  refused append as a write error. AOT units (P4 later) can be immutable as planned; the JIT store may stay a log.
- [doubt] two processes appending to one unit at once (two phones on one store): each append is one `write` with
  O_APPEND (atomic on a local Linux file system [inferred]), but a writer that finds the file grown since it opened it
  stops writing that unit for the run (its in-memory offsets would be wrong); records of the other writer are found at
  the next run.
- [inferred] P4b: a relocatable unit's identity comes from the kernel (file name, UIDs, version, section sizes): two
  builds of one DLL with the same name, version and sizes share a unit; their records are told apart by the guest bytes
  (rejected, both kept), as for a fixed unit whose identity stayed.
- [doubt] P4b: no literal folding for RAM-loaded modules (most of the 808's apps and ROFS DLLs) costs host code and
  loads; measure `reloc_blocks` vs `literal_blocks` and bytes per guest byte on the Pixel. A follow-up could fold the
  pool words the E32 image's relocation table does not relocate, and relocate the others by their section (CODE/DATA
  kinds are in the format already).
- [inferred] P4b: a forged record with a valid checksum can still move a word that is a movz/movk pair or a data word
  of the block by a wrong amount (the checks keep every write inside the block): the checksum guards damage, not
  forgery (plan 6 "Trust"), as before.
- [inferred] the index never drops entries: a long run that loads many modules or rewrites one module's bytes many
  times fills it (counted `unit_full`; beyond, blocks are still stored but not indexed until the next run).
- [inferred] a unit file grows without bound when a module with a constant identity keeps changing its bytes (each
  variant is appended once per run that translates it); `xcache.py` (P4 later) will compact or evict.
- [inferred] store I/O runs with the machine lock held (the first use of a unit reads its whole index; a full buffer is
  written in the middle of a translation). The nucleus's lock keeps one nanothread running; a slow store delays every
  thread that misses meanwhile. Measure on the Pixel (`unit_load_ticks`).
- [inferred] `store_map` mappings are never unmapped (one per unit file, for the life of the process).
- [inferred] code size: canonical forms a unit holds besides the inline cache's `movz x2, #0; nop`: an inline
  exit's or backward stub's `bl` to the region trampoline as `bl .` (XB_SITE_EXIT_BL/BACK; `relocate` points it at the
  loading region's trampoline); the compact miss path (`ldr; blr`) needs nothing. Records keep 16-byte fault entries
  (`addr_off` in the former padding) and sites; the region keeps 8-byte ones.
- [inferred] the build id is the caller's (`xr_config.unit_build_id`); with 0, a translator change that does not bump
  `XU_FORMAT_VERSION` could load blocks emitted by an older emitter. The nucleus build should pass a hash of the
  translator's sources.
- [inferred] a record's guest bytes are compared, not hashed: exact, and cheaper than a hash for blocks of <= 256 bytes.
- [inferred] the record checksum guards against damage, not forgery (plan 6 "Trust"); the format checks and the
  back end's site check keep a forged record from making the runtime write outside the block it copies.

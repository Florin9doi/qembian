# rt: the translator's run time (`xr_`, hosted-arm64 P3a step 3)

Plan: `docs/hosted-eka2/arm64/plan.md` 5.2 (structure), 5.4 (entry points), 5.5 (faults, stops, lifetime), 5.7 (code
that changes), 5.8 (rules), 7.2 (counters). Plain configuration (`xr_config.opts` 0): every block exits to the
dispatcher, no chaining. Optimised configuration (P3b): the switches of section "P3b" below.

| file | what |
|---|---|
| `xr.h` | public header: machine, threads, `xr_run`, write faults, invalidation, signals, stops, stats, inspection |
| `xl_host.h` | the OS interface (plan 5.8 rule 4): guest page rights, protection, code memory, lock, counter |
| `xr_rt.c` | everything above (one file: block map, code cache, page states, dispatcher, signals) |
| `tests/xr_harness.c` | the test program: a libc `xl_host` (store over `XR_STORE` too), a toy kernel, ARM/Thumb programs (`tests/xlat_rt_test.py`, `tests/xlat_unit_test.py`) |

Includes (plan 5.8 graph; `tests/xlat_rt_test.py` Build): `<stdint.h>`, `xr.h`, `xl_host.h`, the back end's `xb_a64.h`
(which brings `xi.h`, `xd.h`, `guest.h`). Builds with the nucleus's flags plus `-mgeneral-regs-only` (a kernel
diversion saves only x0-x30 + NZCV; guest d0-d15 live in v8-v23) and needs no symbol outside the translator; the whole
translator needs `memcpy`/`memset` only (from the emitter).

## Contract

- **Machine** (`xr_machine_size`, `xr_machine_init(mem, size, cfg, &m)`, `xr_machine_fini`): caller memory for the
  machine (about 3.7 MB with 4 KB host pages and 65,536 buckets: two bytes per host page of the 4 GB, two bucket arrays,
  the translation arenas); the code cache from `xl_host.map_code` (any address). Config: the `xl_host`, the back end
  (`&xb_a64_backend`), the kernel's exec (`void exec(xg_context *, uint32_t n)`, called from translated code, stored in
  `xr_thread.exec`), cache size (>= 64 KB), the host protection granule (`page_shift` 12-16), hash bits, instructions per
  block (<= 64), the volatile threshold.
- **Threads**: `xr_thread_init(m, t, ctx)` fills what emitted code reads (ctx, dispatch, call, helpers, exec) and
  registers t; `xr_thread_fini(m, t)` unregisters it from any host thread (a thread that died inside an exec call
  included): afterwards it pins no code. One `xr_run` per `xr_thread` at a time (nesting runs of *other* threads inside
  an exec call is fine).
- **Dispatcher** `xr_run(m, t) -> xr_exit`: stop word -> `XR_STOP`; key = r15 | cpsr.T; lookup (volatile blocks
  self-check) or translate (decode, lift, emit into the cache, flush the I-cache); enter (`xb_backend.run`); branch
  exits loop, stop exits return `XR_STOP`, fault exits return `XR_FAULT` (exc, addr; ctx exact). An unreadable pc is
  `XR_FAULT` `XG_EXC_PREFETCH`; a misaligned one `XG_EXC_ALIGN`; a first instruction the lifter has no lowering for is
  `XR_UNSUPPORTED` (reason = xi_status); translator failures are `XR_ERROR` (`XR_E_*`).
- **Code that changes** (plan 5.7): page states per host page, `XR_PG_PLAIN / CODE_RO / WATCHED / VOLATILE`.
  Translating from a page the guest may write (any 4 KB guest page of it, `xl_host.guest_page`) takes its write access
  (`protect(.., 0)`, state watched); pages the guest cannot write become code-ro with no protection change. The bytes
  are lifted from a snapshot, the pages are protected, then the snapshot is compared with memory again (another thread
  may have written in between; up to 4 rounds, then a one-shot block).
  - `xr_write_fault(m, addr)` (the kernel's own write faulted): page watched and guest may write -> drop its blocks,
    give the protection back (`protect(.., 1)`), state plain, count a flip -> `XR_WF_RETRY`. A page released earlier
    (flips > 0, not watched, guest may write) -> its protection is given back again and `XR_WF_RETRY` (a second
    writer's stale fault). Else `XR_WF_NOT_MINE`. Decided from the page table alone (no read/write bit needed).
  - `xr_signal(m, t, si, hc)`: pc outside the cache -> `XR_SIG_NOT_MINE`; in t's current block at a fault-table entry:
    a watched page (si's address, or every page the access touches) -> as above, and hc resumes at the dispatcher as a
    branch exit to the faulting instruction (`xb_backend.retry_resume`): the dispatcher runs that one instruction in a
    one-shot block (not watched, never in the map), then translates on normally -> `XR_SIG_RETRY`. Otherwise a guest
    data abort (`fault_resume`, the address narrowed to the first missing byte of a page-crossing access) ->
    `XR_SIG_FAULT`. Anything else -> `XR_SIG_BUG`. The caller converts with `xb_a64_hostctx_from_ucontext` /
    `_to_ucontext` (a64/xb_a64_ucontext.c) and writes hc back.
  - `xr_invalidate(m, addr, len)`: drop the blocks overlapping the range; pages left without blocks go back to plain
    (watched ones get their protection back); volatile pages stay volatile. `xr_flush(m)`: drop everything.
  - Volatile (plan 5.7 point 5): after `volatile_after` flips a page stays writable; its blocks carry a copy of their
    guest bytes and the dispatcher compares it before entering (mismatch: drop, count, translate again).
- **Lifetime** (plan 5.5; the plain configuration, epochs: "P3b" below): blocks are never freed one by one. The cache is a bump pointer; full (or `xr_flush`) drops
  all blocks and restarts at 0, stepping over the block of every registered thread (`xr_thread.cur_block`, set by the
  dispatcher under the lock): a thread blocked in an exec call or preempted by a signal returns into intact code.
- **Stops**: `xr_request_stop(t)` (async-signal-safe store), `xr_clear_stop(t)`; `xr_run` returns `XR_STOP` while the
  word is set; the state is in `t->ctx` (`xr_context`).
- **Locking**: one machine lock (`xl_host.lock`, not recursive) around lookup/translation, invalidation, write faults,
  signals and thread registration; never held while translated code or exec runs. Lock-free: `xr_pc_in_cache`,
  stop requests, `xr_stats_of`.

## P3b: the switches (2026-12-01)

`xr_config.opts` (0 = the plain configuration, exactly as P3a); LOCKFREE, CHAIN and IC turn EPOCH on. The emitter
options follow (`XB_OPT_SVC_EXIT` with EPOCH, `XB_OPT_CHAIN`, `XB_OPT_IC`) and are recorded in every block.

| switch | what |
|---|---|
| `XR_OPT_EPOCH` 1 | lifetime by epochs and code regions (below); svc leaves through the dispatcher |
| `XR_OPT_LOCKFREE` 2 | a dispatcher lookup that hits takes no lock (chains published with release stores, dead blocks skipped) |
| `XR_OPT_CHAIN` 4 | an exit stub sends the dispatcher its link site; the dispatcher patches it to the target (`links`) |
| `XR_OPT_IC` 8 | inline caches filled by the dispatcher (`ic_fills`); a jump table per region (`jtab_fills`) serves misses from translated code |
| `XR_OPT_POISON` 0x100 | tests: a reused region is filled with udf first |

`code_regions` (EPOCH only; 0 = 4): regions of `code_cache_size` each, mapped when first needed. With CHAIN a region is
at most 128 MB (`xb_backend.max_link_span`), with IC at most 2 GB.

**Lifetime (plan 5.5, epochs).** A machine epoch counter; every thread announces the current epoch at its quiescent
points (each dispatcher pass, before it looks anything up) and is *offline* outside `xr_run` and inside an exec call (the
svc-exit stub stores `XR_EPOCH_OFFLINE` before calling exec; exec returns to the dispatcher, never into a block, so a
thread blocked in exec holds no code). Dropped blocks keep their memory; memory is reused only per region: a full cache
(or `xr_flush`) *retires* the active region (every block dead, every link and cache entry undone, the jump table
emptied, epoch + 1) and activates another. A retired region is reused when no thread can still be in it. The rule is
exact because (1) links, inline caches and jump tables never point outside their region (`fill_site` checks, the
emitted miss passes its own region's table), so a thread changes region only through the dispatcher, and (2) the
dispatcher enters code only with an epoch of the region it enters (a lock-free hit re-checks the epoch, a locked one
re-announces): a thread with epoch e can only be in the region active at e, so region R is held iff some online thread
has `R.active_epoch <= e < R.retire_epoch`. Otherwise a new region is mapped (`region_maps`); with none left the
translation fails with `XR_E_CACHE_HELD` (`cache_held`), never a crash. A thread parked anywhere (in a block, a stub, a
helper, the lock-free dispatcher) holds only its region; dropped or retired blocks it runs on are intact and lead it to
the dispatcher at their next exit (their sites are reset).

**Links.** Every link site and inline cache pointing at a block is an `xr_ref` on that block's incoming list; dropping
a block (invalidate, write fault, self-check failure) first resets every site pointing at it and every site of its own
(`unlinks`), and its jump-table entry. Volatile (self-checking) and one-shot blocks are never linked into, cached or put
in a jump table: they are entered only through the dispatcher, which runs the self-check (plan 5.7 point 5). A link site
is used only if no region was retired since the code that made it was entered (`seen_retires`).

**Locking.** The lock stays for translation, invalidation, write faults, signals, linking/filling, thread registration
and (without LOCKFREE) every lookup. Counters touched without it are relaxed load/store pairs (a lost increment is
possible under real concurrency).

**What the nucleus sets** (`nu_xlat.c`): `.opts = XR_OPT_P3B` (or any subset: each switch alone works), `.code_regions = 0`
(4) or 2, `code_cache_size` <= 128 MB. `xr_signal` needs no change (it finds the block by host pc in any region).
`nu.h`'s `nu_xlat_stats` copies the new counters at the end of `xr_stats` by name.

## Code size (2026-12-01)

Switches (in `XR_OPT_P3B`; details and numbers: `a64/README.md` "Code size"): `XR_OPT_COMPACT` 0x10, `XR_OPT_FLAGS`
0x20, `XR_OPT_LITERAL` 0x40, `XR_OPT_CHECKS` 0x80, each the emitter option of the same name (`eopts_of`). What the
runtime does for them:

- **Block metadata** (the region holds code + metadata, so this is half the size): header 40 bytes (was 136): key,
  guest end, flags, emitter options, region, 16-bit code size and counts, then 32-bit links: the incoming list and
  the allocation chain as region offsets, the key and page chains as block ids (`bid`: region << 29 | header offset >>
  3; the bucket arrays hold ids too). The code is right before the header (`bcode`), fault table, copy, sites and refs
  follow it (`bfaults` .. `brefs`, derived from counts). Fault entries 8 bytes (`xr_fault8`: guest pc as an offset,
  Thumb from the key, always abort), sites 8 bytes (`xr_site8`: offset | kind, stub offset, key), refs 16 bytes (region
  offsets: links never leave a region); `fault_get` / `site_get` rebuild the back end's 16-byte forms for its calls,
  `xr_signal` searches the compact fault table. `meta_fits` refuses a translation or unit record that does not fit
  (code >= 64 KB, guest > 255 bytes: none of ours). Blocks are 8-aligned. `code_cache_size` < 4 GB.
- **Region trampoline** (COMPACT + CHAIN): `xb_backend.emit_region_stubs` writes the inline exits' link trampoline
  before a region's first block (`xr_region.rstub`); `xb_out.rstub`, `patch_link` (unlink) and `relocate` (unit load)
  take it.
- **XB_EXIT_LINK**: an unlinked inline exit leaves with `link_site` = its site or stub and no target; `site_key`
  (under the lock) finds the block (`find_block`) and the site, and sets r15 / T from its key; then the exit is linked
  as before. **XB_EXIT_RECHECK** (CHECKS): r15 = the instruction; it runs once as a one-shot block emitted without
  XB_OPT_CHECKS (the write-fault retry's path; `rechecks`). The dispatcher sets `xr_thread.jtab` (the entered block's
  region table) for the shared inline-cache miss stub.
- **Literals** (LITERAL): when every page of a block is code-ro, the snapshot is the emitter's read-only window; a
  block that folded a literal beyond its instructions gets that guest end (`literal_blocks`); the literal bytes are
  compared again after emission.
- Units store the emitter's own (16-byte) tables, so the unit format is unchanged; the back end's code version is in
  the unit tag (`unit/README.md`).
- Counters appended to `xr_stats`: `literal_blocks`, `rechecks`. `xr_thread` grew (`fault_stub`, `link_stub`,
  `ic_miss`, `jtab`, `recheck_stub`, `link_inline`: `xb_a64_abi.h`); `xr_thread_init` fills them from the back end.

## P4: the persistent translation cache (2026-12-01)

`xr_config.persist` (0 = off: exactly the behaviour before; no identity call). On when the host gives `code_identity`
and the `store_*` functions (rt/xl_host.h). Format, rules, numbers and doubts: `unit/README.md`.

- A lookup miss (`fill`, lock held) asks the host for the pc's code identity, opens that module's unit on first use,
  and tries its records for the key (`place`): emitter options, readable pages, guest bytes = memory, room (the same
  flush / retire path as a translation), pages watched as for a translation (volatile: never), bytes compared again,
  code copied and every site relocated (`xb_backend.relocate`, the region's jump table), then registered exactly as a
  translated block (flag `BF_LOADED`, `xr_blockinfo.loaded`). Otherwise the block is translated, and stored if it is a
  normal block inside its module from **code-ro** pages only.
- Counters (appended to `xr_stats`): `unit_loads`, `unit_load_bytes`, `unit_load_ticks`, `unit_misses`, `unit_no_id`,
  `unit_rejects`, `unit_appends`, `unit_append_bytes`, `unit_files`, `unit_bad_files`, `unit_bad_records`,
  `unit_write_errors`, `unit_full`. A miss with an identity ends as a load or as a unit miss.
- `xr_unit_flush(m)`: write the buffered records (the nucleus at idle and before exit; `xr_machine_fini` does it).
- The machine's memory grows by the unit cache when persistence is on (`xu_size`: 8 MB index by default + 256 KB
  buffer + 96 KB scratch + 100 bytes per unit slot).

## P4b: relocatable units, bounded unit files (2026-12-02)

Progress log `docs/hosted-eka2/arm64/p4b-progress.md`; format and rules `unit/README.md` "Relocatable units".
- `fill`: a module whose identity has `XL_CODE_RELOCATABLE` (kind RAM; the identity is its file's) is looked up with
  the key `pc - base` (module-relative); a translation for it is made with `XU_RELOC_EOPTS` (no literal window,
  `XB_OPT_RELOC`, relocations collected in `m->relocs`) and stored with its relocations and the bases it was made at.
  Other blocks (one-shots, self-checking, ROM) are emitted as before.
- `place`: delta = the module's base now - the record's base (a multiple of 4, else refused). Delta 0: nothing is
  patched. Otherwise the fault entries' guest pcs and the exit sites' keys are moved (copies in the emitter's tables)
  and every relocation patched (`xb_backend.reloc_apply`; DATA kind by the data base delta) after the code is copied,
  before the I-cache flush. The block is registered at base + offset like any other (`b->eopts` carries
  `XB_OPT_RELOC`, so lazy metadata emits it again in the same layout).
- `xr_config.unit_open_max` (appended; 0 = 64): store handles open at once (unit/ keeps an LRU); `unit_max_files`
  now only bounds the units known in a run.
- Counters appended to `xr_stats`: `reloc_blocks` (translations for relocatable units), `unit_reloc_loads` (blocks
  loaded from a record made at another base), `unit_relocs` (relocations applied), `unit_reopens`,
  `unit_handle_closes` (the handle budget at work).

## Speed round 2 (2026-12-01)

Plan `docs/hosted-eka2/arm64/perf-roadmap.md` 1-5, emitter side `a64/README.md` "Speed round 2", progress
`docs/hosted-eka2/arm64/speed2-progress.md`.

- **Guest-base addressing**: `xr_config.guest_base` (appended; 0 = off, exactly as before; must be 4 GB aligned, else
  `XR_BAD_CONFIG`). Nonzero: the emitter option `XB_OPT_GBASE` (part of every block's options and the unit tag),
  `xr_thread.guest_base` filled by `xr_thread_init` (`XR_OFF_GUEST_BASE`, `XR_THREAD_SIZE` + 8). `xr_signal` takes a fault
  address in [guest_base, guest_base + 4 GB + 64 KB) as the guest address of its low 32 bits (write faults on watched
  pages, the first missing byte of a crossing access). The block header's emitter options are 16 bits now (`ncopy` is
  derived: a self-checking block's copy is its whole guest range). What the nucleus sets: `.guest_base =
  nu_table.guest_base` (the field is appended after `unit_build_id`: positional initialisers need one more 0); the view
  must be mapped for every user mapping with the same protection (91f14cdf does it) and keep at least one unmapped page
  above guest_base + 4 GB.
- **Lazy metadata, `XR_OPT_LAZY` 0x200** (in `XR_OPT_P3B`): the code region keeps no fault table. Link refs are kept
  unless `XR_OPT_LAZYLINKS` 0x1000 (not in `XR_OPT_P3B`, turns LAZY on) also drops them (see "Lazy links split" below).
  - *Fault tables on demand*: translation is deterministic, so a host fault in translated code (`xr_signal`: a guest
    data abort, a write to a watched page) emits the faulting block again into a scratch buffer (`EMIT_WINDOW`, machine
    memory) with the same guest bytes, options (`eopts`), lift limits (instruction bytes `ilen2`, one instruction for a
    one-shot block), literal window (`litlen`) and addresses (`xb_out.code_va` = the block's own: region trampoline reach,
    jump table) and takes the entry at the faulting offset (`meta_rebuilds`). The guest bytes: blocks from pages the guest
    may write (watched, volatile, one-shot) keep a copy after the header (`BF_COPY`, as the self-check copy); code-ro
    blocks read memory and check it against a 32-bit hash of [pc, gend) in the header (only an invalidation changes
    code-ro bytes). The re-emitted code must have the block's size. No exact entry (`meta_misses`: an invalidated
    code-ro block still running whose bytes changed): the fault is reported at the block's first instruction, never as
    a retry [doubt].
  - *Links found by reading the sites* (`XR_OPT_LAZYLINKS` only): a dropped block's own linked sites are reset at once (`site_target` says where
    a site points); the links *into* it are found by one scan of its region's sites (`flush_unlinks`, `unlink_scans`),
    batched (up to 4096 drops, a hash set of their code addresses) and always done before the lock is given back by whatever dropped (invalidate, write
    faults in and out of translated code, self-check failures). Region retire resets every linked site the same way.
  - Header (still 40 bytes): `ilen2`, `litlen` and the hash took the places of npages and region (derived: page of the
    last byte, region by address) and, with `XR_OPT_LAZYLINKS`, of the incoming-ref list; with refs kept the hash is a
    4-byte word right after the header (`BF_HASHW`), before the (empty) fault table. Units: records carry no fault table and a `meta` word
    (ilen2 | litlen << 16; unit format version 2); the unit's options word has bit 31 for lazy runs.
  - Region metadata on the 808 workload: 10.02 -> 6.11 bytes per guest byte (header 40 per block + 8 per site). Counters
    appended to `xr_stats`: `meta_rebuilds`, `meta_misses`, `unlink_scans`, `unlink_sites_visited`.
  - *Lazy links split* (2026-12-02, after a Pixel profile of apps opening and closing: 12% of the CPU in translated
    code, ~26% in the scans: `xb_a64_site_target` 10.4%, `flush_unlinks` 7.4%, `page_block` 4.3%, `site_now` 4.0%; 71k
    drops and 118k invalidations over a 780k-block region). Every scan reads every site of the region, so a drop cost
    O(region). `XR_OPT_LAZY` alone now keeps the refs (in and out lists, as without LAZY): a drop reads its own sites
    and the refs into it, nothing else. Region bytes per guest byte on the 808 workload (`tests/xlat_a64_size_test.py`,
    every switch, traces' leaders): tables kept 17.72, `XR_OPT_LAZY` 16.88, `XR_OPT_LAZY|XR_OPT_LAZYLINKS` 13.59. Sites
    and refs read per drop (`test_regression_drop_cost_independent_of_region`: 4 chained blocks invalidated 200 times
    beside 500 / 4000 unrelated chained blocks): refs 2.0 / 2.0, scan 127 / 1002. Refs are runtime-only: the unit
    format did not change.
- **Shadow return stack, `XR_OPT_RSTACK` 0x400** (in `XR_OPT_P3B`, turns EPOCH on; emitter `XB_OPT_RSTACK`, a64/README.md):
  the runtime only fills `xr_thread.rs_ovf` (the overflow stub) and writes the region's push routine with the link
  trampoline (`RSTUB_BYTES` 48). `xb_a64_run` sets the stack up below its frame (up to ~4 KB of the host thread's stack:
  the nucleus's thread stacks must allow it, [inferred] they are much larger). Nothing to do at drops or retires: see the
  a64 README for why stale entries are harmless.

## Speed round 3 (2026-12-02)

Progress `docs/hosted-eka2/arm64/speed3-progress.md`; emitter side a64/README.md "Speed round 3".

- **Exec fast path, `XR_OPT_SVCFAST` 0x2000** (in `XR_OPT_P3B`, turns EPOCH on; emitter `XB_OPT_SVC_FAST`): after exec
  the thread goes on in translated code (the svc's constant exit, chained) unless exec moved ctx->r[15] / cpsr.T, set
  `XG_CTX_DIRTY`, a stop is requested, or a region was retired while the thread was offline (the stub compares the
  machine epoch through `xr_thread.mepoch` with the thread's own after a full fence). The lifetime rule is unchanged: a
  thread in exec is offline and holds no code; it comes back online at its old epoch only if that epoch is still the
  machine's, i.e. the region it returns into was never retired. The runtime fills `xr_thread.svc_fast` and `mepoch`
  (`XR_THREAD_SIZE` 848), clears `XG_CTX_DIRTY` at each dispatcher pass and folds the per-thread count
  (`xr_thread.svc_fasts`) into `xr_stats.svc_fasts` (appended) after each return from translated code.
- What the kernel must do: nothing for correctness (every register is reloaded from the context; a diversion moves
  r15). `XG_CTX_DIRTY` is an optional way to force a dispatcher pass after an exec (e.g. a debugger's SetContext that
  keeps r15).

- **Traces across calls, `XR_OPT_CTRACE` 0x4000** (in `XR_OPT_P3B`; emitter `XB_OPT_CTRACE`, lifter `XI_LIFT_CALLS`): a
  block may hold a second guest range, the inlined callee (one per block, one guest page, at most 256 bytes):
  - *Fetch* (`fetch_callee`, the lifter's `xi_fetch`): a readable, not volatile page; when the block's module has a
    unit (`fill`), inside that module (`id_base`/`id_size`), so the unit's records stay in one module; one-shot blocks
    none. Emitting a block again (lazy metadata) gives exactly the callee it had (`FX_GIVEN`: its copy, or memory
    checked against the hash of both ranges), none when it had none.
  - *Header*: flag `BF_CALLEE`, a 12-byte `xr_callee` after the header {key = pc | T, len, the page-chain link}, before
    the hash word; fault entries of callee instructions have `FK_CALLEE` (0x80) in `kind` (pc = the callee's pc +
    pc_off, state the callee's); copies (self-check, `BF_COPY`) hold the main range's bytes then the callee's; the
    guest-byte hash covers both (`ghash2`).
  - *Pages*: the callee's page is watched with the block's and is its page-chain slot 2 (`pslot`, `linked`, `pnx`);
    `page_block` matches the callee's range too, so a write fault, an invalidation (`xr_invalidate` of the callee's
    bytes only) or a volatile page drops every block that inlined that callee. A self-check compares both ranges
    (`bytes_same`).
  - *Units* (format 4, unit/README.md): stored when the callee is inside the module and on a code-ro page; loaded only
    when its bytes, page, alignment and module bounds check; relocated with the block (its key moves by the delta; the
    callee's addresses in the code are relocations like the rest).
  - Counter appended to `xr_stats`: `ctrace_blocks` (translations that inlined a callee). `st.guest_bytes` counts both
    ranges.
- **Branchless conditionals, `XR_OPT_CSEL` 0x8000** (not in `XR_OPT_P3B`; emitter `XB_OPT_CSEL`, a64/README.md "Speed
  round 3"): only the emitter option; counter `csel_insns` (appended) sums the emitter's `xb_out.ncsel`.
- **Inline-cache fill fix** (a64/README.md "Speed round 3"): an empty inline cache goes to the dispatcher once instead
  of the jump table, so every monomorphic site gets filled (`ic_fills` rises by the sites that stayed empty before).

## Refused blocks are lifted again smaller (2026-12-02)

Bug (Pixel, the 808 with `XR_OPT_P3B` 0x6eff): the phone stopped with `XR_ERROR` `XR_E_EMIT | XB_BAD << 8` ("translator
stopped: -4865") at a Thumb block of `SettingsUtility.dll` (offset 0x23d2: a big frame, a pc-relative load, sp-relative
stores, ending in a call). Cause in the emitter (a64/README.md "Full windows"): emitted at the end of a code region
(a window under 228 bytes) it returned XB_BAD instead of XB_FULL. Fixed there; and rt no longer stops the guest for a
block the back end cannot make: in `translate_block`, any refusal other than XB_FULL in a partial window (XB_FULL in a
whole 64 KB window, XB_BAD, XB_TOO_MANY_TEMPS, XB_UNSUPPORTED, XB_NO_WORK, metadata the region cannot hold) lifts the
block again smaller (`shrink_lift`): first without traces and inlined callees (`XI_LIFT_TRACE`/`XI_LIFT_CALLS` off; the
block's eopts lose `XB_OPT_TRACE`/`XB_OPT_CTRACE`), then half the instructions each time, down to one; only a
one-instruction refusal is the error (`XR_E_EMIT | status << 8`, `XR_E_BLOCK_TOO_BIG` for XB_FULL). Counter appended to
`xr_stats`: `emit_shrinks` (one per lift again). A shrunk block is an ordinary shorter block: its fault-table rebuild
(`XR_OPT_LAZY`) lifts its `ilen2` bytes with its own options and the lifter ends where it ended (it runs out of bytes);
units store it only with the unit's options (without traces they differ: not stored; a block only halved is stored as
the shorter block it is). Also fixed: literals are folded only
when the inlined callee's page is code-ro too (a block that keeps a copy of its bytes, `BF_COPY`/`BF_SELFCHECK`, may
not fold one; before, that case was an XB_BAD error). Tests: `tests/xlat_rt_test.py EmitFallback` (harness keys
`efail=N efst=S`: the back end refuses every block of more than N instructions; outputs, exact faults and lazy rebuilds
equal the reference), `tests/xlat_a64_emit_test.py FullWindows`. [inferred] halving is enough: a refusal of a short
block in a whole window has never been seen (`tools/xlat/emit_scan.py`: 0 refusals over 328,285 blocks of 16 modules).

## Longest stalls (2026-12-02)

The Pixel showed one translation of 406 ms (`translate max 405717 us`) and nothing said where it came from. rt now keeps
the longest time of each place that can stall a guest thread, in host counter ticks (`xr_stats`, appended):
`translate_max_ticks` (lifting + emitting one block), `flush_max_ticks` (`make_room`: retiring the active region and
picking the next; the plain configuration's `flush_all` is not timed, the phone runs with epochs),
`unit_open_max_ticks` (`xu_unit` in `fill()`: first use of a module's unit, its file opened and mapped) and
`unit_load_max_ticks` (one lookup miss served from a unit: `xu_find` + `place`). The kernel prints them as
"XLAT: longest stalls: translation N us, cache flush N us, unit first use N us, store lookup N us".
[verified] 2026-12-02 (Pixel): the cache flush, 398 ms (translation max 398.6 ms = the flush inside it). It undid every
link of the retired region, one code patch + `dc cvau`/`ic ivau`/`dsb`/`isb` per site (~590k). Fixed: a retire only
marks the region's blocks dead and asks each thread that may be inside it to leave (`XR_STOP_LEAVE`, bit 1 of the stop
word; `XR_STOP_REQUEST` bit 0 is the kernel's): every backward exit, indirect exit and exec return tests the stop word,
and a chain without one is finite. The dispatcher clears the bit, never relinks into a retired region (site
generations), and a leave is not an XR_STOP. Counter `region_leaves` (the kernel's P3b line). Regression
`tests/xlat_rt_test.py test_regression_retire_asks_threads_to_leave_instead_of_unlinking` (0 links undone over 40
retires with the phone's switches, poisoned reuse). The 808 in the VM with a 16 MB cache: 22 flushes, 25 leaves, home
screen. [doubt] what is left of a flush: `reset_maps` scans every guest page state (1M) and the whole hash table per
flush (~190 ms in the emulated VM; the Pixel number decides whether it needs a list of watched pages). [inferred] the translation max
also includes time the thread was descheduled (wall-clock ticks), so one large value on a busy phone may be a preemption.

## Numbers (2026-12-01)

`python3 tests/xlat_rt_test.py`: 18 tests, about 3 s (qemu-aarch64 on the PC). Machine 3.7 MB (4 KB pages, 2^16
buckets). The lifetime program: 1,600 two-instruction blocks through a 64 KB cache (700 before the code-size work): 2 flushes (one forced, one cache full),
2 allocations stepped over the pinned block, its code intact after. Volatile program (40 rewrites of one instruction):
4 write faults, then volatile, 15 self-check catches; without volatility 39 write faults, same results.

P3b, `XR_BENCH_REPORT=1 python3 tests/xlat_p3b_bench.py` (qemu-aarch64 on the PC, QEMU's insn plugin counting every
host instruction of the process; two iteration counts, differences per guest instruction executed):

| program | switches | passes / guest insn | host insns / guest insn |
|---|---|---|---|
| arm-calls (bl, bx lr, cond) | plain | 0.375 | 86.0 |
| | EPOCH | 0.375 | 98.8 |
| | EPOCH+LOCKFREE | 0.375 | 62.4 |
| | EPOCH+CHAIN | 0.125 | 34.8 |
| | EPOCH+IC | 0.250 | 67.8 |
| | all | 0.0000 | 3.8 |
| arm-helper-interwork (qadd, blx r, Thumb) | plain | 0.455 | 111.2 |
| | EPOCH+LOCKFREE | 0.455 | 82.6 |
| | EPOCH+CHAIN | 0.273 | 80.1 |
| | EPOCH+IC | 0.182 | 59.0 |
| | all | 0.0000 | 12.5 |
| thumb-808-shape (push/pop {pc}, a leaf called from two sites) | plain | 0.400 | 93.9 |
| | EPOCH+LOCKFREE | 0.400 | 68.7 |
| | EPOCH+CHAIN | 0.160 | 45.9 |
| | EPOCH+IC | 0.240 | 68.4 |
| | all | 0.0000 | 6.8 |

A dispatcher pass costs about 230 host instructions plain (exit stub spill, locked lookup, enter stub reload), 265 with
EPOCH alone (epoch announcement, link-site bookkeeping, the svc exit), 165 lock-free. With CHAIN + IC the loops above
never reach the dispatcher (the leaf's polymorphic return is served by the jump table).

## Open doubts

- [verified] XR_OPT_LAZYLINKS: a drop scans every site of its region for links into it (batched per lock hold); the
  Pixel showed drops are not rare (apps opening and closing: 26% of the CPU in the scans), hence the split: LAZY keeps
  the refs, LAZYLINKS is off by default.
- [inferred] a more compact ref form (refs only for sites that get linked, from a per-region pool with a free list, a
  4-byte ref index per site) would take most of the 3.3 bytes per guest byte back; the fraction of sites linked on
  the phone is unknown (count `links` against sites), so it was not built.
- [inferred] XR_OPT_LAZY: a fault costs one more translation (the rebuild); faults in translated code are guest crashes
  and write faults on watched pages, both rare.
- [verified] (closed by the review of 2026-12-02, was a [doubt]) XR_OPT_LAZY: a thread still inside an invalidated
  code-ro block whose bytes were rewritten could not get an exact fault (`meta_misses`). It was reported at the block's
  first instruction with registers from later on. See "Exact faults after invalidation".

- [inferred] speed round 2 (GBASE): translated code reaches guest memory only through the guest view; the runtime's own
  reads (snapshots, self-checks, unit loads) and the kernel's go through the low view. Both views share pages (the
  nucleus's memfd), so they see the same bytes; protection changes must reach both (`xl_host.protect` on the phone:
  `nu_protect`, 91f14cdf).

- [inferred] P3b lifetime: the region rule above needs every way into a region to start at the dispatcher; any new way
  (return-address prediction, P6; AOT units, P4) must keep its pointers inside one region or announce an epoch.
- [doubt] P3b: tested with one host thread running at a time (other threads run inside a signal handler, as the kernel's
  diversions do); the fences are written for SMP (QSBR: offline -> online with a full fence, epoch moves with release
  stores) but no test runs two host threads in translated code at once.
- [inferred] P3b: a thread parked between a lookup (dispatcher, inline cache, jump table) and entering the block may run
  a block dropped meanwhile: the same as having entered just before the drop (ARM asks for an IMB after code changes).
- [inferred] P3b: `XR_E_CACHE_HELD` needs `code_regions` threads parked in distinct regions, i.e. that many full-cache
  retires while the oldest stays parked; RSS grows to at most `code_regions` x `code_cache_size`. [doubt] how the
  808's boot behaves: count `retires`, `region_maps`, `cache_held` on the Pixel.
- [doubt] P3b: a retire resets every site of the region one by one, each with its own I-cache maintenance (a 64 MB region
  holds a few hundred thousand sites): rare, but measure on the Pixel.
- [inferred] P3b: a link site is dropped (not linked) when a region was retired since its code was entered; the next run
  of that exit links it.
- [inferred] P3b: the jump table is written only under the lock (translation, link fills); a block found by a lock-free
  hit is not added to it.
- [inferred] lifetime (plain configuration): a thread runs translated code only inside its `cur_block`, so "no thread's
  cur_block is it" is exactly "every thread passed the dispatcher since the drop".
- [doubt] plain configuration only: an exec call that changes ctx->r[15] or cpsr.T (an exception handler entered by the
  kernel during the call, a SetContext of the current thread) is lost: the lifter's block continues with a constant exit
  to the instruction after the svc. With `XR_OPT_EPOCH` the svc exit continues at ctx->r[15] | cpsr.T (honoured).
- [doubt] the machine lock and the kernel's scheduler: one nanothread runs at a time, so a thread parked (preempted,
  diverted) while it holds the lock deadlocks the next thread that enters the runtime. The nucleus's `xl_host.lock` must
  keep its holder from being parked (or the kernel defers preemption while `XR_TF_IN_RT` is set: that flag has a
  window around lock/unlock, so the lock itself is the safer place).
- [inferred] a write followed in the same block by the instruction it modifies runs the new instruction (the write
  faults, the block is dropped, the rest is translated afresh). The ARM1176 would likely run the prefetched old one;
  ARM requires an IMB there, so neither is guaranteed. On a volatile page (no fault) the old one runs.
- [inferred] the volatile self-check is done by the dispatcher in C, not as a block prologue: exact because a volatile
  block is entered only through the dispatcher (P3b never links, caches or tables one; plan 5.7 point 5).
- [inferred] a page stops being volatile only at a full flush (which resets every page); no decay counter yet.
- [inferred] a block whose guest bytes changed four times during its translation is run as a one-shot block.
- [inferred] a misaligned ARM pc is `XG_EXC_ALIGN` (as the JIT harness's SIGBUS); a first instruction cut by an
  unreadable page (`XI_NEED_MORE`) is a prefetch abort at that page's first byte.
- [inferred] a signal without a fault address releases every watched page the access touches; the stale-retry rule
  (a page released earlier) needs the address, so that a read crossing into an unmapped page is never retried.
- [doubt] other cores: after a flush reuses cache memory, `ic ivau` + `dsb ish` reach every core's I-cache, but a core
  that still has the old instructions in its pipeline needs a context synchronization event; a thread reaches new code
  only through the dispatcher after a futex lock (a syscall return), which is one [inferred]. `xb_a64_run` has no `isb`.
- [inferred] plain configuration: the dispatcher takes the lock on every pass (lookup); `XR_OPT_LOCKFREE` removes it
  from hits.
- [doubt] `XR_TF_IN_RT` is set just after the lock is taken: a diversion in that window that calls the runtime would
  take the lock again. The nucleus's lock (the kernel's lock count) refuses diversions while held, so the phone is safe
  [inferred]; the test harness checks its mutex with a trylock in its timer handler.
- [inferred] code size: block ids and region offsets assume at most 8 regions below 4 GB each (checked at init).
- [inferred] dropped blocks keep their cache memory until the next full flush (bump allocation; QEMU's user mode does
  the same).
- [inferred] rt includes the a64 header directly (there is no generic back-end header yet); the x64 back end will need
  `xb_backend` in a header of its own. P4: rt includes `unit/xu.h` (backend -> unit -> rt).
- [inferred] P4: a loaded block is the same block as a translated one once registered; the only difference is
  `BF_LOADED` (inspection). Page protection, write faults, invalidation, links, inline caches and epochs treat it alike
  (tests/xlat_unit_test.py runs the fault, stop, IMB, unload/reload, collision, cache-full and parked-thread programs
  from loaded blocks).
- [inferred] P4: a loaded block's guest bytes are counted in `guest_bytes`, its code not in `host_bytes` (that counts
  emitted code); `unit_load_bytes` counts loaded code.
- [inferred] guest pages with mixed rights inside one host page (16/64 KB granules): the page is watched when any 4 KB
  guest page of it is writable; `protect(.., 1)` asks the memory model for each part.

## Protection failures (review 2026-12-02)

- `watch()` checks `protect()`: a page that cannot be made read-only turns volatile (never watched, its blocks check
  their bytes on entry) and gets write access back. Before, it was marked watched anyway: the guest's write did not
  fault and the old translation ran (regression `test_regression_failed_protect_makes_page_volatile_not_watched`: the
  old runtime printed 1, 2 instead of 1, 6).
- A release (write fault) whose restore fails is no retry: the guest gets the data abort at its store (was a retry that
  faulted again, `test_regression_failed_restore_faults_instead_of_retrying`). A flush or invalidation whose restore
  fails keeps the page watched with no blocks, so its next write fault releases it again.
- The nucleus's `h_protect` is all or nothing over both views: a failure in the low view, the mirror or a later page puts
  every page done so far back (it left one view changed and not the other).
- Counter `protect_failures` (the kernel's "code changes" line). Harness keys `pfail=N`, `rfail=N` (the Nth and later
  protect / restore fail), `mfail=1` (only the low view changed: the mirror failed).

## Flush cost (review 2026-12-02)

`reset_maps` visits only pages `watch()` ever moved out of plain since the last reset (`ptouch`, a bit per page: 128 KB
for 1M pages), not all 1M page states per flush (the ~190 ms of a flush in the emulated VM). Watched runs still get one
`protect` call each.

Measured on the Pixel (808, 128 MB cache, first flush after ~2 minutes; "XLAT: longest flush" gives the parts):
[verified] 168 ms before, 70 ms after a retire stopped walking every hash chain (`reset_maps(m, 1)`: the blocks are
already dead from the region's list). Left: blocks 69 ms (the region's list, ~390k blocks marked dead), pages 0.2 ms
(3 protect calls), region pick 0.3 ms. [doubt] the remaining 69 ms could go if a block's death were read from its
region's state (retired) instead of a flag set on each block; every `BF_DEAD` check would need the region test.

## Exact faults after invalidation (review 2026-12-02, finding 4)

XR_OPT_LAZY rebuilds a block's fault table by emitting it again from its guest bytes. That works only while the bytes
are there: a copy (BF_COPY, BF_SELFCHECK: pages the guest may write) or memory that never changes. Now only the
immutable ROM (`XG_PAGE_ROM` from the kernel's page query: the XIP ROM range) rebuilds from memory. Every other
code-ro block (loaded code segments: their pages are replaced when a segment goes and another comes) keeps its fault
table (`BF_META`), translated or loaded. Their unit records carry it, and the unit tag has `XU_EOPTS_ROMLAZY`
(0x40000000), so units of the old rule are never opened. That also closes the asymmetry where a loaded block on a
watched page had neither table nor copy. The miss path (`meta_misses`) remains only for a ROM block whose bytes changed:
[inferred] unreachable on the phone. Cost: the loaded code's fault tables (8 bytes an entry). LAZY saved 0.84 MB of
17.72 over a boot, most of it from loaded code [inferred]. Tests: `test_stale_block_fault` (a rewritten code segment
now faults exactly; ROM rewritten is the counted miss, harness `rocode=2`), `test_region_holds_no_fault_tables_or_refs`,
xlat_unit_test `test_lazy_units_carry_no_fault_tables_and_fault_exactly`.


# a64: the arm64 back end (`xb_`, hosted-arm64 P3a)

Plan: `docs/hosted-eka2/arm64/plan.md` 5.3 (direct mapping), 5.5 (faults, stops), 5.8 (rules), 10 (P3a row). The
calling convention is `xb_a64_abi.h` + `xb_a64_stubs.S` (step 1, `docs/hosted-eka2/arm64/jit-abi.md`); this module emits
code against it. Step 2 (2026-12-01) is the **plain configuration**: short straight-line blocks, flags always computed,
every exit through the dispatcher, an access check before every access, a fault table for every host access. It stays
available for ever as the diagnostic mode.

| file | what |
|---|---|
| `xb_a64.h` | public header: `xb_a64_emit_block`, the fault table, `xb_backend` (plan 5.8 rule 3), signal-context reading |
| `xb_a64_abi.h`, `xb_a64_stubs.S` | the calling convention and its stubs (enter, exit, call) |
| `xb_a64_enc.h` | private: the instruction encoder, one function per form |
| `xb_a64_emit.c` | the emitter |
| `xb_a64_helpers.c` | the helper table (xi_helper id -> one signature over `helpers/`) |
| `xb_a64_ucontext.c` | step 3: Linux arm64 signal frame (ucontext) <-> `xb_hostctx`, fault address, esr record (freestanding) |
| `tests/xb_enc_test.c` | every encoder form with its assembly (checked against llvm-mc) |
| `tests/xj_harness.c` | evaluator vs JIT on the IR test's case records (static LP64, qemu-aarch64) |
| `tests/xj_regress.txt` | JIT mismatches once found and fixed |
| `tests/l_jitabi.c` | step 1: the calling convention's own test |

Includes (plan 5.8 graph, `tests/xlat_a64_emit_test.py` Build): `xi.h` (ir, with `xd.h`), `xh.h` (helpers),
`guest.h`, and the module's own headers. No host-CPU test outside this directory.

## Interface

`xb_a64_emit_block(block, out, work)`: `block` from `xi_lift_block` (verified again), `out` = the caller's code buffer
and fault table (explicit sizes), `work` = the caller's arena (`XB_A64_WORK_BYTES(maxtemps, maxops)`). Errors are
returns (`XB_FULL` for a full buffer or fault table, `XB_NO_WORK`, `XB_TOO_MANY_TEMPS`, `XB_BAD`), never a write past a
buffer (selftest: every buffer size from 0 to 256 bytes). The code is entered at offset 0 with the guest state loaded
(`xb_a64_run` or a dispatcher) and leaves through `xr_thread->dispatch` with w0 = `XB_EXIT_*`, w1 = target | Thumb.
`xb_a64_backend`: emit block; link stub and patch link (`XB_UNSUPPORTED`: chaining is P3b); find a fault entry;
read guest state from a host signal context; resume a host context as a fault exit; the pinned-register table.
Step 3 (the run time, `rt/README.md`) added: `run` (xb_a64_run), `flush_icache` (`xb_a64_flush_icache` in the stubs: dc
cvau / ic ivau by CTR_EL0 line, dsb ish, isb), `retry_resume` (a branch exit to the faulting instruction: the write-fault
retry of plan 5.7), the exit/call entries and the helper table for `xr_thread_init`, `code_align`, `fault_address`; and
the signal-frame converter. `xr_thread` (xb_a64_abi.h) gained the run time's words after the spill slots
(`XR_OFF_RT`: machine, cur_block, thread list links, rt_flags, retry_key, retries); emitted code never reads them.

## Design

**Temporaries.** IR temps are SSA; a prepass counts uses, last use, and marks temps live across a call (helper, exec,
vector op). Locations: a constant (no code; immediates where the form takes one), an alias of a pinned guest register
(a `GET rN` read in place unless rN is written or an svc runs while it is live), a register x0-x7 (linear, freed at
last use, never shared with a source of the same op), or a spill slot (`xr_thread.spill[64]`, through x28; temps live
across a call always go there). x8, x16, x17 (and free x0-x7) are per-op scratch. A value whose only use is `SET rN`
is computed straight into rN's host register when nothing between them can fault, branch, call or read rN
(`adds r0, r1, r2` = one `adds w9, w10, w11`).

**Flags.** NZCV values in the IR are temps; the host NZCV holds the committed guest NZCV at every *restore point*
(each memory access, call, exit, branch, label). The emitter tracks which temp the host flags hold: `ADDF/SUBF` are
`adds/subs` and their NZCV temp stays in the flags until something else needs them (`mrs` then); `SET NZCV` of that
temp costs nothing, of another value one `msr`; `ADCF/SBCF` take their carry from the flags when they hold the input;
a condition on the flags fuses with its branch (`b.cond`). Before an op changes the flags, the committed guest NZCV is
saved (`xr_thread.nzcv_save`) only if a restore point or `GET NZCV` comes before the next `SET NZCV`. Everything else
is flag-free (`LOGICF` builds N/Z with clz/lsr: 5-7 instructions; the access checks use `tbnz`/`cbnz`).

**Access check** (plan 3.4), cheapest flag-free sequence: the full 32-bit address in a w register (0-1 instruction:
`[rN]` uses rN itself, `add/sub` for an offset), then
`and w16, wA, wA, lsl #1; tbnz w16, #31, abort` (bits 31 and 30 set = 0xC0000000 and up): **2 instructions** per
access. An access that may be unaligned (no `XI_MEMF_ALIGN`, 2 bytes or more) tests its last byte instead (2026-12-03):
`add x16, xA, #size-1; lsr x16, x16, #30; add w16, w16, #1; tbnz w16, #2, abort` (64 bits: no wrap; 0xC0000000 and up
in the first or last byte), 4 instructions; its stub reports max(address, 0xC0000000), the first missing byte
(`EXC_DATA_EDGE`, the shared stub's data word bit 29). Alignment, as the evaluator (`XI_MEMF_ALIGN`, before the access): halfword `tbnz wA, #0` (1), word/doubleword
`and w16, wA, #3|7; cbnz` (2). The abort stubs are out of line after the block (store the address and
`XG_EXC_* | insn << 8` in xr_thread, w0 = `XB_EXIT_FAULT`, w1 = the instruction's address, dispatch).

**Fault table.** One `xb_fault_entry` per host load/store, in host order: host offset, guest pc, instruction index,
Thumb, the address register, the access kind, the action (`XB_REC_ABORT`). The contract of the plain configuration is
exactly the IR's (`xi_verify`): within an instruction no guest-state write comes before its last memory access, and
the emitter keeps that order (every pinned-register write is at or after the `SET`; coalesced writes never cross a
fault point; spill and reservation writes come after the access). So at any faulting access: every earlier instruction
is committed, the faulting one has written no guest state (stores of a multiple transfer that went before stay written,
as on the ARM1176), and the host registers *are* the guest state: a signal handler finds the entry
(`find_fault`), reads the state (`read_state`: pinned registers, host NZCV, v8-v23, the rest from the context) and
resumes at the dispatcher as a fault exit (`fault_resume`). The fault address is the access address; the caller
narrows it to the first unmapped byte for a crossing access of up to 4 bytes (the evaluator's rule) with its page query.

**Other ops.** ldrex: the load, then the context's reservation (valid, address, size); strex: compare valid/address/size
(no access, no check when they do not match, as the evaluator), check, store, result 0/1, clear. swp: load + store, two
entries. Helpers: x0-x2 by a parallel move, the aux word through `xr_thread.aux` (x3 = its address), the function from
the helper table, `blr` to `xb_a64_call`. svc: r15 = the address after it stored, `xg_k_exec(ctx, n)` through
`xr_thread.exec`. Exits: w1 = target | Thumb (interworking rules of `XI_EXIT_IND` as the evaluator), then
`ldr w0, [x28]; cbz w0, +8; mov w0, #STOP` and `ldr x16, [x28, #dispatch]; br x16`: 7 instructions for a constant exit.

## Numbers (2026-12-01)

Tests (`python3 tests/xlat_a64_emit_test.py`, about 12 s; JIT vs evaluator, exact):
- encoder: 436 forms vs llvm-mc, 0 differences; bitmask immediates: all 11,328 encodable patterns round-trip.
- census of the 808's reached encodings: default 20,254 cases (146 ops); `XT_PER_CLASS=1000 XT_STATES=4`: 363,460 cases,
  152 ops, 6,685 faults through the signal path, **0 mismatches**.
- enumerated decoder forms: 17,661 (default) / 70,644 (4 states), 0 mismatches.
- fault boundary (every multi-access lowering and single loads/stores aborting at each access): 1,562 cases, 1,432
  through the signal path, 0 mismatches; kernel boundary (0xC0000000 and up, wrap-around): 50 cases, 0 mismatches.
- blocks (the IR test's + svc in the middle, helpers across calls, a 14-register ldm that spills, conditional flag
  chains, register shifts by 0/31/32/33/64/255/256, short vectors): 480 cases, 0 mismatches.
- mismatches found and fixed: 1 (ldrex into its own base register: the result was coalesced into the address
  register before the reservation was recorded; 11 kept cases + `test_regression_ldrex_into_its_base_register`).
- capture replay (`capture.py replay`): both 808 kn_efile captures native = IR = JIT; `tests/xlat_capture_test.py`'s
  synthetic blocks through the JIT as well.

Expansion (`XJ_FULL=1 XJ_REPORT=1 ... Expansion`): over all 1,099,759 reached 808 encodings, one instruction per
block, the block's 7-instruction fall-through exit subtracted: **2.80 host instructions per guest instruction**
(distinct encodings, not weighted by execution). Common ops: ADD 1.6, SUB 1.4, CMP 1.5, BL 2.0, B 3.1, LDR 4.7,
STR 4.4, LDRB 4.3, MOV 5.5 (MOVS forms), TST 11.4 (flag-free LOGICF); LDM 26, VFP arithmetic ~26 (helper call).

## P3b: emitter switches (2026-12-01)

`xb_out.opts` (0 = plain): each switch changes only exits, and a block records its options (`xr_blockinfo.eopts`), so
code of two configurations is never mixed. `xb_out.sites` returns the patchable sites (`xb_exit_site`).

- **`XB_OPT_CHAIN`** (link sites): a constant exit is one inline `b` to an out-of-line stub (`adr x16, site; str x16,
  [x28, #link_site]; w1 = target; stop check; dispatch`). The runtime patches the `b` to the target block
  (`xb_a64_patch_link`: one aligned 4-byte store + `dc cvau`/`ic ivau`/`dsb ish`/`isb`) and back to the stub on unlink.
  Backward exits (target <= the exiting instruction's address) test the stop word first (`ldr w16; cbnz` to the stub):
  every cycle of links has such an edge, so a chained loop still stops (plan 5.5). Cost: 1 instruction for a forward
  exit, 3 for a backward one (plain: 7 + a dispatcher pass).
- **`XB_OPT_IC`** (inline caches): after the stop check, `ldr x17, slot; eor w16, w17, w1; cbnz w16, miss; adr x16,
  slot; add x16, x16, x17, asr #32; br x16` (flag-free; 8 instructions with the stop check). The slot is 8-aligned data
  in the block's out-of-line part; empty = key 0xffffffff with rel pointing at the miss path (so a "hit" on an empty
  slot is still safe). The miss path records the slot in `link_site`, computes the region's jump table into x2 (`adrp` +
  `add` from `xb_out.jtab`) and goes to `xb_a64_lookup` (jump table, no spill), then the dispatcher, which fills the slot.
- **`XB_OPT_SVC_EXIT`**: `svc` + its constant exit become `w1 = n; w2 = next | T; br xb_a64_svc_exit` (jit-abi.md).
- `xb_a64_emit_landing`: the 12-byte landing of a region (where empty jump-table entries point: a branch exit).
- P4: `xb_a64_relocate` (`xb_backend.relocate`): an inline cache's miss path is the only address-dependent code (adrp +
  add of the region's jump table, 12 bytes into the miss path); it rewrites that pair for a new jump table, or to the
  canonical `movz x2, #0; nop` a stored unit holds (jtab 0), and refuses (XB_BAD) a site whose code is neither.

Numbers (`XJ_OPTS=<hex> XJ_REPORT=1 python3 tests/xlat_a64_emit_test.py Expansion`, 21,720 sampled 808 encodings, one
instruction per block): body 7.35 host instructions per guest instruction plain, 7.37 with every switch (the body is
unchanged; the fall-through exit costs 1 instead of 7). The two 808 kn_efile captures (4 Thumb instructions, two
exits): 43 host instructions plain, 31 with every switch, same results (`XJ_OPTS=7 capture.py jit`). Differential
(`OptimisedDifferential`): census + blocks with every switch together and each alone, kept regressions: 0 mismatches.

## Code size (2026-12-01)

The Pixel showed host code at 26-35x the guest bytes and a 128 MB code cache overflowing (then flushing and
retranslating everything). What overflows is the **code region**: code plus the block metadata kept beside it, so the
headline is region bytes per guest byte. Progress log: `docs/hosted-eka2/arm64/codesize-progress.md`.

**Measurement** (`XJ_REPORT=1 [XJ_OPTS=hex] python3 tests/xlat_a64_size_test.py`): `xb_out.stats` (`xb_size_stats`)
counts emitted instructions by category (`xb_size_cat`); the harness's `--blocks` mode lifts and emits real code block
by block as the runtime does (64 instructions at most) and adds each block's metadata as `rt/xr_rt.c` `block_total`
lays it out. Workloads: **808**: 186,449 blocks of 15 user-side ROM modules (euser, avkon, eikcore, cone, ws32, bafl,
efsrv, estor, gdi, fbscli, eikcoctl, aknskins, apgrfx, charconv, etext; leaders from `insn_census.py`'s recursive
descent: roots, branch and call targets, the instruction after a block end), 1,573,158 guest bytes, 651,150 guest
instructions, 3.5 per block (the Pixel's "1.5 MB distinct guest code"); the two kn_efile captures; a synthetic
808-shaped Thumb mix. The older `Expansion` test counts body instructions only (no stubs): it understated the size.

Before (the P3b switches, opts 7) and after (every switch, opts 0x7f), 808 workload:

| category | before: host insn / guest insn | after | what changed |
|---|---|---|---|
| op (ALU, moves, SET of pinned registers) | 2.63 | 2.07 | LOGICF into the host flags (FLAGS) |
| address computation | 0.42 | 0.19 | `[base, #off]` for group members, literal folding |
| kernel check | 0.98 | 0.72 | shared group checks, none for constant addresses (CHECKS) |
| alignment check | 0.50 | 0.13 | once per instruction and base (COMPACT) |
| access | 0.49 | 0.46 | literals folded |
| flags save/restore | 0.23 | 0.23 | |
| spill, call | 0.05 | 0.03 | |
| inline exits | 1.09 | 1.09 | forward exits now one `bl` (was `b` + a 9-word stub); IC stop check merged |
| out of line: fault stubs | 5.85 | 0.84 | shared stubs, then one 3-word recheck per instruction |
| out of line: link stubs | 2.63 | 0.12 | region trampoline; only backward exits keep a 1-word stub |
| out of line: inline caches | 0.73 | 0.24 | shared miss stub, no stop stub |
| padding | 0.03 | 0.03 | |
| **code, host insn / guest insn** | **15.63** | **6.16** | |
| **code, bytes / guest byte** | **25.87** | **10.20** | |
| metadata, bytes / guest byte | 28.23 | 10.04 | header 136 -> 40, fault entry 16 -> 8, site 16 -> 8, ref 32 -> 16, 8-byte alignment |
| **region, bytes / guest byte** | **54.11** | **20.24** | 2.7x smaller |

kn_efile captures: code 56.5 -> 11.0, region 96.0 -> 26.0 bytes per guest byte; synthetic Thumb: 44.3 -> 13.7 and
75.8 -> 25.6. Executed host instructions per guest instruction (`tests/xlat_p3b_bench.py`, all switches): arm-calls
3.78 -> 3.52, arm-helper-interwork 12.47 -> 12.29, thumb-808-shape 6.80 -> 6.16 (never more).

Each step (808 code / region bytes per guest byte): COMPACT 25.87 -> 14.92 / 43.0; FLAGS -> 13.89 / 42.0; LITERAL
-> 13.58 / 41.5; CHECKS -> 12.90 / 40.8; group members `[base, #off]` + 72-byte header -> 12.58 / 33.3; inline exits
-> 11.79 / 32.2; failed checks as rechecks -> 10.99 / 31.5; exits without their target word, merged IC stop check ->
10.20 / 30.5; compact fault entries, sites, refs -> 24.2; 40-byte header (32-bit block ids) -> 21.0; 8-byte block
alignment -> 20.2.

**Switches** (`xb_out.opts`; the runtime's `XR_OPT_*` in parentheses; all in `XR_OPT_P3B`, so the nucleus's setting
picks them up; each works alone and is part of the unit key):

- `XB_OPT_COMPACT` 8 (`XR_OPT_COMPACT` 0x10): out-of-line parts shared. A failed check calls `xb_a64_fault_stub` with
  the details as data (`ldr x16|x17, [x28, #fault_stub]; blr; .word exc | insn << 8 | areg << 24; .word pc | T`; the
  stub saves x0-x26 to the spill slots and picks the address register), one stub per (instruction, kind, register);
  one alignment check per instruction and base (offsets that differ by a multiple of the size: the first faults
  first). Constant exits: with a region trampoline (`xb_out.rstub`, written by the runtime before a region's first
  block: `ldr x16, [x28, #link_inline]; br x16`) a forward exit is one inline `bl` (XB_SITE_EXIT_BL; linked: `b
  target`), a backward one keeps its stop check and `b stub` where the stub is the `bl` (XB_SITE_EXIT_BACK); the
  stub `xb_a64_link_inline` sets `link_site` = x30 - 4 and leaves with `XB_EXIT_LINK`: the dispatcher takes the
  target from that site's key. Without a trampoline: `ldr; blr xb_a64_link_stub; .word key`. Inline caches: the stop
  word is ORed into the key compare (a stop request is a miss) and `xb_a64_ic_miss` checks it; the miss path is `ldr;
  blr` (the slot is x30 - 16) and takes the jump table from `xr_thread.jtab` (set by the dispatcher: no `adrp`, no
  relocation).
- `XB_OPT_FLAGS` 16 (0x20): backward flag liveness (a `SET NZCV` nothing reads before the next one is dropped; flags
  stay exact at every access, call, exit, label: nearly nothing is dead in 3.5-instruction blocks) and LOGICF computed
  into the host flags when its only use is the next `SET NZCV`: `tst` (or a constant's known N/Z), `mrs`, C/V (or V
  and the shifter carry) from the old NZCV, `msr`: 5-6 instructions instead of 8.
- `XB_OPT_LITERAL` 32 (0x40): a load from a constant address inside `xb_out.lit` (the runtime passes the snapshot when
  every page of the block is code-ro) is its value; the block's guest end covers the literal (invalidation, page
  chain, unit bytes); `xr_stats.literal_blocks`.
- `XB_OPT_CHECKS` 64 (0x80): accesses through one base value with immediate offsets in a straight run (no label,
  branch, call, exit, exclusive) share one check at the first: the first bytes of the lowest and highest access, bits
  31 & 30 of `lo | hi` (flag-free; a straddle of 0x80000000 is a needless recheck); members then take `[base, #off]`
  (fault entry `addr_off`) unless they still need their alignment check. Constant addresses below 0xC0000000 need no
  check. Every failed check (group, single, alignment) leaves through the instruction's recheck stub (`ldr; blr
  xb_a64_recheck_stub; .word pc | T`, one per instruction) with `XB_EXIT_RECHECK`: the runtime runs that instruction
  once in a one-shot block without CHECKS (a check and fault stub per access), so faults are exact per instruction
  (`xr_stats.rechecks`). The fault table and the signal path are unchanged.

**Code version** (`xb_backend.code_version`, mixed into the unit tag by `unit/`): 1 before this work, 6 then (10 since
speed round 3); bumped
with every change of emitted code for existing options (`tests/xlat_unit_test.py`
`test_unit_of_previous_emitter_ignored`).

**Tests added**: `tests/xlat_a64_size_test.py` (the measurement; it fails if a workload stops emitting); the
differential with every switch alone and together, the full census at all switches, flag blocks; misaligned and
boundary multiples at every switch; the JIT harness now maps the page below 0xC0000000 as guest memory and a decoy at
0xC0000000 (a missing check is a mismatch, not a lucky SIGSEGV; every new path was mutation-checked); rt: literal
folding and reload, rechecks, `test_regression_indirect_loop_stops_with_merged_stop_check`; unit: a changed literal
rejects its record, units of the previous emitter ignored, forged miss paths of both forms.

**What would help next** (not done): superblocks/traces (blocks are 3.5 instructions: the 40-byte header, the exit
and its site + ref are per block; flag liveness needs longer blocks to find dead flags); `ldp` for adjacent loads of
one multiple (needs an 8-byte fault-address narrowing); refs allocated on link only; a 2-word recheck stub through
the region trampoline (needs relocating those `bl`s in units); loading popped registers straight into their pinned
registers (needs the owner: it changes the evaluator's "an aborted ldm writes nothing" contract).

## Speed round 2 (2026-12-01)

Plan: `docs/hosted-eka2/arm64/perf-roadmap.md` items 1-5; progress log `docs/hosted-eka2/arm64/speed2-progress.md`. Each
step is an emitter switch (part of the unit tag); code version 7 from step 1 on.

**1. Guest-base addressing, `XB_OPT_GBASE` 0x80** (the runtime sets it when `xr_config.guest_base` != 0). The nucleus maps
user memory a second time at a 4 GB-aligned *guest view* (`nu_table.guest_base`); the kernel range [0xC0000000, 4 GB) is
not in the view, so an access there faults in the MMU. x8 (`XB_REG_GBASE`) holds the view's base while translated code
runs (`xr_thread.guest_base`; `xb_a64_run` loads it, `xb_a64_call` reloads it after every call; it is no scratch register
under GBASE). Emitted accesses:
- **form A** (every access): the 32-bit guest address in a w register as before (0-1 instruction), the access
  `ldr|str wT, [x8, wA, uxtw]`. No kernel-boundary check, no group check, no recheck for the boundary. A fault (guest
  data abort, a write to a watched page) arrives as a host signal at the access's fault entry, as in the plain
  configuration; `xr_signal` takes the low 32 bits of a fault address in the view as the guest address.
- **form B** (with `XB_OPT_CHECKS`): the members of an access group (one base temp, immediate offsets: ldm/stm, push/pop,
  ldrd/strd, VFP multiples) share a host base `add xH, x8, w(base + lo), uxtw` in a free x0-x7 for the group's ops and
  are `[xH, #off - lo]` (the fault entry: xH + addr_off, low 32 bits = the guest address). Offsets from xH are >= 0; the
  members are in increasing address order, so a group whose guest addresses wrap past 4 GB faults at an earlier member in
  the view's kernel range; the unmapped bytes above the view (the nucleus's 8 GB reservation keeps at least one page
  there [inferred]) are a second line. A misaligned member is a recheck (the instruction runs again, one check per access).
- Alignment checks stay (`XI_MEMF_ALIGN`, before the access, as the evaluator): one `tbnz` per low address bit (no
  scratch register: x8 is taken, and an ldm whose temporaries fill x0-x7 must still emit).
- ldrex/strex: the reservation keeps the guest address; the accesses go through the view.

Numbers (808 workload, `tests/xlat_a64_size_test.py`; bench `tests/xlat_p3b_bench.py`): code 10.20 -> 8.24 (form A) ->
8.06 bytes per guest byte (form B); region 20.24 -> 18.08; check 0.72 -> 0 host insns per guest insn, out-of-line fault
stubs 0.84 -> 0.20; executed (thumb-808-shape) 6.24 -> 5.64, arm-calls and arm-helper-interwork unchanged (no accesses on
their hot paths). Tests: the differential (census, blocks, enumerated) with GBASE alone and with every switch, fault
boundary (abort at each access of every multiple lowering) and kernel boundary through the MMU, misaligned multiples; the
JIT harness maps every guest region from a memfd twice (low and view) with the decoy at 0xC0000000 only in the low view;
`l_jitabi` checks x8 at entry and after a call; rt `test_guest_view_faults_exact` (+ every rt program with `XR_GBASE=1`).

**2. Lazy metadata** (runtime switch `XR_OPT_LAZY`, rt/README.md): the back end gained `xb_out.code_va` (the address the
code will run at, for every pc-relative decision: the region trampoline's reach, the jump table's adrp; the runtime
emits a block again elsewhere with its own address to rebuild its fault table) and `xb_backend.site_target` (where a site
points now: a `b` that is not to its stub, an inline cache's slot that is not empty; 0 = unlinked). Emitted code is
unchanged.

**3. Shadow return stack, `XB_OPT_RSTACK` 0x100** (runtime `XR_OPT_RSTACK` 0x400, in `XR_OPT_P3B`; turns EPOCH on). A
pure predictor on the host stack below `xb_a64_run`'s frame: entries {return key (guest pc | Thumb), host address of the
call's *landing*}, 16 bytes, 63 of them in [rs_base - 1008, rs_base] (rs_base 2 KB-aligned + 1008, a sentinel entry with
key ~0 at rs_base; `xr_thread.rs_base`). Every exit restores the host sp, so the stack is empty at each dispatcher pass and
its host addresses never outlive the thread's epoch.
- *Call* (an exit of kind CALL whose instruction set lr to the constant return key, so x15 = the key): with a region
  trampoline one `bl` to the region's push routine (`xb_a64_emit_region_stubs` + 8: `add x17, x30, #4; stp x15, x17,
  [sp, #-16]!; mov x16, sp; tbnz x16, #10, ovf; ret`; ovf: sp := rs_base, push again), then the call's exit (one word),
  then the landing: an exit to the return key (an `XB_SITE_EXIT_BL` site whose stub_off names the push's `bl`, so a unit
  relocates both). A longer exit (backward call, indirect call) is placed after the landing (`b` over it). Without a
  trampoline the push is inline (`adr; stp; mov; tbz; ldr; blr xb_a64_rs_ovf`).
- *Return* (an indirect exit of kind RETURN: `bx lr`, `pop {pc}`, `ldr/ldm pc`), w1 = target | T: `ldp x16, x17, [sp],
  #16; eor x16, x16, x1; cbnz x16, +8; br x17; sub sp, sp, #16`, then the inline cache as before. A hit goes to the
  landing of the very key it compared, so it is right whatever entry it is (out of step, a stale entry); a miss leaves
  the entry (the sentinel is never popped for good).
- No stop check on a hit [inferred]: calls and unchecked exits only go forward in guest addresses, a hit returns just
  after its call, and the stack is at most 63 deep: between two checked exits execution moves lexicographically forward
  and ends. Dropped code: a landing is only an exit, and a dropped block's exits are unlinked, so an entry pointing into
  a dropped block leads to the dispatcher; region reuse needs the thread to pass the dispatcher, which empties its stack.
- Numbers: executed (host insns per guest insn, qemu insn plugin) arm-calls 3.52 -> 3.89 (a monomorphic return: the
  inline cache always hit; +2 per call), arm-helper-interwork 12.38 -> 13.01, thumb-808-shape 5.64 -> 5.40,
  **thumb-poly-return (a leaf called from 8 sites: Symbian's getters and descriptor methods) 9.04 -> 5.12**. Code 8.06
  -> 9.12 bytes per guest byte (2 words per call + 5 per return), region 14.16 -> 15.69 (a landing site per call). An
  inline push (no routine) measured 3.64 / 12.56 / 5.08 / - with code 10.09: the routine was kept for the code size.

**4. Traces, `XB_OPT_TRACE` 0x200** (runtime `XR_OPT_TRACE` 0x800, in `XR_OPT_P3B`; the lifter's `XI_LIFT_TRACE`, ir/xi.h;
the emitter is unchanged, the bit keys the cache and selects the lifter option everywhere: `XB_LIFT_OPTIONS`). A
conditional exit (branch, call, return, svc) no longer ends a block: the not-taken path goes on in it. A forward branch at
most 256 bytes ahead is a branch to a label at its target (placed when the lifter reaches it; an unconditional one only
when the next instruction is also a target: if/else diamonds); targets not reached become exits at the block's end. Still
contiguous guest bytes [entry, end), so page tracking, invalidation, units and lazy rebuilds are unchanged; backward
branches stay side exits with their stop check. Numbers (808 workload with trace leaders: no leader after a conditional
branch, short forward targets only when something else targets them): blocks 3.5 -> 4.9 guest instructions (186,449 ->
137,682), code 9.12 -> 8.81 bytes per guest byte, metadata 6.57 -> 4.78, region 15.69 -> 13.59; executed: thumb-808
5.40 -> 5.36, the other benches unchanged (their blocks end at calls). Blocks stay short because calls end them; going on
after a call (the shadow stack's landing becoming the inline continuation) is the next step (README "Not done").
Tests: the JIT differential runs traces against the evaluator on *plain* blocks (the reference lifts without
XI_LIFT_TRACE), alone and with every switch; block cases for diamonds, a target past the block's end, more pending
targets than kept, conditional calls/returns/svc inside a trace, a backward side exit (mutation: a mislabelled target
fails); rt programs at 8ff/eff/fff with and without the view; units with traces; lazy rebuilds of traces.

## P4b: relocatable code, `XB_OPT_RELOC` 0x400 (2026-12-02)

For the units of RAM-loaded modules (rt sets it per block: `XU_RELOC_EOPTS`, unit/README.md "Relocatable units"); code
version 9. Every guest address derived from the block's own address is emitted in a **fixed form** and listed in
`xb_out.relocs` (`xb_reloc`: host offset, form, kind):
- `XB_RELOC_MOVW`: `movz wR, #lo16; movk wR, #hi16, lsl #16` (always both, whatever the value: the code's layout never
  depends on where the module is, so a block emitted again for lazy metadata at another base has the same size and
  fault offsets);
- `XB_RELOC_WORD`: a data word (a COMPACT link stub's target, a fault or recheck stub's instruction address).
Where they come from: `XI_CONST` ops the lifter marks `XI_CONST_GADDR` (imm64 bit 0 of a W32 constant: pc reads,
literal addresses, return addresses of bl/blx and the Thumb BL pair, `adr`, a lone BL prefix) and the emitter's own
uses of instruction addresses (exit targets, an svc's return pc, a call landing's key, fault/recheck addresses, link
stubs). A marked constant (`F_GADDR`) is never an immediate operand nor folded with another constant (`is_const` says
no; `is_const_any` for translation-time comparisons such as the shadow stack's call key); folding literals is off under
the option (a pool word is relocated by the guest's loader). Cost: one instruction more where `movimm` needed one and
the literal folds of RAM modules (ROM keeps them).
`xb_backend.reloc_apply(code, size, r, delta)` adds delta to the value (checks the form: a forged unit's offset at
another instruction is refused, XB_BAD); `xb_a64_reloc_value` reads it (tests).

## Speed round 3 (2026-12-02)

Progress log `docs/hosted-eka2/arm64/speed3-progress.md`; code version 10.

**1. Exec fast path, `XB_OPT_SVC_FAST` 0x800** (runtime `XR_OPT_SVCFAST` 0x2000, in `XR_OPT_P3B`; needs `XB_OPT_SVC_EXIT`).
On the Pixel every exec call (~47k/s, 21% of the dispatcher passes) left translated code through the dispatcher, because
the kernel may change the context during it. Now an svc is `w1 = n; w2 = next | T; ldr x16, [x28, #svc_fast]; blr x16`
and the constant exit to the next instruction follows (a link site, chained like any other). `xb_a64_svc_fast` spills
the guest state, writes r15 / T, goes offline (stlr `XR_EPOCH_OFFLINE`) and calls exec as `xb_a64_svc_exit` does; then
it returns into the block, the guest state reloaded (as `xb_a64_call`, FPCR and x8 included), only when
- ctx->r[15] | cpsr.T is still `w2` (no exception handler entered, no SetContext, no state flip),
- the context is not `XG_CTX_DIRTY` (a kernel's explicit request; the dispatcher clears it on its next pass),
- no stop is requested,
- and, after coming back online at the epoch it had before the call (plain store + `dmb ish`, as `ep_quiesce`), the
  machine epoch (`xr_thread.mepoch`) still equals it: no code region was retired while the thread was offline, so the
  block it returns into and every link it follows are in the region active then (rt/README.md "Lifetime"). A block
  dropped meanwhile is intact (memory is reused only per region) and its sites are reset, so its exit goes to the
  dispatcher.

Otherwise it goes offline again and leaves exactly as `xb_a64_svc_exit` (counted in `svc_exits`). The shadow return
stack survives a fast exec (the stub pushes its 32-byte frame below the entries and pops it). Every guest register is
reloaded from the context after exec: exec's results (r0, r1), anything a kernel path wrote, are honoured without a
flag. Cost: one word and one site per svc (808 workload: code 8.81 bytes per guest byte unchanged, region 16.88 ->
16.89). Executed (host insns per guest insn, `tests/xlat_p3b_bench.py`): thumb-svc-loop (an svc per 4 guest insns) 87.50
-> 52.13, thumb-808-svc (the 808 shape + one svc per 26) 18.04 -> 12.46; the programs without svc unchanged; passes from
svc calls 0. Tests: the JIT differential with SVC_FAST alone and with every switch, with the epoch moved on every other
exec call (`XJ_EPOCH_BUMP`: both paths against the evaluator); rt `SvcFast` (diversions ARM/Thumb, a state flip with r15
kept, XG_CTX_DIRTY, an svc that invalidates its own page, a flush inside exec, the lifetime program with a poisoned
reused region); each check of the stub mutation-checked.

**2. Traces across calls, `XB_OPT_CTRACE` 0x1000** (runtime `XR_OPT_CTRACE` 0x4000, in `XR_OPT_P3B`; the lifter's
`XI_LIFT_CALLS`, ir/README.md; the emitter is unchanged: the bit keys the cache and selects the lifter option through
`XB_LIFT_OPTIONS`; code version 11). An unconditional direct call's callee is lifted into the calling block when it
returns within 12 instructions; its return is a compare of the target with the return address (a hit goes on inline,
a miss is the return's indirect exit as before: shadow stack, inline cache). No push or pop of the shadow stack for an
inlined call. Numbers (host insns per guest insn, `tests/xlat_p3b_bench.py`, after the inline-cache fix below):
arm-calls 3.89 -> 2.77, arm-helper-interwork 13.01 -> 12.19, thumb-808-shape 5.36 -> 4.64, thumb-poly-return 5.12 ->
3.73, thumb-808-svc 12.46 -> 11.77; the svc loop unchanged (its callee is an svc: not inlined). 808 workload (static,
trace leaders): 35% of the blocks inline a callee, 4.95 -> 7.16 guest instructions per block; host code +2% and region
-13% when the leaders that are inlined calls' continuations are left out [inferred: reached inline at run time] (+60%
code with them: an upper bound). Without the 12-instruction bound (every callee up to the end of its fetched bytes)
blocks reached 9.3 instructions but host code doubled. Tests: the JIT differential with CTRACE alone, with traces, with
every switch, without the view, and 14 block cases (ARM/Thumb callees, blx both ways, a moved lr, faults, loops,
svc, nested calls, conditional returns, `mov pc, lr`, a callee before the caller); mutations (no compare, the caller's
state not restored) fail them.

**Inline-cache fill (bug, 2026-12-02)**: `xb_a64_ic_miss` (`XB_OPT_COMPACT`) sent every miss to the jump table; a jump
table hit never reaches the dispatcher, so a cache first reached after its target was translated stayed empty for ever
(a second call site of a function, a call site duplicated by traces) and paid the miss stub + table on each execution.
An empty slot now goes to the dispatcher (which fills it, once); a filled one (polymorphic) to the table. Found because
call traces made arm-helper-interwork slower (13.01 -> 13.83) before the fix. Regression test `tests/xlat_rt_test.py
InlineCaches`. The non-COMPACT inline miss path keeps the old behaviour [doubt: it is not used on the phone]. Cost: 3
instructions per miss of a filled (polymorphic) cache: without the shadow stack, where returns use the inline cache,
thumb-poly-return 9.04 -> 9.85 and thumb-808-shape 6.24 -> 6.36 ("all (no view)", 0xff); with it (the phone's
switches) unchanged.

**3. Branchless conditionals, `XB_OPT_CSEL` 0x2000** (runtime `XR_OPT_CSEL` 0x8000, **not** in `XR_OPT_P3B`; code version
12). A skip whose condition is fused from the guest flags (CONDTEST; BRANCH_IFNOT L, a conditional instruction, or
BRANCH_IF L, a trace's short forward branch) around at most 6 pure ops ending in one SET rN (r0-r14; a dead SET NZCV
allowed) and its label is emitted without the branch: the value goes into a temp (the coalescing into rN is turned
off for it), the guest flags are restored if a body op computed flags, and `csel wN, wT, wN, cond` (cond = when the body
runs) writes rN. Executed host instructions are the same on the PC (arm-cond, 4 conditional instructions per 9: 2.35
both ways: the old form was b.cond + op + mov into the pinned register, the new op + csel), so the gain can only be
branch prediction on the phone's cores; the insn plugin cannot show it. 808 workload: 3,097 conversions in 985,801
guest instructions (Thumb-1 has no conditional execution and its skipped instructions mostly set live flags); code -0.02%.
Tests: the differential with CSEL alone, with traces, with every switch, without the view, ARM and Thumb trace
cases (mutations: the condition inverted for either form fail); rt and unit suites with `XR_OPTS=efff`. Counter
`xr_stats.csel_insns`. [doubt] worth turning on only if the Pixel shows fewer branch misses (perf stat
branch-misses with `XLAT_OPTS` = P3B | 0x8000).

## Full windows (2026-12-02)

`xb_a64_emit_block` returns XB_FULL whenever the code buffer filled, before any other status. Bug (Pixel, the 808's
`SettingsUtility.dll`, 0x6eff): once `put` stops writing, the write position stops moving, and the layout checks that
compare positions (`rs_landing`: the shadow-stack landing two words after its `bl`, the landing's site kind) failed as
XB_BAD; rt took that for a broken block and stopped the phone (a block ending in a call, emitted with less than about
228 bytes left in a region). A genuine XB_BAD still shows in a larger window. Tests: `tests/xlat_a64_emit_test.py
FullWindows` (a synthetic block of the same shape and the size test's synthetic mix emitted into every smaller window:
each must be XB_FULL; both fail without the fix). Harness `--blocks` checks: `XJ_SWEEP=n` (every smaller window, steps
of n words: `window_bad`), `XJ_CODE_SIZE`, `XJ_RTAVAIL` (lift from the bytes rt gives), `XJ_VERBOSE`. Scan of real code:
`python3 tools/xlat/emit_scan.py [--rofs N] [--module NAME] [--sweep 1]`.

## Atomic guest accesses (review 2026-12-02)

The scheduler parks a thread at any host instruction (a preemption is a signal) and runs another, so a guest atomic must
be one host atomic, not a sequence:
- `swp`/`swpb`: `ldaxr`/`stlxr` until the store-exclusive succeeds (was a load and a store: two threads could both read
  0 from a lock and both take it).
- `ldrex`: the load, then the reservation (address, size and the value read, `xg_context.excl_value` at 352).
- `strex`: the reservation checks as before, then a compare-and-store against `excl_value` (`ldaxr`, `sub` + `cbnz`
  (no flags: the guest's NZCV may be live), `stlxr` with the strex's result register as its status; `clrex` and 1 on a
  mismatch). Memory written by anyone since the ldrex fails the strex, wherever the writer's thread was parked. Was a
  check, then a plain store: a thread parked after the check (or anywhere after its ldrex: a preemption clears no
  reservation) stored over another thread's update.
- The evaluator has the same rule (strex compares memory with the value read), as qemu-arm has.
- [inferred] ABA: a strex succeeds when the word went A -> B -> A since the ldrex (as qemu-arm's). The ARM1176's monitor
  would fail it. Symbian's user-side atomics (`__e32_atomic_*`) are value-based, so they cannot tell the difference.
- A fault in the loop reruns the guest instruction from its start (nothing was stored). A write fault on a watched page
  is taken at the `stlxr`, and the one-shot rerun stores. The host's monitor is cleared by every signal return, so a
  parked thread's `stlxr` fails and loops.
- Test: `tests/xlat_a64_emit_test.py Preempt` (`xj_harness --preempt`) puts a `brk` at each host instruction of swp,
  swpb, ldrex/add/strex and ldrexd/add/strexd. Thread A stops there, thread B runs its whole atomic on the same word in
  the SIGTRAP handler, then A resumes. Only the two serial outcomes are accepted (the old lowering: 43 failures).

## Not done (P3b follow-ups)

Traces across nested calls and across svc (speed round 3 inlines one short callee per block; an exec stub `svc #n;
bx lr` ends the callee and is not inlined: the svc fast path could let a trace go on after an svc), flag liveness across blocks (XB_OPT_FLAGS is per block: "Code size"), inline VFP (all VFP arithmetic goes through the softfloat helpers), elision of access checks
(proved-in-range bases; XB_OPT_CHECKS shares them), a host-pc -> guest-pc map for non-faulting instructions (the sampling profiler), and
fault-table actions other than abort (retry on a write to a translated page: plan 5.7).

## Open doubts

- [inferred] P4b: every module-relative address in emitted code comes from the lifter's marked constants or from
  instruction addresses the emitter uses itself; values *computed* from them in guest registers are computed at run time
  from the moved constants. [doubt] an IR op the emitter folds at translation time from a marked constant would escape
  the list: none today (only `is_const` folds, and it refuses marked ones); a new folding must keep `F_GADDR` in mind.

- [inferred] traces: a branch target inside an instruction's bytes or never reached by the lifter stays an exit (correct,
  no label). [doubt] code duplicated where entries fall inside other traces (loop heads): measured statically with
  census leaders; the Pixel's `host_bytes` per `guest_bytes` is the check.
- [doubt] speed round 2: loading popped registers straight into their pinned registers (an aborted LDM would leave
  them changed) is not done: the ARMv6 ARM text on what an aborted LDM leaves in its list registers was not found
  (web search 2026-12-01: Cortex-M3 and ARM7TDMI manuals and a Linux commit only describe the base register being
  restored); the evaluator's contract (an aborted ldm writes no register) stays.

- [inferred] speed round 2, GBASE form B: a group's guest addresses never wrap past 4 GB unless its first member is in the
  kernel range (members in increasing order, span < 4 KB), so the bytes above the view are touched only after a fault
  that is already reported; the nucleus reserves at least one page there anyway (nucleus.c: 8 GB reserved, the 4 GB-
  aligned middle used). [doubt] a lower guard (base - 4 KB) is not guaranteed (an 8 GB reservation that happens to be 4 GB
  aligned has none): negative member offsets from xH would need it, so the group base is base + lo (one `add`/`sub` more
  for push and stmdb). Ask the main session to reserve >= 64 KB on both sides, then negative offsets can be used.
- [inferred] GBASE: a host fault address in the view is reported by its low 32 bits (the view is 4 GB aligned); a fault
  just above the view (a wrapped group) the same; one below it is not taken as an address (the access's pages are
  checked instead, as without an address).

- [doubt] code size: block entries are 8-aligned now (were 16): the effect on fetch on the A55/A75 is not measured
  (measure dispatcher-heavy and loop code on the Pixel).
- [inferred] code size: the 808 workload is static (census leaders, every reached block once); the phone's working set
  weights hot code. The ratios hold for distinct code; the Pixel's `host_bytes` / `guest_bytes` and `cache_full`
  counters are the check.
- [inferred] XB_OPT_CHECKS: a failed check costs a one-shot translation and two dispatcher passes; failed checks are
  guest crashes (kernel addresses, misaligned multiples), except a group straddling 0x80000000 (a needless recheck,
  [doubt] whether any 808 code does that hot: count `rechecks` on the Pixel).
- [inferred] XB_OPT_LITERAL folds only from code-ro pages; the guest cannot write them and the kernel's writes come with
  an invalidation (module load/unload, IMB). [doubt] a kernel write into a code-ro page without an invalidation would
  leave a stale folded literal (as it would leave stale translated instructions).
- [inferred] XB_EXIT_LINK: the dispatcher finds the exit's block by host address (`find_block`) under the lock; the
  thread still holds its region (no quiescent point in between), so a retired region's blocks are still there.

- [doubt] an unaligned store that crosses into an unmapped page: the evaluator (and qemu-aarch64) write nothing; on a
  real arm64 CPU part of it may be written (Arm ARM: CONSTRAINED UNPREDICTABLE). Check on the Pixel 3a; if it writes,
  crossing stores need a split or a pre-check.
- [verified] the kernel check tested the access's first byte only: an unaligned ldr at 0xbffffffe read two bytes
  above 0xC0000000 in the JIT harness (found by tools/xlat/fuzz/xfuzz.py 2026-12-03). Fixed: such accesses check their
  last byte (above; 808 code 10.20 -> 11.00 host bytes per guest byte without the guest view), group checks add 7 to
  the highest offset; test xlat_a64_emit_test.py
  `test_regression_unaligned_access_across_kernel_boundary_faults`. With `XB_OPT_GBASE` the MMU does it.
- [inferred] `SET FPSCR` does not update FPCR: correct while VFP arithmetic runs in the softfloat helpers (FPCR is
  reloaded after every call anyway); inline FP (P3b) must set FPCR at `vmsr`.
- [inferred] cpsr.T in the context equals the block's state at entry (the dispatcher's job): an svc stores r15 only.
- [inferred] fault exits skip the stop check (the thread enters the kernel at once); branch exits check it.
- [inferred] the exit kind (call, return, fall-through, syscall) is not passed to the dispatcher; chaining did not need
  it (sites carry the target); return prediction (plan 5.4, P6) will.
- [inferred] P3b: one-entry inline caches; a polymorphic site (a `bx lr` of a leaf called from many places) misses its
  slot and is served by the region's jump table (4,096 direct-mapped entries) without a dispatcher pass; a site whose
  targets collide in the table goes to the dispatcher each time. Two-entry caches if the Pixel's counters show it.
- [inferred] P3b: a patched `b` is seen by other cores as the old or the new branch (Arm ARM: B is in the set of
  instructions that may be modified while another PE executes them), and `ic ivau` + `dsb ish` reach every core's
  I-cache; only the patching core runs `isb`. A thread parked by a signal resumes through an exception return (a context
  synchronization event).
- [inferred] P3b: XB_OPT_SVC_EXIT requires the lifter's shape (an svc is followed by its constant exit); anything else
  is XB_BAD.
- [inferred] 64 spill slots are enough: blocks needing more give `XB_TOO_MANY_TEMPS` (never seen; the worst case is a
  14-register ldm, 6 slots).
- [inferred] the abort stubs are reached with `tbnz` (+-32 KB): a block whose body exceeds that gives `XB_FULL`
  (64-instruction blocks are far below: LDM is 26 instructions).

# ir: the translator's IR and the lifter (`xi_`, hosted-arm64 P2)

`xi.h` is the module's only public header. It includes the decoder's public header (`decode/xd.h`, plan 5.8 include
graph `decode -> ir`) and nothing else.

| file | what |
|---|---|
| `xi.h` | the IR: ops, temps, slots, helper ids, the block, the lifter entry |
| `xi.c` | block building (`xi_init`, `xi_new_temp`, `xi_emit`), `xi_verify`, names |
| `xi_lift.c` | the lifter: `xi_lift_block(code, avail, addr, thumb, limits, block)`: decode and lift one guest block |

## The IR in one page

- A block is a linear list of `xi_op` in a caller-owned arena (`xi_init`), with one `xi_insninfo` per guest
  instruction (address, size, state, xd op, "lowered through a helper"). Every op carries its instruction index.
- Values are SSA temps (W32 or W64), written once. Guest state is reached only through `XI_GET`/`XI_SET` on slots
  (r0-r14, NZCV as bits 31:28, Q, GE as bits 19:16, FPSCR, TPIDRURW/URO, E, d0-d31) and `XI_GETS`/`XI_SETS` for the
  single-precision halves of d registers. r15 is never a slot: reads are constants (`pc_read`), writes are exits.
- Flags are values: `ADDF/ADCF/SUBF/SBCF` give the result and NZCV, `LOGICF` builds NZCV from a result, an optional
  shifter carry and the old NZCV (V kept; also MUL S and long multiply S with a 64-bit result), `SHIFT_C` is the
  shifter carry-out, `CONDTEST` evaluates a condition on an NZCV value.
- Conditional execution is a forward skip: `CONDTEST`, `BRANCH_IFNOT label`, the body, `LABEL`. A conditional
  branch is the same skip around its exit, followed by a fall-through exit.
- Memory ops keep base, offset (a temp or `a.mem.offset`) and kind apart; `XI_MEMF_ALIGN` marks accesses that need
  natural alignment on the ARM1176 (ldm/stm, ldrd/strd, ldrex/strex, swp, VFP words).
- Exits: `XI_EXIT` (constant target and state), `XI_EXIT_IND` (`XI_IW_KEEP`: ARMv6 ALU writes to pc, `XI_IW_BIT0`:
  bx/blx/ldr pc/ldm pc/pop pc, `XI_IW_FORCE`: a lone Thumb BLX suffix), `XI_FAULT` (undefined, bkpt), `XI_SVC`
  (an exec call; the lifter ends the block after it with an `XI_EXIT_SYSCALL` fall-through).
- `XI_HELPER` calls one of the `xi_helper` ids with up to three values and an aux value (Q, GE or FPSCR); the C
  semantics are in `helpers/` (`xh_`), mapped to ids by each back end (and the evaluator).
- **Recovery contract** (plan 5.5), checked by `xi_verify`: within one guest instruction no `SET`/`SETS` comes before
  its last memory access, so a fault at any access sees the state before the instruction (an aborted ldm/stm keeps
  its base; stores of a multiple transfer that went before the fault stay written, as on the ARM1176).

## Lifter

`xi_lift_block` decodes from `addr` and lifts until a branch or pc write, an svc (block ends after it), an undefined
instruction or bkpt (`XI_FAULT`), `limits->max_insns`, the end of `avail` bytes or of the arena (block ends before the
instruction with a fall-through exit; `XI_NEED_MORE`/`XI_FULL` when nothing was lifted), or an op with no lowering
(`XI_UNSUPPORTED` when it is the first). One op of the arena is kept back for the closing exit; a partly lifted
instruction is rolled back (ops, temps, labels).

Lowered inline: data processing (all shifter forms, carries, RRX, pc reads/writes), MUL/MLA and every long multiply
(UMULL..UMAAL), CLZ/REV*/SXT*/UXT* (+A forms), PKHBT/PKHTB, every load/store form (immediate, register, scaled,
pre/post, writeback, T forms, literals, ldrd/strd), ldm/stm/push/pop (base-in-list rules, pc with interworking),
swp/swpb, ldrex/strex b/h/d, clrex, mrs/msr (User mode: NZCVQ, GE, E), CP15 TPIDRURW/URO, barriers/pld/hints/cps (no
ops), setend le, branches (b, bl, blx imm/reg, bx, Thumb BL pair and lone halves), svc, bkpt/udf/undefined, VFP
loads/stores/multiples (FLDMX/FSTMX extra word), every core<->VFP move, vmrs/vmsr FPSCR, vmov/vabs/vneg.
Through helpers: the parallel add/subtract family, QADD..QDSUB, SSAT/USAT(16), SEL, USAD8(A), SXT(A)B16/UXT(A)B16,
SMLA/SMUL<x><y>, SMLAW/SMULW, SMLAL<x><y>, the dual multiplies, SMMUL/SMMLA/SMMLS(R), VFP arithmetic, compares and
conversions (`XI_H_VFP + op*2 + dbl`, FPSCR as aux; integer softfloat: every rounding mode, FZ, DN, cumulative
flags), and the short-vector form of every VFP data-processing op (`XI_VFP_VECTOR` -> `xh_vfp_vector`).
Not lowered (`XI_UNSUPPORTED`): `setend be`, `mrs/msr spsr` (UNPREDICTABLE in User mode), `vmrs fpsid`. None is
reached on the 808.

**Traces across calls, `XI_LIFT_CALLS`** (speed round 3, 2026-12-02; with `XI_LIFT_TRACE` or alone): an unconditional
direct call (bl, blx imm, the Thumb BL pair) whose callee the caller's `xi_lift_limits.fetch` gives is lifted inline:
the SET r14 of the call stays, its exit goes, the callee's instructions follow (insns carry their own address and
state, so faults and exits in the callee are exact). The callee's unconditional return (an `XI_EXIT_IND` of kind
RETURN: bx lr, pop/ldm/ldr pc) becomes `t = target as the exit computes it; x = t ^ (return address | T) (a marked
constant); BRANCH_IFNOT x -> L; the indirect exit; L:` and lifting goes on after the call in the main range. One
callee per block, at most `XI_CALLEE_MAX_INSNS` (12) instructions to that return; any other end (a branch, a call, an
svc, a fault, a conditional return in a block without traces, max_insns, the end of the fetched bytes) rolls the
callee back: the block ends at the call exactly as without the option (a callee is inlined whole or not at all).
`xi_block` reports the ranges: `main_end` (the main range [entry, main_end)), `alt_addr`/`alt_end`/`alt_thumb` (the
callee), `alt_ret` (where it went on). Trace targets pending carry their state (two ranges may differ). The fetch must
give the same bytes when a block is lifted again (rt's lazy rebuilds give exactly the callee the block had).

## Changes to the first draft of xi.h (main session) and why

- `xi.h` includes `xd.h`: the lifter's entry and `XI_SHIFT_C` kinds use decoder types (plan include graph).
- `src[3]` -> `src[4]`: a helper needs three values plus the aux value (VMLA: d, n, m, FPSCR).
- Slot `XI_E` added (CPSR.E for mrs/msr/setend); `XI_SLOT_COUNT`.
- `XI_SAT` and the VFP opcodes (`XI_FADD` .. `XI_FCVT`) removed: these go through `XI_HELPER` ids (`xi_helper`,
  `xi_vfpop`). One mechanism, one table; a back end may still emit any helper id inline (by id), and FPSCR flows as a
  value. `XI_MULF` replaced by `XI_LOGICF` (`a.imm = 1`: 64-bit result) since MUL S is N, Z with C, V kept.
- `XI_LOGICF` gives NZCV as `dst` (one result); the arithmetic `*F` forms keep `dst2`.
- ADD/SUB/AND/ORR/EOR/BIC/NOT accept W64 (long multiply accumulate, VFP sign operations).
- Memory: `a.mem` is `{kind, flags (XI_MEMF_ALIGN, XI_MEMF_USER), offset}`; `XI_MEM_U64` for ldrexd/strexd.
- Exits: `a.exit.interwork` takes `xi_interwork` (keep / bit 0 / force), needed for the lone BLX suffix.
- `xi_fault` (UNDEF, BKPT) instead of XG_EXC_* numbers: ir does not include guest.h.
- `xi_insninfo` gained the xd op and a helper flag (coverage report, stats later).
- `xi_status` gained `XI_NEED_MORE`; `xi_status_name`.
- (second pass) `XI_VFP_VECTOR` (a.imm = `XI_VEC(op, dbl, vd, vn, vm)`): a VFP data-processing op under FPSCR.LEN/STRIDE;
  it reads/writes FPSCR and the vector's registers (counts as a guest-state write for the recovery contract). Every
  VFP data-processing op is lifted as: `GET FPSCR & 0x370000`, `BRANCH_IFNOT` -> the inline scalar path, else
  `XI_VFP_VECTOR`. `xi_vfpop` gained CPY/ABS/NEG for it.
- `xi_verify` also checks the recovery contract, op order, slot ranges and that a terminator is followed by a label.

## Tests and numbers (2026-12-01)

`tests/xlat_insn_test.py` (plan 8.1 level 1; README of `eval/` for the evaluator):
- census differential: every class of the 808's reached encodings, 100 encodings per class x 3 random states
  (`XT_PER_CLASS`, `XT_STATES`): about 46,000 cases, 148 ops, against `qemu-arm -cpu arm1176`.
- enumerated differential: the decoder's enumerated encodings (every form), one random state each.
- fault boundary: every multi-access lowering aborting at each access in turn (plan 5.5), against qemu-arm.
- block tests (conditional skips, flag chains, bx/blx interworking, ldm pc, push/pop pc, exclusives, VFP, swp, TPIDR,
  msr), svc in the middle (evaluator only), kept regression cases (`src/hosted/xlat/tests/xt_regress.txt`).
- coverage: every reached 808 encoding lifted (see "Coverage" below), freestanding host + aarch64 LP64 builds,
  include graph, an exact-rounding check of the square root helper against Python.

## Coverage (808, `XT_REPORT=1 python3 tests/xlat_insn_test.py Coverage`, 2026-12-01)

Over the 1,099,759 distinct reached encodings (`insn_census.py --encodings`), 153 ops (152 + UNDEFINED):
lifted inline 1,089,719, through a helper 10,040 (VMOV/VABS/VNEG count as helper since their short-vector form is one), unsupported 0. Helper ops: the parallel add/subtract family,
QADD/QSUB/QDADD/QDSUB, SSAT/USAT(16), SEL, USAD8/USADA8, SXTB16/UXTB16/UXTAB16, SMLA/SMUL<x><y>, SMLAW/SMULW,
SMLALBB, the dual multiplies, SMMUL/SMMLA/SMMLS, and VFP arithmetic, compares and conversions. Checked against
qemu-arm: every reached op except SVC (an exec call; evaluator-only block test), 0 mismatches.

## Open doubts

- [inferred] XI_LIFT_CALLS: a pending forward-branch target of the main range that is also an address of the inlined
  callee gets its label at the callee's instruction there: the same guest bytes and state, and the callee's return is
  a run-time compare, so the code after the label is a correct translation of the guest code from that address
  (tested only through the differential; no 808 case is known).

- [doubt] CPSR.E = 1 (big-endian data) is not modelled: memory ops are little-endian only; `setend be` is
  XI_UNSUPPORTED and `msr` writes E into the slot without effect on loads/stores. Never reached on the 808.
- [inferred] an UNDEFINED encoding has no condition in the decoder's output, so the lifter faults even when its
  condition would fail; QEMU tests the condition first. Recorded as a test exception class; [doubt] which the ARM1176
  does for each undefined space.
- [inferred] ldr/ldm with the base loaded and written back: the loaded value wins (QEMU's order; UNPREDICTABLE).
- [inferred] long multiply with RdHi == RdLo: the high half wins (QEMU's order; UNPREDICTABLE).
- [inferred] `str pc`/`stm` with pc store addr+8 (decoder contract, ARM11 TRM).
- [verified] VFP short vectors are honoured (run-time LEN/STRIDE test, XI_VFP_VECTOR); see eval/README.md for the
  qemu-arm deviations.
- [doubt] `vmrs rX, fpsid` is XI_UNSUPPORTED (a CPU-specific constant); not reached on the 808.
- [inferred] ldrd/strd with a register offset add base + offset before the second access (offset + 4): the only place
  an address is pre-added.

## Verifier: definite assignment and widths (review 2026-12-02, finding 5)

`xi_verify` checked that a temp's definition came earlier in the op list, not that it is on every path to the use: a
forward branch skipping `CONST t2` to a `SET r0, t2` passed. Now every use must be dominated by its definition. Branches
are forward only, so the ops form a DAG in order: a label's immediate dominator is the nearest common dominator of its
reachable predecessors (its branches, and the op before when that does not end the path), found by walking label
dominators with a binary search for an op's block head (no per-op arrays; about 14 KB of stack). Code that nothing
reaches is not checked. Widths: split/join/long multiply, 64-bit add and logic, memory values against the access kind
(addresses 32-bit), d-register slots 64-bit, branch/condition/indirect-exit operands 32-bit. Found one lifter slip at
once: strexd's status result was labelled W64 (it is 0/1; now W32). Test: tests/xlat_ir_verify_test.py
(ir/tests/xi_verify_test.c, 16 hand-made blocks; the old verifier passes 8 of them wrongly).


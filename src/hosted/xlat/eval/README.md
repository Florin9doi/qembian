# eval: the IR evaluator (`xe_`, hosted-arm64 P2) - TESTS ONLY

`xe_run(block, ctx, env, temps, n, &result)` executes one `xi_block` on an `xg_context` (src/hosted/guest/guest.h).
Guest memory is the caller's (`xe_env`: read/write 1, 2 or 4 bytes -> ok / data abort; an svc callback for exec
calls). It is **never linked into the phone process** (plan 5.2: no interpreter tier); it is the third opinion of the
instruction-level test that tells "the IR is wrong" from "the host code is wrong" once back ends exist.

Includes (plan 5.8 graph, checked by `tests/xlat_insn_test.py`): `xi.h` (ir), `guest.h`, and `xh.h` (helpers: it calls
them as a back end would).

## What it returns

- `XE_EXIT`: the block left through an exit; `ctx->r[15]` and cpsr T are the next instruction (interworking rules of
  the exit: keep / bit 0 / force), `exit_kind`.
- `XE_FAULT`: a guest exception at instruction `insn`: undefined (`XG_EXC_UNDEF`), bkpt (`XG_EXC_BKPT`), data abort
  (`XG_EXC_DATA`, `addr` = the faulting address), alignment (`XG_EXC_ALIGN`: an `XI_MEMF_ALIGN` access not naturally
  aligned). `ctx` is the exact state before the instruction (r15 = its address) per the ARM1176 abort model (plan 5.5):
  the IR's recovery contract (`xi_verify`) guarantees no guest-state write of the instruction precedes its last memory
  access, so an aborted ldm/stm keeps its base and loaded registers; stores of a multiple transfer that went before
  the fault stay in memory, as on the CPU.
- svc: `r15` = the address after the svc when the callback runs; the block then continues (the lifter ends blocks
  after an svc).
- Exclusives: `XI_LOADEX` sets the reservation in the context (valid, address, size); `XI_STOREEX` stores and returns
  0 only when it is valid for that address and size, then clears it; `XI_CLREX` clears it (plan 5.3).

## What it is trusted for (plan 8 table)

Nothing about decoding: it shares the front end (decoder and lifter) with every back end. It separates IR mistakes
from host code generation mistakes. Its correctness against a real ARM is what `tests/xlat_insn_test.py` measures
against `qemu-arm -cpu arm1176` today (the AArch32 helper process on the Pixel 3a later, same oracle binary).

## Differential test (plan 8.1 level 1), 2026-12-01

The oracle `src/hosted/xlat/tests/xt_oracle.c` is a static ARM EABI program without libc: it maps two code regions
(filled with ARM UDF words / Thumb UDF halfwords) and a scratch page at fixed addresses, sets r0-r14, NZCVQ/GE,
FPSCR, d0-d15, TPIDRURW/URO and memory from each case record, enters the code with `ldm r0, {r0-pc}` and reads the
exact end state from the signal frame of the trap that ends the run (an UDF after the code, a filled region reached
by a branch, an abort, bkpt; a 50 ms CPU-time guard for code that loops). `xt_eval.c` runs the same records through
decode -> lift -> eval with the same memory map, block after block. Python compares kind, pc, cpsr, fault address,
r0-r14, FPSCR (without the cumulative exception bits), TPIDR, d0-d15 and the scratch memory.

VFP (2026-12-01, second pass): the helpers are integer softfloat; random states draw every FPSCR.RMode, FZ, DN, random
sticky cumulative flags and, for data-processing ops, legal LEN/STRIDE (35%). In the 364k census run: 22,868 VFP
data-processing/conversion cases (about 5,700 per rounding mode), 4,474 of them short vectors (3,960 compared equal,
514 in the qemu-arm deviation class below), 0 mismatches; FPSCR compared in full. `VfpCorners`: 23 hand-made cases
(tininess before rounding with and without FZ, each rounding mode, overflow, DZC, IOC vs IXC, vector banks).

Numbers (`XT_PER_CLASS=1000 XT_STATES=4`, about 75 s): 364,260 cases over the 808's reached encodings, 152 ops (all
reached but SVC), 0 mismatches; the enumerated encodings with 4 states each: 70,644 cases, 0 mismatches; the
default run: about 21,500 census cases (every reached op except SVC, which is evaluator-only by design) and 17,661
enumerated encodings (every decoder form), 0 mismatches. Mismatches found and fixed while building it: 5 (each a kept
regression: `xt_regress.txt` or a named unit test): register-offset loads failed `xi_verify`; VNMUL/VMLS/VNMLA did not
flip the sign of a NaN result; VDIV lost while refactoring the VFP helper (caught at once by the census run); a
literal load with writeback to pc wrote slot 15; an unaligned access across into an unmapped page reported the access
address instead of the first unmapped byte.

Fault boundary (plan 5.5, `FaultBoundary`): every multi-access lowering the 808 reaches (ldm/stm/push/pop, vldm/vstm,
ldrd/strd, vldr/vstr d) with its transfer crossing into the unmapped page after the scratch page at each access in
turn: 1,044 cases, 0 mismatches. Same fault address and base register as qemu-arm; two permitted differences
(ARM DDI 0100I A2.6, data aborts): an aborted load multiple leaves the other registers of its list UNKNOWN (qemu-arm
keeps the words loaded before the fault, our IR restores them), and an aborted 64-bit VFP/doubleword store leaves its
memory UNKNOWN (qemu-arm writes a double as one access, our IR as two words, low first).

Coverage file: the `Coverage` test writes `build/hosted/arm64/xlat-coverage-<device>.txt` (per op: lifted inline, via
helper, unsupported, cases checked against qemu-arm in the same run).

Explicit exceptions (permitted outcomes, each with its source; `known_exception` in the test):
- UNPREDICTABLE encodings (decoder flag): ARM DDI 0100I allows any outcome; ours is the decoder's ARM1176 reading.
- Should-be bits that do not match (`XD_F_SBO_IGNORED`): QEMU raises UNDEFINED, the ARM1176 executes the instruction
  [inferred, decode README] (8 of the 808's reached encodings: the MVN byte table).
- A conditional UNDEFINED encoding: QEMU tests the condition first (a no-op when it fails); the decoder gives no
  condition for UNDEFINED, so we fault [doubt: what the ARM1176 does per undefined space].
- ARMv6T2 halfword T forms (LDRHT ...): qemu-arm executes them; the ARM1176 has no T2 (decoder: UNDEFINED ARMV7).
- Absent coprocessors (cp0-cp9 forms): qemu-arm executes part of some (base writeback) [doubt].
- `vmrs rX, fpsid`: not lowered on purpose (XI_UNSUPPORTED; qemu-arm gives 0x410120b5).
- Thumb `udf #1` (0xde01): the Linux breakpoint, SIGTRAP instead of SIGILL (a kernel convention, not the CPU).
- Not run natively at all: svc (a Linux syscall), `setend be` and msr writes of E=1 (big-endian data would break the
  harness), UNPREDICTABLE writes of r15 by non-branch ops, exception returns (`movs pc`, `ldm^`: qemu-arm aborts with
  "unhandled CPU exception 0x9"), the decoder's `thumb.blx_suffix_odd`, branches into the oracle's own image.
- Short vectors (FPSCR.LEN != 0): qemu-arm 11.1.3 deviates from ARM DDI 0100I C5.1 [observed]: STRIDE 0b11 steps
  singles by 4 instead of 2, and vmov/vabs/vneg.f64 vectors write the advanced source register (vmov.f64 d11, d11 with
  LEN 3 changed d8). A destination overlapping a source vector without being identical is UNPREDICTABLE [inferred].
  Stride 2 is checked against the ARM ARM by an evaluator test only.

## Open doubts

- [inferred] an unaligned access that crosses into an unmapped page reports the first unmapped byte (the page start)
  and writes nothing, as qemu-arm does (found by the 364k-case run, fixed, kept in xt_regress.txt); the ARM1176's
  FAR for that case is not checked on a phone.
- [doubt] the oracle uses `swp`: an ARMv8 AArch32 CPU has no SWP (the Linux kernel may emulate it or raise SIGILL),
  so on the Pixel those cases need the kernel's SWP emulation or must be skipped.
- [verified] FPSCR cumulative flags are modelled and compared in every case (0 mismatches against qemu-arm).
- [verified] all four FPSCR.RMode values are drawn and agree with qemu-arm (arithmetic, sqrt, conversions).
- [inferred] FZ: tininess before rounding (qemu-arm agrees; ARM family VFP docs say so; VFP11 TRM 5.9 not read).
- [doubt] short vectors with STRIDE 2 are checked against the ARM ARM only (qemu-arm deviates): confirm on the Pixel's
  AArch32 (if its kernel emulates VFPv2 short vectors at all: ARMv8 has none, so maybe never).
- [inferred] an aborted 64-bit store (strexd) of two words: the low word may already be written.
- [inferred] alignment: ldm/stm, ldrd/strd, VFP words and swp need 4-byte alignment, exclusives natural alignment;
  plain ldr/str/ldrh are unaligned accesses (SCTLR.U = 1, as Symbian runs the ARM1176). Matches qemu-arm on every
  case drawn (unaligned bases are drawn for the plain forms only).

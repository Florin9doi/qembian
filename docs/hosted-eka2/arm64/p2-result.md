# hosted-arm64 P2: the guest interface (result, 2026-12-01)

Exit criteria (plan section 10, P2 row; the 808 only, owner 2026-12-01):
1. the ARM32 hosted build runs entirely through the `guest/` interface: all of htest, the 808 home screen, no speed loss
   in uibench;
2. the decoder covers every reached encoding of the P0.2 census;
3. one captured EUSER block replayed and compared (native and IR).

| Criterion | State |
|---|---|
| 1. htest through the interface | 34-35/35 on the 808 [verified]: kn_efile's local-window check fails in about half the boots, from before P2 (an open trade-off in the placement rule, hacks.md P2: owner's call) |
| 1. 808 home screen | uibench: home at 66.7 s, swipe 15.5 fps, Menu, Calendar opens in 6.5 s; kn_efile 120 s boots with the same deaths as before P2 [verified] |
| 1. no speed loss | the pre-P2 baseline was taken under high host load (owner: a rough reference only); no gross regression seen (home 66.7 s vs 108 s) [inferred: no loss; not a measurement] |
| 2. decoder coverage | 1,099,759 distinct reached 808 encodings, 0 undecoded (2 known VFPv3-only helpers decode as UNDEFINED, as on the ARM1176) [verified] |
| 3. capture and replay | two captured 808 EUSER blocks (`Mem::Compare`, its 5000th and 20000th execution in a boot, VFP state included) replayed natively (qemu-arm -cpu arm1176 gdb stub) and through decode -> lift -> IR evaluator: the same registers, flags, VFP, memory writes and exit [verified]; synthetic ARM/Thumb blocks the same (tests/xlat_capture_test.py) |

## What was built

| Piece | Where | Commit |
|---|---|---|
| The interface: `xg_context` (r0-r15, cpsr, fpscr, d0-d31, TPIDRURW/URO, the ldrex reservation, flags) per nanothread, `xg_engine` (enter, get/set context, invalidate, code loaded/unloaded), kernel calls `xg_k_exec`, `xg_k_exception`, `xg_k_query_page`, `xg_k_current` | `src/hosted/guest/guest.h` | 4f10e754 |
| Thread entry as `ckernel.cia` lays it out, on the thread's own user stack, in C++ | `guest/guest.cpp` | 4f10e754 |
| The phone's exception delivery: 21 words on the user stack, r4 = reason, pc = re-entry point in ARM state (replaces calling the re-entry point as a C function) | `guest/guest.cpp`, `kernel/linux/kplat.cpp` | 4f10e754 |
| The native engine (32-bit build): enter = load the context and jump; context of a thread interrupted in user code or blocked in an exec | `guest/native/native.cpp` | 4f10e754, c164d6a9 |
| User stacks in user memory: the requested size (+1 page slack, hacks.md) from the user window, below the 0xC0000000 boundary, a guard below; the kernel on the host thread's (supervisor) stack for execs, user-mode faults and diversions; signal handlers on the alternate stack | `memmodel/linux/mkernel.cpp`, `nkern/linux/arm/*`, `lxhost.cpp` | 4f10e754 |
| `QueryPage` from the memory model (ROM and RAM code: code; user memory: read/write/execute; nothing from 0xC0000000 up) | `memmodel/linux/mquery.cpp` | c22426ae |
| User registers saved at exec entry; `DThread::Context` gives a real `TArmRegSet` | `nkern/linux/arm/vectors_cpu.cpp`, `kplat.cpp` | c164d6a9 |
| The ldrex reservation ends at exec entry, exception delivery and thread switch | `guest/guest.cpp`, `ncsched.cpp` | 20964e5c |
| User data executable as on the phone (P0.6 fidelity item) | `KUserDataProt`, memmodel | 4cac8a83 |
| The decoder: one description file, generated tables, 393 forms / 212 ops, llvm-objdump oracle, 808 coverage | `src/hosted/xlat/decode/`, `tools/xlat/gen_decoder.py` | 27ca1fa8 (subagent) |
| Block capture in the kernel (`CAPTURE=addr[:nth]`) and native replay under qemu-arm's gdb stub | `nkern/linux/arm/lxprobe.cpp`, `tools/xlat/capture.py`, `src/hosted/xlat/replay/` | a98c2fa5 |
| The IR (`xi.h`, draft refined: 4 sources, helper ids for saturating/parallel/VFP ops, 64-bit widths, memory flags, interworking modes), the lifter (`xi_lift_block`), helpers, the IR evaluator (tests only), the differential test against qemu-arm | `src/hosted/xlat/{ir,eval,helpers}/`, `tests/xlat_insn_test.py` | 7bc7f78e, 161ff829, b2b6b6ab (subagent) |
| IR replay of captures (`capture.py ir`, `replay`) | `src/hosted/xlat/replay/replay_ir.c` | this commit |

## The translator front end, in numbers [verified]

| | |
|---|---|
| distinct encodings the 808 reaches (ROM + ROFS) | 1,099,759 over 152 ops |
| decoded | all (0 undecoded; 2 VFPv3-only helper words decode UNDEFINED as on the ARM1176) |
| lifted | all: 1,090,482 inline, 9,277 through helpers (52 ops: parallel/saturating/DSP multiply, VFP arithmetic/compare/convert), 0 unsupported |
| differential cases against qemu-arm -cpu arm1176 | 364,260 census + 70,644 enumerated + 1,044 abort-at-every-access + 9 blocks x 20 states: 0 mismatches (5 found and fixed on the way, each a kept case); exceptions with sources in eval/README.md |
| svc | checked through the evaluator only (natively it is a Linux syscall) |

## Bugs found and fixed (each with its regression check)

- "In user code" taken from `iInKernel == 0`, which is also true between `LeaveKernel` and the trampoline's return:
  a diversion there ran over live supervisor-stack frames; Wserv jumped to 0x00800000 (KERN-EXEC 27 in another boot).
  Now decided by where sp is (`LxOnHostStack`). Regression: kn_efile's 808 boot.
- A user stack overflow (tmsserver's TMSCallServer): the native trampolines push 36 bytes on the user stack, the phone's
  svc path none. One page of slack (hacks.md [hack], removable when the trampolines save into the guest context).
- `nk_rom` had the 9.2 fast exec numbers built in and never passed on the 808: they come from the device's personality.

## Open doubts (hacks.md, P2)

- [doubt] the ldrex reservation of a thread preempted by an interrupt is not cleared at the switch (the native engine has
  the CPU's monitor); P3 should key the reservation to a machine-wide switch count.
- [hack] the user-stack slack page; [inferred] diversions never hit a thread inside a nucleus call (P1).

## What P3 should watch

1. **The back end gets a verified IR**: every 808 encoding lifts, and the evaluator is the reference for "IR wrong vs host
   code wrong". Run every IR test through the JIT from the first day (the same case records: tests/xlat_insn_test.py).
2. **Exec calls in translated code** go to `xg_k_exec` (guest/guest.cpp) -> `HostedExecCall`, the same path the native
   engine uses; user registers are in the thread's `xg_context` at that point (the save the trampolines do now).
3. **The access check's price** (P0.6) is decided on measured translated code; the IR keeps base, offset and access kind
   apart for elision or stores-only checking. Boundary 0xC0000000: user stacks are below it since P2.
4. **ldrex/strex**: key the reservation to a machine-wide switch count (preemption included), not only clear points.
5. **Known gaps of the helpers** ([hack] in hacks.md P2): VFP round-to-nearest only (FPSCR.RMode ignored), no short
   vectors (LEN/STRIDE), cumulative FPSCR flags partly modelled, no big-endian data. Watch for them in the 808's
   multimedia and math code; the census found none of these modes set statically.
6. **Translated code runs from any readable user page** (no XN) and code changes are caught by page protection (plan 5.7):
   the native engine's user data is executable now too, so the two engines agree.
7. **Captures**: `CAPTURE=addr[:nth]` + `tools/xlat/capture.py replay` is the first tool for a translated boot that goes
   wrong; extend it to captures of RAM-loaded code (`CAPTURE_CODE=name:offset`) and to the JIT as a third engine.
8. The local-window placement trade-off (hacks.md P2) stays open; kn_efile now notes the boot's displacement counters at
   the probe, so a change in switch cost is visible in every run.

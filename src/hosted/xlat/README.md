# xlat: our ARM32 -> arm64 translator (hosted-arm64, plan `docs/hosted-eka2/arm64/plan.md` section 5)

Guest: ARMv5TE + ARMv6K User mode as the ARM1176 runs it (ARM, Thumb-1 with interworking, VFPv2). Target
firmware: the Nokia 808 (`nokia-808-rm807`).

## Modules

| dir | prefix | what | state |
|---|---|---|---|
| `decode/` | `xd_` | one guest instruction -> a fully explicit `xd_insn` (tables generated from `decode/arm.isa`) | P2: done |
| `ir/` | `xi_` | linear IR close to ARM semantics + the lifter (`xi_lift_block`, reads `xd_insn` only) | P2: done |
| `helpers/` | `xh_` | C semantics of rare instructions (parallel/saturating/DSP multiplies, VFP) | P2: done |
| `eval/` | `xe_` | IR evaluator, TESTS ONLY (plan 5.2, 8) | P2: done |
| `a64/` | `xb_` | arm64 back end: calling convention (`xb_a64_abi.h`, stubs), encoder, emitter (plain configuration), fault table (`a64/README.md`) | P3a step 2: plain config done; P3b: link sites, inline caches, svc exit (`XB_OPT_*`) |
| `rt/` | `xr_` | run time: dispatcher, block map, code cache, page states (code that changes), write faults, signals, block lifetime, stops; `xl_host.h` = the OS interface (`rt/README.md`) | P3a step 3: plain config done; P3b: epoch lifetime + code regions, lock-free hits, chaining, inline caches + jump tables (`XR_OPT_*`) |
| `unit/` | `xu_` | translation units: stored JIT blocks per code module (format, index, write buffer, store calls; `unit/README.md`) | P4 run-time half: done (2026-12-01) |
| `stats/`, `x64/`, `cache/` | see plan 5.2 | | later |

## Rules (plan 5.8, binding)

- C11 freestanding: `-std=c11 -ffreestanding -Wall -Wextra -Werror`, fixed-width types, no libc, no global
  mutable state (const tables are fine), errors are one enum per module, every function takes its context.
- One public header per module (`decode/xd.h`). The include graph is a DAG and tested:
  `decode -> ir -> backend (a64|x64) -> unit -> rt -> engine`; `helpers` called by translated code; `stats`
  used by all, depends on nothing. `decode` includes only `<stdint.h>` and its own headers
  (tests/xlat_decode_test.py `test_include_rule`).
- Nothing firmware-specific: no module names, addresses or "if this DLL" in the translator.
- No hand-written decode tables: `tools/xlat/gen_decoder.py` generates them from `decode/arm.isa`.
- Every shortcut and guess: `docs/hosted-eka2/arm64/hacks.md` and the module README ("Open doubts").
- The invariants translated code, page states, the two memory views and the store must keep, with their tests:
  `INVARIANTS.md` (a change that bends one updates it in the same commit).

## Build and test

Everything runs on the PC, no phone, no QEMU:

```
python3 tools/xlat/gen_decoder.py            # regenerate decode/gen/ after editing arm.isa
python3 tests/xlat_decode_test.py            # generator freshness, host + aarch64 builds, enumerator, llvm oracle
python3 tests/xlat_insn_test.py              # lifter + evaluator vs qemu-arm -cpu arm1176 (plan 8.1 level 1), coverage
python3 tests/xlat_a64_emit_test.py          # the a64 back end vs the evaluator under qemu-aarch64 (encoder vs llvm-mc)
python3 tests/xlat_rt_test.py                # the run time: ARM/Thumb programs, SMC, faults, stops, lifetime (qemu-aarch64);
                                             # XR_OPTS=f runs every P3a test with the P3b switches (any XR_OPT_* set)
XR_BENCH_REPORT=1 python3 tests/xlat_p3b_bench.py   # passes and host instructions per guest instruction, per switch
python3 tools/hosted/arm64/insn_census.py --device nokia-808-rm807 --encodings
python3 tools/xlat/gen_decoder.py --coverage build/hosted/arm64/encodings-nokia-808-rm807.json
```

The translator is linked as plain C into the phone process (nucleus, above 4 GB: LP64), `symxlat` and the tests.

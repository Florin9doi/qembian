# Hosted EKA2 on 64-bit hosts (project `hosted-arm64`)

The EPL kernel as native arm64 code with a 32-bit data model (ILP32), loaded below 4 GB by a small 64-bit
loader (the nucleus); the phone's unmodified ARM32 user side through our own translator. Everything about this
project lives in this directory.

**Target: the 808 (Belle FP2) only** (owner, 2026-12-01), the phone that runs on the Pixel 3a. No N95 work.

| File | What |
|---|---|
| `plan.md` | the plan: decisions, design, architecture rules, roadmap P0-P7. The contract. |
| `p0-facts.md` | P0: the facts that test the plan's assumptions, with [verified]/[inferred]/[doubt] |
| `p1-result.md` | P1 (portable kernel): what was done, numbers, open doubts, what P2 should watch |
| `p2-result.md` | P2 (guest interface, decoder, IR, evaluator, capture/replay): results, numbers, what P3 should watch |
| `architecture.md` | **start here**: the whole machine in one picture (`architecture.svg`), run loop, translator, code that changes, persistence, the Pixel set-up, numbers |
| `android.md` | assessment: running this design on Android without QEMU (possible; hurdles, root, compared with QEMU) |
| `store-budget.md` | the translation store's disk budget: what goes when it is full, the boot set, one unit per ROM module |
| `fuzzing.md` | the translator fuzzer: what is compared, inputs, running, triage, oracle environment, excuses, limits, results |
| `fuzz-findings.md` | every issue the translator fuzzer found (translator bugs, oracle/harness bugs, excused differences): run, signature, fix, regression test |
| `jit-abi.md` | the register map and calling convention of translated code |
| `perf-roadmap.md` | the speed work: techniques done, measured, and the later opportunities |
| `speed2-progress.md`, `speed3-progress.md`, `codesize-progress.md`, `p4b-progress.md` | progress logs of the speed rounds, code size and relocatable units |
| `hacks.md` | **this project's log of shortcuts, guesses, surprises and things worth knowing later** |


Code (where the plan puts it):

| Path | What |
|---|---|
| `src/hosted/nucleus/` | the 64-bit loader (C): reservation of the low 4 GB, ELF32 loader, the kernel's host-call table |
| `src/hosted/nkern/linux/{arm,a64}/`, `src/hosted/kernel/linux/{arm,a64}/` | the CPU-specific pieces of the platform layer |
| `src/hosted/rt/` | the freestanding runtime (per-CPU files for start-up, syscalls, signal context) |
| `src/hosted/guest/` | the user-mode execution interface (`guest.h`), the kernel's side, the native engine |
| `src/hosted/xlat/` | the translator: decode, ir, helpers, a64 (back end), rt (runtime), unit (persistence), eval (tests only), replay tools |
| `tools/hosted/arm64/`, `tools/xlat/` | P0 tools (census, layout manifest); the decoder generator, capture/replay |
| `tests/hosted_arm64_*` | host-side tests of those tools |

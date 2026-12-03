# Fuzzing the hosted-arm64 translator

`tools/xlat/fuzz/xfuzz.py` (driver, Python) with its native core `tools/xlat/fuzz/xfz.c` checks the translator
(`src/hosted/xlat`: decoder, lifter, IR, arm64 back end, runtime, unit store) by differential testing: the same ARM/Thumb
code runs through several independent implementations and every result must agree. Tests of the machinery:
`tests/xlat_fuzz_test.py`. Every triaged issue is a row in [`fuzz-findings.md`](fuzz-findings.md).

## What is compared

```
 generated case (code bytes, r0-r14, CPSR, FPSCR, d0-d15, TPIDRs, 1 KiB of scratch memory)
   |-- oracle   xt_oracle under qemu-arm -cpu arm1176: the code run "for real" (an independent ARM implementation)
   |-- eval     decode -> lift -> IR evaluator, on the PC (xt_eval, linked into xfz)
   |-- evalhost the same evaluator built for arm64 (inside xj_harness under qemu-aarch64)
   `-- jit      decode -> lift -> arm64 back end -> run (xj_harness), with one of 27 emitter option sets (OPTS_SETS:
                chaining, inline caches, svc exit/fast path, compact stubs, flag liveness, literals, shared checks,
                guest base, return stack, traces, relocation, call traces, csel) and random epoch bumps
```

| pair | strictness | what a mismatch means |
|---|---|---|
| jit vs eval | every register, NZCVQ/GE, FPSCR, d0-d15, TPIDRs, every scratch byte, the fault kind and address, the exclusive reservation, emitter status | the arm64 back end or the runtime is wrong (the front end is shared) |
| eval (PC) vs evalhost (arm64) | the same | the evaluator depends on the host (C UB, endianness, word size) |
| oracle vs eval | the same, minus sourced exceptions (below) | the decoder, the lifter or the IR semantics differ from the CPU |

Other modes: **atomic** (`xj_harness --preempt-random`: two threads, swp/ldrex/strex sequences, one thread stopped at
every host instruction while the other runs; the result must be a serial order), **rt** (the runtime test programs
under random runtime configurations: cache size, block length, page shift, hash bits, regions, `XR_OPT_*`, the guest
view, against the plain configuration), **store** (persistent units damaged between runs: flips, truncation, garbage,
duplicated slices, swapped or zeroed files; same results and no crash).

## Inputs

Every encoding form the decoder enumerates, the encodings the 808's ROM really uses (census:
`build/hosted/arm64/encodings-<device>.json`), bit-flipped census words and random words. insn mode: one instruction with
its state built to make it interesting (base registers into the scratch window, branch targets that land, valid FPSCR
values). block mode: up to 15 ARM / 24 Thumb instructions with registers biased into the scratch window and towards edge
values (0, -1, 0x80000000, page and region ends); stores with base pc, pc-reading data ops and state-switching
branches become NOPs (`block_unsafe`). Every batch comes from a seed (run seed, worker, batch): deterministic, and
`xfuzz.py replay FINDING.json` runs a finding again.

## Running

```
python3 tools/xlat/fuzz/xfuzz.py run --out build/fuzz/NAME -j 8 --max-out 10G \
        --modes insn=3,block=6,atomic=1,rt=0.3,store=0.25        # overnight mix; --time 8h to bound it
python3 tools/xlat/fuzz/xfuzz.py summary DIR
python3 tools/xlat/fuzz/xfuzz.py replay DIR/findings/SIG/FILE.json
python3 tools/xlat/fuzz/xfuzz.py recheck DIR                       # every signature on tools built from the sources now
```

Stop with SIGINT/SIGTERM to the **python driver** (`pgrep -f '^/usr/bin/python3 tools/xlat/fuzz/xfuzz.py run'`), not
its shell wrapper; it writes `summary.json` / `summary.txt`. It also stops by itself at `--max-out` (default 10 GB of
findings) or `--time`. Rate on the Ryzen 9700X, 8 workers: ~25,000 cases/s (time split per worker: qemu-aarch64 57%,
qemu-arm 29%, xfz 7%, Python 7%).

Output: `findings/<signature>/` (at most `--keep` examples each, shrunk: instructions dropped or made NOPs, state
zeroed while the mismatch stays), `errors/` (internal errors, xfz/Python disagreements), `workers/N.json` (counters),
`driver.log`, `summary.*`. A signature = pair, option set, the shrunk case's operations, which state differs.

## Triage

1. `recheck DIR`: `STILL` lines are open; `fixed or now excused` were fixed by later commits; `QEMU` lines are
   qemu-arm's own aborts (not ours); `BY HAND` = rt/store/atomic findings (replay from their record).
2. `replay` a STILL finding: it prints jit vs eval, eval vs evalhost, oracle vs eval.
3. Decide: a translator bug (fix + regression test in the translator's tests), an oracle/harness bug (fix the
   equipment + a test in `tests/xlat_fuzz_test.py`), or a difference the architecture permits / qemu-arm cannot model
   (an excuse with a cited reason + a test).
4. Add the row to `fuzz-findings.md`. Restart the run when the oracle or a runner changed (a running fuzzer keeps the
   binaries it started with).

## Oracle environment (what is not a finding)

The oracle runs the case natively under qemu-arm inside a small static program; a random case can wreck that program.
These outcomes count as the oracle's environment (`crash_env`), never as findings: a fault with the pc in the harness
image (exit 9), any exit located at one case (a jump into harness code past every guard, a case's own `exit` svc;
exit 7 = a damaged case record stays a crash), a result out of sequence (`desync`: a case's own system call on the
pipes; every result carries its sequence number), a case that ran into memory outside the case's (eval: outside the
regions). Guards in `xt_oracle.c`: in-case state, forks killed and the process group swept, a writable pad under the
signal stack, regions refilled and caches flushed per case, no exclusive reservation and s32 zeroed per case.
qemu-arm's own aborts ("unhandled CPU exception 0x9" = a jump to its fake kernel-helper page, semihosting, internal
SIGSEGV) are recorded as `crash-oracle-qemu-*` and listed apart.

## Excused differences (oracle vs eval)

Sourced exceptions (`tests/xlat_insn_test.py known_exception`, `xfuzz.py block_excuse`): UNPREDICTABLE encodings,
should-be-one/zero bits qemu traps on, conditional UNDEFINED encodings qemu tests the condition of first, absent
coprocessors qemu partly runs, the FPA space and semihosting (not compared at all), ARMv6T2 encodings qemu executes,
qemu's short-vector deviations, exclusive store of another size than the load (IMPLEMENTATION DEFINED), lone BL
suffix with an odd LR, self-modifying code without an IMB (pc-relative stores into the case's own code; data run as
code that the case's stores changed), a block that left its code or ran outside the case memory, FPSCR reserved bits
after a VMSR of a computed value. Share measured 2026-12-03 (sample of 120 batches): insn 3.5% of oracle comparisons
excused (should-be bits 1.6%, conditional UNDEFINED 0.7%, UNPREDICTABLE 0.6%), block 10% (outside the case memory 3.5%,
should-be bits 1.8%, left the block 1.3%, UNPREDICTABLE 1.1%, UNDEFINED in a block 0.9%, VFP in a block 0.6%).
jit vs eval is never excused except runaway runs (block limit) and data run as code that the case changed.

## Limits (what this fuzzing does not prove)

- Fuzzing samples; it proves nothing. A bug that needs one exact value in one exact shape may never be drawn.
- The front end is shared by eval and jit: a decode or lift bug is seen only by the oracle, and the oracle is qemu-arm,
  not ARM1176 silicon, blind where it is excused (3.5% / 10% above). [doubt] "VFP op in a block" excuses every VFP
  difference in a multi-instruction block (insn mode still compares each VFP instruction alone).
- System behaviour is covered thinly: threads only in atomic mode, code-cache flushes / region retire / unit loads only
  in rt and store modes, no interrupts, no real programs (long traces, chaining across thousands of blocks).
- Next steps that would give guarantees: coverage measurement of the emitter and lifter under fuzzing (every template
  reached?), exhaustive or SMT checks per IR op in the back end, a real AArch32 CPU as a second oracle (the Pixel 3a),
  lock-step differential runs of the 808's boot (JIT vs evaluator at block boundaries).

## Results 2026-12-03 (first night)

~10.5 hours on 8 cores over eight runs (`build/fuzz/xfuzz-*20261203`): 801 million cases (258M insn, 533M block, 8.9M
atomic, 672k rt, 224k store), 791M jit-vs-eval comparisons, 722M oracle comparisons. Translator bugs: 2, both in the
first trial hour (`fuzz-findings.md`); none in the following ~795M cases. jit vs eval and evalhost mismatches after the
trials: 0 (2 were self-modifying-code harness gaps). Oracle/harness bugs fixed: 12; excuse classes added or corrected:
11. Every run's recheck on the final
code: 0 still failing.

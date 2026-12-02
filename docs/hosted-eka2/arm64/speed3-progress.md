# Speed round 3: progress log (exec fast path, traces across calls, branchless conditionals; 2026-12-02)

Brief: perf-roadmap.md item 10's last point (exec calls through the dispatcher: ~2.85M per minute on the Pixel, ~21% of
~226k dispatcher passes/s) and items 4 (traces across calls) and 5 (branchless conditionals). PC only (qemu-aarch64).

Measurements (relative, on the PC):
- executed: `XR_BENCH_REPORT=1 [XR_BENCH_QUICK=1] [XR_BENCH_ONLY=labels] python3 tests/xlat_p3b_bench.py`: host
  instructions per guest instruction executed (qemu-aarch64 insn plugin, differences of two iteration counts) and
  dispatcher passes per guest instruction. New programs: `thumb-svc-loop` (an svc in a loop and one in a callee: 2 per
  8 guest instructions), `thumb-808-svc` (thumb-808-shape + one svc in a callee per 26). The harness's exec is C with an
  `fflush` per call: its cost is in every row alike.
- size: `XJ_REPORT=1 XJ_OPTS=hex python3 tests/xlat_a64_size_test.py Size.test_808` (808 workload, 15 ROM modules,
  trace leaders).
- "all" = 0xeff with the guest view (speed round 2's end, `XR_OPT_P3B` before this round); later rows add this
  round's switches.

| time (12-02) | step | thumb-svc-loop | thumb-808-svc | thumb-808-shape | arm-calls | thumb-poly-return | code B/gB | region B/gB | tests |
|---|---|---|---|---|---|---|---|---|---|
| start | speed round 2's end ("all") | 87.50 (0.25 passes/insn) | 18.04 (0.038) | 5.36 | 3.89 | 5.12 | 8.81 | 16.88 | |
| | 1. exec fast path (`XR_OPT_SVCFAST` 0x2000, in P3B) | **52.13** (0 passes) | **12.46** (0) | 5.36 | 3.89 | 5.12 | 8.81 | 16.89 | emit differential (SVC_FAST alone/all/no view, epoch bumped every other exec: both paths), emit full suite, rt SvcFast (4 tests, every stub check mutation-checked), rt full at default / 2fff / 2fff+view, unit + unit reloc at 2fff with/without the view, store, capture, abi, size |
| | 2. traces across calls, all callees (no bound) | 52.13 | 12.46 | 5.36 | 2.77 | 3.73 | 9.07 (blocks 9.3 insns, host code x2) | | arm-helper-interwork 13.01 -> 13.83: found the inline-cache fill bug |
| | 2. + inline-cache fill fix, callee bound 12 instructions (`XR_OPT_CTRACE` 0x4000, in P3B) | 52.13 | **11.77** | **4.64** | **2.77** | **3.73** | +2% (14.49 -> 14.79 MB) | -13% (27.77 -> 24.14 MB) | emit differential (CTRACE alone/+TRACE/all/no view, 14 call block cases, mutations), rt CallTraces (faults exact in callees with kept and lazy tables, SMC under the caller by write fault and by exact-range invalidation, stop in a callee loop, 9 programs equal; mutations of the page link, page_block, fault entries, rebuild), InlineCaches regression, unit reloc with CTRACE at 3 bases, rt full default / 6fff / 6fff+view, unit, insn (assembler fix), decode, capture, store, abi, size (+ CTRACE guard) |

| | 3. branchless conditionals (`XR_OPT_CSEL` 0x8000, **not** in P3B) | 52.13 | 11.77 | 4.64 | 2.77 | 3.73 | -0.02% | | arm-cond (new, 4 conditional insns per 9): 2.35 -> 2.35; differential CSEL alone/+TRACE/all/no view + 2 trace cases (mutations of both forms), rt + unit reloc at efff |

## 1. Exec fast path (done)

`xb_a64_svc_fast` returns into the block (its constant exit after the svc, chained) when exec left ctx->r[15] | T
where it was, the context is not `XG_CTX_DIRTY`, no stop is pending and the machine epoch did not move while the thread
was offline. Per svc on thumb-svc-loop: ~141 host instructions less (one dispatcher pass with its lookup, epoch
announcement and xb_a64_run entry/exit). What stays per svc: the spill and reload of the whole guest state (~40
instructions, needed: exec and the kernel's context readers see the full state), the stub's checks (~20), exec itself.

What the main session must do:
- rebuild the nucleus (xr_thread is 24 bytes larger; `XR_OPT_P3B` includes the switch);
- nucleus/nu.h `nu_xlat_stats`: append `svc_fasts` at the end (after `unit_handle_closes`), copied by name;
- kernel: nothing required. Optional: set `XG_CTX_DIRTY` in the thread's context when a kernel path changes a
  thread's context during its exec call in a way that must go through the dispatcher while keeping r15 (none known).
- Pixel check: `svc_fasts` vs `svc_exits` (expect most exec calls fast), passes/s should drop by ~20%.

## 2. Traces across calls (done)

The lifter (`XI_LIFT_CALLS`) inlines an unconditional direct call's callee when the runtime's fetch gives its bytes and
it returns within 12 instructions (else the callee is rolled back: the block is exactly the one without the option);
the return compares its target with the return address. The runtime gives a block a second guest range (page slot 2,
copies, hash, fault entries `FK_CALLEE`, units format 4). Static 808 numbers (trace leaders, `XJ_OPTS=1bff`):

| bound | blocks inlining | insns/block | host code MB (- continuations) | region MB (- continuations) |
|---|---|---|---|---|
| none (0xbff) | 0 | 4.95 | 14.49 | 27.77 |
| 8 | 46,498 | 6.96 | 22.62 (14.66) | 37.32 (24.13) |
| 12 (kept) | 48,215 | 7.16 | 23.17 (14.79) | 37.96 (24.14) |
| 24 | 49,021 | 7.30 | 23.54 (14.94) | 38.38 (24.25) |
| unbounded | | 9.3 | ~2x | |

"- continuations": the leaders that are an inlined call's return address left out [inferred: at run time the caller's
block reaches them inline, so they are blocks of their own only when entered some other way].

Found on the way: an inline cache first reached after its target existed was never filled (fixed, regression test);
the block cases with calls in the JIT and IR differentials assembled to `bl .` (fixed in tests/xlat_insn_test.py).

What the main session must do: rebuild; nu.h `nu_xlat_stats`: append `ctrace_blocks` after `svc_fasts`. Units of the
old format (3) are never opened again (new names: `-v04-`); `tools/xlat/xlat_store.py prune DIR --all-but-current`
removes them. Pixel check: `ctrace_blocks / translations`, `host_bytes / guest_bytes` (guest bytes now count callees),
`ic_fills` (higher: the fix), time per frame.

## 3. Branchless conditionals (built, off by default)

A conditional instruction (or a trace's short forward branch over one instruction) whose body only computes one core
register becomes `op into a temp; csel`. On the PC the executed count is unchanged (the branchy form was b.cond, the op
into a temp and a mov to the pinned register: 2-3; the csel form 2), so the insn plugin cannot show a gain; it is about
branch prediction. 808 workload: 3,097 conversions (0.3%). Left out of `XR_OPT_P3B`. To measure on the Pixel (main
session): `XLAT_OPTS=` P3B | 0x8000 (hex) vs P3B, `perf stat -e branches,branch-misses` on the phone process over the
same scenario, plus frame times; `csel_insns` shows how many were made (nu.h: append `csel_insns` after
`ctrace_blocks`).

# Speed round 2: progress log (perf-roadmap.md items 1-5, 2026-12-01)

Measurements (relative, on the PC):
- size: `XJ_REPORT=1 [XJ_OPTS=hex] python3 tests/xlat_a64_size_test.py` over the 808 workload (186,449 census-leader
  blocks of 15 user-side ROM modules, 1,573,158 guest bytes, 651,150 guest instructions). "code" = host code bytes per
  guest byte; "meta" = block metadata kept in the code region; "region" = code + meta.
- executed: `XR_BENCH_REPORT=1 [XR_BENCH_QUICK=1] python3 tests/xlat_p3b_bench.py`: host instructions per guest
  instruction executed (qemu-aarch64 insn plugin, differences of two iteration counts) with every switch.
- Switches: "7f" = every switch of the code-size round (no guest view); "ff" = + `XB_OPT_GBASE`; later steps add theirs.

| time (12-01) | step | code B/gB | meta B/gB | region B/gB | host insn/g.insn (static) | arm-calls | arm-helper | thumb-808 | tests |
|---|---|---|---|---|---|---|---|---|---|
| start | code-size round's end (7f) | 10.20 | 10.04 | 20.24 | 6.16 | 3.52 | 12.38 | 6.24 | baseline: emit, abi, rt, unit, size, bench |
| ~23:00 | 1. GBASE form A: `[x8, wA, uxtw]`, no kernel checks (ff) | 8.24 | 10.02 | 18.27 | 4.98 | 3.52 | 12.38 | 5.64 | emit (GBASE alone + all; fault/kernel boundary, misaligned), rt with XR_GBASE=1 (opts 0, 1, 3, 10, 80, c0, ff), unit with XR_GBASE=1, abi (x8 check, mutation-checked) |
| ~23:20 | 1. + form B: one host base per access group | 8.06 | 10.02 | 18.08 | 4.87 | 3.52 | 12.38 | 5.64 | same + rt `test_guest_view_faults_exact` |
| ~00:10 | 2. lazy metadata (`XR_OPT_LAZY` 0x200): fault tables rebuilt on a fault, refs replaced by a region scan; unit records without tables (format 2) | 8.06 | 6.11 | 14.16 | 4.87 | 3.52 | 12.38 | 5.64 | rt `Lazy` (rebuilt faults = kept, write-fault unlink regression, stale block exact/miss, region smaller) + every rt program at 2ff/3ff with and without the view; unit with XU_LAZY=1 (+ view) + `test_lazy_units_carry_no_fault_tables_and_fault_exactly`; emit, size, capture |
| ~01:30 | 3. shadow return stack (`XR_OPT_RSTACK` 0x400), first form: inline push (6 words), landing out of line, pop resets on a miss, stop checked | 10.16 | | | 6.13 | 3.89 | 12.92 | 5.40 | rt ShadowStack, all rt programs at 4ff/6ff |
| | 3. no stop check on hits, no flush on drops (landings are only exits) | | | | | 3.64 | 12.56 | 5.08 | same |
| | 3. landing inline after the exit, per-block overflow stub | 10.98 | | | | | | | (worse: blocks average one call) |
| | 3. kept: one `bl` to the region's push routine, pop leaves the entry on a miss (+ thumb-poly-return bench: 9.04 -> 5.12) | 9.12 | 6.57 | 15.69 | 5.51 | 3.89 | 13.01 | 5.40 | emit (RSTACK alone + all), abi, rt at 0/ff/6ff with and without the view, unit, capture, size, bench; mutation: an always-hit pop fails 3 ShadowStack tests |
| ~03:00 | 4. traces (`XR_OPT_TRACE` 0x800): conditional exits go on, forward branches internal (808 measured with trace leaders) | 8.81 | 4.78 | 13.59 | 5.32 | 3.89 | 13.01 | 5.36 | emit (traces vs plain evaluator, 5 trace block cases, mutation-checked), rt at 0/eff/8ff/801/fff with and without the view, unit (+ trace/rstack opts), capture, size, abi, insn, decode, bench (thumb-poly-return 5.12) |

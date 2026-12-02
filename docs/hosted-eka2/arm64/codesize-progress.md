# a64 code size: progress log (2026-12-01)

Measurement: `XJ_REPORT=1 XJ_OPTS=<hex> python3 tests/xlat_a64_size_test.py`: 186,449 blocks of 15 user-side 808 ROM
modules (census leaders, 64-instruction limit, 1,573,158 guest bytes, 651,150 guest instructions, 3.5 per block).
"code" = host code bytes per guest byte; "region" = with the block metadata kept in the code region (header, fault
table, sites, refs). Executed instructions: `XR_BENCH_REPORT=1 python3 tests/xlat_p3b_bench.py` (thumb-808-shape).

Headline from 2026-12-01 on: **region bytes per guest byte** (code + metadata: what overflowed the phone's cache).

| time | step | commit | code B/gB | host insn/g.insn | region B/gB | bench thumb-808 | tests |
|---|---|---|---|---|---|---|---|
| 12-01 | before (P3b, opts 7) | 4539bd2e | 25.87 | 15.63 | 54.11 | 6.80 | baseline |
| 12-01 | XB_OPT_COMPACT (shared stubs, dedup, one alignment check per insn) | 7531bcd0 | 14.92 | 9.01 | 43.04 | 6.68 | emit, rt, unit, capture, bench |
| 12-01 | XB_OPT_FLAGS (liveness; LOGICF into host flags) | f7de7ece | 13.89 | 8.39 | 41.97 | 6.28 | all |
| 12-01 | XB_OPT_LITERAL | c78ace9d | 13.58 | 8.20 | 41.51 | 6.28 | all |
| 12-01 | XB_OPT_CHECKS (shared checks, rechecks) | eb1c057f | 12.90 | 7.79 | 40.83 | 6.24 | all, decoy page |
| 12-01 | [base,#off] for group members; xr_block 136 -> 72 B | 10210ea7 | 12.58 | 7.60 | 33.3 | 6.24 | all |
| 12-01 | inline exits via region trampoline | e0c8f0e7 | 11.79 | 7.12 | 32.24 | 6.16 | all |
| 12-01 | failed checks are rechecks (3-word stub per insn) | e8bcac69 | 10.99 | 6.64 | 31.45 | | all |
| 12-01 | link exits without key word (XB_EXIT_LINK); IC stop merged | 45b957d6 | 10.20 | 6.16 | 30.54 | | all + stop regression (mutation hangs) |
| 12-01 | metadata: 8-byte faults/sites, 16-byte refs, 64-byte header | 433cefbb | 10.20 | 6.16 | **24.15** | | rt (all opts), unit, size |
| 12-01 | 40-byte header (32-bit block ids in chains) | 5ba001d0 | 10.20 | 6.16 | **21.02** | | rt (opts 0,1,3,10,ff), unit |
| 12-01 | blocks 8-aligned | 5258b805 | 10.20 | 6.16 | **20.24** | | rt (opts 0,1,3,10,ff), unit, emit |
| 12-01 | docs, size guard (code < 10.5, region < 21.0 at 7f) | (this commit) | 10.20 | 6.16 | **20.24** | 6.24 | emit, abi, rt (0, ff), unit, capture (0, 7f), decode, insn, size, bench |

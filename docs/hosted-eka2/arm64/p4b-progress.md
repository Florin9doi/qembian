# P4b progress: relocatable units, bounded unit files, unit names (subagent, 2026-12-02)

Brief: perf-roadmap.md item 9 + three store fixes. Translator side only (src/hosted/xlat, tests/xlat_*, tools/xlat);
the kernel/nucleus side is the main session's.

## Steps

1. [done] Contract: `xl_code_id` 40 bytes (`data_base`, `data_size`; flags bit 0 `XL_CODE_RELOCATABLE`), the kernel's
   `xg_code_id` mirrors it (layout given by the main session).
2. [done] Emitter `XB_OPT_RELOC` 0x400 (code version 9): lifter marks address constants (`XI_CONST_GADDR`), the emitter
   keeps them as one fixed `movz`+`movk` (or a data word) each, lists them (`xb_out.relocs`); `reloc_apply`. No change of
   emitted code without the option (emit, insn, size suites unchanged).
3. [done] Unit format 3: 48-byte record head (nrelocs, rbase, rdbase), relocations after the sites; relocatable units
   keyed by offsets, header base 0; records checked (forms, kinds, order, bounds; a fixed unit's have none).
4. [done] rt: `fill` looks up `pc - base`, translates for relocatable units with `XU_RELOC_EOPTS`, stores relocations;
   `place` moves fault pcs, site keys and code by the base delta (none at the same base).
5. [done] LRU of store handles (`xr_config.unit_open_max`, 0 = 64), counters `unit_reopens`, `unit_handle_closes`.
6. [done] Unit names: every configuration part spelled out (regression: the lazy bit fell off the old tag).
7. [done] `tools/xlat/xlat_store.py list | prune --keep-tag | --older-than | --all-but-current`.
8. [done] Tests: `tests/xlat_unit_reloc_test.py` (13), `tests/xlat_store_test.py` (8); every xlat suite green, also with
   `XU_LAZY=1`, `XR_GBASE=1` and `XR_GBASE=1 XR_OPTS=ff`.

## Numbers (PC, qemu-aarch64; relative only)

`XU_REPORT=1 python3 tests/xlat_unit_reloc_test.py Relocatable.test_numbers` (BIG: 1,502 blocks):

| config | translate | load, same base | load, other base | relocations per block |
|---|---|---|---|---|
| plain (0) | 9.6 us | 3.7-3.8 us | 4.0 us | 3.0 |
| 0xeff (every switch + lazy, rstack, trace) | 9.6-9.7 us | 3.6 us | 3.7-3.8 us | 2.0 |

Code: BIG (branches, loads) the same host bytes with and without `XB_OPT_RELOC`; ADDRS (literal-heavy) 6.2 -> 7.5 host
bytes per guest byte (literal folding off). Unit bytes +11% on BIG (relocations, the larger record head).

## Bugs found

- Unit names shared by configurations (`XR_OPT_LAZY` on/off): fixed with the new names, regression test
  `test_regression_switch_sets_never_share_a_unit_name`.

## For the main session

- `xg_code_id` = `xl_code_id` (40 bytes): base, size, kind, flags, id[2], data_base, data_size; kind 2 with
  `XL_CODE_RELOCATABLE` and the file identity; kind 1 unchanged (data_* 0).
- `nu_xlat_stats`: append `reloc_blocks`, `unit_reloc_loads`, `unit_relocs`, `unit_reopens`, `unit_handle_closes`
  (the end of `xr_stats`, in that order).
- `xr_config.unit_open_max` (0 = 64) and `spare_p4b` appended; nothing to set for the default.
- Then remove: the mcodeseg.cpp placement Hints [hack], the nucleus RLIMIT_NOFILE raise [hack] (tests/a64/t_nofile.c),
  and prune old-format units on the Pixel (`python3 tools/xlat/xlat_store.py prune DIR --all-but-current`).

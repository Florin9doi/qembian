# Translator fuzzer: findings log

How the fuzzer works, how to run and triage it, and the first night's totals: [`fuzzing.md`](fuzzing.md).

Every issue the fuzzer (`tools/xlat/fuzz/xfuzz.py`, native core `xfz.c`; tests `tests/xlat_fuzz_test.py`) has turned
up, with its run, signature, fix commit and regression test. Add a row for each new one **when it is triaged**,
including the false positives (they show where the oracle or the harness is not the phone). Runs live in
`build/fuzz/<run>/` (findings/, summary.txt); `xfuzz.py recheck DIR` re-runs each signature on current code.

Classes: **translator** = a bug in src/hosted/xlat (the product); **oracle** / **harness** = our test equipment
was wrong; **excused** = a real difference the architecture permits or the oracle cannot model, now filtered (each
filter has a test, so it cannot silently widen).

## Translator bugs

| date | found by | what broke | fix | regression test |
|---|---|---|---|---|
| 2026-12-03 | first trials (insn/block) | UNPREDICTABLE encodings (VLDM/VSTM past d31/s63, LDM/STM base pc with writeback, VFP transfers naming pc) lifted into IR naming slots outside the register file: `xi_verify` XI_BAD, a kernel fault on the phone, a whole trace lost | 98bd6b69 | xlat_insn_test.py `test_regression_vldm_past_register_file_unsupported`, `test_regression_ldm_stm_pc_writeback_lifts`, `test_regression_vfp_transfer_to_pc_unsupported` |
| 2026-12-03 | first trials (jit vs eval) | without XB_OPT_GBASE an unaligned access crossing 0xC0000000 checked only its first byte (`ldr r6,[r9]` at 0xbffffffe read kernel bytes); code version 14 | c54fa1bd | xlat_a64_emit_test.py `test_regression_unaligned_access_across_kernel_boundary_faults` |

## Oracle and harness bugs (false mismatches)

| date | found by | what broke | fix | regression test |
|---|---|---|---|---|
| 2026-12-03 | trials | xt_oracle never cleared qemu-arm's exclusive monitor: one case's ldrex made the next case's strex succeed | 034954cd | xlat_insn_test.py `test_regression_oracle_reservation_does_not_leak_between_cases` |
| 2026-12-03 | C core equivalence | oracle: a case's stores into the regions leaked into the next case | 4e3c5052 | xlat_insn_test.py `test_regression_oracle_region_store_does_not_leak_between_cases` |
| 2026-12-03 | C core equivalence | oracle: the hidden s32 (`vldmia` past s31 on qemu) leaked between cases | 4e3c5052 | xlat_insn_test.py `test_regression_oracle_hidden_s32_does_not_leak_between_cases` |
| 2026-12-03 | night 1 | finding files written in one millisecond overwrote each other | 846c3bde | xlat_fuzz_test.py `test_regression_findings_in_one_millisecond_not_overwritten` |
| 2026-12-03 | night 1 | stopped workers left qemu-arm runners spinning (half the cores of the next run) | 59376909 | xlat_fuzz_test.py Children tests |
| 2026-12-03 | store mode | "forged" unit records counted as findings: a checksum guards damage, not forgery (plan.md 6 Trust); swap with one unit was a no-op | e7429978 | `test_regression_forged_records_not_a_finding`, `test_damage_mutations_change_the_files` |
| 2026-12-03 | generator | BL/BLX suffix cases could land on the case's own code | e7429978 | `test_follows_the_generator_rules` |
| 2026-12-03 | night 1 | runner stderr kept only its tail: qemu-arm's own aborts were filed as oracle crashes | cfcd055a | `test_regression_qemu_abort_message_kept` |
| 2026-12-03 | night3 worker 2 (~800 oracle mismatches in one minute) | a block case's STRB turned the Thumb filler's 0xdede into svc with r7 = 2: fork. The child oracle read the next cases from the shared stdin and both wrote results (interleaved garbage, replaying clean one by one). The oracle now kills a case's children and dies 9, a forked child never writes, a case that runs harness code without the trap handler dies 9 (in-case state), and every result carries its sequence number (pad) checked by xfz and run_oracle (desync = oracle environment) | 0f73c410 | xlat_fuzz_test.py `test_regression_case_fork_does_not_desync_the_oracle` |
| 2026-12-03 | night4 analysis | `recheck` skipped every crash finding silently (night4's 4 oracle crashes never rechecked); it now runs them alone with the run's own environment rule (`crash_env`) and lists qemu-arm's own aborts apart | 62c25f42 | `test_regression_recheck_covers_crash_findings` |
| 2026-12-03 | night5, 26 crash-oracle-qemu "uncaught target signal 11" | a case whose sp ended inside the oracle's sigaltstack (pkhbt sp -> 0x11367) made qemu (as the kernel) put the signal frame just below it, in the read-only image near the stack's bottom: frame set-up failed, forced SIGSEGV. A writable pad below the stack; 30 of the 31 cases now compare (none real), the last is qemu's own internal SIGSEGV | bb58b3ab | `test_regression_case_sp_inside_oracle_signal_stack` |
| 2026-12-03 | night6 throughput drop (23k -> 20k cases/s) | two forked night5 oracles spun at 100% CPU for over an hour, reparented to systemd: their parent was killed before its child sweep [inferred]. The oracle now leads its own process group, xfz kills a runner's whole group, die() sends the group SIGUSR1 (a fork exits, the oracle ignores it) | 74b5f61a | `test_regression_case_fork_does_not_desync_the_oracle` (no fork outlives its oracle) |

## Excused differences (the architecture permits them, or qemu-arm is not an ARM1176 there)

| date | signature | why it is not a bug | filter | regression test |
|---|---|---|---|---|
| 2026-12-03 | (trials) | qemu linux-user emulates the FPA (cp1/cp2) with per-process state; HLT/BKPT semihosting encodings abort qemu | 4e3c5052 (`fpa_space`, `semihosting`) | `test_regression_oracle_environment_not_compared` |
| 2026-12-03 | night2 jit-751c80d7f3ea | data in the scratch page run as code, an STMIB over the next words: a trace (XB_OPT_TRACE) ran the old words, the evaluator the new ones; self-modifying code without an IMB may run either | 88c836ec, f2f5871a (`jit_diffs` with the case, `xj_extra.data_blocks`) | `test_regression_trace_runs_stale_data_code` |
| 2026-12-03 | night2 jit-79a78ff6e24d | the same through BLX sp and an STRD, both sides then left the page by one BL (no final pc in the scratch page) | f2f5871a | `test_regression_trace_runs_stale_data_code_leaving_the_page` |
| 2026-12-03 | night3 crash-oracle-0320e77c96e3 | qemu skips a conditional UNDEFINED (CDP p11, condition false) the evaluator traps on, then BXJ sp jumped into the oracle's own image, which exited 0 mid-batch (as exit 9) | d4d7030c | `test_regression_oracle_exit_0_is_its_environment` |
| 2026-12-03 | night3 oracle-8b5dd2359f4f | LDREXD then STREXB at the same address: a store-exclusive of another size is IMPLEMENTATION DEFINED (A3.4.5); qemu fails it, our model stores. The excuse existed but compared the block's size sets, and a later LDREXB hid the mismatch; now each STREX is paired with the nearest LDREX before it | 601e785f `exclusive_size_mismatch` | `test_regression_exclusive_size_paired_in_order` |
| 2026-12-03 | night4 crash-oracle-918d008cac6c | a block's computed branch reached the oracle's start-up code: mapfix died 3 (and sigaltstack died 5: night4 crash-oracle-1f6217423774, a Thumb block), a harness failure code filed as a finding. Any die() while a case runs is now exit 9 (environment) | 8a7b867f | `test_regression_case_in_oracle_setup_is_environment` |
| 2026-12-03 | night4 oracle-681c0f58c024 | insn mode: `str r5, [pc, #-4]` stores over its own trap word; qemu runs the new word, our lifted block the old one (no IMB: either may run; block mode already left pc-relative stores out) | 73dd30ef `stores_own_code` | `test_regression_store_into_own_code_excused` |
| 2026-12-03 | night5 oracle-30fd23393570 | a block holding only `vmsr fpscr, sp`: qemu drops FPSCR's reserved and trap-enable bits, our model keeps the written word; the computed-value VMSR excuse required two or more instructions, now any block (insn mode writes valid values and stays compared) | f99c9377 | `test_regression_lone_vmsr_of_computed_value_excused` |
| 2026-12-03 | night5 crash-oracle-cfb6783df16d | a Thumb block's computed branch landed in the middle of the oracle's die(), past its in-case check ("die 3" written from the case's stack; exit 86 when it landed on the exit call). Code jumped into cannot be fenced: any oracle exit located at one case is now the environment (a harness failure fails every case); exit 7 stays a crash (bad case magic, the test hook). die() also prints `xt_oracle: die N` on stderr | 89801740 | `test_regression_case_jump_into_die_is_environment` |
| 2026-12-03 | night7 oracle-9b9b3bafe119 (also oracle-b6961f70f334, oracle-b5dcf79453cb) | Thumb BL +0 (LR = next \| 1), NOPs, a lone BL suffix: qemu takes the odd LR bit to ARM state (SIGBUS 4 bytes away), our model PC = LR + offset in Thumb (ARM ARM). The lone-suffix excuse allowed only a 2-byte pc difference; now any | fe0aba5b | `test_regression_lone_bl_suffix_odd_lr_any_distance` |
| ongoing | crash-oracle-qemu-* | qemu-arm's own aborts (assertions, a jump to its fake vector page): the oracle, not ours; listed in each run's summary, not triaged one by one [inferred] | cfcd055a | `test_regression_qemu_abort_message_kept` |

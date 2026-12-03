# Translator and nucleus invariants

The rules the hosted-arm64 translator (`xlat/`) and the nucleus (`nucleus/`) must keep. Each says where it is enforced and
which test breaks if it stops holding. This list was asked for by the outside review of 2026-12-02. A change that bends
one of these rules updates this file, the module README and its test in the same commit.

## Guest semantics

1. **Exclusive accesses are atomic against preemption.** A thread may be parked in a signal handler at any host
   instruction (plan.md "Diversions"). SWP/SWPB are one `ldaxr`/`stlxr` exchange loop. LDREX records the loaded value
   (`excl_value`, context offset 352). STREX is a compare-and-store in one `ldaxr`/`stlxr` loop that stores only while
   memory still holds that value. Neither touches host flags, because the guest's NZCV may live there.
   Enforced: `a64/xb_a64_emit.c` (XI_SWAP, XI_LOADEX, XI_STOREEX), `eval/xe_eval.c` (same semantics).
   Test: `tests/xlat_a64_emit_test.py` class `Preempt` (xj_harness `--preempt`: another thread runs at every host
   instruction). [inferred] ABA (a value changed and changed back) passes, as in qemu-arm: a64/README.md.
2. **A fault in translated code gives the exact guest state.** Every faulting host instruction has a fault-table entry
   (pc, registers, flags). A block keeps its table unless its guest bytes cannot change: only immutable ROM
   (`XG_PAGE_ROM`) or a block with its own byte copy may rebuild it lazily (`BF_META` otherwise).
   Enforced: `rt/xr_rt.c` translate/place/xr_signal. Test: `xlat_rt_test` `test_stale_block_fault`,
   `xlat_unit_test` `test_lazy_units_carry_no_fault_tables_and_fault_exactly`.
3. **IR is verified before emission.** Every use is dominated by its definition (not just after it in the text), and
   operand and result widths match the op. Enforced: `ir/xi.c` verifier. Test: `tests/xlat_ir_verify_test.py`.

## Code that changes

4. **A page holding translated code is in exactly one state:** PLAIN, CODE_RO, WATCHED (read-only, a write faults and
   releases its blocks) or VOLATILE (blocks check their bytes on entry). A page is WATCHED only if `protect()` succeeded.
   A failed protect makes it VOLATILE. A failed restore is a guest data abort, never a retry loop.
   Enforced: `rt/xr_rt.c` watch/restore_page/write_fault_page. Test: `xlat_rt_test`
   `test_regression_failed_protect_makes_page_volatile_not_watched`, `..._failed_restore_faults_instead_of_retrying`.
5. **Both views of user memory agree.** The low view (the kernel's) and the guest view (translated code's) map the same
   memfd with the same rights. Every map, unmap and protect either succeeds in both or leaves both as they were (or
   PROT_NONE). Otherwise the nucleus stops (`nu_die`). Enforced: `nucleus/nucleus.c` nu_map_user/nu_unmap/nu_fill,
   `nu_xlat.c` h_protect. Test: `tests/nucleus_map_test.py`.
6. **Decommitted memory reads zeros on its next commit.** A failed discard stops the kernel (lxwin32.cpp, exit 70)
   instead of exposing the old process's bytes. On a Linux without madvise, kernel-side ranges get fresh anonymous pages.
   Test: `nucleus_map_test` `regression_kernel_discard_without_madvise_zeroes`.

## Persistent store

7. **One writer per store directory.** The first process takes an exclusive flock on `<store>/writer.lock`. Any other
   runs with persist off. Enforced: `nucleus/nu_store.c` nu_store_writer_lock. Test: `tests/nu_store_test.py` WriterLock.
8. **A unit is used only by code that produced it under the same rules.** Unit names carry the emitter code version
   (`XB_A64_CODE_VERSION`) and the option tag (`eopts`, incl. `XU_EOPTS_LAZY`/`XU_EOPTS_ROMLAZY`). Any change to emitted
   code or to what a record holds bumps one of them. Test: `xlat_unit_test`, `xlat_unit_reloc_test`.
9. **Only code-ro bytes inside one module are stored.** No one-shot, self-checking or dead block, and no block from a
   watched or volatile page. Enforced: `rt/xr_rt.c` fill().

## Cost bounds

10. **A flush costs what was touched.** `reset_maps` visits only pages `watch()` moved since the last reset (the
    `ptouch` bitmap). Test: `xlat_rt_test` (flush cases). [doubt] Pixel flush time: the "longest stalls" line.
11. **Store eviction scans the directory once per budget crossing,** down to 9/10 of the budget. A store still full
    after that refuses appends for the rest of the run. Enforced: `nucleus/nu_store.c` nu_store_reserve.

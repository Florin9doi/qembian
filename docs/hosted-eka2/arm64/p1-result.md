# hosted-arm64 P1: the portable kernel (result, 2026-12-01)

Exit criterion (plan section 10): the `t_*` and `nk_*` tests pass natively on arm64 in the VM with Linux built without
`COMPAT`; the ARM32 build unchanged and all of htest green. **Met.** [verified]

## What was done

| Piece | Where | Commit |
|---|---|---|
| The nucleus: LP64 static PIE, reserves `[mmap_min_addr, 4 GB)`, loads the ILP32 kernel image, low-memory placement as host calls (page bitmap), one-file executable (nucleus + image + trailer) | `src/hosted/nucleus/` | 0abdae93 |
| `rt/` split by CPU: `rt/arm` (moved unchanged), `rt/a64` (generic syscall table, 64-bit Linux structures, memory through the nucleus, `tpidr_el0`/`cntvct_el0`, the one libgcc helper) | `src/hosted/rt/` | 0abdae93, e005e5ff |
| Platform layer split by CPU: every ARM piece moved under `arm/` unchanged; the generic files reach the CPU only through `lxcpu.h` | `src/hosted/nkern/linux/{arm,a64}/`, `src/hosted/kernel/linux/{arm,a64}/` | 8acc5650 |
| arm64 platform: thread record in `tpidr_el0`, diversion hook and exception trampoline restoring every register (resume through x18), the arm64 exception record, `TExcTrap` as an arm64 setjmp | `nkern/linux/a64/`, `kernel/linux/a64/` | 22f337d6 |
| `htest --arch a64`: GCC 14 `-mabi=ilp32` build of the generic EPL nanokernel + the Linux platform, the VM kernel without COMPAT (`scripts/build-hosted-kernel.sh --nocompat`); ARM-only tests marked `// htest-arch: arm` | `tools/hosted/htest.py` | 0abdae93 … 22f337d6 |

(The P1 commit was amended once to take out two files of another session; its hash is 22f337d6.)

## Numbers [verified]

| | VM without COMPAT (cortex-a55, TCG) | Pixel 3a (64-bit process, the 808 running beside it) |
|---|---|---|
| arm64 tests | 16/16 (`nk_basic`, `nk_exitrace`, `nk_fault`, `nk_idle`, `nk_kill`, `nk_lxsuspend`, `nk_exc64`, `nk_lxinit64`, `t_checkcost`, `t_crossing`, `t_ctors`, `t_hello`, `t_map`, `t_shared`, `t_thread`, `t_time`); `--matrix` 1/2/4 CPUs + `-cpu max`: 56/56 (before the two a64 twins) | 16/16 |
| ARM32 htest | 35/35, matrix of the platform tests 44/44 | (not run: the owner's phone process uses the ARM32 build) |
| one kernel -> nucleus crossing | 30 ns | 6 ns |
| futex hand-over (4 threads) | 12-15 µs | 10-17 µs |

Not built for arm64 in P1 (outside the exit criterion; compile-only probe of the kernel layer for the 808): 46/47 generic
kernel sources, 11/12 memory model, 3/4 kernel platform, 11/11 board, 32/32 built-in modules compile. The three that do
not: `kernel/array_eabi.cpp` (ARM EABI array helpers, [inferred] not needed), and `mcodeseg.cpp` / `kplat.cpp` calling
`SYS_ARM_cacheflush` (the code-change hook that becomes `Guest::Invalidate`, P2).

## Decisions made in P1 (recorded in hacks.md)

- x18 is reserved process-wide (`-ffixed-x18` for kernel, `rt`, nucleus): the diversion and exception stubs resume
  through it, because arm64 cannot load pc (or sp) from memory. The translator must not use x18 either.
- The kernel and `rt` are `-mgeneral-regs-only`: kernel code never touches FP/SIMD, so the stubs save only x0-x30 and
  NZCV, and later the guest's VFP state can live in host vector registers across kernel calls. Cost: one libgcc helper
  (`__popcount{s,d}i2`) now provided by `rt/a64`.
- The exception record (`TWin32ExcInfo`) carries the native arm64 registers on a64 (`iX[31]`, `iSp`, `iPc`, `iPstate`);
  guest (ARM) exceptions will build their own ARM-shaped record from the guest context (P2).
- `HostedEnterUser` on arm64 faults with a clear message: there is no user-mode engine until P2/P3.
- Tests that are ARM by nature (they execute ARM instructions or ARM TLS registers) are marked and stay ARM-only;
  `nk_exc` and `nk_lxinit` got arm64 twins.

## Open doubts (also in hacks.md, P1)

- [inferred] A diversion never lands on a thread inside a nucleus call (the nucleus lock): diversions hit threads outside
  the kernel or at kernel exit, and only kernel code calls the nucleus. A test that kills a thread while it spins in a
  host call would turn this into [verified] (P2, with `Guest::Enter`).
- [doubt] `nk_sa` (Symbian's standalone nanokernel suite, SLOW) is not built for arm64 yet.
- [doubt] the kernel layer (`kn_*`) on arm64 needs the user-mode engine to be meaningful beyond `kn_board`/`kn_modem`;
  linking it is the first step of P2.

## What P2 should watch

1. **User stacks into user memory** (plan 3.3): required by the translator's access boundary at 0xC0000000 (P0.6); today
   user threads run on host stacks above 0xD0000000.
2. **The native engine executes less than the phone** (P0.6): heap/data/thread-stack code faults on hosted and runs on the
   phone. Re-fitting the native engine to `guest/` is the moment to give user data PROT_EXEC (or to accept it).
3. **`IMB_Range` and code loading** (`SYS_ARM_cacheflush` in `kplat.cpp`, `mcodeseg.cpp`) are the first `Guest::Invalidate`
   / `Guest::CodeLoaded` call sites; they are also what keeps the kernel layer from compiling on arm64.
4. **Guest exceptions** need an ARM-shaped `TArmExcInfo` from the guest context; the native arm64 record must not leak
   into user-visible exception data.
5. **The decoder's target** is the P0.2 census (`build/hosted/arm64/census-*.json`), including the user-mode
   `msr cpsr_fsxc` of every EXE's entry stub and RVCT's switch helper tables.
6. **The access check's price** (P0.6) is decided in P3 on measured translated code; P2's IR should keep a memory
   access's base, offset and access kind visible so elision and store-only checking stay possible.
7. Keep `HostedExecCall` (vectors.cpp) as the one exec entry: the translator's `svc` lowering calls it.

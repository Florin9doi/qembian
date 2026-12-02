# hosted-arm64 P0: facts (2026-12-01)

The assumptions of `plan.md` tested before anything is built on them. Markers: [verified] measured or read here,
[inferred] reasoning, [doubt] open. Each section ends with what it changes in the plan.

## What changed in the plan, and why

No decision of the plan is contradicted. Edits to `plan.md` (each marked "P0" there):

| Plan section | Change | Why (evidence below) |
|---|---|---|
| 2 | the kernel-side binary doubt is closed | P0.3 B1: images without a hosted build are refused, never run |
| 3.1 | libgcc doubt closed; ILP32 build rules added (`-ffreestanding`, `-mno-outline-atomics`, `size_t` = `unsigned int`, `-fpermissive` for `operator new`, `__declspec` prefix, no `naked`) | P0.1: no ILP32 libgcc exists and none is needed; the `<stdint.h>` and `size_t` traps |
| 3.1 | "every shared structure keeps its layout" is now measured | P0.5: 931 types, 0 differences |
| 3.2 | the nucleus places all low memory (page bitmap, host calls); every signal frame below 4 GB; one combined executable; the crossing convention and its cost (6 ns) | P0.1 on the VM without COMPAT and on the Pixel 3a |
| 3.4 | boundary 0xC0000000 (not 0xC6000000); execution from any readable user page (no XN on the phones); the check's price measured, above the threshold: the mechanism is chosen in P3 among written alternatives | P0.6 on the N95 and 808 boards, t_access, t_checkcost on the Pixel |
| 5.1 | qemu-arm is no baseline, only an instruction oracle | P0.4 |
| 4 | the guest instruction set confirmed (no Thumb-2/NEON/ARMv7-only reached); census corners listed (user-mode `msr cpsr_fsxc` in every EXE, ldrex b/h/d, SWP, CP15 reads, RVCT switch helper tables) | P0.2 |
| 13 | new risk: the access check's cost on in-order cores | P0.6 |

New items for later phases (also in `hacks.md`): user stacks must move into user memory before the boundary check
works (P2, already planned in 3.3); the native engine does not execute code from heap/data pages while the phone
does (P2 fidelity item); the decoder's coverage target is the P0.2 census (`build/hosted/arm64/census-*.json`).


## P0.1 nucleus spike: 64-bit loader, ILP32 image, threads, futex, signals, the crossing

Built and run 2026-12-01. Code: `src/hosted/nucleus/` (`nucleus.c`, `start-a64.S`, `nu.h` = the table both sides
include), `src/hosted/rt/a64/` (the ILP32 runtime), test `src/hosted/tests/a64/t_crossing.c`, run by
`htest.py --arch a64 t_crossing` (VM kernel `scripts/build-hosted-kernel.sh --nocompat`). The test file is one
executable: nucleus + ILP32 image + trailer (`htest.py combine`), so a device needs one file.

| Result | Where | |
|---|---|---|
| 30/30 checks pass in the VM whose Linux has **no `CONFIG_COMPAT`** (cortex-a55, TCG, Linux 6.18) | `htest --arch a64` | [verified] |
| 30/30 on the **Pixel 3a** (pmOS, Linux 7.2.3-sdm670, 52-bit VA), 3 runs of 3, with the 808 running beside it | ssh, /tmp | [verified] |
| reservation `[vm.mmap_min_addr, 4 GB)` in one `PROT_NONE` `MAP_FIXED_NOREPLACE` mapping, address checked; `mmap_min_addr` = 0x1000 in the VM (allnoconfig default) and on the Pixel, 0x10000 on this PC | nucleus.c | [verified] |
| the static PIE nucleus loads high (Pixel: 0xffff_a…_…, ASLR); with every pointer of the table computed at run time it has **no relocations at all** (the self-relocator for RELA/RELR is there for later) | readelf | [verified] |
| ILP32 image (ELF32, `EM_AARCH64`, `ld -m aarch64linux32`) loaded at 0xD0000000 by the nucleus | | [verified] |
| crossing ILP32 -> LP64 (`nu_call7`: function + 7 64-bit arguments, all in x0-x7), LP64 -> ILP32 callback, 64-bit argument/result: callee-saved x19-x28 and d8-d15 survive | t_crossing | [verified] |
| a signal **during** the crossing: 350 of 351 SIGUSR2 arrived while the thread executed 64-bit nucleus code; the ILP32 handler ran on the low stack, read the arm64 frame, made its own crossing, and the 64-bit code's registers were intact in every round | t_crossing | [verified] |
| cost of one crossing (a trivial host call): **6 ns** on the Pixel 3a, 31 ns under TCG | t_crossing note | [verified] |
| raw clone threads + futex baton, 2000 hand-overs on 4 threads, never two running: 14-17 µs per hand-over on the Pixel (808 running), 15 µs under TCG (ARM32 `t_thread`: 17 µs under TCG) | t_crossing note | [verified] |

Facts the spike established:
1. **libgcc**: GCC 14.4 (SUSE cross) has no ILP32 multilib: `libgcc.a` is LP64 only [verified: `-print-multi-lib`].
   The ILP32 kernel needs **no** libgcc helper: 50 generic kernel sources compiled with `-mabi=ilp32` reference no
   `__*di3`, `__aeabi_*` or unwinder symbol (64-bit division is native) [verified: `nm -u`]. One exception, by default:
   **outline atomics**. SUSE's aarch64 GCC defaults to `-moutline-atomics`; `atomics.cpp` then calls 96
   `__aarch64_cas*/swp*/ldadd*` helpers from libgcc [verified]. `-mno-outline-atomics` (LL/SC) or `-march=armv8.1-a`
   (LSE; the Pixel's A75/A55 and the VM's cortex-a55 have it) makes them inline [verified]. Chosen for now:
   `-march=armv8-a -mno-outline-atomics`.
2. **`<stdint.h>` trap**: without `-ffreestanding`, `-mabi=ilp32` takes `<stdint.h>` from the LP64 sysroot and
   `uint64_t` becomes `unsigned long` = **4 bytes** [verified: sizeof]. Every ILP32 compile is `-ffreestanding`;
   `nu.h` asserts its layout so a wrong header set fails the build.
3. **`size_t`**: GCC's ILP32 `size_t` is `unsigned long` (4 bytes), ARM EABI's and Symbian's (`dla.h`, `symcpp.h`)
   is `unsigned int`. Same size, different C++ type: `operator new(TUint)` is rejected ("takes type size_t") and
   `memcpy` declarations conflict [verified]. The hosted runtime typedefs `size_t` as `unsigned int` (rt/a64/hrt_cpu.h);
   `operator new` needs `-fpermissive` (an error turned into a warning; the kernel defines and uses its own operator
   new consistently) [inferred: correct, P1 links and runs it]. With that, 52 of the 53 generic kernel sources
   compile; `kernel/array_eabi.cpp` (the ARM EABI `__aeabi_vec_*`/`__cxa_vec_*` helpers) does not, and is
   [inferred] not needed on arm64 (P1 decides at link time).
4. **`__declspec`**: gcce.h's `EXPORT_C`/`IMPORT_C`/`NONSHARABLE_CLASS`/`__NORETURN__` use `__declspec(x)`; GCC on
   ELF rejects it. A prefix included **before** gcce.h (gcce.h includes symcpp.h itself) maps
   `__declspec(x)` -> `__hosted_declspec_##x` (noreturn -> attribute, dllexport/dllimport/notshared -> nothing)
   [verified: the 52 sources compile].
5. **Linux ABI for ILP32 callers** [verified in Linux 6.18 source and by the test]: arm64 selects
   `CLONE_BACKWARDS`, so `clone(flags, sp, ptid, tls, ctid)` has the ARM32 argument order; the generic syscall
   table (no `mmap2`, `open`, `fork`, `SYS_ARM_*`); structures with pointers, longs or times need explicit 64-bit
   layouts: `sigaction` {handler, flags, restorer, mask: 4 x u64}, `stack_t` {u64 sp, int flags, u64 size},
   `timespec` {s64, s64}, `siginfo` (`si_addr` at offset 16, 64-bit), `ucontext`/`sigcontext` (x0-x30, sp, pc,
   pstate, then 4 KB FP/SIMD records, 16-aligned); a 32-bit affinity mask is refused (size must be a multiple of 8)
   [inferred from the source, P0.3]; 32-bit register arguments have unspecified upper halves (AAPCS64), so the
   syscall stub zero-extends and the clone stub masks sp to 16.
6. **Memory below 4 GB is the nucleus's to place.** With the whole low 4 GB reserved, Linux would put any
   `mmap(0, …)` above 4 GB. The nucleus keeps a page bitmap of the low 4 GB (128 KB) and serves the kernel's
   `map`/`unmap` host calls: anywhere = top-down in `[image end, 0xffff0000)` (as Linux's 32-bit layout did, under its
   stack), `MAP_FIXED` inside the reservation, `MAP_FIXED_NOREPLACE` checked against the bitmap, unmap = back to
   `PROT_NONE` (never a hole). One 4 KB-page `query` call already answers "is this page mapped" (a first piece of
   `Guest::QueryPage`, plan 3.4).
7. **Every signal frame must land below 4 GB**: the handlers are ILP32 code and read the frame through 32-bit
   pointers. Kernel threads run on low stacks (nucleus-allocated), so this holds for them [verified: 351 of 351].
   Rule for later: any host thread of the nucleus or translator that runs on a high stack blocks the kernel's
   signals, or has a low alternate stack [inferred].
8. arm64 Linux is entered with 64-bit addresses in x1/x2 for the handler; they are below 4 GB, so the ILP32 handler
   reads them as pointers unchanged [verified].
9. TLS: ILP32 code may keep the thread record in `tpidr_el0` (user-writable with `msr`), replacing ARM's TPIDRURO
   + `set_tls` [inferred; P1]. The guest's TPIDRURW becomes a field of the guest context (P2), not a host register.

Changes to the plan: section 3.2 (process shape) gains the allocator, the signal-frame rule and the toolchain
flags; nothing in the design changes. See "What changed in the plan".

## P0.5 layout manifest: shared structures, ARM32 against ILP32

Tool `tools/hosted/arm64/layout_manifest.py` (tests: `tests/hosted_arm64_layout_test.py`, 10 tests). Header-only
translation units compiled with full debug types by the ARM32 compiler of htest (clang, `armv7a-linux-gnueabihf`, the
kernel's flags) and by GCC 14 `-mabi=ilp32` (the ILP32 kernel's flags); `llvm-dwarfdump` gives every struct, class
and union with its size, base offsets and every member's offset (bit-fields by bit); compared by qualified name.
Three units: **user** (46 user-side API headers: e32*, u32*, d32*: descriptors, RMessage2, TRequestStatus,
SThreadCreateInfo, HAL/driver capability packages, TRawEvent, ...), **kernel** (nkern.h, kern_priv.h, kernel.h,
kpower/kbma/klib/sproperty/sshbuf, the driver headers our modules use), **board** (the modem core, CCPU, light and
host-bridge device structures, the host-bridge protocol shared with our stand-ins).

| Unit | Types in both | Differ | By design | Only one side |
|---|---|---|---|---|
| user | 452 | **0** | `__va_list` | 1 / 12 template instances one compiler happened to emit (`TLitC<n>`, `RSimplePointerArray<…>`) |
| kernel | 459 | **0** | `__va_list`, the runtime's per-CPU Linux structures (`hucontext`, `hsigcontext`, `hsiginfo`, `htimespec`) | 1 / 7 (same kind) |
| board | 20 | **0** | as kernel | 1 (`max_align_t`: 8-aligned on ARM, 16 on arm64; not used in any structure) |

[verified, 2026-12-01]. Every structure the kernel shares with the user side, with drivers or with the device models
has the same size and the same member offsets under the ILP32 build. Plan section 3.1's central claim holds.

Details:
- `va_list` is 4 bytes on ARM EABI, 20 on arm64 ILP32 (the AAPCS64 structure). No structure has a `va_list` member
  (it would show as a size difference of the containing structure) [verified]. Variadic functions in the kernel
  are compiled by one compiler, so nothing crosses [inferred].
- `long double` is 8 bytes on ARM EABI, 16 on arm64 (the test sample shows it); no shared structure uses it [verified].
- Exec calls: `Dispatch` calls every handler as `TInt(*)(TInt, TInt, TInt, TInt)`. On arm64 a 64-bit argument would
  arrive in one x register, not in a register pair. None of the 314 execs in `execs.txt` takes or returns a 64-bit,
  floating-point or time value by value; 64-bit values go by pointer (`TimerAt`: the sym92 shim takes `const TInt64*`)
  [verified]. Personality shims: none by value [verified: personalities/*/patches].
- Two compiler spellings had to be normalized: the vtable pointer (`_vptr$X` clang, `_vptr.X` GCC) and template
  arguments (`unsigned long` vs `unsigned int`, `void *` vs `void*`). GCC needs `-femit-class-debug-always`, or it
  leaves out every class with virtual functions (a regression test pins it).
- Found on the way: `src/hosted/include/board/syborg_modem_env.h` declared `memcpy` & co. with `<stddef.h>`'s
  `size_t` (`unsigned long` under ILP32): it now takes `size_t` from `hrt.h` (fixed, P1 item done early).

Changes to the plan: none. Section 3.1 confirmed.

## P0.4 qemu-arm baseline (a cheap try)

`qemu-arm` (QEMU 11.1.3 linux-user, built from the pinned tarball: `build/hosted/qemu/build-user`,
`configure --target-list=arm-linux-user --disable-system --disable-tools`, ~3 min) running today's 32-bit hosted test
programs on the PC (x86-64), 2026-12-01 [verified]:

| Result | Tests |
|---|---|
| pass | `t_hello`, `t_ctors`, `t_swp`, `t_tls`, `t_unaligned`, `nk_lxinit`, `nk_exc` (signals, ARM/Thumb faults and the exception record work) |
| SIGILL at the first generic-timer read (`mrc p15, 0, r0, c14, c0, 0` = CNTFRQ; also with `-cpu max`): linux-user mode does not give EL0 the generic timer | `t_thread`, `t_time`, every `nk_*` that starts the nanokernel (`FastCounterInit`), `kn_board`, `kn_modem`, `kn_devlock` |
| ENOSYS (-38): seccomp and `process_vm_readv` are not emulated | `t_svc`, `nk_exec`, `nk_svcwin` (the exec trap), `t_shared` |
| a fixed mapping of 0x40000000-0x80000000 refused (qemu-arm's own guest-space reservation) | `t_map` |

Verdict: the whole 32-bit process does not run under `qemu-arm` as it is; making it run would mean changing the
runtime (time through `clock_gettime`, no seccomp trap, no `process_vm_readv`) for a slow baseline nobody needs: the
plan's baseline is the native engine on the Pixel and in the VM. Not pursued. `qemu-arm` stays what plan section 8 uses
it for: an **instruction-level oracle** on the PC (small freestanding programs: the passing tests above show signals,
SWP, unaligned accesses and TLS registers behave). [inferred: enough for instruction tests; P2 checks it against the
native engine on the encodings of the P0.2 census.]

Changes to the plan: none (P0.4 was a try; section 5.1's mention of TCG as "only the zero-cost baseline" is now
"not a baseline at all without runtime changes").

## P0.6 access probes: what user code may touch, on the phone's MMU and on the native engine

Probes: `src/n95apps/accprobe` (a user EXE; each probe in its own thread, the thread's exit logged) on the QEMU Syborg
board (our ARM EKA2 kernel with the phone's memory model on QEMU's ARM11 MMU), sydb sessions of my own from the
N95 and 808 seeds; `src/hosted/tests/t_access.c` (the same probes on mappings with the hosted memory model's
protections, in the htest VM: the native engine) [verified 2026-12-01]:

| Probe | N95 board (multiple model, ARM1136) | 808 board (flexible model, ARM1176) | native hosted engine |
|---|---|---|---|
| user read of kernel data (0xC8000000) | KERN-EXEC 3 | KERN-EXEC 3 | **succeeds** |
| user write of kernel data | KERN-EXEC 3 | KERN-EXEC 3 | **succeeds** (silent kernel corruption possible) |
| execute from a heap page | runs | runs | **SIGSEGV -> panic** |
| execute from the stack | runs | runs | runs on the main thread's stack only (executable GNU_STACK); nanothread stacks are plain RW mappings [inferred: fault] |
| execute from the EXE's .data | runs | runs | fault [inferred from the heap case: same RW protection] |
| execute from a `CreateLocalCode` chunk | runs | runs | runs (RWX chunk, P0.3 B2) |
| write to the EXE's own loaded code | KERN-EXEC 3 | KERN-EXEC 3 | fault (R-X after load) |
| ROM read | ok | ok | ok |
| unmapped read / jump | KERN-EXEC 3 | KERN-EXEC 3 | fault |

Facts:
1. **No XN for user data on either memory model** [verified, both boards]: the phone executes user code from any
   readable user page (heap, stack, static data). The plan's [doubt] (3.4: "what each memory model sets") is
   settled: "executable for the guest" = "readable by the guest" for these phones.
2. **The native engine is stricter than the phone for execution**, not looser: arm64 Linux sets
   `READ_IMPLIES_EXEC` for a 32-bit process only when the ELF has *no* `GNU_STACK` header
   (`compat_elf_read_implies_exec`: `stk == EXSTACK_DEFAULT`); our image has an explicit RWE one, so only the main
   stack is executable, and heap/data/nanothread-stack pages are not [verified: personality 0, t_access]. The P0.3
   reading ("every readable page executes today") was wrong. Code that runs from a heap or data page works on the
   phone and dies on the hosted build: a fidelity bug of the native engine [doubt: does any ROM code do it? the
   P0.2 census and the boot logs would show it; fix in P2 by giving user data mappings PROT_EXEC, or accept since
   the translator replaces it].
3. **The native engine lets user code read and write all kernel memory** [verified]: the gap plan 3.4 closes.
4. **What the memory model can report per page today: nothing per page** (P0.3 B2): protections are applied per
   chunk / code segment with mprotect and not recorded. The nucleus now keeps a mapped/reserved bit per 4 KB page
   (`nu_table.query`, P0.1); `Guest::QueryPage` (P2) must add the guest's rights from the memory model's chunk and
   code-segment lists (user/kernel, read/write, code). [inferred: a walk over chunks is enough for faults and
   translation-time checks, both slow paths.]
5. **One boundary works, at 0xC0000000** [verified: mmboot.h of the multiple model; hosted memmodel constants]: the
   phone's kernel-only space is 0xA0000000 (RAM drive) and everything from 0xC0000000 (super page, page tables, I/O
   0xC6000000, kernel data 0xC8000000-0xC9200000, kernel sections up to 0xFC000000). The hosted memory model maps
   nothing user-visible at 0xA0000000-0xC0000000 (so an access there is an unmapped-page fault anyway), and its
   kernel-side "anywhere" allocations (RAM drive, host stacks, records) land above the kernel image
   (0xD0000000+). So the translator's check is one unsigned compare against 0xC0000000, provided the hosted user
   side never gets a mapping at or above it [doubt: today user threads run on host stacks allocated anywhere
   (above 0xD0000000); plan 3.3 moves user stacks into user memory in P2, which this boundary requires].
6. **Price of the check** (`src/hosted/tests/a64/t_checkcost.c`, Pixel 3a, best of 7, a loop with 2 accesses in 6
   instructions, the densest shape) [verified]:

   | Core | plain | `cmp`+`b.hs` before every access | one check per base value (store reuses the load's) |
   |---|---|---|---|
   | Cortex-A55 (cpu 0) | 1.18 ns/access | +50 % (+0.59 ns) | +24 % |
   | Cortex-A75 (cpu 6) | 0.50 ns/access | +66 % (+0.33 ns) | +49 % |

   About one cycle per check on the A55, two thirds of one on the A75. Real ARM code has fewer accesses per
   instruction (roughly 1 in 3), many through sp, and loads of literal pools from ROM (provably in range):
   [inferred] +10-20 % on real code with checks on every remaining access, +3-6 % with checks on stores only. Either
   way it is **above "a few percent"**, so by plan 3.4 the alternatives are written down before choosing (below).

Alternatives (for the P3 decision, measured then on real translated code; nothing here is chosen yet):
- **Stores only** (`access=checked-stores`): integrity (no silent kernel corruption) for about a third of the price;
  a user *read* of kernel data then succeeds silently instead of KERN-EXEC 3 (a fidelity gap, not a safety one).
- **Elision** (applies to every variant): one check per base register value per block; sp checked once per block
  (sp changes only by small constants between checks, with a guard gap above the boundary); literal-pool loads from
  read-only translated pages need none.
- **Hardware keys where they exist**: x86-64 PKU (protection keys, for P7) and arm64 POE (ARMv8.9/9.4, Linux pkeys on
  arm64 since 6.12) make kernel pages inaccessible to user code for the cost of one register write per kernel entry
  and exit. The Pixel 3a (A75/A55, ARMv8.2) has neither [inferred from the core generation].
- **Separate address spaces** (one Linux process per Symbian process, future.md 4) enforce it for free but are a
  different project.
- `access=trusted` stays the A/B mode (plan 3.4), never the product default without an owner decision.

Changes to the plan: 3.4 boundary 0xC6000000 -> 0xC0000000 (one compare; requires user stacks in user memory, which
3.3 already plans); "execute only from pages reported executable" -> "from any page the guest may read" (no XN on
these phones); the price is measured (worst case) and above the threshold, so 3.4's alternative path is now the
expected one: the decision is moved to P3 with these options. The native engine's execution strictness is a new
fidelity item for P2.

## P0.3 assembly and ARM32 assumptions

Static reading, 2026-12-01 (no runs). Scope: everything `tools/hosted/htest.py` compiles into the hosted kernel and
its tests. Categories: `move-arm` (ARM32-only, moves under `arm/` unchanged), `needs-a64` (needs an arm64 twin),
`linux-abi` (a Linux structure or syscall that differs for a 64-bit Linux called from ILP32 code), `guest-semantics`
(touches guest ARM state: goes behind `guest/` in P2), `portable`, `host-program`. Lines = rough a64 work.
Toolchain facts checked with a probe (`aarch64-suse-linux-gcc` 14.4 `-mabi=ilp32`) [verified]: `__declspec(...)` is
a hard error; `__attribute__((naked))` is ignored with a warning; `sizeof(size_t)` = `sizeof(long)` = 4,
`sizeof(va_list)` = 20 (ARM32: 4), `_Alignof(long long)` = 8.

### A. Census

**rt/ (runtime)**

| file:lines | what | category | a64 lines |
|---|---|---|---|
| rt/start.S:1-39 | `_start`, `hclone_raw` (`svc`, r7=120 clone, child calls fn), `hrt_restorer` (r7=173) | needs-a64 (`_start` becomes the nucleus hand-off) | ~40 .S |
| rt/hrt.h:17-24 | `SYS_*` = ARM EABI numbers (`mmap2` 192, `clone` 120, `futex` 240, ...), `SYS_ARM_cacheflush/set_tls/get_tls` | linux-abi (arm64 uses the generic table; no `mmap2`, no `SYS_ARM_*`) | ~40 (per-CPU table header) |
| rt/hrt.h:27-39 | `hsys6`: `svc #0` with r0-r5, r7 | needs-a64 (`svc #0`, x0-x5, x8; arguments zero-extended to 64 bits) | ~15 |
| rt/hrt.h:48 | `hftruncate` = `ftruncate64` (194) with the EABI register-pair argument | linux-abi (arm64 `ftruncate` 46, one 64-bit argument) | 2 |
| rt/hrt.h:79,90; hrt.c:158 | futex timeout / `clock_gettime` with `struct { int32 s, ns; }` | linux-abi (64-bit `timespec` = 2 x int64) | ~10 |
| rt/hrt.h:101-122 | `hsigcontext` / `hucontext` / `hsiginfo` in the ARM compat layout | linux-abi + needs-a64 (arm64 `ucontext`: 8-byte `uc_flags`/`uc_link`, 24-byte `stack_t`, sigmask padded to 128, 16-aligned `mcontext` with `fault_address`, `regs[31]`, `sp`, `pc`, `pstate`; `si_addr` 64-bit at offset 16) | ~60 |
| rt/hrt.c:35-43 | `__aeabi_memcpy*`/`memset*`/`memclr*` | move-arm (AArch64 compilers never call them) | 0 |
| rt/hrt.c:57-99 | naked asm `__aeabi_uldivmod` / `__aeabi_ldivmod` | move-arm (A64 has `udiv`/`sdiv` for 64 bits) | 0 |
| rt/hrt.c:105 | `hmmap` through `mmap2` (offset >> 12) | linux-abi (arm64 `mmap` 222, byte offset) | 2 |
| rt/hrt.c:162-171 | `mrrc p15 CNTVCT`, `mrc p15 CNTFRQ` | needs-a64 (`mrs cntvct_el0` / `cntfrq_el0`) | ~6 |
| rt/hrt.c:199-204 | `rt_sigaction` struct `{handler, flags, restorer, mask[2]}` (all 32-bit) | linux-abi (arm64: 8+8+8+8 bytes; `SA_RESTORER` exists on arm64 [inferred]) | ~10 |
| rt/hrt.c:212-229 | seccomp filter, `AUDIT_ARCH_ARM` 0x40000028, IP range of the stub block | move-arm (native engine only; plan 3.2: no seccomp) | 0 |
| rt/hrt.c (printf) | `hvsnprintf(va_list)` | portable | 0 |

**nkern/linux**

| file:lines | what | category | a64 lines |
|---|---|---|---|
| hosted_prefix.h:6 | `__crash()` = `.inst 0xe7ffdeff` | needs-a64 (`udf #0` / `brk`) | 1 |
| hosted_prefix.h:8 | `__chill()` = `yield` | portable (same mnemonic in A64) | 0 |
| hosted_prefix.h:10 | `EXC_TRAP_CTX_SZ 10` (r4-r11, sp, lr) | needs-a64 (x19-x30, sp, d8-d15: ~42 words; `TExcTrap` grows, kernel-internal [inferred]) | 1 |
| lxhost.cpp:113-125 | `LxSelf` = `mrc TPIDRURO`; `LxSetSelf` = `SYS_ARM_set_tls` | needs-a64 (`mrs/msr tpidr_el0`; the nucleus must not use TPIDR_EL0 itself) | ~6 |
| lxhost.cpp:145-160, 363-440 | Suspend/Fault/Quit/Dump handlers read `mc.pc/lr/sp/cpsr` | needs-a64 (host context printing and parking) | ~30 |
| lxhost.cpp:212-312 | code probes: writes ARM/Thumb UDF into guest code, emulates a Thumb `push`, `mprotect` RWX, `SYS_ARM_cacheflush` | guest-semantics (becomes a translator breakpoint) | 0 kernel |
| lxhost.cpp:321-360 | `EmulateArm11` (CLZ with SBO bits, condition check on `cpsr`) | move-arm (the decoder handles it) | 0 |
| lxhost.cpp:490-493 | `sigaltstack` struct `{void*, int, uint}` (12 bytes) | linux-abi (arm64 `stack_t` 24 bytes) | 3 |
| lxhost.cpp:503, 524 | `sched_getaffinity/setaffinity` with a 4-byte mask | linux-abi (a 64-bit Linux wants the length a multiple of 8 [inferred: kernel/sched/syscalls.c]) | 4 |
| lxhost.cpp, nkhost.cpp, hprof.cpp | raw numbers: `sigaltstack` 186, `setitimer` 104, `sched_*affinity` 241/242, `prctl` 172 | linux-abi (numbers; covered by the per-CPU table) | - |
| hprof.cpp:18-19, 34 | sample = `mc.pc` + Thumb bit from `cpsr`; `setitimer` with 4 x int32 | needs-a64 (~5) / linux-abi (`itimerval` = 4 x int64) | ~8 |
| ncthrd.cpp:116-130 | `DivertHook` asm (push r0-r12, `mrs apsr`, calls, `ldr pc`) | needs-a64 (the hook stays: plan 3.3 diversions keep the Win32 model) | ~30 |
| ncthrd.cpp:143-153 | `ApplyDiversion`: edits the parked context's `pc`, Thumb bit, IT bits | guest-semantics (Thumb part) + needs-a64 (host `pc` edit) | ~10 |
| ncthrd.cpp:245-262, 286-338 | `HostedExcTrampoline` asm; `HostedNThreadException` builds `TWin32ExcInfo` from the ARM signal context on the faulting stack | guest-semantics (user faults: from the guest context, `Guest::Exception`) + needs-a64 (kernel-side faults under a `TExcTrap`) | ~40 + guest/ |
| vectors.cpp:195-205 | SIGSYS `ExecTrap` (decodes ARM/Thumb `svc`) | move-arm | 0 |
| vectors.cpp:228-310 | `HostedExecDirect(B)`, `HostedExecBTrace(B)` asm | move-arm (xlat calls `Dispatch` directly) | 0 |
| vectors.cpp:330-442 | EUSER stub patching (writes ARM words), trampolines RWX at 0x7ff00000, `SYS_ARM_cacheflush`, seccomp set-up | move-arm | 0 |
| vectors.cpp:13-18 | `Dispatch`: handler cast to `TInt(*)(TInt,TInt,TInt,TInt)` | portable under ILP32 while no exec handler takes or returns a 64-bit value by value [inferred: no `TInt64` by-value parameter found in `class ExecHandler`; P0.5 confirms] | 0 |
| atomics.cpp, ncsched.cpp, ncutils.cpp, ncglob.cpp, nkhost.cpp (rest) | `__atomic_*` builtins, scheduler | portable (but see outline atomics below) | 0 |

**kernel/linux, memmodel/linux, nkern/nksa**

| file:lines | what | category | a64 lines |
|---|---|---|---|
| kplat.cpp:311 | `Cache::IMB_Range` -> `SYS_ARM_cacheflush` | guest-semantics (`Guest::Invalidate`) | ~3 |
| kplat.cpp:388-412 | `HostedTrapRestore` asm; `__NAKED__` `TExcTrap::Trap` x2, `TIpcExcTrap::Trap` (`stmia r4-r11, sp, lr`) | needs-a64 (a `.S` file: GCC ignores `naked` on aarch64 [verified probe]) | ~30 |
| kplat.cpp:445-490 | `Kern::SafeRead/Write` on `TKernExcTrap` | portable (rides on the trap above) | 0 |
| kplat.cpp:328-340 | `umemget/kumemget/...` = `memcpy` | portable | 0 |
| kplat.cpp:650-720 | `HostedEnterUser` asm: TPIDRURW `mcr`, thread data + creation block on the host stack, 0x29 fill, `bx entry` | guest-semantics (`Guest::Enter` in C++) | ~60 guest/ |
| kplat.cpp:808 | exception print with `cpsr` from `TWin32ExcInfo` | portable | 0 |
| kthreadname.cpp:43 | `prctl(PR_SET_NAME)` | linux-abi (number only) | - |
| mcodeseg.cpp:139, 362-363 | RAM code region RWX during load, then `SYS_ARM_cacheflush` + `mprotect R-X` | guest-semantics (`Guest::CodeLoaded`; the host needs no exec permission under xlat) | ~5 |
| mcodeseg.cpp:71, 92-93; mlocal.cpp:74; lxwin32.cpp:39, 86; vectors.cpp:378; hboard.cpp:40 | `MAP_FIXED_NOREPLACE` at fixed addresses | linux-abi / process shape: fails inside the nucleus's `PROT_NONE` reservation; must become `MAP_FIXED` inside it (an allocator over the reservation) | ~30 |
| nkhost.cpp:96; lxhost.cpp:551, 605; hprof.cpp:27-29,60,61,125; kplat.cpp:880; mprocess.cpp:131, 221; mphys.cpp:36; hboard.cpp:258; hdisplay.cpp:209; hgl.cpp:606; lxwin32.cpp:40 (aAddr 0) | `hmmap(0, ...)`: Linux picks the address | linux-abi / process shape: a 64-bit Linux returns addresses above 4 GB; every such site must take memory from the low reservation | ~20 (one helper) |
| mprocess.cpp:126, mlocal.cpp:111 | `hftruncate` (memfd) | linux-abi (see rt) | - |
| mlocal.cpp:67, 527, 670; hboard.cpp:324, 336, 465-469; mphys.cpp:30; hdisplay.cpp:206; hmodem.cpp:433 | `fallocate` 352, `pread64/pwrite64` 180/181 with the EABI pad+pair, `_llseek` 140, `lseek` 19 | linux-abi (arm64: 47, 67, 68 with one 64-bit offset; no `_llseek`, `lseek` 62) | ~15 |
| other memmodel files | Win32 memory model through `lxwin32` | portable | 0 |
| nksa_hosted.cpp:25 | `mov %0, sp` | needs-a64 (`mov w, sp` does not exist; use `__builtin_frame_address` or a 64-bit operand) | 1 |

**variant/** (board services): all `portable` C++ except Linux structures/numbers, all `linux-abi`:
`hhostbridge.cpp:23-24` socketcall numbers 281-294 (arm64 198-209) and `:293` `timeval` as 2 x int32; `hhw.cpp:20`
`ioctl` 54 (arm64 29), `:163` `EVIOCSFF` encoded with the 44-byte 32-bit `ff_effect` (64-bit: 48, it holds a
pointer [inferred]), `:215` `input_event` with a 32-bit `timeval` (64-bit: 24 bytes); `hgl.cpp:148`
`process_vm_readv` with 32-bit `iovec` (64-bit: 16 bytes each); `hgl.cpp:30`, `hptr.cpp:58`, `hvariant.cpp:35`,
`hmodem.cpp:241` 32-bit `timespec`; `hmodem.cpp:198` `ioctl` 54 (TUNSETIFF value is the same); `hmodem.cpp:612`
`renameat` 329 (arm64 38). Open flags (`O_LARGEFILE` 0x20000, `O_CLOEXEC` 0x80000) are the same on arm64 [inferred:
arm64 keeps the ARM `fcntl.h` values]. ~40 lines.

**include/**: `u32exec.h:8-14` presents `__CPU_ARM` to the exec header only (declarations and numbers): portable
[inferred]. `board/*.h`, `execs.h`: portable.

**tests (src/hosted/tests)**: move-arm: `nk_aeabi.cpp` (`blx` with `__aeabi_*`), `nk_exc.cpp` (ARM code buffers,
CLZ fix-up), `nk_svcwin.cpp` (writes `svc`/`bx` words), `nk_exec.cpp` (asm), `t_swp.c`, `t_tls.c`, `t_svc.c`,
`t_unaligned.c` (rt tests of ARM behaviour). needs-a64: `nk_lxinit.cpp:30-42` (TPIDRURO/TPIDRURW, ~10),
`nk_lxsuspend.cpp:58` (`mc.pc`, 2). `romload.h:106-121` maps the core ROM RWX, reads it, then `mprotect R-X`:
guest-semantics (no host exec under xlat). The rest (`kn_*`, `nk_basic`, `nk_fault`, `nk_idle`, `nk_kill`,
`nk_rom`, `t_hello`, `t_map`, `t_shared`, `t_thread`, `t_time`, `t_ctors`): portable.

**Built-in kernel modules** [verified by grep for asm, `__NAKED__`, `__arm__`, `__CPU_ARM`, `__MARM__`, `__GCC32__`,
`__aeabi`, `long double`]: EPL `exstart.cpp`, `locmedia`, `medint`, `pipe` (`dpipe.cpp`), `ecomm` (`d_comm.cpp`; the
`.mmp` names no `.cia`); baseport `keyboard`, `pointer`, `serial`, `fb`/`lcd`, `mednvmemory`: no hits, portable.
Stand-ins (`src/standins/**`, 50 directories): only `__HOSTED__` register-access branches
(`_shared/iscpeer.inl:74`, `bridgedrv/bridgedrv.cpp:36`, `_shared/sybsnd.h:24`): portable.
`syborg_modem_core.c`, `syborg_ccpu.c` (`-DSYBMODEM_HOSTED`): no asm, `size_t`-clean, already built 64-bit inside
QEMU: portable.

**Personality patches** (`personalities/*/patches`, applied to `build/epocroot` by `scripts/setup-epocroot.sh`):
their `kernel/arm/*.cia` hunks (`cexecpers.cia`, `ckernel.cia`: `ldrt`/`strt` asm) are not compiled by the hosted
build; their C++ hunks (`sexecpers.cpp`, `sthread.cpp`, `execpers_map.h`) are generic code: portable. Patch 0009
edits `nk_cpu.h`, which the hosted build does not use (it has `nk_plat.h`) [inferred].

**Generic EPL sources** (`KERNEL_GENERIC`, `NKERN_GENERIC`) [verified by grep]: no inline asm, no `__NAKED__`.
`kernel_flags()` defines neither `__MARM__` nor `__CPU_ARM`, so the C++ branches are taken (`sutils.cpp:2739`,
`sutils.cpp:3675`, `sbtrace.cpp:523,747`, `bma.cpp:23`, `mem.cpp:201`). `array_eabi.cpp` defines `__aeabi_vec_*` in C++
(harmless; AArch64 code calls `__cxa_vec_*` or inlines). Portable. But the **headers** are not:
- `gcce/gcce.h:33-40,74-76,98-99`: `__declspec(dllexport|dllimport|notshared|naked|noreturn)` behind `EXPORT_C`,
  `IMPORT_C`, `NONSHARABLE_CLASS`, `__NAKED__`, `__NORETURN__`. Clang accepts them with `-fdeclspec -fms-extensions`;
  GCC for aarch64-linux rejects them [verified probe]. needs-a64 (toolchain): a hosted GCC prefix that maps
  `__declspec(x)` to attributes or nothing, ~20 lines; also `-fdeclspec`/`-fms-extensions` are clang-only flags.
- `gcce.h:190-191` `__EH_FNSTART` = ARM EHABI `.fnstart`: used only in `.cia` files [verified grep]: not reached.
- `va_list` is 20 bytes under ILP32 GCC [verified probe]: kernel-internal (`Kern::Printf`, `AppendFormat`); nothing
  passes a `va_list` across the kernel/user boundary [inferred].

**Host programs** (not in the kernel): `glserver/` (`glserver.c` + QEMU shim, a native aarch64 program) and
`init/init.c` (aarch64 PID 1 of the test VM; sets `abi.swp`/`abi.cp15_barrier` for the 32-bit kernel, which the
64-bit kernel will not need): host-program.

**Outline atomics** [inferred]: GCC for aarch64-linux turns `__atomic_*` into calls to libgcc's
`__aarch64_cas4_acq` etc. by default (`-moutline-atomics`, GCC 10+). The freestanding kernel has no libgcc: build
with `-mno-outline-atomics` (or provide the helpers in `rt/`). This is the first answer to plan 3.1's libgcc doubt.

**Totals** (rows/sites; a64 lines rough):

| category | sites | a64 work |
|---|---|---|
| move-arm | ~16 (vectors.cpp exec path + patching + trampolines, seccomp, `__aeabi_*`, `EmulateArm11`, 8 ARM tests) | 0 (moves to `arm/`) |
| needs-a64 | ~14 (start.S, `hsys`, counters, `__crash`, trap ctx size, TPIDR, signal handlers' context use, DivertHook, ApplyDiversion host part, kernel-side exception path, TExcTrap asm, nksa sp, 2 tests, `__declspec` prefix) | ~250 |
| linux-abi | ~45 sites in ~14 files (syscall numbers everywhere, `timespec`/`timeval`/`itimerval`, signal structs, `sigaction`, `stack_t`, affinity mask, `pread/pwrite/fallocate/ftruncate/_llseek` pairs, `iovec`, `input_event`, `ff_effect`, `hmmap(0)` x ~16, `MAP_FIXED_NOREPLACE` x 8) | ~200 (mostly one per-CPU `hrt` layer + a low-memory allocator) |
| guest-semantics | 7 (HostedEnterUser, HostedNThreadException/trampoline, ApplyDiversion Thumb, IMB_Range, codeseg load prot/flush, probes, romload prot) | `guest/` (P2) |
| portable | the rest: generic kernel, memory model logic, scheduler, all built-in drivers, stand-ins, modem core, personality C++ | 0 |
| host-program | glserver, init | 0 |

### B1. Kernel-side images on hosted boots

- A kernel-side image (`ECodeSegAttKernel`) from the ROM is served by the built-in module of the same file name or
  **refused** with `KErrNotSupported` [verified: `memmodel/linux/mcodeseg.cpp` `DoCreate`:
  `iModule = HostedFindModule(iRootName); ... Kern::Printf("HOSTED: kernel module %S has no hosted build", &iRootName); return KErrNotSupported;`].
- A RAM-loaded (ROFS) kernel-side image: the same lookup; with a built-in module "the loader still copies the ARM
  image into the RAM code area, which is never run"; without one, refused [verified: `mcodeseg.cpp` `DoCreateRam`,
  "RAM-loaded kernel module %S has no hosted build" -> `KErrNotSupported`].
- ROM extensions (the ROM header's extension chain) without a built-in module are **skipped**, never entered
  [verified: `kernel/linux/kmodules.cpp:150-170` "ROM extension %S has no hosted build: skipped"]. A module's only
  export is ordinal 1 = its factory (`kmodules.cpp:109-111` `HostedModuleExport`). EKERN itself is the hosted
  process; the ROM's EKERN image only lends its header (`DoCreate`, `KernelCodeSeg`).
- So no path executes a kernel-side ROM image's code [verified for the three entry points above; [inferred] that
  no other path exists: nothing else calls into a kernel `TRomImageHeader`'s code address].
- What each device needs: `KMODULES` (EXSTART, ELOCD, MEDINT, MEDNVMEMORY, PIPELIB, ECOMM, EKEYB, EPOINTER, EUART1,
  LCD) + the profile's `[[standins]]` (`device_standins()`, baseport-only entries excluded). Skipped on the logged
  boots (`build/hosted/htest/*.log`, 90 logs) [verified]: `svpsnapdriver.ldd`, `svphostfsdriver.ldd`,
  `rm_debug.ldd`, `KDEBUG.DLL`, `EXMONDEBUG.DLL`, `EXMONCOMMON.DLL`, `BTRACEX.LDD` (28 boots each), and in older
  or test-ROM logs `medrofs.pdd`, `mednvmem2.pdd`, `surfacemanagerdriver.ldd`, `exyin.dll`, `bootprops.dll`,
  `MEDINT.PDD`, `LCD.DLL`, `EKEYB.DLL`, `EPOINTER.DLL` [doubt: which device/ROM each log is; the last group are
  modules the current build has, so those logs predate them or come from a module-less test build].
- Plan section 2's doubt is closed for the code paths: [verified] no phone LDD/PDD code runs on hosted boots.

### B2. Protections today

| memory | protection | evidence |
|---|---|---|
| core ROM (tests' loader) | mapped RWX, filled, then `PROT_READ|PROT_EXEC` | `tests/romload.h:109,121` [verified] |
| ROM pages holding EUSER stubs | `mprotect RWX` while patching, back to `R-X`; lone `svc`s patched later the same way, one page at a time | `vectors.cpp:364-368, 384, 420` [verified] |
| exec trampolines 0x7ff00000 | `RWX` for ever (`MAP_FIXED_NOREPLACE`, never reduced) | `vectors.cpp:378-379` [verified] |
| RAM-loaded code segments | region `RWX` while the loader writes and relocates; after `Loaded`: `R-X` | `mcodeseg.cpp:139` (`RegionAlloc ... PROT_READ|PROT_WRITE|PROT_EXEC`), `:362-363` [verified] |
| DLL static data / EXE data | `RW` (`RegionAlloc ... PROT_READ|PROT_WRITE`; per-process memfd copies `MAP_SHARED RW`) | `mcodeseg.cpp:141`, `mutils.cpp:204,270,293`, `mprocess.cpp:131,221` [verified] |
| `EUserSelfModCode` chunks (`RChunk::CreateLocalCode`) | `RWX` (`PAGE_EXECUTE_READWRITE` -> `PROT_READ|PROT_WRITE|PROT_EXEC`), always in the global user window, never the local one | `mchunk.cpp:117-128, 608`, `mutils.cpp:84`, `lxwin32.cpp:25`, `mlocal.cpp:100` [verified] |
| other user chunks (heaps, local data) | `RW` (local window `MAP_SHARED RW`, global window `PAGE_READWRITE`) | `mlocal.cpp:392`, `mchunk.cpp:128` [verified] |
| user stacks | the host thread's stack (`hmmap RW`, lowest page `PROT_NONE` guard); `AllocateUserStack` does nothing | `lxhost.cpp:605-611`, `mkernel.cpp:41-55` [verified] |
| kernel image 0xD0000000 | ELF segments `R E` (text) and `RW` (data/bss); `GNU_STACK` is `RWE` | `readelf -l build/hosted/htest/dev/nokia-808-rm807/t/kn_board` [verified] |
| kernel heap | `RW` (`VirtualAlloc PAGE_READWRITE`) | `minit.cpp:57-59` [verified] |

- Writable and executable at once: the trampoline page (always), self-modifying-code chunks (always, as intended),
  RAM code during loading, ROM stub pages during patching.
- ~~`RWE` `GNU_STACK` on an ARM32 ELF makes Linux set `READ_IMPLIES_EXEC`~~ **wrong** [verified 2026-12-01, P0.6
  `t_access`: personality 0]: arm64's `compat_elf_read_implies_exec` is `stk == EXSTACK_DEFAULT`, i.e. only an ELF
  *without* `GNU_STACK`. Only the main thread's stack is executable; heaps, data and nanothread stacks are not, so
  "code run from data" faults on the native engine while the phone runs it (P0.6).
- No per-page record answers "may the guest read/write/execute": the memory model keeps per-chunk page bitmaps
  (`iPageBitMap`), `PageOwner[]` for the local window only (`mlocal.cpp:26`) and the code-segment regions; the
  rights live only in the host page tables [verified by reading; [inferred] that nothing else exists].
  `Guest::QueryPage` needs a new table (or a walk over chunks + code segments + the ROM range).
- A user write to a loaded code segment: the page is `R-X`, so SIGSEGV -> `FaultHandler` ->
  `HostedNThreadException` -> the kernel's exception handler: the thread is panicked as on the phone (`KERN-EXEC 3`)
  unless an exception trap or a user handler takes it [inferred from `ncthrd.cpp:286-338` and the generic
  `Exc::Dispatch`; P0.6 measures it]. A user write to the kernel's data or heap succeeds silently (both `RW` in the
  same process).

## P0.2 instruction census

Tool: `tools/hosted/arm64/insn_census.py [--device ID] [--module NAME] [--json OUT]` (tests:
`tests/hosted_arm64_census_test.py`, incl. an llvm-objdump cross-check); JSON per device in
`build/hosted/arm64/census-<device>.json` (git-ignored). Static, no phone.

Method (5 lines):
1. Every XIP module of the phone's own core ROM (core_flat + core_json) and every E32 image of the ROFS layers
   (the highest layer wins a duplicate path); kernel-side images (ROM flags primary/variant/extension/device,
   `.ldd`/`.pdd`) are censused apart, the translator never runs them.
2. Recursive descent from the entry point (strong), then the export table and pointer roots (E32: relocated words
   pointing into code; XIP: data-section and code-section words pointing into code), each first validated by a
   straight walk (unconditional first ARM instruction, no zero word, terminator reached) and then descended
   *tentatively*: a closure that reaches a rare/privileged/undefined class is undone as a whole [inferred heuristic].
3. Followed: b/bl/blx, fall-through after conditional instructions and calls, ARM/Thumb state, `bx pc` and
   `ldr rX,=t; bx rX` veneers, ARM switch tables (`addls pc,pc,rX,lsl#2`, `ldrls pc,[pc,rX,lsl#2]` bounded by a cmp),
   GCC `__gnu_thumb1_case_*` and RVCT's ARM switch8 helper called by `blx` from Thumb (table inline after the blx).
4. Literal words seen by pc-relative loads are data (two passes, so the second knows them from the start).
5. Own classifier ((mask, value, class, ISA) tables, ARMv4T..v6K, VFPv2, NEON space, Thumb-1, BL pair, 32-bit
   Thumb-2); a linear sweep of the same code (every word as ARM, every halfword as Thumb) is kept as "decodes".

### Numbers (user side)

| | N95 8GB (RM-320 35.0.001) | 808 (RM-807 113.010.1508) |
|---|---|---|
| modules (user / kernel-side) | 2755 / 84 | 4567 / 128 (6 XIP paths shadowed by ROFS) |
| code bytes core ROM / ROFS | 56.3 MB / 3.1 MB | 26.4 MB / 118.1 MB |
| reached instructions (bytes) | 10.26 M (26.4 MB) | 29.13 M (79.1 MB) |
| ARM / Thumb / VFP / other | 1.67 M / 8.58 M / 6.8 k / 4 | 7.17 M / 21.83 M / 132 k / 3 |
| switch tables resolved | 1013 + 2 RVCT switch8 | 2213 + 8240 RVCT switch8 |
| unresolved indirect jumps | 9856 (incl. 732 switches) | 25351 (incl. 401 switches) |
| run time (16 threads) | 44 s | 37 s |

Top classes (share of reached): N95 thumb.shift_imm 13.5 %, thumb.ldr.imm5 8.5 %, thumb.blx_imm 7.1 %, thumb.mov_imm8
5.9 %, thumb.bcond 5.3 %, thumb.bl 5.1 %, arm.ldr.imm 4.8 %; 808 thumb.shift_imm 12.2 %, thumb.ldr.imm5 7.3 %,
thumb.blx_imm 5.9 %, arm.ldr.imm 5.6 %, thumb.mov_imm8 4.9 %, thumb.bcond 4.9 %, thumb.bl 4.7 %. Both firmwares are
mostly Thumb-1 (RVCT) calling ARM through `blx`; 204 (N95) and 214 (808) classes in all.

Rare classes (reached; module+offset, `/x` = from an export, `/p` = from a pointer root):
- `arm.swp`: N95 2 (services_um.dll+0x364/x), 808 2 (hwd_EmWmav10ProDec.dll+0x2c8d8/p). No `swpb`.
- exclusives: N95 ldrex/strex 7+7 (EUser.dll+0x2a7c/x); 808 ldrex/strex 149+149 (j9vmall23.dll+0xa60,
  jclcdc11_23.dll+0x3bf0, euser), ldrexb/h/d + strexb/h/d 9/9/11 each, all in euser.dll (+0x5b40, +0x5dec, +0x5f28).
- `arm.msr.ctl` (`msr cpsr_fsxc, r4`): N95 337, 808 507, all at +0x54 of EXEs: the EXE entry stub's exception-return
  path (`bic r4,#0x20; msr cpsr_fsxc, r4; ldm sp, {r0-pc}`). In user mode it changes flags (and GE/E) only.
- `arm.mrs.cpsr` N95 25 / 808 50, `arm.msr.flags` 77 / 112 (euser, DFPRVCT/dfprvct: FP library).
- CP15 on the user side (808 only, all euser.dll): `mrc p15,0,r,c13,c0,2/3` (TPIDRURW/URO, +0x2718, +0x5a08) 1+1,
  barrier `mcr c7,c10,4` (DSB, +0x5a20) 1. N95 user side: none.
- `arm.clz` 163 / 297 (euser, libopenvg, libeapalgorithms), `arm.pld` 15 / 71, media v6 (usat/usat16/usad8/sel/rev/
  rev16/extend) 2544 / 11244 (codecs: H263ENCODER, ArmRV89Decoder, ArmVC1Decoder, jpegopticldec), ldrd/strd
  1456 / 26244, DSP v5TE (smlaw/smulw/smlal_xy/qadd) a few hundred (AAC codecs).
- VFP: 6.8 k / 132 k: vldr/vldm/vmul/vadd/vsub/vdiv/vcmp/vcvt/vmrs/vmsr/vsqrt/vabs/vneg/vmla/vmls/vnmla/vnmls; no
  VFPv3 (`vmov` immediate, fixed-point vcvt) and no short vectors seen [inferred: FPSCR.LEN is not decoded statically].
- Thumb v6: `thumb.extend` 222 / 141, `thumb.rev/rev16` 5 / 0, `thumb.hi.add_lolo` 45 / 25.

### Answers [verified = reached by the descent from certain code; inferred where marked]

- **Thumb-2 (32-bit other than BL/BLX)**: none reached on either phone [verified]. The 17 the 808 showed before the
  RVCT switch8 handling were the byte tables after `blx __ARM_common_switch8` (efile.exe+0x1f864, mc_useragent.exe,
  sqlsrv.exe). Undone pointer closures that hit a 32-bit Thumb word: 1957 / 1928 (data reached through bogus
  pointer roots) [inferred]. The linear sweep "decodes" 3.5 M / 8.1 M such halfwords (data and ARM code).
- **NEON**: none reached [verified]; sweep 1.4 k / 21 k words (data).
- **ARMv7-only** (movw/movt, ubfx/sbfx/bfi, mls, rbit, dmb/dsb/isb instructions, ldrht-style, cbz/it): none reached
  [verified]. ldrexb/h/d (v6K) only in the 808's euser.dll, as expected of an ARM1176 build.
- **Coprocessors other than VFP**: none on the user side except the 808 euser's TPIDR reads and one CP15 DSB
  [verified]. Kernel-side images use CP15 (cache/TLB/TTBR/DACR/context ID) and CP14, natural for drivers.
- **SWP/SWPB**: 2 / 2 reached SWP, no SWPB [verified]; romscan's linear count (547 / 801 in the sweep) is mostly data.
- **CP15 barrier MCRs**: user side 0 / 1 (808 euser DSB) [verified]; kernel side 47 / 29.
- **CLZ / BX with non-standard SBO bits**: none reached [verified]. Thumb `bx` with SBZ bits set only in undone
  pointer closures (1092 / 18) [inferred: data].
- **Mode-changing / privileged**: only the EXE entry stub's `msr cpsr_fsxc` above [verified]; no cps/srs/rfe/`ldm ^`/
  `movs pc` on the user side. The translator implements `msr cpsr_*` with user-mode semantics (flags/GE/E only).
- **svc sites**: N95 337 (332 ARM, 5 Thumb): EUser.dll 265 (exec stubs), hmidps60v31.exe 65 (64 x `svc #0x9f0001`
  as fillers between handlers of a threaded interpreter dispatched by `mov pc, r12` (+0x37ae4/p), 1 other),
  DFPAEABI.dll 2 (semihosting `svc #0x123456` / Thumb `svc #0xab`, library code), imut/genericnif/FilterJpegSource/
  MsUIPluginBase 1-2 each from pointer roots [inferred: semihosting or data]. 808 295: euser.dll 289 (all ARM),
  hxsdp.dll 5 Thumb, QtScript.dll 1 Thumb (pointer roots) [inferred: data]. So exec calls go through EUSER only
  [verified for both]; no Thumb exec stubs.
- **Unaligned-sensitive forms**: ldm/stm (incl. push/pop) 0.68 M / 1.70 M, ldrd/strd 1456 / 26244, vldm/vldr/vstm/vstr
  2.8 k / 56 k (counts in the JSON key `align_sensitive`). [inferred] these need word (ldrd: 8-byte under
  SCTLR.U=0) alignment on the phone; arm64 does not fault on them, so the translator does not need alignment checks
  unless a program relies on the fault.
- **BKPT/UDF**: none reached on the user side [verified]; the 808 kernel side has 2 `udf`.
- **Reached undefined encodings**: 4 on the N95, 0 on the 808: zipmanager.exe and s2gvariantserv.exe +0x0/+0x8: the
  EXE entry stub branches with ARM `bne`/`bl` to offsets 0 and 8, which hold Thumb code (an undefined weak symbol
  resolved to the code base) [inferred: dead paths, reason 4 = exception dispatch].
- **Run-time code generation** (imports of `RChunk::CreateLocalCode` and `User::IMB_Range`, imports.json): N95
  hmidps60v31.exe, libopenvg.dll, services_um.dll; 808 libopenvg_sw.dll, JavascriptCore.dll, QtWebKit.dll,
  j9vmall23.dll [verified: imports]. These need the changing-code path of plan 5.7.

### Limits

- Unresolved indirect jumps (9856 / 25351, listed per module in the JSON) leave code reachable only through them
  out of the census, unless a pointer root covers it. Thumb `add pc, rX` tables and register-indexed tables without
  a preceding `cmp` are not resolved.
- Pointer roots are heuristic both ways: 21970 / 31957 exports were rejected by the straight walk (exported data,
  but also real functions starting with a conditional instruction), and accepted closures may still contain data.
  Rare classes reached only from pointer/export roots are marked `/p` / `/x` above.
- 687 / 1476 conflicts (an address reached in both states, or a literal word reached as code).

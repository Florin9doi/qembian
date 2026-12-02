# Hosted EKA2 on 64-bit hosts: native kernel, translated ARM32 user side (plan, 2026-12-01)

Goal (owner): the hosted kernel runs natively on arm64 (then x86-64); the phone's unmodified ARM32 user side
(ROM, ROFS, installed apps) runs through binary translation, with a persistent translation cache. No AArch32
support needed from the CPU or from Linux. Solid engineering, the way a platform vendor would do an
architecture transition (Rosetta 2 is the model), not a hack.

Scope decisions (owner, 2026-12-01):
- **Target: the 808 (Belle FP2) only**, as it runs on the Pixel 3a. The N95 is not a target of this project
  (owner, 2026-12-01: "focus on 808 and never think of n95"); every N95 mention below is history.
- The user side stays ARM32, as shipped. No native arm64 Symbian binaries now (maybe much later).
- Run everything as it is through the translator; adapting a service is the exception, not the method.
- SMP comes after this work. This plan only keeps the door open (section 12).
- NeoSymbian is not a reference for this work.
- Our own translator; dynarmic is not used, not as an engine and not in the tests (section 5.1 keeps the
  comparison as a record).
- **The translator and the nucleus are written in C** (C11, freestanding), not C++. The EKA2 kernel stays
  the C++ it is; the two meet at a C interface. A later move to Zig or Rust is possible but not planned, so
  the C code keeps module boundaries such a move could follow (section 5.8).
- ILP32 kernel on arm64 with a pinned GCC 14 (section 3.1): accepted.
- x86-64 is the **last** phase: nothing for it is built before the arm64 path is complete on the Pixel 3a.
- The translation cache and the statistics are managed from the host side only. Symbian and its user side
  do not know they are translated: no Symbian API, HAL value, P&S key or UI for any of it (maybe later).
- Test targets: the arm64 QEMU VM and the Pixel 3a, both run **as if** the CPU had no 32-bit mode (the
  phone process is a 64-bit program; the VM's Linux is built without `COMPAT`, so nothing 32-bit can run
  there at all). No arm64-only phone is planned as a test device.

Revision 2026-12-01 (after an outside design review): added the guest access policy (3.4), the JIT calling
convention and the corrected VFP mapping (5.3), recovery contracts (5.5), a bounded stop mechanism (5.5),
exact `ldrex/strex` (5.3), cache identity by all translation inputs and reproducible units (6), capture and
replay of failing blocks (8.2), and re-cut milestones (10). The review's point that the risky assumptions
must be tested before the comfortable parts are built is now the order of P0 and P3.

Tags: [verified] = read in our code or measured here; [inferred] = reasoning or memory, not checked;
[doubt] = open question.

Revision 2026-12-01 (after P0, facts in `p0-facts.md`, which lists every change and its evidence): the kernel-side
binary doubt and the libgcc doubt are settled; ILP32 toolchain rules (3.1); the nucleus owns low-memory placement and
signal frames stay below 4 GB (3.2); the access boundary is 0xC0000000, execution is allowed from any readable user
page (no XN on these phones), and the check's measured price moves the mechanism choice to P3 (3.4); qemu-arm is no
baseline (5.1).

## 1. The design in one page

```
 one LP64 Linux process (arm64 or x86-64 host; no CONFIG_COMPAT, no SWP/CP15 emulation, no seccomp trap)
 ┌──────────────────────────────────────────────────────────────────────────────────────────────┐
 │ above 4 GB (host side, 64-bit pointers)                                                      │
 │   nucleus: start-up, reserves the low 4 GB, loads the kernel image, signals, host threads    │
 │   translator runtime: dispatcher, code cache (JIT), mapped cache units (AOT), statistics     │
 │   translation thread(s): compile in the background, write the persistent cache               │
 ├──────────────────────────────────────────────────────────────────────────────────────────────┤
 │ low 4 GB = the Symbian machine's address space, mapped 1:1 (guest address == host address)   │
 │   0x00400000 process data   0x70000000 RAM code   0x80000000 core ROM (ARM32 code, data)     │
 │   0xC6000000 I/O window     0xC8000000 kernel data/heap                                      │
 │   0xD0000000 the hosted kernel: EKA2 compiled for the host CPU with a 32-bit data model      │
 │   supervisor stacks of the nanothreads (host stacks), user stacks (guest stacks)             │
 └──────────────────────────────────────────────────────────────────────────────────────────────┘
   guest code (ARM/Thumb)  ──translated──►  host code; `svc #n` = a direct call into the kernel
   kernel ──► user: guest context (r0-r15, CPSR, VFP, TPIDRURW) per nanothread, edited by the kernel
```

Three parts, three decisions:

| Part | Decision | Why |
|---|---|---|
| Kernel | native host code, **32-bit data model** (arm64 ILP32, x86-64 x32), freestanding, all kernel memory below 4 GB | the kernel's data layouts are its binary interface with a user side we cannot recompile; with 32-bit pointers the 44k lines of generic EKA2, the drivers and the stand-ins compile unchanged and every shared structure keeps its layout |
| Address space | guest address = host address (the low 4 GB of the process) | zero-cost memory access in translated code, kernel reads user memory with plain pointers as today, the memory model stays as it is |
| User side | our own ARM32 translator: block translator (JIT) + ahead-of-time units in a persistent cache; no interpreter tier | the guest instruction set is small (ARMv5TE/ARMv6K, Thumb-1, VFPv2), and what we need most (persistent cache, code shared by all threads, precise faults, SMP-safe) is exactly what the ready-made JITs lack (section 5.1) |

The boundary between translated code and native code is the exec call, as the system call is for Rosetta.
A Symbian process is ARM32 code only; the kernel and its built-in drivers are native only. No mixed-mode calls,
no thunks between calling conventions. This is why it can be solid.

## 2. What we have today [verified in src/hosted]

- The kernel is built by clang for `armv7a-linux-gnueabihf` (`tools/hosted/htest.py` CC32); ROM code runs
  natively as AArch32 EL0 code in the same process.
- The kernel/user boundary is narrow. All of it:
  | Seam | Where | ARM32-specific today |
  |---|---|---|
  | exec calls | `nkern/linux/vectors.cpp` (442 lines): `Dispatch`, EUSER stub patching, trampolines, SIGSYS trap | stub patching and trampolines are ARM asm; `Dispatch` itself is portable C++ (from Win32) |
  | entering user code | `kernel/linux/kplat.cpp` `HostedEnterUser` | ARM asm; the host thread's stack **is** the user stack |
  | exceptions | `nkern/linux/ncthrd.cpp` `HostedNThreadException`, `Exc::Dispatch` | reads the ARM signal context, builds the record on the user stack |
  | diversion (kill, suspend, callbacks) | `ncthrd.cpp` `ApplyDiversion`, `DivertHook` | edits the parked ARM signal context |
  | `TExcTrap`, `Kern::SafeRead/Write`, atomics | `kplat.cpp`, `atomics.cpp` | small asm pieces |
  | ARM11 fix-ups | `lxhost.cpp` `EmulateArm11` (CLZ with SBO bits), Linux's SWP/CP15 emulation | disappear: the translator decodes these itself |
  | cache flush | `kplat.cpp` `Cache::IMB_Range` -> `SYS_ARM_cacheflush` | becomes the translator's invalidation call |
  The host signal context is touched in 16 places. Everything else in `nkern/linux`, `kernel/linux`,
  `memmodel/linux`, `variant` is C++ ported from the Win32 (x86) emulator kernel, so it is not tied to ARM by
  origin [inferred: a census of inline asm and 32-bit ARM assumptions in the built-in modules and stand-ins is
  task P0.3].
- Kernel-side ROM binaries are already replaced by hosted builds of sources (README choice 8). So no guest
  code ever runs in kernel mode. [verified P0.3: a kernel-side image without a built-in module is refused
  (`mcodeseg.cpp` "has no hosted build", KErrNotSupported), ROM extensions without one are skipped; with one, the
  ARM image is copied but never run.]
- Toolchains on this PC [verified by compiling a probe]: GCC 14.4 `aarch64-suse-linux-gcc -mabi=ilp32`
  gives a correct ILP32 object; clang 23 `x86_64-linux-gnux32` gives a correct x32 object (for the last phase); clang 23
  `aarch64-linux-gnu_ilp32` writes an ELF32 file but with the LP64 layout (sizeof(void*) = 8): **unusable**;
  clang's working arm64 ILP32 is Mach-O only (`arm64_32`, Apple Watch).
- Size of the job for the 808: core ROM 37.6 MB, ROFS 187.5 MB (code share not yet counted: P0.2).

## 3. The kernel on a 64-bit CPU

### 3.1 Data model: ILP32

EKA2 assumes `sizeof(TAny*) == sizeof(TInt) == 4` everywhere: exec arguments, message arguments
(`TMessageBase`, `DoControl(TInt, TAny*, TAny*)`), `TLinAddr`, handles, and every structure shared with EUSER
(descriptors, `TRequestStatus`, `RMessage2`, `SThreadCreateInfo`). Two ways to put it on a 64-bit CPU:

| | ILP32 kernel (chosen) | LP64 kernel |
|---|---|---|
| Kernel sources, drivers, stand-ins | unchanged | every pointer/integer cast, every exec handler, every shared structure reviewed and rewritten; the driver API changes |
| Shared structures | identical layout to ARM EABI (same sizes; 64-bit integers aligned to 8 on ARM EABI, arm64 and x32 alike) | a compat layer per structure |
| Kernel memory | must stay below 4 GB (it does: 0xC8000000, 0xD0000000) | anywhere |
| Precedent | Apple Watch `arm64_32`, Linux x32: a 64-bit instruction set with a 32-bit data model, chosen for exactly this reason | a real 64-bit Symbian; years |
| Risk | arm64 ILP32 toolchain support is thin (below) | size |

64-bit registers and instructions, 32-bit pointers. The kernel gains the host's speed and loses nothing: a
Symbian machine never needs more than 4 GB.

Toolchain: GCC 14 for arm64 (`-mabi=ilp32`, freestanding, our own runtime; we already pin GCC 14 for guest
apps), clang or GCC for x32. [inferred: GCC 15 marks arm64 ILP32 deprecated; it still builds.] Mitigations,
in order: pin GCC 14 in the build (a toolchain container); if GCC ever drops it, keep the pinned compiler or
carry the small clang ELF-ILP32 fix. [verified P0.1: there is no ILP32 libgcc at all, and the kernel needs none:
64-bit arithmetic is native; the one default dependency, outline atomics, goes with `-mno-outline-atomics`.]

ILP32 build rules (P0.1, P0.5; all [verified]):
- `-ffreestanding` always: otherwise `<stdint.h>` comes from the LP64 sysroot and `uint64_t` is a 4-byte
  `unsigned long`. `nu.h` asserts its own layout so a wrong header set fails the build.
- `-march=armv8-a -mno-outline-atomics` (or `armv8.1-a` for LSE): no libgcc helper calls.
- `size_t` is `unsigned int` in the kernel (as Symbian's own headers and ARM EABI), not GCC's `unsigned long`;
  Symbian's `operator new(TUint)` then needs `-fpermissive`.
- A GCC prefix maps `__declspec(x)` (gcce.h) to attributes; `naked` is ignored on aarch64, so the few naked
  functions (TExcTrap) become a `.S` file.
- Layouts: every structure the kernel shares with the user side, drivers or device models has the same size and
  offsets as under the ARM32 build (`tools/hosted/arm64/layout_manifest.py`: 452 user-side, 459 kernel, 20 board
  types, 0 differences); only `va_list` and the runtime's own per-CPU Linux structures differ, by design. No exec
  handler takes or returns a 64-bit value by value.

### 3.2 Process shape

Linux on arm64 does not load an ILP32 executable, and does not need to:
- The process starts as an ordinary LP64 static PIE, the **nucleus** (loaded high by Linux). It reserves the
  usable low interval, from `vm.mmap_min_addr` (read at start) up to 4 GB, with `PROT_NONE` mappings at
  fixed addresses before anything else, checks every returned address, and refuses to start if any part of
  the layout is not obtained; then loads the kernel image (an ELF32 file) at
  0xD0000000 and jumps to it.
- The kernel makes Linux system calls directly as today (`rt/hrt.c`, raw syscalls). System calls take
  registers, so ILP32 code can make them; the few structures that carry pointers (`iovec`, `sigaction`,
  `clone` arguments, signal frames) get explicit 64-bit layouts in `rt/hrt.h`. `rt/` gets per-CPU files
  (`start`, syscall stub, signal context).
- Every mapping the kernel asks for is `MAP_FIXED` inside the reservation (the memory model already works
  with fixed addresses). Supervisor stacks, kernel heap: below 4 GB. Translator, code cache, cache units:
  above 4 GB, outside the Symbian machine's address space entirely.
- **The nucleus places all low memory** (P0.1): with the whole low 4 GB reserved, Linux would put an `mmap(0)`
  above 4 GB. The kernel's maps and unmaps are host calls; the nucleus keeps one bit per 4 KB page of the low
  4 GB, places "anywhere" requests top-down above the kernel image (as Linux did for the 32-bit process),
  checks `MAP_FIXED_NOREPLACE` against the bitmap and turns an unmap back into the `PROT_NONE` reservation.
- Calls between the kernel (ILP32) and the nucleus/translator (LP64) go through one table of entry points
  with fixed-width integer arguments only (`src/hosted/nucleus/nu.h`; the stub `nu_call7` passes the function
  and seven 64-bit arguments in x0-x7). Both sides keep AAPCS64's callee-saved registers, so no state is saved
  around a crossing; it costs 6 ns on the Pixel 3a [verified P0.1].
- **Every signal frame lands below 4 GB**: the kernel's handlers are ILP32 code. Kernel threads run on low
  stacks; any nucleus or translator thread on a high stack blocks the kernel's signals or has a low alternate
  stack. A signal during a crossing is safe: Linux saves and restores the full 64-bit state [verified P0.1].
- One executable: nucleus + kernel image + trailer (P0.1), so a device needs one file.

Host requirements drop to: any arm64 or x86-64 Linux with `vm.mmap_min_addr` <= 0x00400000. No `COMPAT`,
no `swp`/`cp15_barrier` emulation, no seccomp filter.

**Page size** [doubt]: Symbian code assumes 4 KB pages; some arm64 hosts run 16 KB pages (Asahi, some
Android 15+ kernels). The memory model would have to commit in 16 KB steps and report 16 KB. Out of the
first phases; the Pixel 3a, mainline arm64 phones and PCs are 4 KB. Listed as a risk (section 13).

### 3.3 Kernel changes (the EPL kernel, extended properly)

The platform layer is split by CPU, as Symbian's own tree is (`nkern/arm`, `nkern/x86`, `nkern/win32`):

```
src/hosted/nkern/linux/          generic Linux platform (scheduler hand-over, tick, IRQ thread)   kept
src/hosted/nkern/linux/arm/      today's ARM32 pieces (DivertHook, signal context, trampolines)   moved
src/hosted/nkern/linux/a64/      arm64: the same pieces                                           new
src/hosted/nkern/linux/x64/      x86-64: the same pieces                                          last phase
src/hosted/kernel/linux/{arm,a64,x64}/   TExcTrap save/restore, SafeRead/Write, atomics           split
src/hosted/guest/                the user-mode execution interface (below): the kernel's side     new (C++, kernel code)
src/hosted/nucleus/              process start, address-space reservation, kernel image loader    new (C)
src/hosted/xlat/                 the translator (section 5)                                       new (C)
```

**The user-mode execution interface** (`guest/guest.h`) is the one new kernel concept: "user mode" stops
being "the same CPU, less privileged" and becomes an engine that runs ARM32 code for a nanothread.

| Call | Meaning | ARM kernel equivalent |
|---|---|---|
| `Guest::Enter(ctx)` | run user code for the current thread from its guest context; never returns | return to user mode |
| engine -> `Guest::Exec(n, ctx)` | an `svc`: fast or slow exec with r0-r3 from the context, result into r0 | SWI vector |
| engine -> `Guest::Exception(ctx, type, addr)` | undefined instruction, data/prefetch abort, breakpoint | abort/undef vectors |
| `Guest::Invalidate(base, size)` | code changed (`User::IMB_Range`, code segment unload) | cache flush |
| `Guest::CodeLoaded(seg)` / `CodeUnloaded(seg)` | a code segment is ready after relocation / goes away | - (new; from `memmodel/linux/mcodeseg.cpp`) |
| `Guest::GetContext(thread, regs)` / `SetContext` | the thread's ARM registers | `NThread::GetUserContext` |

Each nanothread owns a guest context: r0-r15, CPSR, VFP registers and FPSCR, TPIDRURW (the 808's EUSER reads
it [verified: model.toml]). Engines: `native` (today's AArch32 execution; ARM32 hosts only) and `xlat`. What moves from asm into portable C++ on this interface:
- **Thread entry**: `HostedEnterUser` becomes C++ that writes the thread data and creation block onto the
  guest stack, fills the context and calls `Guest::Enter`. The kernel now runs on the host thread's own stack
  (a real supervisor stack, as on ARM) and the user stack holds only user data. Signal frames no longer land
  on user stacks.
- **Exec calls**: the engine calls `Dispatch` directly with the exec number it decoded. EUSER stub
  patching, the trampoline pool and the SIGSYS trap are not needed (they stay in `arm/` for the native engine).
- **Exceptions**: a fault in user code becomes a `TArmExcInfo`-shaped record filled from the guest context;
  the user-side handler is entered by editing the context. The ARM-specific signal code is gone.
- **Diversions** stay the Win32 model: the host thread is parked by a signal at any host instruction, the
  hook runs kernel code on the host stack and returns. Plain preemption and diversion need **no** exact guest
  state. Exact state is needed only for faults, the debugger and dumps (section 5.5).
- **Context for debuggers and crash reports**: `DThread::Context` returns real ARM registers from the guest
  context (today it returns nothing useful).
- HAL and CPU identity keep saying what the phone says (ARM1176 on the 808): the guest CPU is the
  machine's CPU as far as the user side can tell.

Nothing in the generic `kernel/*.cpp` and `nkern/*.cpp` changes for this. [inferred: to be confirmed by P1.]

### 3.4 Guest access policy: what translated code may touch

With guest address = host address, a translated `str` is a host store with the process's permissions, and
the kernel's heap and image sit in the same 4 GB. On the phone the MMU stops user code there (`KERN-EXEC 3`
at the offending instruction). Today's hosted build does not: user and kernel share one process with no
protection between them [verified: roadmap.md risk "Fidelity"], so a wild user write corrupts the kernel and
fails somewhere else later. The translated build must not inherit that silently.

Policy (the translator asks the memory model, never a device profile):
- **Data access**: user code may touch what the phone's user mode may touch. The kernel-only part of the
  layout is everything from **0xC0000000** up [verified P0.6: the multiple model's kernel-only space is the RAM
  drive at 0xA0000000 and everything from 0xC0000000; the hosted map has nothing user-visible in
  0xA0000000-0xC0000000, and its kernel-side anywhere-allocations land above the image]; it is refused: the
  access becomes a guest data abort at that instruction, with exact state. This needs user stacks in user
  memory (3.3, P2): today user threads run on host stacks above 0xD0000000.
- **Execution**: the translator translates from any page the guest may **read** [verified P0.6: on the N95 and
  808 boards user code runs from heap, stack and static data: no XN on these memory models]. A jump to an
  unreadable or kernel page is a guest prefetch abort. (The native engine is stricter today: heap and data pages
  are not executable there, a fidelity item for P2.)
- **Mechanism**: (1) a bounds check in the emitted access (compare the computed address with the limit, branch
  to the fault stub; elided for accesses proved in range, such as small displacements from a checked base with a
  guard gap). [verified P0.6] Its price on the Pixel 3a in the densest loop is +50 % (A55) / +66 % (A75) per access,
  +24 % / +49 % with one check per base; [inferred] +10-20 % on real code. That is above "a few percent", so the
  alternatives are written up (p0-facts.md P0.6: stores only, elision, hardware keys PKU/POE where they exist,
  separate address spaces later) and **the choice is made in P3 on measured translated code** (kernel memory
  unmapped while user code runs is not one of them: all threads share the mappings).
- The mode is a translator option (`access=checked|trusted`), part of the cache key. `trusted` reproduces
  today's hosted behaviour and exists for A/B measurement; it is listed in docs/hacks.md if it ever ships.
- Isolation between Symbian processes is not provided by either mode while the machine is one Linux process
  (as today); that belongs to the process-per-process design (future.md section 4).

The page query is one more call of the `guest/` interface: `Guest::QueryPage(addr)` -> guest read / write /
execute rights. Section 5.7 uses the same call for writes to translated pages.

## 4. What the translator must run

- Guest: ARMv5TE and ARMv6K user-mode code, ARM and Thumb-1 with interworking, VFPv2 (the 808 and N8 are
  ARM1176, the N95 ARM1136 [verified: model profiles]). No Thumb-2, no NEON, no ARMv7-only encoding is reached in
  the N95's or the 808's ROM and ROFS [verified P0.2, `tools/hosted/arm64/insn_census.py`: 10.3 M / 29.1 M reached
  instructions, mostly Thumb-1 calling ARM through `blx`]; a later Cortex-A8 phone would add Thumb-2/NEON as a
  front-end extension. Corners the census found: `msr cpsr_fsxc, r4` in every EXE's entry stub (user-mode MSR
  semantics: flags/GE/E only, no fault); `ldrex/strex` b/h/d only in the 808's EUSER; SWP twice per phone; CP15
  TPIDRURW/URO reads and one CP15 DSB in the 808's EUSER; semihosting `svc` in the N95's DFPAEABI and
  `svc #0x9f0001` fillers in one interpreter (never executed as exec calls [inferred]); RVCT's ARM switch helper
  with inline byte tables (8240 call sites on the 808: entry discovery must know it).
- User-mode only. No MMU, no modes, no banked registers, no interrupts inside the guest CPU: the kernel is
  not guest code. This is far less than a system emulator has to model.
- Memory ordering: ARM guest on ARM host is the same weak model; on x86-64 the host is stronger. Rosetta
  needs a hardware TSO mode because it goes from strong (x86) to weak (ARM). We go the other way, so **no
  CPU feature is needed**.
- Code that changes at run time (self-modifying, polymorphic, generated): handled by the translator itself
  with page protection, without trusting the guest to announce it (section 5.7). `User::IMB_Range` is only a
  hint that makes it cheaper.
- Run-time code generators in the ROM (Qt's JavaScript, Java, Flash) are out of project scope, but they must
  work as any other program: their code is translated block by block on first execution and re-translated
  when they rewrite it.

## 5. The translator

### 5.1 Build or adopt: dynarmic against our own

dynarmic is the serious candidate: an ARM32/Thumb (and ARM64) guest JIT with x86-64 and arm64 back ends,
proven for years in Citra (the 3DS is an ARM11 MPCore: our CPU family), yuzu and Vita3K. Statements about its
internals below are from memory [inferred]; kept as the record of why it was not chosen.

**What "battle-tested" buys.** Correct instruction semantics: the long tail of flags, shifter edge cases,
VFP, Thumb. That is the largest risk of writing a translator, and dynarmic has paid for it already. On
x86-64 it also has a mature code generator for the hard direction (ARM flags on x86).

**What it was built for, and where we differ.**

| Need | dynarmic | Us |
|---|---|---|
| Unit of execution | a `Jit` object = one emulated CPU core, driven by `Run()`/`HaltExecution()`, with callbacks for memory, SVC, exceptions | one host thread per Symbian thread, each running translated code as ordinary native code |
| Code cache | one per `Jit` object; nothing shared between objects | one for the machine, shared by all threads (and by all processes later) |
| Persistence | none: code is emitted for this run, with absolute host addresses inside | the owner's requirement: units on disk, position-independent, mapped from the file, built at ROM-compose time |
| Whole-module AOT | none (block at a time, on demand) | the main speed lever on a phone: no translation during boot |
| arm64 host | generic IR and register allocation; guest registers live in a state block in memory between blocks | guest registers stay in host registers all the time; flags stay in NZCV; faults are exact for free |
| Exact guest state at a fault | by its own exception path | by tables, needed for `KERN-EXEC 3` reports and the debugger |
| Run-time environment | C++20 library with its dependencies, hosted C++ run-time and libc | the phone process is freestanding (raw `clone` threads, no libc); a libc inside it needs the threads rebuilt on pthreads or every translator call moved to a service thread |
| SMP later | one `Jit` per virtual CPU, each translating the same code again | shared code, nothing to redo |
| Guest scope | all of ARMv8 AArch32 | the small subset the ROMs use |

So dynarmic would give a working phone sooner (my guess: P3 in 3-4 weeks instead of 6-9), and then the
persistent cache, shared code and AOT, which are the stated goals, would mean rewriting its emitter and cache
inside a code base we do not own, or giving them up. Its strongest part (semantics) we can still use without
linking it: as a **test oracle** on the PC, next to real AArch32 execution.

**Decision (owner, 2026-12-01): our own translator, on every host; dynarmic is not used.** Reasons in one
line: the goals are structural (persistent, shared, position-independent, exact), the guest is small, and
ARM32 on arm64 is the one pair where a direct translator is both simpler and faster than a generic JIT. The
price is that instruction semantics are ours to get right; section 8 is the answer to that.

QEMU's TCG in user mode is the other ready-made route: it would emulate the whole 32-bit process, kernel
included. [verified P0.4: `qemu-arm` cannot run it as it is: no EL0 generic timer, no seccomp, no
`process_vm_readv`; it stays an instruction-level test oracle only.]

### 5.2 Structure

```
src/hosted/xlat/
  decode/      ARM, Thumb, VFP decoders (tables generated from one description file)
  ir/          a small linear IR close to ARM semantics (ops, guest registers, flags, guest-pc constants)
  helpers/     C semantics of rare instructions, called from translated code (coprocessor, VFP short vectors)
  stats/       counters, histograms, trace rings, the shared statistics page (section 7)
  a64/         arm64 back end          x64/   x86-64 back end
  unit/        translation unit format (AOT and JIT blocks), relocation, fault maps
  rt/          run-time: dispatcher, entry-point lookup, code cache, invalidation, stop checks
  cache/       persistent store: keys, files, locking, eviction
tools/xlat/    symxlat (offline translator), xcache.py (cache management), fuzz and lockstep harnesses
```

The core is a plain C library with no global state and no libc needs (rules: section 5.8). The same code is linked into the phone
process, into `symxlat` (an ordinary PC program that can produce arm64 units on an x86 PC) and into the tests.

Tiers: two, and **no interpreter** (owner's question, 2026-12-01).
- **T1 block translator (JIT).** Translates from an entry point to the end of a basic block (or a short
  trace) the first time it is executed, chains blocks directly, shared by all threads. Runs any code the
  moment it appears.
- **T2 ahead-of-time units.** The same translator run over a whole module with its control-flow graph known:
  direct branches inside the module, no lookups on calls between known functions, flag liveness. Stored in the
  persistent cache; mapped from the file on the next load.

Why no interpreter tier:
- Interpreters earn their place where compiling is expensive compared with running once (JavaScript, Java).
  A direct-mapping ARM-to-arm64 translation of a block costs microseconds [inferred; measured from P3 on,
  section 7], and the persistent cache means most code is never translated on the device at all. Rosetta 2
  has no interpreter either.
- Its three other jobs are covered without it. Reference semantics: real AArch32 execution is a better
  oracle than any interpreter we would write (section 8). Rare instructions: plain C helper functions
  called from translated code, one per instruction class (`helpers/`); that is a call, not an execution mode.
  Bring-up of the kernel changes: the `native` engine runs on the same `guest/` interface on ARM32, so the
  interface is debugged with a known-good CPU before the translator exists.
- Cost of dropping it: a new host CPU has nothing to run until its back end works (x86-64 waits for its
  own back end, the last phase), and there is one less thing to keep bit-exact for ever.
- Kept as a **test tool only**: an evaluator that executes the IR in C (small, since the IR already
  exists). It checks IR construction separately from host code generation and runs on any PC. It is never
  linked into the phone process.

Translation is by block on first execution, not by page: ARM code pages mix code and literal pools, and a
page does not say where instructions start or whether they are ARM or Thumb. Whole-module translation is the
AOT pass, which knows the entry points (section 5.4).

### 5.3 arm64 back end: direct mapping

- Guest r0-r14 live in fixed host registers for the whole time user code runs; the guest context pointer and
  run-time table in two more; the rest are temporaries. 32-bit operations on `w` registers zero the upper
  half, so every guest address is already a valid host address (base 0).
- Guest N, Z, C, V live in the host's NZCV. Add/subtract/compare set them identically; condition codes are
  the same sixteen. Logical operations with a shifter carry-out, and `S`-forms that keep V, need short
  sequences. Conditional execution becomes a branch over the instruction or a conditional select.
- r15 reads are constants at translation time.
- **VFP**: each guest `dN` lives in host `vN` (low 64 bits). Guest `s(2n)` and `s(2n+1)` are the two 32-bit
  lanes of that same register, **not** host `s` registers by number (host `s1` is `v1`, guest `s1` is the
  upper half of `d0`), and a write to a host `s` register would zero the neighbour lane. So single-precision
  operations compute in scratch registers and read/insert lanes explicitly. FPSCR rounding/flush/default-NaN
  bits map onto FPCR/FPSR. First back-end test: write `d0`, overwrite only `s1`, read back `s0` and `d0`,
  also across a helper call.
- **`ldrex/strex`: exact on today's one-running-thread machine, without compare-and-swap.** The guest
  context holds a reservation (valid flag, address, size). `ldrex` sets it; `strex` stores and reports
  success only if it is still valid for that address, then clears it. The scheduler clears the reservation
  of a thread it switches away from (what the ARM kernel does with the CPU's monitor), and so do exec entry
  and exception delivery. Because only one nanothread runs at a time, nothing else can write between a
  valid `ldrex` and its `strex`. A value compare would accept a location that was changed and changed back
  (ABA), so it is not used. `swp` is a plain exchange under the same guarantee. SMP changes this and needs
  its own design (section 12).
- `svc #n`: spill the caller-saved guest registers to the context, call `Guest::Exec`, reload. No trap.
- An instruction that can fault is never reordered against other guest-visible state changes, and every
  faulting host instruction has a **recovery contract** (section 5.5).

**The JIT calling convention** is written down as a table in `xlat/a64/` before the emitter exists and is
tested on its own: which host register holds which guest register; that translated code keeps guest NZCV in
host NZCV and what a helper or `Guest::Exec` call must save and restore around it (AAPCS64 preserves
x19-x28 and only the low halves of v8-v15: everything else that holds guest state, NZCV and FPCR/FPSR
included, is saved by the call stub, not by the callee); the stack the call runs on (the supervisor stack);
what a signal handler may assume at any host pc inside translated code and inside a call stub.

### 5.4 Branches and entry points

- Direct branches inside a unit: host branches. Across units: through a link slot bound on first use
  (like a PLT), unbound again when the target is invalidated.
- Indirect branches (`bx`, `mov pc`, `ldr pc`, `pop {pc}`, `blx r`): guest lr and guest stacks always hold
  real guest addresses (unwinding, leaves and C++ exceptions read them), so each one is a lookup of
  (guest pc, ARM/Thumb bit): an inline cache at the site, then a per-unit entry table, then the global table,
  then the JIT. Later, if profiles ask for it (P6): pair guest calls and returns with host `bl`/`ret` so the CPU's return
  predictor works, the return path checking the real guest target and ARM/Thumb bit and falling back to the
  lookup on a mismatch (guest lr and the guest stack stay authoritative). P3 must not close this door: the
  block entry/exit convention leaves room for it.
- AOT entry discovery: export table, entry point, exception descriptor, every relocated word that points
  into the code section (E32 relocation tables name vtables and function pointers exactly); for XIP ROM
  modules (no relocation table) the words in data sections that point into code sections; `bl` targets and
  return sites by recursive descent; switch-table patterns of RVCT and GCCE. Literal pools are data and are
  never translated because nothing branches to them.
- A target missed by AOT falls to the JIT and is **recorded**; the cache keeps these per module and the next
  AOT pass includes them. The research registry's function lists (Ghidra) can seed the same list for the 808.

### 5.5 Faults, stops, debugging

- **Recovery contracts.** A table from host pc to guest pc says who faulted, not how to recover. Every host
  instruction that can fault carries a contract in the unit's fault table: the guest pc and ARM/Thumb state;
  which architectural state the expansion has already committed at that point and where displaced values
  are (a base register being written back, registers already loaded by an `ldm`); and the action: deliver a
  guest abort with state rebuilt as the CPU defines it (ARMv6 restores the base register of an aborted
  load/store multiple), retry (a write to a translated page, section 5.7), or leave to the dispatcher.
  Simple loads and stores share one trivial contract; multi-access instructions (`ldm/stm`, `push/pop`,
  `ldrd/strd`, `swp`, VFP multiples) get specific ones.
- Faults outside translated code are routed by where they happen, each with its own test: inside a helper
  (helpers reach guest memory only through accessor functions whose call site names the guest instruction,
  so the host pc of shared helper code is never the key); inside the kernel on a user address (the kernel's
  own `TExcTrap`/IPC-copy path, unchanged); inside the translator (a bug: dump and stop).
- Tests: for every multi-access lowering, arrange a fault at **each** host memory access of the expansion
  (a page boundary into an inaccessible page) and compare the delivered `TArmExcInfo`, registers and memory
  with the same program on the native engine. The 808's `KERN-EXEC 3` reports then show true ARM registers.
- **Stopping a thread at an exact state** (debugger, dump or `GetContext` of a running thread, kill of a
  thread that never calls the kernel): unlinking chain exits is not enough, because a loop inside an AOT
  unit is made of direct branches that nobody can unlink. So translated code checks a per-thread request
  word on **backward branches and at indirect exits** (a load through the context register and a
  never-taken branch), which bounds the time to stop. [inferred: about 1% on loop-heavy code; measured on
  the Pixel in P3 before any poll-free scheme is considered.] Test: one thread spins in a two-instruction
  loop with no exec calls; another asks for its context and then kills it. Plain preemption and diversion
  still need none of this (section 3.3).
- **Lifetime**: a dropped block, its fault table and its link slots stay mapped until every thread has
  passed a stop check or kernel entry after the drop (epoch reclamation). Tests force the hard orders:
  invalidate while another thread is inside a helper; unload a module, load another at the same guest
  address and return through an old inline cache.
- Guest-level debugging: a gdb stub in the nucleus presenting ARM registers and guest threads (sydb `dbg`
  keeps working on guest symbols); breakpoints invalidate the block and re-translate it with a trap.
  `profsym.py`, the watchdog and the fault dump map host pcs back through the unit tables.

### 5.6 x86-64 back end (last phase)

Same front end, IR, units, cache and statistics; only the code generator and the kernel's CPU pieces differ
(x32 build of the kernel, `nkern/linux/x64`, `rt/` for x86-64). Ten guest registers pinned, the rest in the
context; flags computed lazily with liveness (x86 flags differ in carry-on-subtract and shifter carry);
base-0 addressing with 32-bit registers. Result: the hosted tests and the phone run on the development PC as
a plain process, without the QEMU VM. Nothing is built for it earlier, but nothing earlier may block it: the
back-end interface (section 5.8) is defined in P3 with this second implementation in mind.

### 5.7 Code that changes: self-modifying and generated code

What Symbian allows [inferred, P0.3 checks each point on the 808 and N95]: ROM code is read-only for ever.
A RAM-loaded code segment is written and relocated by the loader, then user code cannot write it (a write is
`KERN-EXEC 3` on the phone). A debugger patches code through the kernel (`CodeModifier`). A program may
create its own code chunk (`RChunk::CreateLocalCode`, used by run-time code generators) and write and
execute it freely; older code also ran small pieces from the heap or stack. ARM asks such code to flush the
instruction cache (`User::IMB_Range`), and a real ARM11 misbehaves if it does not, so most code does. The
design must not depend on that.

The method is the one QEMU's user mode, box64 and Rosetta use: **the host MMU watches the code for us.**

1. Guest memory needs no execute permission on the host at all: to the host, guest code is data. So a guest
   page is in one of three states, kept in a page table of the translator:
   | State | Host protection | Meaning |
   |---|---|---|
   | plain | as the guest mapped it | nothing translated from this page |
   | translated | read-only | translations exist; they are valid because the page cannot change |
   | volatile | writable | code and data keep alternating on this page; translations from it check themselves |
2. Translating from a writable page first makes it read-only (state *translated*). Normal code never
   notices: ROM and loaded code segments are read-only anyway, so they cost nothing.
3. A write to a *translated* page faults. The handler asks the memory model whether the guest may write
   there. No: it is a real guest fault, delivered as on the phone. Yes: drop every translation that covers
   the page (unlink first, free after all threads have passed a stop check), make the page writable (state
   *plain*), and continue the write. If the writing instruction is itself in a dropped block, the thread's
   exact guest state is recovered (section 5.5) and execution continues in a fresh translation from that
   instruction. Kernel writes to user memory (IPC copies, the loader, the debugger) take the same fault and
   the same handler.
4. The next execution from the page translates again and protects again. Code generators that write a
   function and then run it many times pay one fault and one translation per rewrite.
5. A page that flips too often (a generator's data beside its code, a trampoline on a stack) becomes
   *volatile*: it stays writable, and each block translated from it starts with a compare of the guest bytes
   it was made from against a saved copy (a few instructions for a short block); blocks from volatile pages
   are entered only through that check and are not linked directly from elsewhere. Slower, always correct,
   and limited to the pages that need it. A volatile page goes back to normal when it stops being written.
6. `User::IMB_Range`, code segment unload and `CodeModifier` call `Guest::Invalidate`: the same drop, done
   early and without a fault.

Persistent units are made only for code with an identity (a ROM module, a loaded image whose bytes match its
hash) while it is in a read-only state; a patched code segment falls back to the JIT; generated code is never
stored. Monitoring counts code-page write faults, volatile pages and re-translations per process (section 7),
so a program that does this is visible by name.

### 5.8 Architecture rules (C, modules, no hacks)

Language: C11, freestanding (`-std=c11 -ffreestanding -Wall -Wextra -Werror`), fixed-width types, no compiler
extensions beyond a short list kept in one header (alignment, `noreturn`, branch hints). Assembly only where
C cannot express it (entry to and exit from translated code, signal return), one small file per host CPU.
Python for build-time generators and tools, as elsewhere in the project.

Modules and who may use whom (an arrow = "includes the public header of"; nothing else is allowed, and a
test checks the include graph):

```
 decode ──► ir ──► backend (a64 | x64) ──► unit ──► rt ──► engine  ◄── kernel (guest/, C++)
              └──► eval (tests only)        ▲        │
 helpers (called by translated code) ───────┘        ├──► cache (persistent store)
 stats (used by all, depends on nothing)             └──► host (interface: memory, protection, time, locks, files)
```

1. **One public header per module**, everything else `static` or in a private header. Names carry the
   module prefix (`xd_` decode, `xi_` ir, `xb_` backend, `xu_` unit, `xr_` rt, `xc_` cache, `xs_` stats).
2. **No global mutable state.** Every function takes its context (`xr_machine`, `xr_thread`, ...). Two
   translators can live in one test program; SMP later needs nothing undone.
3. **A back end is one structure of functions** (`xb_backend`: emit block, emit link stub, patch link, read
   guest state from a host context, describe pinned registers). Shared code never tests the host CPU; there
   is no `#ifdef` on architecture outside `a64/`, `x64/` and the one assembly file.
4. **The operating system is one structure of functions** (`xl_host`: map, protect, counter, lock, file).
   The phone process gives the nucleus's implementation; tests and `symxlat` give a libc one. The translator
   makes no system call of its own, so it runs and is tested on the PC from the first day.
5. **The decoder is generated** from one description file of the instruction set (encoding, fields,
   operation, flags). The same file generates the test enumerator and the coverage report against the P0.2
   census. No hand-written decode tables.
6. **Memory**: arenas owned by a context; no allocation on the path of translated code; every buffer has an
   explicit size and an explicit failure path (a full code cache is a counted event, not a crash).
7. **Errors are return values** with one enum per module; no `setjmp`, no aborts outside `XL_ASSERT`, which
   states an invariant and is compiled in on every test build.
8. **Nothing firmware-specific in the translator**: no module names, no addresses, no "if this DLL". What is
   true of one phone is data in its device profile; the translator knows only ARM code and E32/ROM image
   structure (and image parsing is its own module with the same rules).
9. **The kernel boundary is the `guest/` interface and nothing else** (section 3.3): a C header of plain
   functions and fixed-width structures, used by the kernel's C++ on one side and the engine on the other.
   The translator includes no kernel header; the kernel includes no translator header except this one.
10. **Every shortcut is written down** (`docs/hacks.md`, "Hosted EKA2") with the reason and the condition
    for removing it; every guess carries `[inferred]`/`[doubt]` where it lives (project rule).
11. **Tests are part of a module**: each has its own host-side tests (`tests/xlat_*`), built and run on the
    PC without a phone; a module without tests is not done.

## 6. The persistent translation cache

One store design for ROM, ROFS and installed code; the page cache of the host does the sharing.

**Unit** = the translation of one guest module (a core-ROM module, an E32 image) for one host CPU:

| Section | Content |
|---|---|
| header | magic, format version, translator build id, host ISA and feature bits, options; the unit key (below) and the list of what was hashed |
| code | position-independent host code; reaches the run-time only through the pinned table register, so the pages are mapped read-only + execute **straight from the file** and shared |
| entries | sorted (guest offset, state) -> host offset |
| faults | host pc ranges -> guest pc (+ register locations on x86-64) |
| relocs | places that depend on the guest load address (RAM-loaded modules get their address at load) |
| links | slots for branches to other modules (bound lazily, private data page) |
| trailer | checksum of the whole file |

**Keys**: content, not names, and **everything the translation read**, not only the code bytes: the code
section (pre-relocation for E32 images), the relocation records and import/export data the translator used,
any data it folded into code (ROM literals), the entry-point list it was given, the translator build id, host
ISA/features and options (`access`, statistics level, emitter switches). Two images with equal code but
different relocations get different units. Two firmwares sharing a DLL share its unit; a patched DLL can
never get stale code; a new translator build ignores old units.

**Reproducible**: the same inputs give a byte-identical unit, on the PC at compose time and on the phone
(no timestamps, no addresses of the translating process, deterministic ordering). A test builds both and
compares. This turns "boots from local units, fails from the shipped bundle" into a diff.

**Immutable and mutable parts are separate files**: the unit is never rewritten. Entry points learned at
run time and use data (last used, hits) live in a small side file per unit; a new entry list means a new
key and a new unit at the next idle pass.

**One unit, several loads**: the code pages hold nothing that depends on where the guest module was loaded;
each load has its own small private page (guest base, link slots). Test: the same image loaded twice at
different guest addresses at the same time, sharing the host code; pc-relative values, faults and outbound
links must each resolve to the right instance.

**Trust**: a checksum protects against damage, not against forgery. Units are trusted exactly as much as the
ROM image stored beside them (same directory owner, same bundle); units are never accepted from a source the
ROM itself would not be accepted from. No signatures are planned.

**Store**: `<root>/<translator id>/<host isa>/<hh>/<hash>.xu`, written to a temporary name and renamed
(atomic; safe with several phones on one store), verified by checksum when mapped, a bad unit is deleted and
the JIT takes over. Root: `build/xcache/` on the PC, `/var/cache/qembian/xcache/` on a device; an instance may
keep a private one.

**Life cycle**:
- Core ROM and ROFS: translated **when the ROM is composed** (`tools/device.py build` runs `symxlat` on the
  PC for the target host) and shipped in the device bundle, as Android pre-compiles system apps. A device
  without the units builds them itself on first boot.
- RAM-loaded and installed code (C:, E:, SIS): JIT on first run; a low-priority translation thread builds the
  unit when the machine is idle; the next load maps it. `Guest::CodeLoaded` is the hook: look up by hash, map
  or queue.
- Invalidation while running: `Guest::Invalidate` (IMB range, code segment unload) drops JIT blocks and
  unbinds links; units on disk are immutable.

**Management** is host-side only (`tools/xlat/xcache.py`, same code behind a `sydb xcache` subcommand);
nothing inside Symbian sees or controls the cache:
`stat` (size, units, hit/miss/JIT-fallback counters of the last run), `list`, `verify`, `clear` (all, one
firmware, one module, older than, other translator builds), `prewarm ROM`, `export/import` (move a warm cache
to a device). A size cap with least-recently-used eviction. Run modes: `XCACHE=rw|ro|off` (off = pure JIT, for
tests and for telling a cache bug from a translator bug).

## 7. Statistics and monitoring

Rule: **observing must not change what is observed.** Nothing on a hot path, no I/O from the phone process
while it runs, memory only. A tool that wants the numbers reads them; the phone never writes them anywhere.

### 7.1 Three levels

| Level | On | What | Cost |
|---|---|---|---|
| 0 | always | counters and histograms on **slow paths only**: translating, cache store, lookups that missed the inline cache, link binding, invalidation, faults, helper calls, stop requests | a plain add on a path that already costs hundreds of instructions; not measurable |
| 1 | per run (`XSTATS=1`) | counting code **inside** translated blocks: executions per block, inline-cache hits per site, taken exits | chosen at translation time, so normal code contains no check for it; it is an option in the cache key (separate units, the normal cache untouched) [inferred: 5-15% slower] |
| 2 | per run, or switched on live | event trace into in-memory rings (7.3), filtered by event class | one record = a counter read and a 16-byte store; slow-path events only, unless level 1 is also on |

Time is read from the CPU's counter (`CNTVCT_EL0` on arm64, `rdtsc` on x86-64): no system call.

### 7.2 What is counted (level 0)

Counters are per host thread (a plain increment in the thread's own block: no atomics, no shared cache line)
and summed by the reader. Most also exist per guest module.

| Group | Counters |
|---|---|
| Translation | blocks, guest bytes in, host bytes out (expansion); **time** split into decode / IR / emit / publish; histograms of time per block and block size; waits for the translator lock and their length |
| Where code came from | units mapped (AOT), units missing, units rejected and why (checksum, version, CPU features); blocks entered from AOT vs JIT code; **AOT misses**: entry points inside an AOT module that fell to the JIT (the quality measure of entry discovery) |
| Branches | lookups past the inline cache: found in the unit table / in the global table / not found (translate); links bound and unbound; probe-length histogram |
| Changing code | code-page write faults, pages turned volatile and back, self-check failures, re-translations; `Invalidate` calls, bytes and blocks dropped by cause (IMB range, unload, debugger, cache full) |
| Code cache | bytes used, high-water mark, flushes; per unit: mapped bytes and pages really touched (from `mincore`, asked by the tool, not by the phone) |
| Helpers | calls per instruction class (the list of instructions worth translating inline next) |
| Faults and stops | faults in translated code by type and by recovery action; access-policy refusals; stop requests and time to stop |
| Kernel boundary | exec calls per exec number (a trace option today, a counter array then) |
| Persistent cache | units written, bytes, write time (translation thread only), evictions; idle-time translation: queue length, time worked, time yielded |

**Where the time goes** is answered by sampling, not by instrumenting. The existing profiler (`hprof.cpp`,
`profsym.py`) classifies each sample's host pc as *translated JIT / translated AOT / translator / lookup and
dispatcher / helpers / kernel / idle*, and maps translated samples back to guest module and symbol through
the unit tables. One run gives both "12% of this boot was translation" and "the hottest guest function is X
in Y.dll". Off by default; 100-1000 Hz when on.

### 7.3 Trace rings (level 2): a flight recorder

- One ring per host thread, fixed size (64 KB default), fixed 16-byte records (time, event, two arguments),
  overwrite-oldest, no locks, memory only.
- Events: block translated (guest pc, size, time), unit mapped/rejected, lookup miss, link bind/unbind,
  code-page write fault, invalidation, guest fault, stop request, cache write.
- Read on demand (`sydb xlat trace`) and **always attached to a fault or watchdog dump**: when the machine
  dies, the last few thousand translator events of every thread are in the report. This is the tool for
  "it crashed after translating what?".
- Streaming to a file exists only as an explicit tool mode, done by the reader process; when it falls behind
  it reports how many records it lost instead of slowing the phone.

### 7.4 How the numbers leave the process

- **A shared statistics page**: a small memory file in the session directory, mapped by the phone process and
  by tools. Versioned header, the counter arrays per thread, the per-module table, the ring descriptors. A
  reader maps it read-only and sums; the phone does nothing extra. It also works on a hung machine.
- `sydb xlat stat` (totals and rates), `sydb xlat top` (live, per module or per process: JIT blocks, AOT
  misses, helper calls, write faults, samples), `sydb xlat trace`, `sydb xlat block ADDR` (the guest
  disassembly of one block beside its host code). The same code as `tools/xlat/xstat.py` for runs without sydb.
- **One summary per run**: at shutdown the nucleus writes one small JSON file (all level 0 totals) into the
  session directory. `htest` and `uibench.py` keep it with their results, so translation time and AOT
  coverage are followed over commits like any other measurement.
- Rare, important events (unit rejected, code cache flushed, a page turned volatile) are also one
  rate-limited line each in the serial log. Nothing periodic is ever logged.
- Per-unit use data for eviction (last used, hits) is written once at shutdown, never per use.

### 7.5 From numbers to decisions

| Reading | Decision |
|---|---|
| translation time is a large share of boot or app start | AOT coverage: look at units missing, then AOT misses per module |
| AOT misses concentrated in a few modules | improve entry discovery for their pattern (switch tables, callbacks), or seed from the registry's function lists |
| lookups past the inline cache are a large share of samples | return prediction stack, AOT call binding (P6) |
| one helper class dominates helper calls | translate that instruction inline |
| expansion ratio or touched pages high on a small-RAM host | smaller regions; more code through shared units |
| write faults or volatile pages frequent in one process | a code generator: tune the flip threshold or the self-check for its pattern |
| translator-lock waits visible | per-module locks or a second translation thread (also SMP preparation) |
| time to stop long | stop checks inside long straight-line regions |
| kernel share of samples higher than in the 32-bit build | the regression is in the kernel port, not in the translator |

### 7.6 Keeping it honest and maintainable

- One definition file lists every counter, histogram and event (name, unit, group, one-line meaning). The C
  header, the Python reader and the tables above are generated from it. A test fails on an entry without a
  description; the shared page carries the definition version, so an old tool refuses a newer page instead
  of misreading it.
- Budgets are tests: `uibench` at level 0 against a build with statistics compiled out must differ by less
  than run-to-run noise; a level 2 run must make no write system call from the phone process.
- Consistency tests: blocks translated = blocks alive + blocks dropped; bytes in the store = sum of units.
- Statistics belong to one run of one phone process. Nothing accumulates on disk except the one summary file
  per session and the cache's own unit data.

## 8. Correctness: how we know it is right

The asset no commercial translator team has: **the same ROM already runs natively** as AArch32 code on the
same kernel, on the Pixel 3a and in a test VM. That build stays supported as the `native` engine and is the
oracle.

**Oracles and what each may be trusted for** (every recorded expectation is labelled with its source):

| Source | Runs where | Authoritative for |
|---|---|---|
| native engine / AArch32 helper process on ARMv8 | the Pixel 3a; a test VM **with** `COMPAT` (the product VM without `COMPAT` cannot run it: two VM kernels) | all defined ARMv5/v6 user-mode behaviour |
| the QEMU Syborg board (ARM1176 model), `qemu-arm` | the PC | the same, as a second opinion and on the PC |
| a real phone (N95, 808) | the owner's devices, when a question needs it | ARM11-only behaviour: alignment faults, abort details, legacy and unpredictable encodings |
| IR evaluator | the PC | nothing about decoding (it shares the front end): it only separates "IR wrong" from "host code wrong" |

### 8.1 Test levels

1. Instruction level: enumerated and random encodings x random register/flag/memory states: real AArch32
   execution (a 32-bit helper process on the Pixel 3a or in the VM; `qemu-arm` on the PC)
   against each back end, with the IR evaluator as the third opinion that says which side is wrong. Any
   difference is a test case kept for ever.
2. Block level, on real code: blocks drawn from the ROM, run natively (AArch32 helper) and by the back end
   from the same state, compared after each block.
3. System level: the exec-call trace of a boot, call for call, native engine against translated (the method
   that validated `kn_efile`); the whole `htest` suite on every engine (`htest --engine native|xlat`,
   `--arch arm|a64`, later `x64`); `tests/device-smoke.sh`; `uibench.py` for time. Exact trace equality is
   for deterministic tests; for whole boots the comparison is per thread (each thread's own exec sequence)
   and by IPC relations (who sent what to whom), so harmless scheduling differences do not hide the first
   real one.
4. Cache: corrupt unit, wrong version, two writers, clear while running, one image loaded twice at two
   addresses at once, byte-identical units from the PC and the device.
5. Changing code (section 5.7), as guest test programs: write-then-run in a code chunk with and without
   `IMB_Range`, a function rewritten in a loop, a block that modifies itself, code and data on one page
   (volatile path), code on the stack, a write to a loaded code segment (must fault as on the phone), two
   threads where one rewrites what the other runs.
6. Faults, stops and lifetimes: the tests named in section 5.5; access policy: the three probes of P0.6.
Per project rule every bug fixed gets its own regression test; translator bugs get the failing encoding or
block as the test.

### 8.2 From a failing phone to a replayable test (built in P2-P3, before the first translated home screen)

The flight recorder says what happened near a crash. This is the tool that makes the first wrong result
reproducible on the PC in seconds.

| Step | What |
|---|---|
| Capture | `sydb xlat capture MODULE+OFFSET [--nth N]`: the Nth execution of a block: its guest bytes, ARM/Thumb state, input registers, CPSR, FPSCR, the guest memory it reads (with page rights), and the result: registers, flags, memory writes, exit or fault. Named by module and offset, not by raw address. Stops at an `svc` (results of exec calls are recorded, never re-issued) |
| Replay | the capture file runs through the native helper, the IR evaluator, the JIT and later the AOT code. Native = IR, JIT differs: lowering or emission. IR = JIT, native differs: decoding or shared semantics |
| First divergence | native and translated runs of the same boot compared by per-thread checkpoints at exec calls, callbacks and exceptions; the first differing interval is narrowed to a module, then a block, then re-run one guest instruction per block with chaining off, comparing flags and memory writes as well as registers |
| Keep | the capture is reduced (instructions and memory not needed for the mismatch removed) and stored as a regression test with the original module and offset; for unpredictable or CPU-dependent results the permitted outcomes and their source are recorded |
| Force rare events | test hooks to request a stop, an invalidation or an unload at a chosen point (section 5.5) |

Full captures hold firmware bytes and guest memory: they stay in `build/evidence`. A **reduced** regression
test (the few instructions and memory words needed for the mismatch, with the original module and offset)
may be committed (owner, 2026-12-01).

## 9. Speed

Expectations [inferred, to be measured]: translated user code at 60-80% of native AArch32 speed on the same
core for warm code; kernel code as fast or faster (native 64-bit, cheaper exec entry than today's trampoline);
start-up decided by the cache (a warm AOT cache means no translation during boot).
The Pixel 3a can run both builds of the same ROM: the A/B measurement is exact.
- Measured separately, never as one number: cold boot with AOT units (page cache empty), warm boot, boot
  with `XCACHE=off` (JIT only), and steady state. Steady state has three workloads: a guest CPU loop set
  (no kernel), an exec/IPC-heavy one, and a real UI interaction (`uibench.py`); the display path has been the
  bottleneck on the Pixel before and would hide a slow translator behind an unchanged frame rate.
- Target: each workload on the Pixel 3a, translated build within 1.3x of the 32-bit native build.
- Kill criterion for the design (not the goal): above 2x after P4. Then profile before any redesign.

Later options, only on measurement (P6): return prediction, flag liveness across blocks, literal folding for
ROM constants, larger regions, and **native fast paths** for a handful of hot leaf routines (`Mem::Copy`,
`Mem::Fill`, the BITGDI scanline blits) declared per firmware by module + ordinal + code hash. That last one
is a deliberate exception to "translate everything"; it is an optimisation with an identity check, never
needed for correctness.

## 10. Roadmap

Effort: one person with agents, calendar weeks, [inferred] ranges. Each phase ends with a written result here
and tests in `src/hosted/tests/` / `tests/`.

| Phase | Content | Exit criteria | Effort |
|---|---|---|---|
| **P0 facts** | The assumptions that could change the design, tested before anything is built on them. P0.1 nucleus spike: 64-bit loader + an ILP32 image with threads, futex and signals below 4 GB, including one full crossing (64-bit entry, ILP32 supervisor stack, call back into 64-bit code, a signal during the crossing, return); run in the VM and on the Pixel 3a. P0.2 instruction census of the N95 and 808 ROM + ROFS by recursive descent from known entry points: encodings **reached** counted apart from words that merely decode; per module; code bytes per image. P0.3 census of asm and ARM32 assumptions in `src/hosted`, built-in modules, stand-ins, personality patches. P0.4 baseline: today's 32-bit process under `qemu-arm`. P0.5 layout manifest: `sizeof`/`alignof`/`offsetof` of every structure shared between kernel and user side or kernel and drivers, generated and compared between the ARM32 and the ILP32 toolchain. P0.6 access probes on the native engine and the QEMU board: user code reads kernel data, writes it, jumps to a non-code page; what the memory model reports per page; what user code may write (section 5.7). | a fact sheet; sections 3 and 5 confirmed or changed; the access policy (3.4) fixed with a measured or estimated price | 1-2 |
| **P1 portable kernel** | CPU split of the platform layer (`arm/`, `a64/`); the nucleus (C); `rt/` for arm64; ILP32 build of the kernel; no user side yet | `t_*` and `nk_*` tests pass natively on arm64 in the VM (Linux without `COMPAT`); the ARM32 build unchanged and green | 2-3 |
| **P2 guest interface** | `guest/` interface; thread entry, exec, exceptions, diversions, IMB, `QueryPage`, the `ldrex` reservation moved onto it; the `native` engine re-fitted to it on ARM32 (still the 32-bit kernel); decoder, IR and the IR evaluator with instruction tests, on the PC; block capture and replay through native and IR (section 8.2) | the ARM32 hosted build runs entirely through the interface: all of `htest`, N95 and 808 home screens, no speed loss in `uibench`; the decoder covers every reached encoding of the P0.2 census; one captured EUSER block replayed and compared | 4-5 |
| **P3a first translated boot** | the JIT calling convention and its tests; a64 back end in its **plain configuration**: short blocks, flags always computed, every exit through the dispatcher (no chaining), recovery contracts, access checks, stop checks, changing code by page protection (section 5.7), helpers; statistics level 0, the sampling profiler, replay through the JIT | first the `kn_*` phone boots, then all of `htest` green on `xlat`; fault, stop and lifetime tests of section 5.5; N95 and 808 home screens translated. The plain configuration stays available for ever as a diagnostic mode | 5-7 |
| **P3b the optimised translator** | chaining, inline caches, flag liveness, longer blocks: each behind its own emitter switch (part of the cache key), each added with before/after numbers | all of P3a's tests green with every switch on and with each one off; device smoke; the three workloads of section 9 against native on the Pixel 3a (64-bit user space, same Linux kernel) | 3-4 |
| **P4 persistent cache + AOT** | unit format, store, `symxlat`, compose-time ROM units, idle-time units for RAM code, profile feedback, `xcache.py`; statistics levels 1 and 2, `sydb xlat` | coverage: zero JIT compiles of ROM code in a named workload (808 boot to idle, Menu, one app start), read from the counters; reproducible units (PC = device); cache tests (section 8.1, level 4); the four boot/steady-state measurements of section 9 within the 1.3x target or a written profile of why not | 4-6 |
| **P5 the Pixel 3a** | bundle and deploy for 64-bit (`device-bundle.py`, `platform/hosts/`), GL server and host bridge against the 64-bit process | the 808 usable on the Pixel 3a as a 64-bit process as it is in 32-bit, measured A/B; every hosted test green in a VM that cannot run 32-bit code | 2-3 |
| **P6 speed** | measured items only (section 9), each chosen from the decision table (section 7.5) | each item with before/after numbers | open |
| **P7 x86-64 (last)** | x32 kernel build, `nkern/linux/x64`, `rt/` for x86-64, the x64 back end, units for x86-64 | `htest` on the PC without a VM; `phone.py` runs the 808 as a native PC process | 6-9 |
| **then: SMP** | separate plan (section 12) | | |
| **deferred (owner 2026-12-01)** | after the first usable translated boot: the local-window placement trade-off (registry `hosted-local-window-placement`, p2-result.md, hacks.md P2) | | |

P1-P2 change the kernel while a real ARM CPU still runs the user side; P3-P4 are the product; P5 puts it on
the phone. x86-64 comes last (owner). SMP is planned separately after P5; it does not wait for P7.


## 11. What other teams could do first (optional, not blocking)

Translation needs no recovered source. Useful if recovery agents have a choice of order:
- EUSER's CPU-specific corners (atomics, `User::IMB_Range` callers, TPIDRURW use, exec stub block): they
  define the guest-visible contract of section 3.3.
- Any ROM module found by P0.2 to generate code at run time or to use unusual instructions.
- The loader path (`efile`'s code-segment calls): it drives `Guest::CodeLoaded`.

## 12. Kept open for SMP (not done here)

- No global "current guest state": contexts are per nanothread, the code cache and units are shared and
  immutable once published, link slots change by single atomic stores.
- The translation thread already exists as a separate host thread.
- Stop requests are per thread; dropped code is reclaimed by epochs.
What SMP will **not** get for free, to be designed then: `ldrex/strex` (the reservation scheme of section
5.3 relies on one running thread; with real parallelism every writer to a reserved location matters,
native kernel writes included, and neither a value compare nor naive host exclusives across a block
boundary is correct without proof and tests), `swp`, and the page-state changes of section 5.7 under
concurrent execution. So SMP is a kernel job **plus** these translator items, not a kernel job alone.

## 13. Risks

| Risk | Answer |
|---|---|
| arm64 ILP32 toolchain support fades | pinned GCC 14; kernel sources stay standard C++; fallback in section 3.1 |
| Long tail of instruction semantics (flags, shifter edge cases, VFP) | differential tests against real AArch32, the IR evaluator as the third opinion |
| Indirect-branch cost dominates (C++ virtual calls, returns) | inline caches first; prediction stack and AOT call binding in P6; measured on the Pixel A/B |
| Timing changes expose races in the ROM's start-up (seen before on hosted) | same tools as today: catches, snapshots, exec-trace compare against the native engine |
| A kernel-side phone binary turns out to be needed | not supported by design; replaced by a source stand-in as today [doubt in section 2] |
| 16 KB page hosts | later phase; memory model work, not translator work |
| Code changed behind the translator's back | host page protection on every translated page, self-checking blocks on volatile pages; `IMB_Range` not trusted (section 5.7) |
| A wild user write corrupts the kernel instead of faulting | access policy (section 3.4), probes in P0.6 |
| The access check costs too much on in-order cores (P0.6: about a cycle per check on the A55) | elision, stores-only checking, hardware keys where present; decided in P3 on measured code |
| A fault or stop leaves wrong guest state | recovery contracts per faulting instruction, fault-at-every-access tests, bounded stop checks (section 5.5) |
| A failure deep in a boot cannot be reproduced | capture, replay and first-divergence tooling before the first translated home screen (section 8.2) |
| Cache trust (a wrong unit = wrong code) | content keys, checksums, translator id in the key, `XCACHE=off`, `verify` |
| Size of the work | every phase has a measurable exit; P2 changes the kernel with a known-good CPU under it, so kernel bugs and translator bugs are never debugged together |
| Monitoring slows the phone or floods storage | level 0 costs nothing on hot paths and writes nothing; budgets are tests (section 7.6) |

## 14. Decisions (owner, 2026-12-01)

All recorded at the top ("Scope decisions"). Nothing is open. Starting point for the work: P0, brief in
`kickoff-prompt.md` (this directory).

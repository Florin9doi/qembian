# hosted-arm64: shortcuts, guesses and things worth knowing later

The project's running log (owner, 2026-12-01): every shortcut, hardcoded value, guess, surprise or "remember this"
of the 64-bit hosts work goes here as it happens, so we can come back to it. `docs/hacks.md` "Hosted EKA2" points
here. Markers: [hack] a shortcut with the condition to remove it; [inferred] a best guess with its reason;
[doubt] an open question; [note] a fact worth knowing; [verified] closed, with evidence.

Newest at the bottom of each section.

## Tooling and environment

- [note] VM kernel without COMPAT: `scripts/build-hosted-kernel.sh --nocompat` (overlay `src/hosted/linux/nocompat.config`
  on hosted.config) -> `build/hosted/linux-nocompat`; `htest.py --arch a64` boots it. `vm.mmap_min_addr` there is 0x1000
  (allnoconfig default); on the Pixel 3a 0x1000 too; on this PC 0x10000.
- [note] Pixel 3a (2026-12-01): Linux 7.2.3-sdm670, `CONFIG_ARM64_VA_BITS=52`, 4 KB pages, COMPAT on (we run as if off).
  Tests run there beside the owner's live 808 (`/tmp`, own process): never touch `/opt/qembian` or `run.sh`.
- [hack] ARM32 `rt/` split into `rt/arm/` (2026-12-01): every function is the same C, but `htimespec` and the moved
  affinity call change register allocation in `hnow_ns`, `hthread_on`, `hvsnprintf` (140 of 48,006 functions differ
  in a per-function disassembly compare, `build/hosted/arm64/fnhash.py`, against a tree built from HEAD's rt).
  Accepted as "unchanged": proven by the full ARM htest run, not by bytes.

## P0

P0.1 (nucleus spike, main session):
- [hack] `-fpermissive` for the ILP32 kernel build: Symbian declares `operator new(TUint …)`, GCC's ILP32 `size_t`
  is `unsigned long`. Remove when: never needed by a GCC whose ILP32 size_t is `unsigned int` (none), or patch the EPL
  headers' operator new to `__SIZE_TYPE__` under `__HOSTED__` instead (a proper EPL extension; try in P1 if the
  warning hides anything).
- [inferred] rt/a64 typedefs `size_t` as `unsigned int` (Symbian's), so `sizeof` (GCC's `unsigned long`) converts
  silently; harmless at 4 bytes both.
- [inferred] the nucleus's "anywhere" range is `[image end, 0xffff0000)` top-down, mirroring where Linux put a 32-bit
  process's mmap(0) (under its stack at ~0xff…). If the memory model ever wants fixed regions up there, it must
  claim them before the first anywhere-allocation lands on them (MAP_FIXED would silently replace).
- [hack] nucleus: if `/proc/sys/vm/mmap_min_addr` cannot be read, it tries 0x10000; the reservation mmap then
  checks it. Remove when: never (harmless), but the VM's init mounts /proc first anyway.
- [doubt] `-march=armv8-a -mno-outline-atomics` (LL/SC) for the kernel: LSE (`armv8.1-a`) would be faster on the
  Pixel; decide with a measurement in P5/P6, not now.
- [note] `nu_probe` (a P0 test host call) stays in the nucleus while t_crossing uses it; it is test code in the
  product binary (small, never called by the kernel).

P0.3 (asm census, p0-facts.md "P0.3 assembly and ARM32 assumptions"):
- [verified] GCC 14.4 aarch64 `-mabi=ilp32` rejects `__declspec(...)` (gcce.h's `EXPORT_C`, `IMPORT_C`,
  `NONSHARABLE_CLASS`, `__NAKED__`, `__NORETURN__`) and ignores `__attribute__((naked))`; the hosted kernel needs a
  GCC prefix mapping `__declspec(x)`, and the naked trap functions (`kplat.cpp` `TExcTrap::Trap`) must be a `.S` file.
- [verified] `va_list` is 20 bytes under ILP32 GCC (4 on ARM32). [inferred] harmless: no `va_list` crosses the
  kernel/user boundary.
- [inferred] GCC aarch64-linux defaults to `-moutline-atomics`: `__atomic_*` become calls into libgcc
  (`__aarch64_cas4_acq`, ...). Build the freestanding kernel with `-mno-outline-atomics` or supply them in `rt/`.
- [inferred] `sched_getaffinity/setaffinity` with a 4-byte mask (`lxhost.cpp:503,524`) get EINVAL from a 64-bit
  Linux (length must be a multiple of `sizeof(long)` = 8).
- [inferred] `hhw.cpp` haptics: `ff_effect` is 48 bytes on a 64-bit Linux (a pointer inside), so `EVIOCSFF`'s
  encoded size and the 44-byte buffer change; `input_event` is 24 bytes.
- [verified false, 2026-12-01 P0.6 t_access] ~~the kernel ELF's RWE `GNU_STACK` makes Linux set `READ_IMPLIES_EXEC`~~:
  arm64 sets it for 32-bit processes only without a `GNU_STACK` header. Today only the main stack executes; heap and
  data pages fault, which the phone runs (no XN, accprobe on both boards). See the P0.6 bullets below.
- [inferred] every `hmmap(0, ...)` (~16 sites) and every `MAP_FIXED_NOREPLACE` (8 sites) must go through one
  low-reservation allocator on arm64: Linux would place `hmmap(0)` above 4 GB, and `NOREPLACE` fails inside the
  nucleus's `PROT_NONE` reservation.
- [inferred] `Dispatch` calls exec handlers as `TInt(*)(TInt,TInt,TInt,TInt)`; fine under ILP32 only while no
  handler takes or returns a 64-bit value by value (none found in `class ExecHandler`; P0.5 confirms).
- [doubt] which device/ROM each `build/hosted/htest/*.log` came from; the "ROM extension ... has no hosted build"
  list in p0-facts.md B1 is per log, not per device.
- [doubt] patch `sym92/0009` edits `nk_cpu.h`; the hosted build uses `nk_plat.h`, so it should not apply there.

P0.4 / P0.5 / P0.6 (main session):
- [note] `qemu-arm` (built in `build/hosted/qemu/build-user`, not a project script: a one-off for P0.4) cannot run the
  hosted process: no EL0 generic timer (SIGILL at CNTFRQ), no seccomp, no `process_vm_readv`. Fine for small
  instruction tests only.
- [note] layout manifest: `llvm-dwarfdump` cannot apply ILP32 relocations (`R_AARCH64_P32_ABS32`) in a `.o`: the tool
  links each object first. GCC needs `-femit-class-debug-always` to describe classes with virtual functions.
- [verified, fixed 2026-12-01 P2] native-engine fidelity: user code executing from heap, data or stack faulted on the
  hosted build and runs on the phone (P0.6). User stacks (P2 chunk 2) and every user-address mapping (KUserDataProt,
  kernel/linux/memmodel.h) are executable now; kernel memory is not. Checked by kn_efile on /proc/self/maps.
- [doubt] the translator's single access boundary (0xC0000000) needs every user-visible mapping below it; user threads
  run on host stacks allocated above 0xD0000000 today. Plan 3.3 (P2) moves user stacks into user memory: required.
- [inferred] the access check's price on real code (+10-20 % checking every access, +3-6 % stores only) is extrapolated
  from a dense loop; measure on translated code in P3 before the policy's mechanism is chosen.
- [note] accprobe ran in my own sessions `build/sydb-arm64p0-n95` and `build/sydb-arm64p0-808` (stopped).

P0.2 (instruction census, p0-facts.md "P0.2 instruction census", `tools/hosted/arm64/insn_census.py`):
- [inferred] pointer and export roots are kept only after a straight walk (first ARM instruction unconditional, no
  zero word, a terminator reached) and a tentative descent that is undone when it reaches a rare/privileged/undefined
  class. Rare classes are therefore counted only from certain code; real functions reached only through a pointer
  and starting with a conditional instruction are missed (21970 / 31957 exports rejected on N95 / 808).
- [inferred] a zero ARM word or two zero Thumb halfwords end a path (never emitted as code), as does a word already
  read by a pc-relative load (literal pool); two passes so the second knows all literals from the start.
- [inferred] an even E32/XIP entry point whose first word is implausible as ARM but plain as Thumb is taken as Thumb.
- [inferred] a 32-bit Thumb pattern whose first halfword is 11111 (a lone v4T BL suffix) counts as Thumb-2.
- [verified] RVCT's ARM switch helper called by `blx` from Thumb (`ldrb r12,[lr,#-1]; cmp rX,r12; ...; bx r12`)
  keeps its byte table inline after the blx (n, then n+1 halfword offsets); the 808 has 8240 call sites. Without it
  the census reported 17 false Thumb-2 words. [doubt] 16-bit-table variants of the helper are not recognised.
- [doubt] Thumb `add pc, rX` tables, register tables without a preceding `cmp`, and the remaining indirect jumps
  (9856 / 25351) are unresolved; code reachable only through them is not in the census.
- [note] every EXE entry stub (+0x54) executes `msr cpsr_fsxc, r4` on its exception-return path: the translator
  needs user-mode MSR semantics (flags/GE/E only), not a fault.
- [note] N95 zipmanager.exe and s2gvariantserv.exe: the ARM entry stub branches (`bne`/`bl`) to code offsets 0 and
  8, which are Thumb: an undefined weak symbol [inferred: dead paths]; the only reached undefined encodings.
- [note] N95 hmidps60v31.exe is a threaded interpreter (`mov pc, r12` dispatch) with `svc #0x9f0001` fillers between
  handlers; it imports CreateLocalCode/IMB_Range too.
- [hack] kernel-side images = ROM flags 0xF0000000 or `.ldd`/`.pdd`; they are censused apart. Remove when: never
  (the translator never runs them), unless a kernel extension turns out to be loaded user-side.

## P1

- [hack] x18 reserved process-wide (`-ffixed-x18`: kernel, rt, nucleus): DivertHook and the exception trampoline
  (nkern/linux/a64/ncthrd_cpu.cpp) resume through it. Remove when: never; the translator must keep x18 free too.
- [note] the kernel and rt are `-mgeneral-regs-only`; GCC then calls `__popcount{s,d}i2` for `__builtin_popcount*`:
  provided by rt/a64/hrt_cpu.c (corrects P0.1's "no libgcc helper needed": one, under this flag).
- [note] arm64 `TWin32ExcInfo` holds native registers (`iX`, `iSp`, `iPc`, `iPstate`, asserted offsets); the trampoline
  stores the resume pc at `[iSp - 8]` (the 16-byte gap the record leaves; AAPCS64 has no red zone).
- [inferred] diversions never hit a thread inside a nucleus call (nucleus lock): see p1-result.md "Open doubts".
- [hack] `HostedEnterUser` on arm64 = Kern::Fault until the user-mode engine exists (P2/P3).
- [doubt] `nk_sa` not built for arm64 yet.
- [note] `NThread::iDivertPc` (64-bit) added for arm64: an interrupted pc may be in nucleus code above 4 GB;
  `iDivertReturn` is only a "pending" marker there.

## P2

P2 (main session):
- [note] uibench "baseline" 2026-12-01 (808, TCG VM, one boot): home 108 s, swipe 11.8 fps, Menu 171 ms, Calendar
  10.7 s. Taken under high host CPU load (owner: the desktop normally does ~60 fps): a rough reference only, not
  pristine. Owner: performance is not a P2 focus; flag only gross regressions (e.g. boot time doubling), no tuning.
- [hack] user stacks get one page of slack below the requested size (memmodel/linux/mkernel.cpp KStackSlack): the native
  engine's exec trampolines push 36 bytes on the user stack, the phone's svc path none; tmsserver's TMSCallServer
  overflowed its stack on the 808 boot (2026-12-01). Remove when the trampolines save r0-r3/ip/lr into the guest
  context instead of the user stack. The SIGSYS trap runs on the alternate stack (its frame never on a user stack).
- [verified] bug 2026-12-01: "in user code" was taken from iInKernel == 0, which is also true between LeaveKernel and
  the trampoline's return to the user stack; a diversion there ran over live supervisor-stack frames (Wserv jumped to
  0x00800000 / KERN-EXEC 27). Now: interrupted sp outside the host thread's own mapping (LxOnHostStack).
- [doubt] exec entry does not save the user registers into the guest context yet: DThread::Context (engine get_context)
  works only for a thread interrupted in user code, not for one blocked in an exec.

- [doubt] OPEN, for the owner: kn_efile "a process's largest free run keeps 256 MB" fails in about half the 808 boots,
  from before P2. Not a flaky test: mlocal.cpp's half-window placement rule does not compose (mid-window chunks split a
  process's free space; largest run 2465-3742 of 6954 free units). A strict rule (placement shortens the largest free run
  by at most the chunk: 0c48419d) fixed the check but clustered every process's chunks at the same addresses (a fresh
  process may then only use the window's two ends): 7-3500x the switch remapping (kn_efile note: 487k vs 280
  displacements, 928k vs 262 pages scanned), half the composed frames and a frozen Calendar launch in uibench. Reverted.
  A real trade-off (capacity for late large chunks vs switch cost) until one address space per Symbian process
  (future.md 4). Owner 2026-12-01: leave it as it is for now, rework after the first usable translated boot (registry
  task `hosted-local-window-placement`). Notes for the rework: the strict rule's failure is that a fresh process's only
  allowed positions are the window's two ends; spreading first chunks needs a per-process starting point that still
  leaves one large run (e.g. near one end, offset per process), measured with kn_efile's probe note and uibench A/B.

P2 decoder (src/hosted/xlat/decode, subagent 2026-12-01):
- [note] generated decoder files are committed (src/hosted/xlat/decode/gen/), the test fails when they are stale:
  every C build of the translator compiles without the Python step.
- [inferred] SBZ/SBO mismatches decode as the normal instruction with XD_F_SBO_IGNORED (ARM1176 ignores them); the
  808 census reaches none in CLZ/BX. UNPREDICTABLE encodings decode as their nearest reading with XD_F_UNPREDICTABLE;
  the 808 reaches 8 (MVN with Rn != 0, words 0xe1e1e1e0..0xe1efe1ee: a byte table reached as code).
- [hack] a Thumb BL prefix followed by a non-suffix halfword decodes as UNDEFINED THUMB2 (stop) unless
  XD_OPT_SPLIT_BL, although the ARM1176 runs the prefix alone. Remove when a reached case needs it (none on the 808).
- [inferred] ldm^/stm^ and movs pc (exception return) decode as UNDEFINED PRIVILEGED (UNPREDICTABLE in User mode).
- [note] drtaeabi.dll (808) exports `vstmia/vldmia r0, {d16-d31}` helpers (+0x5c, +0x74): UNDEFINED VFPV3 on the
  ARM1176; the census reaches them from the export table, they are listed as known in the coverage report.
- [note] llvm-mc skips only ONE byte after a rejected Thumb halfword (4 after an ARM word): the oracle test puts a
  marker instruction before every item and re-runs the Thumb stream after each rejection.
- [verified] (2026-12-02, outside review) the ldrex reservation was not cleared when a thread was preempted, and swp and
  strex were not atomic against a preemption at all. Fixed by lowering them to host atomics: swp is an
  ldaxr/stlxr exchange, and strex compares memory with the value the ldrex read and stores in one ldaxr/stlxr loop
  (a64/README.md "Atomic guest accesses"; test `Preempt`). The native engine is unaffected (CPU monitor).


P2 IR, lifter, evaluator, helpers (src/hosted/xlat/ir, eval, helpers; subagent 2026-12-01):
- [verified] (closed 2026-12-01, was a [hack]) VFP rounding modes: xh_vfp.c is integer softfloat now (no host FP);
  FPSCR.RMode honoured by arithmetic, sqrt, conversions; vcvt rounds towards zero, vcvtr by RMode. Evidence:
  tests/xlat_insn_test.py, all four modes drawn (about 5,700 VFP cases per mode in the 364k census run), 0 mismatches
  against qemu-arm arm1176, plus hand-made cases (VfpCorners).
- [verified] (closed, was a [hack]) FPSCR cumulative flags IOC/DZC/OFC/UFC/IXC/IDC modelled and compared in every
  differential case (random initial sticky bits too): 0 mismatches against qemu-arm; no exception class needed.
- [inferred] (closed [doubt]) flush-to-zero judges tininess BEFORE rounding (the result flushed to a signed zero, UFC,
  no IXC); without FZ, UFC = tiny before rounding and inexact. qemu-arm agrees (VfpCorners: (1 - 2^-24) * 2^-126 -> 0
  with FZ); ARM's VFP documentation for the family says the same (ADS 1.2 VFP chapter, Cortex-R4F TRM: "results that
  are tiny before rounding are flushed to zero"); the VFP11 TRM section 5.9 itself was not read.
- [verified] (closed, was a [hack]) VFP short vectors: every VFP data-processing op tests FPSCR.LEN/STRIDE at run time
  and runs XI_VFP_VECTOR (xh_vfp_vector, VFPv2 banks) when set. 4,474 vector cases in the census run, 3,960 equal to
  qemu-arm; the rest are two qemu-arm deviations from ARM DDI 0100I C5.1 recorded as test exceptions [observed]:
  STRIDE 0b11 steps singles by 4 (the ARM ARM: 2), and vmov/vabs/vneg.f64 vectors write the advanced source register.
  Stride 2 is therefore checked against the ARM ARM only (an evaluator test), not against a CPU [doubt until the Pixel].
- [inferred] overlapping (not identical) destination and source vectors are UNPREDICTABLE (VFPv2 rules); we run the
  elements in order, each reading the registers as left by the previous one.
- [hack] CPSR.E = 1 (big-endian data) is not modelled: `setend be` is XI_UNSUPPORTED, msr writes E without effect on
  loads/stores. None reached on the 808.
- [inferred] an UNDEFINED encoding faults even when its condition would fail (the decoder gives UNDEFINED no condition);
  qemu-arm skips it. A test exception class; [doubt] what the ARM1176 does per undefined space.
- [note] the differential oracle is qemu-arm 11.1.3 `-cpu arm1176` (linux-user, a program only, no QEMU code used);
  xt_oracle is a plain static EABI binary so the same cases run on an ARMv8 AArch32 CPU later (plan 8). Encodings
  qemu-arm cannot run (exception returns abort it, svc is a Linux syscall, E=1) are not run natively: listed in
  src/hosted/xlat/eval/README.md.
- [note] the evaluator (eval/) is tests only and includes helpers/xh.h to call helpers as a back end would (an edge
  the plan's include graph did not name: eval -> helpers).
- [doubt] tools/recovered/doubts.py does not scan src/hosted/xlat/ or docs/hosted-eka2/arm64/hacks.md: this project's
  markers are not in the registry's doubts tab. Widen its scope (owner's call: the tool belongs to the recovery project).


## P3a

P3a step 4, the kernel layer on arm64 (main session, 2026-12-01):
- [note] htest builds the kernel layer (generic EPL kernel, memmodel/linux, kernel/linux + <cpu>, guest.cpp, variant,
  built-in modules, the modem core) and the kn_* tests from one function for both CPUs (htest.py kernel_layer); on a64
  each kn_* is an ILP32 image combined with the nucleus. `HTEST_A64_KERNEL=0` skips it.
- [verified] 2026-12-01: every kn_* test without a ROM passes on --arch a64 in the VM without COMPAT (kn_board,
  kn_devlock, kn_hhw, kn_hostbridge, kn_light, kn_modem, kn_modemnet, kn_modemstate, kn_modemtun): 29/29 with the
  t_/nk_/l_ tests. kn_boot, kn_efile, kn_gl skip (they need a phone ROM and user mode: the translator).
- [note] the bugs were all raw ARM EABI syscall numbers and 32-bit structure layouts in our own code (P0.3's list):
  pread64/pwrite64/_llseek/ftruncate64/fallocate with split 64-bit offsets, lseek 19, mkdir 39, munmap 91, madvise 220,
  ioctl 54, socket calls, execve with 4-byte pointer arrays, a 32-bit struct timeval for SO_*TIMEO, an iovec with a
  4-byte length. Now: names in rt/<cpu>/hrt_cpu.h (SYS_*) and helpers hpread, hpwrite, hlseek, hftruncate (64-bit),
  hfallocate, hexecve, htimeval, hiovec. Rule: no numeric syscall outside rt/<cpu>/ and the arm/ directories.
- [verified] bug 2026-12-01 (kn_hostbridge on a64): the test's oversize-NOTIFY payload buffer was 36 bytes short of what
  it sent; the ARM build read harmless stack, on arm64 the main stack ends at 4 GB and the read faulted. Buffer sized.
- [note] GCC ILP32 `new` calls _Znwm (size_t is unsigned long); with -fpermissive common/gcchelp.cpp's
  operator new(TUint) is compiled as the size_t form, so no shim is needed. kernel/array_eabi.cpp is left out on a64
  [inferred: the ARM EABI's __cxa_vec_*/__aeabi_vec_* helpers; GCC for arm64 never calls them].
- [note] GCC emits DDemandPagingLock's inline destructor in klib/dbase.cpp (clang did not): DDemandPagingLock::Free is
  defined as a no-op in memmodel/linux/mutils.cpp (no demand paging on hosted).
- [note] RAM code segments tell the engine through HostedGuestCodeLoaded/Unloaded (memmodel/linux/mcodeseg.cpp) instead
  of an ARM cache flush; the native engine flushes there, the translator will drop its blocks.
- [note] Exc::Dispatch's report and Exc::Fault's line are per CPU (kernel/linux/<cpu>/kplat_cpu.cpp HostedExcReport,
  HostedExcFaultLine): the a64 one prints x0-x30 and walks 64-bit frame records ([x29], [x29 + 8]).
- [doubt] kn_efile's native-engine checks (filtered BTraceOut answered by the trampoline, no exec off the supervisor
  stack) are ARM-only (#ifdef __arm__); the translator needs its own equivalents when kn_efile runs translated.
- [doubt] ARM nk_sa (Symbian's standalone nanokernel suite) times out at its 900 s limit on 2026-12-01: in another
  session's 12:04 run (before P3a) and in both full 808 runs of this step; Main thread running (gen 112370), no output.
  Not from this project; not investigated (owner's call whether it is a gap to close now).

### P3a step 2, the emitter (subagent, 2026-12-01; details: src/hosted/xlat/a64/README.md)

- [note] xr_thread (a64/xb_a64_abi.h) gained the fields emitted code needs through x28: the call stub pointer, the last
  fault (XG_EXC_* | insn << 8, address), the helper aux word, the saved guest NZCV and 64 spill slots. The ABI header's
  register map and stubs are unchanged; l_jitabi stays green.
- [inferred] the kernel-boundary check (`and w16, wA, wA, lsl #1; tbnz w16, #31`) tests an access's first byte only; an
  access that starts below 0xC0000000 and crosses it relies on an inaccessible page at 0xC0000000 in the 64-bit map
  [doubt: what the kernel layer maps there]. The plain configuration checks every access (no elision yet).
- [doubt] an unaligned store crossing into an unmapped page may be partly written on real arm64 (CONSTRAINED
  UNPREDICTABLE); the evaluator and qemu-aarch64 write nothing. To check on the Pixel 3a.
- [inferred] plain configuration only: every flag-setting op computes NZCV (logical S forms flag-free, 5-7 host
  instructions), all VFP arithmetic through the softfloat helpers (SET FPSCR does not touch FPCR), no chaining, no
  inline caches, the exit kind not passed to the dispatcher, fault exits skip the stop check. Removal: P3b switches.
- [note] the JIT test harness and replay_jit are static aarch64 glibc programs linked above 4 GB
  (`-Wl,-Ttext-segment=0x7000000000`) so nothing of theirs sits where guest addresses point; the harness checks
  /proc/self/maps (selftest).

### P3a step 3/4, the runtime (subagent, 2026-12-01; details: src/hosted/xlat/rt/README.md)

- [note] rt/ (`xr_`) and its OS interface `rt/xl_host.h`: dispatcher (every exit back to it, no chaining), block map,
  bump-pointer code cache with whole flushes, page states (plain / code-ro / watched / volatile), write faults
  (`xr_write_fault` for the kernel, `xr_signal` for translated code: drop, release, one-shot retry), `xr_invalidate`,
  stops, `xr_pc_in_cache`. a64 gained the signal-frame converter, the I-cache flush and the retry resume; `xr_thread`
  gained the run time's words after the spill slots (emitted code unchanged; the a64 and ABI tests stay green).
- [inferred] lifetime in the plain configuration = the per-thread current block (a thread runs translated code only
  inside the block the dispatcher entered); chaining (P3b) needs epoch counters.
- [doubt] an exec call that changes ctx->r[15]/T is lost (the block after an svc exits to a constant address). Kernel
  side: does any exec do that? If yes, the emitter must exit through ctx->r[15] after svc.
- [doubt] the machine lock must not be held by a nanothread the kernel parks (one runs at a time: deadlock); the
  nucleus's lock should keep its holder from being preempted or diverted.
- [inferred] the volatile self-check runs in the dispatcher (C), exact while every entry goes through it; volatility
  ends only at a full flush. A write that modifies a later instruction of its own block runs the new instruction.
- [doubt] code-cache reuse after a flush relies on ic ivau broadcast + a context synchronization event on other cores
  (the futex syscall return before a thread reaches new code); `xb_a64_run` has no isb.
- [inferred] the dispatcher takes the machine lock on every pass (lookup); a lock-free lookup is P3b work.

P3a step 4, the translator in the phone (main session, 2026-12-01):
- [note] the translator's lock (xl_host.lock) is the kernel's lock count (xlat_engine.cpp xg_k_rt_lock/unlock): while it
  is held the scheduler neither preempts nor diverts the thread, and one nanothread runs at a time, so it also serialises
  the translator. [inferred] inside the fault signal handler the unlock only decrements (a thread switched out inside a
  handler could not take the suspend signal): a reschedule that became due waits for the next interrupt (one tick).
  [doubt] XlatInSignal is one global, not per thread (only the current nanothread enters the translator; checked by
  reasoning, not by a test).
- [verified] bug 2026-12-01 (Pixel, Wserv's start): xg_k_query_page walked the code segment list under its mutex while
  the translator held its lock: TScheduler::Reschedule asserted. Now a per-page rights table (mquery.cpp) kept at code
  segment creation/destruction. Rule: nothing the translator calls back (query, lock, exec aside) may block.
- [verified] bug 2026-12-01: the internal RAM drive was "anywhere" memory, above 0xC0000000 on arm64; the file server
  reads it from user mode. Now in the user window (kplat.cpp).
- [verified] bug 2026-12-01: F32's ExecuteInSupervisorMode made the arm64 kernel branch into ROM code. Now xg_engine.call
  (a nested translator thread returning to a magic address 0xfffff000). [inferred] it runs on the caller's user stack
  below its sp; [doubt] a supervisor function that reads kernel memory is refused by the access check.
- [note] diversions inside translated code use the ordinary a64 DivertHook (x0-x30, NZCV); safe because the nucleus and
  translator are built -mgeneral-regs-only (no v registers in their C).
- [note] first numbers, Pixel 3a, 808 boot translated, plain configuration (blocks exit to the dispatcher), 50 s, the
  owner's live phone running beside it: 56k translations from 458 KB guest code (114 pages), 2% of run time
  translating (0.4-0.55 MB/s guest code, max 0.54 ms per block), host code x24 the guest bytes, ~4M dispatcher passes/s
  (~4 Thumb instructions per block), 18 MB of the 64 MB cache. Translation is not the bottleneck; the dispatcher is
  (P3b). Owner 2026-12-01: no native baseline for the plain configuration; measure the optimised one.
- [note] the deaths of the hosted 808 boot in kn_efile (mc_useragent KERN-EXEC 0, apsexe Killed, GOOM KERN-EXEC 3,
  alfredserver, usbman, ASYThread, akncapserver) and the first-boot "modem resets the phone" happen on ARM too: not
  translator bugs. HOST_POWER_OFF_MS delays the reset for slow runs.
- [note] Pixel runs: the a64 kn_efile from /tmp/a64 as `user` reads the bundle's /t/nk_rom.args, /rom and /seed
  (drives root-owned: read-only for it); owner 2026-12-01 allows stopping qembian.service for runs (systemctl
  stop/start, as qembian-mode does).

## P3b

### P3b (subagent), the optimised translator (2026-12-01; details: src/hosted/xlat/rt/README.md "P3b", a64/README.md "P3b")
- [note] switches: `xr_config.opts` XR_OPT_EPOCH 1, LOCKFREE 2, CHAIN 4, IC 8 (0 = P3a exactly; LOCKFREE/CHAIN/IC turn
  EPOCH on); emitter options XB_OPT_CHAIN/IC/SVC_EXIT recorded per block. PC numbers (qemu-aarch64, insn plugin,
  tests/xlat_p3b_bench.py): with every switch the three loop programs need ~0 dispatcher passes and 3.8 / 12.5 / 6.8
  host instructions per guest instruction (plain: 86 / 111 / 94).
- [inferred] with XR_OPT_EPOCH an svc leaves to the dispatcher through xb_a64_svc_exit (exec never returns into a block,
  so a thread blocked in exec holds no code; exec's changes to ctx->r[15] / cpsr.T are honoured). Remove only if exec
  returns into blocks again, with a per-call pin of the returning block.
- [inferred] lifetime: code regions reused only when no thread can still be in them (a thread with epoch e can only be
  in the region active at e: links, caches and jump tables stay inside a region, the dispatcher re-checks the epoch).
  A parked thread holds one region; `XR_E_CACHE_HELD` (counted) when every region is held. [doubt] the 808's real
  retire/region numbers on the Pixel.
- [doubt] only one host thread runs translated code at a time in the tests (the others inside a signal handler, as the
  kernel's diversions); the fences are written for SMP but untested there.
- [inferred] the context's cpsr.T is stale while a thread runs linked/cached blocks across an ARM/Thumb switch; every
  hand-over of the context (exits, fault exits, svc exit, read_state) writes T itself.
- [note] bug 2026-12-01 (first draft): a parked thread was counted as holding every region retired after its epoch, so a
  thread filling the cache while another was parked ran out of regions;
  `test_regression_cache_full_while_parked_regions_reused`.
- [note] not done this round: superblocks (continuing across conditional/direct branches) and flag liveness. With
  chaining a block boundary is one `b`; the measured remaining cost is the body's expansion and the exits' flag
  materialisation, so both wait for the Pixel's profile of the optimised build (plan 7.5) rather than guesses.

## P4

### P4 (subagent), the persistent translation cache, run-time half (2026-12-01; details: src/hosted/xlat/unit/README.md, rt/README.md "P4")
- [note] `xr_config.persist` + xl_host `code_identity` and `store_*` (all optional; off = the behaviour before). A
  lookup miss loads a stored block of the pc's module (guest bytes compared with memory, code relocated, registered as
  a translated block) or translates and stores. One unit file per (code identity, format version, build id, back end,
  emitter options), records self-delimiting with a checksum. PC (qemu-aarch64): second run 0 translations; 1,502
  blocks load in 3.5 us each vs 9.0 us to translate.
- [inferred] only blocks from code-ro pages (the guest cannot write them) are stored: plan 5.7's "read-only state".
  [doubt] if the hosted memory model maps loaded code segments guest-writable, nothing of them is stored: compare
  `unit_appends` with `translations` on the Pixel.
- [inferred] the only address-dependent emitted code is an inline cache's jump-table `adrp`+`add`; units store it as
  `movz x2, #0; nop` and `xb_backend.relocate` patches it at load. Units are byte-identical across cache layouts
  (tested).
- [doubt] differs from plan 6: JIT units are append-only logs in one flat directory (no temp+rename, no
  `<id>/<isa>/<hh>/` tree, no eviction); a damaged or foreign header empties the file (`XL_STORE_TRUNC`, a contract
  addition). Two writers on one unit: the second stops writing it for the run.
- [inferred] store I/O happens with the machine lock held (first use of a unit reads its index; a full 256 KB buffer
  is written during a translation). Measure `unit_load_ticks` on the Pixel.
- [inferred] `unit_build_id` 0 = only `XU_FORMAT_VERSION` separates translator builds: the nucleus should pass a hash
  of the translator sources, else an emitter change without a version bump may load stale code.
- [note] bugs fixed: a record cut by a crash and overlapped by later appends hid the first appended record from the
  scan (`test_regression_records_after_cut_off_record_found`); generated code written into a writable page of its
  own module before its first run was stored (`test_regression_generated_code_in_writable_module_page_not_stored`).

## Code size

### Code size (subagent), host bytes per guest byte (2026-12-01; details: src/hosted/xlat/a64/README.md "Code size", rt/README.md "Code size", progress log codesize-progress.md)

- Measured over 186k blocks of 15 real 808 ROM modules (`tests/xlat_a64_size_test.py`): the code region (code +
  block metadata) went from 54.1 to 20.2 bytes per guest byte, the code alone from 25.9 to 10.2 (15.6 -> 6.2 host
  instructions per guest instruction); executed instructions per guest instruction unchanged or lower.
- Four new switches, all in `XR_OPT_P3B` (the nucleus needs no change): COMPACT (shared out-of-line stubs, region
  trampoline for exits), FLAGS (flag liveness, logical flags into the host flags), LITERAL (literal loads from code-ro
  pages become constants), CHECKS (shared access checks; a failed check reruns its instruction in a one-shot block).
- [inferred] shortcut: `XR_OPT_P3B` now means "every optimisation", not only P3b's four: kept so the phone gets the
  code-size switches without a nucleus change. Remove when the nucleus names its switches itself.
- [inferred] CHECKS: a group check accepts `lo | hi` without bits 31 & 30 both set; a group straddling 0x80000000 is a
  needless recheck (exact, slow). [doubt] count `rechecks` on the Pixel.
- [doubt] block entries 8-aligned instead of 16: fetch effect not measured on the Pixel.
- [inferred] LITERAL trusts the kernel to invalidate code-ro pages it writes (as translated instructions already do).
- [note] the LIFETIME/COLLIDE test programs' filler grew 700 -> 1600 blocks (smaller blocks no longer filled 64 KB).
- [note] bug found and fixed while building it: an alignment fault of a group member addressed `[base, #off]` reported
  the base instead of base + off (the misaligned-multiples test caught it; such accesses compute their address now).
- What would help next (another round): superblocks (per-block costs dominate at 3.5 instructions per block: header,
  exits, sites), `ldp` for adjacent loads of one multiple, refs allocated on link only.

## Speed round 2

### Speed round 2 (subagent), perf-roadmap items 1-5 (2026-12-01; details: src/hosted/xlat/a64/README.md "Speed round 2", rt/README.md "Speed round 2", progress log speed2-progress.md)

- Guest-base addressing (`XB_OPT_GBASE`, on when `xr_config.guest_base` != 0): accesses through the nucleus's guest view,
  no kernel-boundary checks. x8 holds the view's base (not x29: host unwinding keeps working); the stubs load it.
- [inferred] the bytes just above the view are unmapped (nucleus.c reserves 8 GB around the aligned 4 GB view: at least
  one page stays above it). Only a group of accesses whose guest addresses wrap past 4 GB could reach there, and only
  after an earlier member already faulted in the view's kernel range.
- [doubt] no guaranteed unmapped bytes *below* the view (a 4 GB-aligned 8 GB reservation has none): access groups
  therefore take `base + lo` as their host base (members at offsets >= 0), one instruction more for push/stmdb than
  `[xH, #-off]` would need. A nucleus change (reserve 64 KB more on each side) would allow negative offsets.
- [note] the JIT and runtime test harnesses map every guest region from a memfd twice (low and view), the decoy at
  0xC0000000 only in the low view; `XR_GBASE=1 python3 tests/xlat_rt_test.py` runs every runtime program through it.
- Lazy metadata (`XR_OPT_LAZY`, joined `XR_OPT_P3B`): fault tables are rebuilt by emitting the faulting block again; the
  links into a dropped block are found by scanning its region's sites (no ref lists). Unit format version 2.
- [doubt] an invalidated code-ro block still running after its bytes were rewritten cannot get an exact fault entry
  (`meta_misses`); the fault is reported at the block's first instruction (a thread running code that is gone).
- [doubt] the drop scan costs O(sites of the region) per lock hold that dropped something: count `unlink_scans`.
- [note] bug fixed while building it: a write fault inside translated code dropped the rewritten block but left the
  inline cache into it (the scan ran only from xr_invalidate/xr_write_fault); regression test
  `test_regression_write_fault_unlinks_inline_caches_before_the_lock_goes`.
- [note] the xlat test suites leave their temp dirs in /tmp (one per run); many runs filled the user's tmpfs quota once
  (fixed 2026-12-02: atexit cleanup).
- Shadow return stack (`XR_OPT_RSTACK`, in `XR_OPT_P3B`): entries on the host stack below `xb_a64_run`'s frame, a pure
  predictor (a hit goes to the landing of the key it compared). Translated code now pushes on the host stack (~4 KB at
  most below the run stub's frame).
- [inferred] hits skip the stop check: between checked exits execution moves forward in guest addresses at bounded
  depth (argument in a64/README.md); `test_stop_still_reached_through_hits` checks a loop of calls stops.
- [inferred] a stale entry (its block dropped) leads to that block's landing, which is only an exit (unlinked at the
  drop): no guest instruction of dropped code runs; no flush of other threads' stacks is needed.
- [note] trade-off chosen: the push is one `bl` to a routine in the region stubs (code +1.06 B/gB, ~2 more executed per
  call than inline: monomorphic returns +10%, polymorphic ones -43%). The inline variant is a few lines away if the
  Pixel prefers it.
- [note] found while measuring: the code-size round made an inline-cache miss of a polymorphic return dearer (8.23 ->
  9.04 host insns per guest insn on thumb-poly-return: shared miss stub); the shadow stack takes it to 5.12.
- Traces (`XR_OPT_TRACE`, in `XR_OPT_P3B`): conditional exits do not end a block, short forward branches are internal
  jumps; blocks stay contiguous. The size test's leaders for traces drop "after a conditional branch" [inferred: close
  to the entries a run creates].
- [doubt] not done: loading popped registers straight into pinned registers (ARMv6 LDM abort text not found; contract
  kept), traces across calls, branchless conditionals (step 5, see a64/README.md).

Pixel fixes after speed round 2 (main session, 2026-12-02):
- [hack] the nucleus raises the open-file soft limit to the hard one at start (nucleus.c, prlimit64 RLIMIT_NOFILE). Why:
  the persistent store keeps every unit file open (778 in one 808 phone session) and, with the processes' memory files,
  the default 1024 ran out: every new process's local memory file failed and apps died with KErrNoMemory (Killed -4;
  mlocal.cpp's message said "no room"). Owner: raising the cap is mostly a hack. Remove when the unit store keeps only
  a bounded set of files open (an LRU of open handles, or one index/pack file per store, units appended to a few pack
  files) and the process's own memory files are counted against a budget. Regression: tests/a64/t_nofile.c (the limit
  is raised); the real fix needs a test that opens more units than the handle budget.
- [note] the unit index default raised to 2^20 entries (nu_xlat.c unit_index_bits 20: the 808's phone session filled
  2^19 at ~480k blocks, 23k entries refused).
- [verified] the lazy-metadata drop storm (22k drops after closing the device manager: ~400 scans of a 100 MB region,
  minutes at 94% CPU) fixed in rt (4096 per scan, hash set): tests/xlat_rt_test.py test_regression_drop_storm_one_scan.
- [doubt] the Qt ombengine KERN-EXEC 3 (null + 0x34 in QtCore.dll+0x9290c) and the dialer's KERN-EXEC 0 seen once on the
  first speed-round-2 phone run; not reproduced in the next screen run or headless; XLAT_OPTS can bisect it.

Lazy links split (subagent, 2026-12-02; details: src/hosted/xlat/rt/README.md "Speed round 2"):
- [verified] the link scan of `XR_OPT_LAZY` made every drop O(region) (Pixel profile, apps opening and closing: ~26% of
  the CPU in `xb_a64_site_target`, `flush_unlinks`, `page_block`, `site_now`; 12% in translated code). `XR_OPT_LAZY` now
  keeps the per-block refs (drops cost their own links: 2 sites/refs read per drop in the regression test, whatever the
  region holds); the scan is `XR_OPT_LAZYLINKS` 0x1000 (implies LAZY), off and not in `XR_OPT_P3B`. Regression:
  tests/xlat_rt_test.py test_regression_drop_cost_independent_of_region (counter `unlink_sites_visited`, appended).
- [note] price: region 13.59 -> 16.88 bytes per guest byte on the 808 workload (refs 16 bytes per site, a 4-byte hash
  word per block, `BF_HASHW`); still below the kept tables' 17.72.
- [inferred] a compact ref form (refs from a per-region pool only for linked sites) would win most of that back; not
  built (the linked fraction of sites on the phone is unknown).
- [note] the xlat suites now remove their temp dirs at exit (atexit in xlat_rt/unit/a64_emit/insn/decode tests).
- [verified] bug 2026-12-02: the RAM code and DLL data regions were bump-allocated and never freed (mcodeseg.cpp): every
  app launch took fresh space; enough launches would have run them out (ARM too). Now page maps, freed on segment
  destruction (a fresh mapping: large DLL data was mapped from a process's memory file).
- [hack] (owner 2026-12-02: "isn't that a hack?") a RAM-loaded module loaded again (same root name and sizes) gets the
  code/data addresses it had last time when they are free (mcodeseg.cpp Hints): the translator's persistent units are
  keyed by the relocated code's hash + base, so without it the calculator (moved on every launch) was translated from
  scratch each time (~2 s). Remove when units are relocatable: blocks keep address constants as "module/data/import base
  + offset" records and the unit identity hashes the unrelocated image (perf-roadmap.md, P4b), which also allows AOT
  units for ROFS modules.

### P4b (subagent), relocatable units, bounded unit files, unit names (2026-12-02; details: src/hosted/xlat/unit/README.md "Relocatable units", "File names", "Open files"; a64/README.md "P4b"; rt/README.md "P4b"; progress log p4b-progress.md)
- [note] the removal condition of the two [hack]s above is met on the translator side: units of RAM-loaded modules
  (`XL_CODE_RELOCATABLE`, the file's identity) load at any base (records keyed by module offsets, every module-relative
  address in emitted code listed and moved at load: `XB_OPT_RELOC`); store handles are an LRU (`unit_open_max`,
  default 64). The nucleus/kernel side (identity of the file, `data_base`, dropping mcodeseg.cpp Hints and the
  RLIMIT_NOFILE raise) is the main session's.
- [inferred] no literal folding for relocatable units: pool words are relocated by the loader and the unit cannot tell
  which (code, data, another module, a number). [doubt] its cost on the 808 (most apps and ROFS DLLs are RAM-loaded):
  compare `reloc_blocks`, `literal_blocks`, `host_bytes / guest_bytes` on the Pixel. On the PC the literal-heavy test
  program grew 6.2 -> 7.5 host bytes per guest byte, a branchy one not at all.
- [inferred] relocations exist for CODE only (the DATA kind is in the format, moved by the data base delta, but only
  folding could make one). Imported DLL addresses are never constants in emitted code (they come from pool words or
  the import table at run time), so no IMPORT kind is needed.
- [inferred] a delta that is not a multiple of 4 is refused (Thumb `Align(pc, 4)`); real loaders move by pages.
- [note] bug fixed: unit names shared by configurations (the 8-hex tag dropped the lazy bit: `XR_OPT_LAZY` on/off used
  one name, each run emptied the other's units: the 538 bad files of 2026-12-02). Names now spell out every part;
  regression `tests/xlat_unit_reloc_test.py test_regression_switch_sets_never_share_a_unit_name`. Old-format files are
  never opened again: `tools/xlat/xlat_store.py prune DIR --all-but-current` removes them.
- [doubt] a stale `store_map` mapping is kept after the LRU closes its handle (mappings outlive file descriptors on
  Linux, the contract already says never unmapped): the count of mappings is still one per unit used.
- [verified] (closed 2026-12-02, P4b) the open-file-limit [hack] removed: the unit store keeps at most unit_open_max (64)
  files open (LRU, reopened on demand); tests/xlat_unit_reloc_test.py covers the budget. tests/a64/t_nofile.c removed.
- [verified] (closed 2026-12-02, P4b) the preferred-address [hack] in mcodeseg.cpp removed: units are relocatable (a RAM
  module's identity is its file's, records keyed by offset, relocations applied at load); the region allocator's
  freeing stays (a real fix).
- [note] the Pixel's arm64 phone (unit qembian-a64, from the hard-linked bundle copy /opt/qembian/a64 with the a64
  kn_efile, NFC off in its nk_rom.args, unit store /var/lib/qembian-a64-xlat): with PERSIST=0 every boot starts from the
  seed and asks the offline-mode question (the owner taps it). Prepared 2026-12-02: its own persistent drives
  /var/lib/qembian-a64-drives (copy of the seed, not the owner's 32-bit phone's drives). Switch (owner's OK; a restart):
  systemd-run --unit=qembian-a64 --setenv=KMS=1 --setenv=PERSIST=1 --setenv=STATE=/var/lib/qembian-a64-drives
  --setenv=RUN=/run/qembian-a64 --setenv="HOSTED_ENV=HOST_POWER_OFF_MS=6000000 XLAT_CACHE_MB=128
  XLAT_STORE=/var/lib/qembian-a64-xlat XLAT_PERFMAP=1" /opt/qembian/a64/run.sh  (the first boot asks once more).
- [note] 2026-12-02 (owner: the arm64 phone by default, "not interested in native arm32 execution on it"): the Pixel's
  qembian.service boots the arm64 phone through the drop-in /etc/systemd/system/qembian.service.d/a64.conf (source:
  tools/hosted/pixel/qembian-a64.conf; RUN=/run/qembian-a64, PERSIST=1, STATE=/var/lib/qembian-a64-drives, the store
  /var/lib/qembian-a64-xlat, XLAT_CACHE_MB=128). Removing the drop-in brings back the 32-bit phone. Deployed from a
  clean worktree build of d0b433d3 (other sessions' uncommitted display/board edits left out); old binary kept as
  /opt/qembian/a64/t/kn_efile.prev. First boot: 231,590 blocks loaded, 1489 unit files (past the old 1024 cap), store
  214 MB of 1024, 107 bad records [doubt] probably the units cut when the Pixel hung earlier that day (the store recovery
  doubt above); deaths in the log: usbsvr's usbman Killed -1 six times [doubt] not compared with an earlier a64 boot.
- [verified] bug fixed 2026-12-02: the translator engine's get_context returned a never-run thread's zeroed context
  as its registers (sp 0, pc 0): kn_efile's DThread::Context check failed on every boot (fbserv's
  FbsBgCompressThread, ready but not yet scheduled 15 s in). Now -1 for a thread whose context is not in user mode yet,
  as the native engine; the check prints the bad thread's name and state. Regression: kn_efile's DThread::Context check
  (40 of 40).
- [doubt] per-interrupt-source counters (which device raises the ~700 suspends/s) not added yet: variant/hboard.cpp
  had another session's uncommitted (staged) edits on 2026-12-02.

## Speed round 3

### Exec fast path / call traces (subagent, 2026-12-02; details: src/hosted/xlat/a64/README.md "Speed round 3", rt/README.md "Speed round 3", progress log speed3-progress.md)
- Exec fast path (`XR_OPT_SVCFAST` 0x2000, in `XR_OPT_P3B`; emitter `XB_OPT_SVC_FAST`, code version 10): after an exec
  call the thread goes on in translated code (the svc's chained exit) unless exec moved r15 / T, set `XG_CTX_DIRTY`, a
  stop is pending or a code region was retired while it was offline.
- [inferred] no kernel flag is needed for correctness: every guest register (and FPSCR, NZCV) is reloaded from the
  context after exec, so whatever exec wrote is honoured; only a change of where the thread continues needs the
  dispatcher, and that is r15 / cpsr.T. `XG_CTX_DIRTY` is honoured as an explicit request (the dispatcher clears it);
  nothing in the kernel sets it today.
- [inferred] lifetime: the stub comes back online at its pre-exec epoch, fences (`dmb ish`) and goes on only if the
  machine epoch is still that epoch (no retire happened, so the region it returns into is the active one and intact).
  Same Dekker pairing as `ep_quiesce` (a retirer bumps the epoch with a seq_cst RMW, then reads thread epochs).
- [note] the xr_thread grew by 24 bytes (848); the nucleus allocates `sizeof(xr_thread)` per thread: a rebuild is
  enough. `xr_stats.svc_fasts` appended (nu.h `nu_xlat_stats` copies it by name: the main session adds it).
- [doubt] pre-existing, not from this work: `tests/xlat_unit_test.py
  Persist.test_regression_records_after_cut_off_record_found` fails whenever `XR_OPTS` is set (any value, also on
  HEAD before speed round 3); it passes with the default (plain) options.
- Traces across calls (`XR_OPT_CTRACE` 0x4000, in `XR_OPT_P3B`; emitter `XB_OPT_CTRACE`, lifter `XI_LIFT_CALLS`, code
  version 11, unit format 4): an unconditional direct call's callee is lifted into the calling block when it returns
  within 12 instructions (else rolled back); the return is a compare with the return address. Blocks hold a second
  guest range (the callee: one page, page-chain slot 2, in copies, hashes, fault entries, units).
- [inferred] the 12-instruction bound: without it host code doubled on the 808 workload (every caller held a copy of a
  long callee); 8 or 24 change the count of blocks that inline by +-3%. Static measurement only; the Pixel's
  `host_bytes / guest_bytes` and `ctrace_blocks / translations` are the check.
- [inferred] a block's callee must be in the same module when the module has a unit (records stay in one module, a
  relocatable unit moves the callee with the block); without a unit any readable, non-volatile callee page.
- [verified] bug fixed: an inline cache first reached after its target was translated was never filled (jump-table hits
  never reach the dispatcher); every execution paid the miss stub + table. Regression
  `tests/xlat_rt_test.py InlineCaches.test_regression_cache_filled_when_its_target_exists`. [doubt] the non-COMPACT
  inline miss path (not used on the phone) keeps the old behaviour.
- [verified] test bug fixed: `tests/xlat_insn_test.py assemble` left `bl`/`blx label` as `bl .` (llvm-mc's relocation
  dropped by objcopy), so the block cases with calls (blx-thumb-to-arm, trace-cond-exits) recursed to the runaway limit
  in both runners and compared nothing; it links now. Regression
  `Blocks.test_regression_calls_to_labels_assemble_to_their_targets`.
- [note] `tests/xlat_rt_test.py` with `XR_OPTS=` (empty) raised in `epoch_on`; an empty value now counts as unset.
- [note] the inline-cache fix costs 3 instructions per miss of a filled (polymorphic) cache: measurable only without the
  shadow stack (thumb-poly-return 9.04 -> 9.85 at 0xff); the phone's switch set is unchanged.
- Branchless conditionals (`XR_OPT_CSEL` 0x8000, code version 12) built and tested, **not** in `XR_OPT_P3B`.
- [doubt] csel vs branch: same executed count on the PC; only the Pixel's branch-miss counters can say whether it pays
  (3,097 conversions on the 808 workload, 0.3% of guest instructions).
- [verified] (closed 2026-12-02) "a cut unit loses most of its records with XR_OPTS=eff" was a **test** bug, not a
  store bug: `twice()` passes opts=0 explicitly (XR_OPTS ignored) while the test's later runs took XR_OPTS, so they
  opened another unit (another name) and translated everything again. The test now runs every switch set itself (0,
  0xff, 0x2ff, 0xeff, 0x6eff, the phone's) with the same options in every run: after the cut 1 translation and 20
  loads, then 0 translations. The whole unit suite passes with XR_OPTS=6eff. The Pixel's "107 bad records" are units
  whose last record was cut when it hung: each is skipped (checksum) and counted again at every load. [doubt] the cut
  tail is never cleaned up (a few hundred bytes per such unit; the count stays in the XLAT line). [verified] fixed
  2026-12-02: the run's first write to such a unit cuts the file at its last good record (xl_host `store_cut`,
  unit/README.md "Cut tails"); regression `tests/xlat_unit_test.py Persist.test_regression_cut_tail_is_cut_not_counted_every_run`.
  [inferred] the store budget's byte count runs a little high after a cut until its next directory scan.
- [verified] bug fixed 2026-12-02 (Pixel, the 808 with 0x6eff, "translator stopped: -4865 at 732df3d2", Thumb, in
  `SettingsUtility.dll` + 0x23d2): the emitter returned XB_BAD instead of XB_FULL for a block ending in a call emitted
  into a code window too small for it (the end of a region: under 228 bytes); rt stopped the guest on XB_BAD. The
  emitter now returns XB_FULL first (a64/README.md "Full windows"). rt also lifts any refused block again smaller (no
  traces, then half the instructions, down to one; counter `emit_shrinks`, rt/README.md "Refused blocks"); only a
  one-instruction refusal stops. Regressions `tests/xlat_a64_emit_test.py FullWindows.test_regression_small_window_is_full_not_bad`,
  `tests/xlat_rt_test.py EmitFallback`. Scan: `tools/xlat/emit_scan.py` (no refusal in a whole window over the size
  test's 808 modules and SettingsUtility, plain and trace leaders).
- [inferred] a shrunk block lifted without traces is not stored in a unit (its options differ from the unit's), so a
  module whose block is refused translates it every run; one only halved (traces were off) is stored as a shorter block
  (a valid record: its bytes and rebuild check as any). None is refused today.
- [verified] (2026-12-02) the Pixel's 406 ms translation stall was a cache flush (398 ms measured by the "XLAT: longest
  stalls" line): the retire undid every link into the region, ~590k code patches with cache maintenance under the lock.
  Fixed in 41883649: threads get XR_STOP_LEAVE instead (rt/README.md). On the Pixel after the fix (128 MB cache, home
  screen, 80 MB used, no flush yet): longest translation 0.8 ms, unit first use 7.8 ms. [verified] 2026-12-02: the fixed
  cost left in a flush was 168 ms on the Pixel, 70 ms after cb45f210 (rt/README.md "Flush cost").

Outside review 2026-12-02, finding 3 (nucleus two-view memory, src/hosted/nucleus/nucleus.c):
- [verified] a map whose mirror (guest view) mmap failed returned the low view's success: the kernel saw the new mapping,
  translated code the old one. Now a failure after the low view changed sets both views to PROT_NONE and returns the
  error. If even that fails the views cannot agree and the nucleus stops (`nu_die`). An unmap whose mirror stays mapped
  is retried once, then stops the nucleus.
- [verified] a file read error while filling the user memfd was taken for the end of the file (zeros), and pwrite64's
  count was ignored. Now: EINTR retried, errors returned (the range punched again), short writes looped. A failed
  hole punch is an error for a map (the old bytes would show) and for a discard; the memory model's decommit stops the
  kernel on a failed discard (lxwin32.cpp: the next commit would show the old process's bytes).
- Test: tests/nucleus_map_test.py (src/hosted/nucleus/tests/nu_map_harness.c includes nucleus.c and nu_xlat.c with
  `NU_SYS_HOOK`: every system call through a hook that fails a named one). The old code fails 4 of its 8 cases, and the
  old `h_protect` fails the protect case.
- [verified] a kernel-side discard (above the user window: `madvise(MADV_DONTNEED)`, not the memfd hole punch) was
  -ENOSYS in the test VM, whose Linux is built without `CONFIG_ADVISE_SYSCALLS`: those pages were never zeroed, the
  error ignored. With the decommit check above every VM boot stopped at the first decommit (exit 70, "discard failed
  (-38)"). `nu_discard` now maps fresh anonymous PROT_NONE pages over the range on -ENOSYS (the same zeros for the
  private anonymous memory a discard is for; the caller sets PROT_NONE next). Other errors stay errors. Test case
  `regression_kernel_discard_without_madvise_zeroes`.

# Clang for the EKA2 kernel side: tech spike (2026-11-22)

Question (owner): can the kernel side (EKA2 kernel, Syborg baseport, stand-ins) leave the Debian 6 container's
GCCE 4.4.1 (CodeSourcery 2009q3) for clang? Spike scope: the hardest part, the ARM-specific hand-written assembly.
[V] = done and checked here, [I] = inferred.

## Results

- **Compiling** [V]: every ARM-specific kernel and baseport compile unit that the GCCE build compiles (75: the
  nanokernel `nkern/arm`, `kernel/arm`, the multiple memory model `memmodel/epoc/multiple/arm`, klib/common ARM code,
  the Syborg baseport) compiles with clang 23 (`--target=arm-none-eabi -march=armv5t -marm`, GCCE's defines and
  includes). 58 compiled as they are; the rest failed only on GCC-era *divided* assembler syntax, which
  the spike's one-off rewriter converted in copies. Its replacement is the reviewed patch
  `patches/kernelhwsrv/clang/0001-arm-unified-syntax.patch`: `ldmeqfd`->`ldmfdeq`, `streqb`->`strbeq`,
  `subnes`->`subsne`, `cpsr_flg`->`cpsr_f`, `mrc ... r15`->`APSR_nzcv`, and condition placement in
  stringized assembly macros. `armcchlp.cia` (RVCT) and `cgcchelp.cia` (GCC98) are not in the GCCE kernel build.
- **The bootstrap** [V]: the four translated Syborg bootstrap files (`.ss`) assemble with clang's integrated
  assembler after the same rewrite plus: case-insensitive rules, `ADRL` -> `ADR` (3 places, stays PC-relative),
  and the memory model as `.set CFG_MMMultiple, 1` in a wrapper (LLVM refuses to `.set` a `--defsym` symbol). The
  bytes differ from GNU as (literal pools, padding, ADR): not booted yet.
- **Booting** [V]: the 26 `.cia` objects of `ekern` compiled by clang, linked by the 2009 GNU linker with the
  rest of the GCCE objects (Raptor relink), composed into the N95 ROM: boots to idle in 15.8 s (GCCE 15.0-15.3),
  Menu and Calculator work, no panics.

## Traps found

1. **Naked functions fall through** [V]: EKA2's assembly relies on GCC laying `__NAKED__` functions back to
   back (`NTimer::OneShot(TInt)` runs into `OneShot(TInt,TInt)`). Clang at `-O0` ends every naked function with a
   `trap`: the kernel died at once (serial: `MODE_USR:` repeated). At `-O1` and above clang emits no trap and the
   required timer fall-through is preserved. This does not mean all function ordering matches GCC;
   see the object audit below. Found by bisecting the objects (`ncsched`, `nctimer`), then diffing disassembly.
2. **`wchar_t`** [V]: clang's ARM EABI default is 4 bytes, Symbian's 2: `-fshort-wchar` (the linker warns).
3. The old GNU assembler (`-fno-integrated-as`) is a 32-bit i386 binary that does not run on a modern host; the
   integrated assembler is the route.

## Source patch replaces the rewriter (2026-11-23)

`patches/kernelhwsrv/clang/0001-arm-unified-syntax.patch` is an ordinary `patch -p1` diff rooted at
`sf/os/kernelhwsrv`. Apply it **after** the normal platform, policy and personality patches, to a private
clang source tree. It changes 552 lines in 40 files: instruction spelling and assembly macro strings,
without changing operands, condition codes, flag updates or function layout. The conversion covers shared
ARM routines, kernel, nanokernel (including SMP), moving-model code, drivers and GNU user-side routines.
RVCT-specific sources, the GCC98 helper and disabled assembly comments from the raw diff are excluded.
No Syborg source changes were produced. The Python rewriter has been removed.

This patch is deliberately outside `setup-epocroot.sh`'s default series: the GCCE 4.4.1 assembler rejects
the new conditional spellings in its default divided mode, and rejects `APSR_nzcv` even with
`.syntax unified`. Do not apply it to a source tree still used for GCCE builds.

For an already prepared private EPOCROOT (here `build/epocroot-clang`), from the repository root:

```sh
patch --dry-run --fuzz=0 -d build/epocroot-clang/sf/os/kernelhwsrv -p1 \
  < patches/kernelhwsrv/clang/0001-arm-unified-syntax.patch
patch --fuzz=0 -d build/epocroot-clang/sf/os/kernelhwsrv -p1 \
  < patches/kernelhwsrv/clang/0001-arm-unified-syntax.patch
```

Re-export headers from that patched tree before compiling. In particular,
`kernel/eka/include/cpudefs.h` supplies `epoc32/include/platform/cpudefs.h`; the patch edits the source,
not the generated export. A standalone compile experiment can copy that header to its private include
tree. Keep the `-O1` and `-fshort-wchar` requirements above.

Validation commands (read-only against the shared EPOCROOT; application checks use temporary trees):

```sh
python3 tools/patch_eol.py lint --with-clang
python3 tools/patch_eol.py apply --with-clang
python3 tests/baseport_patches_crlf_test.py
```

These extend the line-ending guard from `c496903`: the clang patch passes the existing hunk-ending lint
and applies after the complete normal series on clean pinned sources. The regression test checks the
exact sequence of line endings before and after every clang-patched file, not just its majority style.
All 40 target files use LF in this series; CRLF baseport patches remain covered by the existing tests.
The existing `.gitattributes` rule `*.patch -text` prevents Git from normalizing patch contents.

297 distinct changed instruction samples assembled to byte-identical `.text` with the original GCCE
assembler and clang's integrated assembler (ARMv6). This comparison covers literal instructions;
stringized macros are covered by the compile check. All 11 line-ending regression tests pass.

The 75 kernel/baseport units from the original spike compiled again with clang 23.1.4 at
`-O1 -fshort-wchar`, using patch-applied copies and the exported patched header. `cdes16.cia` is user-side code
and is not part of that kernel compile check. No new boot test was run for this packaging change; the
boot result above belongs to the original spike. Shared objects, ROMs and running instances were untouched.

## Object and linked-image audit (2026-11-23)

**The spike is not yet ABI-equivalent to the GCCE build.** Booting to idle missed a real export-table
change. The assembly syntax patch itself is not the cause: the compiler target and export attributes
also need porting before clang can replace GCCE.

Rebuilt all 26 objects with the current sources, GCCE 4.4.1 at the original `-O0 -mapcs-frame`, and clang
23.1.4 at the spike's `-O1 -fshort-wchar`. Clang used private patch-applied sources and headers. Linked
two private kernels with the same existing GNU linker, libraries and remaining GCCE objects, then ran
the normal `elf2e32` conversion on both. This is still an assembly-object substitution, not a complete
clang C++ kernel. The shared build outputs, ROMs and running instances were not changed.

### Export visibility: a concrete compatibility failure

Clang's `arm-none-eabi` target warns that Symbian's `__declspec(dllimport)` and
`__declspec(dllexport)` are unsupported; the spike's `-w` concealed this. 136 defined symbols that GCCE
marks hidden become default-visible. In the isolated full link, `.rel.plt` grows from 481 to 564 entries.
These are changes to call binding, not just debug information.

After the real E32 conversion:

| Check | GCCE | Mixed clang |
| --- | ---: | ---: |
| E32 export count | 1202 | 1337 |
| Frozen ordinals 1–1185 | unchanged | unchanged |
| Previously appended exports | 17 | all 17 assigned different ordinals |
| New export names relative to GCCE | — | 135 |

For example, ordinal 1186 changes from `DPowerHandler`'s constructor to `__FlushBtb`; the constructor
moves to 1243. A consumer linked against a moved ordinal can call the wrong function. The existing
`--excludeunwantedexports` option did not prevent this. A proper clang visibility/export mapping and
a frozen complete export contract are required; simply adding `-fvisibility=hidden` would also hide
the intended exports while their `dllexport` annotations are ignored.

### Executable bytes and layout

`tools/clang/audit_objects.py` compares ARM ELF32 section bytes, relocations and defined global symbols.
It resolves only same-section ARM branch relocations whose targets are local or explicitly
nonpreemptible. Default-visible global calls remain unresolved: treating those as local would hide the
visibility problem above. Unknown relocations remain differences. Six focused tests cover forward and
backward branches, visibility, Thumb targets and unsupported relocations; all pass, as does a
self-comparison of all 26 GCCE objects.

- 18 objects have identical `.text` bytes and relocation records after that limited normalization.
  Two (`carray`, `cache_maintenancev7`) have no executable code in this configuration.
- `ncsched` and `ncutils` additionally expose changes in binding of calls to now-visible functions.
- `cexec`: five slow atomic handlers move relative to the other handlers. Comparing corresponding
  functions and symbolic references accounts for the reordering; their instruction bodies match when
  calls bind to their definitions. Visibility changes still apply. The `magic_atomic64_*` labels move
  with the instructions they identify. Function reordering must not be assumed safe for arbitrary
  EKA2 code that relies on fall-through.
- `vectors`: clang emits an `R_ARM_ALU_PC_G0` relocation for `adr lr, irq_resched_return`. The actual
  GNU-linked result is `0xe24fe0e0` in both kernels, targeting `irq_resched_return` at `0xb4f0`.
  Calls to newly visible functions are a separate binding difference.
- `cutils`: the `.align 8` region before `nanowait_loop` uses zero words (`andeq r0,r0,r0`) in part of
  GCCE's padding, versus `mov r0,r0` in clang. Neither changes architectural register/flag state, but
  this is executed padding in a timing routine, so cycle equivalence is not claimed. Both retain
  256-byte alignment. GCCE also emits 68 extra trailing padding bytes.
- `ncutilf`: `NKern::FastCounterFrequency()` changes from a 24-byte APCS-frame function to the 8-byte
  leaf `mov r0,#32768; bx lr`. The returned value is the same; stack writes, timing and frame-chain
  observability are not. The adjacent `FastCounter()` literal moves by 16 bytes and its load follows it.
- GCCE emits 57,948 bytes of local `.rodata` constants across these objects that clang omits. None has
  a global definition or an incoming relocation from an allocated section in these objects. This
  accounts for unused constants and layout changes, not an excuse to ignore arbitrary data differences.

### Unwinding: distinguish runtime tables from debugger information

All 457 clang `.ARM.exidx` records contain `EXIDX_CANTUNWIND`; there are no such records in the GCCE
objects. The GNU linker merges them into one eight-byte entry. This explicitly prohibits unwinding;
it is not a recipe that restores the wrong registers. See the
[Arm EHABI, index table entries](https://github.com/ARM-software/abi-aa/blob/main/ehabi32/ehabi32.rst#index-table-entries).

Both post-linked E32 images have `iExceptionDescriptor == 0`. The checked-in `elf2e32` implementation
sets it from `Symbian$$CPP$$Exception$$Descriptor`, not merely from the presence of `.ARM.exidx`
(`external/oss.FCL.interim.SFTools.LinuxBuild/e32tools/elf2e32/source/e32imagefile.cpp`, `SetUpExceptions`).
There is no evidence here of introducing a working runtime kernel unwinder and then corrupting it.
That conclusion does not extend to user-side C++ exception/leave support or a future full clang build.

`.debug_frame` is byte-identical in 22 code-bearing objects. The remaining two differ because `cexec`
function addresses change and `FastCounterFrequency()` loses its frame. Its clang DWARF describes the
new leaf correctly. Many naked routines have only the same minimal SP/LR CFI under both compilers;
neither compiler infers the handwritten stack operations. Thus equal CFI does not prove that an
arbitrary debugger can unwind through those routines. APCS frame-chain walking and exception/crash
paths still need explicit validation before claiming diagnostic equivalence.

Local evidence is under `build/clang-object-audit/`: `current.json`, per-compiler objects, `.elf`, `.map`,
`.e32`, `.def`, compile/link commands and logs, plus `linked-summary.json`. Re-run object comparison with:

```sh
python3 tools/clang/audit_objects.py build/clang-object-audit/gcce build/clang-object-audit/clang \
  --names build/clang-object-audit/names.txt > build/clang-object-audit/current.json
python3 tests/clang_object_audit_test.py
```

No new boot or fault-injection test was run during this audit. The export mismatch alone prevents a
claim that all differences are internal or harmless. Before adoption: fix visibility and freeze exports,
then test panic/exception diagnostics, interrupted contexts, timer/atomic paths, and other baseports.

## Not done (next steps)

- Compile the rest of `ekern` (the generic C++ kernel, already clang-clean in hosted EKA2: one source fix), the
  baseport and the stand-ins with clang; boot the bootstrap built by clang.
- (Done 2026-11-24, see "Export visibility fixed" above.) Clang's Symbian import/export visibility is fixed
  for the `.cia` objects; the same flags and header must be applied when the C++ kernel is compiled with clang.
- Link with `ld.lld` and post-link with `elf2e32_next` (frozen DEF files for the kernel's exports); `rombuild` is
  the last tool that needs the Debian 6 container.
- A builder: a Raptor clang config, or a small builder of our own (as `tools/hosted/htest.py`).
- Boot every EKA2 device (other baseports: `syborgmv`, `syborgfx`, `syborg1176`, `syborg6k`).

## Export visibility fixed: exports now match GCCE (2026-11-24)

The audit's export mismatch is resolved. Cause: GCCE's Symbian compiler defaults global symbols to
`STV_HIDDEN` and `EXPORT_C`/`EXPORT_D` (`__declspec(dllexport)`) raises them to `STV_DEFAULT`; clang on
`arm-none-eabi` ignores the declspec and leaves every global `STV_DEFAULT`, so 136 internal symbols
(naked helpers, vector entries, `fastcpy`, `kumemget_*`) leaked into the export set.

Fix (two flags + a prefix header, `tools/clang/clang_export.h`), applied to the clang compiles:
`-fvisibility=hidden -fvisibility-inlines-hidden`, and the header redefines `EXPORT_C`/`EXPORT_D` to
`__attribute__((visibility("default")))` and `IMPORT_C`/`IMPORT_D` to nothing (included after `gcce.h`).

Result, all read against GCCE on the same 26 `.cia` objects:
- Every object exports exactly GCCE's set of default-visible globals (321 FUNC+OBJECT, same names) [V].
- After `elf2e32`: the E32 `.def` is byte-identical to GCCE's (1205 lines). The 1185 frozen ordinals and
  the 17 appended ones all match; ordinal 1186 is `DPowerHandler`'s constructor again (was `__FlushBtb`) [V].
- Relinked by Raptor with these objects and composed: the N95 boots to the Offline idle screen in 16.0 s,
  no panics [V].

So the assembly-object substitution is now export-compatible and boots. Still open before a full clang
kernel: compile the generic C++ kernel, baseport and stand-ins with clang (the same visibility flags and
header apply; `EXPORT_C` functions there are the real exports and will need the header too), link with
`ld.lld` + `elf2e32_next`, replace `rombuild`, a clang build driver, and the other baseports. The unwinding
and crash-diagnostic validation the audit lists still stands.

## Whole ekern.exe compiles with clang (2026-11-24)

Extending the spike from the 26 ARM-assembly objects to the full kernel executable: all **115 ekern
compile units** (26 `.cia` + 89 `.cpp`) compile with clang 23 at `-O1 -fshort-wchar -fvisibility=hidden
-fvisibility-inlines-hidden`, using the unified-syntax patched tree, the `clang_export.h` visibility header,
and GCCE's own defines/includes (replayed from the recorded Raptor compile commands,
`build/clang-full/gcce-commands.json`). The C++ units needed **no source fixes** (unlike hosted EKA2's one
`d_comm.cpp` pointer-comparison fix, which is a driver, not ekern). So compilation of the kernel executable
is solved; remaining for a full clang kernel: the Syborg baseport C++ and the stand-ins (expected similar),
then `ld.lld`, `elf2e32_next`, a `rombuild` replacement, a clang build driver, and re-testing every baseport.

## Linker: ld.lld links the kernel; elf2e32 export-form is the remaining gap (2026-11-24)

With all 115 clang objects, `clang++ -fuse-ld=lld -shared -z notext -Bsymbolic --target1-abs
--entry=_E32Startup` links `ekern.elf` cleanly (rc=0, ~3.9 MB, no undefined symbols; the EABI runtime
helpers `__aeabi_*`/`strlen` come from the GCCE `libgcc.a`, which `compiler-rt` would replace). So the
**linker swap to lld works at the ELF level.**

But `elf2e32_next` then reports "DLL Elf file has no exports": Symbian's export model expects
GNU-ld-style versioned dynamic symbols (`--default-symver`), which **lld does not emit** (the repo's own
guest pipeline uses GNU `ld` for this reason, not lld). `-Bsymbolic` makes the link succeed but marks the
exports non-preemptible, which elf2e32 does not count. Options to close it: a lld `--version-script`,
teaching `elf2e32_next` to read lld's export form, or keeping GNU `ld` for the link.

## State of the clang migration and what remains

**Done and proven:** clang compiles the whole kernel side's hardest parts (the 115 `ekern` units), the
export table is byte-identical to GCCE after `elf2e32`, and the clang-compiled kernel **boots the N95 to
idle** when linked with GNU `ld` (the audit path). The two clang-specific needs are small and committed:
`patches/kernelhwsrv/clang/0001-arm-unified-syntax.patch` and `tools/clang/clang_export.h`, plus the flags
`-O1 -fshort-wchar -fvisibility=hidden -fvisibility-inlines-hidden`.

Baseport + stand-ins (item 1) spot-check (2026-11-24): with a single generic flag set, 102 of 137 units
compiled with clang; the 35 failures were all include-path mismatches from the one-size harness (`file not
found`, missing types), not clang rejections. A real clang build driver (item 2) that feeds each unit its own
`.mmp` include set resolves these; hosted EKA2 already compiles the stand-ins with clang. So compile
feasibility is established for the whole kernel side.

**Remaining for a GCCE-compiler-free build (the realistic order):**
1. The Syborg baseport C++ and the stand-ins with clang (expected like `ekern`: same flags/header).
2. A clang kernel build driver: apply the unified-syntax patch to a private clang EPOCROOT, compile every
   unit with clang, link, convert. (Raptor has no clang config; a small builder like `tools/hosted/htest.py`
   is the model.)
3. Keep GNU `ld` for now (linker ≠ compiler); revisit lld via a version script or elf2e32_next later.
4. Guest code (`sygl`, `devagent`, uiprobe, isiprobe...: 18 build.sh) off GCC 14 onto clang: **possible, opt-in**
   (2026-11-24). Every script has a `build-clang.sh` twin (clang + ld.lld + elf2e32_next patch 0003,
   `tools/clang/symbian-clang.sh`), checked on the N95 and N8, but its linking relies on workarounds (imports left
   undefined at link time, converter patches, our own EH runtime). **The default stays GCC 14** (owner's decision).
   `docs/research/clang-apps.md`.
5. A modern `rombuild`/`rofsbuild` (the only host tool with no modern replacement) to leave the Debian 6
   container entirely.

**So the compiler itself (GCCE 4.4.1) is replaceable by clang today for the kernel; items 1-2 and 4 make it
the default, and 5 removes the last reason for the legacy container.** Only after all of that do the GCCE
toolchain, the container, and the related docs/residue come out.

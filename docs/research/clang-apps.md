# Guest apps with clang: an opt-in alternative to GCC 14 (2026-11-24)

Item 4 of `docs/research/clang-kernel-spike.md` ("Remaining for a GCCE-compiler-free build"): every guest
EXE, DLL and ROM blob built by GCC 14.2 `arm-none-symbianelf` can also be built with clang 23 + ld.lld +
elf2e32_next, through one driver, `tools/clang/symbian-clang.sh`. The SDKs are used **as installed**: their
headers and their `.dso` import libraries, nothing patched, copied or regenerated.

**Status: a documented possibility, not the default.** The project builds with GCC 14 (`build.sh`); each of
the 18 scripts has an opt-in twin `build-clang.sh` (cf: `build-cfprobe-clang.sh`, `build-chprobe-clang.sh`)
that writes the same outputs. The owner kept GCC 14 because the clang path's linking needs workarounds: lld
cannot read the SDK import libraries (imports are left undefined and resolved by a patched elf2e32_next),
the converter needed six fixes for lld output, and the EH runtime is ours. Run a clang script, then the GCC
one again to get the default artifacts back.
Marks: [V] verified on a running phone or by a test, [I] inferred.

## How it works

```
 source.cpp ── clang ─────────────┐   --target=arm-none-eabi -march=armv5t (khr: armv6k+VFP), -fshort-wchar,
   (SDK headers, unchanged)       │   -fvisibility=hidden, GCCE's -D defines, preinclude tools/clang/clang_symbian.h
 startup.s ─── clang (as) ────────┤
 libsyrt.a (EABI helpers, EH) ────┤
                                  ▼
              ld.lld -shared -T tools/clang/symbian.ld      imports left undefined: no .dso is given to lld
                                  │                         (it cannot read the SDK's), PLT/GOT in the code segment
                                  ▼
              elf2e32_next --libpath=<just the named SDK .dso files>   (+ patches/elf2e32_next/0003)
                                  │   each undefined symbol is looked up by name in those .dso files; the DLL
                                  ▼   name and ordinal come from the .dso: euser{000a0000}[100039e5].dll @ 1016
                             E32 image
```

1. **Compile.** clang with GCCE's own defines (`__GCCE__`, `__EABI__`, `__MARM_ARMV5__`...; they only select
   the SDK headers' GCCE/EABI paths) and the template's preinclude `tools/clang/clang_symbian.h` (copied from
   the owner's `~/work/symbian-clang`) in place of the SDK's `gcce.h`. `IMPORT_C`/`EXPORT_C` become visibility
   attributes and the build is `-fvisibility=hidden`, so only real exports are dynamic. `-fshort-wchar` gives
   Symbian's 2-byte `TText`. No GCC header is used.
2. **Link.** ld.lld with `tools/clang/symbian.ld` (the template's script: code at 0x8000 with PLT/GOT and the
   dynamic tables in it, data at 0x400000). An EXE gets `{ local: *; }` (no export table, as before); a DLL
   gets a version script from its `.def`. The SDK `.dso` files are **not** given to lld: some have string
   tables lld rejects (trailing spaces instead of a final NUL). lld leaves the imports undefined, which a
   `-shared` link allows, and emits PLT entries (`R_ARM_JUMP_SLOT`) and `R_ARM_ABS32` for them.
3. **Convert.** elf2e32_next resolves each undefined symbol by name in the `.dso` files of `--libpath`. The
   driver gives it a directory of symlinks to exactly the libraries named for the link (the SDK's files), so a
   name two DLLs export cannot resolve to the wrong one. The DLL name and ordinal come from that `.dso`, as
   GNU ld's `.gnu.version_r` used to carry them. An import found in no `.dso` is an error.
4. **Run time.** `libsyrt.a` (built from `tools/clang/rt/`) replaces libgcc: EABI integer helpers (raw blobs
   have nothing to import them from), the template's clean-room EHABI personality `ehabi.c` (fixed, below),
   `abort()`, and the image's **exception descriptor** `exdesc.S`, which every image gets.

Use: `. tools/clang/symbian-clang.sh`, then `sc_cxxflags SDK HRH`, `sc_exe NAME SRC STARTUP OUT OBJ UID3 ...
-- libs` (one-file EXEs), or `sc_cc` / `sc_link` / `sc_e32` / `sc_def_dso` (see the script's header).
`SC_EXCEPTIONS=1` before `sc_cxxflags` = C++ exceptions. The converter is built by
`tools/clang/build-elf2e32.sh` (pinned commit + `patches/elf2e32_next/*.patch` -> `build/tools/elf2e32/`).
Tools needed: clang, ld.lld, llvm-ar/-objcopy/-nm/-readelf (clang 23.1.4 here), a host C++ compiler for
elf2e32_next.

### Exceptions (a Leave is a throw)

The 9.2 and Symbian^3 variant headers define `__LEAVE_EQUALS_THROW__`: `TRAP` is `try`/`catch` and
`User::Leave` throws through drtaeabi.dll (RVCT's EH runtime). GCCE linked libsupc++'s personality; we link
the template's `ehabi.c`. Code that does not use TRAP builds `-fno-exceptions` (devagent and the probes).
Code that includes the Avkon/UI headers must use `SC_EXCEPTIONS=1`: those headers have `TRAPD` in inline
functions, which clang will not parse without C++ exceptions, and a parse-only mode
(`-Xclang -fcxx-exceptions`) silently drops the handlers [V: tested]. Today that is uiprobe, playfile,
netap and chprobe.

What drtaeabi needs from an image [V: DRTAEABI.dll disassembly, N95; tools/probes/ehprobe on the phone]:
- an **exception descriptor** (E32 header `iExceptionDescriptor` -> `{exidx base, exidx limit, RO base,
  RO limit}`, symbol `Symbian$$CPP$$Exception$$Descriptor`). Without it the unwinder finds no table for the
  module's frames and aborts (USER-EXEC 3). The SDK's eexe.lib/edll.lib supply it (the GCC builds link them); the template's runtime does not.
- **bit 0 of the RO base word set**: drtaeabi decodes the tables as standard prel31 (GNU/clang) when it is
  set, as RVCT's RO-base-relative offsets when it is clear (lookup at DRTAEABI.dll+0x88a/+0x902).
- every descriptor word relocated: `Image$$ER_RO$$Base` must be section-relative (the template's
  `= 0x8000` made it an absolute symbol: no relocation, the RO base stayed 0x8000).
- a personality that behaves like GCC's ARM one (below).

## Findings: what had to change (each has a regression test in tests/clang_toolchain_test.py)

| # | Where | Symptom | Cause, fix |
|---|---|---|---|
| 1 | elf2e32_next | imports missing from the E32 import table | DT_PLTRELSZ was never recorded; ld.lld's `.rel.plt` is separate from DT_REL. Patch 0003 |
| 2 | elf2e32_next | `elf2e32: Can't open ...uiprobe{...}.dll` | a DLL's export version script gives lld output a `.gnu.version_d`; the converter took that as GNU-ld import versioning. Use the table only with `.gnu.version_r` |
| 3 | elf2e32_next | import named `euser{000a0000}.dso` | DLL name taken from the DSO's SONAME, not its version definition `euser{000a0000}[100039e5].dll` |
| 4 | elf2e32_next | (silently broken images) | an import no DSO exported was dropped; first-found DSO won. Error on both |
| 5 | elf2e32_next | addend = PLT0 address | a JUMP_SLOT's in-place word is lld's lazy-binding address, not an addend |
| 6 | elf2e32_next | boot hook (HALSettings.exe) USER 11 at once [V] | lld's `R_ARM_RELATIVE` has symbol 0 (GNU ld: the section symbol) -> `KInferredRelocType`, which the 9.2 loader misapplies: a literal string pointer pointed into another process. Type by target address range; one past a segment's end counts (`Image$$ER_RO$$Limit`), also when there is no data segment |
| 7 | symbian.ld | every image had a data segment | `.dynamic` was in the data segment; now in code (link-time metadata only) |
| 8 | symbian.ld | exception descriptor RO base unrelocated | `Image$$ER_RO$$Base = 0x8000` is absolute in lld; now `= .` at the start of `.text` |
| 9 | rt/exdesc.S | USER-EXEC 3 in `_Unwind_VRS_Pop` on any Leave | no exception descriptor (see above); bit 0 of the RO base = prel31 tables |
| 10 | rt/ehabi.c | KERN-EXEC 3, null + 0x48 | the personality reads the UCB from VRS r12, which only libgcc's unwinder sets; GCC's personality stores it first (`_Unwind_SetGR(ctx, 12, ucbp)`) |
| 11 | rt/ehabi.c | LSDA read from the wrong word | `barrier_cache.bitpattern[4]`; the EHABI has `[5]` (pr_cache at 0x48) |
| 12 | rt/ehabi.c | USER 0 from TRAP's `catch (...)` | the type-table entry is TARGET2; lld's is GOT-relative, read as absolute: `catch (XLeaveException&)` never matched. Decode as entry + offset -> GOT slot |
| 13 | rt/ehabi.c | USER-EXEC 3 in `__cxa_begin_catch` | the personality called `__cxa_begin_catch` itself (and the landing pad again: `_Unwind_Complete` twice), unwound the handler's frame before installing it, left r1 (the landing pad's selector) unset, and never unwound a frame it let pass. Phase logic now as GCC's |
| 14 | rt/ehabi.c | third unwind opcode lost | `bytes_left = 2` for the first word; GCC: 3 |
| 15 | linker flags | lld errors on `.def` names a DLL does not define | GNU ld ignored them: `--undefined-version` |

SDK-header incompatibilities with clang, handled without touching the SDK:
- `biditext.h:12` `enum CGraphicsContext::TTextAlign;` (no clang flag accepts it): `tools/clang/sdkshim/biditext.h`
  is a **wrapper** searched before the SDK. It includes the real file unchanged (`#include_next`) with a one-shot
  macro that turns the line into a nameless typedef and undefines itself through `_Pragma("pop_macro")`
  (H-clang-biditext in docs/hacks.md).
- S^3 `cmdefconnvalues.h` `bool T::operator==` inside its class (GCC needed `-fpermissive`): netap builds
  with `-fms-extensions`, where clang makes it a warning.
- Mixed-case and backslash `#include`s: the existing case shims in uiprobe/playfile, now matching clang's
  error text.

The template itself (`~/work/symbian-clang`) links against stubs regenerated from a symbol database
(e32parse) and patched header copies (`include_fix/`); we use neither. Its runtime has gaps 9-14, which
only show when something throws, so apps that never Leave run fine with it.

## State

All 18 GCC 14 scripts have a clang twin, checked as follows:

| Build | Output | Checked on a phone [V] |
|---|---|---|
| src/n95apps/devagent | devagent, dafs, boothook, oracle, sisinst, dbset | N95: agent up, `wg`, `ui`, `rerun`/push via dafs, pull; dbset exit 0 (opens and updates the DB); N8: agent up |
| src/n95apps/uiprobe | uiprobe.dll (ECom plugin, exceptions) | N95: `sydb ui` answers from Idle.exe through it |
| wgprobe, dsbtest, isiprobe, glsec | probes | N95: run, same exit as the GCC build (isiprobe -1 without arguments in both) |
| glprobe1 | GLES 1.1 client | N95: 120 frames, no GL error (also with the clang sygl) |
| tools/probes/ehprobe (new) | Leave/TRAP test | N95: TRAP -7, a Leave 2 frames down with 3 destructors, exit 0 |
| alfsw, cfprobe, chprobe, netap/netallow, eglprobe | S^3 probes and apps | N8: exit 0 as the GCC builds; eglprobe: EGL 1.4, 37 configs, GLES context |
| playfile | MMF player | built; imports as GCC's minus the static helpers (not run) |
| src/sygl | N95/E90 ROM blob | N95 ROM: glprobe1 through it, host GL backend |
| src/gcebe | N8-family ROM blob | N8 ROM: home screen composed |
| src/khr | S^3 libEGL/OpenVG/GLES DLLs | N8 ROM: home screen (alf over EGL), eglprobe |
| src/semc/pvr2dif | P1i ROFS DLL | header and 15 exports identical to GCC's, no imports (boot: see below) |
| src/qemu-ngage/nos-standin | EKA1 stub headers | code bytes identical; two unused GNU-ld symbols gone |

Import tables match the GCC builds apart from expected differences: division helpers are now static, clang
calls some C2/D2 constructor/destructor variants (`CBase::~CBase()` D2) that euser also exports, and code with
exceptions imports drtaeabi's EH functions.

If the clang path were made the default one day: `container/Containerfile.modern` would install clang/lld/llvm
and build elf2e32_next with patch 0003; host analysis tools that use GNU binutils (`tools/swi_map.py`,
`tools/blob_glue.py`, `tools/xipdis.py`) would move to llvm-objdump/llvm-nm.

**GCC 14 default: Leaves fixed by the SDK's own startup** [V, N95 + N8, 2026-11-24]. The GCC scripts used to
link a hand-written `startup.s` (its comment said `eexe.lib` needs armlink's region symbols), so GCC images had
no exception descriptor (patch 0001 makes a missing one legal) and the first Leave through their frames died
USER-EXEC 3 (`tools/probes/ehprobe/build.sh`). That comment was wrong: GCC 14 symbianelf's linker script
defines `Image$$ER_RO$$Base/Limit` and `.ARM.exidx$$Base/Limit`, and the SDK's `eexe.lib` (`uc_exe_.o`) /
`edll.lib` (`uc_dll_.o`) carry `Symbian$$CPP$$Exception$$Descriptor` with the RO base word already `+ 1`
(prel31 tables) -- the same four words `exdesc.S` makes for lld. Every GCC script that makes an E32 image now
links `eexe.lib` or `edll.lib` + `usrt2_2.lib` from the SDK it builds against (S60 3rd FP1 or Symbian^3, whose
descriptor object is identical): `RunThread`/`CallThrdProcEntry` set up the heap and the C++ exception globals
as the apps' own `DaRunThread` did, and `__cpp_initialize__aeabi_` runs a DLL's static constructors.
`startup.s` and `DaRunThread` remain for the clang twins only (lld does not define the RVCT names); uiprobe's
setjmp helpers moved to `fault.s` so its GCC link has no `_E32Dll` of its own. alfsw now imports scppnwdl and
drtaeabi (the SDK startup needs them). Not changed: pvr2dif (freestanding, no SDK, no C++, no imports), sygl and
gcebe (ROM blobs), nos-standin (EKA1). Checked: N95 ehprobe 0 failures, agent/`wg`/`ui`/dbset; N8 test ROM with
the new khr: home screen, eglprobe (EGL 1.4, 37 configs), alfsw/cfprobe/chprobe/netap exit 0, boot panics as the
stock N8 ROM. Test: `tests/gcc_startup_test.py`.

- The template's E32 differences we keep: UID2 stays as given (e32parse writes 0x20004C45 for 0), code
  includes the dynamic tables (the template's layout, ~1-2 KB per image).
- elf2e32_next's `Segment()` null-header comparison (finding 6) affects symbol-based relocations to unmapped
  addresses too; only the RELATIVE path is fixed.

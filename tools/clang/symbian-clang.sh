# shellcheck shell=bash
# Guest Symbian builds with a full clang toolchain (no arm-none-symbianelf GCC/binutils), after the owner's
# ~/work/symbian-clang pipeline (docs/research/clang-apps.md). The SDK is used exactly as installed: its
# headers, and its .dso import libraries read only by the post-linker.
#   clang (arm-none-eabi, armv5t, -fshort-wchar, hidden visibility, tools/clang/clang_symbian.h preinclude)
#   -> ld.lld + tools/clang/symbian.ld, imports left undefined (lld cannot read some SDK .dso files)
#   -> elf2e32_next: each import found by name in the SDK .dso files of the libraries named for the link,
#      DLL name and ordinal from that .dso (tools/clang/build-elf2e32.sh builds it)
# Source this file from a build.sh, then:
#   sc_cxxflags SDKDIR HRH [extra]    sets SC_CXXFLAGS (C++ against the SDK headers; HRH = variant header)
#   sc_cc OBJ SRC FLAGS...            compile (C, C++ or assembly by extension)
#   sc_link exe|dll ELF SONAME ENTRY [--exports VERSFILE] OBJS... -- LIBS...
#                                     ld.lld; LIBS = import library names (euser, avkon) or .dso paths, kept for sc_e32
#   sc_e32 ELF OUT ELF2E32-ARGS...    elf2e32_next with --libpath = exactly the link's LIBS
#   sc_def_dso DEF LINKAS OUT.dso     an import library from a .def (a DLL the SDK has none for)
#   sc_rt                             our static runtime (EABI helpers, EH personality), linked into every image
# Tools: $CLANG (clang), $LLD (ld.lld), $SC_ELF2E32 (build/tools/elf2e32/elf2e32_next, built on first use).
SC_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SC_DIR="$SC_ROOT/tools/clang"
SC_CLANG="${CLANG:-clang}"
SC_LLD="${LLD:-ld.lld}"
SC_ELF2E32="${SC_ELF2E32:-$SC_ROOT/build/tools/elf2e32/elf2e32_next}"

sc_die() { echo "symbian-clang: $*" >&2; exit 1; }
for _t in "$SC_CLANG" "$SC_LLD" llvm-readelf; do command -v "$_t" >/dev/null || sc_die "$_t not found"; done
_stale=""; for _p in "$SC_ROOT"/patches/elf2e32_next/*.patch; do [ "$_p" -nt "$SC_ELF2E32" ] && _stale=1; done
if [ ! -x "$SC_ELF2E32" ] || [ -n "$_stale" ]; then
  [ "$SC_ELF2E32" = "$SC_ROOT/build/tools/elf2e32/elf2e32_next" ] || sc_die "$SC_ELF2E32 is older than patches/elf2e32_next"
  "$SC_DIR/build-elf2e32.sh" >/dev/null || sc_die "cannot build elf2e32_next (tools/clang/build-elf2e32.sh)"
fi

# sc_cxxflags SDKDIR HRH [extra -I/-D ...]: GCCE's defines (the SDK headers select their GCCE/EABI paths by
# them; no GCC is involved) with the template's preinclude in place of the SDK's gcce.h. Callers add
# -D__EXE__/-D__DLL__ and their own -O/-W flags.
sc_cxxflags() {
  local sdk="$1" hrh="$2"; shift 2
  SC_SDK="$sdk"
  # SC_EXCEPTIONS=1: C++ exceptions (a Leave is a throw on 9.x: the variant .hrh defines __LEAVE_EQUALS_THROW__,
  # so TRAP is try/catch). Needed by every source that includes an SDK header with TRAP in an inline (the
  # Avkon/UI headers): clang will not parse `try` otherwise, and a parse-only mode would drop the handlers.
  local eh=(-fno-exceptions); [ "${SC_EXCEPTIONS:-0}" = 1 ] && eh=(-fexceptions -fcxx-exceptions)
  SC_CXXFLAGS=(
    --target=arm-none-eabi -march=armv5t -marm -mfloat-abi=soft -fno-pic -std=gnu++98
    -nostdinc "${eh[@]}" -fno-rtti -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin
    -fvisibility=hidden -fvisibility-inlines-hidden -ffunction-sections
    -Wno-return-stack-address -Wno-c++11-narrowing -Wno-unknown-attributes -Wno-ignored-attributes
    -Wno-deprecated-register -Wno-dynamic-exception-spec -Wno-invalid-offsetof -Wno-unused-value
    -Wno-writable-strings -Wno-null-conversion -Wno-inline-new-delete -Wno-nonportable-include-path -Wno-missing-declarations
    -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__
    -D_UNICODE -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL
    -D__PRODUCT_INCLUDE__="\"$sdk/include/variant/$hrh\""
    -include "$SC_DIR/clang_symbian.h" "$@" -I"$SC_DIR/sdkshim" -I"$sdk/include" -I"$sdk/include/variant"
  )
}

sc_cc() { local obj="$1" src="$2"; shift 2; "$SC_CLANG" -c "$@" -o "$obj" "$src" || sc_die "compile $src failed"; }

# sc_libdir DIR LIBS...: DIR = symlinks to just these import libraries (the SDK's files, unchanged), so a
# name two DLLs export cannot resolve to one the program does not link against
sc_libdir() {
  local dir="$1"; shift
  rm -rf "$dir"; mkdir -p "$dir"
  local l f
  for l in "$@"; do
    case "$l" in
      */*) f="$l" ;;
      *) [ -n "${SC_SDK:-}" ] || sc_die "sc_cxxflags first (it names the SDK)"
         f="$SC_SDK/release/armv5/lib/$l.dso"
         [ -f "$f" ] || f=$(find "$SC_SDK/release/armv5/lib" -maxdepth 1 -iname "$l.dso" | head -1)
         [ -n "$f" ] && [ -f "$f" ] || sc_die "no import library $l.dso in $SC_SDK/release/armv5/lib" ;;
    esac
    ln -sf "$f" "$dir/$(basename "$f")"
  done
}

# sc_link exe|dll ELF SONAME ENTRY [--exports VERSFILE] OBJS... -- LIBS...
# An EXE gets a version script that makes every symbol local (no export table, as the GNU-ld builds had);
# a DLL passes its own (the .def's names global).
sc_link() {
  local kind="$1" elf="$2" soname="$3" entry="$4"; shift 4
  local vers=""
  if [ "${1:-}" = "--exports" ]; then vers="$2"; shift 2; fi
  local objs=(); while [ $# -gt 0 ] && [ "$1" != "--" ]; do objs+=("$1"); shift; done
  [ "${1:-}" = "--" ] && shift
  sc_libdir "${elf%.elf}.libs" "$@"
  if [ "$kind" = exe ] && [ -z "$vers" ]; then vers="${elf%.elf}.vers"; echo "{ local: *; };" > "$vers"; fi
  "$SC_LLD" --target1-abs -nostdlib -shared -Bsymbolic -z notext --undefined-version \
    --entry "$entry" -u "$entry" -u 'Symbian$$CPP$$Exception$$Descriptor' -T "$SC_DIR/symbian.ld" -soname "$soname" ${vers:+--version-script "$vers"} \
    -Map "${elf%.elf}.map" "${objs[@]}" "$(sc_rt)" -o "$elf" || sc_die "link $elf failed"
  # elf2e32_next reads the dynamic tables at file offset = address: true when the code segment's file
  # offset equals its address (0x8000), which symbian.ld gives; check rather than trust it
  local seg; seg=$(llvm-readelf -lW "$elf" | awk '$1=="LOAD" && !n++')
  [[ "$seg" == *"0x008000 0x00008000"* ]] \
    || sc_die "$elf: code segment not at file offset 0x8000 (elf2e32_next would misread it)"
}

# sc_e32 ELF OUT ARGS...: ARGS as elf2e32 (--targettype, --uid1..3, --sid, --vid, --capability, --heap,
# --stack, --definput, --dso, --linkas, --fpu); imports from the libraries sc_link was given.
sc_e32() {
  local elf="$1" out="$2"; shift 2
  local log="${elf%.elf}.e32.log"
  rm -f "$out"
  "$SC_ELF2E32" --elfinput="$elf" --output="$out" --libpath="${elf%.elf}.libs" --compressionmethod=none "$@" \
    >"$log" 2>&1 && [ -s "$out" ] || { cat "$log"; sc_die "elf2e32 $elf failed (log $log)"; }
  grep -i "error\|warning" "$log" || true
}

sc_def_dso() {
  "$SC_ELF2E32" --definput="$1" --dso="$3" --linkas="$2" >/dev/null || sc_die "import library from $1 failed"
}

# sc_rt: libsyrt.a, linked statically as libgcc was: the EABI integer helpers (rt/aeabi_rt.c; raw blobs have
# no DLL to import them from), the template's clean-room EHABI personality (rt/ehabi.c, for code built with
# exceptions), abort() (rt/abort.c) and the image's exception descriptor (rt/exdesc.S, forced into every
# image by sc_link). Separate archive members: a blob pulls only arithmetic.
sc_rt() {
  local dir="$SC_ROOT/build/tools/syrt" out="$SC_ROOT/build/tools/syrt/libsyrt.a" f stale=""
  for f in aeabi_rt.c ehabi.c abort.c exdesc.S; do [ "$SC_DIR/rt/$f" -nt "$out" ] && stale=1; done
  if [ ! -f "$out" ] || [ -n "$stale" ]; then
    mkdir -p "$dir"
    for f in aeabi_rt.c ehabi.c abort.c exdesc.S; do
      "$SC_CLANG" -c --target=arm-none-eabi -march=armv5t -marm -mfloat-abi=soft -O2 -ffreestanding -fno-builtin \
        -fno-unwind-tables -fno-asynchronous-unwind-tables -o "$dir/${f%.*}.o" "$SC_DIR/rt/$f" || sc_die "rt $f failed"
    done
    rm -f "$out"; llvm-ar rcs "$out" "$dir/aeabi_rt.o" "$dir/ehabi.o" "$dir/abort.o" "$dir/exdesc.o"
  fi
  printf '%s\n' "$out"
}

# sc_exe NAME SRC STARTUP.s OUTDIR OBJDIR UID3 [--uid2 X] [--sid X] [--caps C] [--heap MIN,MAX] [--stack N]
#        [--cflag F]... -- LIBS...
# One EXE from one source file (after sc_cxxflags): compile, link, convert; prints the result like `ls -la`.
sc_exe() {
  local name="$1" src="$2" startup="$3" out="$4" obj="$5" uid3="$6"; shift 6
  local uid2=0x00000000 sid="$uid3" caps=None heap=0x1000,0x100000 stack=0x5000 cflags=()
  while [ $# -gt 0 ] && [ "$1" != "--" ]; do
    case "$1" in
      --uid2) uid2="$2" ;; --sid) sid="$2" ;; --caps) caps="$2" ;; --heap) heap="$2" ;; --stack) stack="$2" ;;
      --cflag) cflags+=("$2") ;; *) sc_die "sc_exe: unknown option $1" ;;
    esac; shift 2
  done
  [ "${1:-}" = "--" ] && shift
  mkdir -p "$out" "$obj"
  local link="$name{000a0000}[$(printf "%08x" "$uid3")].exe"
  sc_cc "$obj/startup.o" "$startup" --target=arm-none-eabi -march=armv5t -marm -Wno-deprecated
  sc_cc "$obj/$name.o" "$src" "${SC_CXXFLAGS[@]}" -O2 "${cflags[@]}"
  sc_link exe "$obj/$name.elf" "$link" _E32Startup "$obj/startup.o" "$obj/$name.o" -- "$@"
  sc_e32 "$obj/$name.elf" "$out/$name.exe" --targettype=EXE --linkas="$link" \
    --uid1=0x1000007a --uid2="$uid2" --uid3="$uid3" --sid="$sid" --vid=0x0 \
    --capability="$caps" --fpu=softvfp --heap="$heap" --stack="$stack"
  ls -la "$out/$name.exe"
}

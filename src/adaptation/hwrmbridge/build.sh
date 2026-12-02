#!/usr/bin/env bash
# Builds our HWRM adaptation plug-ins over the host bridge (src/adaptation/hwrmbridge, docs/hostbridge/light.md,
# haptics.md) against the S60 3rd FP1 (9.2) SDK with GCC 14.2 symbianelf + elf2e32_next (the flow of
# src/n95apps/*/build.sh), into build/adaptation/hwrmbridge/:
#   lightsadaptation.dll   ECom plug-in, dll uid 0x10204CE1 (implementation 0x10204CB3, "HWRMLight")
#   vibraadaptation.dll    ECom plug-in, dll uid 0x10204CE2 (implementation 0x10204CB4, "HWRMVibra")
#   hapticsadaptation.dll  ECom plug-in, dll uid 0x2001CB6D (implementation 0x2001CB6E)
#   hostbridge.dll         copied from build/n95apps (src/standins/hostbridge/user/build.sh, built first)
#   <name>.rsc             the registrations (not needed in the 808's ROM: its ECom SPI keeps the firmware's)
# File names and dll uids are the 808's own: ECom loads Z:\sys\bin\<name>.dll by the name of its registration and
# checks the uid. The profile puts the DLLs into a ROFS image ([[rom.rofs_add]], H-hwrm-hostbridge), where they
# shadow the XIP originals of the core image (the composite Z: looks in the ROFS images before the core).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
"$ROOT/src/standins/hostbridge/user/build.sh" >/dev/null
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
GNUPOC="${GNUPOC:-$HOME/work/gnupoc-package/tools}"
LIBDIR="$SDK/release/armv5/lib"
OUT="$ROOT/build/adaptation/hwrmbridge"; OBJ="$OUT/obj"
mkdir -p "$OUT" "$OBJ"
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
cc() {	# cc SRC OBJ
  "$GCC-g++" -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98 \
    -nostdinc -fexceptions -fno-rtti -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin \
    -Wall -Wno-attributes -Wno-narrowing -Wno-return-local-addr -Wno-unused-variable \
    -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__ \
    -D__DLL__ -D_UNICODE -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL \
    -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os_v9.2.hrh\"" -include "$OBJ/gcce_fixed.h" \
    -I"$HERE/inc" -I"$ROOT/src/standins/hostbridge" -I"$SDK/include" -I"$SDK/include/variant" -I"$SDK/include/gcce" \
    -o "$2" "$1"
}
cc "$HERE/src/bridgecore.cpp" "$OBJ/bridgecore.o"
LIBS="$OBJ/lib"; rm -rf "$LIBS"; mkdir -p "$LIBS"; ln -s "$LIBDIR"/* "$LIBS/"; ln -s "$ROOT/build/n95apps/hostbridge.dso" "$LIBS/"
LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
SUPCXX="$(dirname "$GCC")/../arm-none-symbianelf/lib/libsupc++.a"
echo "HWRMBRIDGE { global: _Z24ImplementationGroupProxyRi; local: *; };" > "$OBJ/plugin.vers"
build_one() {	# build_one NAME SRC DLLUID EXTRA_DSO...
  local name=$1 src=$2 uid=$3; shift 3
  local link="$name{000a0000}[${uid#0x}].dll" dsos=()
  for d in euser ecom "$@" scppnwdl drtaeabi dfpaeabi; do dsos+=("$LIBDIR/$d.dso"); done
  cc "$HERE/src/$src.cpp" "$OBJ/$src.o"
  # startup: the SDK's own edll.lib + usrt2_2.lib (static constructors, the image's exception descriptor: TRAP works)
  "$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 \
    --version-script "$OBJ/plugin.vers" --entry _E32Dll -u _E32Dll -soname "$link" \
    "$SDK/release/armv5/urel/edll.lib" "$OBJ/$src.o" "$OBJ/bridgecore.o" "$SDK/release/armv5/urel/usrt2_2.lib" \
    "${dsos[@]}" "$ROOT/build/n95apps/hostbridge.dso" "$SUPCXX" "$LIBGCC" -o "$OBJ/$name.elf"
  # writable static data would make a ROM-loaded plug-in need its own data chunk per process: keep it at none
  local rw; rw=$("$GCC-size" -A "$OBJ/$name.elf" | awk '$1 ~ /^\.(data|bss)$/ {s += $2} END {print s + 0}')
  [ "$rw" -eq 0 ] || { echo "$name: $rw bytes of writable static data (make it const)"; exit 1; }
  "$E2E" --elfinput="$OBJ/$name.elf" --output="$OUT/$name.dll" --targettype=PLUGIN --linkas="$link" \
    --uid1=0x10000079 --uid2=0x10009D8D --uid3="$uid" --sid="$uid" --vid=0x0 --capability=All-TCB \
    --fpu=softvfp --definput="$HERE/hwrmbridge.def" --dso="$OBJ/$name.dso" \
    --libpath="$LIBS" --compressionmethod=none >"$OBJ/$name-e2e.log" 2>&1 || { cat "$OBJ/$name-e2e.log"; exit 1; }
  grep -i "error\|warning" "$OBJ/$name-e2e.log" || true
  cpp -P -I"$SDK/include" "$HERE/rss/$name.rss" -o "$OBJ/$name.rpp"
  PATH="$PATH:$GNUPOC/petran-1.1.0/e32uid" "$GNUPOC/rcomp-7.0.1/src/rcomp" -o"$OUT/$name.rsc" \
    -s"$OBJ/$name.rpp" -u < /dev/null >/dev/null
}
build_one lightsadaptation lights 0x10204CE1
build_one vibraadaptation vibra 0x10204CE2
build_one hapticsadaptation haptics 0x2001CB6D estor
cp "$ROOT/build/n95apps/hostbridge.dll" "$OUT/hostbridge.dll"
ls -la "$OUT"/*.dll "$OUT"/*.rsc

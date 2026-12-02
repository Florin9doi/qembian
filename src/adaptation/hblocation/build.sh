#!/usr/bin/env bash
# Builds our agpsnpeintegmodule.dll over the host bridge's `location` service (src/adaptation/hblocation,
# docs/hostbridge/location.md, hack H-location-hostbridge) against the S60 3rd FP1 (9.2) SDK with GCC 14.2 symbianelf +
# elf2e32_next (the flow of src/adaptation/hbclock/build.sh), into build/adaptation/hblocation/:
#   agpsnpeintegmodule.dll   ECom plug-in, dll uid 0x102871e5 (implementation 0x102871e3, interface 0x10281d73)
# File name and dll uid are the 808's own: ECom loads Z:\sys\bin\agpsnpeintegmodule.dll by the name of the firmware's
# registration (kept, with locmods/agpsintegmodule.ini) and checks the uid; the profile adds it to ROFS3
# ([[rom.rofs_add]]), where it shadows the ROFS1 original. The host bridge is reached through hostbridge_inline.h (only
# euser). lbs is linked against the Symbian^3 SDK's import library: TPositionExtendedSatelliteInfo's constructor
# (ordinal 406) is not in the 9.2 one; the other ordinals are the same (frozen .def). lbslocdatasource.dll is not
# linked: the base class is declared with the 808's layout (hblocation.cpp).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
S3LIB="${S3SDKLIB:-$HOME/work/Nokia_Symbian3_SDK_v1.0/epoc32/release/armv5/lib}"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
LIBDIR="$SDK/release/armv5/lib"
OUT="$ROOT/build/adaptation/hblocation"; OBJ="$OUT/obj"
mkdir -p "$OUT" "$OBJ"
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
# the SDK's LBS headers include with another case (<LbsPosition.h>): compile, link each header the compiler misses under
# its literal name to the real file (case-insensitive), repeat (as src/n95apps/hbtest/build.sh)
SHIM="$OBJ/ci"; mkdir -p "$SHIM"
compile() { "$GCC-g++" -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98 \
  -nostdinc -fexceptions -fno-rtti -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin \
  -Wall -Wno-attributes -Wno-narrowing -Wno-return-local-addr -Wno-unused-variable \
  -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__ \
  -D__DLL__ -D_UNICODE -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL \
  -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os_v9.2.hrh\"" -include "$OBJ/gcce_fixed.h" \
  -I"$HERE/inc" -I"$ROOT/src/standins/hostbridge" -I"$SDK/include" -I"$SDK/include/variant" -I"$SDK/include/gcce" -I"$SHIM" \
  -o "$OBJ/hblocation.o" "$HERE/src/hblocation.cpp"; }
for i in $(seq 30); do
  if compile 2> "$OBJ/cc.err"; then cat "$OBJ/cc.err"; break; fi
  miss=$(grep -oE 'fatal error: [^:]+: No such file' "$OBJ/cc.err" | sed -E 's/fatal error: (.*): No such file/\1/' | head -1 || true)
  [ -n "$miss" ] || { cat "$OBJ/cc.err"; exit 1; }
  real=$(find "$SDK/include" -maxdepth 1 -iname "$miss" | head -1 || true)
  [ -n "$real" ] || { cat "$OBJ/cc.err"; exit 1; }
  ln -sf "$real" "$SHIM/$miss"
done
LIBS="$OBJ/lib"; rm -rf "$LIBS"; mkdir -p "$LIBS"; ln -s "$LIBDIR"/* "$LIBS/"
rm -f "$LIBS/lbs.dso" "$LIBS/lbs{000a0000}.dso"
ln -s "$S3LIB/lbs.dso" "$LIBS/lbs.dso"; ln -s "$S3LIB/lbs{000a0000}.dso" "$LIBS/lbs{000a0000}.dso"
LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
SUPCXX="$(dirname "$GCC")/../arm-none-symbianelf/lib/libsupc++.a"
echo "HBLOCATION { global: _Z24ImplementationGroupProxyRi; local: *; };" > "$OBJ/plugin.vers"
name=agpsnpeintegmodule uid=0x102871e5
link="$name{000a0000}[${uid#0x}].dll"
dsos=()
for d in euser ecom scppnwdl drtaeabi dfpaeabi; do dsos+=("$LIBDIR/$d.dso"); done
dsos+=("$S3LIB/lbs.dso")
# startup: the SDK's own edll.lib + usrt2_2.lib (static constructors, the image's exception descriptor: TRAP works)
"$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 \
  --version-script "$OBJ/plugin.vers" --entry _E32Dll -u _E32Dll -soname "$link" \
  "$SDK/release/armv5/urel/edll.lib" "$OBJ/hblocation.o" "$SDK/release/armv5/urel/usrt2_2.lib" \
  "${dsos[@]}" "$SUPCXX" "$LIBGCC" -o "$OBJ/$name.elf"
# writable static data would make a ROM-loaded plug-in need its own data chunk per process: keep it at none
rw=$("$GCC-size" -A "$OBJ/$name.elf" | awk '$1 ~ /^\.(data|bss)$/ {s += $2} END {print s + 0}')
[ "$rw" -eq 0 ] || { echo "$name: $rw bytes of writable static data (make it const)"; exit 1; }
"$E2E" --elfinput="$OBJ/$name.elf" --output="$OUT/$name.dll" --targettype=PLUGIN --linkas="$link" \
  --uid1=0x10000079 --uid2=0x10009D8D --uid3="$uid" --sid="$uid" --vid=0x0 --capability=All-TCB \
  --fpu=softvfp --definput="$HERE/hblocation.def" --dso="$OBJ/$name.dso" \
  --libpath="$LIBS" --compressionmethod=none >"$OBJ/$name-e2e.log" 2>&1 || { cat "$OBJ/$name-e2e.log"; exit 1; }
grep -i "error\|warning" "$OBJ/$name-e2e.log" || true
ls -la "$OUT/$name.dll"

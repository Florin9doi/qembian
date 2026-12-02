#!/usr/bin/env bash
# Builds our clocknitzplugin.dll over the host bridge's `clock` service (src/adaptation/hbclock, docs/hostbridge/clock.md,
# hack H-clock-hostbridge) against the S60 3rd FP1 (9.2) SDK with GCC 14.2 symbianelf + elf2e32_next (the flow of
# src/adaptation/hwrmbridge/build.sh), into build/adaptation/hbclock/:
#   clocknitzplugin.dll   ECom plug-in, dll uid 0x200159a5 (implementation 0x200159a5, interface 0x200159a7)
# File name and dll uid are the 808's own: ECom loads Z:\sys\bin\clocknitzplugin.dll by the name of the firmware's
# registration (kept) and checks the uid; the profile adds it to ROFS3 ([[rom.rofs_add]]), where it shadows the XIP
# original. The host bridge is reached through hostbridge_inline.h (only euser), so the plug-in does not depend on
# hostbridge.dll being in the image. tzclient is linked against the Symbian^3 SDK's import library: its ordinals are
# the ones the 808's tzclient.dll exports (imports.json of the 808 is resolved with that SDK).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
S3LIB="${S3SDKLIB:-$HOME/work/Nokia_Symbian3_SDK_v1.0/epoc32/release/armv5/lib}"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
LIBDIR="$SDK/release/armv5/lib"
OUT="$ROOT/build/adaptation/hbclock"; OBJ="$OUT/obj"
mkdir -p "$OUT" "$OBJ"
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
"$GCC-g++" -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98 \
  -nostdinc -fexceptions -fno-rtti -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin \
  -Wall -Wno-attributes -Wno-narrowing -Wno-return-local-addr -Wno-unused-variable \
  -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__ \
  -D__DLL__ -D_UNICODE -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL \
  -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os_v9.2.hrh\"" -include "$OBJ/gcce_fixed.h" \
  -I"$HERE/inc" -I"$ROOT/src/standins/hostbridge" -I"$SDK/include" -I"$SDK/include/variant" -I"$SDK/include/gcce" \
  -o "$OBJ/hbclock.o" "$HERE/src/hbclock.cpp"
LIBS="$OBJ/lib"; rm -rf "$LIBS"; mkdir -p "$LIBS"; ln -s "$LIBDIR"/* "$LIBS/"
rm -f "$LIBS/tzclient.dso" "$LIBS/tzclient{000a0000}.dso"
ln -s "$S3LIB/tzclient.dso" "$LIBS/tzclient.dso"; ln -s "$S3LIB/tzclient{000a0000}.dso" "$LIBS/tzclient{000a0000}.dso"
LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
SUPCXX="$(dirname "$GCC")/../arm-none-symbianelf/lib/libsupc++.a"
echo "HBCLOCK { global: _Z24ImplementationGroupProxyRi; local: *; };" > "$OBJ/plugin.vers"
name=clocknitzplugin uid=0x200159a5
link="$name{000a0000}[${uid#0x}].dll"
dsos=()
for d in euser ecom scppnwdl drtaeabi dfpaeabi; do dsos+=("$LIBDIR/$d.dso"); done
dsos+=("$S3LIB/tzclient.dso")
# startup: the SDK's own edll.lib + usrt2_2.lib (static constructors, the image's exception descriptor: TRAP works)
"$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 \
  --version-script "$OBJ/plugin.vers" --entry _E32Dll -u _E32Dll -soname "$link" \
  "$SDK/release/armv5/urel/edll.lib" "$OBJ/hbclock.o" "$SDK/release/armv5/urel/usrt2_2.lib" \
  "${dsos[@]}" "$SUPCXX" "$LIBGCC" -o "$OBJ/$name.elf"
# writable static data would make a ROM-loaded plug-in need its own data chunk per process: keep it at none
rw=$("$GCC-size" -A "$OBJ/$name.elf" | awk '$1 ~ /^\.(data|bss)$/ {s += $2} END {print s + 0}')
[ "$rw" -eq 0 ] || { echo "$name: $rw bytes of writable static data (make it const)"; exit 1; }
"$E2E" --elfinput="$OBJ/$name.elf" --output="$OUT/$name.dll" --targettype=PLUGIN --linkas="$link" \
  --uid1=0x10000079 --uid2=0x10009D8D --uid3="$uid" --sid="$uid" --vid=0x0 --capability=All-TCB \
  --fpu=softvfp --definput="$HERE/hbclock.def" --dso="$OBJ/$name.dso" \
  --libpath="$LIBS" --compressionmethod=none >"$OBJ/$name-e2e.log" 2>&1 || { cat "$OBJ/$name-e2e.log"; exit 1; }
grep -i "error\|warning" "$OBJ/$name-e2e.log" || true
ls -la "$OUT/$name.dll"

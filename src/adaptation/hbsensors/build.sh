#!/usr/bin/env bash
# Builds our four SSY plug-ins of the 808's sensor server over the host bridge's `sensors` service
# (src/adaptation/hbsensors, docs/hostbridge/sensors.md "As built", hack H-sensors-hostbridge) against the S60 3rd FP1
# (9.2) SDK with GCC 14.2 symbianelf + elf2e32_next (the flow of src/adaptation/hbclock/build.sh), into
# build/adaptation/hbsensors/:
#   accssy.dll            dll uid 0x20000585 (implementation 0x20000587)   -DHBSSY_ACC
#   magnetometer_ssy.dll  dll uid 0x2000058a (implementation 0x2000058b)   -DHBSSY_MAG
#   prxssy.dll            dll uid 0x20000588 (implementation 0x20000588)   -DHBSSY_PRX
#   alsssy.dll            dll uid 0x2000bf14 (implementation 0x2000bf14)   -DHBSSY_ALS
# File names and dll uids are the 808's own: ECom loads Z:\sys\bin\<name>.dll by the firmware's registration (kept, its
# default_data = the channel list) and checks the uid; the profile adds them to ROFS3 ([[rom.rofs_add]]), where they
# shadow the originals. The sensor API headers and sensrvutil.dso come from the Symbian^3 SDK (the 808's ordinals:
# imports.json of the 808 is resolved with that SDK); the host bridge through hostbridge_inline.h (only euser).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
S3="${S3SDK:-$HOME/work/Nokia_Symbian3_SDK_v1.0/epoc32}"
S3LIB="$S3/release/armv5/lib"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
LIBDIR="$SDK/release/armv5/lib"
OUT="$ROOT/build/adaptation/hbsensors"; OBJ="$OUT/obj"
mkdir -p "$OUT" "$OBJ"
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
# only the sensor headers of the Symbian^3 SDK (the rest of its tree would shadow the 9.2 SDK's)
SINC="$OBJ/s3inc"; rm -rf "$SINC"; mkdir -p "$SINC"; ln -s "$S3"/include/sensrv*.h "$SINC/"
LIBS="$OBJ/lib"; rm -rf "$LIBS"; mkdir -p "$LIBS"; ln -s "$LIBDIR"/* "$LIBS/"
for f in "sensrvutil.dso" "sensrvutil{000a0000}.dso"; do rm -f "$LIBS/$f"; ln -s "$S3LIB/$f" "$LIBS/$f"; done
LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
SUPCXX="$(dirname "$GCC")/../arm-none-symbianelf/lib/libsupc++.a"
echo "HBSSY { global: _Z24ImplementationGroupProxyRi; local: *; };" > "$OBJ/plugin.vers"
dsos=()
for d in euser ecom scppnwdl drtaeabi dfpaeabi; do dsos+=("$LIBDIR/$d.dso"); done
dsos+=("$S3LIB/sensrvutil.dso")
build() {   # name uid define
  local name=$1 uid=$2 def=$3
  local link="$name{000a0000}[${uid#0x}].dll"
  "$GCC-g++" -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98 \
    -nostdinc -fexceptions -fno-rtti -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin \
    -Wall -Wno-attributes -Wno-narrowing -Wno-return-local-addr -Wno-unused-variable -Wno-unused-local-typedefs \
    -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__ \
    -D__DLL__ -D_UNICODE -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL -D"$def" \
    -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os_v9.2.hrh\"" -include "$OBJ/gcce_fixed.h" \
    -I"$HERE/inc" -I"$ROOT/src/standins/hostbridge" -I"$SINC" -I"$SDK/include" -I"$SDK/include/variant" \
    -I"$SDK/include/gcce" -o "$OBJ/$name.o" "$HERE/src/hbssy.cpp"
  # startup: the SDK's own edll.lib + usrt2_2.lib (static constructors, the image's exception descriptor: TRAP works)
  "$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 \
    --version-script "$OBJ/plugin.vers" --entry _E32Dll -u _E32Dll -soname "$link" \
    "$SDK/release/armv5/urel/edll.lib" "$OBJ/$name.o" "$SDK/release/armv5/urel/usrt2_2.lib" \
    "${dsos[@]}" "$SUPCXX" "$LIBGCC" -o "$OBJ/$name.elf"
  # writable static data would make a ROM-loaded plug-in need its own data chunk per process: keep it at none
  local rw
  rw=$("$GCC-size" -A "$OBJ/$name.elf" | awk '$1 ~ /^\.(data|bss)$/ {s += $2} END {print s + 0}')
  [ "$rw" -eq 0 ] || { echo "$name: $rw bytes of writable static data (make it const)"; exit 1; }
  "$E2E" --elfinput="$OBJ/$name.elf" --output="$OUT/$name.dll" --targettype=PLUGIN --linkas="$link" \
    --uid1=0x10000079 --uid2=0x10009D8D --uid3="$uid" --sid="$uid" --vid=0x0 --capability=All-TCB \
    --fpu=softvfp --definput="$HERE/hbsensors.def" --dso="$OBJ/$name.dso" \
    --libpath="$LIBS" --compressionmethod=none >"$OBJ/$name-e2e.log" 2>&1 || { cat "$OBJ/$name-e2e.log"; exit 1; }
  grep -i "error\|warning" "$OBJ/$name-e2e.log" || true
  ls -la "$OUT/$name.dll"
}
build accssy 0x20000585 HBSSY_ACC
build magnetometer_ssy 0x2000058a HBSSY_MAG
build prxssy 0x20000588 HBSSY_PRX
build alsssy 0x2000bf14 HBSSY_ALS

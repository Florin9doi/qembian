#!/usr/bin/env bash
# Builds our cameraplugin.dll (src/adaptation/hbcamera: the 808's ECam plug-in over the host bridge's `camera` service,
# docs/hostbridge/camera.md, hack H-camera-hostbridge) against the Nokia Symbian^3 SDK (ECam, GCE surfaces and the
# window server's background-surface calls are not in the 9.2 SDK) with GCC 14.2 symbianelf + elf2e32_next, into
# build/adaptation/hbcamera/:
#   cameraplugin.dll   ECom plug-in, dll uid 0x101f87db (implementations 0x101f87dc camera, 0x101f87dd info)
# File name and dll uid are the 808's own: ECom loads Z:\sys\bin\cameraplugin.dll by the firmware's registration (kept);
# the profile adds it to ROFS3 ([[rom.rofs_add]]), where it shadows the XIP original. Import libraries made here:
# ECamPluginSupport.dll (the CCameraPlugin base, src/recovered/ecampluginsupport) and surfaceupdateclient.dll (no SDK
# library), from imports/*.def. The host bridge is reached through hostbridge_inline.h (only euser).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S3SDK:-$HOME/work/Nokia_Symbian3_SDK_v1.0/epoc32}"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
LIBDIR="$SDK/release/armv5/lib"
OUT="$ROOT/build/adaptation/hbcamera"; OBJ="$OUT/obj"
mkdir -p "$OUT" "$OBJ"
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
"$GCC-g++" -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98 \
  -nostdinc -fexceptions -fno-rtti -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin \
  -Wall -Wno-attributes -Wno-narrowing -Wno-return-local-addr -Wno-unused-variable -Wno-non-virtual-dtor \
  -Wno-unused-local-typedefs -Wno-class-memaccess -Wno-comment -Wno-invalid-offsetof \
  -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__ \
  -D__DLL__ -D_UNICODE -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL \
  -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os.hrh\"" -include "$OBJ/gcce_fixed.h" \
  -I"$HERE/inc" -I"$ROOT/src/standins/hostbridge" -I"$ROOT/src/recovered/_shared/inc" \
  -I"$SDK/include" -I"$SDK/include/platform" -I"$SDK/include/variant" -I"$SDK/include/gcce" \
  -o "$OBJ/hbcamera.o" "$HERE/src/hbcamera.cpp"
implib() {   # def linkas dso
  "$E2E" --targettype=IMPLIB --definput="$1" --dso="$3" --linkas="$2" >"$3.log" 2>&1 || { cat "$3.log"; exit 1; }
}
implib "$HERE/imports/ecampluginsupport.def" "ecampluginsupport{000a0000}[1020708f].dll" "$OBJ/ecampluginsupport.dso"
implib "$HERE/imports/surfaceupdateclient.def" "surfaceupdateclient{000a0000}[10282ff1].dll" "$OBJ/surfaceupdateclient.dso"
LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
SUPCXX="$(dirname "$GCC")/../arm-none-symbianelf/lib/libsupc++.a"
echo "HBCAM { global: _Z24ImplementationGroupProxyRi; local: *; };" > "$OBJ/plugin.vers"
name=cameraplugin uid=0x101f87db
link="$name{000a0000}[${uid#0x}].dll"
LIBS="$OBJ/lib"; rm -rf "$LIBS"; mkdir -p "$LIBS"; ln -s "$LIBDIR"/* "$LIBS/"
for d in ecampluginsupport surfaceupdateclient; do
  ln -s "$OBJ/$d.dso" "$LIBS/$d.dso"; ln -s "$OBJ/$d.dso" "$LIBS/$d{000a0000}.dso"
done
dsos=()
for d in euser ecom ecam ws32 fbscli surfacemanager scppnwdl drtaeabi dfpaeabi; do dsos+=("$LIBDIR/$d.dso"); done
dsos+=("$OBJ/ecampluginsupport.dso" "$OBJ/surfaceupdateclient.dso")
"$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 \
  --version-script "$OBJ/plugin.vers" --entry _E32Dll -u _E32Dll -soname "$link" \
  "$SDK/release/armv5/urel/edll.lib" "$OBJ/hbcamera.o" "$SDK/release/armv5/urel/usrt2_2.lib" \
  "${dsos[@]}" "$SUPCXX" "$LIBGCC" -o "$OBJ/$name.elf"
# writable static data would make a ROM-loaded plug-in need its own data chunk per process: keep it at none
rw=$("$GCC-size" -A "$OBJ/$name.elf" | awk '$1 ~ /^\.(data|bss)$/ {s += $2} END {print s + 0}')
[ "$rw" -eq 0 ] || { echo "$name: $rw bytes of writable static data (make it const)"; exit 1; }
# vendor id and capabilities of the firmware's cameraplugin.dll (vid 0x101fb657, All -TCB) [V core.json]
"$E2E" --elfinput="$OBJ/$name.elf" --output="$OUT/$name.dll" --targettype=PLUGIN --linkas="$link" \
  --uid1=0x10000079 --uid2=0x10009D8D --uid3="$uid" --sid="$uid" --vid=0x101fb657 --capability=All-TCB \
  --fpu=softvfp --definput="$HERE/hbcamera.def" --dso="$OBJ/$name.dso" \
  --libpath="$LIBS" --compressionmethod=none >"$OBJ/$name-e2e.log" 2>&1 || { cat "$OBJ/$name-e2e.log"; exit 1; }
grep -i "error\|warning" "$OBJ/$name-e2e.log" || true
ls -la "$OUT/$name.dll"

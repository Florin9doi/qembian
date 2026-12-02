#!/usr/bin/env bash
# Builds our h4plushciv2_hctl.dll (src/adaptation/hbbt: the 808's Bluetooth HCI transport plug-in over the host
# bridge's `bt` service, docs/hostbridge/bt.md, hack H-bt-hostbridge) against the S60 3rd FP1 (9.2) SDK with GCC 14.2
# symbianelf + elf2e32_next (the flow of src/adaptation/hbclock/build.sh), into build/adaptation/hbbt/:
#   h4plushciv2_hctl.dll   ECom plug-in, dll uid 0x2001cb65 (implementation 0x102056be, interface 0x102056b9)
# File name and dll uid are the 808's own: ECom loads Z:\sys\bin\h4plushciv2_hctl.dll by the name of the firmware's
# registration (kept); the profile adds it to ROFS3 ([[rom.rofs_add]]), where it shadows the XIP original. The base
# class CHCTLBase is the 808's hctl_base.dll (ordinals from src/recovered/hctl_base: import library made here from
# imports/hctl_base.def). The host bridge is reached through hostbridge_inline.h (only euser).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
LIBDIR="$SDK/release/armv5/lib"
OUT="$ROOT/build/adaptation/hbbt"; OBJ="$OUT/obj"
mkdir -p "$OUT" "$OBJ"
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
"$GCC-g++" -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98 \
  -nostdinc -fexceptions -fno-rtti -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin \
  -Wall -Wno-attributes -Wno-narrowing -Wno-return-local-addr -Wno-unused-variable -Wno-non-virtual-dtor \
  -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__ \
  -D__DLL__ -D_UNICODE -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL \
  -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os_v9.2.hrh\"" -include "$OBJ/gcce_fixed.h" \
  -I"$HERE/inc" -I"$ROOT/src/standins/hostbridge" -I"$ROOT/src/recovered/_shared/inc" \
  -I"$SDK/include" -I"$SDK/include/variant" -I"$SDK/include/gcce" \
  -o "$OBJ/hbhctl.o" "$HERE/src/hbhctl.cpp"
# import library of the 808's hctl_base.dll (uid3 0x102056ba): no SDK has one
"$E2E" --targettype=IMPLIB --definput="$HERE/imports/hctl_base.def" --dso="$OBJ/hctl_base.dso" \
  --linkas="hctl_base{000a0000}[102056ba].dll" >"$OBJ/hctl_base-e2e.log" 2>&1 || { cat "$OBJ/hctl_base-e2e.log"; exit 1; }
LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
SUPCXX="$(dirname "$GCC")/../arm-none-symbianelf/lib/libsupc++.a"
echo "HBBT { global: _Z24ImplementationGroupProxyRi; local: *; };" > "$OBJ/plugin.vers"
name=h4plushciv2_hctl uid=0x2001cb65
link="$name{000a0000}[${uid#0x}].dll"
LIBS="$OBJ/lib"; rm -rf "$LIBS"; mkdir -p "$LIBS"; ln -s "$LIBDIR"/* "$LIBS/"
ln -s "$OBJ/hctl_base.dso" "$LIBS/hctl_base.dso"; ln -s "$OBJ/hctl_base.dso" "$LIBS/hctl_base{000a0000}.dso"
dsos=()
for d in euser ecom scppnwdl drtaeabi dfpaeabi; do dsos+=("$LIBDIR/$d.dso"); done
dsos+=("$OBJ/hctl_base.dso")
"$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 \
  --version-script "$OBJ/plugin.vers" --entry _E32Dll -u _E32Dll -soname "$link" \
  "$SDK/release/armv5/urel/edll.lib" "$OBJ/hbhctl.o" "$SDK/release/armv5/urel/usrt2_2.lib" \
  "${dsos[@]}" "$SUPCXX" "$LIBGCC" -o "$OBJ/$name.elf"
# writable static data would make a ROM-loaded plug-in need its own data chunk per process: keep it at none
rw=$("$GCC-size" -A "$OBJ/$name.elf" | awk '$1 ~ /^\.(data|bss)$/ {s += $2} END {print s + 0}')
[ "$rw" -eq 0 ] || { echo "$name: $rw bytes of writable static data (make it const)"; exit 1; }
# capabilities: a DLL may not claim more than the DLLs it links: hctl_base.dll's set [V: the loader refused
# All -TCB, *PlatSec* "links to hctl_base.dll which has the following capabilities missing: ..."]
"$E2E" --elfinput="$OBJ/$name.elf" --output="$OUT/$name.dll" --targettype=PLUGIN --linkas="$link" \
  --uid1=0x10000079 --uid2=0x10009D8D --uid3="$uid" --sid="$uid" --vid=0x0 --capability=All-TCB-MultimediaDD-DRM-DiskAdmin-AllFiles-SwEvent-Location-SurroundingsDD-UserEnvironment \
  --fpu=softvfp --definput="$HERE/hbbt.def" --dso="$OBJ/$name.dso" \
  --libpath="$LIBS" --compressionmethod=none >"$OBJ/$name-e2e.log" 2>&1 || { cat "$OBJ/$name-e2e.log"; exit 1; }
grep -i "error\|warning" "$OBJ/$name-e2e.log" || true
ls -la "$OUT/$name.dll"

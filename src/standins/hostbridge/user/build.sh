#!/usr/bin/env bash
# Builds hostbridge.dll (RHostBridge, src/standins/hostbridge/hostbridge.h) against the S60 3rd FP1 (9.2) SDK with
# GCC 14.2 symbianelf + elf2e32_next (the flow of src/n95apps/*/build.sh): build/n95apps/hostbridge.dll and its import
# stub build/n95apps/hostbridge.dso (what a client links). Ordinals: hostbridge.def (append only).
# On a phone: C:\sys\bin\hostbridge.dll (sydb push; the guest test src/n95apps/hbtest installs it), capabilities
# All-TCB so that any adaptation server may load it.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
LIBDIR="$SDK/release/armv5/lib"
OUT="$ROOT/build/n95apps"; OBJ="$OUT/obj-hostbridge"
mkdir -p "$OUT" "$OBJ"
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
"$GCC-g++" -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98 \
  -nostdinc -fno-exceptions -fno-rtti -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin \
  -Wno-attributes -Wno-narrowing -Wno-return-local-addr -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__ \
  -D__DLL__ -D_UNICODE -DNDEBUG -D_UREL \
  -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os_v9.2.hrh\"" -include "$OBJ/gcce_fixed.h" \
  -I"$SDK/include" -I"$SDK/include/variant" -I"$SDK/include/gcce" -o "$OBJ/hostbridge.o" "$HERE/hostbridge.cpp"
LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
LIBS="$OBJ/lib"; rm -rf "$LIBS"; mkdir -p "$LIBS"; ln -s "$LIBDIR"/* "$LIBS/"
LINK="hostbridge{000a0000}[e0001de0].dll"
syms=$(awk '/@/ {print $1}' "$HERE/hostbridge.def" | paste -sd';' -)
echo "HOSTBRIDGE { global: $syms; local: *; };" > "$OBJ/hostbridge.vers"
"$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 \
  --version-script "$OBJ/hostbridge.vers" --entry _E32Dll -u _E32Dll -soname "$LINK" \
  "$SDK/release/armv5/urel/edll.lib" "$OBJ/hostbridge.o" "$SDK/release/armv5/urel/usrt2_2.lib" \
  "$LIBDIR/euser.dso" "$LIBDIR/drtaeabi.dso" "$LIBGCC" -o "$OBJ/hostbridge.elf"
# every exported member must be in the .def (a new one is appended there by hand, never renumbered)
missing=$("$GCC-nm" -g --defined-only "$OBJ/hostbridge.o" | awk '$2=="T" && $3 ~ /^_ZN11RHostBridge/ {print $3}' \
  | while read -r s; do grep -q "^\s*$s " "$HERE/hostbridge.def" || echo "$s"; done)
[ -z "$missing" ] || { echo "hostbridge.def lacks: $missing"; exit 1; }
"$E2E" --elfinput="$OBJ/hostbridge.elf" --output="$OUT/hostbridge.dll" --targettype=DLL --linkas="$LINK" \
  --uid1=0x10000079 --uid2=0x1000008d --uid3=0xE0001DE0 --sid=0xE0001DE0 --vid=0x0 --capability=All-TCB \
  --fpu=softvfp --definput="$HERE/hostbridge.def" --dso="$OUT/hostbridge.dso" \
  --libpath="$LIBS" --compressionmethod=none >"$OBJ/e2e.log" 2>&1 || { cat "$OBJ/e2e.log"; exit 1; }
grep -i "error\|warning" "$OBJ/e2e.log" || true
ls -la "$OUT/hostbridge.dll" "$OUT/hostbridge.dso"

#!/usr/bin/env bash
# Builds our bcatoisc.dll (src/adaptation/hbbca: the 808's packet-data BCA over the host bridge's `net` service,
# docs/hostbridge/net.md "(a) as built", hack H-net-hostbridge) against the S60 3rd FP1 (9.2) SDK with GCC 14.2
# symbianelf + elf2e32_next (the flow of src/adaptation/hbclock/build.sh), into build/adaptation/hbbca/:
#   bcatoisc.dll   DLL, uid3 0x102857a0 (the original's), ordinal 1 NewBcaFactoryL
# rawip.dll loads it by name (CommsDat ModemBearer.BCAStack "BcaToIsc") and looks up ordinal 1; the profile adds it
# to ROFS3 ([[rom.rofs_add]]), where it shadows the XIP original. The host bridge is reached through
# hostbridge_inline.h (only euser), so it does not depend on hostbridge.dll being in the image.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
LIBDIR="$SDK/release/armv5/lib"
OUT="$ROOT/build/adaptation/hbbca"; OBJ="$OUT/obj"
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
  -o "$OBJ/hbbca.o" "$HERE/src/hbbca.cpp"
LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
SUPCXX="$(dirname "$GCC")/../arm-none-symbianelf/lib/libsupc++.a"
echo "HBBCA { global: _Z14NewBcaFactoryLv; local: *; };" > "$OBJ/dll.vers"
name=bcatoisc uid=0x102857a0
link="$name{000a0000}[${uid#0x}].dll"
dsos=()
for d in euser scppnwdl drtaeabi dfpaeabi; do dsos+=("$LIBDIR/$d.dso"); done
# startup: the SDK's own edll.lib + usrt2_2.lib (static constructors, the image's exception descriptor: TRAP works)
"$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 \
  --version-script "$OBJ/dll.vers" --entry _E32Dll -u _E32Dll -soname "$link" \
  "$SDK/release/armv5/urel/edll.lib" "$OBJ/hbbca.o" "$SDK/release/armv5/urel/usrt2_2.lib" \
  "${dsos[@]}" "$SUPCXX" "$LIBGCC" -o "$OBJ/$name.elf"
# writable static data would make a ROM-loaded DLL need its own data chunk per process: keep it at none
rw=$("$GCC-size" -A "$OBJ/$name.elf" | awk '$1 ~ /^\.(data|bss)$/ {s += $2} END {print s + 0}')
[ "$rw" -eq 0 ] || { echo "$name: $rw bytes of writable static data (make it const)"; exit 1; }
# capabilities: the original's are 0x1e5b6 (c32exe's set); All -TCB covers every process that may load it
"$E2E" --elfinput="$OBJ/$name.elf" --output="$OUT/$name.dll" --targettype=DLL --linkas="$link" \
  --uid1=0x10000079 --uid2=0x1000008d --uid3="$uid" --sid="$uid" --vid=0x0 --capability=All-TCB \
  --fpu=softvfp --definput="$HERE/hbbca.def" --dso="$OBJ/$name.dso" \
  --libpath="$LIBDIR" --compressionmethod=none >"$OBJ/$name-e2e.log" 2>&1 || { cat "$OBJ/$name-e2e.log"; exit 1; }
grep -i "error\|warning" "$OBJ/$name-e2e.log" || true
ls -la "$OUT/$name.dll"

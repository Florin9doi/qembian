#!/usr/bin/env bash
# Builds build/n95apps/ehprobe.exe (ehprobe.cpp: Leave/TRAP, destructors on unwind) against the S60 3rd FP1 SDK
# with C++ exceptions: GCC 14.2 symbianelf + GNU ld + elf2e32_next, libsupc++'s personality (as netap/playfile).
# Startup: the SDK's eexe.lib (DaRunThread in ehprobe.cpp is the clang build's). Opt-in clang build: build-clang.sh.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
L="$SDK/release/armv5/lib"
OUT="$ROOT/build/n95apps"; OBJ="$OUT/obj-ehprobe"; mkdir -p "$OBJ"
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
"$GCC-g++" -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98 -nostdinc -fexceptions -fno-rtti \
  -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin -Wno-attributes -Wno-narrowing \
  -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__ -D__EXE__ -D_UNICODE \
  -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os_v9.2.hrh\"" \
  -include "$OBJ/gcce_fixed.h" -I"$SDK/include" -I"$SDK/include/variant" -I"$SDK/include/gcce" \
  -o "$OBJ/ehprobe.o" "$HERE/ehprobe.cpp"
LIBS="$OBJ/lib"; rm -rf "$LIBS"; mkdir -p "$LIBS"; ln -s "$L"/* "$LIBS/"
LINK="ehprobe{000a0000}[e0001dc7].exe"
# startup: the SDK's own eexe.lib + usrt2_2.lib (RunThread, C++ exception globals, the image's exception
# descriptor, without which a Leave dies USER-EXEC 3; docs/research/clang-apps.md)
"$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 --default-symver \
  --entry _E32Startup -u _E32Startup -soname "$LINK" "$SDK/release/armv5/urel/eexe.lib" "$OBJ/ehprobe.o" "$SDK/release/armv5/urel/usrt2_2.lib" \
  "$L/euser.dso" "$L/efsrv.dso" "$L/scppnwdl.dso" "$L/drtaeabi.dso" "$L/dfpaeabi.dso" \
  "$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-file-name=libsupc++.a)" \
  "$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)" -o "$OBJ/ehprobe.elf"
"$E2E" --elfinput="$OBJ/ehprobe.elf" --output="$OUT/ehprobe.exe" --targettype=EXE --linkas="$LINK" \
  --uid1=0x1000007a --uid2=0x00000000 --uid3=0xE0001DC7 --sid=0xE0001DC7 --vid=0x0 --capability=None \
  --fpu=softvfp --heap=0x1000,0x100000 --stack=0x8000 --libpath="$LIBS" --compressionmethod=none | grep -i error && exit 1 || true
ls -la "$OUT/ehprobe.exe"

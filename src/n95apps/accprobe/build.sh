#!/usr/bin/env bash
# Builds accprobe.exe (src/n95apps/accprobe/accprobe.cpp: user-mode access probes, hosted-arm64 P0.6) into build/n95apps/
# against the S60 3rd FP1 (9.2) SDK (the flow of src/n95apps/loctest/build.sh). Run on a session:
#   sydb push build/n95apps/accprobe.exe 'C:\sys\bin\accprobe.exe'; sydb run 'C:\sys\bin\accprobe.exe' --wait 20
#   sydb log --grep ACCPROBE
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
LIBDIR="$SDK/release/armv5/lib"
OUT="$ROOT/build/n95apps"; OBJ="$OUT/obj-accprobe"
mkdir -p "$OUT" "$OBJ"
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
"$GCC-g++" -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98 \
  -nostdinc -fexceptions -fno-rtti -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin \
  -Wno-attributes -Wno-narrowing -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__ \
  -D__EXE__ -D_UNICODE -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL \
  -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os_v9.2.hrh\"" -include "$OBJ/gcce_fixed.h" \
  -I"$SDK/include" -I"$SDK/include/variant" -I"$SDK/include/gcce" -o "$OBJ/accprobe.o" "$HERE/accprobe.cpp"
LIBS="$OBJ/lib"; rm -rf "$LIBS"; mkdir -p "$LIBS"; ln -s "$LIBDIR"/* "$LIBS/"
LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
LINK="accprobe{000a0000}[e0001de9].exe"
"$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 --default-symver \
  --entry _E32Startup -u _E32Startup -soname "$LINK" "$SDK/release/armv5/urel/eexe.lib" "$OBJ/accprobe.o" "$SDK/release/armv5/urel/usrt2_2.lib" \
  "$LIBDIR/euser.dso" "$LIBDIR/scppnwdl.dso" "$LIBDIR/drtaeabi.dso" "$LIBDIR/dfpaeabi.dso" \
  "$(dirname "$GCC")/../arm-none-symbianelf/lib/libsupc++.a" "$LIBGCC" -o "$OBJ/accprobe.elf"
"$E2E" --elfinput="$OBJ/accprobe.elf" --output="$OUT/accprobe.exe" --targettype=EXE --linkas="$LINK" \
  --uid1=0x1000007a --uid2=0x00000000 --uid3=0xe0001de9 --sid=0xe0001de9 --vid=0x0 --capability=None \
  --fpu=softvfp --heap=0x1000,0x100000 --stack=0x8000 --libpath="$LIBS" --compressionmethod=none >/dev/null
ls -la "$OUT/accprobe.exe"

#!/usr/bin/env bash
# Builds senstest.exe (src/n95apps/senstest/senstest.cpp: the sensor channels through sensrvclient, the 808's sensor
# server and its SSYs) into build/n95apps/ against the S60 3rd FP1 (9.2) SDK + the Symbian^3 SDK's sensor headers and
# import libraries (the 808's ordinals). Install: sydb push build/n95apps/senstest.exe 'C:\sys\bin\senstest.exe';
# sydb run 'C:\sys\bin\senstest.exe' [SECONDS] [TYPE ...]
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
S3="${S3SDK:-$HOME/work/Nokia_Symbian3_SDK_v1.0/epoc32}"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
LIBDIR="$SDK/release/armv5/lib"
OUT="$ROOT/build/n95apps"; OBJ="$OUT/obj-senstest"
mkdir -p "$OUT" "$OBJ"
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
SINC="$OBJ/s3inc"; rm -rf "$SINC"; mkdir -p "$SINC"; ln -s "$S3"/include/sensrv*.h "$SINC/"
"$GCC-g++" -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98 \
  -nostdinc -fexceptions -fno-rtti -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin \
  -Wno-attributes -Wno-narrowing -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__ \
  -D__EXE__ -D_UNICODE -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL \
  -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os_v9.2.hrh\"" -include "$OBJ/gcce_fixed.h" \
  -I"$SINC" -I"$SDK/include" -I"$SDK/include/variant" -I"$SDK/include/gcce" -o "$OBJ/senstest.o" "$HERE/senstest.cpp"
LIBS="$OBJ/lib"; rm -rf "$LIBS"; mkdir -p "$LIBS"; ln -s "$LIBDIR"/* "$LIBS/"
for f in sensrvclient sensrvutil; do for g in "$f.dso" "$f{000a0000}.dso"; do ln -sf "$S3/release/armv5/lib/$g" "$LIBS/$g"; done; done
LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
LINK="senstest{000a0000}[e0001df5].exe"
"$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 --default-symver \
  --entry _E32Startup -u _E32Startup -soname "$LINK" "$SDK/release/armv5/urel/eexe.lib" "$OBJ/senstest.o" \
  "$SDK/release/armv5/urel/usrt2_2.lib" "$LIBDIR/euser.dso" "$S3/release/armv5/lib/sensrvclient.dso" \
  "$S3/release/armv5/lib/sensrvutil.dso" "$LIBDIR/scppnwdl.dso" "$LIBDIR/drtaeabi.dso" "$LIBDIR/dfpaeabi.dso" \
  "$(dirname "$GCC")/../arm-none-symbianelf/lib/libsupc++.a" "$LIBGCC" -o "$OBJ/senstest.elf"
"$E2E" --elfinput="$OBJ/senstest.elf" --output="$OUT/senstest.exe" --targettype=EXE --linkas="$LINK" \
  --uid1=0x1000007a --uid2=0x00000000 --uid3=0xe0001df5 --sid=0xe0001df5 --vid=0x0 --capability=ReadDeviceData \
  --fpu=softvfp --heap=0x1000,0x200000 --stack=0x8000 --libpath="$LIBS" --compressionmethod=none >/dev/null
ls -la "$OUT/senstest.exe"

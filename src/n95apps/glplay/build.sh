#!/usr/bin/env bash
# Builds build/n95apps/glplay.exe (WriteDeviceData: the screen mode of the recording): the GL probe (glplay.cpp). Toolchain as eglprobe (GCC 14.2
# symbianelf, elf2e32_next, S60 3rd FP1 headers; EGL/GLES2 import libraries from the Symbian^3 SDK). The call
# table is generated from the SDK's GLES2 headers (tools/glprobe/gen_dispatch.py).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
S3LIB="${S3SDK:-$HOME/work/Nokia_Symbian3_SDK_v1.0/epoc32}/release/armv5/lib"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
OUT="$ROOT/build/n95apps"; OBJ="$OUT/obj-glplay"
mkdir -p "$OUT" "$OBJ"
python3 -I "$ROOT/tools/glprobe/gen_dispatch.py" "$OBJ/glplay_dispatch.inc" >/dev/null
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
"$GCC-g++" -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98 \
  -nostdinc -fno-exceptions -fno-rtti -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin \
  -Wno-attributes -Wno-narrowing -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__ \
  -D__EXE__ -DSYMBIAN_WSERV_AND_CONE_MULTIPLE_SCREENS -D_UNICODE -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL \
  -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os_v9.2.hrh\"" -include "$OBJ/gcce_fixed.h" \
  -I"$OBJ" -I"$SDK/include" -I"$SDK/include/variant" -I"$SDK/include/gcce" -o "$OBJ/glplay.o" "$HERE/glplay.cpp"
LIBS="$OBJ/lib"; rm -rf "$LIBS"; mkdir -p "$LIBS"
ln -s "$SDK/release/armv5/lib"/* "$LIBS/"
# elf2e32 opens each import as <DLL name>{000a0000}.dso, in the DLL's own case
for l in libegl:libEGL libglesv2:libGLESv2 ws32:ws32; do
  ln -sf "$S3LIB/${l%%:*}{000a0000}.dso" "$LIBS/${l#*:}{000a0000}.dso"; done
LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
LINK="glplay{000a0000}[e0001dc4].exe"
"$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 --default-symver \
  --entry _E32Startup -u _E32Startup -soname "$LINK" "$SDK/release/armv5/urel/eexe.lib" "$OBJ/glplay.o" "$SDK/release/armv5/urel/usrt2_2.lib" \
  "$SDK/release/armv5/lib/euser.dso" "$SDK/release/armv5/lib/efsrv.dso" "$S3LIB/ws32{000a0000}.dso" \
  "$SDK/release/armv5/lib/scppnwdl.dso" "$SDK/release/armv5/lib/drtaeabi.dso" "$SDK/release/armv5/lib/dfpaeabi.dso" \
  "$S3LIB/libegl{000a0000}.dso" "$S3LIB/libglesv2{000a0000}.dso" \
  "$LIBGCC" -o "$OBJ/glplay.elf"
"$E2E" --elfinput="$OBJ/glplay.elf" --output="$OUT/glplay.exe" --targettype=EXE --linkas="$LINK" \
  --uid1=0x1000007a --uid2=0x100039ce --uid3=0xE0001DC4 --sid=0xE0001DC4 --vid=0x0 --capability=WriteDeviceData \
  --fpu=softvfp --heap=0x1000,0x400000 --stack=0x10000 --libpath="$LIBS" --compressionmethod=none | grep -i error && exit 1 || true
ls -la "$OUT/glplay.exe"

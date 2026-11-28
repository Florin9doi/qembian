#!/usr/bin/env bash
# Builds ngprobe.exe (ReadDeviceData, for CopyScreenToBitmap) and build/n95apps/ngprobe.sis (unsigned; makesis -c crashes), to be
# started from the application menu of a Symbian^3 phone (real or qembian). Toolchain as devagent (GCC 14.2
# symbianelf, elf2e32_next, S60 3rd FP1 headers); ws32 from the Symbian^3 SDK (CWsScreenDevice::GetInterface).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
S3LIB="${S3SDK:-$HOME/work/Nokia_Symbian3_SDK_v1.0/epoc32}/release/armv5/lib"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
GNUPOC="${GNUPOC:-$HOME/work/gnupoc-package/tools}"
OUT="$ROOT/build/n95apps"; OBJ="$OUT/obj-ngprobe"
mkdir -p "$OUT" "$OBJ"
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
# NGPROBE_CFLAGS=-DNGPROBE_FAULT builds the fault-injection variant (tests the supervisor; never hand it out)
"$GCC-g++" -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98 \
  -nostdinc -fexceptions -fno-rtti -fno-threadsafe-statics -fshort-wchar -fno-strict-aliasing -fno-builtin \
  -Wno-attributes -Wno-narrowing -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__ \
  ${NGPROBE_CFLAGS:-} -D__EXE__ -D_UNICODE -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL \
  -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os_v9.2.hrh\"" -include "$OBJ/gcce_fixed.h" \
  -I"$SDK/include" -I"$SDK/include/variant" -I"$SDK/include/gcce" -o "$OBJ/ngprobe.o" "$HERE/ngprobe.cpp"
LIBS="$OBJ/lib"; rm -rf "$LIBS"; mkdir -p "$LIBS"
ln -s "$SDK/release/armv5/lib"/* "$LIBS/"
# ws32 from the Symbian^3 SDK only (GetInterface etc.; methods it exports const are called by name in the .cpp); elf2e32 opens <DLL>{000a0000}.dso
ln -sf "$S3LIB/ws32{000a0000}.dso" "$LIBS/ws32{000a0000}.dso"
LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
LINK="ngprobe{000a0000}[e0001dca].exe"
# startup: the SDK's own eexe.lib + usrt2_2.lib (RunThread, C++ exception globals, the image's exception
# descriptor, without which a Leave dies USER-EXEC 3; docs/research/clang-apps.md)
"$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 --default-symver \
  --entry _E32Startup -u _E32Startup -soname "$LINK" "$SDK/release/armv5/urel/eexe.lib" "$OBJ/ngprobe.o" "$SDK/release/armv5/urel/usrt2_2.lib" \
  "$SDK/release/armv5/lib/euser.dso" "$SDK/release/armv5/lib/efsrv.dso" "$SDK/release/armv5/lib/scppnwdl.dso" \
  "$SDK/release/armv5/lib/drtaeabi.dso" "$SDK/release/armv5/lib/dfpaeabi.dso" \
  "$S3LIB/ws32{000a0000}.dso" "$SDK/release/armv5/lib/fbscli.dso" "$SDK/release/armv5/lib/hal.dso" \
  "$SDK/release/armv5/lib/apgrfx.dso" "$SDK/release/armv5/lib/apparc.dso" \
  "$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-file-name=libsupc++.a)" "$LIBGCC" -o "$OBJ/ngprobe.elf"
"$E2E" --elfinput="$OBJ/ngprobe.elf" --output="$OUT/ngprobe.exe" --targettype=EXE --linkas="$LINK" \
  --uid1=0x1000007a --uid2=0x100039ce --uid3=0xE0001DCA --sid=0xE0001DCA --vid=0x0 --capability=ReadDeviceData \
  --fpu=softvfp --heap=0x1000,0x400000 --stack=0x8000 --libpath="$LIBS" --compressionmethod=none | grep -i error && exit 1 || true
cpp -P -I"$SDK/include" "$HERE/ngprobe_reg.rss" -o "$OBJ/ngprobe_reg.rpp"
PATH="$PATH:$GNUPOC/petran-1.1.0/e32uid" "$GNUPOC/rcomp-7.0.1/src/rcomp" -o"$OUT/ngprobe_reg.rsc" \
  -s"$OBJ/ngprobe_reg.rpp" -u < /dev/null
sed "s#@OUT@#$OUT#g" "$HERE/ngprobe.pkg.in" > "$OBJ/ngprobe.pkg"
rm -f "$OUT/ngprobe.sis"     # makesis does not replace an existing file
(cd "$OBJ" && "$GNUPOC/makesis-4/src/makesis" ngprobe.pkg "$OUT/ngprobe.sis" >/dev/null)   # a leading / reads as an option
ls -la "$OUT/ngprobe.exe" "$OUT/ngprobe.sis"

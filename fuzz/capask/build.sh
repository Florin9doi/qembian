#!/usr/bin/env bash
# Builds fuzz/out/capask.exe against the S60 3rd FP1 (Symbian 9.2) SDK, so import
# ordinals match the N95's 9.2 DLLs. Host tools only: GCC 14.2 symbianelf + elf2e32_next.
#
# Usage:
#   fuzz/capask/build.sh                 # no capabilities
#   CAPS=NetworkServices,ReadUserData,WriteUserData fuzz/capask/build.sh
#   fuzz/capask/build.sh --dump          # also print the E32 header
#
# Outputs:
#   fuzz/out/capask.exe                  # deploy to C:\sys\bin or into a SIS
#   fuzz/obj-capask/capask.elf           # unstripped ELF for gdb/objdump
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
SDK="${S60SDK:-$HOME/work/S60_3rd_FP1/Epoc32}"
GCC="${GCC14:-$HOME/gcc-builds/gcc-14.2.0}/bin/arm-none-symbianelf"
E2E="${ELF2E32:-$HOME/work/elf2e32_next/elf2e32_next_release}"
LIBDIR="$SDK/release/armv5/lib"
OUT="$ROOT/fuzz/out"
OBJ="$ROOT/fuzz/obj-capask"
CAPS="${CAPS:-none}"
UID3=0xE0001DBC
mkdir -p "$OUT" "$OBJ"

# the SDK preinclude uses a DOS path (#include "..\symcpp.h"); use a fixed copy
sed 's#"\.\.\\symcpp\.h"#<symcpp.h>#' "$SDK/include/gcce/gcce.h" > "$OBJ/gcce_fixed.h"
CXXFLAGS=(
  -c -march=armv5t -marm -mthumb-interwork -mfloat-abi=soft -O2 -std=gnu++98
  -nostdinc -fno-exceptions -fno-rtti -fno-threadsafe-statics -fshort-wchar
  -fno-strict-aliasing -fno-builtin -Wno-attributes -Wno-narrowing -Wno-return-local-addr
  -D__SYMBIAN32__ -D__EPOC32__ -D__MARM__ -D__MARM_ARMV5__ -D__EABI__ -D__GCCE__
  -D__EXE__ -D_UNICODE -D__SUPPORT_CPP_EXCEPTIONS__ -DNDEBUG -D_UREL
  -D__PRODUCT_INCLUDE__="\"$SDK/include/variant/symbian_os_v9.2.hrh\""
  -include "$OBJ/gcce_fixed.h"
  -I"$SDK/include" -I"$SDK/include/variant" -I"$SDK/include/gcce"
)

echo ">> compile (caps: $CAPS)"
"$GCC-g++" "${CXXFLAGS[@]}" -o "$OBJ/capask.o" "$HERE/capask.cpp"
"$GCC-as" -march=armv5t -mfloat-abi=soft -o "$OBJ/startup.o" "$HERE/startup.s"

LIBGCC="$("$GCC-g++" -march=armv5t -mfloat-abi=soft -print-libgcc-file-name)"
DSOS=(euser scppnwdl drtaeabi dfpaeabi)
DSOPATHS=(); for d in "${DSOS[@]}"; do DSOPATHS+=("$LIBDIR/$d.dso"); done

echo ">> link"
"$GCC-ld" --target1-abs --no-undefined -nostdlib -shared -Ttext 0x8000 -Tdata 0x400000 \
  --default-symver --entry _E32Startup -u _E32Startup \
  -soname "capask{000a0000}[e0001dbc].exe" \
  "$OBJ/startup.o" "$OBJ/capask.o" "${DSOPATHS[@]}" "$LIBGCC" \
  -Map "$OBJ/capask.map" -o "$OBJ/capask.elf"

echo ">> elf2e32"
"$E2E" --elfinput="$OBJ/capask.elf" --output="$OUT/capask.exe" \
  --targettype=EXE --linkas="capask{000a0000}[e0001dbc].exe" \
  --uid1=0x1000007a --uid2=0x00000000 --uid3=$UID3 --sid=$UID3 --vid=0x0 \
  --capability="$CAPS" --fpu=softvfp --heap=0x4000,0x100000 --stack=0x8000 \
  --libpath="$LIBDIR" --compressionmethod=none

ls -la "$OUT/capask.exe"
if [ "${1:-}" = "--dump" ]; then
  "$E2E" --dump=hsi --e32input="$OUT/capask.exe"
fi
